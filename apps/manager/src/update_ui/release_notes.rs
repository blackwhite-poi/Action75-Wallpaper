use action75_manager::software_update::notes::{self, CURRENT, Notes, Startup};
use eframe::egui::{self, Align, Color32, FontId, RichText, Stroke, vec2};
use std::{
    path::Path,
    sync::mpsc::{self, Receiver},
};

mod markdown;

pub(super) struct Dialog {
    startup: Option<Startup>,
    notes: Option<Notes>,
    loading: Option<Receiver<Option<Notes>>>,
    painted: bool,
}

impl Dialog {
    pub(super) fn start(root: &Path, ctx: &egui::Context, failed: bool) -> Option<Self> {
        let startup = Startup::read(root, failed)?;
        if !startup.pending {
            startup.remember(root);
            return None;
        }
        let mut dialog = Self {
            startup: Some(startup),
            notes: notes::cached(root, CURRENT),
            loading: None,
            painted: false,
        };
        if dialog.notes.is_none() {
            dialog.fetch(root, ctx);
        }
        ctx.send_viewport_cmd(egui::ViewportCommand::Minimized(false));
        ctx.send_viewport_cmd(egui::ViewportCommand::Focus);
        Some(dialog)
    }

    fn fetch(&mut self, root: &Path, ctx: &egui::Context) {
        let (send, recv) = mpsc::channel();
        self.loading = Some(recv);
        let ctx = ctx.clone();
        let root = root.to_owned();
        std::thread::spawn(move || {
            let _ = send.send(notes::load(&root, CURRENT));
            ctx.request_repaint();
        });
    }

    pub(super) fn show(&mut self, root: &Path, ctx: &egui::Context) -> bool {
        if let Some(rx) = &self.loading {
            match rx.try_recv() {
                Ok(notes) => {
                    self.notes = notes;
                    self.loading = None;
                }
                Err(mpsc::TryRecvError::Disconnected) => self.loading = None,
                Err(mpsc::TryRecvError::Empty) => {}
            }
        }
        let action = view(
            ctx,
            self.notes.as_ref(),
            self.loading.is_some(),
            action75_manager::i18n::english(),
        );
        // A modal's first frame may only measure the content. A failed window
        // creation, hidden setup wizard or playback warning must not consume it.
        if (self.painted || action.close)
            && let Some(startup) = self.startup.take()
        {
            startup.remember(root);
        }
        self.painted = true;
        if action.retry {
            self.fetch(root, ctx);
        }
        action.close
    }
}

#[derive(Default)]
struct Action {
    retry: bool,
    close: bool,
}

fn view(ctx: &egui::Context, release: Option<&Notes>, loading: bool, english: bool) -> Action {
    let t = |zh: &'static str, en: &'static str| if english { en } else { zh };
    let screen = ctx.content_rect();
    let compact = screen.width() < 540. || screen.height() < 480.;
    let margin = if compact { 14 } else { 24 };
    let width = (screen.width() - 2. * margin as f32 - 30.).clamp(230., 570.);
    let height = (screen.height() - if compact { 184. } else { 234. }).clamp(45., 382.);
    let dark = ctx.style().visuals.dark_mode;
    let accent = if dark {
        Color32::from_rgb(141, 197, 255)
    } else {
        Color32::from_rgb(26, 92, 179)
    };
    let button = Color32::from_rgb(28, 93, 183);
    let frame = egui::Frame::popup(&ctx.style())
        .inner_margin(margin)
        .corner_radius(17)
        .fill(if dark {
            Color32::from_rgb(31, 34, 41)
        } else {
            Color32::from_rgb(252, 253, 255)
        });
    let mut action = Action::default();
    let modal = egui::Modal::new("release-notes".into())
        .frame(frame)
        .backdrop_color(Color32::from_black_alpha(110))
        .show(ctx, |ui| {
            ui.set_width(width);
            ui.spacing_mut().item_spacing = vec2(8., if compact { 4. } else { 8. });
            ui.horizontal(|ui| {
                if width >= 320. {
                    let (rect, _) = ui.allocate_exact_size(vec2(42., 42.), egui::Sense::hover());
                    let center = rect.center();
                    ui.painter()
                        .circle_filled(center, 21., accent.gamma_multiply(0.12));
                    let check = [
                        center + vec2(-8., 0.),
                        center + vec2(-2., 6.),
                        center + vec2(9., -6.),
                    ];
                    ui.painter().add(egui::Shape::line(
                        check.to_vec(),
                        Stroke::new(2.5_f32, accent),
                    ));
                    ui.add_space(3.);
                }
                ui.vertical(|ui| {
                    ui.set_width((ui.available_width() - 40.).max(140.));
                    ui.spacing_mut().item_spacing.y = 2.;
                    ui.label(RichText::new(t("更新内容", "What's new")).font(
                        crate::ui_style::display_font(if compact { 21. } else { 25. }),
                    ));
                    ui.horizontal_wrapped(|ui| {
                        ui.label(RichText::new(format!("v{CURRENT}")).color(accent).size(14.));
                        if let Some(date) = release.and_then(Notes::date) {
                            ui.label(RichText::new(format!("·  {date}")).weak().size(13.));
                        }
                    });
                });
                if ui
                    .add(
                        egui::Button::new(RichText::new("×").size(22.))
                            .frame(false)
                            .min_size(vec2(30., 30.)),
                    )
                    .on_hover_text(t("关闭", "Close"))
                    .clicked()
                {
                    action.close = true;
                }
            });
            ui.separator();
            egui::ScrollArea::vertical()
                .id_salt("release-body")
                .auto_shrink([false, true])
                .max_height(height)
                .min_scrolled_height(36.)
                .show(ui, |ui| {
                    ui.set_width((width - 16.).max(1.));
                    ui.set_min_height(height.min(90.));
                    if let Some(notes) = release {
                        let body = notes
                            .body
                            .as_deref()
                            .filter(|s| !s.trim().is_empty())
                            .unwrap_or(t(
                                "此版本没有附加说明。",
                                "No additional notes for this release.",
                            ));
                        markdown::body(ui, notes.title(), body, accent);
                    } else if loading {
                        ui.horizontal(|ui| {
                            ui.spinner();
                            ui.label(t(
                                "正在读取 GitHub 发布说明…",
                                "Loading GitHub release notes…",
                            ));
                        });
                    } else {
                        ui.label(t(
                            "暂时无法获取此版本的发布说明。",
                            "Release notes for this version are unavailable.",
                        ));
                        action.retry = ui.button(t("重试", "Retry")).clicked();
                    }
                });
            ui.separator();
            ui.horizontal(|ui| {
                if let Some(url) = notes::original(release)
                    && ui
                        .add(
                            egui::Button::new(
                                RichText::new(if width < 300. {
                                    "GitHub"
                                } else {
                                    t("在 GitHub 查看原文", "View on GitHub")
                                })
                                .color(accent)
                                .size(14.),
                            )
                            .frame(false)
                            .min_size(vec2(0., 36.)),
                        )
                        .clicked()
                {
                    ctx.open_url(egui::OpenUrl::new_tab(url));
                }
                ui.with_layout(egui::Layout::right_to_left(Align::Center), |ui| {
                    action.close |= ui
                        .add(
                            egui::Button::new(
                                RichText::new(t("知道了", "Got it"))
                                    .font(FontId::proportional(15.))
                                    .color(Color32::WHITE),
                            )
                            .corner_radius(9)
                            .min_size(vec2(94., 36.))
                            .fill(button),
                        )
                        .clicked();
                });
            });
        });
    action.close |= modal.should_close();
    action
}

#[cfg(test)]
mod tests;
