use crate as core;
mod ordinary;
use eframe::egui;
pub use ordinary::{open_panel, reopen, restore_playback};
use serde_json::{Value, json};
use std::{
    fs,
    path::{Path, PathBuf},
    sync::mpsc,
    thread,
    time::Duration,
};

fn same_path(a: &Path, b: &Path) -> bool {
    match (fs::canonicalize(a), fs::canonicalize(b)) {
        (Ok(a), Ok(b)) => a.to_string_lossy().to_lowercase() == b.to_string_lossy().to_lowercase(),
        _ => false,
    }
}
fn identity(root: &Path, status: &Value) -> Result<u32, String> {
    let reported = status["runtimeRoot"]
        .as_str()
        .ok_or("播放器未提供目录身份，请先更新播放器")?;
    if !same_path(root, Path::new(reported)) {
        return Err("当前播放器不属于此软件目录".into());
    }
    status["playerPid"]
        .as_u64()
        .and_then(|p| u32::try_from(p).ok())
        .filter(|p| *p != 0 && *p != std::process::id())
        .ok_or_else(|| "播放器进程身份无效".into())
}
pub(crate) fn stop_player(root: &Path) -> Result<(), String> {
    let status = match core::command(root, json!({"action":"status"})) {
        Ok(status) => status,
        Err(error) if error == "播放器未启动" => return Ok(()),
        Err(error) => return Err(error),
    };
    let pid = identity(root, &status)?;
    let process = win::validate_process(pid, &core::player(root))?;
    stop_checked_player(root, &status, pid, &process)
}

fn stop_checked_player(
    root: &Path,
    status: &Value,
    pid: u32,
    process: &win::Process,
) -> Result<(), String> {
    let stop = core::command(root, json!({
        "action":"stop", "expectedPlayerPid":pid, "expectedRuntimeRoot":status["runtimeRoot"]
    }));
    if process.wait(Duration::from_secs(7))? {
        Ok(())
    } else {
        Err(stop.err().unwrap_or_else(|| "原播放器尚未退出，请重试".into()))
    }
}

pub fn is_elevated() -> Result<bool, String> {
    win::is_elevated()
}

const LEGACY_RECOVERY: &str = "--recover-legacy-player";
const MANAGER_EXE: &str = "dist/Action75Manager/Action75Manager.exe";

/// The elevated process performs one stop operation and exits. The existing
/// ordinary manager owns the subsequent player launch.
pub fn legacy_recovery_mode() -> Option<i32> {
    let mut args = std::env::args_os().skip(1);
    if args.next()?.to_str()? != LEGACY_RECOVERY {
        return None;
    }
    let sender = args.next().and_then(|value| value.to_str()?.parse::<u32>().ok());
    if args.next().is_some() {
        return Some(2);
    }
    let run = || -> Result<(), String> {
        let sender = sender.ok_or("无法验证发起修复的控制台")?;
        let exe = std::env::current_exe().map_err(|e| e.to_string())?;
        let root = exe.ancestors().nth(3).ok_or("找不到软件目录")?;
        if !same_path(&exe, &root.join(MANAGER_EXE)) || !win::is_elevated()? {
            return Err("需要从当前安装的控制台授权修复".into());
        }
        stop_legacy_player(root, &exe, sender)
    };
    Some(if run().is_ok() { 0 } else { 2 })
}

fn stop_legacy_player(root: &Path, exe: &Path, sender: u32) -> Result<(), String> {
    let manager = win::validate_process(sender, exe)?;
    if !manager.verify_peer(sender)? {
        return Err("发起修复的控制台必须以普通权限运行".into());
    }
    let Some(status) = core::update_install::status(root)? else {
        return Ok(());
    };
    if status["inputElevated"] != true {
        return Ok(());
    }
    let pid = identity(root, &status)?;
    let process = win::validate_process(pid, &core::player(root))?;
    if process.verify_peer(pid)? {
        return Err("旧版播放器权限状态已变化，请重试".into());
    }
    stop_checked_player(root, &status, pid, &process)
}

pub fn begin_legacy_recovery(
    root: PathBuf,
    ctx: egui::Context,
) -> mpsc::Receiver<Result<(), String>> {
    let (send, receive) = mpsc::channel();
    thread::spawn(move || {
        let result = (|| {
            let exe = std::env::current_exe().map_err(|e| e.to_string())?;
            if !same_path(&exe, &root.join(MANAGER_EXE)) {
                return Err("请从当前安装位置打开 Action75 后重试。".into());
            }
            let process = win::run_as(
                &exe,
                &[LEGACY_RECOVERY.into(), std::process::id().to_string()],
            )?;
            if !process.wait(Duration::from_secs(30))? {
                return Err("等待旧版播放器退出超时，请重试。".into());
            }
            if process.exit_code()? != 0 {
                return Err("无法接管旧版播放器。请从旧版托盘菜单完全退出，再重试。".into());
            }
            Ok(())
        })();
        let _ = send.send(result);
        ctx.request_repaint_of(egui::ViewportId::ROOT);
    });
    receive
}

pub fn begin(
    root: PathBuf,
    ctx: egui::Context,
    enabled: bool,
) -> mpsc::Receiver<Result<(), String>> {
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let result = core::command(&root, json!({"action":"setGameInput","enabled":enabled}))
            .map(|_| ());
        let _ = tx.send(result);
        ctx.request_repaint_of(egui::ViewportId::ROOT);
    });
    rx
}

pub fn input_error(status: &Value) -> Option<&'static str> {
    match status["gameInputError"].as_str()? {
        "" => None,
        "cancelled" => Some("已取消授权，游戏输入兼容未开启。"),
        "componentMissing" | "notInstalled" => Some("当前副本缺少内置的游戏输入组件，请更新软件。"),
        "disconnected" => Some("游戏输入组件已退出，已恢复普通按键响应。"),
        "timeout" => Some("等待游戏输入组件超时，可以重试。"),
        _ => Some("游戏输入组件未能启动，请确认 Action75 键盘已连接。"),
    }
}

pub(crate) mod win {
    use super::*;
    use std::{ffi::OsStr, os::windows::ffi::OsStrExt};
    #[repr(C)]
    struct ShellInfo {
        size: u32,
        mask: u32,
        hwnd: isize,
        verb: *const u16,
        file: *const u16,
        parameters: *const u16,
        directory: *const u16,
        show: i32,
        instance: isize,
        id_list: *mut std::ffi::c_void,
        class: *const u16,
        key: isize,
        hot_key: u32,
        icon: isize,
        process: isize,
    }
    #[link(name = "shell32")]
    unsafe extern "system" {
        fn ShellExecuteExW(info: *mut ShellInfo) -> i32;
    }
    #[link(name = "ole32")]
    unsafe extern "system" {
        fn CoInitializeEx(reserved: *mut std::ffi::c_void, mode: u32) -> i32;
        fn CoUninitialize();
    }
    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn CloseHandle(handle: *mut std::ffi::c_void) -> i32;
        fn GetCurrentProcess() -> isize;
        fn ProcessIdToSessionId(pid: u32, session: *mut u32) -> i32;
        fn OpenProcess(access: u32, inherit: i32, pid: u32) -> isize;
        fn WaitForSingleObject(handle: *mut std::ffi::c_void, ms: u32) -> u32;
        fn GetExitCodeProcess(handle: isize, code: *mut u32) -> i32;
        fn QueryFullProcessImageNameW(
            handle: isize,
            flags: u32,
            buffer: *mut u16,
            size: *mut u32,
        ) -> i32;
    }
    #[link(name = "advapi32")]
    unsafe extern "system" {
        fn OpenProcessToken(process: isize, access: u32, token: *mut isize) -> i32;
        fn GetTokenInformation(
            token: isize,
            class: u32,
            data: *mut u32,
            size: u32,
            returned: *mut u32,
        ) -> i32;
    }
    #[link(name = "bcrypt")]
    unsafe extern "system" {
        fn BCryptGenRandom(algorithm: isize, buffer: *mut u8, size: u32, flags: u32) -> i32;
    }
    pub struct Process(isize);
    impl Drop for Process {
        fn drop(&mut self) {
            unsafe {
                CloseHandle(self.0 as *mut _);
            }
        }
    }
    impl Process {
        pub(super) fn verify_peer(&self, pid: u32) -> Result<bool, String> {
            let (mut caller, mut peer) = (0, 0);
            if unsafe {
                ProcessIdToSessionId(std::process::id(), &mut caller) == 0
                    || ProcessIdToSessionId(pid, &mut peer) == 0
            } {
                return Err(std::io::Error::last_os_error().to_string());
            }
            if caller != peer {
                return Err("目标进程属于其他 Windows 会话".into());
            }
            ordinary::same_account_ordinary(windows::Win32::Foundation::HANDLE(self.0 as *mut _))
        }
        pub fn exit_code(&self) -> Result<u32, String> {
            let mut code = 0;
            if unsafe { GetExitCodeProcess(self.0, &mut code) } == 0 {
                return Err(std::io::Error::last_os_error().to_string());
            }
            Ok(code)
        }
        pub fn wait(&self, time: Duration) -> Result<bool, String> {
            match unsafe {
                WaitForSingleObject(
                    self.0 as *mut _,
                    time.as_millis().min(u32::MAX as u128) as u32,
                )
            } {
                0 => Ok(true),
                258 => Ok(false),
                _ => Err(std::io::Error::last_os_error().to_string()),
            }
        }
    }
    pub fn is_elevated() -> Result<bool, String> {
        let mut token = 0;
        if unsafe { OpenProcessToken(GetCurrentProcess(), 8, &mut token) } == 0 {
            return Err(std::io::Error::last_os_error().to_string());
        }
        let token = Process(token);
        let mut value = 0;
        let mut size = 0;
        if unsafe { GetTokenInformation(token.0, 20, &mut value, 4, &mut size) } == 0 {
            return Err(std::io::Error::last_os_error().to_string());
        }
        Ok(value != 0)
    }
    pub fn random_token() -> Result<String, String> {
        let mut bytes = [0u8; 16];
        if unsafe { BCryptGenRandom(0, bytes.as_mut_ptr(), 16, 2) } < 0 {
            return Err("无法创建操作标识".into());
        }
        Ok(bytes.iter().map(|b| format!("{b:02x}")).collect())
    }
    fn wide(value: &OsStr) -> Vec<u16> {
        value.encode_wide().chain(Some(0)).collect()
    }
    pub fn quote(value: &str) -> String {
        let mut result = String::from("\"");
        let mut slashes = 0;
        for c in value.chars() {
            if c == '\\' {
                slashes += 1;
            } else {
                if c == '"' {
                    result.extend(std::iter::repeat_n('\\', slashes * 2 + 1));
                } else {
                    result.extend(std::iter::repeat_n('\\', slashes));
                }
                result.push(c);
                slashes = 0;
            }
        }
        result.extend(std::iter::repeat_n('\\', slashes * 2));
        result.push('"');
        result
    }
    pub fn run_as(exe: &Path, args: &[String]) -> Result<Process, String> {
        let initialized = unsafe { CoInitializeEx(std::ptr::null_mut(), 6) } >= 0;
        let verb = wide(OsStr::new("runas"));
        let file = wide(exe.as_os_str());
        let params = wide(OsStr::new(
            &args.iter().map(|a| quote(a)).collect::<Vec<_>>().join(" "),
        ));
        let mut info = ShellInfo {
            size: std::mem::size_of::<ShellInfo>() as u32,
            mask: 0x40 | 0x100 | 0x400,
            hwnd: 0,
            verb: verb.as_ptr(),
            file: file.as_ptr(),
            parameters: params.as_ptr(),
            directory: std::ptr::null(),
            show: 1,
            instance: 0,
            id_list: std::ptr::null_mut(),
            class: std::ptr::null(),
            key: 0,
            hot_key: 0,
            icon: 0,
            process: 0,
        };
        let success = unsafe { ShellExecuteExW(&mut info) };
        let error = std::io::Error::last_os_error();
        if initialized {
            unsafe {
                CoUninitialize();
            }
        }
        if success == 0 {
            return Err(if error.raw_os_error() == Some(1223) {
                "已取消管理员授权".into()
            } else {
                error.to_string()
            });
        }
        if info.process == 0 {
            return Err("Windows 未返回管理员进程".into());
        }
        Ok(Process(info.process))
    }
    pub fn validate_process(pid: u32, expected: &Path) -> Result<Process, String> {
        let handle = unsafe { OpenProcess(0x1000 | 0x100000, 0, pid) };
        if handle == 0 {
            return Err(std::io::Error::last_os_error().to_string());
        }
        let process = Process(handle);
        let mut buffer = vec![0u16; 32768];
        let mut size = buffer.len() as u32;
        if unsafe { QueryFullProcessImageNameW(handle, 0, buffer.as_mut_ptr(), &mut size) } == 0 {
            return Err(std::io::Error::last_os_error().to_string());
        }
        let path = PathBuf::from(String::from_utf16_lossy(&buffer[..size as usize]));
        if !same_path(&path, expected) {
            return Err("播放器 PID 对应的程序不属于此目录".into());
        }
        Ok(process)
    }
}


#[cfg(test)]
#[test]
fn windows_argument_quoting_preserves_trailing_slashes_and_quotes() {
    assert_eq!(win::quote(r"D:\My Root\"), r#""D:\My Root\\""#);
    assert_eq!(win::quote("a\"b"), r#""a\"b""#);
}
