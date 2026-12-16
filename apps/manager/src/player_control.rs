//! Route commands to the player for this runtime directory.
use crate::{pack_model::Bundle, pipe_client, runtime_identity::installation_endpoint};
use serde_json::{Value, json};
use std::{
    path::Path,
    time::{Duration, Instant},
};

const COMMAND_TIMEOUT: Duration = Duration::from_secs(6);
const SELECT_REPLY_TIMEOUT: Duration = Duration::from_secs(6);
const SELECT_CONFIRM_TIMEOUT: Duration = Duration::from_secs(2);
#[cfg(windows)]
pub(crate) const SELECT_LOAD_TIMEOUT: Duration = Duration::from_secs(42);
#[cfg(windows)]
const SELECT_POLL_INTERVAL: Duration = Duration::from_millis(120);

pub(crate) struct SelectionFailure {
    pub error: String,
    pub observed: Option<Value>,
}

impl From<String> for SelectionFailure {
    fn from(error: String) -> Self {
        Self {
            error,
            observed: None,
        }
    }
}

#[cfg(windows)]
struct SelectionPlayer {
    pipe: String,
    root: String,
    endpoint: String,
    pid: u32,
    process: std::os::windows::io::OwnedHandle,
}

#[cfg(windows)]
impl SelectionPlayer {
    fn resolve(root: &Path) -> Result<(Self, Value), String> {
        use std::os::windows::io::FromRawHandle;
        use windows::Win32::System::Threading::{OpenProcess, PROCESS_SYNCHRONIZE};

        let deadline = Instant::now() + COMMAND_TIMEOUT;
        let root = std::path::absolute(root).map_err(|error| error.to_string())?;
        let endpoint = installation_endpoint(&root)?;
        let absolute = root.to_str().ok_or("播放器运行目录无法编码")?;
        let remaining = || deadline.saturating_duration_since(Instant::now());
        let probe = json!({"action":"status"});
        let explicit = if let Some(name) = explicit_endpoint(&root) {
            explicit_status(
                exchange(&name, &probe, remaining(), pipe_client::request_timeout),
                &endpoint,
            )?
            .map(|(status, pid)| (name, status, pid))
        } else {
            None
        };
        let (pipe, status, pid) = if let Some(explicit) = explicit {
            explicit
        } else {
            let query = json!({"action":"status","expectedRuntimeRoot":absolute});
            let status = exchange(&endpoint, &query, remaining(), pipe_client::request_timeout)?;
            expect_runtime_root(&status["runtimeRoot"], &endpoint)?;
            let pid = status_pid(&status)?;
            (endpoint.clone(), status, pid)
        };
        // Keep a handle to the original process object across the switch. A
        // replacement with the same runtime path or recycled PID cannot confirm it.
        let process = unsafe { OpenProcess(PROCESS_SYNCHRONIZE, false, pid) }
            .map_err(|error| format!("无法确认播放器实例，{error}"))?;
        let process = unsafe { std::os::windows::io::OwnedHandle::from_raw_handle(process.0) };
        let player = Self {
            pipe,
            root: absolute.to_owned(),
            endpoint,
            pid,
            process,
        };
        player.check_status(&status)?;
        Ok((player, status))
    }

    fn ensure_alive(&self) -> Result<(), String> {
        use std::os::windows::io::AsRawHandle;
        use windows::Win32::{
            Foundation::{HANDLE, WAIT_TIMEOUT},
            System::Threading::WaitForSingleObject,
        };
        if unsafe { WaitForSingleObject(HANDLE(self.process.as_raw_handle()), 0) } != WAIT_TIMEOUT {
            return Err("原播放器实例已退出".into());
        }
        Ok(())
    }

    fn request(
        &self,
        mut request: Value,
        timeout: Duration,
        attempted: Option<&mut bool>,
    ) -> Result<Value, String> {
        self.ensure_alive()?;
        request["expectedRuntimeRoot"] = json!(self.root);
        request["expectedPlayerPid"] = json!(self.pid);
        let reply = pipe_client::request_with_delivery(
            &self.pipe,
            &request,
            timeout,
            Some(self.pid),
            attempted,
        )?;
        self.ensure_alive()?;
        Ok(reply)
    }

    fn check_status(&self, status: &Value) -> Result<(), String> {
        self.ensure_alive()?;
        expect_runtime_root(&status["runtimeRoot"], &self.endpoint)?;
        if status_pid(status)? != self.pid {
            return Err("播放器实例已变化".into());
        }
        if !status["packId"].is_string() {
            return Err("播放器未报告当前壁纸".into());
        }
        Ok(())
    }
}

#[cfg(windows)]
pub(crate) fn select_pack(root: &Path, id: &str) -> Result<(Value, Bundle), SelectionFailure> {
    let (player, before) = SelectionPlayer::resolve(root)?;
    let status = select_async(root, &player, &before, id, false)?
        .map(Ok)
        .unwrap_or_else(|| select_legacy(root, &player, &before, id))?;
    let bundle = player
        .request(
            json!({"action":"getPackSettings","id":id}),
            COMMAND_TIMEOUT,
            None,
        )
        .and_then(reply_result)
        .and_then(|reply| {
            serde_json::from_value::<Bundle>(reply).map_err(|e| format!("壁纸配置格式错误：{e}"))
        })
        .and_then(|bundle| {
            if bundle.pack_id == id {
                Ok(bundle)
            } else {
                Err("播放器返回了其他壁纸的参数".into())
            }
        });
    match bundle {
        Ok(bundle) => Ok((status, bundle)),
        Err(error) => Err(SelectionFailure {
            error,
            observed: Some(status),
        }),
    }
}

#[cfg(windows)]
fn select_async(
    root: &Path,
    player: &SelectionPlayer,
    before: &Value,
    id: &str,
    only_if_empty: bool,
) -> Result<Option<Value>, SelectionFailure> {
    if before["asyncWallpaperSelection"] != true {
        return Ok(None);
    }
    let started = Instant::now();
    let remaining = || SELECT_LOAD_TIMEOUT.saturating_sub(started.elapsed());
    let ticket = (before["wallpaperSelectionReplay"] == true)
        .then(crate::game_compat::win::random_token)
        .transpose()?;
    let mut begin = json!({"action":"beginWallpaperSelection","id":id,"onlyIfEmpty":only_if_empty});
    if let Some(ticket) = &ticket {
        begin["clientRequestId"] = json!(ticket);
    }
    let mut polling = false;
    let mut number = None::<u64>;
    let mut transport_failure = None;
    loop {
        let time_left = remaining();
        if time_left.is_zero() {
            return Err(match transport_failure {
                Some(error) => format!("无法确认壁纸加载结果，壁纸 {id}，{error}"),
                None if polling => format!("等待壁纸首帧超时，壁纸 {id}"),
                None => "播放器正在加载另一款壁纸".into(),
            }.into());
        }
        let request = if !polling {
            begin.clone()
        } else if let Some(ticket) = &ticket {
            json!({"action":"wallpaperSelection","clientRequestId":ticket})
        } else {
            json!({"action":"wallpaperSelection","requestId":number})
        };
        let mut attempted = false;
        let result = match player.request(request, time_left.min(SELECT_REPLY_TIMEOUT), Some(&mut attempted)) {
            Ok(reply) => reply_result(reply)?,
            Err(error) if ticket.is_some() && selection_transport_interrupted(&error) => {
                player.ensure_alive()?;
                if transport_failure.is_none() {
                    crate::storage::log(root, "WARN", &format!(
                        "壁纸 {id} 切换通信短暂中断，操作 {}，{error}",
                        ticket.as_deref().unwrap_or_default()
                    ));
                }
                transport_failure = Some(error);
                // A write may have reached the player even when its acknowledgement
                // was lost. Recover that ticket through the read-only query.
                polling |= attempted;
                std::thread::sleep(SELECT_POLL_INTERVAL.min(remaining()));
                continue;
            }
            Err(error) => return Err(error.into()),
        };
        if let Some(ticket) = &ticket
            && result["state"] != "busy"
            && result["clientRequestId"].as_str() != Some(ticket)
        {
            return Err("播放器返回了其他壁纸切换的结果".to_owned().into());
        }
        if result["state"] == "loading" || result["state"] == "ready" {
            let received = result["requestId"].as_u64().ok_or("播放器未返回壁纸切换编号".to_owned())?;
            if number.is_some_and(|previous| previous != received) {
                return Err("播放器返回了其他壁纸切换的结果".to_owned().into());
            }
            if number.replace(received).is_none() {
                crate::storage::log(root, "INFO", &format!(
                    "壁纸加载请求 {received} 已接收，壁纸 {id}，播放器 {}，用时 {} ms",
                    player.pid, started.elapsed().as_millis()
                ));
            }
        } else if ticket.is_none() && polling && result["requestId"].as_u64() != number {
            return Err("播放器返回了其他壁纸切换的结果".to_owned().into());
        }
        let state = result["state"].as_str();
        match state {
            Some("legacy") => return Ok(None),
            Some("skipped") if only_if_empty => return Ok(Some(before.clone())),
            Some("loading") => {
                polling = true;
                transport_failure = None;
            }
            Some("busy") if !polling => {}
            Some("unknown") if ticket.is_some() => {
                // An unknown result can also mean the completed ticket was evicted.
                // Do not issue another switch after an ambiguous write.
                return Err(format!("无法确认壁纸切换是否已执行，壁纸 {id}").into());
            }
            Some("ready") => {
                let playback = result["playback"].clone();
                player.check_status(&playback)?;
                return selection_status(id, playback, None).map(Some);
            }
            Some("cancelled") if only_if_empty => return Ok(Some(before.clone())),
            Some(state @ ("cancelled" | "failed")) => {
                let detail = result["error"].as_str().unwrap_or("未收到首帧");
                crate::storage::log(root, "WARN", &format!(
                    "壁纸 {id} 加载请求 {}，{state}，{detail}",
                    result["requestId"]
                ));
                return Err(if state == "cancelled" {
                    "壁纸加载已取消".to_owned()
                } else {
                    describe_worker_failure(detail)
                        .unwrap_or("壁纸加载失败，详细信息已记录到日志")
                        .to_owned()
                }.into());
            }
            _ => return Err("播放器返回了未知的壁纸加载状态".to_owned().into()),
        }
        std::thread::sleep(SELECT_POLL_INTERVAL.min(remaining()));
    }
}

#[cfg(windows)]
fn describe_worker_failure(detail: &str) -> Option<&'static str> {
    // The composition attempt and the shared-texture retry may both be present.
    // Classify the final operation only. A deadline in the log is not a timeout.
    let result = detail.rsplit_once(" error=").map_or(detail, |(_, last)| last);
    if result.contains("Wallpaper worker timed out") {
        return Some(if result.contains("operation=Render") {
            "壁纸绘制超时，详细信息已记录到日志"
        } else {
            "壁纸加载超时，详细信息已记录到日志"
        });
    }
    if result.contains("0x887A0004") && result.contains("operation=Initialize") {
        if result.contains("last_phase=D3D12Device") {
            return Some("壁纸进程创建 DX12 设备失败（0x887A0004）。可在设置中切换显卡后重试。");
        }
        if result.contains("last_phase=D3D11Device") {
            return Some("壁纸进程创建 DX11 设备失败（0x887A0004）。可在设置中切换显卡后重试。");
        }
    }
    None
}

#[cfg(windows)]
fn selection_transport_interrupted(error: &str) -> bool {
    matches!(
        error,
        pipe_client::PLAYER_RESPONSE_TIMEOUT | "播放器已关闭通信" | "播放器未启动"
    ) || error.starts_with("播放器通信中断（")
}

#[cfg(windows)]
pub(crate) fn select_default(root: &Path, id: &str, pid: u64) -> Result<Value, String> {
    let (player, before) = SelectionPlayer::resolve(root)?;
    if u64::from(player.pid) != pid {
        return Err("播放器实例已变化".into());
    }
    if let Some(status) = select_async(root, &player, &before, id, true).map_err(|failure| failure.error)? {
        return Ok(status);
    }
    let reply = player.request(
        json!({"action":"selectPack","id":id,"onlyIfEmpty":true}),
        Duration::from_secs(12),
        None,
    )?;
    reply_result(reply)
}

#[cfg(not(windows))]
pub(crate) fn select_default(_root: &Path, _id: &str, _pid: u64) -> Result<Value, String> {
    Err("播放器通信仅支持 Windows".into())
}

#[cfg(windows)]
fn select_legacy(
    root: &Path, player: &SelectionPlayer, before: &Value, id: &str,
) -> Result<Value, SelectionFailure> {
    let mut attempted = false;
    let reply = player.request(
        json!({"action":"selectPack","id":id}),
        SELECT_REPLY_TIMEOUT,
        Some(&mut attempted),
    );
    if let Ok(reply) = &reply
        && reply["ok"] == false
    {
        let detail = rejection(reply);
        if let Some(message) = describe_worker_failure(&detail) {
            crate::storage::log(root, "WARN", &format!("壁纸 {id} 加载失败，{detail}"));
            return Err(message.to_owned().into());
        }
        return Err(detail.into());
    }
    match reply.and_then(|reply| {
        let status = reply_result(reply)?;
        player.check_status(&status)?;
        Ok(status)
    }) {
        Ok(status) => selection_status(id, status, None),
        Err(error) if !attempted => Err(error.into()),
        Err(error) => {
            let status = player
                .request(json!({"action":"status"}), SELECT_CONFIRM_TIMEOUT, None)
                .and_then(reply_result)
                .and_then(|status| {
                    player.check_status(&status)?;
                    Ok(status)
                })
                .map_err(|reason| format!("无法确认壁纸切换结果，{error}。{reason}"))?;
            let status = selection_status(id, status, Some(before))?;
            crate::storage::log(
                root,
                "INFO",
                &format!(
                    "未收到有效切换回执，已向原播放器 {} 确认壁纸 {id}",
                    player.pid
                ),
            );
            Ok(status)
        }
    }
}

#[cfg(not(windows))]
pub(crate) fn select_pack(_root: &Path, _id: &str) -> Result<(Value, Bundle), SelectionFailure> {
    Err("播放器通信仅支持 Windows".to_owned().into())
}

fn selection_status(
    id: &str,
    status: Value,
    before: Option<&Value>,
) -> Result<Value, SelectionFailure> {
    let Some(active) = status["packId"].as_str() else {
        return Err("无法确认壁纸切换结果，播放器未报告当前壁纸"
            .to_owned()
            .into());
    };
    if active != id {
        return Err(SelectionFailure {
            error: "壁纸切换未生效，已读取播放器当前选择".into(),
            observed: Some(status),
        });
    }
    if let Some(before) = before
        && before["packId"] == id
        && !status["importedRevision"].as_str().is_some_and(|revision| {
            !revision.is_empty() && before["importedRevision"].as_str() != Some(revision)
        })
    {
        return Err(SelectionFailure {
            error: "原播放器已在播放这款壁纸，无法确认本次切换".into(),
            observed: Some(status),
        });
    }
    Ok(status)
}

pub fn command(root: &Path, request: Value) -> Result<Value, String> {
    command_timeout(root, request, COMMAND_TIMEOUT)
}

pub(crate) fn command_timeout(
    root: &Path,
    mut request: Value,
    timeout: Duration,
) -> Result<Value, String> {
    let deadline = Instant::now() + timeout;
    let root = std::path::absolute(root).map_err(|error| error.to_string())?;
    let endpoint = installation_endpoint(&root)?;
    let path = root.to_str().ok_or("播放器运行目录无法编码")?;
    let fields = request.as_object_mut().ok_or("播放器请求必须是对象")?;
    if let Some(expected) = fields.get("expectedRuntimeRoot") {
        expect_runtime_root(expected, &endpoint)?;
    }
    fields.insert("expectedRuntimeRoot".into(), json!(path));
    let status_request = request["action"] == "status";
    let remaining = || deadline.saturating_duration_since(Instant::now());

    // Test tools can publish an explicit pipe for a --pipe player. Probe only
    // status before using that name, since the file can also be copied.
    if let Some(name) = explicit_endpoint(&root) {
        // Read-only identity discovery must also identify a copied foreign pipe;
        // a root-guarded probe would reject it before revealing its real root.
        let probe = json!({"action":"status"});
        if let Some((status, pid)) = explicit_status(
            exchange(&name, &probe, remaining(), pipe_client::request_timeout), &endpoint,
        )? {
            if status_request {
                if request.get("expectedPlayerPid").is_some_and(|expected| expected.as_u64() != Some(u64::from(pid))) {
                    return Err("播放器实例已变化".into());
                }
                return Ok(status);
            }
            return exchange(&name, &request, remaining(), |pipe, data, time| {
                pipe_client::request_timeout_for_pid(pipe, data, time, Some(pid))
            });
        }
    }
    let result = exchange(
        &endpoint,
        &request,
        remaining(),
        pipe_client::request_timeout,
    )?;
    if status_request {
        expect_runtime_root(&result["runtimeRoot"], &endpoint)?;
    }
    Ok(result)
}

fn explicit_endpoint(root: &Path) -> Option<String> {
    let stored = std::fs::read_to_string(root.join("data/player-pipe.txt")).ok()?;
    let name = stored.trim();
    let lower = name.to_ascii_lowercase();
    let generated = lower == "action75nativeplayer"
        || lower.starts_with("action75root-")
        || lower.strip_prefix("action75studio-").is_some_and(|suffix| {
            suffix.len() == 16 && suffix.bytes().all(|c| c.is_ascii_hexdigit())
        });
    (!generated && !name.is_empty()).then(|| name.to_owned())
}

fn explicit_status(reply: Result<Value, String>, endpoint: &str) -> Result<Option<(Value, u32)>, String> {
    let status = match reply {
        Err(error) if error == "播放器未启动" => return Ok(None),
        Err(error) => return Err(error),
        Ok(status) => status,
    };
    let root = status["runtimeRoot"].as_str().ok_or("显式播放器没有提供运行目录")?;
    let reported = installation_endpoint(Path::new(root))?;
    if reported != endpoint {
        // A copied installation may retain another installation's pipe file.
        // Only a positively identified foreign root is safe to ignore.
        return Ok(None);
    }
    let pid = status_pid(&status)?;
    Ok(Some((status, pid)))
}

fn status_pid(status: &Value) -> Result<u32, String> {
    status["playerPid"]
        .as_u64()
        .and_then(|pid| u32::try_from(pid).ok())
        .filter(|pid| *pid != 0)
        .ok_or_else(|| "播放器没有提供有效实例身份".into())
}

fn expect_runtime_root(value: &Value, endpoint: &str) -> Result<(), String> {
    if value
        .as_str()
        .and_then(|path| installation_endpoint(Path::new(path)).ok())
        .as_deref()
        == Some(endpoint)
    {
        Ok(())
    } else {
        Err("播放器运行目录与当前项目不一致".into())
    }
}

fn exchange(
    endpoint: &str,
    request: &Value,
    timeout: Duration,
    transport: impl FnOnce(&str, &Value, Duration) -> Result<Value, String>,
) -> Result<Value, String> {
    reply_result(transport(endpoint, request, timeout)?)
}

fn rejection(reply: &Value) -> String {
    reply["error"].as_str().unwrap_or("播放器请求失败").into()
}

fn reply_result(mut reply: Value) -> Result<Value, String> {
    if reply["ok"] == true {
        Ok(reply["result"].take())
    } else {
        Err(rejection(&reply))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[cfg(windows)]
    #[test]
    fn worker_device_errors_are_not_timeouts_or_transport_errors() {
        for api in ["D3D11", "D3D12"] {
            let detail = format!(
                "Wallpaper worker operation 0 failed (0x887A0004); operation=Initialize waited_ms=16 deadline_ms=15000 last_phase={api}Device"
            );
            let message = describe_worker_failure(&detail).unwrap();
            assert!(message.contains("0x887A0004") && message.contains(&api.replace("D3D", "DX")));
            assert!(!message.contains("超时"));
            assert!(!selection_transport_interrupted(message));
            let retry = format!("{detail} error=Wallpaper worker timed out; operation=Render");
            assert!(describe_worker_failure(&retry).unwrap().contains("绘制超时"));
        }
        assert_eq!(describe_worker_failure("Wallpaper is not available"), None);
        assert_eq!(describe_worker_failure("0x887A0004 operation=Initialize last_phase=PluginCreate"), None);
    }

    #[cfg(windows)]
    #[test]
    fn selection_recovers_lost_ack_and_poll_without_resending_begin() {
        let root = tempfile::tempdir().unwrap();
        let pid = std::process::id();
        let before = json!({
            "playerPid":pid, "runtimeRoot":root.path(), "packId":"old",
            "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true
        });
        let mut playback = before.clone();
        playback["packId"] = json!("new");
        let mut responses = 0;
        let expected = playback.clone();
        let probe = before.clone();
        let mut ticket = String::new();
        let endpoint = installation_endpoint(root.path()).unwrap();
        let server = pipe_client::test_server::spawn_responses(endpoint, 5, move |request| {
            responses += 1;
            let result = match responses {
                1 => probe.clone(),
                2 => {
                    assert_eq!(request["action"], "beginWallpaperSelection");
                    ticket = request["clientRequestId"].as_str().unwrap().to_owned();
                    assert_eq!(ticket.len(), 32);
                    return None;
                }
                _ => {
                    assert_eq!(request["action"], "wallpaperSelection");
                    assert_eq!(request["clientRequestId"], ticket);
                    if responses == 3 {
                        return None;
                    }
                    json!({
                        "requestId":19, "clientRequestId":ticket, "packId":"new",
                        "state": if responses == 4 { "loading" } else { "ready" },
                        "playback":expected
                    })
                }
            };
            Some(json!({"ok":true,"result":result}))
        });
        let (player, status) = SelectionPlayer::resolve(root.path()).unwrap();
        assert_eq!(
            select_async(root.path(), &player, &status, "new", false).map_err(|e| e.error).unwrap(),
            Some(playback)
        );
        let requests = server.join().unwrap();
        assert_eq!(requests.iter().filter(|r| r["action"] == "beginWallpaperSelection").count(), 1);
    }

    #[test]
    fn recovered_switch_requires_the_requested_selection_or_a_new_import_revision() {
        let other = json!({"packId":"old","importedRevision":""});
        let target = json!({"packId":"new","importedRevision":"first"});
        assert_eq!(
            selection_status("new", target.clone(), Some(&other)).ok(),
            Some(target.clone())
        );
        let failure = selection_status("new", other.clone(), Some(&other)).unwrap_err();
        assert_eq!(failure.observed, Some(other));
        let pending = selection_status("new", target.clone(), Some(&target)).unwrap_err();
        assert!(pending.error.contains("无法确认本次切换"));
        let updated = json!({"packId":"new","importedRevision":"second"});
        assert_eq!(
            selection_status("new", updated.clone(), Some(&target)).ok(),
            Some(updated)
        );
        assert!(selection_status("new", target, None).is_ok());
    }

    #[test]
    fn status_result_and_deadline_cross_the_transport_unchanged() {
        let deadline = Duration::from_millis(75);
        let result = exchange(
            "Action75Root-test",
            &json!({"action":"status"}),
            deadline,
            |pipe, request, timeout| {
                assert_eq!(pipe, "Action75Root-test");
                assert_eq!(request, &json!({"action":"status"}));
                assert_eq!(timeout, deadline);
                Ok(json!({"ok":true,"result":{"paused":false}}))
            },
        );
        assert_eq!(result.unwrap(), json!({"paused":false}));
    }

    #[test]
    fn host_rejection_and_transport_failure_remain_distinct() {
        let rejection = exchange("fixture", &json!({}), COMMAND_TIMEOUT, |_, _, _| {
            Ok(json!({"ok":false,"error":"stale revision"}))
        });
        let disconnected = exchange("fixture", &json!({}), COMMAND_TIMEOUT, |_, _, _| {
            Err("pipe unavailable".into())
        });
        assert_eq!(rejection.unwrap_err(), "stale revision");
        assert_eq!(disconnected.unwrap_err(), "pipe unavailable");
    }

    #[test]
    fn missing_error_keeps_legacy_fallback() {
        let result = exchange("fixture", &json!({}), COMMAND_TIMEOUT, |_, _, _| {
            Ok(json!({"ok":false}))
        });
        assert_eq!(result.unwrap_err(), "播放器请求失败");
    }

    #[test]
    fn explicit_probe_errors_cannot_be_hidden_by_an_absent_default_pipe() {
        for error in ["播放器权限不匹配（5）", "读取超时", "无效协议"] {
            assert_eq!(explicit_status(Err(error.into()), "unused-endpoint").unwrap_err(), error);
        }
        assert!(explicit_status(Err("播放器未启动".into()), "unused-endpoint").unwrap().is_none());
        assert!(explicit_status(Ok(json!({"playerPid":42})), "unused-endpoint").is_err());
    }

    #[cfg(windows)]
    #[test]
    fn copied_foreign_pipe_records_fall_back_but_invalid_local_identity_does_not() {
        let root = std::env::temp_dir().join(format!("action75-explicit-status-{}-{}", std::process::id(), std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos()));
        std::fs::create_dir(&root).unwrap();
        std::fs::create_dir(root.join("other")).unwrap();
        let endpoint = installation_endpoint(&root).unwrap();
        let foreign = json!({"runtimeRoot":root.join("other"),"playerPid":42});
        assert!(explicit_status(Ok(foreign), &endpoint).unwrap().is_none());
        let local = json!({"runtimeRoot":root,"playerPid":42});
        assert_eq!(explicit_status(Ok(local), &endpoint).unwrap().unwrap().1, 42);
        assert!(explicit_status(Ok(json!({"runtimeRoot":root,"playerPid":0})), &endpoint).is_err());
        std::fs::remove_dir_all(root).unwrap();
    }
}
