//! Prefer the active player's published frames. Use the isolated renderer
//! only for unavailable outputs, layered media and private preview clients.
#[cfg(windows)]
mod live_frames;
use eframe::egui::{Color32, ColorImage, Context};
use serde_json::{Map, Value, json};
use std::{
    collections::VecDeque,
    io::Read,
    path::Path,
    process::{Child, Command, Stdio},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicUsize, Ordering},
        mpsc::{self, Receiver, SyncSender},
    },
    thread,
    time::{Duration, Instant},
};

type Values = Map<String, Value>;
type Completion = Result<(), String>;

const UPDATE_INTERVAL: Duration = Duration::from_millis(33);
const TAP_DURATION: Duration = Duration::from_millis(140);
const INPUT_LIMIT: usize = 32;
const REQUEST_TIMEOUT: Duration = Duration::from_secs(2);

#[derive(Clone, PartialEq)]
enum Target {
    Key(String),
    Point(f32, f32),
}

impl Target {
    fn new(x: f32, y: f32, code: &str) -> Option<Self> {
        if !code.is_empty() {
            return Some(Self::Key(code.to_owned()));
        }
        (x.is_finite() && y.is_finite()).then(|| Self::Point(x.clamp(0., 1.), y.clamp(0., 1.)))
    }

    fn request(&self, down: bool) -> Value {
        match self {
            Self::Key(code) => json!({"action":"previewKey","code":code,"down":down}),
            Self::Point(x, y) => json!({"action":"previewKey","x":x,"y":y,"down":down}),
        }
    }
}

enum Input {
    Tap(Target),
    Key(Target, bool),
    Reset,
}

#[derive(Default)]
struct Pending {
    // Only the isolated renderer consumes these. While following published
    // frames the newest edit stays here, ready to open the fallback stream.
    isolated_settings: Option<Values>,
    inputs: VecDeque<Input>,
}

impl Pending {
    fn push(&mut self, event: Input) {
        // Never discard just one half of a down/up pair under backpressure.
        if self.inputs.len() >= INPUT_LIMIT || matches!(event, Input::Reset) {
            self.inputs.clear();
            self.inputs.push_back(Input::Reset);
            if matches!(event, Input::Reset) {
                return;
            }
        }
        self.inputs.push_back(event);
    }
}

struct Shared {
    ctx: Context,
    pending: Mutex<Pending>,
    wake: SyncSender<()>,
    closed: AtomicBool,
    done: SyncSender<Completion>,
    frame: Mutex<Option<ColorImage>>,
    #[cfg(windows)]
    live: Mutex<Option<live_frames::View>>,
    connection_changed: AtomicBool,
    error: Mutex<Option<String>>,
}

impl Shared {
    fn finish(&self, result: Completion) {
        if !self.closed.swap(true, Ordering::AcqRel) {
            let _ = self.done.try_send(result);
            let _ = self.wake.try_send(());
        }
    }

    fn fail(&self, error: String) {
        *self.error.lock().unwrap() = Some(error);
        self.ctx.request_repaint();
    }

    fn input(&self, event: Input) {
        self.pending.lock().unwrap().push(event);
        let _ = self.wake.try_send(());
    }
}

// An application exit may follow a close or switch before the previous
// supervisor has released its private state directory. Only the final exit
// waits, never the hot UI path or a wallpaper change.
static SUPERVISORS: AtomicUsize = AtomicUsize::new(0);
struct Supervisor;
impl Drop for Supervisor {
    fn drop(&mut self) {
        SUPERVISORS.fetch_sub(1, Ordering::Release);
    }
}

pub fn drain_on_exit() {
    let deadline = Instant::now() + Duration::from_millis(950);
    while SUPERVISORS.load(Ordering::Acquire) > 0 && Instant::now() < deadline {
        thread::sleep(Duration::from_millis(5));
    }
}

/// One instance per selected wallpaper. Dropping the stream also cancels a slow
/// launch. All waiting, frame reads and process teardown happen off the UI thread.
pub struct Stream(Arc<Shared>);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Source {
    Independent,
    MirroredKeys(u32),
    SharedFrames(u32),
    ConfirmedFrames { pid: u32, epoch: u64, revision: u64 },
}

impl Stream {
    pub fn start(root: &Path, id: &str, values: Values, ctx: Context) -> Self {
        Self::with_source(root, id, values, ctx, Source::Independent)
    }

    pub fn with_source(
        root: &Path, id: &str, values: Values, ctx: Context, source: Source,
    ) -> Self {
        let (stream, requests, exit) = Self::channels(ctx, values);
        let service = stream.0.clone();
        let root = root.to_owned();
        let id = id.to_owned();
        SUPERVISORS.fetch_add(1, Ordering::Relaxed);
        let guard = Supervisor;
        if let Err(error) = thread::Builder::new()
            .name("preview".into())
            .spawn(move || {
                let _guard = guard;
                #[cfg(windows)]
                if let Source::SharedFrames(pid) | Source::ConfirmedFrames { pid, .. } = source {
                    let result = live_frames::run(&root, &id, pid, source, &service, &requests);
                    service.live.lock().unwrap().take();
                    service.connection_changed.store(true, Ordering::Release);
                    if result.is_ok() || service.closed.load(Ordering::Acquire) {
                        crate::storage::log(&root, "INFO", "preview-subscription=stopped");
                        return;
                    }
                    if matches!(source, Source::ConfirmedFrames { .. }) {
                        // A failed live lease must never silently become a synthetic renderer.
                        if let Err(error) = result { service.fail(error); }
                        return;
                    }
                    service.ctx.request_repaint();
                    crate::storage::log(&root, "INFO", "preview-subscription=fallback");
                }
                let player = match source {
                    Source::Independent => None,
                    Source::MirroredKeys(pid) | Source::SharedFrames(pid)
                        | Source::ConfirmedFrames { pid, .. } => Some(pid),
                };
                if let Err(error) = run(&root, &id, &service, requests, exit, player) {
                    service.fail(error);
                }
            })
        {
            stream.0.fail(format!("无法创建预览线程，{error}"));
        }
        stream
    }

    fn channels(ctx: Context, values: Values) -> (Self, Receiver<()>, Receiver<Completion>) {
        let (wake, requests) = mpsc::sync_channel(1);
        let (done, exit) = mpsc::sync_channel(1);
        let shared = Arc::new(Shared {
            ctx,
            pending: Mutex::new(Pending {
                isolated_settings: Some(values),
                ..Default::default()
            }),
            wake,
            closed: AtomicBool::new(false),
            done,
            frame: Mutex::new(None),
            #[cfg(windows)]
            live: Mutex::new(None),
            connection_changed: AtomicBool::new(false),
            error: Mutex::new(None),
        });
        (Self(shared), requests, exit)
    }

    pub fn settings(&self, values: Values) {
        self.0.pending.lock().unwrap().isolated_settings = Some(values);
        let _ = self.0.wake.try_send(());
    }

    /// An empty code targets a normalized point. A physical code uses the
    /// player's calibrated key position instead.
    pub fn hit(&self, x: f32, y: f32, code: &str) {
        if let Some(target) = Target::new(x, y, code) {
            self.0.input(Input::Tap(target));
        }
    }

    pub fn key(&self, x: f32, y: f32, code: &str, down: bool) {
        if let Some(target) = Target::new(x, y, code) {
            self.0.input(Input::Key(target, down));
        }
    }

    pub fn reset(&self) {
        self.0.input(Input::Reset);
    }

    pub fn take_frame(&self) -> Option<ColorImage> {
        #[cfg(windows)]
        if let Some(view) = self.0.live.lock().unwrap().as_mut() {
            return view.take();
        }
        self.0.frame.lock().unwrap().take()
    }

    pub fn connection_changed(&self) -> bool {
        self.0.connection_changed.swap(false, Ordering::AcqRel)
    }

    pub fn is_live(&self) -> bool {
        #[cfg(windows)]
        { self.0.live.lock().unwrap().as_ref().is_some_and(live_frames::View::valid) }
        #[cfg(not(windows))]
        { false }
    }

    pub fn error(&self) -> Option<String> {
        #[cfg(windows)]
        if self.0.live.lock().unwrap().as_ref().is_some_and(|view| !view.valid()) {
            return Some("预览来源已过期".into());
        }
        self.0.error.lock().unwrap().clone()
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        self.0.finish(Ok(()));
    }
}

struct Endpoint {
    name: String,
    pid: u32,
}

impl Endpoint {
    fn request(&self, mut value: Value, timeout: Duration) -> Result<Value, String> {
        value["expectedPlayerPid"] = self.pid.into();
        crate::pipe_client::request_timeout_for_pid(&self.name, &value, timeout, Some(self.pid))
    }

    fn select(&self, id: &str, state: &Shared) -> Completion {
        let deadline = Instant::now() + Duration::from_secs(10);
        while !state.closed.load(Ordering::Acquire) {
            // Probe the private pipe without ever replaying a slow selection.
            match self.request(json!({"action":"status"}), Duration::from_millis(300)) {
                Ok(_) => {
                    let reply = self.request(
                        json!({"action":"selectPack","id":id}),
                        Duration::from_secs(40),
                    )?;
                    return accepted(reply);
                }
                Err(error) if Instant::now() >= deadline => return Err(error),
                Err(_) => thread::sleep(Duration::from_millis(25)),
            }
        }
        Ok(())
    }
}

fn accepted(reply: Value) -> Completion {
    if reply["ok"] == true {
        Ok(())
    } else {
        Err(reply["error"].as_str().unwrap_or("壁纸预览失败").into())
    }
}

fn control(pipe: &Endpoint, id: &str, state: &Shared, requests: Receiver<()>) -> Completion {
    pipe.select(id, state)?;
    let mut next_settings = Instant::now();
    let mut releases = VecDeque::<(Instant, Target)>::new();
    while !state.closed.load(Ordering::Acquire) {
        let now = Instant::now();
        let (values, event, deferred) = {
            let mut pending = state.pending.lock().unwrap();
            let values = if now >= next_settings {
                pending.isolated_settings.take()
            } else {
                None
            };
            let event = if releases.front().is_some_and(|(at, _)| *at <= now) {
                releases.pop_front().map(|(_, key)| Input::Key(key, false))
            } else {
                pending.inputs.pop_front()
            };
            (values, event, pending.isolated_settings.is_some())
        };
        let changed = values.is_some();
        if let Some(values) = values {
            // The first settings packet, including an empty object, opens the
            // frame stream. No frame with the pack defaults leaks into view.
            let reply = pipe.request(
                json!({"action":"previewPackSettings","id":id,"values":values,"compactReply":true}),
                REQUEST_TIMEOUT,
            )?;
            accepted(reply)?;
            next_settings = Instant::now() + UPDATE_INTERVAL;
        }
        if let Some(event) = event {
            let request = match event {
                Input::Reset => {
                    releases.clear();
                    json!({"action":"previewKey","reset":true})
                }
                Input::Tap(key) => {
                    releases.retain(|(_, other)| *other != key);
                    let down = key.request(true);
                    releases.push_back((Instant::now() + TAP_DURATION, key));
                    down
                }
                Input::Key(key, down) => {
                    releases.retain(|(_, other)| *other != key);
                    key.request(down)
                }
            };
            // Unmapped keys and static media may reject input without
            // invalidating the preview. A broken transport still terminates it.
            pipe.request(request, REQUEST_TIMEOUT)?;
            continue;
        }
        if changed {
            continue;
        }
        let until = releases
            .front()
            .map(|(at, _)| *at)
            .into_iter()
            .chain(deferred.then_some(next_settings))
            .min();
        if let Some(deadline) = until {
            let _ = requests.recv_timeout(deadline.saturating_duration_since(Instant::now()));
        } else {
            let _ = requests.recv();
        }
    }
    Ok(())
}

// Read directly into egui's premultiplied RGBA buffer. Never allocate from
// unchecked wire dimensions, and reuse any skipped frame's storage.
fn read_frame(input: &mut impl Read, spare: Option<ColorImage>) -> Result<ColorImage, String> {
    let mut header = [0; 8];
    input.read_exact(&mut header).map_err(|_| "预览已中断")?;
    let width = u32::from_le_bytes(header[..4].try_into().unwrap()) as usize;
    let height = u32::from_le_bytes(header[4..].try_into().unwrap()) as usize;
    if !(1..=1920).contains(&width) || !(1..=720).contains(&height) {
        return Err("预览画面尺寸无效".into());
    }
    let mut frame = spare
        .filter(|image| image.size == [width, height])
        .unwrap_or_else(|| ColorImage::filled([width, height], Color32::TRANSPARENT));
    input
        .read_exact(frame.as_raw_mut())
        .map_err(|_| "预览画面不完整")?;
    Ok(frame)
}

fn read_frames(mut input: impl Read, state: &Shared) -> Completion {
    let mut spare = None;
    while !state.closed.load(Ordering::Acquire) {
        let frame = read_frame(&mut input, spare)?;
        spare = state.frame.lock().unwrap().replace(frame);
        if spare.is_none() {
            state.ctx.request_repaint();
        }
    }
    Ok(())
}

/// One private player and its foreground renderer. Only a native-inspected
/// eligible alpha foreground with linked, valid media may need the third
/// process. Opacity can change live; the player still gates actual launch.
fn preview_process_limit(policy: &crate::execution_policy::Descriptor, reply: &Value) -> u32 {
    use crate::execution_policy::Capability;
    if policy.capability != Capability::DataOnly && !policy.requires_choice()
        && reply["linkedMediaUnderlayPossible"] == true
    { 3 } else { 2 }
}

#[cfg(windows)]
fn preview_job(child: &Child, process_limit: u32) -> windows::core::Result<std::os::windows::io::OwnedHandle> {
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use windows::{
        Win32::{
            Foundation::HANDLE,
            System::JobObjects::{
                AssignProcessToJobObject, CreateJobObjectW, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, JOB_OBJECT_LIMIT_ACTIVE_PROCESS,
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION, JobObjectExtendedLimitInformation,
                SetInformationJobObject,
            },
        },
        core::PCWSTR,
    };
    // The player hasn't been given a wallpaper yet. Bind the process and any
    // future native workers to the manager's lifetime before issuing commands.
    unsafe {
        let handle = CreateJobObjectW(None, PCWSTR::null())?;
        let job = OwnedHandle::from_raw_handle(handle.0);
        let mut limits = JOBOBJECT_EXTENDED_LIMIT_INFORMATION::default();
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        limits.BasicLimitInformation.ActiveProcessLimit = process_limit;
        SetInformationJobObject(
            handle,
            JobObjectExtendedLimitInformation,
            (&limits as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
            size_of_val(&limits) as u32,
        )?;
        AssignProcessToJobObject(handle, HANDLE(child.as_raw_handle()))?;
        Ok(job)
    }
}

fn run(
    root: &Path,
    id: &str,
    state: &Shared,
    requests: Receiver<()>,
    exit: Receiver<Completion>,
    player: Option<u32>,
) -> Completion {
    if state.closed.load(Ordering::Acquire) {
        return Ok(());
    }
    let root = std::path::absolute(root).map_err(|e| e.to_string())?;
    let policy_reply = crate::execution_policy::offline_command_cancellable(
        &root, crate::execution_policy::get_request(id, None), Some(&state.closed))?;
    let policy = crate::execution_policy::decode(id, policy_reply.clone())?;
    if policy.requires_choice() {
        return Err("请选择壁纸执行模式".into());
    }
    if state.closed.load(Ordering::Acquire) { return Ok(()); }
    let dir = tempfile::Builder::new()
        .prefix("Action75Preview-")
        .rand_bytes(16)
        .tempdir()
        .map_err(|e| format!("无法创建临时预览目录，{e}"))?;
    let name = dir
        .path()
        .file_name()
        .unwrap()
        .to_string_lossy()
        .into_owned();
    let mut command = Command::new(crate::player(&root));
    if let Some(pid) = player {
        command.arg("--preview-follow").arg(pid.to_string());
    }
    command
        .arg("--root")
        .arg(&root)
        .arg("--state-dir")
        .arg(dir.path())
        .arg("--pipe")
        .arg(&name)
        .args(["--headless-test", "--headless-hardware", "--preview-stream"])
        .current_dir(&root)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        use windows::Win32::System::Threading::{BELOW_NORMAL_PRIORITY_CLASS, CREATE_NO_WINDOW};
        command.creation_flags((CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS).0);
    }
    let mut child = command.spawn().map_err(|e| format!("无法启动预览，{e}"))?;
    #[cfg(windows)]
    let job = match preview_job(&child, preview_process_limit(&policy, &policy_reply)) {
        Ok(job) => job,
        Err(error) => {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!("无法隔离预览进程，{error}"));
        }
    };
    let pipe = Endpoint {
        name,
        pid: child.id(),
    };
    let output = child.stdout.take().unwrap();
    // Supervise independently: a slow synchronous pack load must be cancellable
    // even if the reader and command threads are both waiting in system calls.
    thread::scope(|scope| {
        let reader = thread::Builder::new()
            .name("preview-frames".into())
            .spawn_scoped(scope, move || state.finish(read_frames(output, state)));
        let endpoint = &pipe;
        let controller = thread::Builder::new()
            .name("preview-control".into())
            .spawn_scoped(scope, move || {
                state.finish(control(endpoint, id, state, requests))
            });
        if reader.is_err() || controller.is_err() {
            state.finish(Err("无法启动预览线程".into()));
        }
        let result = exit.recv().unwrap_or(Ok(()));
        if result.is_ok() {
            let _ = pipe.request(json!({"action":"stop"}), Duration::from_millis(200));
            let deadline = Instant::now() + Duration::from_millis(250);
            while Instant::now() < deadline && matches!(child.try_wait(), Ok(None)) {
                thread::sleep(Duration::from_millis(10));
            }
        }
        #[cfg(windows)]
        drop(job);
        #[cfg(not(windows))]
        let _ = child.kill();
        let _ = child.wait();
        result
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private_preview_allows_third_process_only_for_native_inspected_linked_media() {
        use crate::execution_policy::{Capability, Decision, Descriptor};
        let mut policy = Descriptor {
            pack_id: "test".into(), revision: "r1".into(), revision_digest: "a".repeat(64),
            capability: Capability::Builtin, decision: Decision::Ordinary, reason: String::new(),
        };
        let eligible = json!({"linkedMediaUnderlayPossible":true});
        for capability in [Capability::Builtin, Capability::Official, Capability::ExternalExecutable] {
            policy.capability = capability;
            assert_eq!(preview_process_limit(&policy, &eligible), 3);
            for absent in [json!({}), json!({"linkedMediaUnderlayPossible":false}),
                           json!({"linkedMediaUnderlayPossible":"true"})] {
                assert_eq!(preview_process_limit(&policy, &absent), 2);
            }
        }
        policy.decision = Decision::Sandbox;
        assert_eq!(preview_process_limit(&policy, &eligible), 3);
        policy.decision = Decision::NeedsDecision;
        assert_eq!(preview_process_limit(&policy, &eligible), 2);
        policy.capability = Capability::DataOnly;
        policy.decision = Decision::Ordinary;
        assert_eq!(preview_process_limit(&policy, &eligible), 2);
    }

    #[test]
    fn premultiplied_frames_replace_stale_pixels_and_reject_invalid_headers() {
        let (stream, _, _) = Stream::channels(Context::default(), Values::new());
        let mut input = vec![];
        for pixel in [[1, 2, 3, 255], [8, 6, 4, 16]] {
            input.extend(1u32.to_le_bytes());
            input.extend(1u32.to_le_bytes());
            input.extend(pixel);
        }
        assert!(read_frames(&input[..], &stream.0).is_err());
        assert!(!stream.is_live(), "isolated preview reported as live");
        assert_eq!(stream.take_frame().unwrap().as_raw(), [8, 6, 4, 16]);
        assert!(stream.take_frame().is_none());
        assert!(read_frame(&mut &[255; 8][..], None).is_err());
        assert!(read_frame(&mut &input[..10], None).is_err());
    }

    #[test]
    fn burst_does_not_accumulate_settings_or_leave_stuck_keys() {
        let (stream, requests, exit) = Stream::channels(Context::default(), Values::new());
        for n in 0..=INPUT_LIMIT {
            stream.settings(Map::from_iter([("amount".into(), json!(n))]));
            stream.key(0., 0., "Space", true);
        }
        {
            let queue = stream.0.pending.lock().unwrap();
            assert_eq!(queue.isolated_settings.as_ref().unwrap()["amount"], INPUT_LIMIT);
            assert!(matches!(queue.inputs.front(), Some(Input::Reset)));
            assert_eq!(queue.inputs.len(), 2);
        }
        assert_eq!(requests.try_iter().count(), 1);
        stream.reset();
        assert_eq!(stream.0.pending.lock().unwrap().inputs.len(), 1);
        drop(stream);
        assert!(exit.try_recv().unwrap().is_ok());
    }

    #[cfg(windows)]
    #[test]
    fn private_pipe_pins_pid_and_applies_settings_before_key_pair() {
        let (stream, requests, _) = Stream::channels(Context::default(), Values::new());
        let pipe = Endpoint {
            name: format!("Action75PreviewTest-{}", std::process::id()),
            pid: std::process::id(),
        };
        let server = crate::pipe_client::test_server::spawn_script(
            pipe.name.clone(),
            vec![Some(json!({"ok":true})); 5],
            |_| {},
        );
        stream.settings(Map::from_iter([("value".into(), json!(2))]));
        stream.hit(0.25, 1.8, "");
        let state = stream.0.clone();
        let pid = pipe.pid;
        let worker = thread::spawn(move || control(&pipe, "silk-nebula", &state, requests));
        let events = server.join().unwrap();
        drop(stream);
        worker.join().unwrap().unwrap();
        assert!(events.iter().all(|r| r["expectedPlayerPid"] == pid));
        assert_eq!(events[1]["action"], "selectPack");
        assert_eq!(events[2]["action"], "previewPackSettings");
        assert_eq!(events[2]["values"]["value"], 2);
        assert_eq!(events[3]["x"], 0.25);
        assert_eq!(events[3]["y"], 1.0);
        assert_eq!(events[3]["down"], true);
        assert_eq!(events[4]["down"], false);
    }

    #[cfg(windows)]
    fn next_frame(stream: &Stream) -> ColorImage {
        let deadline = Instant::now() + Duration::from_secs(40);
        loop {
            assert!(stream.error().is_none(), "{:?}", stream.error());
            if let Some(frame) = stream.take_frame() {
                assert_eq!(frame.size, [768, 288]);
                return frame;
            }
            assert!(Instant::now() < deadline, "no preview frame received");
            thread::sleep(Duration::from_millis(10));
        }
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "requires ACTION75_PREVIEW_TEST_ROOT with a native player and silk-nebula pack"]
    fn disconnected_live_frames_use_latest_edit_for_first_isolated_frame() {
        use std::{
            ffi::c_void,
            io::Write,
            os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle},
        };
        use windows::{Win32::System::Threading::CreateMutexW, core::PCWSTR};

        #[link(name = "kernel32")]
        unsafe extern "system" {
            fn CreateFileMappingW(
                file: *mut c_void,
                attributes: *const c_void,
                protect: u32,
                high: u32,
                low: u32,
                name: *const u16,
            ) -> *mut c_void;
        }
        let root = std::env::var_os("ACTION75_PREVIEW_TEST_ROOT").unwrap();
        let root = Path::new(&root);
        let pid = std::process::id();
        // Publish one blue frame, then disconnect at the first watch renewal.
        // Only the private renderer has access to the red/green settings.
        let name = format!("Local\\Action75Frame-Test-{pid}");
        let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<_>>();
        let mut file = tempfile::tempfile().unwrap();
        file.write_all(&1u32.to_le_bytes()).unwrap();
        file.write_all(ColorImage::filled([768, 288], Color32::BLUE).as_raw())
            .unwrap();
        // Both named objects own their handles for the lifetime of the test.
        let (_map, _mutex) = unsafe {
            const PAGE_READONLY: u32 = 2;
            let map = CreateFileMappingW(
                file.as_raw_handle(), std::ptr::null(), PAGE_READONLY, 0, 0, wide(&name).as_ptr(),
            );
            assert!(!map.is_null());
            let map = OwnedHandle::from_raw_handle(map);
            let guard = wide(&format!("{name}-guard"));
            let mutex = CreateMutexW(None, false, PCWSTR(guard.as_ptr())).unwrap();
            (map, OwnedHandle::from_raw_handle(mutex.0))
        };
        let player = crate::pipe_client::test_server::spawn_script(
            crate::runtime_identity::installation_endpoint(root).unwrap(),
            vec![Some(json!({"ok":true, "result":{"mapping":name}})), None],
            |_| {},
        );
        let solid = |color: [u8; 3]| {
            serde_json::from_value(json!({
                "backgroundStyle":1, "backgroundColor":color, "foregroundOpacity":0
            })).unwrap()
        };
        let stream = Stream::with_source(
            root, "silk-nebula", solid([255, 0, 0]), Context::default(), Source::SharedFrames(pid),
        );
        assert_eq!(next_frame(&stream)[(0, 0)], Color32::BLUE);
        stream.settings(solid([0, 255, 0]));
        let first = next_frame(&stream);
        drop(stream);
        drain_on_exit();
        for request in player.join().unwrap() {
            assert_eq!(request["action"], "watchPreview");
            assert_eq!(request["expectedPlayerPid"], pid);
        }
        assert_eq!(first[(0, 0)], Color32::GREEN);
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "requires ACTION75_PREVIEW_TEST_ROOT with a native player and silk-nebula pack"]
    fn isolated_player_renders_before_and_after_input() {
        let root = std::env::var_os("ACTION75_PREVIEW_TEST_ROOT").unwrap();
        let root = Path::new(&root);
        let saved = root.join("data/native-player.json");
        let before = std::fs::read(&saved).ok();
        let stream = Stream::start(root, "silk-nebula", Values::new(), Context::default());
        let state = Arc::downgrade(&stream.0);
        let first = next_frame(&stream);
        stream.hit(0.32, 0.65, "");
        stream.key(0., 0., "Space", true);
        stream.key(0., 0., "Space", false);
        stream.settings(Map::from_iter([("backgroundOpacity".into(), json!(45))]));
        thread::sleep(Duration::from_millis(300));
        assert_ne!(first.as_raw(), next_frame(&stream).as_raw());
        drop(stream);
        let deadline = Instant::now() + Duration::from_secs(4);
        while state.upgrade().is_some() {
            assert!(Instant::now() < deadline, "preview failed to stop");
            thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(before, std::fs::read(saved).ok());
    }
}
