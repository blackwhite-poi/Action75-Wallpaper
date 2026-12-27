//! The sharp preview and the light under the glass share one source.
//! Sample CPU pixels before upload. No screen capture, GPU readback, extra
//! stream, or animation timer is needed.
use eframe::egui::{self, Color32, ColorImage, TextureHandle, TextureId, TextureOptions};
use std::sync::Arc;

const W: usize = 48;
const H: usize = 18;

// Bound the work even for oversized user covers. Average in premultiplied
// space so transparent artwork cannot add black fringes or hidden RGB.
fn grid(frame: &ColorImage) -> image::RgbaImage {
    let [w, h] = frame.size;
    let mut result = image::RgbaImage::new(W as u32, H as u32);
    if w == 0 || h == 0 {
        return result;
    }
    // The four columns repeat vertically, and each source row repeats horizontally.
    let columns: [[usize; 4]; W] = std::array::from_fn(|x| {
        [1, 3, 5, 7].map(|i| (8 * x + i) * w / (8 * W))
    });
    for (y, row) in result.rows_mut().enumerate() {
        let rows = [1, 3, 5, 7].map(|j| (8 * y + j) * h / (8 * H) * w);
        for (pixel, xs) in row.zip(&columns) {
            // Parallel 16-bit channel sums, maximum 16 × 255 + 8 = 4088.
            const MASK: u32 = 0x00ff00ff;
            let (mut rb, mut ga) = (0x00080008u32, 0x00080008u32);
            for start in rows {
                for &x in xs {
                    let rgba = u32::from_le_bytes(frame.pixels[start + x].to_array());
                    rb += rgba & MASK;
                    ga += (rgba >> 8) & MASK;
                }
            }
            let color = ((rb >> 4) & MASK) | (((ga >> 4) & MASK) << 8);
            *pixel = image::Rgba(color.to_le_bytes());
        }
    }
    result
}

fn soften(grid: &image::RgbaImage) -> ColorImage {
    // Sigma ~29 points for a 1150-point preview, independent of DPI.
    let blurred = image::imageops::blur(grid, 1.20);
    ColorImage::from_rgba_premultiplied([W, H], blurred.as_raw())
}

pub(crate) fn sample(frame: &ColorImage) -> ColorImage {
    soften(&grid(frame))
}

// The input to the luminance clamp is always opaque. Use egui's own
// conversion once per possible channel value, without approximating it.
fn linear_rgb(tint: Color32) -> egui::Rgba {
    static LINEAR: std::sync::OnceLock<[f32; 256]> = std::sync::OnceLock::new();
    let values = LINEAR.get_or_init(|| {
        std::array::from_fn(|v| egui::Rgba::from(Color32::from_gray(v as u8)).r())
    });
    egui::Rgba::from_rgb(
        values[tint.r() as usize],
        values[tint.g() as usize],
        values[tint.b() as usize],
    )
}

// Compress highlights on graphite and lift shadows on paper. Only the
// reflected light changes with animation, never the text or theme tokens.
fn tint(color: Color32, dark: bool) -> Color32 {
    let [r, g, b, a] = color.to_srgba_unmultiplied();
    let y = 0.2126 * r as f32 + 0.7152 * g as f32 + 0.0722 * b as f32;
    let (level, transmission) = if dark {
        // Near-black parts should leave room for the broader ambient wash.
        (8. + 148. * y / (y + 74.), 0.18 + 0.82 * (y / 42.).min(1.))
    } else {
        (129. + 0.49 * y, 1.)
    };
    let chroma = if dark { 1.68 } else { 1.34 };
    let channel = |c: u8| (level + chroma * (c as f32 - y)).round() as u8;
    // A saturated flare can exceed the luminance of a neutral highlight
    // after boosting chroma. Bound its energy without clipping one channel.
    let tint = Color32::from_rgb(channel(r), channel(g), channel(b));
    let rgb = linear_rgb(tint);
    let luma = 0.2126 * rgb.r() + 0.7152 * rgb.g() + 0.0722 * rgb.b();
    let tint = if (dark && luma > 0.16) || (!dark && luma < 0.33) {
        let (limit, end) = if dark { (0.16, 0.) } else { (0.33, 1.) };
        let t = (limit - luma) / (end - luma);
        let adjust = |v| egui::lerp(v..=end, t);
        egui::Rgba::from_rgb(adjust(rgb.r()), adjust(rgb.g()), adjust(rgb.b())).into()
    } else {
        tint
    };
    tint.gamma_multiply(f32::from(a) * transmission / 255.)
}

#[derive(Default)]
pub(super) struct Layer {
    cover: Option<Arc<ColorImage>>,
    live: Option<(image::RgbaImage, ColorImage)>,
    texture: Option<TextureHandle>,
    // Invalidated only on new pixels, a theme change or the cover handoff.
    rendered: Option<(bool, u8)>,
}

impl Layer {
    pub(super) fn set_cover(&mut self, cover: Arc<ColorImage>) {
        self.cover = Some(cover);
        self.rendered = None;
    }

    pub(super) fn frame(&mut self, frame: &ColorImage) {
        let pixels = grid(frame);
        if self.live.as_ref().is_some_and(|(old, _)| *old == pixels) {
            return;
        }
        let field = soften(&pixels);
        if let Some((old, blurred)) = &mut self.live
            && blurred.as_raw() == field.as_raw()
        {
            // A subpixel change can disappear after the blur rounds to u8.
            *old = pixels;
            return;
        }
        self.live = Some((pixels, field));
        self.rendered = None;
    }

    pub(super) fn clear_live(&mut self) {
        if self.live.take().is_some() {
            self.rendered = None;
        }
    }

    pub(super) fn release(&mut self) {
        self.clear_live();
        self.texture = None;
        self.rendered = None;
    }

    pub(super) fn texture(&mut self, ui: &egui::Ui, blend: f32) -> Option<TextureId> {
        let live = self.live.as_ref().map(|(_, image)| image);
        let cover = self.cover.as_deref();
        let source = live.or(cover)?;
        let dark = ui.visuals().dark_mode;
        let mix = if live.is_some() && cover.is_some() {
            (blend * 255.).round() as u8
        } else {
            255
        };
        if self.rendered != Some((dark, mix)) {
            let mut field = source.clone();
            for (i, pixel) in field.pixels.iter_mut().enumerate() {
                if mix < 255
                    && let Some(old) = cover
                {
                    *pixel = old.pixels[i].lerp_to_gamma(*pixel, f32::from(mix) / 255.);
                }
                *pixel = tint(*pixel, dark);
            }
            let options = TextureOptions::LINEAR_MIRRORED_REPEAT;
            if let Some(texture) = &mut self.texture {
                texture.set_partial([0, 0], field, options);
            } else {
                self.texture = Some(ui.ctx().load_texture("preview-diffusion", field, options));
            }
            self.rendered = Some((dark, mix));
        }
        self.texture.as_ref().map(TextureHandle::id)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn packed_grid_matches_independent_channels_and_opaque_gamma_is_exact() {
        for v in 0..=255 {
            let color = Color32::from_rgb(v, 255 - v, v.rotate_left(3));
            assert_eq!(linear_rgb(color).to_array(), egui::Rgba::from(color).to_array());
        }
        for [w, h] in [[1, 1], [53, 23], [480, 180], [768, 288]] {
            let pixels = (0..w*h).map(|i| {
                Color32::from_rgba_unmultiplied(
                    (31*i) as u8, (i/5) as u8, (i*17/37) as u8, (13*i) as u8,
                )
            }).collect();
            let frame = ColorImage::new([w, h], pixels);
            let actual = grid(&frame);
            for (x, y, pixel) in actual.enumerate_pixels() {
                let mut sum = [8_u16; 4];
                for j in [1, 3, 5, 7] {
                    for i in [1, 3, 5, 7] {
                        let col = (8 * x as usize + i) * w / (8 * W);
                        let row = (8 * y as usize + j) * h / (8 * H);
                        for (total, v) in sum.iter_mut().zip(frame[(col, row)].to_array()) {
                            *total += u16::from(v);
                        }
                    }
                }
                assert_eq!(pixel.0, sum.map(|v| (v / 16) as u8));
            }
        }
    }

    #[test]
    fn flashing_primaries_cannot_blow_out_the_glass() {
        for r in (0..=255).step_by(17) {
            for g in (0..=255).step_by(17) {
                for b in (0..=255).step_by(17) {
                    let c = Color32::from_rgb(r, g, b);
                    assert!(crate::ui_style::luminance(tint(c, true)) <= 0.164);
                    assert!(crate::ui_style::luminance(tint(c, false)) >= 0.326);
                }
            }
        }
    }

    #[test]
    fn light_tracks_the_source_but_loses_fine_detail() {
        let mut image = ColorImage::filled([W * 4, H * 4], Color32::BLACK);
        for y in 0..H * 4 {
            for x in 0..W * 4 {
                image[(x, y)] = match (x < W * 2, (x + y) % 2) {
                    (true, 0) => Color32::RED,
                    (false, 0) => Color32::BLUE,
                    _ => Color32::BLACK,
                };
            }
        }
        let a = sample(&image);
        image.pixels.reverse();
        let b = sample(&image);
        assert_eq!(a.size, [W, H]);
        for y in 0..H {
            assert!(a[(3, y)].r() > 120 && a[(3, y)].b() == 0);
            assert!(b[(3, y)].b() > 120 && b[(3, y)].r() == 0);
            let seam = a[(W / 2, y)];
            assert!(seam.r() > 25 && seam.b() > 25);
        }
    }

    #[test]
    fn empty_and_transparent_frames_add_no_light_even_in_paper_mode() {
        for size in [[0, 0], [1, 1], [53, 18], [768, 288]] {
            let image = sample(&ColorImage::filled(size, Color32::TRANSPARENT));
            for dark in [false, true] {
                assert!(
                    image
                        .pixels
                        .iter()
                        .all(|c| tint(*c, dark) == Color32::TRANSPARENT)
                );
            }
        }
    }

    #[test]
    fn cover_live_fallback_and_collapse_do_not_reuse_old_light() {
        let ctx = egui::Context::default();
        let mut layer = Layer::default();
        let cover = Arc::new(sample(&ColorImage::filled([80, 30], Color32::RED)));
        let frame = ColorImage::filled([768, 288], Color32::BLUE);
        let _ = ctx.run(Default::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                assert!(layer.texture(ui, 1.).is_none());
                layer.set_cover(cover.clone());
                let tex = layer.texture(ui, 1.).unwrap();
                let uploaded = || {
                    ctx.tex_manager()
                        .write()
                        .take_delta()
                        .set
                        .into_iter()
                        .find(|(id, _)| *id == tex)
                        .map(|(_, delta)| {
                            let egui::ImageData::Color(im) = delta.image;
                            im[(0, 0)]
                        })
                };
                let red = uploaded().unwrap();
                assert!(red.r() > red.b());
                layer.frame(&frame);
                assert_eq!(layer.texture(ui, 0.), Some(tex));
                assert_eq!(uploaded(), Some(red));
                layer.texture(ui, 1.);
                let blue = uploaded().unwrap();
                assert!(blue.b() > blue.r());
                layer.frame(&frame);
                assert_eq!(layer.texture(ui, 1.), Some(tex));
                assert_eq!(uploaded(), None);
                layer.clear_live();
                layer.texture(ui, 1.);
                assert_eq!(uploaded(), Some(red));
                layer.release();
                assert!(layer.texture.is_none() && layer.live.is_none());
            });
        });
    }
}
