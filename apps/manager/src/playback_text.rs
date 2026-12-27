use serde_json::Value;

pub(super) fn submission_notice(status: &Value, title: impl FnOnce(&str) -> String) -> Option<String> {
    if status["running"] != true || !action75_manager::pack_model::presentation_unknown(status) {
        return None;
    }
    let mut message = String::from("画面提交结果未知");
    if let Some(id) = status["lastConfirmedPackId"].as_str().filter(|id| !id.trim().is_empty()) {
        message.push_str(&format!(" · 上次确认「{}」", title(id)));
        if let Some(ms) = status["lastConfirmedAgeMs"].as_u64() {
            if ms < 1000 {
                message.push_str(&format!(" · {ms} 毫秒前"));
            } else {
                message.push_str(&format!(" · {} 秒前", ms / 1000));
            }
        }
    }
    Some(message)
}

// Translate only at display time. Diagnostics and retry decisions keep the original response.
pub(super) fn failure(error: &str) -> &str {
    match error {
        "Executable wallpaper changed; choose its execution mode again"
        | "Wallpaper executable identity changed; execution decision required" => {
            "壁纸版本或执行方式已变化，请重新确认"
        }
        "Switch away from this exact wallpaper revision before changing its execution mode" => {
            "请先切换至其他壁纸，再更改这款壁纸的执行方式"
        }
        "Wallpaper execution decision required" => "请选择壁纸执行模式",
        "Execution policy is busy" => "暂时无法更改执行方式，请稍后重试",
        "Cannot create execution policy" | "Cannot write execution policy"
        | "Cannot commit execution policy" => "无法保存壁纸执行方式，请重试",
        "Wallpaper settings receipt timed out; refresh before applying again" => "等待参数保存回执超时",
        "Wallpaper settings receipt is unknown; refresh before applying again" => "未能确认参数保存回执",
        _ => error,
    }
}

pub(super) fn settings_notice(error: &crate::SettingsFailure, needs_readback: bool) -> String {
    let detail = failure(&error.detail);
    match (error.persisted, needs_readback) {
        (Some(true), true) => format!("上次参数已保存，但播放失败。请重试读取。{detail}"),
        (Some(true), false) => format!("上次参数已保存，但播放失败。{detail}"),
        (Some(false), _) => format!("壁纸参数未保存，{detail}"),
        (None, true) => format!("壁纸参数保存结果未知，请重试读取。{detail}"),
        (None, false) => format!("壁纸参数保存结果未知。{detail}"),
    }
}

pub(super) fn execution_caption(mode: Option<&str>, confirmed: bool) -> Option<&'static str> {
    if !confirmed {
        return None;
    }
    match mode? {
        "sandbox" => Some("当前为沙箱模式"),
        "ordinary" => Some("当前为普通模式"),
        "builtin" => Some("当前实际执行：内置引擎"),
        "official" => Some("当前实际执行：官方普通权限运行"),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_legacy_error_cannot_certify_a_save() {
        let detail = "Wallpaper settings were saved but playback failed; refresh: untrusted";
        let notice = settings_notice(&detail.into(), false);
        assert!(notice.starts_with("壁纸参数保存结果未知"), "{notice}");
    }

    #[test]
    fn saved_write_with_playback_failure_is_not_an_unsaved_write() {
        for detail in [r"D:\壁纸\配置", "unavailable", "播放设备已断开", "stale revision"] {
            let saved = crate::SettingsFailure { detail: detail.into(), persisted: Some(true) };
            assert_eq!(settings_notice(&saved, true), format!("上次参数已保存，但播放失败。请重试读取。{detail}"));
            assert_eq!(settings_notice(&saved, false), format!("上次参数已保存，但播放失败。{detail}"));
            let unsaved = crate::SettingsFailure { detail: detail.into(), persisted: Some(false) };
            assert_eq!(settings_notice(&unsaved, false), format!("壁纸参数未保存，{detail}"));
        }
    }

    #[test]
    fn policy_failure_is_localized_only_for_known_player_responses() {
        assert_eq!(
            failure("Executable wallpaper changed; choose its execution mode again"),
            "壁纸版本或执行方式已变化，请重新确认"
        );
        assert_eq!(failure("Cannot commit execution policy"), "无法保存壁纸执行方式，请重试");
        let path = r"D:\壁纸\Cannot commit execution policy";
        assert_eq!(failure(path), path);
    }

    #[test]
    fn cached_execution_mode_is_not_a_live_claim() {
        assert_eq!(execution_caption(Some("sandbox"), false), None);
        assert_eq!(execution_caption(Some("sandbox"), true), Some("当前为沙箱模式"));
        assert_eq!(execution_caption(Some("none"), true), None);
    }

    #[test]
    fn missing_receipt_and_failed_read_leave_save_outcome_open() {
        assert_eq!(settings_notice(&"读取超时".into(), true), "壁纸参数保存结果未知，请重试读取。读取超时");
        assert_eq!(settings_notice(&"写入失败".into(), false), "壁纸参数保存结果未知。写入失败");
    }
}
