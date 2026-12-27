use crate::diagnostics;
use action75_manager::graphics_adapters::{AdapterModel, list_adapter_models};
use serde_json::Value;
use std::{
    collections::{HashMap, VecDeque},
    sync::{
        Arc, Mutex,
        atomic::{AtomicU64, Ordering},
        mpsc::{self, RecvTimeoutError},
    },
    thread,
    time::{Duration, Instant},
};
use windows::{
    Win32::{
        Foundation::{CloseHandle, FILETIME, HANDLE},
        System::{
            Performance::{
                PDH_CSTATUS_NEW_DATA, PDH_CSTATUS_VALID_DATA, PDH_FMT_COUNTERVALUE,
                PDH_FMT_COUNTERVALUE_ITEM_W, PDH_FMT_DOUBLE, PDH_MORE_DATA, PdhAddEnglishCounterW,
                PdhCloseQuery, PdhCollectQueryData, PdhGetFormattedCounterArrayW,
                PdhGetFormattedCounterValue, PdhOpenQueryW,
            },
            SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX},
            Threading::{
                ALL_PROCESSOR_GROUPS, GetActiveProcessorCount, GetProcessTimes, OpenProcess,
                PROCESS_QUERY_LIMITED_INFORMATION,
            },
        },
    },
    core::{PCWSTR, w},
};

pub const SAMPLE_INTERVAL: Duration = Duration::from_secs(1);
pub const HISTORY: Duration = Duration::from_secs(60);
// Include the readings at both ends of the time axis. The count limit also
// bounds a burst, independently of how often the UI consumes observations.
const CAPACITY: usize = (HISTORY.as_secs() / SAMPLE_INTERVAL.as_secs()) as usize + 1;
pub const MAX_STEP: Duration = Duration::from_millis(1500);

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PlayerProcesses {
    player_pid: u32,
    worker_pid: u32,
}

impl PlayerProcesses {
    fn new(player_pid: u32, worker_pid: u32) -> Self {
        Self {
            player_pid,
            worker_pid: if player_pid == 0 || player_pid == worker_pid {
                0
            } else {
                worker_pid
            },
        }
    }

    pub fn from_status(status: &Value) -> Self {
        if status["running"] != true {
            return Self::default();
        }
        let pid = |name| {
            status[name]
                .as_u64()
                .and_then(|pid| u32::try_from(pid).ok())
                .unwrap_or(0)
        };
        Self::new(pid("playerPid"), pid("nativeWorkerPid"))
    }

    pub fn player_pid(self) -> u32 {
        self.player_pid
    }

    pub fn has_worker(self) -> bool {
        self.worker_pid != 0
    }

    fn contains(self, pid: u32) -> bool {
        pid != 0 && (pid == self.player_pid || pid == self.worker_pid)
    }

    // Publish both PIDs together so a sampler never pairs a new host with an old worker.
    fn pack(self) -> u64 {
        u64::from(self.worker_pid) << 32 | u64::from(self.player_pid)
    }

    fn unpack(pids: u64) -> Self {
        Self::new(pids as u32, (pids >> 32) as u32)
    }
}

#[derive(Clone, Copy)]
pub struct PhysicalMemory {
    pub used: u64,
    pub total: u64,
}

#[derive(Clone, Copy)]
pub struct PlayerLoad {
    pub cpu: Option<f32>,
    pub working_set: Option<u64>,
}

impl PlayerLoad {
    fn with_worker(self, worker: Option<Self>) -> Self {
        let Some(worker) = worker else {
            return self;
        };
        // A configured worker without a reading gives an incomplete total.
        Self {
            cpu: self
                .cpu
                .zip(worker.cpu)
                .map(|(player, worker)| (player + worker).min(100.)),
            working_set: self
                .working_set
                .zip(worker.working_set)
                .map(|(player, worker)| player.saturating_add(worker)),
        }
    }
}

#[derive(Clone, Copy, Default)]
pub struct GpuLoad {
    pub system: f32,
    pub player: f32,
}

#[derive(Default)]
pub struct GpuReadings {
    pub adapters: HashMap<u64, GpuLoad>,
}

pub struct Sample {
    pub at: Instant,
    pub processes: PlayerProcesses,
    pub cpu: Option<f32>,
    pub memory: Option<PhysicalMemory>,
    pub player: Option<PlayerLoad>,
    pub gpu: GpuReadings,
}

pub struct Hardware {
    pub processors: u32,
    pub adapters: Vec<AdapterModel>,
}

#[derive(Default)]
struct Pending {
    // Hardware is published once. It must survive a long stay in the tray.
    hardware: Option<Hardware>,
    samples: VecDeque<Sample>,
}

fn retain_window(samples: &mut VecDeque<Sample>, now: Instant) {
    while samples.len() > CAPACITY
        || samples
            .front()
            .is_some_and(|s| now.saturating_duration_since(s.at) > HISTORY)
    {
        samples.pop_front();
    }
}

impl Pending {
    fn push(&mut self, sample: Sample) {
        let at = sample.at;
        self.samples.push_back(sample);
        retain_window(&mut self.samples, at);
    }

    fn drain_into(&mut self, history: &mut VecDeque<Sample>, now: Instant) -> Option<Hardware> {
        history.append(&mut self.samples);
        retain_window(history, now);
        self.hardware.take()
    }
}

pub struct Session {
    stop: mpsc::Sender<()>,
    worker: Option<thread::JoinHandle<()>>,
    player_processes: Arc<AtomicU64>,
    pending: Arc<Mutex<Pending>>,
}

impl Session {
    // Sampling is independent of paint and status polling. In particular, the
    // worker has no egui context, HWND or callback that could wake a hidden UI.
    pub fn start(processes: PlayerProcesses) -> std::io::Result<Self> {
        let (stop, wait) = mpsc::channel();
        let pending = Arc::new(Mutex::new(Pending::default()));
        let output = Arc::clone(&pending);
        let player_processes = Arc::new(AtomicU64::new(processes.pack()));
        let current_processes = Arc::clone(&player_processes);
        let worker = thread::Builder::new()
            .name("action75-performance".into())
            .spawn(move || {
                let processors = unsafe { GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) }.max(1);
                let adapters = list_adapter_models().unwrap_or_default();
                output.lock().unwrap().hardware = Some(Hardware {
                    processors,
                    adapters,
                });
                if wait.try_recv().is_ok() {
                    return;
                }
                let mut sampler = Sampler {
                    processors,
                    previous_player: None,
                    previous_worker: None,
                    counters: PdhCounters::open(),
                };
                loop {
                    let at = Instant::now();
                    let processes =
                        PlayerProcesses::unpack(current_processes.load(Ordering::Relaxed));
                    let sample = sampler.collect(at, processes);
                    // All Windows calls stay outside the short publication lock.
                    output.lock().unwrap().push(sample);
                    let remaining = SAMPLE_INTERVAL.saturating_sub(at.elapsed());
                    if wait.recv_timeout(remaining) != Err(RecvTimeoutError::Timeout) {
                        return;
                    }
                }
            })?;
        Ok(Self {
            stop,
            worker: Some(worker),
            player_processes,
            pending,
        })
    }

    pub fn set_player(&self, processes: PlayerProcesses) {
        self.player_processes
            .store(processes.pack(), Ordering::Relaxed);
    }

    pub fn refresh(&self, history: &mut VecDeque<Sample>) -> Option<Hardware> {
        self.pending
            .lock()
            .unwrap()
            .drain_into(history, Instant::now())
    }

    pub fn park(&self, history: &mut VecDeque<Sample>) {
        if history.is_empty() {
            return;
        }
        // Hand the chart back to the worker on hide. No second, frozen
        // history is retained in the UI through a long minimized interval.
        let mut pending = self.pending.lock().unwrap();
        history.append(&mut pending.samples);
        retain_window(history, Instant::now());
        std::mem::swap(history, &mut pending.samples);
    }

    #[cfg(test)]
    pub fn replay(samples: impl IntoIterator<Item = Sample>) -> Self {
        let mut pending = Pending::default();
        for sample in samples {
            pending.push(sample);
        }
        Self {
            stop: mpsc::channel().0,
            worker: None,
            player_processes: Arc::default(),
            pending: Arc::new(Mutex::new(pending)),
        }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        // Interrupt the one-second wait, then release PDH on its owning
        // thread before an in-process graphics restart spins up a new UI.
        let _ = self.stop.send(());
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

struct Sampler {
    processors: u32,
    previous_player: Option<ProcessTime>,
    previous_worker: Option<ProcessTime>,
    counters: Option<PdhCounters>,
}

impl Sampler {
    fn collect(&mut self, at: Instant, processes: PlayerProcesses) -> Sample {
        let player = sample_process(
            processes.player_pid,
            at,
            &mut self.previous_player,
            self.processors,
        );
        let worker = sample_process(
            processes.worker_pid,
            at,
            &mut self.previous_worker,
            self.processors,
        );
        let (cpu, gpu) = self
            .counters
            .as_mut()
            .map(|counters| counters.read(processes))
            .unwrap_or_default();
        Sample {
            at,
            processes,
            cpu,
            memory: physical_memory(),
            player: combined_process_load(processes, player, worker),
            gpu,
        }
    }
}

fn combined_process_load(
    processes: PlayerProcesses,
    player: Option<PlayerLoad>,
    worker: Option<PlayerLoad>,
) -> Option<PlayerLoad> {
    if processes.has_worker() {
        // A missing configured worker is not a player-only reading or zero load.
        Some(player?.with_worker(Some(worker?)))
    } else {
        player
    }
}

fn sample_process(
    pid: u32,
    at: Instant,
    previous: &mut Option<ProcessTime>,
    processors: u32,
) -> Option<PlayerLoad> {
    if pid == 0 {
        *previous = None;
        return None;
    }
    let Ok(handle) = (unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) }) else {
        *previous = None;
        return None;
    };
    let time = ProcessTime::read(handle, pid, at);
    let cpu = time
        .zip(*previous)
        .and_then(|(current, previous)| current.usage_since(previous, processors));
    let working_set = diagnostics::working_set_bytes(handle);
    let _ = unsafe { CloseHandle(handle) };
    *previous = time;
    Some(PlayerLoad { cpu, working_set })
}

fn physical_memory() -> Option<PhysicalMemory> {
    let mut state = MEMORYSTATUSEX {
        dwLength: size_of::<MEMORYSTATUSEX>() as u32,
        ..Default::default()
    };
    unsafe { GlobalMemoryStatusEx(&mut state) }.ok()?;
    (state.ullTotalPhys != 0).then_some(PhysicalMemory {
        used: state.ullTotalPhys.saturating_sub(state.ullAvailPhys),
        total: state.ullTotalPhys,
    })
}

#[derive(Clone, Copy)]
struct ProcessTime {
    pid: u32,
    created: u64,
    ticks: u64,
    at: Instant,
}

impl ProcessTime {
    fn read(handle: HANDLE, pid: u32, at: Instant) -> Option<Self> {
        let [mut created, mut exited, mut kernel, mut user] = [FILETIME::default(); 4];
        unsafe { GetProcessTimes(handle, &mut created, &mut exited, &mut kernel, &mut user) }
            .ok()?;
        Some(Self {
            pid,
            created: ticks(created),
            ticks: ticks(kernel).saturating_add(ticks(user)),
            at,
        })
    }

    fn usage_since(self, previous: Self, processors: u32) -> Option<f32> {
        if (self.pid, self.created) != (previous.pid, previous.created) {
            return None;
        }
        let interval = self.at.checked_duration_since(previous.at)?;
        if interval > MAX_STEP {
            return None;
        }
        let secs = interval.as_secs_f64();
        let work = self.ticks.checked_sub(previous.ticks)? as f64 / 10_000_000.;
        (secs > 0.).then(|| (100. * work / (secs * f64::from(processors))).clamp(0., 100.) as f32)
    }
}

fn ticks(time: FILETIME) -> u64 {
    u64::from(time.dwHighDateTime) << 32 | u64::from(time.dwLowDateTime)
}

struct PdhCounters {
    query: isize,
    cpu: Option<isize>,
    engines: Option<isize>,
    buffer: Vec<PDH_FMT_COUNTERVALUE_ITEM_W>,
}

impl PdhCounters {
    fn open() -> Option<Self> {
        let mut query = 0;
        if unsafe { PdhOpenQueryW(PCWSTR::null(), 0, &mut query) } != 0 {
            return None;
        }
        let add = |path: PCWSTR| {
            let mut counter = 0;
            (unsafe { PdhAddEnglishCounterW(query, path, 0, &mut counter) } == 0).then_some(counter)
        };
        Some(Self {
            query,
            cpu: add(w!("\\Processor Information(_Total)\\% Processor Time")),
            engines: add(w!("\\GPU Engine(*)\\Utilization Percentage")),
            buffer: Vec::new(),
        })
    }

    fn read(&mut self, processes: PlayerProcesses) -> (Option<f32>, GpuReadings) {
        if unsafe { PdhCollectQueryData(self.query) } != 0 {
            return Default::default();
        }
        let cpu = self.cpu.and_then(|counter| {
            let mut data = PDH_FMT_COUNTERVALUE::default();
            let status =
                unsafe { PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, None, &mut data) };
            (status == 0)
                .then(|| formatted_value(&data))
                .flatten()
                .map(|v| v.min(100.))
        });
        let gpu = self
            .engines
            .map(|counter| self.read_engines(counter, processes));
        (cpu, gpu.unwrap_or_default())
    }

    fn read_engines(&mut self, counter: isize, processes: PlayerProcesses) -> GpuReadings {
        // Most ticks fit the previous array. A nonzero undersized call can
        // return an unreliable size, so probe again from zero on growth.
        let mut bytes = u32::try_from(std::mem::size_of_val(self.buffer.as_slice())).unwrap_or(0);
        let mut count = 0;
        if bytes != 0 {
            let status = unsafe {
                PdhGetFormattedCounterArrayW(
                    counter,
                    PDH_FMT_DOUBLE,
                    &mut bytes,
                    &mut count,
                    Some(self.buffer.as_mut_ptr()),
                )
            };
            if status == 0 {
                return self.engine_values(count, processes);
            }
            if status != PDH_MORE_DATA {
                return GpuReadings::default();
            }
            bytes = 0;
            count = 0;
        }
        let status = unsafe {
            PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &mut bytes, &mut count, None)
        };
        if status != PDH_MORE_DATA || bytes == 0 {
            return GpuReadings::default();
        }
        let slots = (bytes as usize).div_ceil(size_of::<PDH_FMT_COUNTERVALUE_ITEM_W>());
        self.buffer.resize_with(slots, Default::default);
        let status = unsafe {
            PdhGetFormattedCounterArrayW(
                counter,
                PDH_FMT_DOUBLE,
                &mut bytes,
                &mut count,
                Some(self.buffer.as_mut_ptr()),
            )
        };
        if status != 0 {
            return GpuReadings::default();
        }
        self.engine_values(count, processes)
    }

    fn engine_values(&self, count: u32, processes: PlayerProcesses) -> GpuReadings {
        let Some(items) = self.buffer.get(..count as usize) else {
            return GpuReadings::default();
        };
        gpu_readings(
            items.iter().filter_map(|item| {
                let value = formatted_value(&item.FmtValue)?;
                if item.szName.is_null() {
                    return None;
                }
                // PDH owns the null-terminated instance strings inside this buffer.
                let name = unsafe { item.szName.as_wide() };
                let (pid, engine) = parse_wide_engine(name)?;
                Some((pid, engine, value))
            }),
            processes,
        )
    }
}

impl Drop for PdhCounters {
    fn drop(&mut self) {
        unsafe { PdhCloseQuery(self.query) };
    }
}

fn formatted_value(data: &PDH_FMT_COUNTERVALUE) -> Option<f32> {
    if !matches!(data.CStatus, PDH_CSTATUS_VALID_DATA | PDH_CSTATUS_NEW_DATA) {
        return None;
    }
    // The query always asks for PDH_FMT_DOUBLE.
    let value = unsafe { data.Anonymous.doubleValue };
    (value.is_finite() && value >= 0.).then_some(value as f32)
}

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
struct Engine {
    luid: u64,
    physical: u32,
    index: u32,
}

fn parse_wide_engine(name: &[u16]) -> Option<(u32, Engine)> {
    // Typical PDH names are short ASCII. Preserve UTF-16 validation and
    // arbitrary suffixes for localized or unusually long instance names.
    let mut ascii = [0u8; 128];
    if name.len() > ascii.len() || name.iter().any(|&unit| unit > 127) {
        return parse_engine(&String::from_utf16(name).ok()?);
    }
    for (dst, &unit) in ascii.iter_mut().zip(name) {
        *dst = unit as u8;
    }
    parse_engine(std::str::from_utf8(&ascii[..name.len()]).ok()?)
}

fn parse_engine(name: &str) -> Option<(u32, Engine)> {
    let mut parts = name.split('_');
    let pid: u32 = (parts.next()? == "pid")
        .then_some(parts.next()?)?
        .parse()
        .ok()?;
    if parts.next()? != "luid" {
        return None;
    }
    let high = u32::from_str_radix(parts.next()?.strip_prefix("0x")?, 16).ok()?;
    let low = u32::from_str_radix(parts.next()?.strip_prefix("0x")?, 16).ok()?;
    if parts.next()? != "phys" {
        return None;
    }
    let physical = parts.next()?.parse().ok()?;
    if parts.next()? != "eng" {
        return None;
    }
    let index = parts.next()?.parse().ok()?;
    Some((
        pid,
        Engine {
            luid: u64::from(high) << 32 | u64::from(low),
            physical,
            index,
        },
    ))
}

fn gpu_readings(
    rows: impl Iterator<Item = (u32, Engine, f32)>,
    processes: PlayerProcesses,
) -> GpuReadings {
    let mut engines = HashMap::<Engine, GpuLoad>::new();
    for (pid, engine, value) in rows {
        let load = engines.entry(engine).or_default();
        load.system += value;
        if processes.contains(pid) {
            load.player += value;
        }
    }
    // Each engine is independent. Take the busiest one for each adapter and scope.
    let merge = |target: &mut GpuLoad, load: GpuLoad| {
        target.system = target.system.max(load.system.min(100.));
        target.player = target.player.max(load.player.min(100.));
    };
    let mut readings = GpuReadings::default();
    for (engine, load) in engines {
        merge(readings.adapters.entry(engine.luid).or_default(), load);
    }
    readings
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn sample_at(at: Instant) -> Sample {
        Sample {
            at,
            processes: PlayerProcesses::default(),
            cpu: None,
            memory: None,
            player: None,
            gpu: GpuReadings::default(),
        }
    }

    #[test]
    fn hidden_history_keeps_latest_minute_and_hardware_across_buffer_wraps() {
        let start = Instant::now();
        let mut pending = Pending {
            hardware: Some(Hardware {
                processors: 8,
                adapters: vec![AdapterModel {
                    name: "GPU".into(),
                    luids: vec![17],
                }],
            }),
            ..Default::default()
        };
        for tick in 0..=185 {
            pending.push(sample_at(start + SAMPLE_INTERVAL * tick));
            assert!(pending.samples.len() <= CAPACITY);
        }
        let now = start + SAMPLE_INTERVAL * 185;
        let mut history = VecDeque::new();
        let hardware = pending.drain_into(&mut history, now).unwrap();
        assert_eq!(hardware.processors, 8);
        assert_eq!(hardware.adapters[0].luids, [17]);
        assert!(pending.drain_into(&mut history, now).is_none());
        assert_eq!(history.len(), 61);
        assert_eq!(history[0].at, now - HISTORY);
        assert_eq!(history.back().unwrap().at, now);
        for (previous, next) in history.iter().zip(history.iter().skip(1)) {
            assert_eq!(next.at - previous.at, SAMPLE_INTERVAL);
        }
        // A long scheduling gap must expire old samples even if no new
        // reading was collected in the meantime.
        pending.drain_into(&mut history, now + HISTORY + SAMPLE_INTERVAL);
        assert!(history.is_empty());
        for tick in 0..200 {
            pending.push(sample_at(now + Duration::from_millis(tick)));
        }
        assert_eq!(pending.samples.len(), CAPACITY);
        assert_eq!(
            pending.samples.back().unwrap().at,
            now + Duration::from_millis(199)
        );
    }

    #[test]
    fn hide_merges_in_flight_sample_and_shutdown_joins_worker() {
        let now = Instant::now();
        let mut session = Session::replay([sample_at(now - SAMPLE_INTERVAL)]);
        let mut chart = VecDeque::new();
        session.refresh(&mut chart);
        session.pending.lock().unwrap().push(sample_at(now));
        session.park(&mut chart);
        session.park(&mut chart);
        assert!(chart.is_empty());
        session.refresh(&mut chart);
        assert_eq!(chart.len(), 2);
        assert_eq!(chart[0].at, now - SAMPLE_INTERVAL);
        assert_eq!(chart[1].at, now);

        let (stop, wait) = mpsc::channel();
        let (done, completed) = mpsc::channel();
        session.stop = stop;
        session.worker = Some(thread::spawn(move || {
            wait.recv_timeout(Duration::from_secs(3)).unwrap();
            done.send(()).unwrap();
        }));
        drop(session);
        assert_eq!(completed.try_recv(), Ok(()));
    }

    #[test]
    fn status_tracks_only_the_connected_player_and_distinct_worker() {
        let pair = PlayerProcesses::from_status(
            &json!({"running": true, "playerPid": 51, "nativeWorkerPid": 52}),
        );
        assert_eq!(pair, PlayerProcesses::new(51, 52));
        assert_eq!(PlayerProcesses::unpack(pair.pack()), pair);
        for status in [
            json!({"running": true, "playerPid": 51}),
            json!({"running": true, "playerPid": 51, "nativeWorkerPid": 0}),
            json!({"running": true, "playerPid": 51, "nativeWorkerPid": 51}),
            json!({"running": true, "playerPid": 51, "nativeWorkerPid": 4_294_967_296u64}),
        ] {
            assert_eq!(
                PlayerProcesses::from_status(&status),
                PlayerProcesses::new(51, 0)
            );
        }
        for status in [
            json!({"running": false, "playerPid": 51, "nativeWorkerPid": 52}),
            json!({"running": true, "nativeWorkerPid": 52}),
        ] {
            assert_eq!(
                PlayerProcesses::from_status(&status),
                PlayerProcesses::default()
            );
        }
    }

    #[test]
    fn player_load_requires_both_readings_when_a_worker_is_configured() {
        let player = PlayerLoad {
            cpu: Some(12.5),
            working_set: Some(60 << 20),
        };
        let worker = PlayerLoad {
            cpu: Some(25.),
            working_set: Some(90 << 20),
        };
        let combined = player.with_worker(Some(worker));
        assert_eq!(combined.cpu, Some(37.5));
        assert_eq!(combined.working_set, Some(150 << 20));
        let worker_warming_up = player.with_worker(Some(PlayerLoad {
            cpu: None,
            ..worker
        }));
        assert_eq!(worker_warming_up.cpu, None);
        assert_eq!(worker_warming_up.working_set, Some(150 << 20));
        let unmeasured_worker = player.with_worker(Some(PlayerLoad {
            cpu: None,
            working_set: None,
        }));
        assert_eq!(unmeasured_worker.cpu, None);
        assert_eq!(unmeasured_worker.working_set, None);
        let player_only = player.with_worker(None);
        assert_eq!(player_only.cpu, player.cpu);
        assert_eq!(player_only.working_set, player.working_set);
    }

    #[test]
    fn missing_process_is_unavailable_and_cannot_become_a_partial_total() {
        let at = Instant::now();
        let mut previous = Some(ProcessTime {
            pid: u32::MAX,
            created: 1,
            ticks: 1,
            at,
        });
        assert!(sample_process(u32::MAX, at, &mut previous, 1).is_none());
        assert!(previous.is_none());
        let player = PlayerLoad {
            cpu: Some(10.),
            working_set: Some(60 << 20),
        };
        assert!(combined_process_load(PlayerProcesses::new(1, 2), Some(player), None).is_none());
        assert!(combined_process_load(PlayerProcesses::new(1, 2), None, Some(player)).is_none());
        let alone = combined_process_load(PlayerProcesses::new(1, 0), Some(player), None).unwrap();
        assert_eq!(alone.working_set, Some(60 << 20));
        let combined =
            combined_process_load(PlayerProcesses::new(1, 2), Some(player), Some(player)).unwrap();
        assert_eq!(combined.working_set, Some(120 << 20));
        assert_eq!(combined.cpu, Some(20.));
    }

    #[test]
    fn live_process_uses_the_original_working_set_counter_and_cpu_warmup() {
        let mut previous = None;
        let pid = std::process::id();
        let first = sample_process(pid, Instant::now(), &mut previous, 1).unwrap();
        assert!(first.working_set.is_some_and(|bytes| bytes > 0));
        assert!(first.cpu.is_none());
        assert!(previous.is_some());
        std::thread::sleep(Duration::from_millis(10));
        let next = sample_process(pid, Instant::now(), &mut previous, 1).unwrap();
        assert!(
            next.cpu
                .is_some_and(|value| value.is_finite() && (0.0..=100.).contains(&value))
        );
        assert!(sample_process(0, Instant::now(), &mut previous, 1).is_none());
        assert!(previous.is_none());
    }

    #[test]
    fn wide_engine_names_preserve_utf16_and_suffix_handling() {
        let prefix = "pid_51_luid_0x00000000_0x00001002_phys_0_eng_0_engtype_";
        let expected = parse_engine(prefix).unwrap();
        for suffix in ["3D", "复制", &"a".repeat(150)] {
            let name: Vec<_> = format!("{prefix}{suffix}").encode_utf16().collect();
            assert!(parse_wide_engine(&name) == Some(expected));
        }
        let mut invalid: Vec<_> = prefix.encode_utf16().collect();
        invalid.push(0xd800);
        assert!(parse_wide_engine(&invalid).is_none());
    }

    #[test]
    fn gpu_combines_processes_on_the_same_engine_and_compares_independent_engines() {
        let rows = [
            (
                "pid_51_luid_0x00000000_0x00001002_phys_0_eng_0_engtype_3D",
                37.,
            ),
            (
                "pid_52_luid_0x00000000_0x00001002_phys_0_eng_0_engtype_3D",
                20.,
            ),
            (
                "pid_99_luid_0x00000000_0x00001002_phys_0_eng_0_engtype_3D",
                29.,
            ),
            (
                "pid_51_luid_0x00000000_0x00001002_phys_0_eng_1_engtype_Copy",
                42.,
            ),
            (
                "pid_52_luid_0x00000000_0x00001002_phys_0_eng_2_engtype_Compute",
                46.,
            ),
            (
                "pid_51_luid_0x00000000_0x00001002_phys_1_eng_0_engtype_3D",
                12.,
            ),
            (
                "pid_99_luid_0x00000000_0x00001003_phys_0_eng_0_engtype_3D",
                75.,
            ),
        ];
        let readings = |processes| {
            gpu_readings(
                rows.iter().map(|&(name, value)| {
                    let (pid, engine) = parse_engine(name).unwrap();
                    (pid, engine, value)
                }),
                processes,
            )
        };
        let result = readings(PlayerProcesses::new(51, 52));
        assert_eq!(result.adapters[&0x1002].system, 86.);
        assert_eq!(result.adapters[&0x1003].player, 0.);
        assert_eq!(result.adapters[&0x1002].player, 57.);
        for worker in [0, 51] {
            let player_only = readings(PlayerProcesses::new(51, worker));
            assert_eq!(player_only.adapters[&0x1002].player, 42.);
            assert_eq!(player_only.adapters[&0x1002].system, 86.);
        }
        assert_eq!(
            readings(PlayerProcesses::new(0, 52)).adapters[&0x1002].player,
            0.
        );
        assert!(parse_engine("_Total").is_none());
        assert!(
            gpu_readings(std::iter::empty(), PlayerProcesses::new(51, 52))
                .adapters
                .is_empty()
        );
    }

    #[test]
    fn player_cpu_compares_only_the_same_process_and_accounts_for_all_cores() {
        let before = ProcessTime {
            pid: 10,
            created: 100,
            ticks: 1_000_000,
            at: Instant::now(),
        };
        let after = ProcessTime {
            ticks: 11_000_000,
            at: before.at + SAMPLE_INTERVAL,
            ..before
        };
        assert_eq!(after.usage_since(before, 8), Some(12.5));
        assert_eq!(
            ProcessTime {
                at: before.at + SAMPLE_INTERVAL * 2,
                ..after
            }
            .usage_since(before, 8),
            None
        );
        assert_eq!(
            ProcessTime {
                created: 101,
                ..after
            }
            .usage_since(before, 8),
            None
        );
    }
}
