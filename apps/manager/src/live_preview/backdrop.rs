//! Sample the resting artwork without changing the preview texture.
use crate::ui_style::smooth;
use eframe::egui::{
    self, Color32, ColorImage, Rect, TextureId,
    epaint::{Mesh, Vertex},
    pos2, vec2,
};
use serde_json::{Map, Value};
use std::sync::Arc;

/// Match the cover's sample grid without allocating or reading back a GPU
/// texture. The caller requests this only when a new preset has settled.
pub(super) fn highlight(image: &ColorImage) -> Option<Color32> {
    let [w, h] = image.size;
    if w == 0 || h == 0 {
        return None;
    }
    crate::gallery_previews::weighted_light((0..216).map(|i| {
        let x = (2 * (i % 24) + 1) * w / 48;
        let y = (2 * (i / 24) + 1) * h / 18;
        image[(x, y)].to_srgba_unmultiplied()
    }))
}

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
#[derive(Clone, Copy, PartialEq)]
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

    // Continue the same projection beneath the inspector and library. The
    // reflection starts at the inspector seam even for cropped artwork.
    // Keep it still when the drawer clips or reverses the sharp layer.
    fn diffuse(&self, window: Rect, texture: TextureId, opacity: f32) -> Mesh {
        let mut mesh = Mesh::with_texture(texture);
        let width = self.artwork.width();
        let height = self.artwork.height();
        const SEAM: u32 = 12;
        let cols = if self.inspector > 0. { SEAM + 6 } else { SEAM };
        const ROWS: u32 = 16;
        mesh.vertices.reserve(((cols + 1) * (ROWS + 1)) as usize);
        mesh.indices.reserve((6 * cols * ROWS) as usize);
        for row in 0..=ROWS {
            let y = egui::lerp(window.top()..=window.bottom(), row as f32 / ROWS as f32);
            let dy = (y - self.artwork.bottom()).max(0.) / height;
            let header = smooth(((y - window.top()) / 115.).clamp(0., 1.));
            for col in 0..=cols {
                let x = if col > SEAM {
                    egui::lerp(self.area.right()..=window.right(), (col - SEAM) as f32 / 6.)
                } else {
                    egui::lerp(window.left()..=self.area.right(), col as f32 / SEAM as f32)
                };
                // Widen the reflected view slightly so interior light reaches
                // the outer edge even on a narrow inspector.
                let seam = self.area.right();
                let sample = if x > seam { seam - 1.34 * (x - seam) } else { x };
                let dx = (x - self.artwork.right()).max(0.) / (width * 0.46);
                let falloff = 1. - smooth(dx.hypot(dy).min(1.));
                let alpha = opacity * (0.13 + 0.83 * falloff) * (0.19 + 0.81 * header);
                mesh.vertices.push(Vertex {
                    pos: pos2(x, y),
                    uv: self.uv(pos2(sample, y)),
                    color: Color32::WHITE.gamma_multiply(alpha),
                });
                if row < ROWS && col < cols {
                    let i = row * (cols + 1) + col;
                    let j = i + cols + 1;
                    mesh.add_triangle(i, i + 1, j);
                    mesh.add_triangle(j, i + 1, j + 1);
                }
            }
        }
        mesh
    }

    fn mesh(&self, texture: TextureId, opacity: f32) -> Mesh {
        let mut mesh = Mesh::with_texture(texture);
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
            let inspector = 1. - side * (1. - ramp(right / 55.));
            // The status and search controls move with localization and window width.
            // Give the entire caption a consistent scrim, including the refresh button.
            let caption = 0.14;
            for y in 0..=ROWS {
                let top = size.y * y as f32 / ROWS as f32;
                let pos = self.area.min + vec2(left, top);
                let header = caption + (1. - caption) * ramp((top - 26.) / 79.);
                let foot = ramp((size.y - top) / 46.);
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
        mesh
    }
}

// Streaming changes texture pixels while the projection stays still.
// Keep a single settled mesh for each layer.
type CachedMesh = (View, TextureId, f32, Arc<Mesh>);
#[derive(Default)]
pub(super) struct MeshCache {
    sharp: Option<CachedMesh>,
    soft: Option<(Rect, CachedMesh)>,
}

impl MeshCache {
    pub(super) fn clear(&mut self) {
        *self = Self::default();
    }

    pub(super) fn diffuse(&mut self, view: &View, window: Rect, texture: TextureId, opacity: f32) -> egui::Shape {
        if let Some((bounds, (old, tex, alpha, mesh))) = &self.soft
            && *bounds == window && old == view && *tex == texture && *alpha == opacity
        {
            return egui::Shape::Mesh(mesh.clone());
        }
        let mesh = Arc::new(view.diffuse(window, texture, opacity));
        self.soft = Some((window, (*view, texture, opacity, mesh.clone())));
        egui::Shape::Mesh(mesh)
    }

    fn mesh(&mut self, view: &View, texture: TextureId, opacity: f32) -> Arc<Mesh> {
        if let Some((old_view, old_texture, old_opacity, mesh)) = &self.sharp
            && old_view == view && *old_texture == texture && *old_opacity == opacity
        {
            return mesh.clone();
        }
        let mesh = Arc::new(view.mesh(texture, opacity));
        self.sharp = Some((*view, texture, opacity, mesh.clone()));
        mesh
    }

    pub(super) fn shape(&mut self, view: &View, texture: TextureId, opacity: f32) -> egui::Shape {
        egui::Shape::Mesh(self.mesh(view, texture, opacity))
    }
}

impl View {
    pub(super) fn shape(&self, texture: TextureId, opacity: f32) -> egui::Shape {
        self.mesh(texture, opacity).into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn diffuse_projection_preserves_the_seam_and_stays_still_during_reveal() {
        for width in [0., 224., 400.] {
            let window = Rect::from_min_size(pos2(0., 0.), vec2(1380., 880.));
            let body = Rect::from_min_max(pos2(110., 50.), pos2(1380. - width, 880.));
            let view = View::new(window, body, 430., 430.);
            let partial = View::new(window, body, 230., 430.);
            let id = TextureId::Managed(7);
            let mesh = view.diffuse(window, id, 1.);
            assert!(mesh.is_valid());
            assert_eq!(mesh.calc_bounds(), window);
            assert_eq!(mesh, partial.diffuse(window, id, 1.));
            for v in &mesh.vertices {
                let original = view.uv(v.pos);
                if v.pos.x <= body.right() {
                    assert_eq!(v.uv, original);
                } else {
                    assert!(v.uv.x < view.uv(body.max).x);
                    assert_eq!(v.uv.y, original.y);
                }
            }
            assert!(view.diffuse(window, id, 0.).vertices.iter().all(|v| v.color.a() == 0));
        }
    }

    #[test]
    fn backdrop_mesh_reuses_geometry_but_rebuilds_on_view_texture_or_opacity_change() {
        let window = Rect::from_min_size(pos2(0., 0.), vec2(1380., 880.));
        let body = Rect::from_min_max(pos2(122., 50.), pos2(1156., 880.));
        let view = View::new(window, body, 393., 393.);
        let moved = View::new(window, body, 390., 393.);
        let mut cache = MeshCache::default();
        let texture = egui::TextureId::Managed(3);
        let a = cache.mesh(&view, texture, 1.);
        assert_eq!(*a, view.mesh(texture, 1.));
        assert!(std::sync::Arc::ptr_eq(&a, &cache.mesh(&view, texture, 1.)));
        let b = cache.mesh(&moved, texture, 1.);
        assert!(!std::sync::Arc::ptr_eq(&a, &b));
        assert_eq!(*b, moved.mesh(texture, 1.));
        let c = cache.mesh(&moved, texture, 0.9);
        assert!(!std::sync::Arc::ptr_eq(&b, &c));
        assert_eq!(*c, moved.mesh(texture, 0.9));
        let new_texture = egui::TextureId::Managed(4);
        let d = cache.mesh(&moved, new_texture, 0.9);
        assert!(!std::sync::Arc::ptr_eq(&c, &d));
        assert_eq!(*d, moved.mesh(new_texture, 0.9));
        cache.clear();
        assert!(!std::sync::Arc::ptr_eq(&d, &cache.mesh(&moved, new_texture, 0.9)));
    }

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
