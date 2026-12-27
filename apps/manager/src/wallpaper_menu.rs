use action75_manager::execution_policy::{Capability, Decision, Descriptor};
use eframe::egui::{self, Color32, Stroke, vec2};

pub struct Lookup {
    pub id: String,
    pub request: u64,
    pub result: Option<Result<Descriptor, String>>,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Action {
    Favorite,
    Folder,
    Mode,
    Delete,
}

fn row(ui: &mut egui::Ui, action: Action, label: &str, enabled: bool) -> egui::Response {
    let size = vec2(ui.available_width(), 34.);
    let (r, b) = ui.allocate_exact_size(
        size,
        if enabled {
            egui::Sense::click()
        } else {
            egui::Sense::hover()
        },
    );
    b.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Button, enabled, label));
    let p = ui.painter();
    let v = ui.style().interact(&b);
    let mut color = if action == Action::Delete {
        if ui.visuals().dark_mode {
            Color32::from_rgb(255, 153, 144)
        } else {
            Color32::from_rgb(176, 49, 45)
        }
    } else {
        ui.visuals().text_color()
    };
    if !enabled {
        color = ui.visuals().weak_text_color();
    } else if b.hovered() || b.has_focus() {
        p.rect_filled(r, 9., v.weak_bg_fill);
    }
    let c = r.left_center() + vec2(18., 0.);
    let line = Stroke::new(1.35_f32, color);
    let draw = |pts: &[(f32, f32)]| {
        p.add(egui::Shape::line(
            pts.iter().map(|&(x, y)| c + vec2(x, y)).collect(),
            line,
        ));
    };
    match action {
        Action::Favorite => {
            draw(&[
                (0., 6.),
                (-5.8, 0.2),
                (-7., -2.5),
                (-6.2, -5.),
                (-4.3, -6.),
                (-2., -5.8),
                (0., -4.),
                (2., -5.8),
                (4.3, -6.),
                (6.2, -5.),
                (7., -2.5),
                (5.8, 0.2),
                (0., 6.),
            ]);
        }
        Action::Folder => {
            draw(&[
                (-7., 5.),
                (-7., -6.),
                (-2., -6.),
                (0., -4.),
                (7., -4.),
                (7., 5.),
                (-7., 5.),
                (-7., -1.),
                (7., -1.),
            ]);
        }
        Action::Mode => {
            draw(&[
                (0., -7.),
                (6., -5.),
                (5., 2.),
                (3., 5.),
                (0., 7.),
                (-3., 5.),
                (-5., 2.),
                (-6., -5.),
                (0., -7.),
            ]);
        }
        Action::Delete => {
            draw(&[(-7., -4.), (7., -4.)]);
            draw(&[(-2., -6.5), (2., -6.5)]);
            draw(&[(-5., -4.), (-4., 6.), (4., 6.), (5., -4.)]);
            for x in [-1.5, 1.5] {
                draw(&[(x, -1.), (x, 3.)]);
            }
        }
    }
    p.text(
        r.left_center() + vec2(36., 0.),
        egui::Align2::LEFT_CENTER,
        label,
        egui::FontId::proportional(action75_manager::popup_style::BODY),
        color,
    );
    b
}

pub fn show(
    ui: &mut egui::Ui,
    name: &str,
    liked: bool,
    lookup: Option<&Lookup>,
    caption: Option<&str>,
    allow_mode: bool,
    allow_delete: bool,
) -> Option<Action> {
    action75_manager::popup_style::menu(ui, |ui| {
        ui.set_width(if action75_manager::i18n::english() {
            250.
        } else {
            196.
        });
        ui.spacing_mut().item_spacing.y = 2.;
        let mut action = None;
        egui::Frame::new()
            .inner_margin(egui::Margin::symmetric(10, 6))
            .show(ui, |ui| {
                ui.add(egui::Label::new(egui::RichText::new(name).strong().size(14.)).truncate());
                if let Some(text) = caption {
                    ui.label(egui::RichText::new(text).small().weak());
                }
            });
        ui.separator();
        if row(
            ui,
            Action::Favorite,
            if liked {
                "取消喜欢"
            } else {
                "加入喜欢"
            },
            true,
        )
        .clicked()
        {
            action = Some(Action::Favorite);
        }
        if row(ui, Action::Folder, "打开壁纸文件夹", true).clicked() {
            action = Some(Action::Folder);
        }
        if let Some(lookup) = lookup {
            let result = lookup.result.as_ref();
            let label = match result {
                Some(Ok(p)) if p.capability != Capability::ExternalExecutable => None,
                Some(Ok(p)) => Some(match p.decision {
                    Decision::Ordinary => "切换到沙箱模式…",
                    Decision::Sandbox => "切换到普通模式…",
                    Decision::NeedsDecision => "选择壁纸运行方式…",
                }),
                Some(Err(_)) => Some("无法读取运行方式"),
                None => Some("正在检查运行方式…"),
            };
            if let Some(text) = label {
                let enabled = allow_mode && matches!(result, Some(Ok(_)));
                let b = row(ui, Action::Mode, text, enabled);
                if enabled && b.clicked() {
                    action = Some(Action::Mode);
                }
                if let Some(Err(e)) = result {
                    b.on_hover_text(e);
                } else if !allow_mode {
                    b.on_hover_text("暂时无法更改执行方式，请稍后重试");
                }
            }
        }
        ui.separator();
        if row(ui, Action::Delete, "删除壁纸…", allow_delete).clicked() && allow_delete {
            action = Some(Action::Delete);
        }
        if action.is_some() {
            ui.close();
        }
        action
    })
}
