//! Rasterize egui's actual font and solid-color meshes in the isolated UI test.
//! No display or swap chain is opened. External image textures are intentionally skipped.
use super::*;

pub(super) fn capture(ctx: &egui::Context, out: &egui::FullOutput, name: &str) {
    let Ok(root) = std::env::var("A75_LANGUAGE_QA") else {
        return;
    };
    let atlas = ctx.fonts(|f| f.image());
    let [w, h] = [
        ctx.content_rect().width() as u32,
        ctx.content_rect().height().min(1040.) as u32,
    ];
    let mut image = image::RgbImage::new(w, h);
    for item in ctx.tessellate(out.shapes.clone(), out.pixels_per_point) {
        let egui::epaint::Primitive::Mesh(mesh) = item.primitive else {
            continue;
        };
        if mesh.texture_id != egui::TextureId::default() {
            continue;
        }
        for tri in mesh.indices.chunks_exact(3) {
            let a = &mesh.vertices[tri[0] as usize];
            let b = &mesh.vertices[tri[1] as usize];
            let c = &mesh.vertices[tri[2] as usize];
            let rect = egui::Rect::from_points(&[a.pos, b.pos, c.pos]).intersect(item.clip_rect);
            let ab = b.pos - a.pos;
            let ac = c.pos - a.pos;
            let cross = |a: egui::Vec2, b: egui::Vec2| a.x * b.y - a.y * b.x;
            let area = cross(ab, ac);
            if area.abs() < 1e-5 {
                continue;
            }
            for y in rect.top() as u32..(rect.bottom().ceil() as u32).min(h) {
                for x in rect.left() as u32..(rect.right().ceil() as u32).min(w) {
                    let ap = egui::pos2(x as f32 + 0.5, y as f32 + 0.5) - a.pos;
                    let b1 = cross(ap, ac) / area;
                    let c1 = cross(ab, ap) / area;
                    let a1 = 1. - b1 - c1;
                    if a1.min(b1).min(c1) < -0.0001 {
                        continue;
                    }
                    let uv = a.uv.to_vec2() * a1 + b.uv.to_vec2() * b1 + c.uv.to_vec2() * c1;
                    let u = (uv.x * atlas.width() as f32) as usize;
                    let v = (uv.y * atlas.height() as f32) as usize;
                    let mask = atlas[(u.min(atlas.width() - 1), v.min(atlas.height() - 1))].a()
                        as f32
                        / 255.;
                    let color = |i: usize| {
                        mask * (a.color[i] as f32 * a1
                            + b.color[i] as f32 * b1
                            + c.color[i] as f32 * c1)
                    };
                    let dest = image.get_pixel_mut(x, y);
                    for j in 0..3 {
                        dest[j] = (color(j) + (1. - color(3) / 255.) * dest[j] as f32) as u8;
                    }
                }
            }
        }
    }
    image
        .save(Path::new(&root).join(format!("{name}.png")))
        .unwrap();
}
