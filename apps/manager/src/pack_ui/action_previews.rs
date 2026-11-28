use eframe::egui::{self, ColorImage, Id, Pos2, Rect, TextureHandle, TextureOptions, Ui, Vec2};
use std::time::Duration;

const THUMBNAILS: &[u8] = include_bytes!("../../assets/patatap-previews/thumbnails.png");
const CLIPS: &[u8] = include_bytes!("../../assets/patatap-previews/clips.bin");
const ACTIONS: usize = 126;
const THUMB_COLUMNS: usize = 8;
const THUMB_ROWS: usize = 16;
const CLIP_COLUMNS: usize = 8;
const CLIP_ROWS: usize = 7;
const FRAME_COUNT: usize = 48;
const FRAME_SECONDS: f64 = 0.05;

#[derive(Clone)]
struct Preview {
    name: String,
    texture: TextureHandle,
    frames: usize,
    started: f64,
}

fn texture(ctx: &egui::Context, name: &str, png: &[u8]) -> Option<TextureHandle> {
    let image = image::load_from_memory_with_format(png, image::ImageFormat::Png)
        .ok()?
        .into_rgba8();
    let size = [image.width() as usize, image.height() as usize];
    Some(ctx.load_texture(
        name,
        ColorImage::from_rgba_unmultiplied(size, image.as_raw()),
        TextureOptions::LINEAR,
    ))
}

fn tile(index: usize, columns: usize, rows: usize) -> Rect {
    let x = (index % columns) as f32;
    let y = (index / columns) as f32;
    let w = columns as f32;
    let h = rows as f32;
    Rect::from_min_max(
        Pos2::new(x / w, y / h),
        Pos2::new((x + 1.) / w, (y + 1.) / h),
    )
}

pub(super) fn thumbnails(ctx: &egui::Context) -> Option<TextureHandle> {
    let id = Id::new("patatap-action-thumbnails");
    if let Some(texture) = ctx.data(|data| data.get_temp::<TextureHandle>(id)) {
        return Some(texture);
    }
    let texture = texture(ctx, "patatap-action-thumbnails", THUMBNAILS)?;
    ctx.data_mut(|data| data.insert_temp(id, texture.clone()));
    Some(texture)
}

fn clip(index: usize) -> Option<(&'static [u8], usize)> {
    // The offset table and frame counts use the stable action IDs.
    // The PNG atlases follow the two tables.
    // Adjacent equal offsets mark the removed action.
    if index >= ACTIONS {
        return None;
    }
    let offset = |i: usize| {
        let bytes = CLIPS.get(i * 4..(i + 1) * 4)?;
        Some(u32::from_le_bytes(bytes.try_into().ok()?) as usize)
    };
    let start = offset(index)?;
    let end = offset(index + 1)?;
    let frames = *CLIPS.get((ACTIONS + 1) * 4 + index)? as usize;
    if start >= end || !(1..=FRAME_COUNT).contains(&frames) {
        return None;
    }
    Some((CLIPS.get(start..end)?, frames))
}

pub(super) fn button(ui: &mut Ui, atlas: &TextureHandle, index: usize, name: &str, viewer: Id) {
    let Some((png, frames)) = clip(index) else {
        return;
    };
    let thumb = egui::Image::from_texture((atlas.id(), Vec2::new(48., 27.))).uv(tile(
        index,
        THUMB_COLUMNS,
        THUMB_ROWS,
    ));
    if ui
        .add(egui::Button::image(thumb).frame(false))
        .on_hover_text(format!("播放「{name}」的动画预览"))
        .clicked()
        && let Some(texture) = texture(ui.ctx(), "patatap-action-animation", png)
    {
        let started = ui.input(|i| i.time);
        ui.ctx().data_mut(|data| {
            data.insert_temp(
                viewer,
                Preview {
                    name: name.into(),
                    texture,
                    frames,
                    started,
                },
            )
        });
    }
}

pub(super) fn viewer(ctx: &egui::Context, id: Id) {
    let Some(mut preview) = ctx.data(|data| data.get_temp::<Preview>(id)) else {
        return;
    };
    let now = ctx.input(|i| i.time);
    let elapsed = (now - preview.started).max(0.);
    let elapsed_frames = (elapsed / FRAME_SECONDS) as usize;
    let playing = elapsed_frames < preview.frames;
    let frame = if playing { elapsed_frames } else { FRAME_COUNT };
    if playing {
        ctx.request_repaint_after(Duration::from_secs_f64(
            ((frame + 1) as f64 * FRAME_SECONDS - elapsed).max(0.001),
        ));
    }
    let preview_width = (ctx.content_rect().width() - 80.).clamp(120., 440.);
    let modal = egui::Modal::new(id)
        .frame(egui::Frame::popup(&ctx.style()).inner_margin(18))
        .show(ctx, |ui| {
            ui.set_width(preview_width);
            ui.label(egui::RichText::new(&preview.name).size(20.).strong());
            ui.add_space(8.);
            ui.add(
                egui::Image::from_texture((
                    preview.texture.id(),
                    Vec2::new(preview_width, preview_width * 9. / 16.),
                ))
                .uv(tile(frame, CLIP_COLUMNS, CLIP_ROWS)),
            );
            ui.add_space(8.);
            ui.horizontal(|ui| (ui.button("重播").clicked(), ui.button("关闭").clicked()))
                .inner
        });
    if modal.inner.1 || modal.should_close() {
        ctx.data_mut(|data| data.remove::<Preview>(id));
    } else if modal.inner.0 {
        preview.started = now;
        ctx.data_mut(|data| data.insert_temp(id, preview));
        ctx.request_repaint();
    }
}
