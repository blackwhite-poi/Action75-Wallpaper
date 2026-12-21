use crate::ui_style;
use action75_manager::storage::InterfaceTheme;
use eframe::egui::{
    self, Align2, Color32, FontId, Pos2, Rect, Response, Sense, Stroke, StrokeKind, Ui, vec2,
};

#[derive(Clone, Copy)]
pub enum Icon {
    Library,
    Navigation,
    Calibration,
    Devices,
    Performance,
    Settings,
    Search,
    ClosePanel,
    OpenPanel,
    Refresh,
    MinimizeWindow,
    MaximizeWindow,
    RestoreWindow,
    CloseWindow,
}

pub fn navigation(
    ui: &mut Ui,
    name: &str,
    glyph: Icon,
    selected: bool,
    enabled: bool,
    height: f32,
) -> Response {
    ui.add_enabled_ui(enabled, |ui| {
        let (rect, response) =
            ui.allocate_exact_size(vec2(ui.available_width(), height), Sense::click());
        response.widget_info(|| {
            egui::WidgetInfo::selected(egui::WidgetType::SelectableLabel, enabled, selected, name)
        });
        let amount = ui_style::animate(
            ui.ctx(),
            response.id.with("selected"),
            selected,
            ui_style::PAGE,
        );
        let hover = ui_style::animate(
            ui.ctx(),
            response.id.with("hover"),
            response.hovered() && enabled,
            ui_style::FEEDBACK,
        );
        ui_style::nav_wash(ui, rect, amount.max(hover * 0.25));
        let color = if selected || response.hovered() {
            ui.visuals().text_color()
        } else {
            ui.visuals().weak_text_color()
        };
        paint_icon(ui, glyph, rect.center() - vec2(0., 12.), 24., color);
        ui.painter().text(
            rect.center() + vec2(0., 21.),
            Align2::CENTER_CENTER,
            name,
            FontId::proportional(13.),
            color,
        );
        focus_outline(ui, &response);
        response.on_hover_cursor(egui::CursorIcon::PointingHand)
    })
    .inner
}

pub fn icon_button(ui: &mut Ui, glyph: Icon, name: &str, size: f32) -> Response {
    let (rect, response) = ui.allocate_exact_size(vec2(size, size), Sense::click());
    response
        .widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), name));
    let hover = ui_style::animate(
        ui.ctx(),
        response.id.with("hover"),
        response.hovered(),
        ui_style::FEEDBACK,
    );
    if hover > 0. {
        ui.painter().rect_filled(
            rect,
            5,
            ui.visuals().selection.bg_fill.gamma_multiply(hover * 0.65),
        );
    }
    paint_icon(
        ui,
        glyph,
        rect.center(),
        size * 0.59,
        ui.visuals().text_color(),
    );
    focus_outline(ui, &response);
    response
        .on_hover_text(name)
        .on_hover_cursor(egui::CursorIcon::PointingHand)
}

pub fn theme_key(ui: &mut Ui, theme: InterfaceTheme, selected: bool) -> Response {
    let (rect, response) = ui.allocate_exact_size(vec2(28., 29.), Sense::click());
    let label = theme_name(theme);
    response.widget_info(|| {
        egui::WidgetInfo::selected(egui::WidgetType::Button, ui.is_enabled(), selected, label)
    });
    let amount = ui_style::animate(
        ui.ctx(),
        response.id.with("press"),
        response.is_pointer_button_down_on(),
        ui_style::FEEDBACK,
    );
    let key = Rect::from_center_size(rect.center() + vec2(0., amount), vec2(17., 15.));
    let (face, base) = match theme {
        InterfaceTheme::Paper => (Color32::from_gray(246), Color32::from_gray(169)),
        InterfaceTheme::Graphite => (Color32::from_gray(57), Color32::from_gray(27)),
    };
    ui.painter()
        .rect_filled(key.translate(vec2(0., (1.7 - amount).max(0.))), 4, base);
    ui.painter().rect_filled(key, 4, face);
    if selected || response.hovered() || response.has_focus() {
        ui.painter().rect_stroke(
            key.expand(3.),
            6,
            Stroke::new(1_f32, ui.visuals().weak_text_color()),
            StrokeKind::Inside,
        );
    }
    response
        .on_hover_text(label)
        .on_hover_cursor(egui::CursorIcon::PointingHand)
}

pub fn theme_name(theme: InterfaceTheme) -> &'static str {
    match theme {
        InterfaceTheme::Paper => "纸白",
        InterfaceTheme::Graphite => "石墨灰",
    }
}

/// Draw the caption actions in the right-to-left top bar.
pub fn window_buttons(ui: &mut Ui, maximized: bool) {
    use egui::ViewportCommand;

    let (middle, middle_label) = if maximized {
        (Icon::RestoreWindow, "还原窗口")
    } else {
        (Icon::MaximizeWindow, "最大化")
    };
    ui.scope(|ui| {
        ui.spacing_mut().item_spacing.x = 2.;
        for (icon, label, command) in [
            (Icon::CloseWindow, "关闭控制台", ViewportCommand::Close),
            (middle, middle_label, ViewportCommand::Maximized(!maximized)),
            (
                Icon::MinimizeWindow,
                "最小化",
                ViewportCommand::Minimized(true),
            ),
        ] {
            let (rect, response) = ui.allocate_exact_size(vec2(38., 32.), Sense::click());
            response.widget_info(|| {
                egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), label)
            });
            let pressed = response.is_pointer_button_down_on();
            let mut color = ui.visuals().text_color();
            if response.hovered() || pressed {
                let fill = if matches!(icon, Icon::CloseWindow) {
                    color = Color32::WHITE;
                    if pressed {
                        Color32::from_rgb(156, 26, 37)
                    } else {
                        Color32::from_rgb(196, 38, 50)
                    }
                } else {
                    ui.visuals()
                        .selection
                        .bg_fill
                        .gamma_multiply(if pressed { 0.9 } else { 0.58 })
                };
                ui.painter().rect_filled(rect, 5, fill);
            }
            paint_icon(ui, icon, rect.center(), 20., color);
            focus_outline(ui, &response);
            if response.on_hover_text(label).clicked() {
                ui.ctx().send_viewport_cmd(command);
            }
        }
    });
}

pub fn search(ui: &mut Ui, query: &mut String) -> Response {
    let id = ui.make_persistent_id("wallpaper-search");
    let expanded = id.with("expanded");
    let mut open = !query.is_empty() || ui.data(|d| d.get_temp::<bool>(expanded).unwrap_or(false));
    let shortcut = ui.is_enabled()
        && !ui.ctx().wants_keyboard_input()
        && ui.input_mut(|i| i.consume_key(egui::Modifiers::NONE, egui::Key::Slash));
    if shortcut {
        ui.input_mut(|i| {
            i.events
                .retain(|e| !matches!(e,egui::Event::Text(t) if t=="/"))
        });
    }
    let (area, _) =
        ui.allocate_exact_size(vec2(ui.available_width().max(80.), 27.), Sense::hover());
    let t = ui_style::animate(ui.ctx(), id.with("slide"), open, ui_style::PANEL);
    let left = egui::lerp((area.right() - 27.)..=area.left(), t);
    let icon = Rect::from_min_size(egui::pos2(left, area.top()), vec2(27., 27.));
    let mut button = ui
        .interact(icon, id.with("icon"), Sense::click())
        .on_hover_cursor(egui::CursorIcon::PointingHand);
    button.widget_info(|| {
        egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), "搜索壁纸")
    });
    paint_icon(
        ui,
        Icon::Search,
        icon.center(),
        17.,
        if button.hovered() {
            ui.visuals().text_color()
        } else {
            ui.visuals().weak_text_color()
        },
    );
    if t > 0. {
        ui.painter().hline(
            left..=area.right(),
            area.bottom() - 1.,
            Stroke::new(
                1_f32,
                ui.visuals().weak_text_color().gamma_multiply(t * 0.65),
            ),
        );
    }

    let focus = shortcut || button.clicked();
    let escaping = open
        && ui.is_enabled()
        && (ui.memory(|m| m.has_focus(id) || m.had_focus_last_frame(id))
            || !ui.ctx().wants_keyboard_input())
        && ui.input_mut(|i| i.consume_key(egui::Modifiers::NONE, egui::Key::Escape));
    let outside = ui.input(|i| {
        i.pointer.any_pressed() && i.pointer.interact_pos().is_some_and(|p| !area.contains(p))
    });
    if escaping || (outside && query.is_empty()) {
        if escaping && !query.is_empty() {
            query.clear();
            button.mark_changed();
        }
        ui.memory_mut(|m| m.surrender_focus(id));
        open = false;
    } else if focus {
        open = true;
    }
    ui.data_mut(|d| d.insert_temp(expanded, open));
    if !open {
        return button.on_hover_text("按 / 搜索");
    }

    // Keep the edit alive at full width while its clip and icon slide left.
    // Give it focus after creation, including the first frame at zero reveal.
    let field = Rect::from_min_max(area.min + vec2(27., 0.), area.max - vec2(23., 0.));
    let mut child = ui.new_child(
        egui::UiBuilder::new()
            .max_rect(field)
            .layout(egui::Layout::left_to_right(egui::Align::Center)),
    );
    child.set_clip_rect(
        ui.clip_rect()
            .intersect(field)
            .intersect(Rect::from_min_max(
                egui::pos2(icon.right().min(area.right()), area.top()),
                area.max,
            )),
    );
    let mut response = child.add_sized(
        field.size(),
        egui::TextEdit::singleline(query)
            .layouter(&mut action75_manager::i18n::editable)
            .id(id)
            .frame(false)
            .hint_text("搜索壁纸"),
    );
    if focus {
        response.request_focus();
        ui.ctx().request_repaint();
    }
    if !query.is_empty() && t > 0.9 {
        let clear = Rect::from_center_size(
            egui::pos2(area.right() - 11., area.center().y),
            vec2(22., 22.),
        );
        let reset = ui
            .interact(clear, id.with("clear"), Sense::click())
            .on_hover_cursor(egui::CursorIcon::PointingHand)
            .on_hover_text("清空搜索");
        paint_icon(
            ui,
            Icon::CloseWindow,
            clear.center(),
            13.,
            ui.visuals().weak_text_color(),
        );
        if reset.clicked() {
            query.clear();
            response.mark_changed();
            response.request_focus();
        }
    }
    response
}

pub fn preview_button(ui: &mut Ui, shown: bool) -> bool {
    let width = if action75_manager::i18n::english() { 116. } else { 82. };
    let (rect, response) = ui.allocate_exact_size(vec2(width, 30.), Sense::click());
    let label = if shown {
        "收起预览"
    } else {
        "展开预览"
    };
    response.widget_info(|| {
        egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), label)
    });
    let t = ui_style::animate(
        ui.ctx(),
        response.id.with("chevron"),
        shown,
        ui_style::PANEL,
    );
    let color = if response.hovered() {
        ui.visuals().text_color()
    } else {
        ui.visuals().weak_text_color()
    };
    let p = rect.left_center() + vec2(10., 0.);
    let dy = 2. * (2. * t - 1.);
    ui.painter().add(egui::Shape::line(
        vec![p + vec2(-5., dy), p - vec2(0., dy), p + vec2(5., dy)],
        Stroke::new(1.35_f32, color),
    ));
    ui.painter().text(
        p + vec2(14., 0.),
        Align2::LEFT_CENTER,
        label,
        FontId::proportional(13.),
        color,
    );
    focus_outline(ui, &response);
    response
        .on_hover_cursor(egui::CursorIcon::PointingHand)
        .clicked()
}

pub fn favorite_button(
    ui: &mut Ui,
    center: Pos2,
    id: &str,
    liked: bool,
    hover: f32,
    preview: Option<&crate::gallery_previews::Preview>,
) -> bool {
    let rect = Rect::from_center_size(center, vec2(26., 24.));
    let response = ui.interact(rect, ui.id().with(("favorite", id)), Sense::click());
    let label = if liked {
        "取消喜欢"
    } else {
        "添加到喜欢"
    };
    response.widget_info(|| {
        egui::WidgetInfo::selected(egui::WidgetType::Button, ui.is_enabled(), liked, label)
    });
    let keyboard_focus = response.has_focus() && !ui.input(|i| i.pointer.has_pointer());
    let alpha = if keyboard_focus || response.hovered() {
        1.
    } else {
        hover
    };
    if alpha <= 0. {
        return response.clicked();
    }
    let dark = ui.visuals().dark_mode;
    let tint = if dark {
        Color32::WHITE
    } else {
        Color32::from_rgb(104, 113, 134)
    };
    let glass = Rect::from_center_size(center, vec2(23., 23.));
    let painter = ui.painter();
    let strength = if response.hovered() { 0.16 } else { 0.09 };
    // Keep the icon readable on both light and dark covers.
    let backing = if dark { Color32::BLACK } else { Color32::WHITE };
    painter.circle_filled(center, 11.5, backing.gamma_multiply(0.34 * alpha));
    painter.circle_filled(center, 11.5, tint.gamma_multiply(strength * alpha));
    if let Some(preview) = preview {
        let texture = preview.glass.get_or_init(|| {
            ui.ctx().load_texture(
                "favorite glass",
                preview.frost.clone(),
                egui::TextureOptions::LINEAR,
            )
        });
        painter.add(
            egui::epaint::RectShape::filled(glass, 12, Color32::WHITE.gamma_multiply(0.48 * alpha))
                .with_texture(
                    texture.id(),
                    Rect::from_min_max(Pos2::ZERO, egui::pos2(1., 1.)),
                ),
        );
    }
    painter.circle_stroke(
        center,
        11.5,
        Stroke::new(0.8_f32, tint.gamma_multiply(0.19 * alpha)),
    );
    let color = if liked {
        if dark {
            Color32::from_rgb(255, 159, 179)
        } else {
            Color32::from_rgb(215, 83, 114)
        }
    } else {
        ui.visuals().text_color()
    }
    .gamma_multiply(
        alpha
            * if liked || response.hovered() {
                0.85
            } else {
                0.60
            },
    );
    let radius = if response.is_pointer_button_down_on() {
        6.
    } else if response.hovered() {
        6.6
    } else {
        6.2
    };
    // Use finite tangents at the notch and tip to avoid long stroke joins.
    let notch = vec2(0., -0.46);
    let side = vec2(1., -0.31);
    let tip = vec2(0., 0.91);
    let mut points = Vec::with_capacity(48);
    for [a, b, c, d] in [
        [notch, vec2(0.35, -1.05), vec2(1., -0.86), side],
        [side, vec2(1., 0.12), vec2(0.53, 0.49), tip],
        [tip, vec2(-0.53, 0.49), vec2(-1., 0.12), -vec2(1., 0.31)],
        [-vec2(1., 0.31), vec2(-1., -0.86), vec2(-0.35, -1.05), notch],
    ] {
        for i in 0..12 {
            let t = i as f32 / 12.;
            let u = 1. - t;
            let point = a * u.powi(3) + b * (3. * u * u * t) + c * (3. * u * t * t) + d * t.powi(3);
            points.push(center + point * radius);
        }
    }
    if liked {
        let mut mesh = egui::Mesh::default();
        mesh.colored_vertex(center, color);
        for &point in &points {
            mesh.colored_vertex(point, color);
        }
        for i in 1..=48 {
            mesh.add_triangle(0, i, i % 48 + 1);
        }
        ui.painter().add(mesh);
    }
    ui.painter().add(egui::Shape::closed_line(
        points,
        Stroke::new(1.35_f32, color),
    ));
    if keyboard_focus {
        focus_outline(ui, &response);
    }
    response
        .on_hover_cursor(egui::CursorIcon::PointingHand)
        .on_hover_text(label)
        .clicked()
}

fn focus_outline(ui: &Ui, response: &Response) {
    if response.has_focus() {
        ui.painter().rect_stroke(
            response.rect.shrink(1.),
            7,
            Stroke::new(1_f32, ui.visuals().weak_text_color()),
            StrokeKind::Inside,
        );
    }
}

pub fn paint_icon(ui: &Ui, icon: Icon, center: Pos2, size: f32, color: Color32) {
    let scale = size / 24.;
    let p = |x: f32, y: f32| center + vec2(x - 12., y - 12.) * scale;
    let painter = ui.painter();
    let stroke = Stroke::new((1.45 * scale).max(1.), color);
    let line =
        |a: [f32; 2], b: [f32; 2]| painter.line_segment([p(a[0], a[1]), p(b[0], b[1])], stroke);
    let path = |xy: &[[f32; 2]]| {
        if xy.len() >= 2 {
            painter.add(egui::Shape::line(
                xy.iter().map(|xy| p(xy[0], xy[1])).collect(),
                stroke,
            ));
        }
    };
    match icon {
        Icon::Navigation => {
            painter.rect_stroke(
                Rect::from_min_max(p(2., 4.), p(22., 20.)),
                2,
                stroke,
                StrokeKind::Inside,
            );
            line([9., 4.], [9., 20.]);
        }
        Icon::Library => {
            path(&[
                [4., 15.5],
                [6., 14.6],
                [8.3, 11.3],
                [10.5, 10.5],
                [12.5, 11.3],
                [15.1, 14.6],
                [17., 15.5],
                [20., 15.5],
            ]);
            line([6., 19.], [18., 19.]);
            painter.circle_stroke(p(16.3, 7.8), 1.55 * scale, stroke);
        }
        Icon::Calibration => {
            for (x, y, dx, dy) in [
                (4.5, 4.5, 1., 1.),
                (19.5, 4.5, -1., 1.),
                (4.5, 19.5, 1., -1.),
                (19.5, 19.5, -1., -1.),
            ] {
                path(&[
                    [x, y + 3.6 * dy],
                    [x, y + 1.35 * dy],
                    [x + 1.35 * dx, y],
                    [x + 3.6 * dx, y],
                ]);
            }
            painter.circle_filled(p(12., 12.), 1.1 * scale, color);
        }
        Icon::Devices => {
            path(&[
                [4., 15.],
                [4., 7.],
                [5.5, 5.5],
                [18.5, 5.5],
                [20., 7.],
                [20., 14.],
                [18.5, 15.5],
                [9.5, 15.5],
            ]);
            line([12., 16.], [12., 19.5]);
            line([8.5, 19.5], [15.5, 19.5]);
        }
        Icon::Performance => {
            path(&[[4.5, 5.], [4.5, 18.5], [20., 18.5]]);
            path(&[[7.5, 14.], [11., 10.5], [14., 13.], [19.5, 6.5]]);
        }
        Icon::Settings => {
            for (x, middle) in [(8., 10.5), (16., 13.5)] {
                line([x, 4.5], [x, middle - 2.]);
                line([x, middle + 2.], [x, 19.5]);
                line([x - 2., middle], [x + 2., middle]);
            }
        }
        Icon::Search => {
            painter.circle_stroke(p(10.4, 10.4), 6.1 * scale, stroke);
            line([14.9, 14.9], [20., 20.]);
        }
        Icon::ClosePanel => path(&[[9., 5.], [15.5, 12.], [9., 19.]]),
        Icon::OpenPanel => path(&[[15., 5.], [8.5, 12.], [15., 19.]]),
        Icon::MinimizeWindow => {
            line([6., 14.], [18., 14.]);
        }
        Icon::MaximizeWindow => {
            painter.rect_stroke(
                Rect::from_min_max(p(6., 6.), p(18., 18.)),
                1,
                stroke,
                StrokeKind::Middle,
            );
        }
        Icon::RestoreWindow => {
            path(&[[9., 9.], [9., 5.], [19., 5.], [19., 15.], [15., 15.]]);
            painter.rect_stroke(
                Rect::from_min_max(p(5., 9.), p(15., 19.)),
                1,
                stroke,
                StrokeKind::Middle,
            );
        }
        Icon::CloseWindow => {
            line([6., 6.], [18., 18.]);
            line([18., 6.], [6., 18.]);
        }
        Icon::Refresh => {
            path(&[
                [20., 10.],
                [18., 6.],
                [14.8, 4.3],
                [10.1, 4.3],
                [6.3, 6.8],
                [4.5, 10.6],
                [5.2, 15.],
                [8.1, 18.5],
                [12.4, 19.7],
                [17.3, 17.8],
            ]);
            path(&[[15.1, 10.], [20., 10.], [20., 5.2]]);
        }
    };
}

#[cfg(test)]
mod search_tests {
    use super::*;
    #[test]
    fn slash_expands_search_without_inserting_it_and_escape_clears() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let mut query = String::new();
        let mut frame = |time, events| {
            let mut changed = false;
            let mut expanded = false;
            let _ = ctx.run(
                egui::RawInput {
                    time: Some(time),
                    events,
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        ui.horizontal(|ui| {
                            ui.set_width(171.);
                            let id = ui.make_persistent_id("wallpaper-search");
                            let response = search(ui, &mut query);
                            changed = response.changed();
                            expanded = response.id == id;
                        });
                    });
                },
            );
            (query.clone(), changed, expanded, ctx.wants_keyboard_input())
        };
        let key = |key| egui::Event::Key {
            key,
            physical_key: Some(key),
            pressed: true,
            repeat: false,
            modifiers: egui::Modifiers::NONE,
        };
        let pointer = |x, pressed| {
            let pos = egui::pos2(x, 21.);
            vec![
                egui::Event::PointerMoved(pos),
                egui::Event::PointerButton {
                    pos,
                    button: egui::PointerButton::Primary,
                    pressed,
                    modifiers: egui::Modifiers::NONE,
                },
            ]
        };
        assert!(!frame(0., vec![]).2);
        assert!(!frame(0.1, pointer(165., true)).2);
        assert_eq!(
            frame(0.2, pointer(165., false)),
            ("".into(), false, true, true)
        );
        assert_eq!(
            frame(0.22, vec![egui::Event::Text("圣诞".into())]),
            ("圣诞".into(), true, true, true)
        );
        for i in 0..16 {
            frame(0.25 + 0.05 * i as f64, vec![]);
        }
        frame(1.1, pointer(167., true));
        assert_eq!(
            frame(1.2, pointer(167., false)),
            ("".into(), true, true, true)
        );
        assert!(!frame(1.3, pointer(310., true)).2);
        frame(1.4, pointer(310., false));
        assert_eq!(
            frame(
                1.5,
                vec![key(egui::Key::Slash), egui::Event::Text("/".into())]
            ),
            ("".into(), false, true, true)
        );
        assert_eq!(
            frame(1.6, vec![egui::Event::Text("潮汐".into())]),
            ("潮汐".into(), true, true, true)
        );
        assert_eq!(
            frame(1.7, vec![key(egui::Key::Escape)]),
            ("".into(), true, false, false)
        );
        assert!(!frame(1.8, vec![]).2);
    }
}
