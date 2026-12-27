//! Wallpaper tiles keep their 8:3 sharp frame. Only the last few points blend
//! into the caption, using the same small, prefiltered cover as the backdrop.
use crate::{frost, gallery_previews::Preview, ui_chrome, ui_style};
use eframe::egui::{self, Color32, FontId, Rect, Stroke, pos2, vec2};
use std::{cell::RefCell, sync::Arc, time::Duration};

pub const TAIL: f32 = 23.;
const RADIUS: u8 = 16;
pub const TOP: egui::CornerRadius = egui::CornerRadius { nw: RADIUS, ne: RADIUS, sw: 0, se: 0 };
const VEIL: f32 = 51.;
const BUTTON: f32 = 32.;
const RIGHT: f32 = 8.;

pub fn bounds(image: Rect) -> Rect {
    image.with_max_y(image.bottom() + TAIL)
}

pub fn caption(image: Rect) -> Rect {
    bounds(image).with_min_y(bounds(image).bottom() - 36.)
}

fn action_center(image: Rect, index: f32) -> egui::Pos2 {
    caption(image).right_center() - vec2(RIGHT + BUTTON * (0.5 + index), 0.)
}

pub fn more(ui: &mut egui::Ui, image: Rect, id: &str) -> egui::Response {
    let center = action_center(image, 0.);
    let response = ui.interact(Rect::from_center_size(center, egui::Vec2::splat(BUTTON)),
        ui.id().with(("tile-menu", id)), egui::Sense::click());
    response.widget_info(|| egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), "更多操作"));
    response.on_hover_cursor(egui::CursorIcon::PointingHand)
}

pub fn backing(ui: &egui::Ui, image: Rect) {
    let card = bounds(image);
    let shadow = egui::epaint::Shadow {
        offset: [0, 6], blur: 12, spread: 0,
        color: Color32::from_rgba_unmultiplied(6, 9, 18, 131),
    };
    ui.painter().add(shadow.as_shape(card.shrink(7.), RADIUS - 7));
    ui.painter().rect_filled(card, RADIUS, Color32::from_rgb(25, 27, 40));
}

// The cover and its diffusion field are immutable. Keep one mesh on that
// same cache entry, so scrolling it out or replacing the artwork frees both.
// Live frames behind the panel do not change the cover's reflected colors.
#[derive(Default)]
pub(crate) struct VeilCache {
    veil: RefCell<Option<(Rect, Color32, Arc<egui::Mesh>)>>,
    edge: RefCell<Option<(Rect, Arc<egui::Mesh>, Arc<egui::Mesh>)>>,
}

impl VeilCache {
    fn mesh(&self, card: Rect, floor: Color32, fog: &egui::ColorImage) -> Arc<egui::Mesh> {
        let mut cache = self.veil.borrow_mut();
        if let Some((bounds, color, mesh)) = cache.as_mut()
            && *color == floor
        {
            if *bounds != card {
                // Absolute positions avoid cumulative drift on long scrolls.
                position_veil(Arc::make_mut(mesh), card);
                *bounds = card;
            }
            return mesh.clone();
        }
        let mesh = Arc::new(veil_mesh(card, floor, Some(fog)));
        *cache = Some((card, floor, mesh.clone()));
        mesh
    }

    fn edges(&self, image: Rect, texture: egui::TextureId) -> (Arc<egui::Mesh>, Arc<egui::Mesh>) {
        let mut cache = self.edge.borrow_mut();
        if let Some((rect, lens, light)) = cache.as_mut()
            && rect.size() == image.size() && lens.texture_id == texture
        {
            if *rect != image {
                let delta = image.min - rect.min;
                Arc::make_mut(lens).translate(delta);
                Arc::make_mut(light).translate(delta);
                *rect = image;
            }
            return (lens.clone(), light.clone());
        }
        let (lens, light) = edge_meshes(image, texture);
        let pair = (Arc::new(lens), Arc::new(light));
        *cache = Some((image, pair.0.clone(), pair.1.clone()));
        pair
    }
}

// Refraction only needs the existing cover sampler and a narrow strip along
// its contour. The highlight also wraps the caption, which has its own blur.
fn edge_meshes(image: Rect, texture: egui::TextureId) -> (egui::Mesh, egui::Mesh) {
    let card = bounds(image);
    let mut lens = egui::Mesh::with_texture(texture);
    let mut light = egui::Mesh::default();
    let r = f32::from(RADIUS);
    let inner = card.shrink(r);
    let centers = [inner.left_top(), inner.right_top(), inner.right_bottom(), inner.left_bottom()];
    let mut strip = |center: egui::Pos2, normal: egui::Vec2| {
        let outer = center + normal * (r - 0.75);
        let uv = (outer - card.min) / card.size();
        let top = (-normal.y).max(0.);
        let foot = normal.y.max(0.);
        let left = (-normal.x).max(0.);
        let right = normal.x.max(0.);
        let spot = |x: f32| (1. - x.abs()).max(0.).powi(2);
        let reflection = top * (0.105 + 0.19 * spot((uv.x - 0.14) / 0.39))
            + foot * (0.055 + 0.16 * spot((uv.x - 0.90) / 0.34))
            + left * (0.04 + 0.15 * spot((uv.y - 0.22) / 0.5))
            + right * (0.03 + 0.14 * spot((uv.y - 0.80) / 0.56));
        let fade = ((image.bottom() - outer.y) / 22.).clamp(0., 1.);
        for (depth, refract, shine) in [(0., 0.63, 1.), (1.6, 0.33, 0.33), (5.6, 0., 0.)] {
            let pos = outer - normal * depth;
            let tex = (pos - image.center()) / (image.size() * vec2(1.04, 1.10)) + vec2(0.5, 0.5);
            lens.vertices.push(egui::epaint::Vertex {
                pos, uv: pos2(tex.x, tex.y.clamp(0., 1.)),
                color: Color32::WHITE.gamma_multiply(refract * fade),
            });
            light.colored_vertex(pos, Color32::from_rgb(227, 237, 255).gamma_multiply(shine * reflection));
        }
    };
    for (i, &center) in centers.iter().enumerate() {
        let start = (i as f32 - 2.) * std::f32::consts::FRAC_PI_2;
        for k in 0..=8 {
            strip(center, egui::Vec2::angled(start + std::f32::consts::FRAC_PI_2 * k as f32 / 8.));
        }
        let normal = egui::Vec2::angled(start + std::f32::consts::FRAC_PI_2);
        let end = centers[(i + 1) % 4];
        for k in 1..12 {
            strip(center.lerp(end, k as f32 / 12.), normal);
        }
    }
    let count = light.vertices.len() as u32;
    for i in (0..count).step_by(3) {
        let j = (i + 3) % count;
        for k in 0..2 {
            let (a, b) = (i+k, j+k);
            light.add_triangle(a, b, a+1);
            light.add_triangle(a+1, b, b+1);
            if lens.vertices[a as usize].color.a() > 0 || lens.vertices[b as usize].color.a() > 0 {
                lens.add_triangle(a, b, a+1);
                lens.add_triangle(a+1, b, b+1);
            }
        }
    }
    (lens, light)
}

// Distance from the top of the veil, mask opacity, glass density.
const ROWS: [(f32, f32, f32); 14] = [(0.,0.,0.),(4.6,0.05,0.10),(10.2,0.28,0.23),(16.3,0.67,0.36),
     (22.4,0.94,0.44),(26.5,1.,0.50),(31.,1.,0.56),(35.,1.,0.60),
     (39.,1.,0.64),(43.,1.,0.68),(46.,1.,0.71),(48.,1.,0.73),
     (49.5,1.,0.75),(50.5,1.,0.76)];
const COLS: usize = 24;

// Follow the reference mask independently of the tint. The blur reaches full
// opacity before the image ends, so no seam appears at fractional DPI.
fn position_veil(mesh: &mut egui::Mesh, card: Rect) {
    for ((y, _, _), vertices) in ROWS.into_iter().zip(mesh.vertices.chunks_exact_mut(COLS + 1)) {
        let r = f32::from(RADIUS);
        let dy = (r + y - VEIL).max(0.);
        let inset = r - (r*r - dy*dy).sqrt() + 0.45;
        for (col, vertex) in vertices.iter_mut().enumerate() {
            let u = col as f32 / COLS as f32;
            vertex.pos = pos2(card.left() + inset + u*(card.width()-2.*inset), card.bottom()-VEIL+y);
        }
    }
}

fn veil_mesh(card: Rect, floor: Color32, fog: Option<&egui::ColorImage>) -> egui::Mesh {
    let mut mesh = egui::Mesh::default();
    mesh.vertices.reserve(ROWS.len() * (COLS + 1));
    mesh.indices.reserve((ROWS.len() - 1) * COLS * 6);
    for (row, &(y, alpha, density)) in ROWS.iter().enumerate() {
        for col in 0..=COLS {
            let u = col as f32 / COLS as f32;
            let light = fog.map_or(floor, |fog| {
                let x = (u * (fog.width() - 1) as f32).round() as usize;
                // The sample behind the footer continues into the middle of
                // the cover instead of stretching its last scanline.
                let v = 0.82 - 0.24 * (y / VEIL);
                let cy = (v * (fog.height() - 1) as f32).round() as usize;
                // The shared 48 x 18 field is softened for the entire window.
                // Broaden its footprint for a thumbnail, once per cache fill.
                let mut rgb = [0u32; 3];
                for (dy, wy) in [(-3, 1), (0, 2), (3, 1)] {
                    for (dx, wx) in [(-4, 1), (-2, 2), (0, 3), (2, 2), (4, 1)] {
                        let px = x.saturating_add_signed(dx).min(fog.width() - 1);
                        let py = cy.saturating_add_signed(dy).min(fog.height() - 1);
                        let pixel = fog[(px, py)];
                        for (sum, c) in rgb.iter_mut().zip([pixel.r(), pixel.g(), pixel.b()]) {
                            *sum += u32::from(c) * wy * wx;
                        }
                    }
                }
                let [r,g,b] = rgb.map(|sum| ((sum + 24) / 48) as u8);
                Color32::from_rgb(r,g,b)
            });
            let glass = ui_style::mix(light, floor, density);
            let sheen = 0.019 + (0.54 - u).abs() * if u < 0.54 { 0.11 } else { 0.061 };
            let color = ui_style::mix(glass, Color32::from_rgb(235,241,255), sheen);
            mesh.colored_vertex(egui::Pos2::ZERO, color.gamma_multiply(alpha));
            if row > 0 && col > 0 {
                let b = (row * (COLS + 1) + col) as u32;
                let a = b - COLS as u32 - 2;
                mesh.add_triangle(a, a+1, b);
                mesh.add_triangle(a, b, b-1);
            }
        }
    }
    position_veil(&mut mesh, card);
    mesh
}

fn veil(ui: &egui::Ui, image: Rect, preview: Option<&Preview>) {
    let card = bounds(image);
    if !ui.is_rect_visible(card.with_min_y(card.bottom() - VEIL)) {
        return;
    }
    let base = Color32::from_rgb(12, 16, 32);
    let floor = frost::light(ui.ctx()).map_or(base, |(tone, amount)| {
        ui_style::mix(base, tone, 0.06 * amount)
    });
    let mesh = match preview {
        Some(p) => p.veil.mesh(card, floor, &p.diffusion),
        None => Arc::new(veil_mesh(card, floor, None)),
    };
    ui.painter().add(egui::Shape::Mesh(mesh));
}

// Never turn an off-screen, paused or unfocused tile into a repaint loop.
fn animation_time(ui: &egui::Ui, rect: Rect, interval_ms: u64) -> Option<f32> {
    if !ui.is_rect_visible(rect) || ui_style::motion_duration(ui.ctx(), 1.) == 0. {
        return None;
    }
    let time = ui.input(|i| {
        (i.focused && i.viewport().minimized != Some(true)).then_some(i.time)
    })?;
    ui.ctx().request_repaint_after(Duration::from_millis(interval_ms));
    Some(time as f32)
}

pub fn loading_ring(ui: &egui::Ui, image: Rect, elapsed: f32, waiting: bool) {
    let center = image.right_top() + vec2(-21., 21.);
    let area = Rect::from_center_size(center, vec2(26., 26.));
    if !ui.is_rect_visible(area) { return; }
    let p = ui.painter();
    p.circle_filled(center, 12., Color32::from_rgba_unmultiplied(13, 16, 30, 186));
    p.circle_stroke(center, 11.7, Stroke::new(0.8_f32, Color32::from_white_alpha(57)));
    p.circle_stroke(center, 6.5, Stroke::new(1.6_f32, Color32::from_white_alpha(54)));
    let t = if waiting { None } else { animation_time(ui, area, 30) };
    let a = t.map_or(-1.6, |now| if elapsed > 0. { elapsed * 6.9 } else { now * 6.9 });
    let sweep = 4.26 + t.map_or(0., |now| 0.85 * (now * 4.2).sin());
    let points = (0..=24).map(|i| {
        center + egui::Vec2::angled(a + sweep * i as f32 / 24.) * 6.5
    }).collect();
    p.add(egui::Shape::line(points, Stroke::new(1.8_f32, Color32::WHITE)));
}

fn equalizer(ui: &egui::Ui, center: egui::Pos2, ink: Color32, paused: bool) {
    let rect = Rect::from_center_size(center, vec2(14., 16.));
    if !ui.is_rect_visible(rect) { return; }
    let time = if paused { None } else { animation_time(ui, rect, 55) };
    for (i, rest) in [4., 9., 13., 7., 4.].into_iter().enumerate() {
        let height = time.map_or(rest, |t| {
            let phase = i as f32 * 1.37;
            let wave = ((t * 5.2 - phase).sin() + 0.46 * (t * 8.6 + phase).sin()) / 1.46;
            3. + (rest - 1.) * (0.62 + wave * 0.36)
        });
        let mid = center + vec2((i as f32 - 2.) * 2.8, 0.);
        let dy = vec2(0., (height - 1.4) * 0.5);
        ui.painter().line_segment([mid - dy, mid + dy], Stroke::new(1.45_f32, ink));
    }
}

pub struct Caption<'a> {
    pub name: &'a str,
    pub id: &'a str,
    pub liked: bool,
    pub selected: bool,
    pub focused: bool,
    pub playing: bool,
    pub paused: bool,
    pub live_frame: bool,
}

impl Caption<'_> {
    pub fn show(&self, ui: &mut egui::Ui, image: Rect, preview: Option<&Preview>, more: &egui::Response) -> bool {
        let edges = preview.filter(|_| ui.is_rect_visible(bounds(image)))
            .map(|v| v.veil.edges(image, v.image.id()));
        // The active tile can be a custom live frame. Never leak the
        // default thumbnail back into that frame, even at the very edge.
        if !self.live_frame && let Some((lens, _)) = &edges {
            ui.painter().add(egui::Shape::Mesh(lens.clone()));
        }
        veil(ui, image, preview);
        let card = bounds(image);
        let p = ui.painter();
        let inside = egui::StrokeKind::Inside;
        let edge = if ui.visuals().dark_mode { Color32::from_white_alpha(28) } else { Color32::from_black_alpha(76) };
        p.rect_stroke(card, RADIUS, Stroke::new(1_f32, edge), inside);
        if let Some((_, light)) = edges {
            p.add(egui::Shape::Mesh(light));
        }
        if self.selected || self.focused {
            let color = frost::accent(ui).gamma_multiply(if self.focused { 1. } else { 0.87 });
            p.rect_stroke(card.expand(2.), RADIUS + 2,
                Stroke::new(2_f32, ui.visuals().panel_fill.gamma_multiply(0.84)), inside);
            p.rect_stroke(card.expand(3.), RADIUS + 3, Stroke::new(1_f32,color), inside);
        }

        let mut origin = caption(image).left_center() + vec2(16., 0.);
        let heart = action_center(image, 1.);
        let color = if self.playing {
            // Captions always sit on the dark glass, also in light mode.
            let tint = frost::accent(ui);
            let ink = if ui.visuals().dark_mode { tint } else {
                ui_style::mix(Color32::WHITE, tint, 0.36)
            };
            equalizer(ui, origin + vec2(6., 0.), ink, self.paused);
            origin.x += 20.;
            ink
        } else {
            Color32::from_rgba_unmultiplied(243, 245, 255, 237)
        };
        let mut title = egui::text::LayoutJob::simple_singleline(
            self.name.to_owned(),FontId::proportional(13.),color,
        );
        title.sections[0].format.extra_letter_spacing = 0.195;
        title.wrap = egui::text::TextWrapping::truncate_at_width((heart.x - 24. - origin.x).max(1.));
        let title = p.layout_job(title);
        origin.y -= title.mesh_bounds.center().y;
        p.galley(origin,title,color);
        let hovered = more.hovered() || more.has_focus();
        if hovered { p.rect_filled(more.rect,8,Color32::from_white_alpha(20)); }
        for dx in [-4.7,0.,4.7] {
            p.circle_filled(more.rect.center()+vec2(dx,0.),1.02, Color32::from_white_alpha(if hovered {255} else {211}));
        }
        !self.id.is_empty() && ui_chrome::favorite_button(ui,heart,self.id,self.liked,0.87)
    }
}

#[cfg(test)]
mod veil_tests {
    use super::*;

    #[test]
    fn lens_stays_at_the_rim_and_follows_the_tile_when_scrolling() {
        let cache = VeilCache::default();
        let tex = egui::TextureId::Managed(87);
        let image = Rect::from_min_size(pos2(12.5, 40.75), vec2(278., 104.25));
        let (lens, shine) = cache.edges(image, tex);
        assert_eq!(lens.texture_id, tex);
        assert!(Arc::ptr_eq(&lens, &cache.edges(image, tex).0));
        assert!(lens.is_valid() && shine.is_valid());
        for v in &lens.vertices {
            assert!(bounds(image).contains(v.pos));
            assert!(!bounds(image).shrink(12.).contains(v.pos));
            if v.color.a() != 0 {
                assert!(image.contains(v.pos) && Rect::from_min_max(pos2(0.,0.), pos2(1.,1.)).contains(v.uv));
            }
        }
        let delta = vec2(3.5, -29.25);
        let moved = cache.edges(image.translate(delta), tex);
        for (before, after) in lens.vertices.iter().zip(moved.0.vertices.iter()) {
            assert_eq!(before.pos + delta, after.pos);
            assert_eq!(before.uv, after.uv);
        }
    }

    #[test]
    fn playing_bars_move_only_while_visible_enabled_and_unpaused() {
        let ctx = egui::Context::default();
        let draw = |time, paused, motion, focused| {
            ctx.style_mut(|s| s.animation_time = if motion { 0.2 } else { 0. });
            let output = ctx.run(egui::RawInput {
                time: Some(time), focused, ..Default::default()
            }, |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    equalizer(ui, pos2(60., 40.), Color32::RED, paused);
                    assert_eq!(animation_time(ui, Rect::from_min_size(pos2(-250.,-270.), vec2(14.,16.)), 50), None);
                });
            });
            output.shapes.iter().filter_map(|s| match &s.shape {
                egui::Shape::LineSegment {points, stroke} if stroke.color == Color32::RED => Some(*points),
                _ => None,
            }).collect::<Vec<_>>()
        };
        let moving = draw(0.1,false,true,true);
        assert_eq!(moving.len(), 5);
        assert_ne!(moving, draw(0.35,false,true,true));
        let rest = draw(0.5,true,true,true);
        assert_eq!(rest, draw(0.7,false,false,true));
        assert_eq!(rest, draw(0.9,false,true,false));
    }

    #[test]
    fn reuse_tracks_tint_and_fractional_layout_without_mutating_submitted_shapes() {
        let fog = egui::ColorImage::filled([48, 18], Color32::BLUE);
        let card = Rect::from_min_size(pos2(1.25, 5.5), vec2(311.75, 140.5));
        let cache = VeilCache::default();
        let first = cache.mesh(card, Color32::RED, &fog);
        assert!(Arc::ptr_eq(&first, &cache.mesh(card, Color32::RED, &fog)));
        let moved = card.translate(vec2(0.125, -42.75)).expand(0.375);
        let next = cache.mesh(moved, Color32::RED, &fog);
        assert_eq!(*next, veil_mesh(moved, Color32::RED, Some(&fog)));
        assert_eq!(*first, veil_mesh(card, Color32::RED, Some(&fog)));
        let tinted = cache.mesh(moved, Color32::GREEN, &fog);
        assert_ne!(next.vertices, tinted.vertices);
        assert_eq!(*tinted, veil_mesh(moved, Color32::GREEN, Some(&fog)));
        assert_eq!(Arc::strong_count(&tinted), 2);
        drop(cache);
        assert_eq!(Arc::strong_count(&tinted), 1);
    }
}
