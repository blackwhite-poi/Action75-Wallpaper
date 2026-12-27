//! The rail and both segmented controls share one moving optical surface.
//! The target is measured after text layout so the lens can change width.
use super::{Slide, accent, finish, ui_style};
use eframe::egui::{self, Color32, Id, Rect, Shape, Ui, Vec2, vec2};

fn bevel(rect: Rect, radius: u8, dark: bool, travel: Vec2, strength: f32) -> Shape {
    let mut corners = Vec::with_capacity(40);
    egui::epaint::tessellator::path::rounded_rectangle(
        &mut corners, rect.shrink(0.58), egui::CornerRadius::same(radius).into(),
    );
    let mut path = Vec::with_capacity(corners.len() + 28);
    for (&a, &b) in corners.iter().zip(corners.iter().cycle().skip(1)) {
        let n = (a.distance(b) / 12.).ceil() as usize;
        for i in 0..n {
            path.push(a.lerp(b, i as f32 / n as f32));
        }
    }
    let stroke = egui::epaint::PathStroke::new_uv(1_f32, move |_, point| {
        let uv = (point - rect.center()) / (rect.size() * 0.5);
        let diagonal = uv.x * 0.43 + uv.y * 0.57;
        let upper = (-diagonal).max(0.).powi(3);
        let lower = diagonal.max(0.).powi(4);
        let front = uv.dot(travel).max(0.).powi(2);
        let alpha = strength * (0.065 + 0.38 * upper + 0.23 * lower + 0.35 * front);
        if dark || diagonal < 0. {
            Color32::from_white_alpha((255. * alpha) as u8)
        } else {
            Color32::from_black_alpha((112. * alpha) as u8)
        }
    });
    Shape::closed_line(path, stroke)
}

/// Only the glass travels. Icon and text hit areas stay fixed under the pointer.
pub fn lens(ui: &Ui, rect: Rect, radius: u8, travel: Vec2) -> Shape {
    let speed = travel.length().min(1.);
    let dark = ui.visuals().dark_mode;
    let color = accent(ui);
    let shadow = egui::epaint::Shadow {
        offset: [0, 2], blur: 6, spread: 0,
        color: Color32::from_black_alpha(if dark { 32 } else { 19 }),
    };
    let mut fill = egui::epaint::RectShape::filled(
        rect, radius, color.gamma_multiply(0.16 + 0.055 * speed),
    );
    fill.round_to_pixels = Some(false);
    // The inner reflection drifts a little behind the leading rim.
    let inside = rect.shrink2(vec2(1.4, 1.4)).translate(-travel * 0.9);
    let mut reflection = egui::epaint::RectShape::filled(
        inside, radius.saturating_sub(1),
        Color32::from_white_alpha(if dark { 6 } else { 44 } + (22. * speed) as u8),
    );
    reflection.round_to_pixels = Some(false);
    Shape::Vec(vec![
        shadow.as_shape(rect, radius).into(), Shape::Rect(fill),
        Shape::Rect(reflection), bevel(rect, radius, dark, travel, 1.),
    ])
}

#[derive(Clone, Copy)]
struct Shuttle {
    center: super::LensMotion,
    width: Slide,
}

impl Shuttle {
    fn new(index: usize, rect: Rect) -> Self {
        Self {
            center: super::LensMotion { slide: Slide::resting(index, rect.center().x), inherited: 0. },
            width: Slide::resting(index, rect.width()),
        }
    }

    fn sample(&mut self, index: usize, rect: Rect, now: f64, seconds: f32) -> (Rect, f32) {
        // A stable span prevents changes of label length from moving the
        // highlight when reversing between tabs of different widths.
        let (x, travel) = self.center.advance(index, rect.center().x, 58., now, seconds);
        self.width.retarget(index, rect.width(), now, self.center.slide.duration);
        let size = vec2(self.width.sample(now).0, rect.height());
        let center = egui::pos2(x, rect.center().y);
        let at = Rect::from_center_size(center, size);
        (at.expand2(vec2(3.5, -0.7) * travel.abs()), travel)
    }
}

/// Reserve both paint slots before painting labels. Store the lens in local
/// coordinates so it rides along with its parent on scroll, resize or reveal.
pub fn segmented(ui: &mut Ui, id: Id, contents: impl FnOnce(&mut Ui) -> Option<(usize, Rect)>) {
    let p = ui.painter().clone();
    let trough = p.add(Shape::Noop);
    let cursor = p.add(Shape::Noop);
    let frame = egui::Frame::new().inner_margin(2).show(ui, |ui| {
        ui.spacing_mut().item_spacing.x = 1.;
        contents(ui)
    });
    let area = frame.response.rect;
    let dark = ui.visuals().dark_mode;
    let shade = if dark { Color32::from_white_alpha(16) } else { Color32::from_black_alpha(15) };
    p.set(trough, Shape::Vec(vec![
        Shape::rect_filled(area, 11, shade),
        bevel(area, 11, dark, Vec2::ZERO, 0.58),
    ]));
    let Some((index, rect)) = frame.inner else { return; };
    let origin = area.min.to_vec2();
    let local = rect.translate(-origin);
    let now = ui.input(|i| i.time);
    let duration = ui_style::motion_duration(ui.ctx(), 0.205);
    let (position, speed) = ui.data_mut(|d| {
        let slide = d.get_temp_mut_or_insert_with(id, || Shuttle::new(index, local));
        slide.sample(index, local, now, duration)
    });
    if (position.left() - local.left()).abs() + (position.right() - local.right()).abs() > 0.01
        || speed.abs() > 0.001
    {
        ui.ctx().request_repaint();
    }
    let tile = position.translate(origin).intersect(area.shrink(1.));
    if tile.is_positive() {
        p.set(cursor, lens(ui, tile, 9, vec2(speed, 0.)));
    }
}

/// A subdued reflection on the two wide inspector actions.
pub fn action(ui: &mut Ui, size: Vec2, label: &str, enabled: bool, primary: bool) -> egui::Response {
    ui.add_enabled_ui(enabled, |ui| {
        let (rect, response) = ui.allocate_exact_size(size, egui::Sense::click());
        let text = action75_manager::i18n::tr(label);
        response.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Button, enabled, &text));
        let over = ui_style::animate(ui.ctx(), response.id.with("light"),
            response.hovered() || response.has_focus(), ui_style::FEEDBACK);
        let down = ui_style::animate(ui.ctx(), response.id.with("press"),
            response.is_pointer_button_down_on(), 0.09);
        let surface = rect.shrink(down * 1.2);
        let color = accent(ui);
        let dark = ui.visuals().dark_mode;
        let ink = if primary { color } else { ui.visuals().text_color() };
        let p = ui.painter();
        p.rect_filled(surface, 10, ink.gamma_multiply(if primary { 0.106 } else { 0.06 } + over * 0.06));
        finish(p, surface, 10, 0.54 + 0.25 * over, dark);
        p.add(bevel(surface, 10, dark, Vec2::ZERO, 0.59 + over * 0.4));
        if response.has_focus() {
            p.rect_stroke(surface, 10, egui::Stroke::new(1.2_f32, color), egui::StrokeKind::Inside);
        }
        let mut font = egui::FontId::proportional(if primary { 14. } else { 13. });
        let mut galley = p.layout_no_wrap(text.clone(), font.clone(), ink);
        if galley.size().x > rect.width() - 12. {
            font.size *= (rect.width() - 12.).max(1.) / galley.size().x;
            galley = p.layout_no_wrap(text, font, ink);
        }
        let icon = rect.width() > galley.size().x + 40.;
        let center = rect.center() + vec2(if icon { 10. } else { 0. }, 0.);
        let start = center - galley.mesh_bounds.center().to_vec2();
        let c = egui::pos2(start.x - 13., rect.center().y);
        p.galley(start, galley, ink);
        if icon {
            if !primary {
                crate::ui_chrome::paint_icon(ui, crate::ui_chrome::Icon::Refresh, c, 14., ink);
            } else if label == "暂停互动" {
                for x in [c.x - 2.2, c.x + 2.2] {
                    p.vline(x, c.y - 4.5..=c.y + 4.5, egui::Stroke::new(1.65_f32, ink));
                }
            } else {
                p.add(Shape::convex_polygon(
                    vec![c + vec2(-3., -5.), c + vec2(5., 0.), c + vec2(-3., 5.)],
                    ink, egui::Stroke::NONE,
                ));
            }
        }
        response.on_hover_cursor(egui::CursorIcon::PointingHand)
    }).inner
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lens_tracks_unequal_widths_and_keeps_its_highlight_on_a_rapid_reversal() {
        let slots = [(2., 62.), (65., 78.), (144., 46.), (191., 46.)]
            .map(|(left, w)| Rect::from_min_size(egui::pos2(left, 2.), vec2(w, 32.)));
        for (i, &start) in slots.iter().enumerate() {
            for (j, &target) in slots.iter().enumerate() {
                if i == j { continue; }
                let mut shuttle = Shuttle::new(i, start);
                assert_eq!(shuttle.sample(j, target, 0., 0.205), (start, 0.));
                let (moving, travel) = shuttle.sample(j, target, 0.093, 0.205);
                assert!(travel.abs() > 0.4 && moving.is_positive());
                let (back, reflection) = shuttle.sample(i, start, 0.093, 0.205);
                assert!(back.min.distance(moving.min) < 0.01 && back.max.distance(moving.max) < 0.01);
                assert!((travel - reflection).abs() < 0.001);
                assert_eq!(shuttle.sample(i, start, 0.4, 0.205), (start, 0.));
                assert_eq!(shuttle.sample(j, target, 0.4, 0.), (target, 0.));
            }
        }
    }
}
