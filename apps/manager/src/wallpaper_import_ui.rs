use action75_manager::wallpaper_import::{self, Preparation, PreparedImport, Receipt};
use eframe::egui;
use std::{
    path::{Path, PathBuf},
    sync::{
        Arc,
        atomic::{AtomicBool, AtomicU64, Ordering},
        mpsc,
    },
    thread,
};

use crate::{folder_picker, online_wallpapers};

mod batch;
use batch::{Batch, Decision, Report};

enum Outcome {
    Published(Receipt),
    AlreadyInstalled(Receipt),
    Cancelled,
    Skipped,
    Confirm(Box<PreparedImport>),
    Policy(Box<PreparedImport>, action75_manager::execution_policy::Descriptor),
}

#[derive(Default)]
enum Phase {
    #[default]
    Idle,
    Choose(folder_picker::Selection),
    Choosing(
        folder_picker::Selection,
        mpsc::Receiver<folder_picker::SelectionReply>,
    ),
    Working(mpsc::Receiver<Result<Outcome, String>>),
    Confirm(Box<PreparedImport>),
    Policy(Box<PreparedImport>, action75_manager::execution_policy::Descriptor),
}

#[derive(Default)]
struct ImportProgress {
    media: bool,
    downloading: AtomicBool,
    // Only one side may leave preparation: cancel or commit.
    claimed: AtomicBool,
    cancelled: AtomicBool,
    copied: AtomicU64,
    total: AtomicU64,
}

impl ImportProgress {
    fn cancel(&self) {
        if !self.claimed.swap(true, Ordering::AcqRel) {
            self.cancelled.store(true, Ordering::Release);
        }
    }
}

#[derive(Default)]
pub struct ImportFlow {
    phase: Phase,
    progress: Option<Arc<ImportProgress>>,
    batch: Option<Batch>,
    report: Option<Report>,
    notice: Option<Result<String, String>>,
    policy_announced: bool,
    pub reveal: Option<String>,
}

impl Drop for ImportFlow {
    fn drop(&mut self) {
        if let Some(progress) = &self.progress {
            progress.cancel();
        }
    }
}

impl ImportFlow {
    pub fn choose(&mut self, kind: folder_picker::Selection) {
        if !self.busy() {
            self.phase = Phase::Choose(kind);
            self.notice = None;
            self.report = None;
        }
    }

    pub fn online(
        &mut self,
        root: &Path,
        ctx: &egui::Context,
        package: online_wallpapers::Package,
    ) {
        if self.busy() {
            return;
        }
        self.notice = None;
        self.report = None;
        let progress = Arc::new(ImportProgress {
            downloading: AtomicBool::new(true),
            ..Default::default()
        });
        self.progress = Some(progress.clone());
        let notify = ctx.clone();
        let root = root.to_owned();
        self.run(ctx, move || {
            let scratch = tempfile::tempdir().map_err(|e| format!("无法创建临时目录，{e}"))?;
            let zip = scratch.path().join("wallpaper.zip");
            let download = package.download(&zip, &progress.cancelled);
            progress.downloading.store(false, Ordering::Relaxed);
            notify.request_repaint();
            if progress.cancelled.load(Ordering::Acquire) {
                return Ok(Outcome::Cancelled);
            }
            download?;
            let preparation = wallpaper_import::prepare_zip_cancellable(
                &root,
                &zip,
                Some(&package.id),
                &progress.cancelled,
            );
            Self::finish_preparation(preparation, &progress, None)
        });
    }

    fn finish_preparation(
        preparation: Result<Preparation, String>,
        progress: &ImportProgress,
        decision: Option<Decision>,
    ) -> Result<Outcome, String> {
        if progress.claimed.swap(true, Ordering::AcqRel) {
            return Ok(Outcome::Cancelled);
        }
        match preparation? {
            Preparation::Installed(receipt) => Ok(Outcome::AlreadyInstalled(receipt)),
            Preparation::PolicyRequired(pack, policy) => Ok(Outcome::Policy(pack, policy)),
            Preparation::Ready(pack) if pack.update_names().is_some() => match decision {
                None => Ok(Outcome::Confirm(pack)),
                Some(Decision::Update) => pack.publish().map(Outcome::Published),
                Some(Decision::Skip) => Ok(Outcome::Skipped),
            },
            Preparation::Ready(pack) => pack.publish().map(Outcome::Published),
        }
    }

    pub fn busy(&self) -> bool {
        !matches!(self.phase, Phase::Idle)
    }

    pub fn button(&mut self, ui: &mut egui::Ui, enabled: bool) {
        let available = enabled && !self.busy();
        let interactive = ui
            .add_enabled(
                available,
                egui::Button::new(egui::RichText::new("导入").size(13.))
                    .frame_when_inactive(false)
                    .min_size(egui::vec2(0., 30.))
                    .right_text(egui::Atom::custom(
                        ui.id().with("import-chevron"),
                        egui::vec2(8., 8.),
                    )),
            )
            .on_hover_cursor(egui::CursorIcon::PointingHand);
        let c = egui::pos2(
            interactive.rect.right() - ui.spacing().button_padding.x - 4.,
            interactive.rect.center().y,
        );
        let stroke = ui.style().interact(&interactive).fg_stroke;
        for dx in [-3., 3.] {
            ui.painter()
                .line_segment([c + egui::vec2(dx, -1.5), c + egui::vec2(0., 1.5)], stroke);
        }
        if available {
            egui::Popup::menu(&interactive).show(|ui| action75_manager::popup_style::menu(ui, |ui| {
                ui.set_width(184.);
                ui.spacing_mut().item_spacing.y = 2.;
                ui.spacing_mut().button_padding.x = 10.;
                for (label, kind) in [
                    ("视频或图片", folder_picker::Selection::Media),
                    ("ZIP 压缩包（可多选）", folder_picker::Selection::Zip),
                    ("壁纸文件夹", folder_picker::Selection::Folder),
                ] {
                    if matches!(kind, folder_picker::Selection::Zip) {
                        ui.add_space(2.);
                        ui.separator();
                        ui.add_space(2.);
                        ui.horizontal(|ui| {
                            ui.add_space(10.);
                            ui.label(egui::RichText::new("互动壁纸").small().weak());
                        });
                    }
                    let row = egui::Button::new(label)
                        .frame_when_inactive(false)
                        .min_size(egui::vec2(ui.available_width(), 34.));
                    if ui
                        .add(row)
                        .on_hover_cursor(egui::CursorIcon::PointingHand)
                        .clicked()
                    {
                        self.choose(kind);
                        ui.close();
                    }
                }
            }));
        }
    }

    pub fn open_picker(&mut self, frame: &eframe::Frame, ctx: &egui::Context) {
        if let Phase::Choose(kind) = self.phase {
            let title = match kind {
                folder_picker::Selection::Folder => "选择要导入的壁纸文件夹",
                folder_picker::Selection::Zip => "选择互动壁纸 ZIP（按住 Ctrl 或 Shift 可多选）",
                folder_picker::Selection::Media => "选择视频或图片",
            };
            match folder_picker::open_dialog(frame, ctx, PathBuf::new(), title, kind) {
                Ok(receiver) => self.phase = Phase::Choosing(kind, receiver),
                Err(error) => self.failed(format!("无法打开选择窗口，{error}")),
            }
        }
    }

    fn start_local(
        &mut self,
        root: &Path,
        ctx: &egui::Context,
        kind: folder_picker::Selection,
        path: PathBuf,
    ) {
        let root = root.to_owned();
        let decision = self.batch.as_ref().and_then(|batch| batch.decision);
        let progress = Arc::new(ImportProgress {
            media: kind == folder_picker::Selection::Media,
            ..Default::default()
        });
        self.progress = Some(progress.clone());
        self.run(ctx, move || {
            let preparation = match kind {
                folder_picker::Selection::Media => wallpaper_import::prepare_media(
                    &root,
                    &path,
                    &progress.cancelled,
                    |copied, total| {
                        progress.total.store(total, Ordering::Relaxed);
                        progress.copied.store(copied, Ordering::Relaxed);
                    },
                ),
                folder_picker::Selection::Zip => wallpaper_import::prepare_zip_cancellable(
                    &root,
                    &path,
                    None,
                    &progress.cancelled,
                ),
                folder_picker::Selection::Folder => {
                    wallpaper_import::prepare_cancellable(&root, &path, &progress.cancelled)
                }
            };
            Self::finish_preparation(preparation, &progress, decision)
        });
    }

    // Return all changes together so the gallery only reloads once, even if the last ZIP fails.
    pub fn poll(&mut self, root: &Path, ctx: &egui::Context) -> Vec<Receipt> {
        match &self.phase {
            Phase::Choosing(kind, receiver) => {
                let kind = *kind;
                let result = match receiver.try_recv() {
                    Ok(result) => result,
                    Err(mpsc::TryRecvError::Empty) => return vec![],
                    Err(mpsc::TryRecvError::Disconnected) => Err("文件选择已中断".into()),
                };
                self.phase = Phase::Idle;
                match result {
                    Ok(paths) => {
                        let mut paths = paths.into_iter();
                        if let Some(first) = paths.next() {
                            if kind == folder_picker::Selection::Zip && paths.len() > 0 {
                                self.batch = Some(Batch::new(&first, paths));
                            }
                            self.start_local(root, ctx, kind, first);
                        }
                    }
                    Err(error) => self.failed(error),
                }
            }
            Phase::Working(receiver) => {
                let result = match receiver.try_recv() {
                    Ok(result) => result,
                    Err(mpsc::TryRecvError::Empty) => return vec![],
                    Err(mpsc::TryRecvError::Disconnected) => {
                        Err("导入任务已中断，请重新选择".into())
                    }
                };
                self.phase = Phase::Idle;
                self.progress = None;
                if let Ok(Outcome::Policy(pack, policy)) = result {
                    if self.batch.as_ref().is_some_and(|batch| batch.stopping) {
                        self.discard(ctx, pack, Outcome::Cancelled);
                        return vec![];
                    }
                    self.policy_announced = false;
                    self.phase = Phase::Policy(pack, policy);
                    return vec![];
                }
                if let Ok(Outcome::Confirm(pack)) = result {
                    if self.batch.as_ref().is_some_and(|batch| batch.stopping) {
                        self.discard(ctx, pack, Outcome::Cancelled);
                        return vec![];
                    }
                    self.phase = Phase::Confirm(pack);
                    return vec![];
                }
                if let Some(mut batch) = self.batch.take() {
                    if let Some(next) = batch.advance(result) {
                        self.batch = Some(batch);
                        self.start_local(root, ctx, folder_picker::Selection::Zip, next);
                        return vec![];
                    }
                    self.report = Some(batch.report);
                    return batch.receipts;
                }
                match result {
                    Ok(Outcome::Published(receipt)) => {
                        self.notice = Some(Ok(if receipt.updated {
                            format!("已更新「{}」，重新选择后使用新版本", receipt.name)
                        } else {
                            format!("已导入「{}」", receipt.name)
                        }));
                        return vec![receipt];
                    }
                    Ok(Outcome::AlreadyInstalled(receipt)) => {
                        self.notice = Some(Ok(format!("「{}」已在壁纸库中", receipt.name)));
                        return vec![receipt];
                    }
                    Ok(Outcome::Cancelled | Outcome::Skipped) => {
                        self.notice = Some(Ok("已取消导入".into()))
                    }
                    Ok(Outcome::Confirm(_) | Outcome::Policy(_, _)) => unreachable!(),
                    Err(error) => self.failed(error),
                }
            }
            _ => {}
        }
        vec![]
    }

    fn run(
        &mut self,
        ctx: &egui::Context,
        work: impl FnOnce() -> Result<Outcome, String> + Send + 'static,
    ) {
        let (send, receive) = mpsc::channel();
        let notify = ctx.clone();
        let worker = send.clone();
        if let Err(error) = thread::Builder::new()
            .name("wallpaper-import".into())
            .spawn(move || {
                let _ = worker.send(work());
                notify.request_repaint();
            })
        {
            // Report startup failures through the same queue as a rejected archive.
            let _ = send.send(Err(format!("无法开始导入，{error}")));
            ctx.request_repaint();
        }
        self.phase = Phase::Working(receive);
    }

    fn discard(&mut self, ctx: &egui::Context, pack: Box<PreparedImport>, outcome: Outcome) {
        // Dropping a staged package deletes files and releases the exclusive library lock.
        self.run(ctx, move || {
            drop(pack);
            Ok(outcome)
        });
    }

    fn failed(&mut self, error: String) {
        self.phase = Phase::Idle;
        self.progress = None;
        self.notice = Some(Err(error));
    }

    pub fn status(&mut self, ui: &mut egui::Ui) {
        if let Some(batch) = &mut self.batch {
            batch.status(ui, self.progress.as_deref());
        } else if let Some(report) = &mut self.report {
            if report.status(ui) {
                self.report = None;
            }
        } else if matches!(self.phase, Phase::Working(_)) {
            ui.horizontal(|ui| {
                ui.spinner();
                if let Some(progress) = &self.progress {
                    let total = progress.total.load(Ordering::Relaxed);
                    let copied = progress.copied.load(Ordering::Relaxed);
                    if progress.cancelled.load(Ordering::Acquire) {
                        ui.label("正在取消导入…");
                    } else if progress.claimed.load(Ordering::Acquire) {
                        ui.label("正在完成导入…");
                    } else if progress.downloading.load(Ordering::Relaxed) {
                        ui.label("正在下载壁纸…");
                    } else if !progress.media {
                        ui.label("正在检查并试播壁纸…");
                    } else if copied < total {
                        ui.label(format!(
                            "正在复制媒体文件 · {:.0}%",
                            100. * copied as f64 / total as f64
                        ));
                    } else {
                        ui.label("正在准备壁纸并生成封面…");
                    }
                    if ui
                        .add_enabled(
                            !progress.claimed.load(Ordering::Acquire),
                            egui::Button::new("取消"),
                        )
                        .clicked()
                    {
                        progress.cancel();
                    }
                    ui.ctx()
                        .request_repaint_after(std::time::Duration::from_millis(150));
                } else {
                    ui.label("正在应用更新…");
                }
            });
        } else if let Some(result) = &self.notice {
            let dismissed = ui
                .horizontal_top(|ui| {
                    let width = ui.available_width() - 60.;
                    let text = match result {
                        Ok(message) => egui::RichText::new(message).weak(),
                        Err(error) => egui::RichText::new(format!("导入失败，{error}"))
                            .color(ui.visuals().error_fg_color),
                    };
                    ui.allocate_ui_with_layout(
                        egui::vec2(width.max(0.), 20.),
                        egui::Layout::top_down(egui::Align::Min),
                        |ui| {
                            ui.add(egui::Label::new(text).wrap());
                        },
                    );
                    ui.small_button("关闭").clicked()
                })
                .inner;
            if dismissed {
                self.notice = None;
            }
        }
    }

    pub(crate) fn execution_choice_visible(&self) -> bool {
        matches!(self.phase, Phase::Policy(_, _)) && self.policy_announced
    }

    pub fn confirm(&mut self, root: &Path, ctx: &egui::Context, capture_geometry: bool) {
        use action75_manager::execution_policy::{self, ModalChoice};
        if let Phase::Policy(_, policy) = &self.phase {
            let stop = self.batch.as_ref().is_some_and(|batch| batch.stopping);
            let choice = if stop { Some(ModalChoice::Cancel) }
                else {
                    let (choice, geometry) = execution_policy::modal_geometry(ctx, "import-execution-policy", policy);
                    if capture_geometry {
                        let scale = geometry.pixels_per_point;
                        action75_manager::storage::log(root, "INFO", &format!(
                            "execution-choice screenshot geometry sandbox_x_px={} sandbox_y_px={} ordinary_x_px={} ordinary_y_px={} pixels_per_point={scale:.3}",
                            (geometry.sandbox.x*scale).round() as i32, (geometry.sandbox.y*scale).round() as i32,
                            (geometry.ordinary.x*scale).round() as i32, (geometry.ordinary.y*scale).round() as i32,
                        ));
                    }
                    if !self.policy_announced {
                        self.policy_announced = true;
                        // QA can wait on an actual rendered modal without storing the
                        // user's package path, ID, hash, or execution choice.
                        action75_manager::storage::log(root, "INFO", "external execution choice modal shown source=import");
                    }
                    choice
                };
            if let Some(choice) = choice { self.resolve_policy(ctx, choice); }
            return;
        }
        if let Some(report) = &mut self.report {
            report.details(ctx);
            return;
        }
        let Phase::Confirm(pack) = &self.phase else {
            return;
        };
        let Some((installed, proposed)) = pack.update_names() else {
            return;
        };
        let modal = action75_manager::popup_style::show(ctx, egui::Id::new("wallpaper-import-update"), |ui| {
            ui.set_width(380.);
            ui.heading("更新壁纸？");
            ui.add_space(8.);
            if let Some(batch) = &self.batch {
                ui.weak(batch.label());
            }
            ui.label(if proposed == installed {
                format!("「{installed}」已在壁纸库中。是否导入新版本？")
            } else {
                format!("壁纸库已有「{installed}」。要用「{proposed}」更新这款壁纸吗？")
            });
            ui.label("兼容的参数会保留，新版本会在重新选择或重启后使用。");
            if let Some(batch) = &mut self.batch
                && batch.has_more()
            {
                ui.add_space(8.);
                ui.add(crate::frost::toggle(&mut batch.remember, "对本批后续的更新使用相同选择", true));
            }
            ui.add_space(12.);
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                let update = ui.button("更新壁纸").clicked();
                let skip = self.batch.is_some() && ui.button("跳过").clicked();
                let cancel = ui
                    .button(if self.batch.is_some() {
                        "停止导入"
                    } else {
                        "取消"
                    })
                    .clicked();
                (update, skip, cancel)
            })
            .inner
        });
        let (update, skip, cancel) = modal.inner;
        if update || skip || cancel || modal.should_close() {
            let decision = if update {
                Some(Decision::Update)
            } else if skip {
                Some(Decision::Skip)
            } else {
                None
            };
            self.resolve_update(ctx, decision);
        }
    }

    fn resolve_policy(&mut self, ctx: &egui::Context, choice: action75_manager::execution_policy::ModalChoice) {
        use action75_manager::execution_policy::ModalChoice;
        let Phase::Policy(pack, policy) = std::mem::take(&mut self.phase) else { return; };
        match choice {
            ModalChoice::Cancel => {
                if let Some(batch) = &mut self.batch { batch.stopping = true; }
                self.discard(ctx, pack, Outcome::Cancelled);
            }
            ModalChoice::Choose(mode) => {
                let decision = self.batch.as_ref().and_then(|batch| batch.decision);
                let progress = Arc::new(ImportProgress::default());
                self.progress = Some(progress.clone());
                self.run(ctx, move || {
                    let result = pack.approve_and_trial(policy, mode, Some(&progress.cancelled));
                    Self::finish_preparation(result, &progress, decision)
                });
            }
        }
    }

    fn resolve_update(&mut self, ctx: &egui::Context, decision: Option<Decision>) {
        let Phase::Confirm(pack) = std::mem::take(&mut self.phase) else {
            return;
        };
        if let Some(batch) = &mut self.batch {
            if batch.remember {
                batch.decision = decision;
            }
            batch.stopping = decision.is_none();
        }
        match decision {
            Some(Decision::Update) => self.run(ctx, move || pack.publish().map(Outcome::Published)),
            Some(Decision::Skip) => self.discard(ctx, pack, Outcome::Skipped),
            None => self.discard(ctx, pack, Outcome::Cancelled),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_one_of_cancel_and_finish_can_win() {
        let progress = ImportProgress::default();
        progress.cancel();
        assert!(progress.cancelled.load(Ordering::Acquire));
        assert!(matches!(
            ImportFlow::finish_preparation(Err("trial stopped".into()), &progress, None),
            Ok(Outcome::Cancelled)
        ));
        let progress = ImportProgress::default();
        let ready = Preparation::Installed(Receipt {
            id: "active".into(),
            name: "Active".into(),
            updated: false,
        });
        assert!(matches!(
            ImportFlow::finish_preparation(Ok(ready), &progress, None),
            Ok(Outcome::AlreadyInstalled(_))
        ));
        progress.cancel();
        assert!(!progress.cancelled.load(Ordering::Acquire));
    }
}
