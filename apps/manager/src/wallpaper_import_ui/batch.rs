use super::{ImportProgress, Outcome, Receipt};
use eframe::egui;
use std::{
    path::{Path, PathBuf},
    sync::atomic::Ordering,
    vec::IntoIter,
};

#[derive(Clone, Copy)]
pub(super) enum Decision {
    Update,
    Skip,
}

pub(super) struct Batch {
    remaining: IntoIter<PathBuf>,
    current: String,
    pub decision: Option<Decision>,
    pub remember: bool,
    pub stopping: bool,
    pub receipts: Vec<Receipt>,
    pub report: Report,
}

#[derive(Default)]
pub(super) struct Report {
    added: usize,
    updated: usize,
    skipped: usize,
    failed: usize,
    stopped: usize,
    entries: Vec<(String, Result<String, String>)>,
    show_details: bool,
}

fn filename(path: &Path) -> String {
    path.file_name()
        .unwrap_or(path.as_os_str())
        .to_string_lossy()
        .into_owned()
}

impl Batch {
    pub fn new(first: &Path, remaining: IntoIter<PathBuf>) -> Self {
        Self {
            remaining,
            current: filename(first),
            decision: None,
            remember: false,
            stopping: false,
            receipts: Vec::new(),
            report: Report::default(),
        }
    }

    pub fn has_more(&self) -> bool {
        self.remaining.len() > 0
    }

    pub fn label(&self) -> String {
        let index = self.report.entries.len() + 1;
        format!(
            "{index} / {} · {}",
            index + self.remaining.len(),
            self.current
        )
    }

    pub fn status(&mut self, ui: &mut egui::Ui, progress: Option<&ImportProgress>) {
        ui.horizontal(|ui| {
            ui.spinner();
            if self.stopping {
                ui.label("正在停止导入，已完成的壁纸会保留…");
                return;
            }
            let can_cancel = progress.is_some_and(|p| !p.claimed.load(Ordering::Acquire));
            let label = format!("正在导入 {}", self.label());
            let size = egui::vec2((ui.available_width() - 100.).max(0.), 30.);
            ui.allocate_ui_with_layout(
                size,
                egui::Layout::left_to_right(egui::Align::Center),
                |ui| {
                    ui.add(egui::Label::new(&label).truncate())
                        .on_hover_text(label);
                },
            );
            if ui
                .add_enabled(self.has_more() || can_cancel, egui::Button::new("停止导入"))
                .on_hover_text("保留已完成的壁纸，停止导入其余压缩包")
                .clicked()
            {
                self.stopping = true;
                if let Some(progress) = progress {
                    progress.cancel();
                }
            }
        });
        ui.ctx()
            .request_repaint_after(std::time::Duration::from_millis(150));
    }

    pub fn advance(&mut self, result: Result<Outcome, String>) -> Option<PathBuf> {
        let report = &mut self.report;
        let entry = match result {
            Ok(Outcome::Published(receipt)) => {
                let action = if receipt.updated {
                    report.updated += 1;
                    "已更新"
                } else {
                    report.added += 1;
                    "已导入"
                };
                let message = format!("{action}「{}」", receipt.name);
                self.receipts.push(receipt);
                Ok(message)
            }
            Ok(Outcome::AlreadyInstalled(_)) => {
                report.skipped += 1;
                Ok("已跳过，壁纸库中已有相同内容".into())
            }
            Ok(Outcome::Skipped) => {
                report.skipped += 1;
                Ok("已跳过更新".into())
            }
            Ok(Outcome::Cancelled) => {
                self.stopping = true;
                report.stopped += 1;
                Ok("已取消".into())
            }
            Err(error) => {
                report.failed += 1;
                Err(error)
            }
            Ok(Outcome::Confirm(_) | Outcome::Policy(_, _)) => unreachable!("choices must be resolved before advancing"),
        };
        report
            .entries
            .push((std::mem::take(&mut self.current), entry));
        if self.stopping {
            report.stopped += self.remaining.len();
            for path in self.remaining.by_ref() {
                report.entries.push((filename(&path), Ok("未开始".into())));
            }
            return None;
        }
        let next = self.remaining.next()?;
        self.current = filename(&next);
        Some(next)
    }
}

impl Report {
    fn summary(&self) -> String {
        let heading = if self.stopped > 0 {
            "导入已停止"
        } else {
            "导入完成"
        };
        let mut text = format!("{heading} · 共 {} 个", self.entries.len());
        for (action, count) in [
            ("新增", self.added),
            ("更新", self.updated),
            ("跳过", self.skipped),
            ("失败", self.failed),
            ("未导入", self.stopped),
        ] {
            if count > 0 {
                text.push_str(&format!(" · {action} {count}"));
            }
        }
        text
    }

    pub fn status(&mut self, ui: &mut egui::Ui) -> bool {
        ui.horizontal_wrapped(|ui| {
            if self.failed > 0 {
                ui.colored_label(ui.visuals().error_fg_color, self.summary());
            } else {
                ui.label(self.summary());
            }
            if ui.link("查看详情").clicked() {
                self.show_details = true;
            }
            ui.small_button("关闭").clicked()
        })
        .inner
    }

    pub fn details(&mut self, ctx: &egui::Context) {
        if !self.show_details {
            return;
        }
        let modal = action75_manager::popup_style::show(ctx, egui::Id::new("wallpaper-import-details"), |ui| {
            ui.set_width(460.);
            ui.heading("批量导入详情");
            ui.label(self.summary());
            if self.updated > 0 {
                ui.weak("重新选择已更新的壁纸后即可使用新版本。");
            }
            ui.add_space(8.);
            egui::ScrollArea::vertical()
                .max_height((ctx.content_rect().height() - 272.).clamp(96., 320.))
                .show(ui, |ui| {
                    for (name, result) in &self.entries {
                        ui.separator();
                        ui.label(name);
                        match result {
                            Ok(message) => ui.weak(message),
                            Err(error) => ui.colored_label(ui.visuals().error_fg_color, error),
                        };
                    }
                });
            ui.add_space(8.);
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                ui.button("关闭").clicked()
            })
            .inner
        });
        self.show_details = !(modal.inner || modal.should_close());
    }
}

#[cfg(test)]
mod tests;
