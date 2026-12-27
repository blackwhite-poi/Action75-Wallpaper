//! The stream already delivers its newest pending frame. Preserve every
//! visible pixel while avoiding GPU transfers for unaffected regions.
use eframe::egui::{self, ColorImage, TextureHandle, TextureId, TextureOptions};
use std::sync::Arc;

// One 768×288 preview is ~864 KiB. Larger custom previews keep the original
// full-update route instead of retaining another large frame in the manager.
const CACHE_BYTES: usize = 1024 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Delta {
    Unchanged,
    Full,
    Patch { pos: [usize; 2], size: [usize; 2] },
}

fn changed_region(before: &ColorImage, after: &ColorImage) -> Delta {
    if before.size != after.size {
        return Delta::Full;
    }
    let [w, h] = after.size;
    if w == 0 || h == 0 {
        return Delta::Full;
    }
    let different = |i: usize| before.pixels[i] != after.pixels[i];
    // Most fully animated scenes change opposite corners. Avoid walking the
    // image when the required rectangle is already the whole texture.
    if (different(0) && different(w * h - 1))
        || (different(w - 1) && different(w * (h - 1)))
    {
        return Delta::Full;
    }
    let stride = w * 4;
    let mut left = w;
    let mut right = 0;
    let mut top = h;
    let mut bottom = 0;
    for (y, (old, new)) in before.as_raw().chunks_exact(stride)
        .zip(after.as_raw().chunks_exact(stride)).enumerate()
    {
        if old == new {
            continue;
        }
        let old = &before.pixels[y * w..(y + 1) * w];
        let new = &after.pixels[y * w..(y + 1) * w];
        left = left.min(old.iter().zip(new).position(|(a,b)| a != b).unwrap());
        right = right.max(old.iter().zip(new).rposition(|(a,b)| a != b).unwrap() + 1);
        top = top.min(y);
        bottom = y + 1;
        // Larger rectangles are not worth a second CPU allocation and copy.
        // Full upload still carries every pixel and preserves the texture ID.
        if (right - left) * (bottom - top) > w * h / 2 {
            return Delta::Full;
        }
    }
    if top == h {
        Delta::Unchanged
    } else {
        Delta::Patch { pos: [left, top], size: [right - left, bottom - top] }
    }
}

#[derive(Default)]
pub(super) struct FrameUpload {
    previous: Option<(TextureId, Arc<ColorImage>)>,
}

impl FrameUpload {
    pub(super) fn clear(&mut self) {
        self.previous = None;
    }

    pub(super) fn allocate(&mut self, ctx: &egui::Context, frame: ColorImage) -> TextureHandle {
        let frame = Arc::new(frame);
        let texture = ctx.load_texture("live wallpaper", frame.clone(), TextureOptions::LINEAR);
        self.remember(texture.id(), frame);
        texture
    }

    fn remember(&mut self, id: TextureId, frame: Arc<ColorImage>) {
        self.previous = (frame.as_raw().len() <= CACHE_BYTES).then_some((id, frame));
    }

    pub(super) fn update(&mut self, texture: &mut TextureHandle, frame: ColorImage) {
        let same_size = texture.size() == frame.size;
        if frame.as_raw().len() > CACHE_BYTES {
            self.clear();
            if same_size {
                texture.set_partial([0, 0], frame, TextureOptions::LINEAR);
            } else {
                texture.set(frame, TextureOptions::LINEAR);
            }
            return;
        }
        let delta = self.previous.as_ref()
            .filter(|(id, _)| *id == texture.id() && same_size)
            .map_or(Delta::Full, |(_, previous)| changed_region(previous, &frame));
        if delta == Delta::Unchanged {
            return;
        }
        let frame = Arc::new(frame);
        match delta {
            Delta::Patch { pos, size } => {
                texture.set_partial(pos, frame.region_by_pixels(pos, size), TextureOptions::LINEAR);
            }
            Delta::Full if same_size => {
                texture.set_partial([0, 0], frame.clone(), TextureOptions::LINEAR);
            }
            Delta::Full => texture.set(frame.clone(), TextureOptions::LINEAR),
            Delta::Unchanged => unreachable!(),
        }
        self.remember(texture.id(), frame);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use egui::Color32;

    // Reconstruct the exact GPU-visible pixels after every submitted delta.
    // Includes alpha-only changes, movement, duplicate frames and resizing.
    #[test]
    fn exact_pixels_survive_sparse_and_full_updates() {
        let ctx = egui::Context::default();
        let mut uploads = FrameUpload::default();
        let mut expected = ColorImage::filled([768, 288], Color32::from_rgb(8, 12, 15));
        let mut texture = uploads.allocate(&ctx, expected.clone());
        let texture_id = texture.id();
        let mut actual = expected.clone();
        let _ = ctx.tex_manager().write().take_delta();

        let mut submit = |expected: &ColorImage, area: Option<([usize; 2], [usize; 2])>| {
            uploads.update(&mut texture, expected.clone());
            assert_eq!(texture.id(), texture_id);
            let deltas = ctx.tex_manager().write().take_delta();
            match area {
                Some((pos, size)) => {
                    assert_eq!(deltas.set.len(), 1);
                    let (id, delta) = &deltas.set[0];
                    assert_eq!(*id, texture_id);
                    assert_eq!(delta.pos, Some(pos));
                    let egui::ImageData::Color(image) = &delta.image;
                    assert_eq!(image.size, size);
                    for y in 0..size[1] {
                        for x in 0..size[0] {
                            actual[(pos[0] + x, pos[1] + y)] = image[(x,y)];
                        }
                    }
                }
                None => assert!(deltas.set.is_empty()),
            }
            assert_eq!(&actual, expected);
        };
        submit(&expected, None);
        expected[(125, 42)] = Color32::from_rgba_premultiplied(8, 12, 15, 128);
        expected[(150, 54)] = Color32::RED;
        submit(&expected, Some(([125, 42], [26, 13])));
        submit(&expected, None);
        expected[(125, 42)] = Color32::BLUE;
        submit(&expected, Some(([125, 42], [1, 1])));
        expected[(0, 0)] = Color32::BLACK;
        expected[(767, 287)] = Color32::WHITE;
        submit(&expected, Some(([0,0], [768,288])));
        drop(submit);

        let resized = ColorImage::filled([123, 33], Color32::WHITE);
        uploads.update(&mut texture, resized.clone());
        let deltas = ctx.tex_manager().write().take_delta();
        assert_eq!(deltas.set.len(), 1);
        assert_eq!(deltas.set[0].1.pos, None);
        assert_eq!(deltas.set[0].1.image.size(), [123, 33]);
        uploads.update(&mut texture, resized.clone());
        assert!(ctx.tex_manager().write().take_delta().set.is_empty());

        uploads.clear();
        uploads.update(&mut texture, resized);
        let deltas = ctx.tex_manager().write().take_delta();
        assert_eq!(deltas.set.len(), 1);
        assert_eq!(deltas.set[0].1.pos, Some([0,0]));
    }

    #[test]
    fn queued_deltas_and_new_texture_identity_preserve_all_updates() {
        let ctx = egui::Context::default();
        let mut uploads = FrameUpload::default();
        let mut frame = ColorImage::filled([24,12], Color32::BLACK);
        let mut texture = uploads.allocate(&ctx, frame.clone());
        let _ = ctx.tex_manager().write().take_delta();
        frame[(2,3)] = Color32::RED;
        uploads.update(&mut texture, frame.clone());
        frame[(5,7)] = Color32::GREEN;
        uploads.update(&mut texture, frame.clone());
        uploads.update(&mut texture, frame.clone());
        let deltas = ctx.tex_manager().write().take_delta();
        assert_eq!(deltas.set.len(), 2);
        assert_eq!(deltas.set[0].1.pos, Some([2,3]));
        assert_eq!(deltas.set[1].1.pos, Some([5,7]));

        let mut other = ctx.load_texture("new texture", ColorImage::filled([24,12], Color32::WHITE), TextureOptions::LINEAR);
        let _ = ctx.tex_manager().write().take_delta();
        uploads.update(&mut other, frame.clone());
        let deltas = ctx.tex_manager().write().take_delta();
        assert_eq!(deltas.set.len(), 1);
        assert_eq!(deltas.set[0].1.pos, Some([0,0]));
        assert_eq!(deltas.set[0].1.image.size(), [24,12]);
        let egui::ImageData::Color(image) = &deltas.set[0].1.image;
        assert_eq!(image.as_ref(), &frame);
    }

    #[test]
    fn held_out_patches_reconstruct_every_premultiplied_pixel() {
        let mut state = 0x2a5e_179bu32;
        let mut rng = || {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            state
        };
        for [w,h] in [[17,11], [1,23], [41,1], [3,3], [1,1]] {
            let original = ColorImage::filled([w,h], Color32::from_rgba_premultiplied(9, 23, 44, 255));
            for n in 0..=w*h {
                let mut next = original.clone();
                for _ in 0..n {
                    let i = rng() as usize % (w*h);
                    let a = rng() as u8;
                    next.pixels[i] = Color32::from_rgba_premultiplied(a/3, a/2, a/4, a);
                }
                let mut reconstructed = original.clone();
                match changed_region(&original, &next) {
                    Delta::Unchanged => {},
                    Delta::Full => reconstructed = next.clone(),
                    Delta::Patch { pos, size } => {
                        let patch = next.region_by_pixels(pos, size);
                        for y in 0..size[1] {
                            for x in 0..size[0] {
                                reconstructed[(pos[0]+x,pos[1]+y)] = patch[(x,y)];
                            }
                        }
                    }
                }
                assert_eq!(reconstructed, next);
            }
        }
    }

    #[test]
    fn large_previews_do_not_retain_extra_cpu_frames() {
        let ctx = egui::Context::default();
        let mut uploads = FrameUpload::default();
        let large = ColorImage::filled([1920,720], Color32::GRAY);
        let mut texture = uploads.allocate(&ctx, large.clone());
        assert!(uploads.previous.is_none());
        let _ = ctx.tex_manager().write().take_delta();
        uploads.update(&mut texture, large);
        assert!(uploads.previous.is_none());
        let deltas = ctx.tex_manager().write().take_delta();
        assert_eq!(deltas.set.len(), 1);
        assert_eq!(deltas.set[0].1.pos, Some([0,0]));
    }
}
