//! The on-screen renderer publishes only its final wallpaper target. Neither
//! the monitor nor other applications are captured. No preview GPU is needed.
use super::*;
use std::ffi::c_void;

type Handle = *mut c_void;
const WIDTH: usize = 768;
const HEIGHT: usize = 288;
const BYTES: usize = WIDTH * HEIGHT * 4;
#[link(name = "kernel32")]
unsafe extern "system" {
    fn OpenFileMappingW(access: u32, inherit: i32, name: *const u16) -> Handle;
    fn MapViewOfFile(handle: Handle, access: u32, hi: u32, lo: u32, bytes: usize) -> *const u8;
    fn UnmapViewOfFile(view: *const u8) -> i32;
    fn OpenMutexW(access: u32, inherit: i32, name: *const u16) -> Handle;
    fn ReleaseMutex(handle: Handle) -> i32;
    fn WaitForSingleObject(handle: Handle, ms: u32) -> u32;
    fn CloseHandle(handle: Handle) -> i32;
}

// v1 = sequence + pixels. v2 appends a revocable lease, the source epoch,
// settings revision and submitted frame number. No variable-length fields.
const LEASE: usize = 4 + BYTES;
const V2_BYTES: usize = LEASE + 28;

pub(super) struct View {
    map: Handle,
    guard: Handle,
    data: *const u8,
    last: u32,
    submitted: u64,
    abandoned: bool,
    stamp: Option<(u64, u64)>,
}

// The mapped view and kernel handles are process-wide. Shared.live serializes
// their use/drop. Mutex acquisition and release always occur in the same call.
unsafe impl Send for View {}

impl Drop for View {
    fn drop(&mut self) {
        unsafe {
            if !self.data.is_null() { UnmapViewOfFile(self.data); }
            if !self.map.is_null() { CloseHandle(self.map); }
            if !self.guard.is_null() { CloseHandle(self.guard); }
        }
    }
}

// Live leases are opaque even if the publisher leaves arbitrary alpha.
// Mask a whole RGBA word so the size-optimized build can use packed loads
// and stores. The pipe path still preserves premultiplied alpha.
fn opaque_pixels(bytes: &[u8]) -> Vec<Color32> {
    let (pixels, tail) = bytes.as_chunks::<4>();
    debug_assert!(tail.is_empty());
    pixels
        .iter()
        .map(|&rgba| {
            let [r, g, b, a] = (u32::from_le_bytes(rgba) | 0xff00_0000).to_le_bytes();
            Color32::from_rgba_premultiplied(r, g, b, a)
        })
        .collect()
}

impl View {
    fn open(name: &str, stamp: Option<(u64, u64)>) -> Option<Self> {
        if !name.starts_with("Local\\Action75Frame-") || name.contains('\0') { return None; }
        let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<_>>();
        // FILE_MAP_READ only. Map exactly the checked, fixed-size wire layout.
        unsafe {
            let mut view = Self {
                map: OpenFileMappingW(4, 0, wide(name).as_ptr()),
                guard: OpenMutexW(0x00100001, 0, wide(&format!("{name}-guard")).as_ptr()),
                data: std::ptr::null(),
                last: 0,
                submitted: 0,
                abandoned: false,
                stamp,
            };
            if view.map.is_null() || view.guard.is_null() { return None; }
            let bytes = if stamp.is_some() { V2_BYTES } else { LEASE };
            view.data = MapViewOfFile(view.map, 4, 0, 0, bytes);
            if view.data.is_null() || !view.valid() { return None; }
            Some(view)
        }
    }

    fn sequence(&self) -> u32 {
        unsafe { (*self.data.cast::<std::sync::atomic::AtomicU32>()).load(Ordering::Acquire) }
    }

    pub(super) fn valid(&self) -> bool {
        if self.abandoned { return false; }
        let Some((epoch, revision)) = self.stamp else {
            return self.last == 0 || self.sequence() != 0;
        };
        // Immutable identity, initialized before the writer publishes live=2.
        unsafe {
            let lease = self.data.add(LEASE);
            (*lease.cast::<std::sync::atomic::AtomicU32>()).load(Ordering::Acquire) == 2
                && lease.add(4).cast::<u64>().read() == epoch
                && lease.add(12).cast::<u64>().read() == revision
        }
    }

    // The mapping itself is the latest-only mailbox. Never copy on a timer
    // while the UI is occupied, or wait for a publisher on the UI thread.
    pub(super) fn take(&mut self) -> Option<ColorImage> {
        if !self.valid() || self.sequence() == self.last { return None; }
        unsafe {
            match WaitForSingleObject(self.guard, 0) {
                0 => {}
                128 => {
                    self.abandoned = true;
                    ReleaseMutex(self.guard);
                    return None;
                }
                _ => return None,
            }
            let seq = self.sequence();
            let submitted = self.stamp.map(|_| self.data.add(LEASE + 20).cast::<u64>().read());
            let image = if seq != 0 && seq != self.last && self.valid()
                && submitted.is_none_or(|n| n > self.submitted)
            {
                let bytes = std::slice::from_raw_parts(self.data.add(4), BYTES);
                Some(ColorImage::new([WIDTH, HEIGHT], opaque_pixels(bytes)))
            } else { None };
            ReleaseMutex(self.guard);
            if seq != 0 && self.valid() {
                self.last = seq;
                if let Some(value) = submitted { self.submitted = self.submitted.max(value); }
                image
            } else {
                None
            }
        }
    }
}

pub(super) fn run(root: &Path, id: &str, pid: u32, source: Source, state: &Shared, requests: &Receiver<()>) -> Completion {
    let stamp = match source {
        Source::ConfirmedFrames { epoch, revision, .. } => Some((epoch, revision)),
        _ => None,
    };
    let send = |mut req: Value| {
        req["expectedPlayerPid"] = pid.into();
        req["id"] = id.into();
        if let Some((epoch, revision)) = stamp {
            req["previewEpoch"] = epoch.into();
            req["packSettingsRevision"] = revision.into();
        }
        crate::player_control::command_timeout(root, req, Duration::from_millis(500))
    };
    let watch = |lease: Option<&str>| {
        let mut req = json!({"action":"watchPreview"});
        if let Some(name) = lease { req["mapping"] = name.into(); }
        let result = send(req)?;
        if let Some((epoch, revision)) = stamp
            && (result["previewEpoch"] != epoch || result["packSettingsRevision"] != revision)
        {
            return Err("实机预览来源已变更".to_owned());
        }
        result["mapping"].as_str().map(str::to_owned).ok_or_else(|| "无法连接实机预览".to_owned())
    };
    let name = watch(None)?;
    let view = View::open(&name, stamp).ok_or("无法读取实机画面")?;
    *state.live.lock().unwrap() = Some(view);
    crate::storage::log(root, "INFO", "preview-subscription=connected");
    let mut renew = Instant::now();
    let mut held: Option<Target> = None;
    let gesture = |target: &Target, down| {
        let mut req = target.request(down);
        req["action"] = "previewGesture".into();
        req["mapping"] = name.clone().into();
        let _ = send(req);
    };
    while !state.closed.load(Ordering::Acquire) {
        if renew.elapsed() >= Duration::from_millis(800) {
            if watch(Some(&name))? != name {
                return Err("实机预览已断开".into());
            }
            if state.live.lock().unwrap().as_ref().is_none_or(|v| v.sequence() == 0) {
                return Err("等待实机首帧超时".into());
            }
            renew = Instant::now();
        }
        let inputs = std::mem::take(&mut state.pending.lock().unwrap().inputs);
        for input in inputs {
            if let Some(old) = held.take() { gesture(&old, false); }
            match input {
                Input::Key(target, true) => {
                    gesture(&target, true);
                    held = Some(target);
                }
                Input::Tap(target) => {
                    gesture(&target, true);
                    gesture(&target, false);
                }
                _ => {}
            }
        }
        let pending = {
            let live = state.live.lock().unwrap();
            let view = live.as_ref().ok_or("预览已关闭")?;
            if !view.valid() { return Err("预览来源已过期".into()); }
            view.sequence() != view.last
        };
        if pending { state.ctx.request_repaint(); }
        let _ = requests.recv_timeout(UPDATE_INTERVAL);
    }
    if let Some(old) = held { gesture(&old, false); }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use windows::{Win32::System::Threading::CreateMutexW, core::PCWSTR};

    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn CreateFileMappingW(
            file: Handle, attributes: *const c_void, protect: u32,
            high: u32, low: u32, name: *const u16,
        ) -> Handle;
    }

    #[test]
    fn live_pixels_preserve_rgb_and_override_every_alpha_value() {
        let bytes: Vec<_> = (0..=u8::MAX)
            .flat_map(|a| [a.rotate_left(1), !a, a.wrapping_add(9), a])
            .collect();
        let expected: Vec<_> = bytes
            .chunks_exact(4)
            .map(|p| Color32::from_rgb(p[0], p[1], p[2]))
            .collect();
        assert_eq!(opaque_pixels(&bytes), expected);
    }

    #[test]
    fn slow_subscriber_pulls_latest_confirmed_frame_and_rejects_revoked_or_replayed_pixels() {
        let root = tempfile::tempdir().unwrap();
        let pid = std::process::id();
        let name = format!("Local\\Action75Frame-Confirmed-{pid}");
        let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<_>>();
        let file = tempfile::tempfile().unwrap();
        file.set_len(V2_BYTES as u64).unwrap();
        let mut data = unsafe { memmap2::MmapMut::map_mut(&file).unwrap() };
        let (_mapping, mutex) = unsafe {
            let map = CreateFileMappingW(
                file.as_raw_handle(), std::ptr::null(), 2, 0, 0, wide(&name).as_ptr(),
            );
            assert!(!map.is_null());
            let guard = CreateMutexW(
                None, false, PCWSTR(wide(&format!("{name}-guard")).as_ptr()),
            ).unwrap();
            (OwnedHandle::from_raw_handle(map), OwnedHandle::from_raw_handle(guard.0))
        };
        data[LEASE..LEASE+4].copy_from_slice(&2u32.to_le_bytes());
        data[LEASE+4..LEASE+12].copy_from_slice(&41u64.to_le_bytes());
        data[LEASE+12..LEASE+20].copy_from_slice(&9u64.to_le_bytes());
        assert!(View::open(&name, Some((42, 9))).is_none());
        assert!(View::open(&name, Some((41, 8))).is_none());
        let server = crate::pipe_client::test_server::spawn_script(
            crate::runtime_identity::installation_endpoint(root.path()).unwrap(),
            vec![Some(json!({"ok":true,"result":{"mapping":name,"previewEpoch":41,
                "packSettingsRevision":9}}))], |_| {},
        );
        let stream = Stream::with_source(root.path(), "demo", Values::new(), Context::default(),
            Source::ConfirmedFrames { pid, epoch: 41, revision: 9 });
        let publish = |data: &mut [u8], seq: u32, submitted: u64| {
            assert_eq!(unsafe { WaitForSingleObject(mutex.as_raw_handle(), 500) }, 0);
            data[..4].copy_from_slice(&seq.to_le_bytes());
            data[4..8].copy_from_slice(&[seq as u8, 2, 3, 0]);
            data[LEASE+20..].copy_from_slice(&submitted.to_le_bytes());
            assert_ne!(unsafe { ReleaseMutex(mutex.as_raw_handle()) }, 0);
        };
        for n in 1..=100 { publish(&mut data, n, n as u64); }
        let request = &server.join().unwrap()[0];
        assert_eq!(request["previewEpoch"], 41);
        assert_eq!(request["packSettingsRevision"], 9);
        assert_eq!(request["expectedPlayerPid"], pid);
        let deadline = Instant::now() + Duration::from_secs(2);
        let latest = loop {
            if let Some(frame) = stream.take_frame() { break frame; }
            assert!(Instant::now() < deadline && stream.error().is_none(), "{:?}", stream.error());
            thread::sleep(Duration::from_millis(1));
        };
        assert_eq!(latest[(0, 0)], Color32::from_rgb(100, 2, 3));
        assert!(stream.is_live());
        assert!(stream.take_frame().is_none());
        publish(&mut data, 101, 99);
        assert!(stream.take_frame().is_none(), "older submitted frame was replayed");
        publish(&mut data, 102, 103);
        assert_eq!(stream.take_frame().unwrap()[(0, 0)].r(), 102);
        publish(&mut data, 103, 104);
        // If the producer exits in the middle of changing a frame, there
        // will be no live=0 tombstone. Never accept the unlocked remnants.
        let mut interrupted = View::open(&name, Some((41, 9))).unwrap();
        let guard = mutex.as_raw_handle() as usize;
        thread::spawn(move || {
            assert_eq!(unsafe { WaitForSingleObject(guard as Handle, 500) }, 0);
        }).join().unwrap();
        assert!(interrupted.take().is_none());
        assert!(interrupted.take().is_none(), "abandoned pixels survived a second poll");
        unsafe { (*data.as_mut_ptr().add(LEASE).cast::<std::sync::atomic::AtomicU32>())
            .store(0, Ordering::Release); }
        assert!(stream.take_frame().is_none());
        assert!(stream.error().is_some());
        assert!(!stream.is_live());
        drop(stream);
        drain_on_exit();
    }
}
