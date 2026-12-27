//! Shared material and local text scale for the manager's floating surfaces.
use eframe::egui::{
    self, Color32, Context, FontId, Id, Rect, Shape, Stroke, TextStyle, TextureHandle, TextureId,
    Ui,
    epaint::{RectShape, Shadow},
    pos2, vec2,
};

pub const TITLE: f32 = 17.;
pub const BODY: f32 = 13.;
pub const NOTE: f32 = 12.;

#[derive(Clone, Copy)]
struct Diffusion {
    pass: u64,
    texture: TextureId,
    uv: Rect,
    weight: f32,
}

fn light_id(ctx: &Context) -> Id {
    Id::new(("popup-light", ctx.viewport_id()))
}

/// The preview already maintains a low-pass filtered projection. Only borrow
/// its texture for this paint pass. No framebuffer copy or background timer.
pub fn set_diffusion(ctx: &Context, texture: TextureId, uv: Rect, weight: f32) {
    let id = light_id(ctx);
    let source = Diffusion {
        pass: ctx.cumulative_pass_nr(),
        texture,
        uv,
        weight,
    };
    ctx.data_mut(|d| d.insert_temp(id, source));
}

fn source(ctx: &Context) -> Option<Diffusion> {
    let id = light_id(ctx);
    let pass = ctx.cumulative_pass_nr();
    ctx.data(|d| d.get_temp::<Diffusion>(id))
        .filter(|s| s.pass == pass && s.weight > 0.)
}

fn corner_light(ctx: &Context) -> TextureId {
    let id = Id::new("popup-corner-light");
    if let Some(texture) = ctx.data(|d| d.get_temp::<TextureHandle>(id)) {
        return texture.id();
    }
    let pixels = (0..32 * 32)
        .map(|i| {
            let x = (i % 32) as f32 / 31.;
            let y = (i / 32) as f32 / 31.;
            let glint = (1. - 1.35 * x - 1.8 * y).max(0.).powi(2);
            let edge = (1. - y).powi(6);
            Color32::from_white_alpha((16. * glint + 6. * edge) as u8)
        })
        .collect();
    let texture = ctx.load_texture(
        "popup-glint",
        egui::ColorImage::new([32; 2], pixels),
        egui::TextureOptions::LINEAR,
    );
    let handle = texture.id();
    ctx.data_mut(|d| d.insert_temp(id, texture));
    handle
}

fn material(ctx: &Context, r: Rect, radius: u8, dark: bool) -> Shape {
    let mut layers = Vec::with_capacity(3);
    if let Some(source) = source(ctx) {
        let bounds = ctx.content_rect();
        let uv = |p: egui::Pos2| {
            let pos = (p - bounds.min) / bounds.size().max(vec2(1., 1.));
            source.uv.min + source.uv.size() * pos
        };
        let alpha = if dark { 0.29 } else { 0.20 };
        let tint = Color32::WHITE.gamma_multiply(alpha * source.weight);
        layers.push(Shape::Rect(
            RectShape::filled(r, radius, tint)
                .with_texture(source.texture, Rect::from_min_max(uv(r.min), uv(r.max))),
        ));
    }
    layers.push(Shape::Rect(
        RectShape::filled(r, radius, Color32::WHITE).with_texture(
            corner_light(ctx),
            Rect::from_min_max(pos2(0., 0.), pos2(1., 1.)),
        ),
    ));
    let rim = if dark {
        Color32::from_white_alpha(40)
    } else {
        Color32::from_black_alpha(30)
    };
    layers.push(Shape::rect_stroke(
        r,
        radius,
        Stroke::new(1_f32, rim),
        egui::StrokeKind::Inside,
    ));
    Shape::Vec(layers)
}

pub fn menu_visuals(v: &mut egui::Visuals) {
    v.menu_corner_radius = 14.into();
    v.popup_shadow = Shadow {
        offset: [0, 8],
        blur: 22,
        spread: 0,
        color: Color32::from_black_alpha(if v.dark_mode { 82 } else { 39 }),
    };
    v.window_stroke = Stroke::new(
        1_f32,
        if v.dark_mode {
            Color32::from_white_alpha(32)
        } else {
            Color32::from_black_alpha(26)
        },
    );
}

fn surface(ui: &mut Ui) -> Color32 {
    let dark = ui.visuals().dark_mode;
    let neutral = if dark {
        Color32::from_rgb(17, 16, 29)
    } else {
        Color32::from_rgb(246, 248, 253)
    };
    let base = neutral.lerp_to_gamma(ui.visuals().window_fill(), 0.44);
    let style = ui.style_mut();
    for (role, size) in [
        (TextStyle::Heading, TITLE),
        (TextStyle::Body, BODY),
        (TextStyle::Button, BODY),
        (TextStyle::Small, NOTE),
    ] {
        style.text_styles.insert(role, FontId::proportional(size));
    }
    style.spacing.item_spacing = vec2(8., 8.);
    style.spacing.button_padding = vec2(12., 7.);
    style.visuals.window_fill = base;
    let face = if dark {
        Color32::from_white_alpha(18)
    } else {
        Color32::from_black_alpha(13)
    };
    style.visuals.faint_bg_color = face;
    style.visuals.widgets.inactive.weak_bg_fill = face;
    style.visuals.widgets.inactive.bg_stroke = Stroke::NONE;
    base
}

pub fn menu<R>(ui: &mut Ui, contents: impl FnOnce(&mut Ui) -> R) -> R {
    let base = surface(ui);
    let slot = ui.painter().add(Shape::Noop);
    let result = contents(ui);
    let r = ui.min_rect() + ui.spacing().menu_margin;
    let radius = ui.visuals().menu_corner_radius.nw;
    ui.painter().set(
        slot,
        Shape::Vec(vec![
            Shape::rect_filled(r, radius, base),
            material(ui.ctx(), r, radius, ui.visuals().dark_mode),
        ]),
    );
    result
}

pub fn show<R>(
    ctx: &Context,
    id: Id,
    contents: impl FnOnce(&mut Ui) -> R,
) -> egui::ModalResponse<R> {
    let screen = ctx.content_rect();
    let margin = if screen.width() < 540. || screen.height() < 480. {
        14
    } else {
        22
    };
    let dark = ctx.style().visuals.dark_mode;
    let frame = egui::Frame::new()
        .inner_margin(margin)
        .corner_radius(20)
        .shadow(Shadow {
            offset: [0, 12],
            blur: 32,
            spread: 0,
            color: Color32::from_black_alpha(if dark { 92 } else { 44 }),
        });
    egui::Modal::new(id)
        .frame(frame)
        .backdrop_color(Color32::from_rgba_unmultiplied(
            7,
            9,
            22,
            if dark { 95 } else { 70 },
        ))
        .show(ctx, |ui| {
            let base = surface(ui);
            let slot = ui.painter().add(Shape::Noop);
            let result = contents(ui);
            let r = ui.min_rect().expand(margin as f32);
            ui.painter().set(
                slot,
                Shape::Vec(vec![
                    Shape::rect_filled(r, 20, base),
                    material(ctx, r, 20, dark),
                ]),
            );
            result
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn popup_uses_local_type_and_never_reuses_a_previous_pass_texture() {
        let ctx = Context::default();
        let before = ctx.style().text_styles.clone();
        let id = TextureId::User(75);
        let _ = ctx.run(egui::RawInput::default(), |ctx| {
            let bounds = Rect::from_min_max(pos2(0., 0.), pos2(1., 1.));
            set_diffusion(ctx, id, bounds, 1.);
            assert_eq!(source(ctx).unwrap().texture, id);
            show(ctx, Id::new("popup-fonts"), |ui| {
                for (style, size) in [
                    (TextStyle::Heading, TITLE),
                    (TextStyle::Small, NOTE),
                    (TextStyle::Button, BODY),
                    (TextStyle::Body, BODY),
                ] {
                    assert_eq!(style.resolve(ui.style()).size, size);
                }
                ui.label("Body");
            });
        });
        let _ = ctx.run(egui::RawInput::default(), |ctx| {
            assert!(source(ctx).is_none());
            assert_eq!(ctx.style().text_styles, before);
        });
    }
}
