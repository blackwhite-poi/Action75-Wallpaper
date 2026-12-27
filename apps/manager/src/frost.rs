//! Shared glass surfaces, motion and accent for the manager.
pub mod controls;
use crate::ui_style;
use eframe::egui::{self, Color32, Pos2, Rect, Stroke, pos2, vec2};

pub fn set_light(ctx: &egui::Context, sample: Option<Color32>, strength: f32) {
    ctx.data_mut(|data| data.insert_temp(egui::Id::new("cover-light"), (sample, strength)));
}

pub fn light(ctx: &egui::Context) -> Option<(Color32, f32)> {
    let (sample, strength) = ctx.data(|d| {
        d.get_temp::<(Option<Color32>, f32)>(egui::Id::new("cover-light"))
    })?;
    (strength > 0.).then_some((sample?, strength))
}

pub fn accent(ui: &egui::Ui) -> Color32 {
    let dark = ui.visuals().dark_mode;
    let neutral = if dark { Color32::from_rgb(185, 211, 249) } else { Color32::from_rgb(37, 81, 132) };
    let Some((c, strength)) = light(ui.ctx()) else {
        return neutral;
    };
    let offset = c.r().max(c.g()).max(c.b()) as f32;
    let channel = |v: u8| {
        let difference = (offset - v as f32) * 1.28;
        if dark { (249. - difference).max(166.) as u8 }
        else { (119. - difference).max(27.) as u8 }
    };
    let tint = Color32::from_rgb(channel(c.r()), channel(c.g()), channel(c.b()));
    let color = ui_style::mix(neutral, tint, strength);
    // Active labels sit on both glass and bare ground. Keep some headroom
    // for reflections. Interpolate in linear light to preserve the hue.
    let panel = ui_style::luminance(ui.visuals().panel_fill);
    let face = ui_style::luminance(ui.visuals().window_fill);
    let fg = ui_style::luminance(color);
    let (target, end) = if dark {
        ((panel.max(face) + 0.05) * 5.1 - 0.05, 1.)
    } else {
        ((panel.min(face) + 0.05) / 5.1 - 0.05, 0.)
    };
    let t = ((target - fg) / (end - fg)).clamp(0., 1.);
    if t <= 0. { return color; }
    let linear = egui::Rgba::from(color);
    let shift = |v| egui::lerp(v..=end, t);
    egui::Rgba::from_rgb(shift(linear.r()), shift(linear.g()), shift(linear.b())).into()
}

pub fn glass(ui: &egui::Ui, rect: Rect, r: u8, density: f32) {
    surface(ui, rect, r, density, true);
}

fn surface(ui: &egui::Ui, rect: Rect, r: u8, density: f32, framed: bool) {
    if !rect.is_positive() {
        return;
    }
    let p = ui.painter();
    let dark = ui.visuals().dark_mode;
    let neutral = if dark {
        ui_style::mix(Color32::from_rgb(16, 17, 24), ui.visuals().panel_fill, 0.33)
    } else {
        Color32::from_rgb(244, 250, 255)
    };
    let reflection = light(ui.ctx()).map_or(0., |(_, t)| t);
    let base = ui_style::mix(neutral, ui.visuals().window_fill, reflection);
    if framed && r > 0 {
        p.add(
            egui::epaint::Shadow {
                offset: [0, 6],
                blur: 18,
                spread: 0,
                color: Color32::from_black_alpha(if dark { 44 } else { 23 }),
            }
            .as_shape(rect, r),
        );
    }
    let opacity = if dark {
        density * (0.62 - 0.22 * reflection)
    } else {
        0.24 + density * (0.55 - 0.29 * reflection)
    };
    p.rect_filled(rect, r, base.gamma_multiply(opacity));
    if r > 0 {
        finish(p, rect, r, density, dark);
        if framed { rim(p, rect, r, dark); }
    }
}

/// Continue the diffuse backdrop through the gallery without an outer frame.
pub fn library(ui: &egui::Ui) {
    // Soften the wallpaper behind the controls without drawing a second
    // rounded container around the grid.
    let area = ui.available_rect_before_wrap().expand2(vec2(18., 34.));
    let base = ui.visuals().panel_fill;
    let mut mesh = egui::Mesh::default();
    for (i, (y, alpha)) in [(area.top(), 0.), (area.top()+44., 0.44),
        (area.bottom(), 0.47)].into_iter().enumerate() {
        for (j, (x, fade)) in [(area.left(), 1.), (area.right()-86., 1.),
            (area.right(), 0.)].into_iter().enumerate() {
            mesh.colored_vertex(pos2(x,y), base.gamma_multiply(alpha * fade));
            if i > 0 && j > 0 {
                let end = (3*i + j) as u32;
                mesh.add_triangle(end-4, end-3, end);
                mesh.add_triangle(end-4, end, end-1);
            }
        }
    }
    ui.painter().add(mesh);
}

// A soft reflection follows the surface. The grain stays fixed in physical
// pixels, so it never crawls during a resize or a drawer animation.
fn finish(p: &egui::Painter, rect: Rect, radius: u8, density: f32, dark: bool) {
    const SIDE: usize = 128;
    let ctx = p.ctx();
    let id = egui::Id::new("glass-finish");
    let (sheen, grain) = ctx.data(|d| d.get_temp::<(egui::TextureHandle, egui::TextureHandle)>(id)).unwrap_or_else(|| {
        let light = (0..64 * 64).map(|i| {
            let x = (i % 64) as f32 / 63.;
            let y = (i / 64) as f32 / 63.;
            let a = 0.66 * x + 0.34 * y;
            let glint = (1. - 2.7 * a).max(0.).powi(2);
            let limit = 1. - ui_style::smooth((y * 5.).min(1.));
            Color32::from_white_alpha((20. * glint + 8. * limit) as u8)
        }).collect();
        let sheen = ctx.load_texture("glass-sheen", egui::ColorImage::new([64; 2], light),
            egui::TextureOptions::LINEAR);
        let mut seed = 75_u32;
        let pixels = (0..SIDE * SIDE).map(|_| {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            let value = (seed >> 24) as u8;
            let alpha = value.abs_diff(128) / 23;
            if value < 128 { Color32::from_black_alpha(alpha) }
            else { Color32::from_white_alpha(alpha) }
        }).collect();
        let tile = ctx.load_texture("glass-grain", egui::ColorImage::new([SIDE; 2], pixels),
            egui::TextureOptions::NEAREST_REPEAT);
        ctx.data_mut(|d| d.insert_temp(id, (sheen.clone(), tile.clone())));
        (sheen, tile)
    });
    let reflection = Color32::WHITE.gamma_multiply((density * if dark { 0.85 } else { 1.5 }).min(1.));
    let unit = Rect::from_min_max(Pos2::ZERO, pos2(1.,1.));
    p.add(egui::epaint::RectShape::filled(rect, radius, reflection).with_texture(sheen.id(), unit));
    let scale = ctx.pixels_per_point() / SIDE as f32;
    let uv = Rect::from_min_max(rect.min * scale, rect.max * scale);
    let tint = Color32::WHITE.gamma_multiply(density);
    p.add(egui::epaint::RectShape::filled(rect, radius, tint).with_texture(grain.id(), uv));
}

// Use a single antialiased path for the rim. Subdivide the straight edges so
// the specular light fades over a short distance even on very wide panels.
fn rim(p: &egui::Painter, rect: Rect, r: u8, dark: bool) {
    if rect.width() < 4. || rect.height() < 4. { return; }
    let mut corners = Vec::with_capacity(48);
    egui::epaint::tessellator::path::rounded_rectangle(
        &mut corners, rect.shrink(0.6), egui::CornerRadius::same(r).into()
    );
    let mut outline = Vec::with_capacity(corners.len() + 48);
    for (&from, &to) in corners.iter().zip(corners.iter().cycle().skip(1)) {
        let count = (from.distance(to) / 44.).ceil() as u32;
        for n in 0..count {
            outline.push(from.lerp(to, n as f32 / count as f32));
        }
    }
    let stroke = egui::epaint::PathStroke::new_uv(1_f32, move |_, pos| {
        let uv = (pos - rect.min) / rect.size();
        let along = (uv.x * 0.60 + uv.y * 0.40).clamp(0., 1.);
        let falloff = |t: f32, spread: f32| (1. - t.abs() / spread).max(0.).powi(2);
        let specular = 0.75 * falloff(along, 0.21)
            + 0.29 * falloff(along - 0.59, 0.19) + 0.46 * falloff(1. - along, 0.15);
        let strength = if dark { 0.064 + specular * 0.44 } else { 0.26 + specular * 0.66 };
        Color32::from_white_alpha((strength * 255.) as u8)
    });
    p.add(egui::Shape::closed_line(outline, stroke));
}

/// Shared spacing for the desktop cutout, inner gutter and thumbnail columns.
pub const GUTTER: i8 = 18;
pub const RAIL_WIDTH: f32 = 74. + GUTTER as f32;
pub const RAIL_FRACTION: f32 = 74. / RAIL_WIDTH;
const RAIL_OPACITY: f32 = 0.96;

pub fn rail_width(_size: egui::Vec2) -> f32 {
    RAIL_WIDTH
}

pub fn corner(height: f32) -> f32 {
    (height * 0.044).clamp(24., 42.)
}

// A broad diffuse reflection with a shallow roll-off at the far edge.
// Keep the alpha constant so background details never show in bright bands.
fn rail_material(rect: Rect, base: Color32, tint: Color32, dark: bool, pixel: f32, alpha: f32) -> egui::Mesh {
    let mut mesh = egui::Mesh::default();
    let side = (2. * pixel / rect.width()).min(0.12);
    let columns = [0., side, 0.14, 0.36, 0.62, 0.82, 1. - side, 1.];
    let stride = columns.len() as u32;
    mesh.vertices.reserve(17 * columns.len());
    mesh.indices.reserve(16 * (columns.len() - 1) * 6);
    for row in 0..=16 {
        let y = row as f32 / 16.;
        for (col, x) in columns.into_iter().enumerate() {
            // Two soft, off-axis reflections separated by a darker body.
            // Tint comes from the preview, with no extra white overlay.
            let upper = ui_style::smooth((1. - 0.52 * x - 2.5 * y).max(0.));
            let lower = ui_style::smooth((0.74 * x + 2.3 * y - 2.12).max(0.));
            let light = upper + 0.54 * lower;
            let body = ui_style::mix(base, tint, light * if dark { 0.112 } else { 0.075 });
            let bevel = if col + 1 == columns.len() { 0.065 } else { 0. };
            let shade = (1. - light) * if dark { 0.064 } else { 0.032 };
            let body = ui_style::mix(body, Color32::BLACK, shade + bevel);
            let glint = if col == 0 { 0.042 } else { 0. };
            let face = ui_style::mix(body, Color32::WHITE, glint + 0.032 * (1. - x) * (1. - y));
            let i = mesh.vertices.len() as u32;
            mesh.colored_vertex(rect.min + vec2(x, y) * rect.size(), face.gamma_multiply(alpha));
            if col > 0 && row > 0 {
                mesh.add_triangle(i - stride - 1, i - stride, i - 1);
                mesh.add_triangle(i - 1, i - stride, i);
            }
        }
    }
    mesh
}

fn rail_reflection(p: &egui::Painter, rect: Rect, pixel: f32, dark: bool, opacity: f32) {
    if rect.width() < 6. * pixel { return; }
    // Match the physical half-pixel radius of the composition mask. Only
    // the mask clips the silhouette, this highlight is entirely inside it.
    let radius = corner(rect.height()).min(rect.width() * 0.5);
    let radius = (radius * 2. / pixel).round() * pixel * 0.5;
    let mut path = Vec::with_capacity(68);
    egui::epaint::tessellator::path::rounded_rectangle(
        &mut path, rect.shrink(pixel), egui::epaint::CornerRadiusF32::same(radius - pixel),
    );
    // Subdivide the long straight sections too, so the reflection fades
    // between the two corners instead of outlining the full height.
    let mut outline = Vec::with_capacity(path.len() + 64);
    for (&start, &end) in path.iter().zip(path.iter().cycle().skip(1)) {
        let steps = (start.distance(end) / 32.).ceil() as usize;
        for i in 0..steps {
            outline.push(start.lerp(end, i as f32 / steps as f32));
        }
    }
    let stroke = egui::epaint::PathStroke::new_uv(pixel, move |_, pos| {
        let uv = (pos - rect.min) / rect.size();
        let top = (1. - 0.85 * uv.x - 3.4 * uv.y).clamp(0., 1.);
        let foot = (0.85 * uv.x + 3.4 * uv.y - 3.25).clamp(0., 1.);
        let falloff = 1. - ui_style::smooth(top + 0.65 * foot);
        // Even on pale stock keep the rim's extra opacity near one alpha
        // step after compositing. Darken the far edge with hue instead.
        let (hue, amount) = if dark {
            (Color32::WHITE, egui::lerp(0.24..=0.045, falloff))
        } else {
            let edge = ui_style::mix(Color32::WHITE, Color32::from_rgb(178, 165, 144), falloff);
            (edge, egui::lerp(0.14..=0.10, falloff))
        };
        hue.gamma_multiply(amount * opacity)
    });
    p.add(egui::Shape::closed_line(outline, stroke));
}

pub fn rail(ui: &egui::Ui, r: Rect, opacity: f32, masked: bool) {
    let opacity = opacity.clamp(0.0, 1.0);
    if opacity <= 0.0 || r.width() <= 0.0 || r.height() <= 0.0 {
        return;
    }

    let p = ui.painter();
    let dark = ui.visuals().dark_mode;
    let neutral = if dark {
        Color32::from_rgb(14, 16, 22)
    } else {
        Color32::WHITE
    };
    let base_color = light(ui.ctx()).map_or(neutral, |(_, strength)| {
        let body = ui_style::mix(ui.visuals().panel_fill, ui.visuals().window_fill, 0.54);
        ui_style::mix(neutral, body, strength)
    });
    let alpha = RAIL_OPACITY * opacity;
    let pixel = 1. / ui.ctx().pixels_per_point();
    if masked {
        p.add(rail_material(r, base_color, accent(ui), dark, pixel, alpha));
    } else {
        let radius = corner(r.height()).min(r.width() * 0.5).round() as u8;
        p.rect_filled(r, radius, base_color.gamma_multiply(alpha));
        // Maximized windows have no composition mask. Keep the roll-off
        // on the same rounded geometry in that path.
        finish(p, r, radius, 0.65 * opacity, dark);
    }
    rail_reflection(p, r, pixel, dark, opacity);
    let dot_color = if dark {
        Color32::from_rgb(220, 224, 232).gamma_multiply(0.38 * opacity)
    } else {
        Color32::from_rgb(24, 28, 36).gamma_multiply(0.42 * opacity)
    };
    p.circle_filled(r.center_top() + vec2(0.0, r.width() * 0.196), r.width() * 0.049, dot_color);
}

pub fn chip(ui: &egui::Ui, text: egui::RichText, active: bool) -> egui::Button<'static> {
    let ink = if ui.visuals().dark_mode {
        Color32::from_rgb(10, 37, 59)
    } else {
        Color32::WHITE
    };
    if active {
        egui::Button::new(text.color(ink))
            .corner_radius(16)
            .fill(accent(ui))
            .stroke(Stroke::NONE)
    } else {
        egui::Button::new(text.color(ui.visuals().weak_text_color()))
            .corner_radius(16)
            .frame_when_inactive(false)
    }
}

#[derive(Clone, Copy)]
struct Slide {
    index: usize,
    from: f32,
    to: f32,
    velocity: f32,
    start: f64,
    duration: f32,
}

impl Slide {
    fn resting(index: usize, y: f32) -> Self {
        Self { index, from: y, to: y, velocity: 0., start: 0., duration: 0. }
    }

    /// Cubic Hermite motion in points per second. When clicking successive
    /// tabs, carry the current velocity without overshooting the new tile.
    fn sample(self, now: f64) -> (f32, f32) {
        if self.duration <= 0. {
            return (self.to, 0.);
        }
        let t = ((now - self.start) as f32 / self.duration).clamp(0., 1.);
        let u = 1. - t;
        let y = egui::lerp(self.from..=self.to, ui_style::smooth(t))
            + self.velocity * self.duration * t * u * u;
        let velocity = (self.to - self.from) * 6. * t * u / self.duration
            + self.velocity * u * (1. - 3. * t);
        (y, velocity)
    }

    fn retarget(&mut self, index: usize, target: f32, now: f64, duration: f32) {
        if duration <= 0. || (index == self.index && target != self.to) {
            // Resizing or changing DPI is a layout change, not navigation.
            *self = Self::resting(index, target);
        } else if self.index != index {
            let (from, velocity) = self.sample(now);
            let delta = target - from;
            let velocity = delta.signum()
                * (delta.signum() * velocity).clamp(0., 2. * delta.abs() / duration);
            *self = Self { index, from, to: target, velocity, start: now, duration };
        }
    }
}

/// Keep the optical state separate from position. A change of direction
/// can brake the tab immediately, but the old highlight must not blink out.
#[derive(Clone, Copy)]
struct LensMotion {
    slide: Slide,
    inherited: f32,
}

impl LensMotion {
    fn travel(&self, now: f64, height: f32) -> f32 {
        if self.slide.duration <= 0. {
            return 0.;
        }
        let t = ((now - self.slide.start) as f32 / self.slide.duration).clamp(0., 1.);
        let direction = ((self.slide.to - self.slide.from) / height).clamp(-1., 1.);
        let release = if t < 0.5 { self.inherited } else { 0. };
        // Normalized Hermite speed. Ease its endpoints to settle the
        // highlights gently and keep the stretch independent of frame rate.
        egui::lerp(release..=direction, ui_style::smooth(4. * t * (1. - t)))
    }

    fn advance(&mut self, index: usize, target: f32, span: f32, now: f64, seconds: f32) -> (f32, f32) {
        if self.slide.index != index {
            self.inherited = self.travel(now, span);
        }
        let distance = (self.slide.sample(now).0 - target).abs() / span;
        let length = ui_style::smooth(((distance - 1.25) / 4.).clamp(0., 1.));
        self.slide.retarget(index, target, now, seconds * (1. + 0.34 * length));
        (self.slide.sample(now).0, self.travel(now, span))
    }

    fn frame(&mut self, index: usize, slot: Rect, now: f64, seconds: f32) -> (Rect, f32) {
        let target = slot.center().y;
        let (y, travel) = self.advance(index, target, slot.height(), now, seconds);
        let tile = slot.translate(vec2(0., y - target));
        (tile.expand2(vec2(-0.8, 3.6) * travel.abs()), travel)
    }
}

pub fn lens(ui: &egui::Ui, slot: Rect, index: usize) {
    let id = ui.id().with("rail-motion");
    let ctx = ui.ctx();
    let target = slot.center().y;
    let now = ctx.input(|i| i.time);
    let duration = ui_style::motion_duration(ctx, 0.205);
    let (tile, motion, moving) = ctx.data_mut(|d| {
        let state = d.get_temp_mut_or_insert_with(id, || LensMotion {
            slide: Slide::resting(index, target),
            inherited: 0.,
        });
        let (tile, motion) = state.frame(index, slot, now, duration);
        let moving = now < state.slide.start + f64::from(state.slide.duration);
        (tile, motion, moving)
    });
    if moving {
        ctx.request_repaint();
    }
    let p = ui.painter();
    let radius = (slot.height() * 0.25).round() as u8;
    p.add(controls::lens(ui, tile, radius, vec2(0., motion)));
    let marker = Rect::from_center_size(
        pos2(slot.left() - 3.5, tile.center().y),
        vec2(2.5, slot.height() * 0.375 + 5. * motion.abs()),
    );
    let bar = egui::epaint::RectShape::filled(marker, 1.5, accent(ui));
    p.add(bar.with_round_to_pixels(false));
}

pub fn toggle<'a>(value: &'a mut bool, label: &'a str, show_label: bool) -> impl egui::Widget + 'a {
    move |ui: &mut egui::Ui| {
        let text = ui.painter().layout_no_wrap(
            if show_label {
                label.to_owned()
            } else {
                String::new()
            },
            egui::FontId::proportional(13.),
            ui.visuals().text_color(),
        );
        let width = if show_label { text.size().x + 8. } else { 0. };
        let (r, mut response) =
            ui.allocate_exact_size(vec2(31. + width, 26.), egui::Sense::click());
        if response.clicked() {
            *value = !*value;
            response.mark_changed();
        }
        response.widget_info(|| {
            egui::WidgetInfo::selected(egui::WidgetType::Checkbox, ui.is_enabled(), *value, label)
        });
        let on = ui_style::animate(ui.ctx(), response.id.with("on"), *value, 0.16);
        let mut track = Rect::from_center_size(r.left_center() + vec2(15.5, 0.), vec2(31., 17.));
        let hover = ui_style::animate(
            ui.ctx(),
            response.id.with("hover"),
            response.hovered() || response.has_focus(),
            0.11,
        );
        let p = ui.painter();
        let dark = ui.visuals().dark_mode;
        let switch_ink = Color32::from_rgb(23, 24, 30);
        let base = if dark { Color32::from_gray(44) } else { Color32::from_gray(229) };
        let active = if dark { Color32::from_gray(241) } else { switch_ink };
        let track_fill = ui_style::mix(ui_style::mix(base, active, hover * 0.09), active, on);
        p.rect_filled(track, 9, track_fill);
        let ink = ui_style::mix(Color32::WHITE, switch_ink, if dark { on } else { 1. - on });
        p.circle_filled(
            track.left_center() + vec2(8.5 + 14. * on, 0.),
            6. + 0.65 * hover,
            ink,
        );
        if response.has_focus() {
            track = track.expand(2.);
            p.rect_stroke(
                track,
                11,
                Stroke::new(1_f32, ui.visuals().text_color()),
                egui::StrokeKind::Outside,
            );
        }
        if show_label {
            p.galley(
                r.left_center() + vec2(39., -text.size().y * 0.5),
                text,
                ui.visuals().text_color(),
            );
        }
        response.on_hover_cursor(egui::CursorIcon::PointingHand)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lens_retargets_continuously_and_stays_inside_each_trip() {
        for rate in [30., 60., 120., 144.] {
            let mut slide = Slide::resting(0, 64.);
            slide.retarget(4, 820., 0., 0.28);
            for (index, y, start) in [(2, 320., 0.05), (0, 64., 0.17), (4, 820., 0.32)] {
                let mid = slide.sample(start).0;
                slide.retarget(index, y, start, 0.22);
                assert!((slide.sample(start).0 - mid).abs() < 0.001);
                for k in 0..=40 {
                    let now = start + f64::from(k) / rate;
                    let (position, _) = slide.sample(now);
                    assert!((mid.min(y) - 0.001 ..= mid.max(y) + 0.001).contains(&position));
                }
                assert_eq!(slide.sample(start + 0.25), (y, 0.));
            }
            slide.retarget(2, 170., 0.4, 0.);
            assert_eq!(slide.sample(0.4), (170., 0.));
        }
    }

    #[test]
    fn rail_glass_slides_between_all_tools_and_can_reverse_in_flight() {
        let rail = Rect::from_min_size(Pos2::ZERO, vec2(74., 880.));
        let slots = crate::ui_chrome::navigation_slots(rail);
        for (index, slot) in slots.iter().enumerate() {
            for (next, &target) in slots.iter().enumerate() {
                if index == next { continue; }
                let mut state = LensMotion {
                    slide: Slide::resting(index, slot.center().y),
                    inherited: 0.,
                };
                let frame = |state: &mut LensMotion, t| state.frame(next, target, t, 0.205);
                let (first, motion) = frame(&mut state, 0.);
                assert!((first.center() - slot.center()).length() < 0.001);
                assert_eq!(motion, 0.);
                let mid = f64::from(state.slide.duration) / 2.;
                let (glass, motion) = frame(&mut state, mid);
                assert!(rail.contains_rect(glass));
                assert!(glass.height() > target.height() && glass.width() < target.width());
                assert_eq!(motion.signum(), (target.center().y - slot.center().y).signum());
                assert_eq!(frame(&mut state, 0.3), (target, 0.));
                let (back, carry) = state.frame(index, *slot, mid, 0.205);
                assert!((back.min - glass.min).length() < 0.001);
                assert!((back.max - glass.max).length() < 0.001);
                assert_eq!(carry, motion);
                assert_eq!(state.frame(next, target, mid, 0.), (target, 0.));
            }
        }
    }

    #[test]
    fn frosted_rail_keeps_low_uniform_transmission_and_one_silhouette() {
        for scale in [1., 1.25, 1.5, 2.] {
            let bounds = Rect::from_min_size(Pos2::ZERO, vec2(86., 880.));
            for (base, tint, dark) in [
                (Color32::from_rgb(23, 23, 26), Color32::from_rgb(249, 219, 195), true),
                (Color32::from_rgb(255, 244, 218), Color32::from_rgb(119, 58, 27), false),
            ] {
                let mesh = rail_material(bounds, base, tint, dark, 1. / scale, RAIL_OPACITY);
                assert!(mesh.is_valid());
                assert!(mesh.vertices.iter().all(|v| bounds.contains(v.pos) && v.color.a() == 245));
                assert!(mesh.vertices.iter().any(|v| v.color != mesh.vertices[0].color));
                assert_eq!(mesh.calc_bounds(), bounds);
            }
        }
    }

    #[test]
    fn active_labels_remain_readable_on_light_and_dark_wallpaper_glass() {
        let ctx = egui::Context::default();
        for (dark, surface, light) in [
            (false, Color32::from_rgb(243, 243, 234), Color32::from_rgb(249, 249, 241)),
            (false, Color32::from_gray(178), Color32::from_rgb(254, 204, 112)),
            (true, Color32::from_rgb(53, 41, 37), Color32::from_rgb(248, 174, 88)),
            (true, Color32::from_gray(92), Color32::BLUE),
        ] {
            let _ = ctx.run(Default::default(), |ctx| {
                set_light(ctx, Some(light), 1.);
                egui::CentralPanel::default().show(ctx, |ui| {
                    ui.visuals_mut().dark_mode = dark;
                    ui.visuals_mut().window_fill = surface;
                    ui.visuals_mut().panel_fill = surface;
                    let l = |color| ui_style::luminance(color) + 0.05;
                    let (a, b) = (l(accent(ui)), l(surface));
                    assert!(a.max(b) / a.min(b) >= 4.5, "{surface:?}: {:?}", accent(ui));
                });
            });
        }
    }
}
