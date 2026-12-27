use super::{identity, win};
use crate::update_install::{Resume, status};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::{
    ffi::OsStr,
    mem::size_of,
    os::windows::{
        ffi::OsStrExt,
        io::{AsRawHandle, FromRawHandle, OwnedHandle},
    },
    path::Path,
    process::Command,
    thread,
    time::{Duration, Instant},
};
use windows::{
    Win32::{
        Foundation::{HANDLE, WAIT_OBJECT_0, WAIT_TIMEOUT},
        Security::{
            ACL, ACL_REVISION, AddAccessAllowedAce, CreateRestrictedToken, CreateWellKnownSid,
            DISABLE_MAX_PRIVILEGE, EqualSid, GetSidSubAuthority, GetSidSubAuthorityCount,
            GetTokenInformation, InitializeAcl, LUA_TOKEN, PSID, SID_AND_ATTRIBUTES,
            SetTokenInformation, TOKEN_ADJUST_DEFAULT, TOKEN_ASSIGN_PRIMARY, TOKEN_DEFAULT_DACL,
            TOKEN_DUPLICATE, TOKEN_MANDATORY_LABEL, TOKEN_OWNER, TOKEN_QUERY, TOKEN_USER,
            TokenDefaultDacl, TokenElevation, TokenIntegrityLevel, TokenOwner, TokenUser,
            WinLocalSystemSid, WinMediumLabelSid,
        },
        System::Threading::{
            CREATE_NO_WINDOW, CREATE_SUSPENDED, CreateProcessAsUserW, CreateProcessW,
            DeleteProcThreadAttributeList, EXTENDED_STARTUPINFO_PRESENT, GetCurrentProcess, GetExitCodeProcess,
            InitializeProcThreadAttributeList, LPPROC_THREAD_ATTRIBUTE_LIST, OpenProcess,
            OpenProcessToken, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS, PROCESS_CREATE_PROCESS,
            PROCESS_INFORMATION, PROCESS_QUERY_LIMITED_INFORMATION, ResumeThread, STARTUPINFOEXW,
            STARTUPINFOW, TerminateProcess, UpdateProcThreadAttribute, WaitForSingleObject,
        },
        UI::WindowsAndMessaging::{GetShellWindow, GetWindowThreadProcessId},
    },
    core::{PCWSTR, PWSTR},
};

fn owned(handle: HANDLE) -> OwnedHandle {
    // Only called with handles returned by successful Win32 calls.
    unsafe { OwnedHandle::from_raw_handle(handle.0) }
}

fn raw(handle: &OwnedHandle) -> HANDLE {
    HANDLE(handle.as_raw_handle())
}

fn token(process: HANDLE) -> windows::core::Result<OwnedHandle> {
    let mut handle = HANDLE::default();
    unsafe { OpenProcessToken(process, TOKEN_QUERY, &mut handle)? };
    Ok(owned(handle))
}

pub(super) fn same_account_ordinary(process: HANDLE) -> Result<bool, String> {
    let verify = || -> windows::core::Result<(bool, bool)> {
        let desktop = token(process)?;
        let current = token(unsafe { GetCurrentProcess() })?;
        let mut elevated = 0u32;
        let mut desktop_user = [0usize; 16];
        let mut current_user = [0usize; 16];
        unsafe {
            GetTokenInformation(
                raw(&desktop),
                TokenElevation,
                Some((&mut elevated as *mut u32).cast()),
                size_of::<u32>() as u32,
                &mut 0,
            )?;
            for (handle, user) in [(&desktop, &mut desktop_user), (&current, &mut current_user)] {
                GetTokenInformation(
                    raw(handle),
                    TokenUser,
                    Some(user.as_mut_ptr().cast()),
                    size_of::<[usize; 16]>() as u32,
                    &mut 0,
                )?;
            }
            let sid = |user: &[usize; 16]| (*user.as_ptr().cast::<TOKEN_USER>()).User.Sid;
            Ok((elevated == 0, EqualSid(sid(&desktop_user), sid(&current_user)).is_ok()))
        }
    };
    let (ordinary, same_account) = verify().map_err(|e| e.to_string())?;
    if !same_account {
        return Err("Windows 桌面使用的是另一个账户，请从该账户的开始菜单正常打开。".into());
    }
    Ok(ordinary)
}

fn desktop_shell() -> Result<Option<OwnedHandle>, String> {
    let mut pid = 0;
    unsafe { GetWindowThreadProcessId(GetShellWindow(), Some(&mut pid)) };
    if pid == 0 {
        return Ok(None);
    }
    let shell = owned(
        unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) }
            .map_err(|e| e.to_string())?,
    );
    if !same_account_ordinary(raw(&shell))? {
        return Ok(None);
    }
    // The shell handle pins its identity while we obtain the parent-process
    // handle. If that access is denied, the same-account fallback still works.
    Ok(unsafe { OpenProcess(PROCESS_CREATE_PROCESS, false, pid) }
        .ok()
        .map(owned))
}

fn restricted_token() -> windows::core::Result<OwnedHandle> {
    let mut current = HANDLE::default();
    let mut restricted = HANDLE::default();
    unsafe {
        OpenProcessToken(
            GetCurrentProcess(),
            TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
            &mut current,
        )?;
        let current = owned(current);
        CreateRestrictedToken(
            raw(&current), LUA_TOKEN | DISABLE_MAX_PRIVILEGE, None, None, None, &mut restricted,
        )?;
    }
    let restricted = owned(restricted);
    let mut user_info = [0usize; 16];
    let mut system_info = [0usize; 16];
    let mut acl_info = [0usize; 32];
    let system = PSID(system_info.as_mut_ptr().cast());
    let acl = acl_info.as_mut_ptr().cast::<ACL>();
    let default_dacl = TOKEN_DEFAULT_DACL { DefaultDacl: acl };
    let mut sid_length = size_of::<[usize; 16]>() as u32;
    let handle = raw(&restricted);
    unsafe {
        GetTokenInformation(
            handle, TokenUser, Some(user_info.as_mut_ptr().cast()),
            size_of::<[usize; 16]>() as u32, &mut 0,
        )?;
        let user = (*user_info.as_ptr().cast::<TOKEN_USER>()).User.Sid;
        let owner = TOKEN_OWNER { Owner: user };
        CreateWellKnownSid(WinLocalSystemSid, None, system, &mut sid_length)?;
        // Some elevated tokens create objects owned by Administrators with no
        // access for the user SID. Rebuild the default ACL for ordinary IPC.
        InitializeAcl(acl, size_of::<[usize; 32]>() as u32, ACL_REVISION)?;
        for sid in [user, system] {
            AddAccessAllowedAce(acl, ACL_REVISION, 0x10000000, sid)?; // GENERIC_ALL
        }
        SetTokenInformation(
            handle, TokenOwner, (&owner as *const TOKEN_OWNER).cast(), size_of::<TOKEN_OWNER>() as u32,
        )?;
        SetTokenInformation(
            handle, TokenDefaultDacl, (&default_dacl as *const TOKEN_DEFAULT_DACL).cast(),
            size_of::<TOKEN_DEFAULT_DACL>() as u32,
        )?;
    }
    // LUA_TOKEN removes administrative group rights. The integrity label is
    // independent and must also be lowered before starting any application code.
    let mut storage = [0usize; 16];
    let sid = PSID(storage.as_mut_ptr().cast());
    let mut length = size_of::<[usize; 16]>() as u32;
    unsafe { CreateWellKnownSid(WinMediumLabelSid, None, sid, &mut length)? };
    let label = TOKEN_MANDATORY_LABEL {
        Label: SID_AND_ATTRIBUTES { Sid: sid, Attributes: 0x20 }, // SE_GROUP_INTEGRITY
    };
    unsafe {
        SetTokenInformation(
            raw(&restricted), TokenIntegrityLevel, (&label as *const TOKEN_MANDATORY_LABEL).cast(),
            size_of::<TOKEN_MANDATORY_LABEL>() as u32 + length,
        )?;
    }
    Ok(restricted)
}

fn verify_child(process: HANDLE) -> Result<(), String> {
    if !same_account_ordinary(process)? {
        return Err("Windows 未能为控制台创建普通权限进程。".into());
    }
    let token = token(process).map_err(|e| e.to_string())?;
    let mut storage = [0usize; 16];
    unsafe {
        GetTokenInformation(
            raw(&token), TokenIntegrityLevel, Some(storage.as_mut_ptr().cast()),
            size_of::<[usize; 16]>() as u32, &mut 0,
        ).map_err(|e| e.to_string())?;
        let sid = (*storage.as_ptr().cast::<TOKEN_MANDATORY_LABEL>()).Label.Sid;
        let count = *GetSidSubAuthorityCount(sid);
        if count == 0 || *GetSidSubAuthority(sid, u32::from(count - 1)) > 0x2000 {
            return Err("控制台进程的完整性级别仍高于普通桌面。".into());
        }
    }
    Ok(())
}

struct Attributes(LPPROC_THREAD_ATTRIBUTE_LIST);
impl Drop for Attributes {
    fn drop(&mut self) {
        unsafe { DeleteProcThreadAttributeList(self.0) };
    }
}

struct Launch {
    process: OwnedHandle,
    thread: OwnedHandle,
}

impl Launch {
    fn suspended(shell: Option<&OwnedHandle>, command: &Command) -> Result<Self, String> {
        let wide = |value: &OsStr| value.encode_wide().chain(Some(0)).collect::<Vec<_>>();
        let exe = wide(command.get_program());
        let args = std::iter::once(command.get_program())
            .chain(command.get_args())
            .map(|argument| win::quote(&argument.to_string_lossy()))
            .collect::<Vec<_>>()
            .join(" ");
        let mut line = wide(OsStr::new(&args));
        let directory = command.get_current_dir().map(|path| wide(path.as_os_str()));
        let folder = directory
            .as_ref()
            .map_or(PCWSTR::null(), |path| PCWSTR(path.as_ptr()));
        let mut info = PROCESS_INFORMATION::default();
        if let Some(shell) = shell {
            let parent = raw(shell);
            let mut bytes = 0;
            unsafe {
                let _ = InitializeProcThreadAttributeList(
                    LPPROC_THREAD_ATTRIBUTE_LIST::default(),
                    1,
                    0,
                    &mut bytes,
                );
                let mut storage = vec![0usize; bytes.div_ceil(size_of::<usize>())];
                let list = LPPROC_THREAD_ATTRIBUTE_LIST(storage.as_mut_ptr().cast());
                InitializeProcThreadAttributeList(list, 1, 0, &mut bytes).map_err(|e| e.to_string())?;
                let attributes = Attributes(list);
                UpdateProcThreadAttribute(
                    attributes.0,
                    0,
                    PROC_THREAD_ATTRIBUTE_PARENT_PROCESS as usize,
                    Some((&parent as *const HANDLE).cast()),
                    size_of::<HANDLE>(),
                    None,
                    None,
                )
                .map_err(|e| e.to_string())?;
                let mut startup = STARTUPINFOEXW::default();
                startup.StartupInfo.cb = size_of::<STARTUPINFOEXW>() as u32;
                startup.lpAttributeList = attributes.0;
                // Start from the desktop shell's token and verify the child before running any code.
                CreateProcessW(
                    PCWSTR(exe.as_ptr()),
                    PWSTR(line.as_mut_ptr()),
                    None,
                    None,
                    false,
                    CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                    None,
                    folder,
                    &startup.StartupInfo,
                    &mut info,
                )
                    .map_err(|e| e.to_string())?;
            }
        } else {
            // High-only desktops have no ordinary Explorer token to reuse.
            // Start with a Windows limited-user token from this same account.
            let token = restricted_token().map_err(|e| format!("无法创建受限权限令牌，{e}"))?;
            let startup = STARTUPINFOW {
                cb: size_of::<STARTUPINFOW>() as u32,
                ..Default::default()
            };
            unsafe {
                CreateProcessAsUserW(
                    raw(&token), PCWSTR(exe.as_ptr()), PWSTR(line.as_mut_ptr()), None, None, false,
                    CREATE_SUSPENDED | CREATE_NO_WINDOW, None, folder, &startup, &mut info,
                )
            }
            .map_err(|e| format!("无法用受限权限启动控制台，{e}"))?;
        }
        let child = Self {
            process: owned(info.hProcess),
            thread: owned(info.hThread),
        };
        verify_child(raw(&child.process))?;
        Ok(child)
    }

    fn resume(&self) -> Result<(), String> {
        if unsafe { ResumeThread(raw(&self.thread)) } == u32::MAX {
            return Err(std::io::Error::last_os_error().to_string());
        }
        Ok(())
    }

    fn wait_ready(&self, timeout: Duration) -> Result<(), String> {
        let handle = raw(&self.process);
        match unsafe { WaitForSingleObject(handle, timeout.as_millis() as u32) } {
            WAIT_OBJECT_0 => {
                let mut code = 0;
                unsafe { GetExitCodeProcess(handle, &mut code) }.map_err(|e| e.to_string())?;
                if code == 0 {
                    Ok(())
                } else {
                    Err("普通权限控制台在就绪前退出".into())
                }
            }
            WAIT_TIMEOUT => Err("等待普通权限控制台就绪超时".into()),
            _ => Err(std::io::Error::last_os_error().to_string()),
        }
    }
}

impl Drop for Launch {
    fn drop(&mut self) {
        unsafe {
            let handle = raw(&self.process);
            if WaitForSingleObject(handle, 0) == WAIT_TIMEOUT {
                let _ = TerminateProcess(handle, 1);
                let _ = WaitForSingleObject(handle, 3_000);
            }
        }
    }
}

#[derive(Serialize, Deserialize)]
struct Handoff {
    session: Resume,
    expected: Value,
}

impl Handoff {
    fn check(&self, status: &Value) -> Result<Option<String>, String> {
        // 0.5.3 stored a disconnected selection only in the launch record.
        // Never take a missing expectation from the newly started player.
        if self.expected.get("deferredWallpaperId").is_none()
            && self.expected["packId"] == ""
            && self.expected["outputReady"] == false
            && let Some(id) = self.session.waiting_wallpaper()
        {
            let mut expected = self.expected.clone();
            expected["deferredWallpaperId"] = Value::from(id);
            return check_playback(&expected, status);
        }
        check_playback(&self.expected, status)
    }
}

fn playback_state(status: &Value) -> Value {
    Value::Object(
        [
            "packId",
            "deferredWallpaperId",
            "importedRevision",
            "paused",
            "visible",
            "monitorDevice",
            "deviceGroup",
            "calibrationRevision",
            "exclusiveDisplay",
            "hideKeyboardTaskbar",
            "outputReady",
        ]
        .into_iter()
        .map(|key| (key.to_owned(), status[key].clone()))
        .collect(),
    )
}

fn check_playback(expected: &Value, status: &Value) -> Result<Option<String>, String> {
    if status["running"] != true || status["inputElevated"] != false {
        return Err("未确认普通权限播放器正在运行".into());
    }
    use crate::playback_state::{Playback, Selection};
    let changed = || "普通权限播放器未能恢复原来的播放状态".to_owned();
    // Permission handoff requires an exact device and calibration match. The
    // update path can also read older, incomplete playback records.
    if ["deviceGroup", "calibrationRevision", "exclusiveDisplay", "hideKeyboardTaskbar"]
        .iter().any(|&key| expected[key] != status[key])
    {
        return Err(changed());
    }
    let saved = Playback::for_ordinary(expected).ok_or_else(changed)?;
    let observed = saved.compare(status);
    if !observed.controls_match {
        return Err(changed());
    }
    let detail = |key: &str| status[key].as_str().filter(|text| !text.trim().is_empty());
    let error = detail("error");
    let monitor_error = detail("monitorError");
    let waiting = crate::playback_state::deferred_wallpaper(expected).is_some();
    let missing = match observed.selection {
        Selection::Same => false,
        Selection::Deferred { revision_matches: true } if observed.detached && waiting => false,
        Selection::Deferred { revision_matches: true } if observed.detached && monitor_error.is_some() => true,
        Selection::Missing if !waiting && error.is_some() => true,
        _ => return Err(changed()),
    };
    let screen_lost = observed.detached && monitor_error.is_some();
    if !observed.monitor_matches && !screen_lost {
        return Err(changed());
    }
    let ready = observed.ready.ok_or_else(changed)?;
    if ready != saved.output_ready && (ready || (!missing && monitor_error.is_none())) {
        return Err(changed());
    }
    if !missing && observed.monitor_matches && ready == saved.output_ready {
        return Ok(None);
    }
    let reason = error.into_iter().chain(monitor_error).collect::<Vec<_>>().join("。");
    Ok(Some(format!(
        "普通权限交接完成，壁纸 {} 未能恢复播放或输出，{reason}",
        saved.pack
    )))
}

pub fn restore_playback(root: &Path, encoded: &str) -> Result<(), String> {
    restore_ordinary(root, encoded).inspect_err(|error| crate::storage::log(root, "ERROR", error))
}

fn restore_ordinary(root: &Path, encoded: &str) -> Result<(), String> {
    if win::is_elevated()? {
        return Err("恢复普通权限播放需要以普通权限启动".into());
    }
    let playback: Handoff = serde_json::from_str(encoded).map_err(|e| e.to_string())?;
    // The ordinary controller creates its own player so the wallpaper AppContainer
    // starts with the same process security as a normal launch from the desktop.
    let mut warning = None;
    playback.session.restore_checked(root, |value| {
        let pid = identity(root, value)?;
        let process = win::validate_process(pid, &crate::player(root))?;
        if !process.verify_peer(pid)? {
            return Err("目标播放器仍以管理员权限运行".into());
        }
        warning = playback.check(value)?;
        Ok(())
    })?;
    if let Some(warning) = warning {
        crate::storage::log(root, "WARN", &warning);
    }
    Ok(())
}

/// Start the operational panel from an ordinary process so it can open its
/// own token with the rights needed for the restricted wallpaper trial.
pub fn open_panel(
    root: &Path,
    settings: bool,
    background: bool,
    playback: Option<&str>,
    panel_ready: impl Fn(u32) -> bool,
) -> Result<(), String> {
    if win::is_elevated()? {
        return Err("需要通过普通权限桌面打开控制台".into());
    }
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let mut command = Command::new(exe);
    command.current_dir(root).arg("--root").arg(root);
    if settings {
        command.arg("--settings");
    }
    if background {
        command.arg("--background");
    }
    if let Some(playback) = playback {
        command.arg("--ordinary-playback").arg(playback);
    }
    let mut panel = command.spawn().map_err(|e| e.to_string())?;
    let mut timeout = Duration::from_secs(20);
    if playback.is_some() {
        timeout += crate::player_control::SELECT_LOAD_TIMEOUT;
    }
    let deadline = Instant::now() + timeout;
    loop {
        if let Some(result) = panel.try_wait().map_err(|e| e.to_string())? {
            // A configured background launch exits after the player responds.
            // First-run background launches can still open the setup window.
            if result.success() && (background || (playback.is_none() && panel_ready(0))) {
                return Ok(());
            }
            return Err("普通权限控制台在就绪前退出".into());
        }
        if panel_ready(panel.id()) {
            return Ok(());
        }
        if Instant::now() >= deadline {
            let _ = panel.kill();
            let _ = panel.wait();
            return Err("等待普通权限控制台就绪超时".into());
        }
        thread::sleep(Duration::from_millis(100));
    }
}

/// Called after the original panel releases its single-instance lock.
pub fn reopen(root: &Path, settings: bool, background: bool) -> Result<(), String> {
    let root = std::path::absolute(root).map_err(|e| e.to_string())?;
    let shell = desktop_shell()?;
    let current = status(&root)?;
    let original = current
        .as_ref()
        .filter(|status| status["inputElevated"] == true)
        .map(|status| {
            let pid = identity(&root, status)?;
            if win::validate_process(pid, &crate::player(&root))?.verify_peer(pid)? {
                return Err("播放器权限状态已变化，请重试".into());
            }
            Resume::capture(&root, status).map(|session| Handoff {
                session,
                expected: playback_state(status),
            })
        })
        .transpose()?;
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let mut command = Command::new(exe);
    command
        .current_dir(&root)
        .arg("--ordinary-launcher")
        .arg("--root")
        .arg(&root);
    if settings {
        command.arg("--settings");
    }
    if background {
        command.arg("--background");
    }
    if let Some(original) = &original {
        command
            .arg("--ordinary-playback")
            .arg(serde_json::to_string(original).map_err(|e| e.to_string())?);
    }
    let panel = Launch::suspended(shell.as_ref(), &command)?;
    // This process is elevated. Only the ordinary child may restore a player.
    // The caller reports failures and Launch::drop reclaims a hung launcher.
    let mut timeout = Duration::from_secs(25);
    if let Some(original) = original {
        original.session.stop(&root)?;
        timeout += crate::player_control::SELECT_LOAD_TIMEOUT;
    }
    panel.resume()?;
    panel.wait_ready(timeout)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn playing() -> Value {
        json!({
            "running":true, "inputElevated":false, "packId":"probe", "importedRevision":"v2",
            "paused":true, "visible":false, "monitorDevice":"panel", "deviceGroup":"keyboard",
            "calibrationRevision":8, "exclusiveDisplay":true, "hideKeyboardTaskbar":true,
            "outputReady":true, "monitorConnected":true
        })
    }

    #[test]
    fn ordinary_session_matches_the_saved_playback() {
        crate::playback_state::tests::check_sessions(|before, after| {
            check_playback(&playback_state(before), after).is_ok()
        });
    }

    #[test]
    fn incomplete_handoff_is_not_a_wildcard_for_another_session() {
        let actual = playing();
        for field in ["importedRevision", "paused", "visible", "monitorDevice", "outputReady"] {
            let mut expected = playback_state(&actual);
            expected.as_object_mut().unwrap().remove(field);
            assert!(check_playback(&expected, &actual).is_err(), "{field}");
        }
        // Older ordinary handoffs have no pending id but do contain the
        // active wallpaper, revision and device fields.
        let mut older = playback_state(&actual);
        older.as_object_mut().unwrap().remove("deferredWallpaperId");
        assert_eq!(check_playback(&older, &actual), Ok(None));
    }

    #[test]
    fn ordinary_053_handoff_recovers_the_pending_id_only_from_the_saved_session() {
        let mut waiting = playing();
        waiting["packId"] = json!("");
        waiting["importedRevision"] = json!("");
        waiting["outputReady"] = json!(false);
        waiting["monitorDevice"] = json!("");
        waiting["monitorConnected"] = json!(false);
        waiting["deferredWallpaperId"] = json!("probe");
        let mut legacy = playback_state(&waiting);
        legacy.as_object_mut().unwrap().remove("deferredWallpaperId");
        let serialized = json!({
            "expected": legacy,
            "session": {
                "pid": 1, "headless": false, "hardware": false,
                "playback": {"pack":"probe", "revision":null, "paused":true,
                    "visible":false, "output_ready":false, "monitor":null}
            }
        });
        let previous: Handoff = serde_json::from_value(serialized.clone()).unwrap();
        assert_eq!(previous.check(&waiting), Ok(None));
        waiting["deferredWallpaperId"] = json!("other");
        assert!(previous.check(&waiting).is_err());
        waiting["deferredWallpaperId"] = json!("");
        assert!(previous.check(&waiting).is_err());
        let mut current: Handoff = serde_json::from_value(serialized).unwrap();
        current.expected["deferredWallpaperId"] = json!("");
        waiting["deferredWallpaperId"] = json!("probe");
        assert!(current.check(&waiting).is_err());
    }

    #[test]
    fn failed_wallpaper_retains_the_verified_session_and_original_error() {
        let mut status = playing();
        let expected = playback_state(&status);
        assert_eq!(check_playback(&expected, &status), Ok(None));
        status["packId"] = json!("");
        status["importedRevision"] = json!("");
        for (ready, reason) in [
            (true, "Wallpaper worker operation 2 failed (0x80004005)"),
            (false, "Wallpaper worker timed out; operation=Initialize"),
        ] {
            status["outputReady"] = json!(ready);
            status["error"] = json!(reason);
            let warning = check_playback(&expected, &status).unwrap().unwrap();
            assert!(warning.contains("probe") && warning.contains(reason));
        }
    }

    #[test]
    fn failure_cannot_mask_an_unverified_or_changed_session() {
        let mut failed = playing();
        let expected = playback_state(&failed);
        failed["packId"] = json!("");
        failed["importedRevision"] = json!("");
        failed["error"] = json!("first frame failed");
        for (key, changed) in [
            ("error", json!("  ")),
            ("error", Value::Null),
            ("running", json!(false)),
            ("inputElevated", json!(true)),
            ("inputElevated", Value::Null),
            ("paused", json!(false)),
            ("visible", json!(true)),
            ("exclusiveDisplay", json!(false)),
            ("hideKeyboardTaskbar", json!(false)),
            ("monitorDevice", json!("another")),
            ("deviceGroup", json!("other")),
            ("calibrationRevision", json!(9)),
            ("packId", json!("other")),
            ("importedRevision", json!("v1")),
            ("outputReady", Value::Null),
        ] {
            let mut status = failed.clone();
            status[key] = changed;
            assert!(check_playback(&expected, &status).is_err(), "{key}");
        }
    }

    #[test]
    fn disconnected_startup_only_accepts_the_expected_deferred_wallpaper() {
        let mut status = playing();
        status["importedRevision"] = json!("");
        let expected = playback_state(&status);
        status["packId"] = json!("");
        status["monitorDevice"] = json!("");
        status["monitorConnected"] = json!(false);
        status["outputReady"] = json!(false);
        status["monitorError"] = json!("副屏已断开");
        status["deferredWallpaperId"] = json!("probe");
        assert!(matches!(check_playback(&expected, &status), Ok(Some(_))));
        let managed = playback_state(&playing());
        assert!(check_playback(&managed, &status).is_err());
        for (field, value) in [
            ("deferredWallpaperId", json!("other")),
            ("monitorConnected", json!(true)),
            ("monitorError", Value::Null),
            ("outputReady", json!(true)),
        ] {
            let mut wrong = status.clone();
            wrong[field] = value;
            assert!(check_playback(&expected, &wrong).is_err(), "{field}");
        }
    }

    #[test]
    fn detached_output_requires_a_reported_monitor_error_and_no_replacement() {
        let mut status = playing();
        let expected = playback_state(&status);
        status["outputReady"] = json!(false);
        status["monitorConnected"] = json!(false);
        status["monitorDevice"] = json!("");
        assert!(check_playback(&expected, &status).is_err());
        status["monitorError"] = json!("副屏已断开");
        let warning = check_playback(&expected, &status).unwrap().unwrap();
        assert!(warning.contains("副屏已断开"));
        status["monitorDevice"] = json!("another");
        assert!(check_playback(&expected, &status).is_err());
    }
}

#[cfg(test)]
#[test]
#[ignore = "requires an administrator test process to exercise a high-only desktop"]
fn high_only_desktop_can_start_a_verified_ordinary_process() {
    assert!(win::is_elevated().unwrap());
    let mut command = Command::new(std::env::current_exe().unwrap());
    command.args(["--exact", "game_compat::ordinary::ordinary_child_fixture", "--ignored"]);
    let child = Launch::suspended(None, &command).unwrap();
    child.resume().unwrap();
    child.wait_ready(Duration::from_secs(25)).unwrap();
}

#[cfg(test)]
#[test]
#[ignore = "executed as the restricted child of the administrator test"]
fn ordinary_child_fixture() {
    assert!(!win::is_elevated().unwrap());
    // Captured stdout exercises creation of an anonymous pipe with the new DACL.
    let output = Command::new("cmd.exe").args(["/d", "/c", "echo ordinary"]).output().unwrap();
    assert!(output.status.success());
    assert!(output.stdout.starts_with(b"ordinary"));
}
