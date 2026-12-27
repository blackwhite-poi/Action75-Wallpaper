mod details;
pub use details::{Panel, summary};

use action75_manager::{APP_NAME, describe_worker_failure, i18n::tr, storage::log};
use serde_json::Value;
use std::fmt::Write;
use std::path::Path;
use windows::Win32::{
    Foundation::HANDLE,
    System::{
        ProcessStatus::{GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS},
        Threading::GetCurrentProcess,
    },
};

pub fn report(controller_renderer: &str, status: &Value, error: &str) -> String {
    let mut report = format!(
        "{APP_NAME} {}\n控制台 {controller_renderer}",
        env!("CARGO_PKG_VERSION")
    );
    if let Some(memory) = working_set_bytes(unsafe { GetCurrentProcess() }) {
        let memory = memory as f64 / (1024. * 1024.);
        let _ = write!(report, " · 工作集 {memory:.1} MiB");
    }
    if status["running"] == true {
        let renderer = status["renderer"]
            .as_str()
            .filter(|name| !name.is_empty() && *name != "none")
            .unwrap_or("渲染器未就绪");
        let _ = write!(report, "\n播放器 {renderer}");
        if let Some(adapter) = status["gpuAdapter"]
            .as_str()
            .filter(|name| !name.is_empty())
        {
            let _ = write!(report, "（{adapter}）");
        }
        if let Some(memory) = status["memoryMB"].as_f64() {
            let _ = write!(report, " · 工作集 {memory:.1} MiB");
        }
        if status["monitorConnected"] == true {
            report.push_str("\n键盘副屏 已连接");
            if let (Some(width), Some(height)) = (
                status["outputWidth"].as_u64().filter(|&v| v > 0),
                status["outputHeight"].as_u64().filter(|&v| v > 0),
            ) && status["outputReady"] != false {
                let _ = write!(report, " · {width}×{height}");
            } else {
                report.push_str(" · 输出未就绪");
            }
            if let Some(fps) = status["fps"].as_u64() {
                let _ = write!(report, " · 目标 {fps} FPS");
            }
        } else {
            report.push_str("\n键盘副屏 未连接");
        }
        if let Some(notice) = crate::playback_text::submission_notice(status, str::to_owned) {
            let _ = write!(report, "\n{notice}");
            if let Some(attempt) = status["presentAttempt"].as_u64() {
                let _ = write!(report, " · 提交序号 {attempt}");
            }
        } else if let Some(id) = status["packId"].as_str().filter(|id| !id.is_empty()) {
            let _ = write!(report, "\n壁纸 {id}");
        }
        if status["paused"] == true {
            report.push_str(" · 已暂停");
        }
        if status["visible"] == false {
            report.push_str(" · 输出已隐藏");
        }
        if let Some(registered) = status["rawInputRegistered"].as_bool() {
            report.push_str(if registered { "\n原始输入 已注册" } else { "\n原始输入 未注册" });
            if let Some(devices) = status["selectedKeyboardDevices"].as_u64() {
                let _ = write!(report, " · 键盘设备 {devices}");
            }
        }
        if let Some(totals) = Counters::read(status) {
            let _ = write!(report, "\n累计 · {}", totals.describe());
        }
        if let Some(busy) = status["presentsBusy"].as_u64() {
            let _ = write!(report, " · 提交繁忙 {busy}");
        }
        if status["desktopLayerPending"] == true {
            report.push_str("\n桌面层 重试中");
        } else if status["desktopLayerConfirming"] == true {
            report.push_str("\n桌面层 确认中");
        } else if let Some(mode @ ("child" | "popup" | "regional" | "independent" | "none"))
            = status["desktopLayerMode"].as_str()
        {
            let _ = write!(report, "\n桌面层 {mode}");
        }
        if let Some(issue @ ("access-blocked" | "bind-failed" | "placement-failed"
            | "show-failed" | "lost" | "minimized" | "hidden" | "misaligned" | "order-changed"))
            = status["desktopLayerIssue"].as_str()
        {
            let _ = write!(report, " · {issue}");
        }
        if status["keyboardTaskbarFailed"] == true {
            report.push_str("\n隐藏键盘屏任务栏失败");
        }
    } else {
        report.push_str("\n播放器 未连接");
    }
    if !error.is_empty() {
        let error = describe_worker_failure(error).unwrap_or_else(|| {
            if error.contains(['\\', '/', '\r', '\n']) {
                "详细信息请查看本机日志"
            } else {
                error
            }
        });
        let _ = write!(report, "\n最近错误 {error}");
    }
    tr(&report)
}

// The stages count different events. Drawing a frame need not result in a present.
#[derive(Clone, Copy)]
struct Counters {
    packets: u64,
    down: u64,
    up: u64,
    errors: u64,
    frames: u64,
    presents: u64,
}

impl Counters {
    fn read(status: &Value) -> Option<Self> {
        Some(Self {
            packets: status["rawInputPackets"].as_u64()?,
            down: status["keyDownEvents"].as_u64()?,
            up: status["keyUpEvents"].as_u64()?,
            errors: status["rawInputReadErrors"].as_u64()?,
            frames: status["framesRendered"].as_u64()?,
            presents: status["presentsCompleted"].as_u64()?,
        })
    }

    fn since(self, start: Self) -> Option<Self> {
        Some(Self {
            packets: self.packets.checked_sub(start.packets)?,
            down: self.down.checked_sub(start.down)?,
            up: self.up.checked_sub(start.up)?,
            errors: self.errors.checked_sub(start.errors)?,
            frames: self.frames.checked_sub(start.frames)?,
            presents: self.presents.checked_sub(start.presents)?,
        })
    }

    fn describe(self) -> String {
        let Self { packets, down, up, errors, frames, presents } = self;
        format!("按下 {down} · 松开 {up} · 读取错误 {errors} · 成功提交 {presents} · 输入包 {packets} · 渲染帧 {frames}")
    }
}

// Keep the last status before minimizing and the next one received after
// restoration. These samples bracket the interval without waking the player.
#[derive(Default)]
pub struct WindowHistory {
    minimized: bool,
    before: Option<(u64, Counters)>,
    delta: Option<(u64, Counters)>,
}

impl WindowHistory {
    pub fn observe(&mut self, root: &Path, minimized: bool, status: &Value) {
        if self.minimized == minimized {
            return;
        }
        self.minimized = minimized;
        if minimized {
            self.delta = None;
            self.before = player(status).zip(Counters::read(status));
            log(root, "INFO", "window=minimized");
        } else {
            log(root, "INFO", "window=restored");
        }
    }

    pub fn received(&mut self, root: &Path, status: &Value) {
        if self.minimized {
            return;
        }
        let Some((pid, before)) = self.before.take() else { return };
        if player(status) != Some(pid) {
            log(root, "INFO", "window-samples=unavailable reason=player-changed-or-offline");
            return;
        }
        let Some(now) = Counters::read(status) else { return };
        let Some(diff) = now.since(before) else {
            log(root, "INFO", "window-samples=unavailable reason=counter-reset");
            return;
        };
        self.delta = Some((pid, diff));
        let Counters { down, up, errors, presents, packets, frames } = diff;
        log(root, "INFO", &format!(
            "window-samples=delta down={down} up={up} errors={errors} presents={presents} packets={packets} frames={frames}"
        ));
    }

    pub fn report(&self, renderer: &str, status: &Value, error: &str) -> String {
        let mut text = report(renderer, status, error);
        if let Some((pid, diff)) = self.delta && player(status) == Some(pid) {
            let _ = write!(text, "\n{} · {}", tr("最近一次最小化前后采样差值"), tr(&diff.describe()));
        }
        text
    }
}

fn player(status: &Value) -> Option<u64> {
    status["playerPid"].as_u64().filter(|&id| id != 0 && status["running"] == true)
}

pub fn working_set_bytes(process: HANDLE) -> Option<u64> {
    let size = size_of::<PROCESS_MEMORY_COUNTERS>() as u32;
    let mut counters = PROCESS_MEMORY_COUNTERS {
        cb: size,
        ..Default::default()
    };
    unsafe { GetProcessMemoryInfo(process, &mut counters, size) }.ok()?;
    Some(counters.WorkingSetSize as u64)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn unknown_submission_reports_only_available_confirmation_evidence() {
        let mut status = json!({"running":true, "packId":"tentative", "presentation":"unknown",
            "lastConfirmedAgeMs":53, "presentAttempt":91});
        let text = report("OpenGL", &status, "");
        assert!(text.contains("画面提交结果未知") && text.contains("提交序号 91"), "{text}");
        assert!(!text.contains("tentative") && !text.contains("秒前") && !text.contains("上次确认"));
        status["lastConfirmedPackId"] = json!("prior");
        assert!(report("OpenGL", &status, "").contains("上次确认「prior」 · 53 毫秒前"));
        for age in [Value::Null, json!(-1), json!("123")] {
            status["lastConfirmedAgeMs"] = age;
            let text = report("OpenGL", &status, "");
            assert!(text.contains("上次确认「prior」") && !text.contains("秒前"));
        }
        status["presentation"] = json!("submitted");
        let text = report("OpenGL", &status, "");
        assert!(text.contains("壁纸 tentative") && !text.contains("prior") && !text.contains("提交序号"));
    }

    #[test]
    fn copied_diagnostics_distinguish_input_and_presentation_from_desktop_recovery() {
        let mut status = json!({
            "running":true, "monitorConnected":true, "outputReady":false,
            "rawInputRegistered":true, "selectedKeyboardDevices":1,
            "keyDownEvents":23, "keyUpEvents":21, "rawInputReadErrors":2,
            "rawInputPackets":60, "framesRendered":51, "presentsCompleted":47, "presentsBusy":3,
            "desktopLayerPending":true, "desktopLayerIssue":"access-blocked",
            "keyboardTaskbarFailed":true, "paused":false, "visible":true,
            "runtimeRoot":"private", "deviceGroup":"private", "playerPid":76543,
        });
        let text = report("OpenGL", &status, "");
        for expected in [
            "原始输入 已注册", "键盘设备 1", "按下 23", "松开 21", "读取错误 2",
            "成功提交 47", "输入包 60", "渲染帧 51", "提交繁忙 3", "桌面层 重试中", "access-blocked",
            "隐藏键盘屏任务栏失败",
        ] {
            assert!(text.contains(expected), "{text}");
        }
        for omitted in ["76543", "private", "成功提交 51"] {
            assert!(!text.contains(omitted), "{text}");
        }
        status["desktopLayerPending"] = json!(false);
        status["desktopLayerConfirming"] = json!(true);
        status["desktopLayerIssue"] = json!("private");
        let text = report("OpenGL", &status, "");
        assert!(text.contains("桌面层 确认中"), "{text}");
        assert!(!text.contains("private"));
    }

    #[test]
    fn never_compare_samples_across_a_restart_or_counter_reset() {
        let root = tempfile::tempdir().unwrap();
        let status = json!({
            "running":true, "playerPid":9, "keyDownEvents":12, "keyUpEvents":11,
            "rawInputReadErrors":0, "presentsCompleted":40, "rawInputPackets":56, "framesRendered":45
        });
        for (name, value) in [("playerPid", 10), ("keyDownEvents", 1), ("presentsCompleted", 0)] {
            let mut history = WindowHistory::default();
            history.observe(root.path(), true, &status);
            history.observe(root.path(), false, &status);
            let mut next = status.clone();
            next[name] = json!(value);
            history.received(root.path(), &next);
            history.received(root.path(), &status);
            assert!(!history.report("OpenGL", &status, "").contains("采样差值"));
        }
    }

    #[test]
    fn copied_worker_failure_keeps_the_sandbox_code_and_omits_paths() {
        let text = report("OpenGL", &Value::Null,
            r"worker source=C:\private\file error=Create wallpaper AppContainer (HRESULT -2147023143)");
        assert!(text.contains("0x800706D9"), "{text}");
        assert!(!text.contains("private"), "{text}");
    }

    #[test]
    fn connected_monitor_does_not_imply_a_rendering_surface() {
        let status = json!({
            "running":true, "monitorConnected":true, "outputReady":false,
            "renderer":"none", "outputWidth":0, "outputHeight":0, "fps":60
        });
        let text = report("DirectX 12", &status, "DX12 设备创建失败（0x887A0004）");
        for expected in ["渲染器未就绪", "已连接 · 输出未就绪", "目标 60 FPS", "0x887A0004"] {
            assert!(text.contains(expected), "{text}");
        }
        assert!(!text.contains("0×0"));
        assert!(!text.contains("播放器 none"));
    }

    #[test]
    fn diagnostics_include_rendering_details_and_omit_internal_identifiers() {
        let status = json!({
            "running": true, "renderer": "D3D11/BlackHole", "gpuAdapter": "Test GPU",
            "monitorConnected": true, "outputWidth": 1920, "outputHeight": 720, "fps": 60,
            "memoryMB": 56.0, "runtimeRoot": "internal-path", "deviceGroup": "internal-device"
        });
        let text = report("DirectX 12", &status, "连接失败");
        for expected in [
            "控制台 DirectX 12",
            "D3D11/BlackHole（Test GPU）",
            "56.0 MiB",
            "1920×720",
            "60 FPS",
            "连接失败",
        ] {
            assert!(text.contains(expected), "{text}");
        }
        assert!(!text.contains("internal-"));
        assert!(report("OpenGL", &Value::Null, "").contains("播放器 未连接"));
    }
}
