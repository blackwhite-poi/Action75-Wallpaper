use crate::ui_style;
use action75_manager::storage::InterfaceTheme;
use eframe::egui::{
    self, Color32, FontId, Pos2, Rect, Response, Sense, Stroke, StrokeKind, Ui, vec2,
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

mod rail;
pub use rail::{navigation, navigation_slots};

mod library_search;
pub use library_search::library_search;
pub(crate) mod input;

const WORDMARK: &str = "Action75 Wordmark";

/// Use only locally installed fonts and fall back to the existing UI family.
pub fn register_wordmark(fonts: &mut egui::FontDefinitions) {
    static FONT: std::sync::OnceLock<Option<std::sync::Arc<egui::FontData>>> = std::sync::OnceLock::new();
    let face = FONT.get_or_init(|| {
        [r"C:\Windows\Fonts\GOTHIC.TTF", r"C:\Windows\Fonts\segoeui.ttf"]
            .iter()
            .find_map(|path| std::fs::read(path).ok())
            .map(|bytes| egui::FontData::from_owned(bytes).into())
    });
    if let Some(face) = face {
        fonts.font_data.insert(WORDMARK.to_owned(), face.clone());
        let mut stack = fonts.families[&egui::FontFamily::Proportional].clone();
        stack.insert(0, WORDMARK.to_owned());
        fonts.families.insert(egui::FontFamily::Name(WORDMARK.into()), stack);
    }
}

pub fn wordmark(ui: &mut Ui, name: &str) {
    let family = egui::FontFamily::Name(WORDMARK.into());
    let font = if ui.fonts(|f| f.definitions().families.contains_key(&family)) {
        FontId::new(15., family)
    } else {
        FontId::proportional(15.)
    };
    let foreground = ui.visuals().text_color();
    let (alpha, suffix_alpha) = if ui.visuals().dark_mode {
        (0.76, 0.86)
    } else {
        (0.84, 0.92)
    };
    let (product, suffix) = name.split_at(name.find(' ').unwrap_or(name.len()));
    let mut job = egui::text::LayoutJob::default();
    for (part, gap, opacity) in [(product, 0., alpha), (suffix, 1., alpha * suffix_alpha)] {
        job.append(part, gap, egui::TextFormat {
            font_id: font.clone(),
            color: foreground.gamma_multiply(opacity),
            line_height: Some(20.),
            extra_letter_spacing: 0.09,
            ..Default::default()
        });
    }
    ui.add(egui::Label::new(job).selectable(false));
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
    let ink = ui.visuals().text_color();
    let (icon_size, color) = match glyph {
        Icon::Navigation => {
            let idle = if ui.visuals().dark_mode { 0.80 } else { 0.86 };
            let secondary = ui_style::mix(ink, ui.visuals().weak_text_color(), 0.4);
            (17., ui_style::mix(secondary, ink, hover).gamma_multiply(egui::lerp(idle..=1., hover)))
        }
        Icon::Refresh => (size * 0.59, ink.gamma_multiply(0.8 + 0.2 * hover)),
        _ => (size * 0.59, ink),
    };
    paint_icon(ui, glyph, rect.center(), icon_size, color);
    focus_outline(ui, &response);
    response
        .on_hover_text(name)
        .on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// The default follows the preview. Fixed themes keep a neutral interface
/// while still showing the unmodified artwork.
pub fn theme_menu(ui: &mut Ui, current: Option<InterfaceTheme>, framed: bool)
    -> (Response, Option<action75_manager::storage::InterfaceEdit>)
{
    let label = |theme| match theme {
        None => "跟随壁纸",
        Some(InterfaceTheme::Paper) => "浅色",
        Some(InterfaceTheme::Graphite) => "深色",
    };
    let title = action75_manager::i18n::tr(label(current));
    let ink = ui.visuals().text_color();
    let text = ui.painter().layout_no_wrap(title.clone(), FontId::proportional(13.), ink);
    let width = (text.size().x + 52.).max(if framed { 108. } else { 78. });
    let (rect, button) = ui.allocate_exact_size(vec2(width, 30.), Sense::click());
    let button = button.on_hover_cursor(egui::CursorIcon::PointingHand);
    button.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::ComboBox, ui.is_enabled(), &title));
    let p = ui.painter();
    let hovered = ui_style::animate(ui.ctx(), button.id.with("theme"), button.hovered(), 0.14);
    let wash = if framed { 0.065 } else { 0. };
    p.rect_filled(rect, 8, ink.gamma_multiply(wash + 0.065 * hovered));
    let color = match current {
        None => crate::frost::accent(ui),
        Some(InterfaceTheme::Paper) => Color32::from_rgb(228, 242, 255),
        Some(InterfaceTheme::Graphite) => Color32::from_rgb(35, 42, 59),
    };
    let left = rect.center().x - text.size().x / 2.;
    let dot = egui::pos2(left - 12., rect.center().y);
    p.circle_filled(dot, 5.4, color);
    p.circle_stroke(dot, 5.4, Stroke::new(0.8_f32, ink.gamma_multiply(0.38)));
    let start = egui::pos2(left, rect.center().y - text.mesh_bounds.center().y);
    p.galley_with_override_text_color(start, text, ink.gamma_multiply(0.85));
    let end = egui::pos2(2. * rect.center().x - left + 12., rect.center().y);
    p.add(egui::Shape::line(vec![end - vec2(3., 1.5), end + vec2(0., 1.5), end + vec2(3., -1.5)],
        Stroke::new(1_f32, ink.gamma_multiply(0.75))));
    focus_outline(ui, &button);
    let mut choice = None;
    egui::Popup::menu(&button).show(|ui| {
        action75_manager::popup_style::menu(ui, |ui| {
            ui.set_min_width(width.max(118.));
            for theme in [None, Some(InterfaceTheme::Paper), Some(InterfaceTheme::Graphite)] {
                let active = theme == current;
                let text = egui::RichText::new(label(theme)).size(13.);
                let text = if active { text.color(crate::frost::accent(ui)) } else { text };
                let key = ui.add_sized([ui.available_width(), 29.], egui::Button::new(text)
                    .fill(ink.gamma_multiply(if active { 0.08 } else { 0. }))
                    .corner_radius(7).stroke(Stroke::NONE));
                if active {
                    let c = key.rect.left_center() + vec2(11., 0.);
                    ui.painter().add(egui::Shape::line(vec![c - vec2(4., 0.), c + vec2(-1., 3.), c + vec2(5., -3.)],
                        Stroke::new(1.25_f32, crate::frost::accent(ui))));
                }
                if key.clicked() {
                    if !active {
                        use action75_manager::storage::InterfaceEdit;
                        choice = Some(theme.map_or(InterfaceEdit::FollowWallpaper, InterfaceEdit::Theme));
                    }
                    ui.close();
                }
            }
        });
    });
    (button, choice)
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
            let mut color = ui.visuals().text_color().gamma_multiply(if response.hovered() || pressed { 1. } else { 0.80 });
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
            paint_icon(ui, icon, rect.center(), 18., color);
            focus_outline(ui, &response);
            if response.on_hover_text(label).clicked() {
                ui.ctx().send_viewport_cmd(command);
            }
        }
    });
}

pub fn search(ui: &mut Ui, query: &mut String) -> Response {
    let width = ui.available_width().clamp(36., 206.);
    library_search(ui, query, width)
}

#[derive(Clone, Copy)]
pub enum GalleryButton {
    Category(bool),
    Favorites(bool),
    Preview(bool),
    Online,
}

/// The measured, localized text determines both the hit area and the text position.
/// Keep the preview chevron and filter indicator inside the same fixed-height row.
pub fn gallery_button(ui: &mut Ui, label: &str, kind: GalleryButton) -> bool {
    library_item(ui, label, kind, None).clicked()
}

pub fn category(ui: &mut Ui, label: &str, active: bool, count: Option<usize>) -> Response {
    library_item(ui, label, GalleryButton::Category(active), count)
}

fn library_item(ui: &mut Ui, label: &str, kind: GalleryButton, count: Option<usize>) -> Response {
    let selected = matches!(kind, GalleryButton::Category(true) | GalleryButton::Favorites(true));
    let title = ui.painter().layout_no_wrap(
        label.to_owned(),
        FontId::proportional(14.),
        Color32::WHITE,
    );
    let icon_width = if matches!(kind, GalleryButton::Category(_)) { 0. } else { 21. };
    let tally = count.map(|n|ui.painter().layout_no_wrap(
        n.to_string(),FontId::proportional(12.),Color32::WHITE,
    ));
    let extra = tally.as_ref().map_or(0., |t| t.size().x + 6.);
    let (rect, response) = ui.allocate_exact_size(
        vec2(title.size().x + icon_width + 16. + extra, 32.),
        Sense::click(),
    );
    response.widget_info(|| match kind {
        GalleryButton::Category(_) | GalleryButton::Favorites(_) => {
            egui::WidgetInfo::selected(egui::WidgetType::SelectableLabel, ui.is_enabled(), selected, label)
        }
        _ => egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), label),
    });
    let ink = ui.visuals().text_color();
    let muted = ui.visuals().weak_text_color();
    let accent = crate::frost::accent(ui);
    let segmented = matches!(kind, GalleryButton::Category(_));
    let color = if segmented {
        let lit = ui_style::animate(ui.ctx(), response.id.with("ink"), selected, 0.18);
        ui_style::mix(if response.hovered() { ink } else { muted }, accent, lit)
    } else if selected {
        ui_style::mix(ink, accent, 0.45)
    } else if response.hovered() {
        ink
    } else if matches!(kind, GalleryButton::Category(_) | GalleryButton::Favorites(_)) {
        muted
    } else {
        ui_style::mix(ink, muted, 0.22)
    };
    let center = rect.left_center() + vec2(14., 0.);
    let p = ui.painter();
    let highlight = if segmented { !selected && response.hovered() } else { selected || response.hovered() };
    let focus = ui_style::animate(ui.ctx(), response.id.with("fill"), highlight, ui_style::FEEDBACK);
    if focus > 0. {
        let fill = if selected && !segmented { accent.gamma_multiply(0.17) } else { ink.gamma_multiply(0.06) };
        p.rect_filled(rect, 9, fill.gamma_multiply(focus));
    }
    match kind {
        GalleryButton::Category(_) => {}
        GalleryButton::Favorites(_) => {
            for side in [-1., 1.] {
                p.add(egui::epaint::CubicBezierShape::from_points_stroke(
                    [
                        center + vec2(0., -3.4),
                        center + vec2(6.2 * side, -10.1),
                        center + vec2(11.5 * side, -0.6),
                        center + vec2(0., 6.2),
                    ],
                    false,
                    Color32::TRANSPARENT,
                    Stroke::new(1.25_f32, color),
                ));
            }
        }
        GalleryButton::Online => {
            let stroke = Stroke::new(1.1_f32, color);
            p.circle_stroke(center, 7., stroke);
            p.add(egui::Shape::ellipse_stroke(center, vec2(3.3, 7.), stroke));
            p.hline((center.x - 7.)..=(center.x + 7.), center.y, stroke);
        }
        GalleryButton::Preview(shown) => {
            let t = ui_style::animate(ui.ctx(), response.id.with("chevron"), shown, ui_style::PANEL);
            let dy = 2. * (2. * t - 1.);
            p.add(egui::Shape::line(
                vec![center + vec2(-4.5, dy), center - vec2(0., dy), center + vec2(4.5, dy)],
                Stroke::new(1.3_f32, color),
            ));
        }
    }
    // Match the center of the painted glyphs to the globe, including at
    // fractional DPI. Line boxes include asymmetric CJK font leading.
    let origin = rect.left_center() + vec2(8. + icon_width, -title.mesh_bounds.center().y);
    p.galley_with_override_text_color(origin, title, color);
    if let Some(tally) = tally {
        let corner = rect.right_center() - vec2(tally.size().x + 8., tally.mesh_bounds.center().y);
        p.galley_with_override_text_color(corner, tally, color.gamma_multiply(0.8));
    }
    focus_outline(ui, &response);
    response.on_hover_cursor(egui::CursorIcon::PointingHand)
}

pub fn favorite_button(ui: &mut Ui, center: Pos2, id: &str, liked: bool, hover: f32) -> bool {
    let rect = Rect::from_center_size(center, vec2(32., 32.));
    let response = ui.interact(rect, ui.id().with(("favorite", id)), Sense::click());
    let label = if liked { "取消喜欢" } else { "添加到喜欢" };
    response.widget_info(|| {
        egui::WidgetInfo::selected(egui::WidgetType::Button, ui.is_enabled(), liked, label)
    });
    let keyboard_focus = response.has_focus() && !ui.input(|i| i.pointer.has_pointer());
    let alpha = if keyboard_focus || response.hovered() { 1. } else { hover };
    if alpha > 0. {
        if response.hovered() {
            ui.painter().rect_filled(rect, 8, Color32::from_white_alpha(20));
        }
        let color = if liked {
            let accent = crate::frost::accent(ui);
            if ui.visuals().dark_mode { accent } else {
                ui_style::mix(Color32::WHITE, accent, 0.4)
            }
        } else {
            Color32::WHITE
        };
        let radius = if response.is_pointer_button_down_on() { 5. } else { 5.8 };
        paint_heart(ui, center, radius, color.gamma_multiply(alpha), liked);
    }
    if keyboard_focus {
        focus_outline(ui, &response);
    }
    response.on_hover_cursor(egui::CursorIcon::PointingHand).clicked()
}

fn paint_heart(ui: &Ui, center: Pos2, radius: f32, color: Color32, liked: bool) {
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
            let stroke = Stroke::new(1.7 * scale, color);
            painter.add(
                egui::epaint::RectShape::stroke(
                    Rect::from_min_max(p(3., 4.), p(21., 20.)),
                    1,
                    stroke,
                    StrokeKind::Middle,
                )
                .with_round_to_pixels(false),
            );
            painter.line_segment([p(15., 4.), p(15., 20.)], stroke);
        }
        Icon::Library => {
            for (x, y) in [(3., 3.), (14., 3.), (3., 14.), (14., 14.)] {
                painter.add(egui::epaint::RectShape::stroke(Rect::from_min_max(p(x, y), p(x + 7., y + 7.)),
                    1, stroke, StrokeKind::Middle).with_round_to_pixels(false));
            }
        }
        Icon::Calibration => {
            painter.add(egui::epaint::RectShape::stroke(
                Rect::from_min_max(p(2., 5.), p(22., 19.)), 3, stroke, StrokeKind::Middle,
            ).with_round_to_pixels(false));
            for y in [9., 12.] {
                for x in [6., 10., 14., 18.] {
                    painter.circle_filled(p(x, y), 0.92 * scale, color);
                }
            }
            line([8., 15.5], [16., 15.5]);
        }
        Icon::Devices => {
            painter.add(egui::epaint::RectShape::stroke(Rect::from_min_max(p(3., 4.5), p(21., 16.)),
                2, stroke, StrokeKind::Middle).with_round_to_pixels(false));
            line([12., 16.], [12., 19.5]);
            line([8.5, 19.5], [15.5, 19.5]);
        }
        Icon::Performance => {
            path(&[[3., 3.], [3., 20.], [21., 20.]]);
            path(&[[6., 14.], [10., 9.], [14., 12.], [21., 4.]]);
        }
        Icon::Settings => {
            for (x, y) in [(9., 6.), (14., 12.), (7., 18.)] {
                line([3., y], [x - 2., y]);
                line([x + 2., y], [21., y]);
                painter.circle_stroke(p(x, y), 2. * scale, stroke);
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
        assert!(!frame(0.1, pointer(25., true)).2);
        assert_eq!(
            frame(0.2, pointer(25., false)),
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
            ("".into(), true, true, false)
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
