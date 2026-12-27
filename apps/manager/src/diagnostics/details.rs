use serde_json::Value;

fn result_code(s: &Value) -> Option<u32> {
    let n = s["lastPresentResult"].as_i64()?;
    (i32::MIN as i64..=u32::MAX as i64)
        .contains(&n)
        .then_some(n as u32)
}

pub fn summary(s: &Value) -> &'static str {
    if s["running"] != true {
        return "播放器未连接";
    }
    if s["monitorConnected"] == false {
        return "键盘屏未连接";
    }
    if s["gpuRecovering"] == true {
        return "正在恢复显卡设备";
    }
    if s["visible"] == false {
        return "画面已隐藏";
    }
    if s["paused"] == true {
        return "互动已暂停";
    }
    if s["presentation"] == "unknown" {
        return "画面提交结果未知";
    }
    match result_code(s) {
        Some(0x087a0001) => "窗口被遮挡",
        Some(0x887a000a) => "显卡正忙",
        Some(n) if n & 0x80000000 != 0 => "画面提交失败",
        _ if s["outputReady"] == false => "输出未就绪",
        _ if s["presentPending"] == true => "等待画面提交",
        Some(0) if s["presentation"] == "submitted" => "最近一次画面提交成功",
        _ => "尚未确认画面提交",
    }
}

use action75_manager::i18n::{english, tr};
use std::{
    fmt::Write as _,
    io::{Read, Seek, SeekFrom, Write as _},
    path::{Path, PathBuf},
    sync::LazyLock,
    time::{SystemTime, UNIX_EPOCH},
};

fn lang(zh: &'static str, en: &'static str) -> &'static str {
    if english() { en } else { zh }
}

fn known_pack(id: &str) -> Option<&'static str> {
    static TRUST: LazyLock<Value> = LazyLock::new(|| {
        serde_json::from_str(include_str!("../../../../tools/official-wallpaper-trust.json"))
            .unwrap_or_default()
    });
    TRUST["records"]
        .as_array()?
        .iter()
        .filter_map(|r| r["id"].as_str())
        .find(|x| *x == id)
}

// Never copy arbitrary status strings, absolute paths, input samples or identifiers.
fn snapshot(s: &Value) -> String {
    let mut out = format!(
        "Action75 {} / {}  ·  {}\n",
        env!("CARGO_PKG_VERSION"),
        std::env::consts::ARCH,
        tr(summary(s))
    );
    if s["running"] != true {
        return out;
    }
    if let Some(code) = result_code(s) {
        let _ = writeln!(out, "Present HRESULT = 0x{code:08X}");
    }
    if let Some(id) = s["packId"].as_str().and_then(known_pack) {
        let _ = writeln!(out, "catalogId={id}");
    }
    for (field, allowed) in [
        (
            "presentation",
            &["submitted", "unknown", "pending", "none"][..],
        ),
        (
            "renderer",
            &[
                "D3D12/NativePlugin",
                "D3D11/NativePlugin",
                "D3D12",
                "D3D11",
                "none",
            ],
        ),
        (
            "nativeExecutionMode",
            &[
                "ordinary",
                "data-ordinary",
                "appcontainer",
                "isolated",
                "none",
            ],
        ),
        (
            "dx12Presentation",
            &["host-composition", "shared-copy", "none"],
        ),
        (
            "desktopLayerMode",
            &["child", "popup", "regional", "independent", "none"],
        ),
        (
            "desktopLayerIssue",
            &[
                "access-blocked",
                "bind-failed",
                "placement-failed",
                "show-failed",
                "lost",
                "minimized",
                "hidden",
                "misaligned",
                "order-changed",
            ],
        ),
    ] {
        if let Some(v) = s[field].as_str().filter(|v| allowed.contains(v)) {
            let _ = writeln!(out, "{field}={v}");
        }
    }
    for fields in [
        "monitorConnected outputReady outputWidth outputHeight monitorGeneration exclusiveDisplay displayGuardActive keyboardTaskbarFailed",
        "paused visible restoringWallpaper gpuRecovering graphicsSuspended presentPending presentAttempt presentsCompleted presentsBusy framesRendered redrawPending",
        "fps renderFpsLimit frameMs memoryMB cpuTimeMs activeEffects activeParticles effectsEvicted",
        "nativeWorkerAbi nativeRenderPending nativeEventPending nativeDeferredInputs packSettingsRevision packSettingsPending settingsSaved revisionSaved",
        "rawInputRegistered selectedKeyboardDevices calibratedKeys rawInputPackets selectedKeyboardPackets rawInputReadErrors keyDownEvents keyUpEvents",
        "gameInputEnabled gameInputActive gameInputAvailable gameInputPending gameInputDownEvents gameInputUpEvents",
        "mediaBackgroundReady mediaBackgroundFrames previewFrames desktopLayerActive desktopLayerVisible desktopLayerPending",
    ] {
        let mut line = Vec::new();
        for k in fields.split_whitespace() {
            let v = &s[k];
            if v.is_boolean() || v.is_number() {
                line.push(format!("{k}={v}"))
            }
        }
        if !line.is_empty() {
            let _ = writeln!(out, "{}", line.join("  "));
        }
    }
    for k in [
        "error",
        "monitorError",
        "displayGuardError",
        "gameInputError",
        "mediaBackgroundError",
        "calibrationError",
    ] {
        if let Some(error) = s[k].as_str().filter(|e| !e.is_empty()) {
            let _ = writeln!(
                out,
                "{k}={}",
                failure_code(error).unwrap_or_else(|| "reported".into())
            );
        }
    }
    out
}

fn parse_event(line: &str, manager: bool) -> Option<(u64, String)> {
    let mut fields = line.split_ascii_whitespace();
    let stamp = fields.next()?;
    let ms = if manager {
        let (sec, part) = stamp.split_once('.')?;
        if part.len() != 3 {
            return None;
        }
        sec.parse::<u64>()
            .ok()?
            .checked_mul(1000)?
            .checked_add(part.parse().ok()?)?
    } else {
        stamp.parse().ok()?
    };
    let level = fields.next()?;
    if !matches!(level, "INFO" | "WARN" | "ERROR") {
        return None;
    }
    let name = fields.next()?;
    let mut text = match (manager, name) {
        (
            false,
            "worker-diagnostic"
            | "wallpaper-selection"
            | "display-topology"
            | "desktop-layer"
            | "selectPack"
            | "setPackSettings"
            | "listDevices",
        ) => name.to_owned(),
        (
            true,
            "window-samples=delta"
            | "preview-subscription=connected"
            | "preview-subscription=stopped",
        ) => name.to_owned(),
        (true, "管理界面启动") => "manager-start".into(),
        (_, _) if level != "INFO" => {
            format!("{} {level}", if manager { "manager" } else { "player" })
        }
        _ => return None,
    };
    for part in fields.take(20) {
        let Some((key, val)) = part.split_once('=') else {
            continue;
        };
        match key {
            "error" | "path" | "message" => break,
            "pack" => {
                if let Some(id) = known_pack(val) {
                    let _ = write!(text, " pack={id}");
                }
            }
            "activation"
                if matches!(
                    val,
                    "start" | "first-frame-ready" | "load-failed" | "first-frame-or-output-failed"
                ) =>
            {
                let _ = write!(text, " {val}");
            }
            "route" if matches!(val, "dx12-composition" | "dx12-shared" | "dx11-shared") => {
                let _ = write!(text, " {val}");
            }
            "state"
                if matches!(
                    val,
                    "ready" | "failed" | "loading" | "rejected" | "cancelled" | "unknown"
                ) =>
            {
                let _ = write!(text, " state={val}");
            }
            "elapsed_ms" | "monitors" | "connected" | "down" | "up" | "errors" | "frames"
            | "presents" | "packets" | "device_removed" => {
                if let Ok(n) = val.parse::<i32>() {
                    let _ = write!(text, " {key}={n}");
                }
            }
            _ => {}
        }
    }
    if level != "INFO" {
        if let Some(code) = failure_code(line) {
            let _ = write!(text, " {code}");
        }
    }
    Some((ms, text))
}

fn events(player: &str, manager: &str, now: u64) -> String {
    let mut rows = Vec::new();
    for (log, manager) in [(player, false), (manager, true)] {
        rows.extend(
            log.lines()
                .rev()
                .filter(|line| line.len() <= 4096)
                .filter_map(|line| parse_event(line, manager))
                .filter(|(t, _)| *t <= now && now - *t <= 600_000)
                .take(80),
        );
    }
    rows.reverse();
    rows.sort_by_key(|row| row.0);
    rows.iter()
        .skip(rows.len().saturating_sub(80))
        .map(|(ms, text)| format!("-{:>6} ms  {text}", now - ms))
        .collect::<Vec<_>>()
        .join("\n")
}

fn tail(path: &Path) -> std::io::Result<String> {
    use std::os::windows::fs::{MetadataExt, OpenOptionsExt};
    let mut file = std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(0x00200000)
        .open(path)?;
    let meta = file.metadata()?;
    if !meta.is_file() || meta.file_attributes() & 0x400 != 0 {
        return Err(std::io::ErrorKind::InvalidInput.into());
    }
    let start = meta.len().saturating_sub(128 * 1024);
    file.seek(SeekFrom::Start(start))?;
    let mut buf = Vec::new();
    file.take(meta.len() - start).read_to_end(&mut buf)?;
    let text = String::from_utf8_lossy(&buf);
    Ok(if start == 0 {
        text.into_owned()
    } else {
        text.split_once('\n')
            .map(|(_, t)| t.to_owned())
            .unwrap_or_default()
    })
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64
}
fn export(dir: &Path, preview: &str) -> std::io::Result<PathBuf> {
    let mut file = tempfile::Builder::new()
        .prefix("Action75-")
        .suffix(".txt")
        .tempfile_in(dir)?;
    file.write_all(preview.as_bytes())?;
    file.flush()?;
    Ok(file.keep()?.1)
}

struct Sections {
    status: bool,
    events: bool,
}

impl Default for Sections {
    fn default() -> Self {
        Self {
            status: true,
            events: true,
        }
    }
}

impl Sections {
    fn render(&self, snapshot: &str, logs: &str) -> String {
        let mut sections = Vec::new();
        if self.status {
            sections.push(snapshot.trim().to_owned());
        }
        if self.events && !logs.is_empty() {
            sections.push(format!(
                "{}\n{}",
                lang(
                    "运行事件（以报告生成时刻为零点，单位为毫秒）",
                    "Events (milliseconds before the report was created)"
                ),
                logs
            ));
        }
        sections.join("\n\n")
    }
}

mod panel;
pub use panel::Panel;

fn hardware(luid: Option<u64>) -> String {
    use windows::Win32::{
        Graphics::Dxgi::{CreateDXGIFactory1, IDXGIFactory1},
        System::SystemInformation::OSVERSIONINFOW,
    };
    #[link(name = "ntdll")]
    unsafe extern "system" {
        fn RtlGetVersion(version: *mut OSVERSIONINFOW) -> i32;
    }
    let mut os = OSVERSIONINFOW {
        dwOSVersionInfoSize: std::mem::size_of::<OSVERSIONINFOW>() as u32,
        ..Default::default()
    };
    let mut out = String::new();
    if unsafe { RtlGetVersion(&mut os) } == 0 {
        let _ = writeln!(out, "Windows build {}", os.dwBuildNumber);
    }
    // Match locally, never export the system's adapter LUID.
    let Some(luid) = luid else { return out };
    let Ok(factory): windows::core::Result<IDXGIFactory1> = (unsafe { CreateDXGIFactory1() })
    else {
        return out;
    };
    for index in 0..32 {
        let Ok(adapter) = (unsafe { factory.EnumAdapters1(index) }) else {
            break;
        };
        let Ok(desc) = (unsafe { adapter.GetDesc1() }) else {
            continue;
        };
        let key = (desc.AdapterLuid.HighPart as u64) << 32 | desc.AdapterLuid.LowPart as u64;
        if key != luid {
            continue;
        }
        let _ = write!(
            out,
            "GPU PCI {:04X}:{:04X} · VRAM {} MiB",
            desc.VendorId,
            desc.DeviceId,
            desc.DedicatedVideoMemory / 1048576
        );
        // IDXGIDevice is the interface used for the DXGI user-mode driver version.
        let id = <windows::Win32::Graphics::Dxgi::IDXGIDevice as windows::core::Interface>::IID;
        if let Ok(version) = unsafe { adapter.CheckInterfaceSupport(&id) } {
            let _ = write!(
                out,
                " · UMD {}.{}.{}.{}",
                version >> 48,
                (version >> 32) & 65535,
                (version >> 16) & 65535,
                version & 65535
            );
        }
        out.push('\n');
        break;
    }
    out
}

fn failure_code(text: &str) -> Option<String> {
    if let Some((_, rest)) = text.rsplit_once("(os error ") {
        if let Some((digits, _)) = rest.split_once(')') {
            if let Ok(code) = digits.parse::<u16>() {
                return Some(format!("Win32={code}"));
            }
        }
    }
    let rest = text
        .split_once("HRESULT")?
        .1
        .trim_start_matches([' ', ':', '=']);
    let token = rest.split([' ', ')', ',', '\n', ';']).next()?;
    let code = if let Some(hex) = token.strip_prefix("0x") {
        u32::from_str_radix(hex, 16).ok()?
    } else {
        token.parse::<i32>().ok()? as u32
    };
    (code & 0x80000000 != 0).then(|| format!("HRESULT=0x{code:08X}"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    #[test]
    fn report_retains_only_known_error_codes_and_recent_events() {
        assert_eq!(
            failure_code(r"C:\Users\private\path (os error 3)").as_deref(),
            Some("Win32=3")
        );
        assert_eq!(
            failure_code("DXGI error HRESULT -2005270523").as_deref(),
            Some("HRESULT=0x887A0005")
        );
        assert_eq!(failure_code("user@example.org 13811111111"), None);
        assert_eq!(failure_code("folder (os error 13200001111)"), None);
        let logs = events(
            "1 INFO selectPack\n700000 INFO setPackSettings\n700003 WARN secret",
            "699.999 INFO window-samples=delta down=4 path=secret",
            700000,
        );
        assert!(!logs.contains("secret") && !logs.contains("selectPack"));
        assert!(logs.find("down=4").unwrap() < logs.find("setPackSettings").unwrap());
    }
    #[test]
    fn export_matches_preview_and_omissions_remove_private_or_unselected_data() {
        let dir = tempfile::tempdir().unwrap();
        let s = json!({"running":true, "packId":"private-name", "gpuAdapter":"private-gpu",
            "packSettingsRevision":12,"monitorDevice":"private-monitor","error":"private-user",
            "presentation":"submitted","lastPresentResult":-2005270523i64,
            "keyDownEvents":7,"rawInputPackets":"private-key","renderer":"private-path"});
        let snapshot = snapshot(&s);
        let logs = events(
            "100000 INFO worker-diagnostic pack=private-name activation=first-frame-ready elapsed_ms=78 worker_pid=1234 private-path\n100001 WARN private-other",
            "",
            100003,
        );
        let mut sections = Sections::default();
        let preview = sections.render(&snapshot, &logs);
        assert!(
            preview.contains("0x887A0005")
                && preview.contains("first-frame-ready")
                && preview.contains("elapsed_ms=78")
        );
        assert!(!preview.contains("private") && !preview.contains("1234"));
        let path = export(dir.path(), &preview).unwrap();
        assert_eq!(std::fs::read_to_string(path).unwrap(), preview);
        sections.events = false;
        assert!(!sections.render(&snapshot, &logs).contains("first-frame-ready"));
        sections.status = false;
        assert!(sections.render(&snapshot, &logs).is_empty());
        sections.events = true;
        assert!(sections.render(&snapshot, &logs).contains("first-frame-ready"));
        assert!(!sections.render(&snapshot, &logs).contains("0x887A0005"));
    }
    #[test]
    fn distinguish_disconnect_occlusion_failure_and_unconfirmed_frame() {
        let mut s = json!({"running":false,"monitorConnected":true,"presentation":"submitted",
            "lastPresentResult":0x087a0001,"presentsCompleted":42});
        assert_eq!(summary(&s), "播放器未连接");
        s["running"] = json!(true);
        assert_eq!(summary(&s), "窗口被遮挡");
        s["lastPresentResult"] = json!(-2005270523);
        assert_eq!(summary(&s), "画面提交失败");
        s["lastPresentResult"] = json!(0);
        s["presentation"] = json!("unknown");
        assert_eq!(summary(&s), "画面提交结果未知");
        s["monitorConnected"] = json!(false);
        assert_eq!(summary(&s), "键盘屏未连接");
    }
}
