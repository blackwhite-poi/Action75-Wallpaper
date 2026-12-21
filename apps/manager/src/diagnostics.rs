use action75_manager::APP_NAME;
use serde_json::Value;
use std::fmt::Write;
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
        if let Some(id) = status["packId"].as_str().filter(|id| !id.is_empty()) {
            let _ = write!(report, "\n壁纸 {id}");
        }
    } else {
        report.push_str("\n播放器 未连接");
    }
    if !error.is_empty() {
        let _ = write!(report, "\n最近错误 {error}");
    }
    action75_manager::i18n::tr(&report)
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
