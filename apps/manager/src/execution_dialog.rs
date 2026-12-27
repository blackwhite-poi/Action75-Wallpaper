use super::{Decision, Descriptor, ModalChoice, ModalGeometry, Mode};
use eframe::egui::{self, Color32, RichText, Stroke, vec2};

pub fn change_dialog(
    ctx: &egui::Context,
    policy: &Descriptor,
    restart: bool,
) -> Option<ModalChoice> {
    show(ctx, "change-execution", policy, Some(restart)).0
}

pub(super) fn show(
    ctx: &egui::Context,
    id: &'static str,
    policy: &Descriptor,
    change: Option<bool>,
) -> (Option<ModalChoice>, ModalGeometry) {
    let target = match (change, policy.decision) {
        (Some(_), Decision::Sandbox) => Some(Mode::Ordinary),
        (Some(_), Decision::Ordinary) => Some(Mode::Sandbox),
        _ => None,
    };
    let sandbox = target == Some(Mode::Sandbox);
    let response = crate::popup_style::show(ctx, egui::Id::new(id), |ui| {
        let w = (ctx.content_rect().width() - 72.).clamp(280., 428.);
        ui.set_width(w);
        let dark = ui.visuals().dark_mode;
        let ink = ui.visuals().text_color();
        let muted = ui.visuals().weak_text_color();
        let accent = match (dark, sandbox) {
            (true, false) => Color32::from_rgb(244, 184, 102),
            (false, false) => Color32::from_rgb(160, 85, 13),
            (true, true) => Color32::from_rgb(114, 206, 181),
            (false, true) => Color32::from_rgb(25, 110, 94),
        };
        ui.spacing_mut().item_spacing.y = 6.;
        let mut choice = None;
        let mut geometry = ModalGeometry {
            sandbox: egui::Pos2::ZERO,
            ordinary: egui::Pos2::ZERO,
            pixels_per_point: ctx.pixels_per_point(),
        };
        ui.horizontal(|ui| {
            let (r, _) = ui.allocate_exact_size(vec2(36., 36.), egui::Sense::hover());
            let p = ui.painter();
            p.circle_filled(r.center(), 18., accent.gamma_multiply(0.12));
            let c = r.center();
            let line = Stroke::new(1.8_f32, accent);
            p.add(egui::Shape::closed_line(
                vec![
                    c + vec2(0., -11.),
                    c + vec2(9., -7.),
                    c + vec2(8., 3.),
                    c + vec2(5., 8.),
                    c + vec2(0., 11.),
                    c + vec2(-5., 8.),
                    c + vec2(-8., 3.),
                    c + vec2(-9., -7.),
                ],
                line,
            ));
            if sandbox {
                p.line_segment([c + vec2(-4., 0.), c + vec2(-1., 3.)], line);
                p.line_segment([c + vec2(-1., 3.), c + vec2(4., -3.)], line);
            } else {
                p.line_segment([c - vec2(0., 5.), c], line);
                p.circle_filled(c + vec2(0., 4.), 1.2, accent);
            }
            ui.add_space(4.);
            ui.vertical(|ui| {
                ui.spacing_mut().item_spacing.y = 2.;
                ui.label(
                    RichText::new(match target {
                        None => "选择壁纸运行方式",
                        Some(Mode::Ordinary) => "切换到普通模式？",
                        Some(Mode::Sandbox) => "切换到沙箱模式？",
                    })
                    .size(crate::popup_style::TITLE)
                    .strong()
                    .color(ink),
                );
                ui.horizontal(|ui| {
                    ui.label(RichText::new("壁纸 ID").small().color(muted));
                    ui.add(
                        egui::Label::new(RichText::new(&policy.pack_id).small())
                            .wrap()
                            .selectable(true),
                    );
                });
            });
        });
        ui.add_space(9.);
        if sandbox {
            ui.label(
                "此版本包含外部可执行扩展。沙箱将限制扩展访问文件和网络，有助于降低运行风险。",
            );
            ui.label(RichText::new("部分特效可能无法显示，壁纸也可能运行不稳定。").color(accent));
        } else {
            ui.label("此版本包含外部可执行扩展，运行后可能危害您的计算机。");
            ui.label(
                RichText::new(if target.is_some() {
                    "普通模式会关闭沙箱保护。请仅在信任壁纸来源时继续。"
                } else {
                    "如果不确定壁纸来源，建议使用沙箱模式。"
                })
                .color(accent),
            );
            if target.is_some() {
                ui.label("扩展可访问您有权访问的文件和网络，不会获得管理员权限。");
            }
        }
        ui.add_space(7.);
        if target.is_none() {
            for (i, (label, detail, mode)) in [
                (
                    "沙箱运行",
                    "限制文件和网络访问，部分特效可能失效或运行不稳定。",
                    Mode::Sandbox,
                ),
                (
                    "普通权限运行",
                    "可访问您有权访问的文件和网络，不会获得管理员权限。",
                    Mode::Ordinary,
                ),
            ]
            .into_iter()
            .enumerate()
            {
                let font = egui::FontId::proportional(crate::popup_style::NOTE);
                let desc = ui.painter().layout(detail.to_owned(), font, muted, w - 52.);
                let (r, b) = ui.allocate_exact_size(
                    vec2(w, 42. + desc.size().y.max(17.)),
                    egui::Sense::click(),
                );
                b.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Button, true, label));
                let v = ui.style().interact(&b);
                let p = ui.painter();
                p.rect(
                    r,
                    11.,
                    if b.hovered() || b.has_focus() {
                        v.bg_fill
                    } else {
                        ui.visuals().faint_bg_color
                    },
                    if b.hovered() || b.has_focus() {
                        v.bg_stroke
                    } else {
                        Stroke::NONE
                    },
                    egui::StrokeKind::Inside,
                );
                p.text(
                    r.min + vec2(14., 9.),
                    egui::Align2::LEFT_TOP,
                    label,
                    egui::FontId::proportional(14.),
                    ink,
                );
                p.galley(r.min + vec2(14., 31.), desc, muted);
                let a = r.right_center() - vec2(18., 0.);
                p.add(egui::Shape::line(
                    vec![a - vec2(3., 5.), a + vec2(2., 0.), a + vec2(-3., 5.)],
                    Stroke::new(1.5_f32, muted),
                ));
                if i == 0 {
                    geometry.sandbox = b.rect.center()
                } else {
                    geometry.ordinary = b.rect.center()
                }
                if b.clicked() {
                    choice = Some(ModalChoice::Choose(mode));
                }
            }
            ui.add_space(5.);
        }
        ui.label(
            RichText::new("仅对此版本记住选择。壁纸内容更改后，需重新确认。")
                .small()
                .color(muted),
        );
        if change.is_some() {
            ui.label(
                RichText::new(if change == Some(true) {
                    "确认后将重新加载当前壁纸，画面会短暂中断。"
                } else {
                    "下次启动这款壁纸时生效。"
                })
                .size(13.)
                .strong(),
            );
        }
        ui.add_space(7.);
        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
            if let Some(mode) = target {
                let label = if sandbox {
                    "切换到沙箱模式"
                } else {
                    "切换到普通模式"
                };
                if ui
                    .add_sized(
                        [154., 34.],
                        egui::Button::new(RichText::new(label).color(ui.visuals().window_fill()))
                            .fill(ink)
                            .corner_radius(9.),
                    )
                    .clicked()
                {
                    choice = Some(ModalChoice::Choose(mode));
                }
            }
            if ui
                .add_sized([72., 34.], egui::Button::new("取消").corner_radius(9.))
                .clicked()
            {
                choice = Some(ModalChoice::Cancel);
            }
        });
        (choice, geometry)
    });
    let (choice, geometry) = response.inner;
    (
        choice.or_else(|| response.should_close().then_some(ModalChoice::Cancel)),
        geometry,
    )
}

#[test]
fn permission_surfaces_explain_version_scope_without_dumping_the_digest() {
    for (decision, change) in [
        (Decision::NeedsDecision, None),
        (Decision::Sandbox, Some(true)),
        (Decision::Ordinary, Some(false)),
    ] {
        let ctx = egui::Context::default();
        let policy = Descriptor {
            pack_id: "sample".into(),
            revision_digest: "be".repeat(32),
            revision: "v1".into(),
            capability: super::Capability::ExternalExecutable,
            decision,
            reason: String::new(),
        };
        let render = || {
            ctx.run(egui::RawInput::default(), |ctx| {
                assert!(show(ctx, "permission-view", &policy, change).0.is_none());
            })
        };
        let _ = render();
        let output = render();
        let text = output
            .shapes
            .iter()
            .filter_map(|shape| match &shape.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            })
            .collect::<Vec<_>>()
            .join(" ");
        assert!(
            text.contains("仅对此版本记住选择") || text.contains("Applies to this version only")
        );
        assert!(!text.contains("SHA-256") && !text.contains(&policy.revision_digest));
    }
}
