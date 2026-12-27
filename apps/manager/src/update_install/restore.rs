use crate::playback_state::{Playback, Selection};
use serde_json::Value;
use std::{
    fs::File,
    io::Read,
    path::Path,
    process::Child,
    time::Duration,
};

impl Playback {
    pub(super) fn legacy(directory: &Path, headless: bool) -> Option<Self> {
        let mut bytes = Vec::new();
        File::open(directory.join("native-player.json")).ok()?
            .take(64 * 1024 + 1).read_to_end(&mut bytes).ok()?;
        if bytes.len() > 64 * 1024 {
            return None;
        }
        let saved: Value = serde_json::from_slice(bytes.strip_prefix(&[0xef, 0xbb, 0xbf]).unwrap_or(&bytes)).ok()?;
        let mut expected = Self::for_update(&saved)?;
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
    let observed = expected.compare(status);
    if !observed.controls_match {
        return Err("更新后播放暂停或显示状态与原会话不一致".into());
    }
    if matches!(observed.selection, Selection::Deferred { .. }) && !expected.output_ready {
        // No active revision is available until the original screen returns.
        return Ok(());
    }
    if expected.output_ready && !expected.pack.is_empty()
        && (observed.ready != Some(true) || !observed.monitor_matches)
    {
        return Err(format!("更新后未恢复原键盘屏输出，{}",
            status["monitorError"].as_str().unwrap_or("请检查设备连接")));
    }
    if observed.selection != Selection::Same {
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
    crate::player_start::ChildProbe::Restore(&mut status).confirm(child, timeout)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::player_start::tests::Fixture;
    use serde_json::json;
    use std::{thread, time::Instant};

    #[test]
    fn update_session_matches_the_saved_playback() {
        crate::playback_state::tests::check_sessions(|before, after| {
            check_playback(Playback::for_update(before).as_ref(), after).is_ok()
        });
    }

    #[test]
    fn update_checks_actual_wallpaper_not_just_the_ready_process() {
        let status = json!({"running":true,"packId":"paint","importedRevision":"a",
            "visible":true,"paused":true,"outputReady":true,"monitorDevice":"SCREEN2"});
        let expected = Playback::for_update(&status).unwrap();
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
        assert!(check_playback(Playback::for_update(&detached).as_ref(), &detached).is_ok());
        let stopped = json!({"running":true,"paused":false,"visible":false,"packId":"","outputReady":false});
        assert!(check_playback(Playback::for_update(&stopped).as_ref(), &stopped).is_ok());
    }

    #[test]
    fn detached_managed_pack_can_wait_for_its_revision_but_cannot_change_it() {
        let mut actual = json!({"running":true, "paused":false, "visible":true,
            "packId":"sky", "importedRevision":"r2", "monitorDevice":"",
            "outputReady":false, "monitorConnected":false});
        let saved = Playback::for_update(&actual).unwrap();
        actual["packId"] = json!("");
        actual["importedRevision"] = json!("");
        actual["deferredWallpaperId"] = json!("sky");
        assert!(check_playback(Some(&saved), &actual).is_ok());
        actual["deferredWallpaperId"] = json!("other");
        assert!(check_playback(Some(&saved), &actual).is_err());
        actual["deferredWallpaperId"] = json!("sky");
        actual["importedRevision"] = json!("r1");
        assert!(check_playback(Some(&saved), &actual).is_err());
        actual["packId"] = json!("sky");
        actual["deferredWallpaperId"] = json!("");
        assert!(check_playback(Some(&saved), &actual).is_err());
        actual["importedRevision"] = json!("r2");
        assert!(check_playback(Some(&saved), &actual).is_ok());
    }

    #[test]
    fn update_playback_keeps_the_053_wire_format_and_deferred_identity() {
        let before = json!({"packId":"", "deferredWallpaperId":"sky", "importedRevision":"",
            "paused":true, "visible":true, "outputReady":false, "monitorDevice":""});
        let recorded = serde_json::to_value(Playback::for_update(&before)).unwrap();
        assert_eq!(recorded, json!({"pack":"sky","revision":null,"paused":true,
            "visible":true,"output_ready":false,"monitor":null}));
        let saved: Playback = serde_json::from_value(recorded).unwrap();
        let mut after = before;
        after["running"] = json!(true);
        after["monitorConnected"] = json!(false);
        assert!(check_playback(Some(&saved), &after).is_ok());
        after["monitorConnected"] = json!(true);
        assert!(check_playback(Some(&saved), &after).is_err());
        after["packId"] = json!("sky");
        after["deferredWallpaperId"] = json!("");
        after["outputReady"] = json!(true);
        assert!(check_playback(Some(&saved), &after).is_ok());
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
            let mut unrelated = Fixture::start();
            let result = confirm(&mut fixture.0, Duration::from_millis(100), |_| {
                Ok(replaced.then_some(unrelated.0.id()))
            });
            let expected = if replaced {
                "恢复期间播放器实例已发生变化"
            } else {
                "恢复播放器超时"
            };
            assert_eq!(result.unwrap_err(), expected);
            assert!(fixture.0.try_wait().unwrap().is_some());
            assert!(unrelated.0.try_wait().unwrap().is_none());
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
    fn restore_preserves_a_probe_error_even_after_its_deadline() {
        let mut child = Fixture::start();
        let result = confirm(&mut child.0, Duration::from_millis(30), |remaining| {
            thread::sleep(remaining + Duration::from_millis(5));
            Err("读取超时".into())
        });
        assert_eq!(result.unwrap_err(), "读取超时");
        assert!(child.0.try_wait().unwrap().is_some());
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
