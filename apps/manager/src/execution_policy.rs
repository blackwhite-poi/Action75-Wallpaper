//! Typed collaboration protocol: only native code may classify and store execution choices.
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::path::Path;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum Capability { Builtin, Official, DataOnly, ExternalExecutable }

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum Decision { Ordinary, Sandbox, NeedsDecision }

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub enum Mode { Ordinary, Sandbox }

#[derive(Debug, Clone, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Descriptor {
    pub pack_id: String,
    pub revision_digest: String,
    pub revision: String,
    pub capability: Capability,
    pub decision: Decision,
    #[serde(default)]
    pub reason: String,
}

impl Descriptor {
    pub fn requires_choice(&self) -> bool { self.decision == Decision::NeedsDecision }
    pub fn same_revision(&self, other: &Self) -> bool {
        self.pack_id.eq_ignore_ascii_case(&other.pack_id) && self.revision == other.revision
            && self.revision_digest == other.revision_digest && self.capability == other.capability
    }
}

/// Decode only the native result. No authority ever comes from a manifest's display fields.
pub fn decode(pack_id: &str, reply: Value) -> Result<Descriptor, String> {
    let invalid = || "播放器返回的壁纸执行策略无效".to_owned();
    let policy: Descriptor = serde_json::from_value(reply).map_err(|_| invalid())?;
    if !policy.pack_id.eq_ignore_ascii_case(pack_id) {
        return Err(invalid());
    }
    match policy.capability {
        Capability::Builtin | Capability::Official | Capability::DataOnly => {
            if policy.decision != Decision::Ordinary { return Err(invalid()); }
        }
        Capability::ExternalExecutable => {
            if policy.revision.is_empty() || policy.revision.len() > 512
                || policy.revision.chars().any(char::is_control)
                || policy.revision_digest.len() != 64
                || !policy.revision_digest.bytes().all(|c| c.is_ascii_hexdigit())
            { return Err(invalid()); }
        }
    }
    Ok(policy)
}

pub fn get_request(id: &str, stage: Option<&Path>) -> Value {
    let mut request = json!({"action":"getPackExecutionPolicy","packId":id});
    if let Some(stage) = stage { request["trialDirectory"] = json!(stage); }
    request
}

pub fn set_request(policy: &Descriptor, mode: Mode, stage: Option<&Path>) -> Result<Value, String> {
    if policy.capability != Capability::ExternalExecutable {
        return Err("普通壁纸不需要选择执行模式".into());
    }
    let mut request = json!({"action":"setPackExecutionPolicy","packId":policy.pack_id,
        "revisionDigest":policy.revision_digest,"revision":policy.revision,"mode":mode});
    if let Some(stage) = stage { request["trialDirectory"] = json!(stage); }
    Ok(request)
}

pub fn confirm_choice(old: &Descriptor, mode: Mode, reply: Value) -> Result<Descriptor, String> {
    let policy = decode(&old.pack_id, reply)?;
    let expected = match mode { Mode::Ordinary => Decision::Ordinary, Mode::Sandbox => Decision::Sandbox };
    if !policy.same_revision(old) || policy.decision != expected {
        return Err("壁纸版本或执行方式已变化，请重新确认".into());
    }
    Ok(policy)
}

/// Offline policy inspection/commit invokes the native tool's parser only,
/// not the trial or a renderer. Native code validates the staged directory
/// and independently reopens its exact bytes before persisting any choice.
pub(crate) fn offline_command_cancellable(
    root: &Path,
    request: Value,
    cancel: Option<&std::sync::atomic::AtomicBool>,
) -> Result<Value, String> {
    use std::{
        io::Read,
        process::{Command, Stdio},
        sync::{atomic::Ordering, mpsc},
        thread,
        time::{Duration, Instant},
    };
    let cancelled = || cancel.is_some_and(|flag| flag.load(Ordering::Acquire));
    if cancelled() { return Err("已取消导入".into()); }
    let root = std::path::absolute(root).map_err(|e| e.to_string())?;
    let mut command = Command::new(crate::player(&root));
    command.arg("--execution-policy-command").arg(request.to_string())
        .arg("--root").arg(&root).current_dir(&root)
        .stdin(Stdio::null()).stderr(Stdio::null()).stdout(Stdio::piped());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(windows::Win32::System::Threading::CREATE_NO_WINDOW.0);
    }
    let mut child = command.spawn().map_err(|_| "无法检查壁纸的执行策略".to_owned())?;
    let Some(stdout) = child.stdout.take() else {
        let _ = child.kill(); let _ = child.wait();
        return Err("播放器返回的壁纸执行策略无效".into());
    };
    let (send, recv) = mpsc::sync_channel(1);
    thread::spawn(move || {
        let mut bytes = Vec::new();
        let result = stdout.take(64 * 1024 + 1).read_to_end(&mut bytes).map(|_| bytes);
        let _ = send.send(result);
    });
    // This is a parser-only, owned inspection subprocess. Cancel/timeout never
    // sends Stop to the normal player or to unrelated processes.
    let deadline = Instant::now() + Duration::from_secs(20);
    let status = loop {
        if cancelled() || Instant::now() >= deadline {
            let _ = child.kill(); let _ = child.wait();
            return Err(if cancelled() { "已取消导入".into() } else { "检查壁纸执行策略超时".into() });
        }
        match child.try_wait() {
            Ok(Some(status)) => break status,
            Ok(None) => thread::sleep(Duration::from_millis(25)),
            Err(_) => {
                let _ = child.kill(); let _ = child.wait();
                return Err("无法检查壁纸的执行策略".into());
            }
        }
    };
    let bytes = recv.recv_timeout(Duration::from_secs(1))
        .map_err(|_| "播放器返回的壁纸执行策略无效".to_owned())?
        .map_err(|_| "播放器返回的壁纸执行策略无效".to_owned())?;
    if bytes.len() > 64 * 1024 { return Err("播放器返回的壁纸执行策略无效".into()); }
    let mut reply: Value = serde_json::from_slice(&bytes)
        .map_err(|_| "播放器不支持壁纸执行策略，请更新软件".to_owned())?;
    if !status.success() || reply["ok"] != true {
        return Err(reply["error"].as_str().unwrap_or("无法检查壁纸的执行策略").to_owned());
    }
    Ok(reply["result"].take())
}

/// Equal-sized, deliberate choices; Escape/outside close is cancellation.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ModalChoice { Choose(Mode), Cancel }

pub fn modal(ctx: &eframe::egui::Context, id: &'static str, policy: &Descriptor) -> Option<ModalChoice> {
    modal_geometry(ctx, id, policy).0
}

#[derive(Clone, Copy, Debug)]
pub struct ModalGeometry {
    pub sandbox: eframe::egui::Pos2,
    pub ordinary: eframe::egui::Pos2,
    pub pixels_per_point: f32,
}

/// Geometry is read from real button Responses. It is only emitted by the
/// manager when an explicit screenshot of the rendered dialog is requested.
pub fn modal_geometry(ctx: &eframe::egui::Context, id: &'static str, policy: &Descriptor)
    -> (Option<ModalChoice>, ModalGeometry)
{
    dialog::show(ctx,id,policy,None)
}

#[path = "execution_dialog.rs"]
mod dialog;
pub use dialog::change_dialog;

#[cfg(test)]
mod tests {
    use super::*;
    fn descriptor() -> Value {
        json!({"packId":"fresh","revisionDigest":"a".repeat(64),"revision":"v-one",
               "capability":"externalExecutable","decision":"needsDecision","reason":"choice required"})
    }
    #[test]
    fn native_revision_authority_is_retained_and_other_replies_rejected() {
        let value = descriptor();
        let result = decode("fresh", value.clone()).unwrap();
        assert_eq!(result.revision_digest, "a".repeat(64));
        assert_eq!(result.revision, "v-one");
        assert_eq!(result.decision, Decision::NeedsDecision);
        assert!(decode("other", value.clone()).is_err());
        let mut forged = value.clone(); forged["revisionDigest"] = json!("invalid");
        assert!(decode("fresh", forged).is_err());
        let mut forged = value; forged["capability"] = json!("dataOnly");
        assert!(decode("fresh", forged).is_err());
    }
    #[test]
    fn geometry_is_from_real_buttons_and_never_automatically_chooses() {
        use eframe::egui;
        let ctx=egui::Context::default();
        let policy=decode("fresh",descriptor()).unwrap();
        let mut result = None;
        let mut frame=|events| {
            let _=ctx.run(egui::RawInput { events,
                screen_rect:Some(egui::Rect::from_min_size(egui::Pos2::ZERO,egui::vec2(1380.,880.))),
                ..Default::default() },|ctx| {
                result=Some(modal_geometry(ctx, "geometry-test", &policy));
            });
            result.unwrap()
        };
        let _=frame(vec![]);
        let (choice, geometry)=frame(vec![]);
        assert!(choice.is_none() && geometry.sandbox.y < geometry.ordinary.y);
        let pos=geometry.sandbox;
        let _=frame(vec![egui::Event::PointerMoved(pos)]);
        let _=frame(vec![egui::Event::PointerButton {pos,button:egui::PointerButton::Primary,
            pressed:true,modifiers:egui::Modifiers::NONE}]);
        let (choice, _)=frame(vec![egui::Event::PointerButton {pos,button:egui::PointerButton::Primary,
            pressed:false,modifiers:egui::Modifiers::NONE}]);
        assert_eq!(choice,Some(ModalChoice::Choose(Mode::Sandbox)));
    }

    #[test]
    fn cancelled_policy_inspection_never_starts_a_parser_process() {
        let flag = std::sync::atomic::AtomicBool::new(true);
        let missing = tempfile::tempdir().unwrap();
        assert_eq!(
            offline_command_cancellable(missing.path(), get_request("id", None), Some(&flag)).unwrap_err(),
            "已取消导入"
        );
    }

    #[test]
    fn explicit_choice_requires_same_revision_and_exact_mode_ack() {
        let before = decode("fresh", descriptor()).unwrap();
        let stage = Path::new(r"D:\library\.action75-import\v-one");
        let request = set_request(&before, Mode::Ordinary, Some(stage)).unwrap();
        assert_eq!(request["action"], "setPackExecutionPolicy");
        assert_eq!(request["revision"], "v-one");
        assert_eq!(request["revisionDigest"], "a".repeat(64));
        assert_eq!(request["mode"], "ordinary");
        assert_eq!(request["trialDirectory"], stage.to_str().unwrap());
        let mut approved = descriptor(); approved["decision"] = json!("ordinary");
        assert!(confirm_choice(&before, Mode::Ordinary, approved.clone()).is_ok());
        assert!(confirm_choice(&before, Mode::Sandbox, approved.clone()).is_err());
        approved["revision"] = json!("v-reimported");
        assert!(confirm_choice(&before, Mode::Ordinary, approved).is_err());
        let passive = decode("media", json!({"packId":"media","revisionDigest":"","revision":"",
          "capability":"dataOnly","decision":"ordinary"})).unwrap();
        assert!(!passive.requires_choice());
        assert!(set_request(&passive, Mode::Sandbox, None).is_err());
        for capability in ["official","builtin"] {
            let shipped = decode("shipped", json!({"packId":"shipped","revisionDigest":"c".repeat(64),
                "revision":"release","capability":capability,"decision":"ordinary"})).unwrap();
            assert!(!shipped.requires_choice());
            assert!(set_request(&shipped, Mode::Sandbox, None).is_err());
        }
    }
}
