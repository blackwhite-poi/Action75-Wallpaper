use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::{
    fs::File,
    io::Read,
    path::Path,
    process::Child,
    thread,
    time::{Duration, Instant},
};

#[derive(Clone, Serialize, Deserialize)]
pub(super) struct Playback {
    pack: String,
    revision: Option<String>,
    paused: Option<bool>,
    visible: Option<bool>,
    output_ready: bool,
    monitor: Option<String>,
}

impl Playback {
    pub(super) fn capture(status: &Value) -> Option<Self> {
        let mut pack = status["packId"].as_str()?;
        if pack.is_empty() {
            pack = status["deferredWallpaperId"].as_str().unwrap_or("");
        }
        Some(Self {
            pack: pack.to_owned(),
            revision: status["importedRevision"].as_str().filter(|id| !id.is_empty()).map(str::to_owned),
            paused: status["paused"].as_bool(),
            visible: status["visible"].as_bool(),
            output_ready: status["outputReady"] == true,
            monitor: status["monitorDevice"].as_str().filter(|id| !id.is_empty()).map(str::to_owned),
        })
    }

    pub(super) fn legacy(directory: &Path, headless: bool) -> Option<Self> {
        let mut bytes = Vec::new();
        File::open(directory.join("native-player.json")).ok()?
            .take(64 * 1024 + 1).read_to_end(&mut bytes).ok()?;
        if bytes.len() > 64 * 1024 {
            return None;
        }
        let saved: Value = serde_json::from_slice(bytes.strip_prefix(&[0xef, 0xbb, 0xbf]).unwrap_or(&bytes)).ok()?;
        let mut expected = Self::capture(&saved)?;
        expected.output_ready = !headless && !expected.pack.is_empty() && expected.visible != Some(false);
        Some(expected)
    }
}

pub(super) fn check_playback(expected: Option<&Playback>, status: &Value) -> Result<(), String> {
    if status["running"] != true {
        return Err("更新后未确认播放器正在运行".into());
    }
    let Some(expected) = expected else {
        // Older handoffs can lack both a saved selection and a settings file.
        if let Some(error) = status["error"].as_str().filter(|error| !error.is_empty()) {
            return Err(format!("更新后播放器报告错误：{error}"));
        }
        return Ok(());
    };
    if expected.paused.is_some_and(|v| status["paused"] != v)
        || expected.visible.is_some_and(|v| status["visible"] != v)
    {
        return Err("更新后播放暂停或显示状态与原会话不一致".into());
    }
    let deferred = !expected.pack.is_empty()
        && status["monitorConnected"] == false
        && status["deferredWallpaperId"] == expected.pack;
    if deferred && !expected.output_ready && status["packId"] == "" {
        return Ok(()); // The original session was already waiting for this screen.
    }
    if expected.output_ready && !expected.pack.is_empty() && (status["outputReady"] != true
        || expected.monitor.as_ref().is_some_and(|m| status["monitorDevice"] != m.as_str()))
    {
        return Err(format!("更新后未恢复原键盘屏输出，{}",
            status["monitorError"].as_str().unwrap_or("请检查设备连接")));
    }
    if status["packId"] != expected.pack
        || expected.revision.as_ref().is_some_and(|r| status["importedRevision"] != r.as_str())
    {
        return Err(format!("更新后未恢复原壁纸 {}，{}", expected.pack,
            status["error"].as_str().unwrap_or("壁纸或导入版本发生变化")));
    }
    Ok(())
}

pub(super) fn confirm(
    child: &mut Child,
    timeout: Duration,
    mut status: impl FnMut(Duration) -> Result<Option<u32>, String>,
) -> Result<(), String> {
    let mut pending = PendingRestore {
        child,
        confirmed: false,
    };
    let deadline = Instant::now() + timeout;
    loop {
        if let Some(result) = pending.child.try_wait().map_err(|e| e.to_string())? {
            return Err(format!("恢复播放器失败（{result}）"));
        }
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err("恢复播放器超时".into());
        }
        let observed = status(remaining)?;
        if Instant::now() >= deadline {
            return Err("恢复播放器超时".into());
        }
        if let Some(pid) = observed {
            if pid == pending.child.id() {
                if let Some(result) = pending.child.try_wait().map_err(|e| e.to_string())? {
                    return Err(format!("恢复播放器失败（{result}）"));
                }
                pending.confirmed = true;
                return Ok(());
            }
            return Err("恢复期间播放器实例已发生变化".into());
        }
        thread::sleep(
            deadline
                .saturating_duration_since(Instant::now())
                .min(Duration::from_millis(100)),
        );
    }
}

// A failed restore must not leave an unconfirmed player behind. The stored
// Child handle identifies only the process created by this restoration attempt.
struct PendingRestore<'a> {
    child: &'a mut Child,
    confirmed: bool,
}

impl Drop for PendingRestore<'_> {
    fn drop(&mut self) {
        if !self.confirmed && self.child.try_wait().ok().flatten().is_none() {
            if self.child.kill().is_ok() {
                let _ = self.child.wait();
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn update_checks_actual_wallpaper_not_just_the_ready_process() {
        let status = json!({"running":true,"packId":"paint","importedRevision":"a",
            "visible":true,"paused":true,"outputReady":true,"monitorDevice":"SCREEN2"});
        let expected = Playback::capture(&status).unwrap();
        assert!(check_playback(Some(&expected), &status).is_ok());
        for (key, value) in [
            ("running", json!(false)), ("paused", json!(false)), ("visible", json!(false)),
            ("packId", json!("fallback")), ("packId", json!("")), ("importedRevision", json!("b")),
            ("outputReady", json!(false)), ("monitorDevice", json!("SCREEN1")),
        ] {
            let mut changed = status.clone();
            changed[key] = value;
            assert!(check_playback(Some(&expected), &changed).is_err(), "{key}");
        }
        let detached = json!({"running":true,"paused":true,"visible":true,"monitorConnected":false,
            "deferredWallpaperId":"paint","packId":"","outputReady":false});
        assert!(check_playback(Some(&expected), &detached).is_err());
        assert!(check_playback(Playback::capture(&detached).as_ref(), &detached).is_ok());
        let stopped = json!({"running":true,"paused":false,"visible":false,"packId":"","outputReady":false});
        assert!(check_playback(Playback::capture(&stopped).as_ref(), &stopped).is_ok());
    }

    #[test]
    fn old_update_handoff_accepts_absent_fields_and_uses_saved_state_if_available() {
        let resume: super::super::Resume = serde_json::from_value(json!({
            "pid":123, "state":null, "pipe":null, "headless":false, "hardware":false
        })).unwrap();
        assert!(resume.playback.is_none());
        let tmp = tempfile::tempdir().unwrap();
        assert!(Playback::legacy(tmp.path(), false).is_none());
        let status = json!({"running":true,"packId":"sky","paused":true,"visible":true,"outputReady":false});
        assert!(check_playback(None, &status).is_ok());
        std::fs::write(tmp.path().join("native-player.json"), br#"{"packId":"sky","paused":true}"#).unwrap();
        assert!(check_playback(Playback::legacy(tmp.path(), true).as_ref(), &status).is_ok());
        assert!(check_playback(Playback::legacy(tmp.path(), false).as_ref(), &status).is_err());
        assert!(check_playback(Playback::legacy(tmp.path(), true).as_ref(),
            &json!({"running":true,"packId":"","error":"not found","paused":true})).is_err());
    }
    #[cfg(windows)]
    use std::os::windows::process::CommandExt;
    use std::process::{Command, Stdio};

    struct Fixture(Child);
    impl Fixture {
        fn start() -> Self {
            let mut command = Command::new(std::env::current_exe().unwrap());
            command
                .args(["--ignored", "--nocapture", "restore_child_fixture"])
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            #[cfg(windows)]
            command.creation_flags(0x08000000);
            Self(command.spawn().unwrap())
        }
    }
    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = self.0.kill();
            let _ = self.0.wait();
        }
    }

    #[test]
    #[ignore = "child-process fixture; started only by restore tests"]
    fn restore_child_fixture() {
        thread::sleep(Duration::from_secs(30));
    }

    #[test]
    fn failed_restore_reaps_only_its_own_child() {
        for failure in ["读取超时", "播放器权限不匹配（5）"] {
            let mut fixture = Fixture::start();
            let mut unrelated = Fixture::start();
            let result = confirm(&mut fixture.0, Duration::from_millis(50), |_| {
                Err(failure.into())
            });
            assert_eq!(result, Err(failure.into()));
            assert!(
                fixture.0.try_wait().unwrap().is_some(),
                "failed restore left its spawned player running"
            );
            assert!(unrelated.0.try_wait().unwrap().is_none());
        }
    }

    #[test]
    fn unready_or_replaced_restore_reaps_its_child() {
        for replaced in [false, true] {
            let mut fixture = Fixture::start();
            let other = fixture.0.id().wrapping_add(1);
            assert!(
                confirm(&mut fixture.0, Duration::from_millis(20), |_| {
                    Ok(replaced.then_some(other))
                })
                .is_err()
            );
            assert!(fixture.0.try_wait().unwrap().is_some());
        }
    }

    #[test]
    fn expired_restore_does_not_start_another_status_request() {
        let mut fixture = Fixture::start();
        let start = Instant::now();
        let mut requests = 0;
        assert!(
            confirm(&mut fixture.0, Duration::from_millis(15), |remaining| {
                requests += 1;
                thread::sleep(remaining);
                Ok(None)
            })
            .is_err()
        );
        assert_eq!(requests, 1);
        assert!(start.elapsed() < Duration::from_millis(500));
        assert!(fixture.0.try_wait().unwrap().is_some());
    }

    #[test]
    fn late_confirmation_cannot_keep_a_failed_restore_running() {
        let mut fixture = Fixture::start();
        let pid = fixture.0.id();
        assert!(
            confirm(&mut fixture.0, Duration::from_millis(5), |_| {
                thread::sleep(Duration::from_millis(15));
                Ok(Some(pid))
            })
            .is_err()
        );
        assert!(fixture.0.try_wait().unwrap().is_some());
    }

    #[test]
    fn confirmed_restore_keeps_the_exact_child_running() {
        let mut fixture = Fixture::start();
        let pid = fixture.0.id();
        assert!(
            confirm(&mut fixture.0, Duration::from_millis(50), |remaining| {
                assert!(!remaining.is_zero());
                assert!(remaining <= Duration::from_millis(50));
                Ok(Some(pid))
            })
            .is_ok()
        );
        assert!(fixture.0.try_wait().unwrap().is_none());
    }
}
