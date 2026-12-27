//! Route commands to the player for this runtime directory.
use crate::{SettingsFailure, pack_model::Bundle, pipe_client, runtime_identity::installation_endpoint};
use serde_json::{Value, json};
use std::{
    path::Path,
    sync::mpsc,
    time::{Duration, Instant},
};

const COMMAND_TIMEOUT: Duration = Duration::from_secs(6);
const SELECT_REPLY_TIMEOUT: Duration = Duration::from_secs(6);
const SELECT_CONFIRM_TIMEOUT: Duration = Duration::from_secs(2);
#[cfg(windows)]
pub(crate) const SELECT_LOAD_TIMEOUT: Duration = Duration::from_secs(42);
#[cfg(windows)]
const SELECT_POLL_INTERVAL: Duration = Duration::from_millis(120);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UnconfirmedSwitch {
    Unknown,
    TimedOut,
}

pub(crate) struct SelectionFailure {
    pub error: String,
    pub observed: Option<Value>,
    pub policy: Option<crate::execution_policy::Descriptor>,
    pub unconfirmed: Option<UnconfirmedSwitch>,
}

impl SelectionFailure {
    pub(crate) fn unconfirmed(reason: UnconfirmedSwitch, error: impl Into<String>) -> Self {
        Self { unconfirmed: Some(reason), ..Self::from(error.into()) }
    }

    fn missing_reply(error: String) -> Self {
        let reason = if error == pipe_client::PLAYER_RESPONSE_TIMEOUT {
            UnconfirmedSwitch::TimedOut
        } else {
            UnconfirmedSwitch::Unknown
        };
        Self::unconfirmed(reason, error)
    }
}

impl From<String> for SelectionFailure {
    fn from(error: String) -> Self {
        Self {
            error,
            observed: None,
            policy: None,
            unconfirmed: None,
        }
    }
}

// A ready acknowledgement commits playback independently of the profile read.
pub(crate) struct SelectedPack {
    pub status: Value,
    pub bundle: Result<Bundle, String>,
}

type SelectionResult = Result<SelectedPack, SelectionFailure>;

// A single sender of begin commands is essential: even a cancelled pipe write
// can reach the player. Never let an older begin overtake the newest choice.
pub(crate) struct SelectionQueue(mpsc::Sender<(String, SelectionRequest)>);

pub(crate) struct SelectionTask {
    _keep_alive: mpsc::Sender<()>,
    accepted: mpsc::Receiver<()>,
    pub result: mpsc::Receiver<SelectionResult>,
}

struct SelectionRequest {
    cancelled: mpsc::Receiver<()>,
    accepted: mpsc::Sender<()>,
    complete: mpsc::Sender<SelectionResult>,
}

impl SelectionQueue {
    pub fn new(root: std::path::PathBuf) -> Self {
        let (tx, rx) = mpsc::channel::<(String, SelectionRequest)>();
        std::thread::spawn(move || {
            for (id, request) in rx {
                // A dropped task also coalesces queued clicks during a slow IPC.
                if request.current().is_ok() {
                    let result = select_pack(&root, &id, &request);
                    let _ = request.complete.send(result);
                }
            }
        });
        Self(tx)
    }

    pub fn submit(&self, id: String) -> SelectionTask {
        let (task, request) = SelectionRequest::pair();
        // A dead executor disconnects the result receiver, handled by worker().
        let _ = self.0.send((id, request));
        task
    }
}

impl SelectionTask {
    pub fn finish_dispatch(&self) {
        // Closing the panel should leave an accepted switch running in the
        // independent player. Never wait for shader compilation on exit.
        let _ = self.accepted.recv_timeout(Duration::from_millis(400));
    }
}

impl SelectionRequest {
    fn pair() -> (SelectionTask, Self) {
        let (keep_alive, cancelled) = mpsc::channel();
        let (ack, accepted) = mpsc::channel();
        let (complete, result) = mpsc::channel();
        (
            SelectionTask { _keep_alive: keep_alive, accepted, result },
            Self { cancelled, accepted: ack, complete },
        )
    }

    fn current(&self) -> Result<(), String> {
        match self.cancelled.try_recv() {
            Err(mpsc::TryRecvError::Empty) => Ok(()),
            _ => Err("壁纸加载已取消".into()),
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
        Self::resolve_with_timeout(root, COMMAND_TIMEOUT)
    }
    fn resolve_with_timeout(root: &Path, timeout: Duration) -> Result<(Self, Value), String> {
        use std::os::windows::io::FromRawHandle;
        use windows::Win32::System::Threading::{OpenProcess, PROCESS_SYNCHRONIZE};

        let deadline = Instant::now() + timeout;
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
            .map_err(|error| {
                if status["inputElevated"] == true
                    && error.code() == windows::Win32::Foundation::E_ACCESSDENIED
                {
                    pipe_client::PLAYER_ACCESS_DENIED.to_owned()
                } else {
                    format!("无法确认播放器实例，{error}")
                }
            })?;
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
fn select_pack(root: &Path, id: &str, request: &SelectionRequest) -> SelectionResult {
    let (player, before) = SelectionPlayer::resolve(root)?;
    // Older players only support the old sandbox path. The new player advertises
    // the authority protocol; never infer consent from the gallery manifest.
    if before["executionPolicyVersion"] == 1 && !id.is_empty() {
        request.current()?;
        let policy = crate::execution_policy::decode(id, player.request(
            crate::execution_policy::get_request(id, None), COMMAND_TIMEOUT, None)
            .and_then(reply_result)?)?;
        if policy.requires_choice() {
            return Err(SelectionFailure {
                error: "请选择壁纸执行模式".into(),
                observed: Some(before),
                policy: Some(policy),
                unconfirmed: None,
            });
        }
        request.current()?;
    }
    let selected = match select_async(root, &player, &before, id, Some(request), SELECT_LOAD_TIMEOUT) {
        Ok(Some(status)) => Ok(status),
        Ok(None) => {
            request.current()?;
            select_legacy(root, &player, id)
        }
        Err(error) => Err(error),
    };
    request.current()?;
    let status = selected.map_err(|mut failure| {
        // A status or policy query cannot resolve a missing receipt. In
        // particular, a consent prompt could accidentally replay this switch.
        if failure.unconfirmed.is_some() {
            return failure;
        }
        // Another switch may have committed just before this one replaced it.
        // Restore the actual playing profile, never a stale pre-click snapshot.
        if failure.observed.is_none() && !selection_transport_interrupted(&failure.error) {
            failure.observed = player
                .request(json!({"action":"status"}), SELECT_CONFIRM_TIMEOUT, None)
                .and_then(reply_result)
                .ok()
                .filter(|status| player.check_status(status).is_ok());
        }
        // The bytes may have changed between preflight and native admission.
        // Reinspect only a failed request; never retry selection automatically.
        if before["executionPolicyVersion"] == 1 && !id.is_empty()
            && failure.policy.is_none() && !selection_transport_interrupted(&failure.error)
        {
            failure.policy = player.request(crate::execution_policy::get_request(id, None),
                SELECT_CONFIRM_TIMEOUT, None).and_then(reply_result)
                .and_then(|value| crate::execution_policy::decode(id, value)).ok()
                .filter(|policy| policy.requires_choice());
        }
        // Native may reject before issuing a ticket (for example during logoff).
        if let Some(message) = describe_worker_failure(&failure.error) {
            crate::storage::log(root, "WARN", &format!("壁纸 {id} 加载失败，{}", failure.error));
            failure.error = message.into();
        }
        failure
    })?;
    // The switch has committed. A single failed read must never replay the
    // selection, or fetch a profile from a different player after a restart.
    let read = |timeout| player
        .request(json!({"action":"getPackSettings","id":id}), timeout, None)
        .and_then(reply_result);
    let mut settings = read(COMMAND_TIMEOUT);
    if matches!(&settings, Err(error) if !crate::damaged_profile_error(error)) {
        request.current()?;
        settings = read(SELECT_CONFIRM_TIMEOUT);
    }
    let bundle = settings.and_then(|reply| crate::decode_pack_reply(id, reply));
    Ok(SelectedPack { status, bundle })
}

// An expired write was rejected before admission. Expiring a later read says
// nothing about that write. In either ambiguous case only its ticket is safe.
#[cfg(windows)]
fn unresolved_receipt(reply: &Value, polling: bool) -> bool {
    reply["ok"] == false
        && (reply["outcomeUnknown"] == true || (polling && reply["notDispatched"] == true))
}

#[cfg(windows)]
fn select_async(
    root: &Path,
    player: &SelectionPlayer,
    before: &Value,
    id: &str,
    manual: Option<&SelectionRequest>,
    timeout: Duration,
) -> Result<Option<Value>, SelectionFailure> {
    if before["asyncWallpaperSelection"] != true {
        return Ok(None);
    }
    let started = Instant::now();
    let remaining = || timeout.saturating_sub(started.elapsed());
    let ticket = (before["wallpaperSelectionReplay"] == true)
        .then(crate::game_compat::win::random_token)
        .transpose()?;
    let only_if_empty = manual.is_none();
    let mut begin = json!({"action":"beginWallpaperSelection","id":id,"onlyIfEmpty":only_if_empty});
    if manual.is_some() {
        begin["replacePending"] = json!(true);
    }
    if let Some(ticket) = &ticket {
        begin["clientRequestId"] = json!(ticket);
    }
    let mut polling = false;
    let mut number = None::<u64>;
    let mut transport_failure = None;
    let wait = || {
        let delay = SELECT_POLL_INTERVAL.min(remaining());
        if let Some(request) = manual {
            let _ = request.cancelled.recv_timeout(delay);
        } else {
            std::thread::sleep(delay);
        }
    };
    loop {
        if let Some(request) = manual {
            request.current()?;
        }
        let time_left = remaining();
        if time_left.is_zero() {
            if !polling {
                return Err("播放器正在加载另一款壁纸".to_owned().into());
            }
            let detail = match transport_failure {
                Some(error) => format!("无法确认壁纸加载结果，壁纸 {id}，{error}"),
                None => format!("等待壁纸首帧超时，壁纸 {id}"),
            };
            return Err(SelectionFailure::unconfirmed(UnconfirmedSwitch::TimedOut, detail));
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
            Ok(reply) if unresolved_receipt(&reply, polling) => {
                let error = rejection(&reply);
                if ticket.is_none() && number.is_none() {
                    return Err(SelectionFailure::missing_reply(error));
                }
                polling = true;
                transport_failure = Some(error);
                wait();
                continue;
            }
            Ok(reply) if polling => reply_result(reply).map_err(SelectionFailure::missing_reply)?,
            Ok(reply) => reply_result(reply)?,
            Err(error) if (attempted || polling) && (ticket.is_some() || number.is_some())
                && selection_transport_interrupted(&error) => {
                player.ensure_alive().map_err(SelectionFailure::missing_reply)?;
                if transport_failure.is_none() {
                    crate::storage::log(root, "WARN", &format!(
                        "壁纸 {id} 切换通信短暂中断，操作 {}，{error}",
                        ticket.as_deref().unwrap_or_default()
                    ));
                }
                transport_failure = Some(error);
                // A write may have reached the player even when its acknowledgement
                // was lost. Recover that ticket through the read-only query.
                polling = true;
                wait();
                continue;
            }
            Err(error) if attempted || polling => return Err(SelectionFailure::missing_reply(error)),
            Err(error) => return Err(error.into()),
        };
        if let Some(request) = manual {
            request.current()?;
        }
        let state = result["state"].as_str();
        // Busy before admission is the only legacy response without a ticket
        // that permits retry. Never use an unrelated reply as fresh status.
        let busy = state == Some("busy") && !polling && result.get("clientRequestId").is_none();
        if (!busy && ticket.as_ref().is_some_and(|key| result["clientRequestId"] != *key))
            || result.get("packId").is_some_and(|pack| pack != id)
            || number.is_some_and(|n| state != Some("unknown") && result["requestId"] != n)
        {
            return Err(SelectionFailure::unconfirmed(
                UnconfirmedSwitch::Unknown, "播放器返回了其他壁纸切换的结果",
            ));
        }
        if matches!(state, Some("loading" | "ready")) {
            let received = result["requestId"].as_u64().ok_or_else(|| {
                SelectionFailure::unconfirmed(UnconfirmedSwitch::Unknown, "播放器未返回壁纸切换编号")
            })?;
            if number.replace(received).is_none() {
                if let Some(request) = manual {
                    let _ = request.accepted.send(());
                }
                crate::storage::log(root, "INFO", &format!(
                    "壁纸加载请求 {received} 已接收，壁纸 {id}，播放器 {}，用时 {} ms",
                    player.pid, started.elapsed().as_millis()
                ));
            }
        }
        match state {
            // Only a direct refusal before admission permits the synchronous
            // fallback. A ticket lookup must never authorize another write.
            Some("legacy") if !polling => return Ok(None),
            Some("skipped") if only_if_empty => return Ok(Some(before.clone())),
            Some("loading") => {
                polling = true;
                transport_failure = None;
            }
            Some("busy") if !polling => {}
            Some("unknown" | "legacy") => {
                // An unknown result can also mean the completed ticket was evicted.
                // Do not issue another switch after an ambiguous write.
                return Err(SelectionFailure::unconfirmed(
                    UnconfirmedSwitch::Unknown, format!("无法确认壁纸切换是否已执行，壁纸 {id}"),
                ));
            }
            Some("ready") => {
                let playback = result["playback"].clone();
                player.check_status(&playback).map_err(SelectionFailure::missing_reply)?;
                return selection_status(id, playback).map(Some);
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
                } else if only_if_empty {
                    // Setup still needs the original failure to decide whether a
                    // different wallpaper can run. Never route on translated text.
                    detail.to_owned()
                } else {
                    describe_worker_failure(detail)
                        .unwrap_or("壁纸加载失败，详细信息已记录到日志")
                        .to_owned()
                }.into());
            }
            Some("needsDecision") => return Err("请选择壁纸执行模式".to_owned().into()),
            _ => return Err(SelectionFailure::unconfirmed(
                UnconfirmedSwitch::Unknown, "播放器返回了未知的壁纸加载状态",
            )),
        }
        wait();
    }
}

fn final_worker_error(detail: &str) -> &str {
    // The composition attempt and the shared-texture retry may both be present.
    // Classify the final operation only. A deadline in the log is not a timeout.
    detail.rsplit_once(" error=").map_or(detail, |(_, last)| last)
}

fn isolation_failure(detail: &str) -> Option<&'static str> {
    // Profile creation precedes every native pack. The same HRESULT during
    // device initialization or worker launch must not disable the DX11 fallback.
    let (hr, _) = final_worker_error(detail)
        .strip_prefix("Create wallpaper AppContainer (HRESULT ")?
        .split_once(')')?;
    Some(match hr {
        "-2147023143" | "0x800706D9" => "Windows 无法创建壁纸隔离环境（0x800706D9）。请检查系统服务后重试，或在设置中复制诊断信息。",
        _ => "Windows 无法创建壁纸隔离环境。请稍后重试，若仍失败，请在设置中复制诊断信息。",
    })
}

fn unsupported_device(result: &str) -> Option<&'static str> {
    if !result.contains("0x887A0004") || !result.contains("operation=Initialize") {
        return None;
    }
    if result.contains("last_phase=D3D12Device") {
        Some("DX12")
    } else if result.contains("last_phase=D3D11Device") {
        Some("DX11")
    } else {
        None
    }
}

fn can_try_another_wallpaper(detail: &str) -> bool {
    // An idle snapshot alone cannot tell us whether an unacknowledged request
    // is still executing. Retry only a known incompatible or unavailable pack.
    let result = final_worker_error(detail);
    unsupported_device(result) == Some("DX12")
        || result.starts_with("No compatible Direct3D 12 graphics adapter")
        || result == "Wallpaper is not available"
        || result.starts_with("Wallpaper pack is unavailable or not supported")
}

pub fn describe_worker_failure(detail: &str) -> Option<&'static str> {
    if let Some(reason) = isolation_failure(detail) {
        return Some(reason);
    }
    let result = final_worker_error(detail);
    if result.contains("Open staged source (Win32 32)")
        || result.contains("Open staged source (Win32 33)")
        || result.contains("0x80070020")
    {
        return Some("壁纸文件正被占用，请稍后重新选择。若持续失败，请在设置中复制诊断信息。");
    }
    if result.contains("Create private worker desktop (Win32 624)")
        || result.contains("Windows session is ending")
    {
        return Some("Windows 会话正在结束，请重新登录后再试。");
    }
    if result.contains("Graphics output is unavailable") || result.contains("Graphics device was lost") {
        return Some("图形输出暂不可用，请在「设备与输出」确认键盘副屏连接后重试。");
    }
    if result.contains("Wallpaper pack is unavailable or not supported") {
        return Some("找不到可用的壁纸包，请刷新壁纸库或重新导入。");
    }
    if result.contains("Wallpaper worker exited") {
        return Some("壁纸进程已退出，请重新选择壁纸。若再次退出，请在设置中复制诊断信息。");
    }
    if result.contains("Wallpaper worker timed out") || result.contains("Wallpaper selection timed out") {
        return Some(if result.contains("operation=Render") {
            "壁纸绘制超时，请重新选择壁纸。若反复超时，可在设置中切换显卡后重试。"
        } else {
            "壁纸加载超时，请稍后重新选择。若反复超时，请在设置中复制诊断信息。"
        });
    }
    match unsupported_device(result) {
        Some("DX12") => Some("壁纸进程创建 DX12 设备失败（0x887A0004）。可在设置中切换显卡后重试。"),
        Some("DX11") => Some("壁纸进程创建 DX11 设备失败（0x887A0004）。可在设置中切换显卡后重试。"),
        _ => None,
    }
}

#[cfg(windows)]
fn selection_transport_interrupted(error: &str) -> bool {
    matches!(
        error,
        pipe_client::PLAYER_RESPONSE_TIMEOUT | "播放器已关闭通信" | "播放器未启动"
    ) || error.starts_with("播放器通信中断（")
}

pub(crate) fn select_first_available(
    root: &Path,
    playback: &Value,
    primary: &str,
    fallback: impl FnOnce() -> &'static str,
) -> Result<(), String> {
    let pid = status_pid(playback)?;
    let select = |id: &str| {
        if playback["asyncWallpaperSelection"] == true {
            select_default(root, id, pid)
        } else {
            command_timeout(
                root,
                json!({"action":"selectPack","id":id,"onlyIfEmpty":true,"expectedPlayerPid":pid}),
                Duration::from_secs(12),
            )
        }
    };
    if let Err(error) = select(primary) {
        // A timed-out switch may have succeeded. Never overwrite a newer choice.
        let observed = command(root, json!({"action":"status","expectedPlayerPid":pid}))
            .map_err(|reason| format!("{error}。无法确认播放器状态：{reason}"))?;
        if status_pid(&observed)? != pid {
            return Err("播放器实例已变化".into());
        }
        if observed["packId"].as_str() == Some("") && observed["restoringWallpaper"] != true {
            if !can_try_another_wallpaper(&error) {
                return Err(error);
            }
            let fallback = fallback();
            crate::storage::log(root, "WARN", &format!("默认壁纸未能加载，尝试 {fallback}，{error}"));
            select(fallback)?;
        }
    }
    Ok(())
}

pub(crate) fn restart_execution_policy(
    root: &Path, policy: &crate::execution_policy::Descriptor, mode: crate::execution_policy::Mode,
) -> Result<crate::execution_policy::Descriptor, String> {
    #[cfg(not(windows))]
    { let _ = (root, policy, mode); Err("播放器通信仅支持 Windows".into()) }
    #[cfg(windows)]
    {
        use crate::execution_policy::{self, Mode};
        let id = &policy.pack_id;
        let set = execution_policy::set_request(policy, mode, None)?;
        let (player, status) = SelectionPlayer::resolve(root)?;
        let rpc = |value| player.request(value, COMMAND_TIMEOUT, None).and_then(reply_result);
        let inspect = || execution_policy::decode(id, rpc(execution_policy::get_request(id, None))?);
        if status["packId"] != *id || inspect()? != *policy {
            return Err("壁纸版本或执行方式已变化，请重新确认".into());
        }
        // Retire the old worker before changing its authority. Only resume if
        // this same player is still idle. Never replay an ambiguous write.
        select_legacy(root, &player, "").map_err(|e| e.error)?;
        let saved = rpc(set).and_then(|reply| execution_policy::confirm_choice(policy, mode, reply));
        let resume = || select_default(root, id, player.pid);
        if saved.is_err() {
            if inspect().as_ref() == Ok(policy) && !policy.requires_choice() { let _ = resume(); }
            return saved;
        }
        let expected = match mode { Mode::Sandbox => "sandbox", Mode::Ordinary => "ordinary" };
        if !resume().is_ok_and(|s| s["packId"] == *id && s["nativeExecutionMode"] == expected) {
            return Err("运行方式已保存，未能确认重新加载结果，请检查播放状态".into());
        }
        saved
    }
}

#[cfg(windows)]
fn select_default(root: &Path, id: &str, pid: u32) -> Result<Value, String> {
    let (player, before) = SelectionPlayer::resolve(root)?;
    if player.pid != pid {
        return Err("播放器实例已变化".into());
    }
    if let Some(status) = select_async(root, &player, &before, id, None, SELECT_LOAD_TIMEOUT).map_err(|failure| failure.error)? {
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
fn select_default(_root: &Path, _id: &str, _pid: u32) -> Result<Value, String> {
    Err("播放器通信仅支持 Windows".into())
}

#[cfg(windows)]
fn select_legacy(
    root: &Path, player: &SelectionPlayer, id: &str,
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
        if unresolved_receipt(reply, false) {
            return Err(SelectionFailure::missing_reply(detail));
        }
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
        Ok(status) => selection_status(id, status),
        Err(error) if !attempted => Err(error.into()),
        // A subsequent status read has neither our ticket nor our target
        // revision. Even a changed importedRevision may be a different publish.
        Err(error) => Err(SelectionFailure::missing_reply(error)),
    }
}

#[cfg(not(windows))]
fn select_pack(_root: &Path, _id: &str, _request: &SelectionRequest) -> SelectionResult {
    Err("播放器通信仅支持 Windows".to_owned().into())
}

fn selection_status(id: &str, status: Value) -> Result<Value, SelectionFailure> {
    let Some(active) = status["packId"].as_str() else {
        return Err("无法确认壁纸切换结果，播放器未报告当前壁纸"
            .to_owned()
            .into());
    };
    if active != id {
        return Err(SelectionFailure {
            error: "壁纸切换未生效，已读取播放器当前选择".into(),
            observed: Some(status),
            policy: None,
            unconfirmed: None,
        });
    }
    Ok(status)
}

/// A queued settings operation belongs to the observed player generation.
#[derive(Clone, Copy, Default)]
pub(crate) struct SettingsRoute {
    pub pid: Option<u32>,
    pub deadline: Option<Instant>,
    pub blocked: bool,
}
pub(crate) fn pack_settings_command(root: &Path, request: Value, route: SettingsRoute) -> Result<Value, SettingsFailure> {
    if route.blocked {
        return Err("Wallpaper playback changed; refresh before applying settings".into());
    }
    let deadline = route.deadline.map_or(Instant::now() + Duration::from_secs(5),
        |closing| closing.min(Instant::now() + Duration::from_secs(5)));
    let remaining = || deadline.saturating_duration_since(Instant::now());
    if remaining().is_zero() {
        return Err("Wallpaper settings deadline expired; refresh before applying again".into());
    }
    if route.pid.is_none() {
        return if route.deadline.is_some() { command_timeout(root, request, remaining()) } else { command(root, request) }
            .map_err(Into::into);
    }
    #[cfg(windows)]
    {
        let (player, status) = SelectionPlayer::resolve_with_timeout(root, remaining())?;
        if Some(player.pid) != route.pid {
            return Err("Wallpaper playback changed; refresh before applying settings".into());
        }
        if status["asyncPackSettings"] != true {
            return reply_result(player.request(request, remaining(), None)?).map_err(Into::into);
        }
        let id = request["id"].as_str().ok_or("Missing wallpaper settings pack id")?.to_owned();
        let ticket = crate::game_compat::win::random_token()?;
        let mut begin = request;
        begin["clientSettingsRequestId"] = json!(ticket);
        let mut polling = false;
        let mut transport_failure = None;
        loop {
            player.ensure_alive()?;
            let left = deadline.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return Err(transport_failure.unwrap_or_else(||
                    "Wallpaper settings receipt timed out; refresh before applying again".into()));
            }
            let query = if polling {
                json!({"action":"packSettingsRequest","clientSettingsRequestId":ticket})
            } else { begin.clone() };
            let mut attempted = false;
            let response = player.request(query, left.min(Duration::from_millis(800)), Some(&mut attempted))
                .and_then(|reply| {
                    if unresolved_receipt(&reply, polling) { Err(rejection(&reply)) } else { Ok(reply) }
                });
            let result = match response {
                Ok(reply) => reply_result(reply)?,
                Err(error) if polling || attempted => {
                    // Query the same ticket after a lost or uncertain acknowledgement.
                    transport_failure = Some(error.into());
                    polling = true;
                    std::thread::sleep(Duration::from_millis(25).min(left));
                    continue;
                }
                Err(error) => return Err(error.into()),
            };
            if result["clientSettingsRequestId"].as_str() != Some(ticket.as_str()) {
                return Err("Player returned a different wallpaper settings ticket".into());
            }
            let state = result["state"].as_str().unwrap_or_default();
            if state != "unknown" && result["packId"].as_str() != Some(id.as_str()) {
                return Err("Player returned settings for a different wallpaper".into());
            }
            match state {
                "busy" if !polling => {}, // Explicitly not started; identical request may retry.
                "pending" => polling = true,
                "ready" => {
                    let bundle = result["bundle"].clone();
                    if bundle["packId"].as_str() != Some(id.as_str()) {
                        return Err("Player returned settings for a different wallpaper".into());
                    }
                    return Ok(bundle);
                }
                "failed" | "cancelled" => {
                    let error = result["error"].as_str().unwrap_or("Wallpaper settings transaction failed");
                    return Err(SettingsFailure {
                        detail: error.into(),
                        persisted: result["persisted"].as_bool(),
                    });
                }
                "unknown" => return Err("Wallpaper settings receipt is unknown; refresh before applying again".into()),
                _ => return Err("Invalid wallpaper settings transaction state".into()),
            }
            std::thread::sleep(Duration::from_millis(25).min(left));
        }
    }
    #[cfg(not(windows))]
    { command(root, request).map_err(Into::into) }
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
    fn mode_switch_rechecks_before_retiring_and_resumes_only_if_idle() {
        use crate::execution_policy::{self,Mode};
        for (old,new,mode,changed) in [
            ("ordinary","sandbox",Mode::Sandbox,false),
            ("sandbox","ordinary",Mode::Ordinary,false),
            ("sandbox","ordinary",Mode::Ordinary,true),
        ] {
            let root = tempfile::tempdir().unwrap();
            let mut status = json!({"running":true,"playerPid":std::process::id(),
                "runtimeRoot":root.path(),"packId":"fresh","nativeExecutionMode":old});
            let mut policy = json!({"packId":"fresh","revisionDigest":"a".repeat(64),
                "revision":"version","capability":"externalExecutable","decision":old});
            let expected = execution_policy::decode("fresh",policy.clone()).unwrap();
            if changed { policy["revisionDigest"] = json!("b".repeat(64)); }
            let server = pipe_client::test_server::spawn_responses(
                installation_endpoint(root.path()).unwrap(), if changed {2} else {6}, move |request| {
                    let result = match request["action"].as_str().unwrap() {
                        "status" => status.clone(),
                        "getPackExecutionPolicy" => policy.clone(),
                        "selectPack" => {
                            if request["id"] == "fresh" {
                                assert_eq!(request["onlyIfEmpty"],true);
                                assert_eq!(policy["decision"],new);
                                status["nativeExecutionMode"] = json!(new);
                            } else { assert_eq!(request["id"],""); }
                            status["packId"] = request["id"].clone();
                            status.clone()
                        }
                        "setPackExecutionPolicy" => {
                            assert_eq!(status["packId"],"");
                            assert_eq!(request["mode"],new);
                            policy["decision"] = json!(new);
                            policy.clone()
                        }
                        _ => panic!(),
                    };
                    Some(json!({"ok":true,"result":result}))
                });
            let result = restart_execution_policy(root.path(), &expected, mode);
            assert_eq!(result.is_ok(),!changed,"{result:?}");
            server.join().unwrap();
        }
    }

    #[cfg(windows)]
    #[test]
    fn executable_selection_never_launches_before_revision_bound_choice() {
        use crate::execution_policy::{self, Decision, Mode};
        let root = tempfile::tempdir().unwrap();
        let before = json!({"running":true,"playerPid":std::process::id(),
            "runtimeRoot":root.path(),"packId":"prior","executionPolicyVersion":1});
        let policy = json!({"packId":"fresh","revisionDigest":"a".repeat(64),
            "revision":"version-new","capability":"externalExecutable","decision":"needsDecision"});
        let original = before.clone();
        let descriptor = policy.clone();
        let server = pipe_client::test_server::spawn_responses(
            installation_endpoint(root.path()).unwrap(), 2, move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "status" => original.clone(),
                    "getPackExecutionPolicy" => descriptor.clone(),
                    other => panic!("execution before choice: {other}"),
                };
                Some(json!({"ok":true,"result":result}))
            });
        let queue = SelectionQueue::new(root.path().into());
        let request = queue.submit("fresh".into());
        let failure = request.result.recv_timeout(Duration::from_secs(4)).unwrap()
            .err().expect("unapproved external selection was executed");
        assert_eq!(failure.observed.unwrap()["packId"], "prior");
        let required = failure.policy.expect("missing exact-revision consent request");
        assert_eq!(required.decision, Decision::NeedsDecision);
        assert_eq!(required.revision, "version-new");
        assert_eq!(server.join().unwrap().len(), 2);

        // An explicit ordinary choice is separate from the selection IPC.
        let mut approved = policy;
        approved["decision"] = json!("ordinary");
        let approved_wire = approved.clone();
        let mut active = before.clone();
        active["packId"] = json!("fresh");
        let server = pipe_client::test_server::spawn_responses(
            installation_endpoint(root.path()).unwrap(), 5, move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "setPackExecutionPolicy" => {
                        assert_eq!(request["revisionDigest"], "a".repeat(64));
                        assert_eq!(request["revision"], "version-new");
                        assert_eq!(request["mode"], "ordinary");
                        approved_wire.clone()
                    }
                    "status" => before.clone(),
                    "getPackExecutionPolicy" => approved_wire.clone(),
                    "selectPack" => { assert_eq!(request["id"], "fresh"); active.clone() }
                    "getPackSettings" => json!({"packId":"fresh","schema":{},"values":{}}),
                    other => panic!("unexpected {other}"),
                };
                Some(json!({"ok":true,"result":result}))
            });
        let ack = command(root.path(), execution_policy::set_request(
            &required, Mode::Ordinary, None).unwrap()).unwrap();
        execution_policy::confirm_choice(&required, Mode::Ordinary, ack).unwrap();
        let selected = queue.submit("fresh".into());
        let result = selected.result.recv_timeout(Duration::from_secs(4)).unwrap()
            .map_err(|failure| failure.error).unwrap();
        assert_eq!(result.status["packId"], "fresh");
        let calls = server.join().unwrap();
        assert_eq!(calls.iter().map(|c| c["action"].as_str().unwrap()).collect::<Vec<_>>(),
            ["setPackExecutionPolicy","status","getPackExecutionPolicy","selectPack","getPackSettings"]);
    }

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
    fn one_serial_sender_coalesces_clicks_during_slow_begin_and_retries_legacy_busy() {
        let root = tempfile::tempdir().unwrap();
        let pid = std::process::id();
        let before = json!({
            "playerPid":pid, "runtimeRoot":root.path(), "packId":"original",
            "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true
        });
        let mut playback = before.clone();
        playback["packId"] = json!("final");
        let endpoint = installation_endpoint(root.path()).unwrap();
        let (started, blocking) = mpsc::channel();
        let (resume, wait) = mpsc::channel();
        let mut index = 0;
        let mut ticket = Value::Null;
        let server = pipe_client::test_server::spawn_responses(endpoint, 6, move |request| {
            index += 1;
            let response = match index {
                1 | 3 => {
                    assert_eq!(request["action"], "status");
                    before.clone()
                }
                2 => {
                    assert_eq!(request["id"], "slow");
                    started.send(()).unwrap();
                    wait.recv_timeout(Duration::from_secs(3)).unwrap();
                    json!({"requestId":1, "clientRequestId":request["clientRequestId"], "state":"loading"})
                }
                4 | 5 => {
                    assert_eq!(request["action"], "beginWallpaperSelection");
                    assert_eq!(request["replacePending"], true);
                    assert_eq!(request["onlyIfEmpty"], false);
                    assert_eq!(request["id"], "final");
                    if index == 4 {
                        ticket = request["clientRequestId"].clone();
                        json!({"state":"busy"})
                    } else {
                        assert_eq!(ticket, request["clientRequestId"]);
                        json!({"requestId":2, "clientRequestId":ticket, "state":"ready", "playback":playback})
                    }
                }
                _ => {
                    assert_eq!(request["action"], "getPackSettings");
                    assert_eq!(request["id"], "final");
                    json!({"packId":"final","schema":{},"values":{}})
                }
            };
            Some(json!({"ok":true,"result":response}))
        });
        let queue = SelectionQueue::new(root.path().into());
        let slow = queue.submit("slow".into());
        blocking.recv_timeout(Duration::from_secs(3)).unwrap();
        drop(slow);
        for n in 0..50 {
            drop(queue.submit(format!("superseded-{n}")));
        }
        let latest = queue.submit("final".into());
        resume.send(()).unwrap();
        let SelectedPack { status, bundle } = latest.result.recv_timeout(Duration::from_secs(4))
            .unwrap().map_err(|f| f.error).unwrap();
        assert_eq!(status["packId"], "final");
        assert_eq!(bundle.unwrap().pack_id, "final");
        assert_eq!(server.join().unwrap().len(), 6);
    }

    #[test]
    fn isolation_notice_matches_only_the_last_worker_operation() {
        let failed = "Create wallpaper AppContainer (HRESULT -2147023143)";
        let notice = describe_worker_failure(failed).unwrap();
        assert!(notice.contains("隔离环境") && notice.contains("0x800706D9"));
        let timeout = "Wallpaper worker timed out; operation=Render";
        assert_eq!(describe_worker_failure(&format!("{timeout} error={failed}")), Some(notice));
        assert_eq!(describe_worker_failure(&format!("{failed} error={timeout}")),
                   describe_worker_failure(timeout));
        assert_eq!(describe_worker_failure("Other operation (HRESULT -2147023143)"), None);
        let other = describe_worker_failure("Create wallpaper AppContainer (HRESULT -2147024891)").unwrap();
        assert!(other.contains("隔离环境") && !other.contains("0x800706D9"));
    }

    #[test]
    fn displayed_failure_tracks_the_final_operation() {
        for code in [32, 33] {
            let raw = format!(
                "Wallpaper worker timed out error=Open staged source (Win32 {code}) retries=11 stage_wait_ms=2000"
            );
            assert!(describe_worker_failure(&raw).unwrap().contains("占用"));
        }
        assert!(describe_worker_failure("Wallpaper worker exited (1073807364); operation=Render")
            .unwrap().contains("退出"));
        assert!(describe_worker_failure("Create private worker desktop (Win32 624)")
            .unwrap().contains("会话"));
        assert_eq!(describe_worker_failure("Open staged source (Win32 5)"), None);
    }

    #[cfg(windows)]
    fn dispatch_trace<T>(flag: &'static str, run: impl FnOnce(&Path) -> T) -> (T, Vec<Value>) {
        let root = tempfile::tempdir().unwrap();
        let status = json!({
            "playerPid":std::process::id(), "runtimeRoot":root.path(), "packId":"new",
            "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true, "asyncPackSettings":true
        });
        let mut polls = 0;
        let server = pipe_client::test_server::spawn_responses_until(
            installation_endpoint(root.path()).unwrap(), 8, Some("testDone"), move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "status" => status.clone(),
                    "testDone" => Value::Null,
                    "wallpaperSelection" | "packSettingsRequest" => {
                        polls += 1;
                        if polls == 1 {
                            // Expiring a read cannot settle the preceding write.
                            return Some(json!({"ok":false,"notDispatched":true,"error":"expired read"}));
                        }
                        json!({"state":"ready","packId":"new","requestId":21,
                               "clientRequestId":request["clientRequestId"],"playback":status,
                               "clientSettingsRequestId":request["clientSettingsRequestId"],
                               "bundle":{"packId":"new","revision":8}})
                    }
                    _ => return Some(json!({"ok":false,(flag):true,"error":"dispatch timeout"})),
                };
                Some(json!({"ok":true,"result":result}))
            },
        );
        let result = run(root.path());
        command(root.path(), json!({"action":"testDone"})).unwrap();
        (result, server.join().unwrap())
    }

    #[cfg(windows)]
    #[test]
    fn dispatch_unknown_selection_polls_only_the_original_ticket() {
        let (result, calls) = dispatch_trace("outcomeUnknown", |root| {
            let (player, status) = SelectionPlayer::resolve(root).unwrap();
            let (_task, request) = SelectionRequest::pair();
            select_async(root, &player, &status, "new", Some(&request), Duration::from_secs(3))
        });
        assert_eq!(result.map_err(|e| e.error).unwrap().unwrap()["packId"], "new");
        assert_eq!(calls.len(), 5);
        assert_eq!(calls[1]["action"], "beginWallpaperSelection");
        assert!(calls[1]["clientRequestId"].is_string());
        for poll in &calls[2..4] {
            assert_eq!(poll["action"], "wallpaperSelection");
            assert_eq!(poll["clientRequestId"], calls[1]["clientRequestId"]);
        }
    }

    #[cfg(windows)]
    #[test]
    fn dispatch_unknown_settings_polls_without_repeating_the_write() {
        for flag in ["outcomeUnknown", "notDispatched"] {
            let (result, calls) = dispatch_trace(flag, |root| {
                pack_settings_command(root, json!({"action":"setPackSettings","id":"new","values":{}}),
                    SettingsRoute { pid: Some(std::process::id()), ..Default::default() })
            });
            assert_eq!(calls[1]["action"], "setPackSettings");
            if flag == "notDispatched" {
                assert_eq!(result.unwrap_err().detail, "dispatch timeout");
                assert_eq!(calls.len(), 3);
                continue;
            }
            assert_eq!(result.unwrap()["revision"], 8);
            assert_eq!(calls.len(), 5);
            assert!(calls[1]["clientSettingsRequestId"].is_string());
            for poll in &calls[2..4] {
                assert_eq!(poll["action"], "packSettingsRequest");
                assert_eq!(poll["clientSettingsRequestId"], calls[1]["clientSettingsRequestId"]);
            }
        }
    }

    #[cfg(windows)]
    #[test]
    fn dispatch_unknown_without_a_ticket_is_distinct_from_an_expired_write() {
        for (legacy, replay, flag) in [
            (true, false, "notDispatched"), (false, true, "notDispatched"),
            (true, false, "outcomeUnknown"), (false, false, "outcomeUnknown"),
        ] {
            let (failure, calls) = dispatch_trace(flag, |root| {
                let (player, mut status) = SelectionPlayer::resolve(root).unwrap();
                if legacy {
                    select_legacy(root, &player, "new").unwrap_err()
                } else {
                    status["wallpaperSelectionReplay"] = json!(replay);
                    let (_task, request) = SelectionRequest::pair();
                    select_async(root, &player, &status, "new", Some(&request), Duration::from_secs(3)).unwrap_err()
                }
            });
            assert_eq!(failure.unconfirmed, (flag == "outcomeUnknown").then_some(UnconfirmedSwitch::Unknown));
            assert_eq!(calls.len(), 3);
            assert_eq!(calls[1]["action"], if legacy { "selectPack" } else { "beginWallpaperSelection" });
        }
    }

    #[cfg(windows)]
    #[test]
    fn lost_begin_ack_never_turns_a_ticket_query_into_a_second_switch() {
        let root = tempfile::tempdir().unwrap();
        let endpoint = installation_endpoint(root.path()).unwrap();
        let status = json!({
            "playerPid":std::process::id(), "runtimeRoot":root.path(), "packId":"a",
            "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true
        });
        let server = pipe_client::test_server::spawn_responses_until(
            endpoint, 8, Some("testDone"), move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "status" => status.clone(),
                    "beginWallpaperSelection" => return None,
                    "wallpaperSelection" => json!({
                        "state":"legacy", "clientRequestId":request["clientRequestId"], "packId":"b"
                    }),
                    _ => Value::Null,
                };
                Some(json!({"ok":true, "result":result}))
            },
        );
        let queue = SelectionQueue::new(root.path().into());
        let task = queue.submit("b".into());
        let result = task.result.recv_timeout(Duration::from_secs(4)).unwrap();
        command(root.path(), json!({"action":"testDone"})).unwrap();
        let calls = server.join().unwrap();
        let actions: Vec<_> = calls.iter().map(|r| r["action"].as_str().unwrap()).collect();
        assert_eq!(actions, ["status", "beginWallpaperSelection", "wallpaperSelection", "testDone"]);
        assert_eq!(calls[1]["clientRequestId"], calls[2]["clientRequestId"]);
        assert!(result.is_err());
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
        let (_task, request) = SelectionRequest::pair();
        assert_eq!(
            select_async(root.path(), &player, &status, "new", Some(&request), SELECT_LOAD_TIMEOUT)
                .map_err(|e| e.error).unwrap(),
            Some(playback)
        );
        let requests = server.join().unwrap();
        assert_eq!(requests.iter().filter(|r| r["action"] == "beginWallpaperSelection").count(), 1);
    }

    #[cfg(windows)]
    #[test]
    fn selection_rejects_a_foreign_receipt_even_if_playback_id_matches() {
        for field in ["packId", "requestId", "clientRequestId"] {
            let root = tempfile::tempdir().unwrap();
            let endpoint = installation_endpoint(root.path()).unwrap();
            let status = json!({
                "playerPid":std::process::id(), "runtimeRoot":root.path(), "packId":"a",
                "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true
            });
            let server = pipe_client::test_server::spawn_responses(endpoint, 3, move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "status" => status.clone(),
                    "beginWallpaperSelection" => json!({
                        "state":"loading", "clientRequestId":request["clientRequestId"],
                        "packId":"b", "requestId":7
                    }),
                    "wallpaperSelection" => {
                        let mut playback = status.clone();
                        playback["packId"] = json!("b");
                        let mut receipt = json!({
                            "state":"ready", "requestId":7, "clientRequestId":request["clientRequestId"],
                            "packId":"b", "playback":playback
                        });
                        receipt[field] = if field == "requestId" { json!(6) } else { json!("foreign") };
                        receipt
                    }
                    action => panic!("unexpected {action}"),
                };
                Some(json!({"ok":true, "result":result}))
            });
            let (player, status) = SelectionPlayer::resolve(root.path()).unwrap();
            let (_task, request) = SelectionRequest::pair();
            let failure = select_async(root.path(), &player, &status, "b", Some(&request),
                                       SELECT_LOAD_TIMEOUT).unwrap_err();
            assert_eq!(failure.unconfirmed, Some(UnconfirmedSwitch::Unknown), "{field}");
            server.join().unwrap();
        }
    }

    #[cfg(windows)]
    #[test]
    fn selection_query_timeout_leaves_the_original_ticket_unconfirmed() {
        let root = tempfile::tempdir().unwrap();
        let endpoint = installation_endpoint(root.path()).unwrap();
        let status = json!({
            "playerPid":std::process::id(), "runtimeRoot":root.path(), "packId":"a",
            "asyncWallpaperSelection":true, "wallpaperSelectionReplay":true
        });
        let server = pipe_client::test_server::spawn_responses(endpoint, 3, move |request| {
            let result = match request["action"].as_str().unwrap() {
                "status" => status.clone(),
                "beginWallpaperSelection" => json!({
                    "state":"loading", "clientRequestId":request["clientRequestId"],
                    "packId":"b", "requestId":7
                }),
                "wallpaperSelection" => {
                    std::thread::sleep(Duration::from_millis(800));
                    return None;
                }
                action => panic!("unexpected {action}"),
            };
            Some(json!({"ok":true, "result":result}))
        });
        let (player, status) = SelectionPlayer::resolve(root.path()).unwrap();
        let (_task, request) = SelectionRequest::pair();
        let result = select_async(root.path(), &player, &status, "b", Some(&request),
                                  Duration::from_millis(650)).unwrap_err();
        assert_eq!(result.unconfirmed, Some(UnconfirmedSwitch::TimedOut));
        let calls = server.join().unwrap();
        assert_eq!(calls[2]["action"], "wallpaperSelection");
        assert_eq!(calls[2]["clientRequestId"], calls[1]["clientRequestId"]);
    }

    #[cfg(windows)]
    #[test]
    fn lost_legacy_reply_cannot_be_confirmed_by_a_changed_id_or_revision() {
        for (id, revision) in [("b", ""), ("a", "old"), ("a", "another-publish")] {
            check_lost_legacy_reply(id, revision);
        }
    }

    #[cfg(windows)]
    fn check_lost_legacy_reply(id: &'static str, revision: &'static str) {
        let root = tempfile::tempdir().unwrap();
        let mut status = json!({
            "playerPid":std::process::id(), "runtimeRoot":root.path(), "packId":"a",
            "importedRevision":"old"
        });
        let server = pipe_client::test_server::spawn_responses_until(
            installation_endpoint(root.path()).unwrap(), 6, Some("testDone"), move |request| {
                let result = match request["action"].as_str().unwrap() {
                    "status" => status.clone(),
                    "selectPack" => {
                        status["packId"] = json!(id);
                        status["importedRevision"] = json!(revision);
                        return None;
                    }
                    "getPackSettings" => json!({"packId":id,"schema":{},"values":{}}),
                    _ => Value::Null,
                };
                Some(json!({"ok":true, "result":result}))
            },
        );
        let queue = SelectionQueue::new(root.path().into());
        let task = queue.submit(id.into());
        let result = task.result.recv_timeout(Duration::from_secs(4)).unwrap();
        command(root.path(), json!({"action":"testDone"})).unwrap();
        let calls = server.join().unwrap();
        let failure = result.err().expect("a foreign revision is not our receipt");
        assert_eq!(failure.unconfirmed, Some(UnconfirmedSwitch::Unknown));
        assert_eq!(calls.iter().filter(|r| r["action"] == "selectPack").count(), 1);
        assert!(!calls.iter().any(|r| r["action"] == "getPackSettings"));
    }

    #[test]
    fn direct_switch_receipt_requires_the_requested_selection() {
        let other = json!({"packId":"old","importedRevision":""});
        let failure = selection_status("new", other.clone()).unwrap_err();
        assert_eq!(failure.observed, Some(other));
        for revision in ["", "first", "second"] {
            let target = json!({"packId":"new","importedRevision":revision});
            assert_eq!(selection_status("new", target.clone()).ok(), Some(target));
        }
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
