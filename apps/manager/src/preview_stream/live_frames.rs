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

struct View {
    map: Handle,
    guard: Handle,
    data: *const u8,
    last: u32,
}

impl Drop for View {
    fn drop(&mut self) {
        unsafe {
            if !self.data.is_null() { UnmapViewOfFile(self.data); }
            if !self.map.is_null() { CloseHandle(self.map); }
            if !self.guard.is_null() { CloseHandle(self.guard); }
        }
    }
}

impl View {
    fn open(name: &str) -> Option<Self> {
        if !name.starts_with("Local\\Action75Frame-") || name.contains('\0') { return None; }
        let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<_>>();
        // FILE_MAP_READ only. Map exactly the checked, fixed-size wire layout.
        unsafe {
            let mut view = Self {
                map: OpenFileMappingW(4, 0, wide(name).as_ptr()),
                guard: OpenMutexW(0x00100001, 0, wide(&format!("{name}-guard")).as_ptr()),
                data: std::ptr::null(),
                last: 0,
            };
            if view.map.is_null() || view.guard.is_null() { return None; }
            view.data = MapViewOfFile(view.map, 4, 0, 0, BYTES + 4);
            if view.data.is_null() { return None; }
            Some(view)
        }
    }

    fn update(&mut self, frame: &mut ColorImage) -> bool {
        // Never wait for a writer. A duplicate sequence needs no UI upload.
        unsafe {
            if !matches!(WaitForSingleObject(self.guard, 0), 0 | 128) { return false; }
            let seq = self.data.cast::<u32>().read_volatile();
            let changed = seq != self.last && seq != 0;
            if changed {
                std::ptr::copy_nonoverlapping(self.data.add(4), frame.as_raw_mut().as_mut_ptr(), BYTES);
                self.last = seq;
            }
            ReleaseMutex(self.guard);
            changed
        }
    }
}

pub(super) fn run(root: &Path, id: &str, pid: u32, state: &Shared, requests: &Receiver<()>) -> Completion {
    let send = |mut req: Value| {
        req["expectedPlayerPid"] = pid.into();
        req["id"] = id.into();
        crate::player_control::command_timeout(root, req, Duration::from_millis(500))
    };
    let watch = || {
        let result = send(json!({"action":"watchPreview"}))?;
        result["mapping"].as_str().map(str::to_owned).ok_or_else(|| "无法连接实机预览".to_owned())
    };
    let mut name = watch()?;
    let mut view = View::open(&name).ok_or("无法读取实机画面")?;
    let blank = || ColorImage::filled([WIDTH, HEIGHT], Color32::TRANSPARENT);
    let mut frame = blank();
    let mut renew = Instant::now();
    let mut held: Option<Target> = None;
    let gesture = |target: &Target, down| {
        let mut req = target.request(down);
        req["action"] = "previewGesture".into();
        let _ = send(req);
    };
    while !state.closed.load(Ordering::Acquire) {
        if renew.elapsed() >= Duration::from_millis(800) {
            let new_name = watch()?;
            if new_name != name {
                view = View::open(&new_name).ok_or("实机预览已断开")?;
                name = new_name;
            } else if view.last == 0 && renew.elapsed() >= Duration::from_millis(800) {
                return Err("等待实机首帧超时".into());
            }
            renew = Instant::now();
        }
        let inputs = {
            let mut pending = state.pending.lock().unwrap();
            pending.values.take(); // The normal settings path already updated the player.
            std::mem::take(&mut pending.inputs)
        };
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
        if view.update(&mut frame) {
            // Opaque flip chains ignore alpha even when a shader leaves it zero.
            for a in frame.as_raw_mut().iter_mut().skip(3).step_by(4) { *a = 255; }
            let spare = state.frame.lock().unwrap().replace(frame);
            if spare.is_none() { state.ctx.request_repaint(); }
            frame = spare.unwrap_or_else(blank);
        }
        let _ = requests.recv_timeout(UPDATE_INTERVAL);
    }
    if let Some(old) = held { gesture(&old, false); }
    Ok(())
}
