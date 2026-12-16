//! The case has a single, opaque ground. Derive it from the static artwork,
//! never from the animated foreground. Keep the real preview texture intact.
use crate::ui_style::smooth;
use eframe::egui::{
    self, Color32, ColorImage, Rect, TextureHandle,
    epaint::{Mesh, Vertex},
    pos2, vec2,
};
use serde_json::{Map, Value};

/// Look around the perimeter, where the image meets the window. A channel
/// median rejects sparse fireworks, key legends, and strong central subjects.
pub fn sample(image: &ColorImage) -> Option<Color32> {
    let [w, h] = image.size;
    if w == 0 || h == 0 {
        return None;
    }
    let mut counts = [[0_u16; 256]; 3];
    let mut total = 0;
    for row in 0..28 {
        for col in 0..72 {
            if (2..26).contains(&row) && (5..67).contains(&col) {
                continue;
            }
            let c = image[((2 * col + 1) * w / 144, (2 * row + 1) * h / 56)];
            if c.a() < 48 {
                continue;
            }
            let [r, g, b, _] = c.to_srgba_unmultiplied();
            for (bins, value) in counts.iter_mut().zip([r, g, b]) {
                bins[value as usize] += 1;
            }
            total += 1;
        }
    }
    if total == 0 {
        return None;
    }
    let [r, g, b] = counts.map(|bins| {
        let mut n = 0;
        bins.into_iter()
            .position(|count| {
                n += count;
                n > total / 2
            })
            .unwrap_or(0) as u8
    });
    Some(Color32::from_rgb(r, g, b))
}

/// Only user-selected, solid background colors override the artwork. White
/// multipliers used by the stock artwork and all effect palettes are ignored.
pub(super) fn solid(values: &Map<String, Value>) -> Option<Color32> {
    let v = if values.get("backgroundStyle").and_then(Value::as_i64) == Some(1) {
        values
            .get("backgroundSolidColor")
            .or_else(|| values.get("backgroundColor"))
    } else if values
        .get("backgroundMode")
        .is_none_or(|mode| mode == "solid")
    {
        values.get("background")
    } else {
        None
    }?;
    let rgb = v.as_array()?;
    let byte = |i: usize| u8::try_from(rgb.get(i)?.as_u64()?).ok();
    Some(Color32::from_rgb(byte(0)?, byte(1)?, byte(2)?))
}

/// One projection for both the texture and pointer. Chrome overlays the
/// image, while its caption, controls and resize grip keep their own input.
pub(super) struct View {
    pub area: Rect,
    pub input: Rect,
    artwork: Rect,
    navigation: f32,
    inspector: f32,
}

impl View {
    pub fn new(window: Rect, body: Rect, bottom: f32, open_bottom: f32) -> Self {
        let area = Rect::from_min_max(window.min, pos2(body.right(), bottom));
        let open = area.with_max_y(open_bottom);
        // Cover the entire band at the renderer's 8:3 aspect ratio. During
        // collapse, reveal less of this same frame without zooming it.
        let height = open.height().max(open.width() * 0.375);
        let artwork = Rect::from_center_size(open.center(), vec2(height / 0.375, height));
        let navigation = (body.left() - window.left()).max(0.);
        let inspector = (window.right() - body.right()).max(0.);
        let input = area
            .intersect(body)
            .with_max_x(body.right() - inspector.min(4.));
        Self {
            area,
            input,
            artwork,
            navigation,
            inspector,
        }
    }

    pub fn uv(&self, pos: egui::Pos2) -> egui::Pos2 {
        ((pos - self.artwork.min) / self.artwork.size()).to_pos2()
    }

    pub fn shape(&self, texture: &TextureHandle, opacity: f32) -> egui::Shape {
        let mut mesh = Mesh::with_texture(texture.id());
        const COLS: usize = 36;
        const ROWS: usize = 15;
        mesh.vertices.reserve((COLS + 1) * (ROWS + 1));
        mesh.indices.reserve(6 * COLS * ROWS);
        let ramp = |t: f32| smooth(t.clamp(0., 1.));
        let size = self.area.size();
        let nav = ramp(self.navigation / 110.);
        let side = ramp(self.inspector / 85.);
        // Only soften the two seams. At the window edges the artwork can
        // bleed all the way out, with local contrast beneath chrome labels.
        for x in 0..=COLS {
            let left = size.x * x as f32 / COLS as f32;
            let right = size.x - left;
            let navigation = 1. - 0.80 * nav * ramp((self.navigation + 92. - left) / 114.);
            let inspector = 1. - side * (1. - ramp(right / 90.));
            let label = ramp((left - 212.) / 108.) * ramp((right + self.inspector - 274.) / 110.);
            let caption = 0.21 + 0.50 * label;
            for y in 0..=ROWS {
                let top = size.y * y as f32 / ROWS as f32;
                let pos = self.area.min + vec2(left, top);
                let header = caption + (1. - caption) * ramp((top - 26.) / 79.);
                let foot = ramp((size.y - top) / 72.);
                let alpha = opacity * navigation * inspector * header * foot;
                mesh.vertices.push(Vertex {
                    pos,
                    uv: self.uv(pos),
                    color: Color32::WHITE.gamma_multiply(alpha),
                });
                if x < COLS && y < ROWS {
                    let i = (x * (ROWS + 1) + y) as u32;
                    let j = i + ROWS as u32 + 1;
                    mesh.add_triangle(i, j, i + 1);
                    mesh.add_triangle(j, j + 1, i + 1);
                }
            }
        }
        mesh.into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn backdrop_fills_to_inspector_without_consuming_the_chrome() {
        let window = Rect::from_min_size(pos2(0., 0.), vec2(1380., 880.));
        for (nav, inspector) in [(0., 224.), (122., 400.), (61., 112.), (0., 0.)] {
            let body = Rect::from_min_max(pos2(nav, 50.), pos2(1380. - inspector, 880.));
            let view = View::new(window, body, 393., 393.);
            assert_eq!(
                view.area,
                Rect::from_min_max(window.min, pos2(body.right(), 393.))
            );
            assert_eq!(view.input.min, body.min);
            assert!(!view.input.contains(pos2(740., 32.)));
            assert!(!view.input.contains(pos2(700., 410.)));
            if inspector > 0. {
                assert!(!view.input.contains(pos2(body.right() - 2., 265.)));
            }
            assert!(view.input.contains(pos2(body.left() + 7., 180.)));
            assert!(view.input.contains(pos2(body.right() - 9., 180.)));
            assert!(view.artwork.contains_rect(view.area));
            assert!((view.artwork.aspect_ratio() - 8. / 3.).abs() < 1e-5);
            let center = view.uv(view.area.center());
            assert!(center.distance(pos2(0.5, 0.5)) < 1e-5);
        }
    }

    #[test]
    fn reveal_clips_the_same_texture_without_shifting_input_or_stretching() {
        let window = Rect::from_min_size(pos2(0., 0.), vec2(1380., 880.));
        let body = Rect::from_min_max(pos2(0., 50.), pos2(1156., 880.));
        let open = View::new(window, body, 393., 393.);
        let partial = View::new(window, body, 265., 393.);
        assert_eq!(partial.artwork, open.artwork);
        for point in [pos2(12., 70.), pos2(605., 204.), pos2(1140., 245.)] {
            assert_eq!(open.uv(point), partial.uv(point));
            assert!(
                open.artwork
                    .lerp_inside(open.uv(point).to_vec2())
                    .distance(point)
                    < 0.001
            );
        }
    }

    #[test]
    fn large_subject_and_sparse_bright_marks_do_not_tint_the_ground() {
        let base = Color32::from_rgb(14, 17, 27);
        for foreground in [Color32::RED, Color32::WHITE, Color32::BLUE] {
            let mut image = ColorImage::filled([72, 28], base);
            for y in 2..26 {
                for x in 5..67 {
                    image[(x, y)] = foreground;
                }
            }
            for x in (0..72).step_by(3) {
                image[(x, 0)] = foreground;
            }
            assert_eq!(sample(&image), Some(base));
        }
    }

    #[test]
    fn only_explicit_solid_backgrounds_override_the_cover() {
        let ground = Some(Color32::from_rgb(27, 36, 45));
        for values in [
            json!({"backgroundStyle":1, "backgroundSolidColor":[27,36,45], "color":[255,0,0]}),
            json!({"backgroundStyle":1, "backgroundColor":[27,36,45]}),
            json!({"backgroundMode":"solid", "background":[27,36,45]}),
        ] {
            assert_eq!(solid(values.as_object().unwrap()), ground);
        }
        for values in [
            json!({"backgroundStyle":0, "backgroundColor":[255,255,255], "color":[0,255,0]}),
            json!({"backgroundMode":"image", "background":[27,36,45]}),
            json!({"backgroundStyle":1, "backgroundSolidColor":[300,36,45]}),
        ] {
            assert_eq!(solid(values.as_object().unwrap()), None);
        }
    }
}
