//! The stage and selected tile share one preview. When following the player,
//! physical keys come from it rather than being replayed by the focused UI.
pub(crate) mod backdrop;
pub(crate) mod diffusion;
mod frame_upload;
use crate::{GalleryCategory, Manager, ui_style};
use action75_manager::{
    pack_model::PreviewStamp,
    preview_stream::{Source, Stream},
};
use eframe::egui::{self, Color32, Pos2, Rect, TextureHandle, vec2};
use std::time::{Duration, Instant};

// Source, delivery stamp and any held gestures all belong to one stream.
// The draft outlives it and supplies the initial settings on each resume.
struct ActivePreview {
    stream: Stream,
    source: Source,
    sent: PreviewStamp,
    touch: Option<Pos2>,
    manual: bool,
}

#[derive(Clone, Copy, Debug, PartialEq)]
struct Artwork {
    ground: Color32,
    light: Color32,
}

const COLOR_FADE: f32 = 0.32;

#[derive(Default)]
pub struct Stage {
    id: String,
    connection: Option<Source>,
    edit_handoff: Option<(Instant, Source)>,
    active: Option<ActivePreview>,
    texture: Option<TextureHandle>,
    previous: Option<TextureHandle>,
    backdrop_slot: Option<egui::layers::ShapeIdx>,
    backdrop_mesh: backdrop::MeshCache,
    diffusion: diffusion::Layer,
    frame_upload: frame_upload::FrameUpload,
    cover: Option<TextureHandle>,
    blend_start: f64,
    blend: f32,
    reveal: f32,
    fixed: f32,
    ready_at: f64,
    card_alpha: f32,
    interactive: bool,
    card_visible: bool,
    card_until: f64,
    palette: Option<Artwork>,
    palette_from: Option<Artwork>,
    color_started: f64,
    base: Option<Color32>,
    highlight: Option<Color32>,
    sampled: Option<(Source, PreviewStamp)>,
    pulse: Option<f64>,
    import_notice: Option<(&'static str, &'static str)>,
    error: Option<String>,
    failures: u8,
    retry_at: f64,
}

// A collapsed card wakes on a local gesture. The open stage can follow
// the selected physical device even when another window has focus.
fn preview_source(status: &serde_json::Value, allow_player: bool) -> Source {
    let pid = status["playerPid"].as_u64().and_then(|n| u32::try_from(n).ok());
    match pid {
        None | Some(0) => Source::Independent,
        Some(pid) if allow_player && status["previewFrames"] == true => {
            match (status["previewEpoch"].as_u64(), status["packSettingsRevision"].as_u64()) {
                (Some(epoch), Some(revision)) => Source::ConfirmedFrames { pid, epoch, revision },
                _ => Source::SharedFrames(pid), // Earlier player, legacy layout.
            }
        }
        Some(pid) if allow_player && status["previewKeyMirror"] == true
            && status["selectedKeyboardDevices"].as_u64().unwrap_or(0) > 0 => Source::MirroredKeys(pid),
        _ => Source::Independent,
    }
}

// A card woken during collapse inherits the live subscription, including its
// retry identity. A fresh local gesture on a closed card stays independent.
fn stage_source(
    connection: Option<Source>,
    available: Source,
    expanded: bool,
    wake_card: bool,
    closing: bool,
) -> Option<Source> {
    if expanded {
        Some(available)
    } else if wake_card {
        Some(match connection {
            None | Some(Source::Independent) => Source::Independent,
            Some(_) => available,
        })
    } else if closing {
        connection.filter(|source| *source == available)
    } else {
        None
    }
}

impl Manager {
    pub(super) fn update_live(&mut self, ctx: &egui::Context) {
        let now = ctx.input(|i| i.time);
        let gallery = self.tab == 0 && !self.online_wallpapers.visible() && self.setup_complete;
        let showing = gallery && !self.preferences.interface.preview_hidden;
        let s = &mut self.live;
        s.fixed = ui_style::animate(ctx, egui::Id::new("fixed-theme"),
            self.preferences.interface.fixed_theme, ui_style::PANEL);
        let id = self.status["packId"].as_str()
            .filter(|_| !action75_manager::pack_model::presentation_unknown(&self.status))
            .unwrap_or_default();
        let enabled = gallery
            && self.status["running"] == true
            && !self.migrating
            && !self.restart_pending
            && !self.deleting
            && self.delete_confirmation.is_none()
            && !self.wallpaper_import.busy();
        let pack = self.packs.find(id);
        let have_selection = !id.is_empty() && pack.is_some();
        let expanded = showing && have_selection;
        s.reveal = ui_style::animate(
            ctx,
            egui::Id::new("stage-reveal"),
            expanded,
            ui_style::PANEL,
        );
        if s.id != id {
            s.suspend();
            s.blend_start = now;
            if !s.id.is_empty() && gallery {
                s.pulse = Some(now);
            }
            s.id = id.to_owned();
            s.cover = None;
            s.diffusion = diffusion::Layer::default();
            s.ready_at = now + 0.15;
            s.card_until = 0.;
            s.base = None;
            s.highlight = None;
            s.sampled = None;
            s.error = None;
        }
        s.interactive = pack.is_some_and(|p| GalleryCategory::Interactive.matches(p));
        let solid = if have_selection && self.profile.selected == id {
            backdrop::solid(&self.profile.values)
        } else {
            None
        };
        // A direct launch into Settings, an empty filter or the online catalog
        // has no grid to request the current cover. Use the same async cache,
        // without opening a preview stream or reading the rest of the catalog.
        let fetching_cover = if (!gallery || self.visible_packs.is_empty())
            && !self.preferences.interface.fixed_theme
            && solid.is_none() && s.sampled.is_none()
            && let Some(pack) = pack
            && !self.previews.checked(id)
        {
            self.previews.prepare_visible(ctx, std::iter::once(pack));
            !self.previews.checked(id)
        } else {
            false
        };
        if self.tab == 0 && !self.online_wallpapers.visible() && !self.visible_packs.is_empty() {
            self.previews.show_grid();
        } else if self.previews.hide_grid(ctx, id, fetching_cover) {
            self.selection_frame.reset();
        }
        if let Some(cover) = self.previews.get(id) {
            if s.sampled.is_none() {
                s.base = Some(cover.color);
                s.highlight = Some(cover.highlight);
            }
            if s.reveal > 0. && s.cover.as_ref().map(TextureHandle::id) != Some(cover.image.id()) {
                s.cover = Some(cover.image.clone());
                s.diffusion.set_cover(cover.diffusion.clone());
                if s.texture.is_none() {
                    s.blend_start = now;
                }
            }
        } else if s.sampled.is_none() && self.previews.checked(id) {
            s.base = None;
            s.highlight = None;
            s.cover = None;
        }
        if have_selection && let Some(ground) = solid.or(s.base) {
            let light = solid.or(s.highlight).unwrap_or(ground);
            s.set_palette(now, Artwork { ground, light });
        } else if !have_selection || self.previews.checked(id) || pack.is_some_and(|p| !p["path"].is_string()) {
            // Preserve the previous colors only while the next cover loads.
            s.palette = None;
            s.palette_from = None;
        }
        let palette = s.visible_palette(ctx);
        crate::frost::set_light(ctx, palette.map(|(p, _)| p.light), palette.map_or(0., |(_, t)| t));
        let focused = ctx.input(|i| i.focused);
        // Keep this tied to the current catalog, even if playback is paused
        // and no new preview stream will start to clear an old warning.
        s.import_notice = pack.filter(|p| p["importUpdatePending"] == true).map(|p| {
            if p["importedRevision"].as_str().is_none_or(str::is_empty) {
                ("最新版本待确认", "壁纸库未提供目标版本，暂时无法预览这款壁纸。")
            } else {
                ("壁纸包已更新", "壁纸包已更新，重新选择后可预览新版本")
            }
        });
        if s.import_notice.is_some() {
            s.error = None;
        }
        let ready = enabled
            && s.import_notice.is_none()
            && self.status["visible"] != false
            && have_selection
            && self.status["paused"] != true
            && self.profile.selected == id
            && self.profile.bundle.is_some()
            && !self.selecting
            && self.queued_wallpaper.is_none();
        // Focused UI input is the fallback for other keyboards and older players.
        let can_interact = ready
            && s.interactive
            && !ctx.wants_keyboard_input()
            && !egui::Popup::is_any_open(ctx)
            && !egui::DragAndDrop::has_any_payload(ctx);
        let keyboard = can_interact && focused;
        let visible = std::mem::take(&mut s.card_visible);
        let pressed = keyboard
            && ctx.input(|i| {
                i.events
                    .iter()
                    .any(|e| key_event(e).is_some_and(|(_, down)| down))
            });
        let stamp = self.profile.preview_stamp();
        let edited = self.pending.is_some()
            && s.active.as_ref().is_none_or(|a| !a.sent.same_user_edit(stamp));
        if ready && (pressed || edited) {
            if visible && !expanded {
                s.card_until = now + 4.;
            }
            if pressed {
                s.pulse = Some(now);
            }
        }
        // When collapsed a visible card may wake briefly on direct input.
        // The shared palette needs no periodic preview or hidden animation.
        let wake_card = gallery && visible && focused && now < s.card_until;
        // Keep the current frame source through a short reversal of the
        // drawer. Once fully closed there is no idle stream to maintain.
        let closing = gallery && s.reveal > 0. && s.active.is_some();
        let available = preview_source(
            &self.status, s.interactive || self.status["previewFrames"] == true,
        );
        let source = stage_source(s.connection, available, expanded, wake_card, closing);
        if let Some((start, _)) = s.edit_handoff {
            let remaining = Duration::from_millis(900).saturating_sub(start.elapsed());
            if remaining.is_zero() {
                s.edit_handoff = None;
                if !s.active.as_ref().is_some_and(|a| a.stream.is_live()) {
                    s.clear_image();
                }
            } else {
                ctx.request_repaint_after(remaining);
            }
        }
        if ready && let Some(next) = source && s.connection != source {
            s.connect(next);
        }
        if !ready || source.is_none() {
            s.suspend();
            if s.reveal == 0. && !wake_card {
                s.cover = None;
            }
        } else if now < s.retry_at {
            // Key repeats must not bypass backoff or respawn a broken plugin.
            if s.retry_at.is_finite() {
                ctx.request_repaint_after(Duration::from_secs_f64(s.retry_at - now));
            }
        } else if now < s.ready_at && !pressed {
            ctx.request_repaint_after(Duration::from_secs_f64(s.ready_at - now));
        } else if let Some(source) = source {
            if !expanded && wake_card {
                ctx.request_repaint_after(Duration::from_secs_f64(s.card_until - now));
            }
            let active = s.active.get_or_insert_with(|| {
                s.error = None;
                ActivePreview {
                    stream: Stream::with_source(
                        &self.root,
                        id,
                        self.profile.values.clone(),
                        ctx.clone(),
                        source,
                    ),
                    source,
                    sent: stamp,
                    touch: None,
                    manual: false,
                }
            });
            let stream = &active.stream;
            if stream.connection_changed() && s.edit_handoff.is_none() {
                s.texture = None;
                s.previous = None;
                s.diffusion.clear_live();
                s.frame_upload.clear();
            }
            if active.sent != stamp {
                stream.settings(self.profile.values.clone());
                active.sent = stamp;
            }
            let manual = keyboard && active.source == Source::Independent;
            if manual {
                ctx.input(|i| {
                    for (code, down) in i.events.iter().filter_map(key_event) {
                        stream.key(0.5, 0.5, &code, down);
                    }
                });
            } else if active.manual {
                stream.reset();
                active.touch = None;
            }
            active.manual = manual;
            if let Some(error) = stream.error() {
                if s.preview_failed(now, error) && !self.polling {
                    self.polling = self.tx.send(action75_manager::Job::Status).is_ok();
                }
                ctx.request_repaint();
            } else if let Some(frame) = stream.take_frame() {
                s.failures = 0;
                // A saved palette can be different from the gallery cover.
                // Use one resting frame per revision. Never sample a drag,
                // a key response or every animated frame.
                if expanded && solid.is_none() && s.sampled != Some((source, stamp))
                    && !pressed && active.touch.is_none() && self.pending.is_none()
                    && !self.profile.writing() && !ctx.input(|i| i.pointer.any_down())
                {
                    s.sampled = Some((source, stamp));
                    s.base = backdrop::sample(&frame).or(s.base).or(Some(Color32::BLACK));
                    s.highlight = backdrop::highlight(&frame).or(s.highlight);
                    ctx.request_repaint();
                }
                s.present(ctx, source, frame, now);
            }
        }
        let duration = ui_style::motion_duration(ctx, ui_style::PANEL);
        s.blend = if duration > 0. {
            ui_style::smooth(((now - s.blend_start) as f32 / duration).clamp(0., 1.))
        } else {
            1.
        };
        s.card_alpha = if expanded {
            s.blend
        } else if wake_card {
            let tail = ((s.card_until - now) as f32 / ui_style::PANEL).min(1.);
            if tail < 1. {
                ctx.request_repaint();
            } else {
                ctx.request_repaint_after(Duration::from_secs_f64(
                    (s.card_until - now - f64::from(ui_style::PANEL)).max(0.),
                ));
            }
            s.blend * ui_style::smooth(tail)
        } else {
            s.reveal.min(s.blend)
        };
        if s.blend >= 1. {
            s.previous = None;
        } else if expanded || wake_card {
            ctx.request_repaint();
        }
    }
}

// This game listens for discrete actions only. A point outside the handful
// of mapped keys would otherwise have no effect. Physical keys pass through.
fn pointer_code(id: &str) -> &'static str {
    if id == "night-platform-runner" {
        "Space"
    } else {
        ""
    }
}

fn key_event(event: &egui::Event) -> Option<(String, bool)> {
    use egui::Key;
    let egui::Event::Key {
        key,
        physical_key,
        pressed,
        repeat: false,
        modifiers,
        ..
    } = event
    else {
        return None;
    };
    if *pressed && (modifiers.command || modifiers.alt || modifiers.ctrl) {
        return None;
    }
    let key = physical_key.unwrap_or(*key);
    let code = match key {
        Key::Slash | Key::Escape | Key::Tab => return None,
        Key::OpenBracket => "BracketLeft".into(),
        Key::CloseBracket => "BracketRight".into(),
        Key::Backtick => "Backquote".into(),
        Key::Equals | Key::Plus => "Equal".into(),
        Key::Minus
        | Key::Backspace
        | Key::Enter
        | Key::Space
        | Key::Home
        | Key::End
        | Key::Delete
        | Key::Insert
        | Key::PageUp
        | Key::PageDown
        | Key::ArrowLeft
        | Key::ArrowRight
        | Key::ArrowUp
        | Key::ArrowDown
        | Key::Backslash
        | Key::Semicolon
        | Key::Quote
        | Key::Comma
        | Key::Period => format!("{key:?}"),
        _ => {
            let name = key.name();
            if name.len() == 1 && name.as_bytes()[0].is_ascii_uppercase() {
                format!("Key{name}")
            } else if name.len() == 1 && name.as_bytes()[0].is_ascii_digit() {
                format!("Digit{name}")
            } else if name
                .strip_prefix('F')
                .and_then(|n| n.parse::<u8>().ok())
                .is_some_and(|n| (1..=12).contains(&n))
            {
                name.to_owned()
            } else {
                return None;
            }
        }
    };
    Some((code, *pressed))
}

impl Stage {
    pub fn reveal(&self) -> f32 {
        self.reveal
    }

    pub fn id_matches(&self, id: &str) -> bool {
        self.id == id
    }

    // Applying a draft (even before saving) revokes the player's frame lease.
    // Either the mapping or watchPreview may observe the revocation first.
    // Re-read the authoritative epoch instead of waiting for the 3s status
    // poll. A new source bypasses the backoff, an unchanged one cannot.
    fn preview_failed(&mut self, now: f64, error: String) -> bool {
        self.failures = self.failures.saturating_add(1);
        let confirmed = matches!(self.connection, Some(Source::ConfirmedFrames { .. }));
        let refresh = confirmed && self.failures <= 2 && matches!(error.as_str(),
            "预览来源已过期" | "实机预览来源已变更" | "Preview source changed"
            | "Preview lease expired" | "无法读取实机画面"
        );
        self.active = None;
        if !refresh || self.edit_handoff.is_none() {
            self.clear_image();
        }
        self.error = (!refresh).then_some(error);
        self.retry_at = now + match self.failures {
            1 => 0.5,
            2 => 2.,
            _ if confirmed => 3.,
            _ => f64::INFINITY,
        };
        refresh
    }

    pub fn retry_failed(&mut self) {
        if self.failures > 0 && self.error.is_some() {
            self.suspend();
            self.error = None;
        }
    }

    // A settings edit revokes the shared mapping. Retain only the already
    // uploaded image, never the old stream, gestures or pending frame.
    pub(super) fn expect_edit(&mut self, id: &str) {
        if self.id == id && self.texture.is_some()
            && let Some(source @ Source::ConfirmedFrames { .. }) = self.connection
        {
            self.edit_handoff.get_or_insert_with(|| (Instant::now(), source));
            self.previous = None;
            self.blend_start = f64::NEG_INFINITY;
        }
    }

    // Coalesce pointer samples until the preceding edit has produced pixels.
    // A slow or lost preview must never block saving or stall the slider.
    pub(super) fn frame_wait(&self) -> Duration {
        self.edit_handoff.map_or(Duration::ZERO, |(start, _)|
            Duration::from_millis(110).saturating_sub(start.elapsed()))
    }

    fn connect(&mut self, next: Source) {
        if !matches!((self.edit_handoff, next),
            (Some((_, Source::ConfirmedFrames { pid: old, .. })),
             Source::ConfirmedFrames { pid, .. }) if old == pid)
        {
            self.clear_image();
        }
        self.active = None;
        self.connection = Some(next);
        self.error = None;
        self.failures = 0;
        self.retry_at = 0.;
    }

    fn present(&mut self, ctx: &egui::Context, source: Source, frame: egui::ColorImage, now: f64) {
        if self.reveal > 0. {
            self.diffusion.frame(&frame);
        }
        if self.edit_handoff.is_some_and(|(_, old)| old != source) {
            self.edit_handoff = None;
        }
        if let Some(image) = &mut self.texture {
            self.frame_upload.update(image, frame);
        } else {
            self.previous = self.cover.clone();
            self.texture = Some(self.frame_upload.allocate(ctx, frame));
            self.blend_start = now;
        }
    }

    pub fn suspend(&mut self) {
        self.active = None;
        self.clear_image();
        self.connection = None;
        self.failures = 0;
        self.retry_at = 0.;
    }

    pub(super) fn release_hidden_layers(&mut self) {
        self.backdrop_mesh.clear();
        self.diffusion.release();
    }

    fn clear_image(&mut self) {
        self.edit_handoff = None;
        self.previous = None;
        self.texture = None;
        self.diffusion.clear_live();
        self.frame_upload.clear();
    }

    fn set_palette(&mut self, now: f64, next: Artwork) {
        if self.palette == Some(next) {
            return;
        }
        // A live frame may replace the cover halfway through a switch.
        // Start both lights at their displayed values, even on reversal.
        self.palette_from = self.palette_at(now, COLOR_FADE);
        self.palette = Some(next);
        self.color_started = now;
    }

    fn palette_at(&self, now: f64, duration: f32) -> Option<Artwork> {
        let end = self.palette?;
        let Some(start) = self.palette_from.filter(|_| duration > 0.) else { return Some(end) };
        let t = ui_style::smooth(((now - self.color_started) as f32 / duration).clamp(0., 1.));
        Some(Artwork {
            ground: ui_style::mix(start.ground, end.ground, t),
            light: ui_style::mix(start.light, end.light, t),
        })
    }

    pub fn accent(&self, ctx: &egui::Context) -> Color32 {
        let style = ctx.style();
        let ink = style.visuals.text_color();
        self.visible_palette(ctx).map_or(ink, |(palette, strength)| {
            ui_style::mix(ink, palette.light, strength * 0.42)
        })
    }

    pub fn cover_alpha(&self, id: &str) -> f32 {
        if self.id == id && self.texture.is_some() {
            1. - self.card_alpha
        } else {
            1.
        }
    }

    pub fn card(&mut self, ui: &egui::Ui, image: Rect) {
        self.card_visible = ui.is_rect_visible(image);
        if let Some(texture) = &self.texture {
            egui::Image::new((texture.id(), image.size()))
                .corner_radius(crate::gallery_card::TOP)
                .tint(Color32::WHITE.gamma_multiply(self.card_alpha))
                .paint_at(ui, image);
        }
    }

    pub fn show(&mut self, ui: &mut egui::Ui, h: f32) {
        if self.reveal <= 0. {
            return;
        }
        let (space, _) = ui.allocate_exact_size(
            vec2(ui.available_width(), h * self.reveal),
            egui::Sense::hover(),
        );
        // Fade the inter-widget margin too, otherwise the last frame jumps.
        ui.add_space(-ui.spacing().item_spacing.y * (1. - self.reveal));
        let spacing = ui.spacing().item_spacing.y;
        let view = backdrop::View::new(
            ui.ctx().content_rect(),
            ui.ctx().available_rect(),
            space.bottom() + spacing * self.reveal,
            space.top() + h + spacing,
        );
        let painter = ui.painter().with_clip_rect(space);
        let opacity = self.reveal;
        let displayed = self.texture.as_ref().or(self.cover.as_ref());
        if let Some(slot) = self.backdrop_slot.take() {
            let alpha = opacity * ui.opacity();
            let mut shape = egui::Shape::Noop;
            if let Some(old) = &self.previous {
                shape = view.shape(old.id(), alpha * (1. - self.blend.powi(3)));
            }
            if let Some(image) = displayed {
                let next = self.backdrop_mesh.shape(&view, image.id(), alpha * self.blend);
                shape = if self.previous.is_some() {
                    egui::Shape::Vec(vec![shape, next])
                } else {
                    next
                };
            } else {
                self.backdrop_mesh.clear();
            }
            // Both panels have already reserved their space. Paint the light
            // under them, in the same coordinates as the sharp preview.
            let window = ui.ctx().content_rect();
            if displayed.is_some()
                && let Some(texture) = self.diffusion.texture(ui, self.blend)
            {
                let weight = if self.previous.is_some() { alpha } else { alpha * self.blend };
                let weight = weight * (1. - 0.87 * self.fixed);
                action75_manager::popup_style::set_diffusion(
                    ui.ctx(), texture, egui::Rect::from_min_max(view.uv(window.min), view.uv(window.max)), weight,
                );
                let diffuse = self.backdrop_mesh.diffuse(&view, window, texture, weight);
                shape = egui::Shape::Vec(vec![diffuse, shape]);
            }
            ui.ctx().layer_painter(egui::LayerId::background())
                .with_clip_rect(window).set(slot, shape);
        }
        if let Some(error) = self.import_notice.map(|(_, hint)| hint).or(self.error.as_deref()) {
            let text = if let Some((label, _)) = self.import_notice {
                label
            } else if self.failures > 0 {
                "实时预览不可用 · 点击重试"
            } else if displayed.is_some() {
                "实时预览不可用 · 当前为封面"
            } else {
                "实时预览不可用"
            };
            let area = Rect::from_center_size(space.center(), vec2(208., 30.));
            painter.rect_filled(
                area,
                4,
                ui.visuals().panel_fill.gamma_multiply(0.94 * opacity),
            );
            painter.text(
                area.center(),
                egui::Align2::CENTER_CENTER,
                text,
                egui::FontId::proportional(13.),
                ui.visuals().text_color().gamma_multiply(opacity),
            );
            let retry = self.failures > 0;
            let sense = if retry { egui::Sense::click() } else { egui::Sense::hover() };
            if ui.interact(area, ui.id().with("preview-error"), sense)
                .on_hover_text(error).clicked() && retry
            {
                self.retry_failed();
                ui.ctx().request_repaint();
            }
            return;
        } else if displayed.is_none() && self.previous.is_none() {
            painter.text(
                space.center(),
                egui::Align2::CENTER_CENTER,
                "正在加载预览…",
                egui::FontId::proportional(13.),
                ui.visuals().weak_text_color().gamma_multiply(opacity),
            );
        }
        if self.texture.is_some() && self.active.as_ref().is_some_and(|a| !matches!(a.source, Source::ConfirmedFrames { .. }) && !a.stream.is_live()) {
            let label = painter.layout_no_wrap(
                "模拟预览".into(), egui::FontId::proportional(12.), Color32::WHITE,
            );
            let pos = space.right_top() + vec2(-label.size().x - 16., 10.);
            painter.rect_filled(Rect::from_min_size(pos, label.size()).expand2(vec2(7., 3.)),
                4, Color32::from_black_alpha(160));
            painter.galley(pos, label, Color32::WHITE);
        }
        if !self.interactive || opacity < 0.99 {
            return;
        }
        let Some(active) = &mut self.active else {
            return;
        };
        let response = ui
            .interact(
                view.input.with_max_y(view.input.bottom() - ui.spacing().item_spacing.y - 8.),
                ui.id().with("preview-input"),
                egui::Sense::click_and_drag(),
            )
            .on_hover_cursor(egui::CursorIcon::PointingHand);
        let now = ui.input(|i| i.time);
        let pressed = ui.input(|i| i.pointer.primary_pressed());
        let down = ui.input(|i| i.pointer.primary_down());
        if pressed
            && ui.is_enabled()
            && (response.is_pointer_button_down_on() || response.clicked())
            && let Some(pos) = response.interact_pointer_pos()
        {
            response.surrender_focus();
            let xy = view.uv(pos);
            active.stream.key(xy.x, xy.y, pointer_code(&self.id), true);
            active.touch = Some(xy);
            self.pulse = Some(now);
            ui.ctx().request_repaint();
        }
        if !down && let Some(pos) = active.touch.take() {
            active.stream.key(pos.x, pos.y, pointer_code(&self.id), false);
        }
    }

    pub fn ground(&self, ctx: &egui::Context) -> Option<(Color32, f32)> {
        self.visible_palette(ctx).map(|(p, t)| (p.ground, t))
    }

    fn visible_palette(&self, ctx: &egui::Context) -> Option<(Artwork, f32)> {
        // The drawer owns only the live image. The palette belongs to the
        // whole window and remains in force until the wallpaper or mode changes.
        if self.fixed >= 1. || self.palette.is_none() {
            return None;
        }
        let now = ctx.input(|i| i.time);
        let duration = ui_style::motion_duration(ctx, COLOR_FADE);
        if duration == 0. {
            return Some((self.palette?, 1. - self.fixed));
        }
        let progress = ((now - self.color_started) as f32 / duration).clamp(0., 1.);
        if progress < 1. {
            ctx.request_repaint();
        }
        let strength = if self.palette_from.is_some() {
            1.
        } else {
            ui_style::smooth(progress)
        };
        Some((self.palette_at(now, duration)?, strength * (1. - self.fixed)))
    }

    pub fn paint_shell(&mut self, ctx: &egui::Context) {
        let now = ctx.input(|i| i.time);
        let painter = ctx.layer_painter(egui::LayerId::background());
        let rect = ctx.content_rect();
        // The panels have not been laid out yet. Reserve the background
        // before the title and navigation, then fill it using their final bounds.
        self.backdrop_slot = (self.reveal > 0.).then(|| painter.add(egui::Shape::Noop));
        if self.backdrop_slot.is_none() {
            self.release_hidden_layers();
        }
        if let Some(start) = self.pulse {
            let duration = ui_style::motion_duration(ctx, 0.8);
            let t = (now - start) as f32;
            if t >= duration {
                self.pulse = None;
            } else {
                ui_style::trace_light(&painter, rect, self.accent(ctx), t / duration);
                ctx.request_repaint();
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::backdrop::sample;
    use super::*;
    use egui::{Event, Key, Modifiers, RawInput};
    use serde_json::json;
    #[test]
    fn cover_and_live_frame_fade_together_even_on_rapid_reversal() {
        let mut stage = Stage::default();
        let a = Artwork { ground: Color32::BLACK, light: Color32::RED };
        let b = Artwork { ground: Color32::WHITE, light: Color32::BLUE };
        stage.set_palette(0., a);
        stage.set_palette(1., b);
        let mid = stage.palette_at(1.16, COLOR_FADE).unwrap();
        assert_eq!(mid.ground, ui_style::mix(a.ground, b.ground, 0.5));
        assert_eq!(mid.light, ui_style::mix(a.light, b.light, 0.5));
        stage.set_palette(1.16, a);
        assert_eq!(stage.palette_at(1.16, COLOR_FADE), Some(mid));
        assert_eq!(stage.palette_at(1.16, 0.), Some(a));
        assert_eq!(stage.palette_at(1.5, COLOR_FADE), Some(a));
    }

    #[test]
    fn continuous_edits_keep_custom_pixels_and_replace_them_without_cover_blending() {
        use action75_manager::Job;
        let (tx, jobs)=std::sync::mpsc::channel();
        let (_events,rx)=std::sync::mpsc::channel();
        let mut m=Manager::with_channels(std::path::PathBuf::new(),tx,rx);
        m.profile.select("demo".into());
        let ctx=egui::Context::default();
        let s=&mut m.live;
        s.id="demo".into();
        s.connection=Some(Source::ConfirmedFrames {pid:42,epoch:1,revision:1});
        s.cover=Some(ctx.load_texture("red default",egui::ColorImage::filled([2,1],Color32::RED),Default::default()));
        s.texture=Some(s.frame_upload.allocate(&ctx,egui::ColorImage::filled([2,1],Color32::BLUE)));
        s.card_alpha=1.;
        let custom=s.texture.as_ref().unwrap().id();
        m.preview_pack(serde_json::Map::from_iter([("value".into(),json!(9))]));
        assert!(matches!(jobs.try_recv(),Ok(Job::PreviewPack{..})));
        assert!(m.live.preview_failed(1., "Preview source changed".into()));
        assert_eq!(m.live.cover_alpha("demo"),0.,"must never expose the default cover");
        assert_eq!(m.live.texture.as_ref().map(TextureHandle::id),Some(custom));
        let _ = ctx.run(Default::default(), |_| {});
        for epoch in 2..=32 {
            let source=Source::ConfirmedFrames {pid:42,epoch,revision:if epoch==32 {2}else{1}};
            let s=&mut m.live;
            s.connect(source);
            assert_eq!(s.texture.as_ref().unwrap().id(),custom);
            let color=Color32::from_rgb(0,epoch as u8,180);
            let output=ctx.run(Default::default(),|ctx|{
                s.present(ctx,source,egui::ColorImage::filled([2,1],color),epoch as f64);
            });
            assert!(output.textures_delta.set.iter().any(|(id,delta)| {
                let egui::ImageData::Color(pixels)=&delta.image;
                *id==custom && pixels.pixels.iter().all(|p|*p==color)
            }),"edit {epoch} did not reach the visible texture");
            assert_eq!(s.frame_wait(),Duration::ZERO);
            assert!(s.previous.is_none());
            assert_eq!(s.cover_alpha("demo"),0.);
            s.expect_edit("demo");
            if epoch%2==0 { assert!(s.preview_failed(epoch as f64,"预览来源已过期".into())); }
        }
        m.live.connect(Source::ConfirmedFrames {pid:43,epoch:33,revision:2});
        assert!(m.live.texture.is_none(),"a new player cannot inherit an edit");
    }

    #[test]
    fn parameter_edit_revokes_old_frames_without_showing_a_retry_button() {
        let ctx = egui::Context::default();
        let old = Source::ConfirmedFrames { pid: 42, epoch: 7, revision: 3 };
        for cause in ["预览来源已过期", "Preview source changed"] {
            let mut stage = Stage {
                connection: Some(old), reveal: 1., ..Stage::default()
            };
            let stale = egui::ColorImage::filled([2, 1], Color32::BLUE);
            stage.texture = Some(stage.frame_upload.allocate(&ctx, stale));
            assert!(stage.preview_failed(1., cause.into()));
            assert!(stage.texture.is_none(), "revoked pixels must be discarded");
            let output = ctx.run(RawInput::default(), |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| stage.show(ui, 240.));
            });
            let labels: Vec<_> = output.shapes.iter().filter_map(|s| match &s.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            }).collect();
            assert!(labels.contains(&"正在加载预览…"), "{labels:?}");
            assert!(!labels.contains(&"实时预览不可用 · 点击重试"));
        }
    }

    #[test]
    fn stale_frame_refresh_is_bounded_and_real_errors_still_allow_retry() {
        let mut stage = Stage {
            connection: Some(Source::ConfirmedFrames { pid: 42, epoch: 7, revision: 3 }),
            ..Stage::default()
        };
        assert!(stage.preview_failed(1., "Preview source changed".into()));
        assert!(stage.preview_failed(1.5, "预览来源已过期".into()));
        assert!(!stage.preview_failed(3.5, "预览来源已过期".into()));
        assert!(stage.error.is_some());
        stage.retry_failed();
        assert!(stage.error.is_none());
        stage.connection = Some(Source::ConfirmedFrames { pid: 42, epoch: 8, revision: 3 });
        assert!(!stage.preview_failed(5., "等待实机首帧超时".into()));
        assert!(stage.error.is_some());
    }

    #[test]
    fn minimizing_an_empty_gallery_releases_the_diffusion_texture_on_the_first_pass() {
        use eframe::App;
        let root = tempfile::tempdir().unwrap();
        let (tx, _jobs) = std::sync::mpsc::channel();
        let (_events, rx) = std::sync::mpsc::channel();
        let mut manager = Manager::with_channels(root.path().into(), tx, rx);
        assert!(manager.can_install_update() && manager.visible_packs.is_empty());
        let ctx = egui::Context::default();
        let mut frame = eframe::Frame::_new_kittest();
        let mut before = None;
        let _ = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                let cover = egui::ColorImage::filled([48, 18], Color32::RED);
                manager.live.diffusion.set_cover(std::sync::Arc::new(cover));
                before = manager.live.diffusion.texture(ui, 1.);
            });
        });
        let mut input = RawInput::default();
        input.viewports.get_mut(&egui::ViewportId::ROOT).unwrap().minimized = Some(true);
        let output = ctx.run(input, |ctx| manager.update(ctx, &mut frame));
        let old = before.unwrap();
        assert!(output.textures_delta.free.contains(&old));
        let _ = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                let restored = manager.live.diffusion.texture(ui, 1.).unwrap();
                assert_ne!(restored, old);
            });
        });
    }

    #[test]
    fn suspended_source_yields_its_tile_to_the_cover_even_when_id_is_unchanged() {
        let ctx = egui::Context::default();
        let mut stage = Stage { id: "demo".into(), card_alpha: 1., ..Stage::default() };
        let image = egui::ColorImage::filled([2, 1], Color32::BLUE);
        stage.texture = Some(stage.frame_upload.allocate(&ctx, image));
        assert_eq!(stage.cover_alpha("demo"), 0.);
        stage.suspend();
        assert_eq!(stage.cover_alpha("demo"), 1.);
    }

    #[test]
    fn same_pid_same_id_still_switches_on_new_epoch_or_revision() {
        let mut status = json!({"playerPid":42, "packId":"demo", "previewFrames":true,
            "previewEpoch":99, "packSettingsRevision":3});
        let first = preview_source(&status, true);
        status["previewEpoch"] = json!(100);
        let reconnected = preview_source(&status, true);
        assert_ne!(first, reconnected);
        status["packSettingsRevision"] = json!(4);
        assert_ne!(reconnected, preview_source(&status, true));
    }

    #[test]
    fn awake_card_retries_the_live_source_it_will_reopen() {
        let live = Source::ConfirmedFrames { pid: 42, epoch: 7, revision: 3 };
        // The stream failed while the card was awake. Only its retry identity remains.
        let retry = stage_source(Some(live), live, false, true, false);
        assert_eq!(retry, Some(live));
        assert_eq!(stage_source(retry, live, true, false, false), Some(live));
        assert_eq!(stage_source(None, live, false, true, false), Some(Source::Independent));
    }

    #[test]
    fn closing_card_drops_old_frames_without_starting_an_idle_subscription() {
        let live = Source::ConfirmedFrames { pid: 42, epoch: 7, revision: 3 };
        assert_eq!(stage_source(Some(live), live, false, false, true), Some(live));
        assert_eq!(stage_source(Some(live), live, false, false, false), None);
        for next in [
            Source::ConfirmedFrames { pid: 77, epoch: 7, revision: 3 },
            Source::ConfirmedFrames { pid: 42, epoch: 8, revision: 3 },
            Source::ConfirmedFrames { pid: 42, epoch: 7, revision: 4 },
        ] {
            assert_eq!(stage_source(Some(live), next, false, false, true), None);
            assert_eq!(stage_source(Some(live), next, false, true, true), Some(next));
        }
    }

    #[test]
    fn open_stage_uses_one_physical_source_and_keeps_local_fallback() {
        let mut s = json!({"playerPid":42,"selectedKeyboardDevices":1});
        assert_eq!(preview_source(&s, true), Source::Independent);
        s["previewKeyMirror"] = json!(true);
        assert_eq!(preview_source(&s, true), Source::MirroredKeys(42));
        assert_eq!(preview_source(&s, false), Source::Independent);
        s["selectedKeyboardDevices"] = json!(0);
        assert_eq!(preview_source(&s, true), Source::Independent);
        s["previewFrames"] = json!(true);
        assert_eq!(preview_source(&s, true), Source::SharedFrames(42));
        s["playerPid"] = json!(0);
        assert_eq!(preview_source(&s, true), Source::Independent);
    }

    fn key(key: Key, pressed: bool) -> Event {
        Event::Key {
            key,
            physical_key: Some(key),
            pressed,
            repeat: false,
            modifiers: Modifiers::NONE,
        }
    }
    #[test]
    fn game_actions_are_clickable_without_rewriting_the_physical_key() {
        assert_eq!(pointer_code("night-platform-runner"), "Space");
        assert_eq!(pointer_code("silk-nebula"), "");
        assert_eq!(
            key_event(&key(Key::ArrowLeft, true)),
            Some(("ArrowLeft".into(), true))
        );
    }

    #[test]
    fn preview_backoff_stops_after_two_retries_and_manual_retry_only_resets_the_preview() {
        let mut stage = Stage::default();
        stage.id = "active".into();
        stage.preview_failed(1., "error".into());
        assert_eq!(stage.retry_at, 1.5);
        stage.preview_failed(1.5, "error".into());
        assert_eq!(stage.retry_at, 3.5);
        stage.preview_failed(3.5, "error".into());
        assert!(stage.retry_at.is_infinite());
        stage.retry_failed();
        assert!(stage.error.is_none() && stage.failures == 0 && stage.retry_at == 0.);
        assert_eq!(stage.id, "active");
        stage.preview_failed(10., "error".into());
        stage.suspend();
        assert_eq!(stage.retry_at, 0.);
    }

    #[test]
    fn preview_keys_follow_physical_codes_without_stealing_search() {
        for (k, code) in [
            (Key::A, "KeyA"),
            (Key::Num3, "Digit3"),
            (Key::Space, "Space"),
            (Key::F5, "F5"),
            (Key::ArrowRight, "ArrowRight"),
        ] {
            for down in [true, false] {
                assert_eq!(key_event(&key(k, down)), Some((code.into(), down)));
            }
        }
        for k in [Key::Slash, Key::Tab, Key::Escape] {
            assert_eq!(key_event(&key(k, true)), None);
        }
        let mut shortcut = key(Key::A, true);
        if let Event::Key { modifiers, .. } = &mut shortcut {
            modifiers.ctrl = true;
        }
        assert_eq!(key_event(&shortcut), None);
    }

    #[test]
    fn resting_preview_extracts_background_and_light_separately() {
        let mut image = egui::ColorImage::filled([48, 18], Color32::from_rgb(5, 12, 23));
        for y in 4..14 {
            for x in 8..40 {
                image[(x, y)] = Color32::from_rgb(238, 134, 50);
            }
        }
        assert_eq!(sample(&image), Some(Color32::from_rgb(5, 12, 23)));
        let highlight = backdrop::highlight(&image).unwrap();
        assert!(highlight.r() > 225 && highlight.b() < 60);
    }

    #[test]
    fn color_sample_excludes_transparent_pixels_and_responds_to_art() {
        let blank = egui::ColorImage::filled([72, 28], Color32::TRANSPARENT);
        assert_eq!(sample(&blank), None);
        for c in [Color32::RED, Color32::BLUE] {
            let mut frame = blank.clone();
            for x in (0..70).step_by(2) {
                frame[(x + 1, 1)] = c;
            }
            assert_eq!(
                sample(&frame).unwrap().r() > sample(&frame).unwrap().b(),
                c == Color32::RED
            );
        }
    }

    #[test]
    fn pending_preview_distinguishes_an_unknown_version_and_clears_when_confirmed() {
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.status = json!({"running":true,"packId":"demo","paused":true,"importedRevision":"r2"});
        m.packs = vec![json!({"id":"demo","importUpdatePending":true})].into();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        for (target, pending, expected) in [
            (None, true, "最新版本待确认"),
            (Some(""), true, "最新版本待确认"),
            (Some("r3"), true, "壁纸包已更新"),
            (Some("r2"), false, "正在加载预览…"),
        ] {
            if let Some(target) = target {
                m.packs[0]["importedRevision"] = json!(target);
            }
            m.packs[0]["importUpdatePending"] = json!(pending);
            let output = ctx.run(RawInput::default(), |ctx| {
                m.update_live(ctx);
                egui::CentralPanel::default().show(ctx, |ui| m.live.show(ui, 240.));
            });
            let labels: Vec<_> = output.shapes.iter().filter_map(|item| match &item.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            }).collect();
            assert!(labels.contains(&expected), "{target:?}: {labels:?}");
            assert!(m.live.active.is_none());
        }
    }

    #[test]
    fn wallpaper_colors_outlive_the_drawer_and_follow_the_active_mode_on_every_tab() {
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.setup_complete = true;
        m.status = json!({"running":true,"paused":true,"packId":"demo"});
        m.packs = vec![json!({"id":"demo"})].into();
        m.profile.select("demo".into());
        m.profile.values.insert("background".into(), json!([18, 26, 58]));
        let blue = Color32::from_rgb(18, 26, 58);
        let ctx = egui::Context::default();
        let render = |m: &mut Manager, color: Option<Color32>| {
            let _ = ctx.run(RawInput::default(), |ctx| {
                ctx.style_mut(|style| style.animation_time = 0.);
                m.update_live(ctx);
                let expected = color.map(|c| (c, 1.));
                assert_eq!(m.live.ground(ctx), expected);
                assert_eq!(crate::frost::light(ctx), expected);
                m.shell.paint(ctx, m.preferences.interface.theme, false, m.live.ground(ctx));
                if let Some(c) = color {
                    assert_eq!(ctx.style().visuals.panel_fill, c);
                    action75_manager::popup_style::show(ctx, egui::Id::new("palette-test"), |ui| {
                        assert_eq!(ui.visuals().panel_fill, c);
                        assert_eq!(ui.visuals().dark_mode, ui_style::luminance(c) < 0.18);
                    });
                }
                assert!(m.live.active.is_none());
            });
        };
        for (tab, _, _) in crate::NAVIGATION {
            m.tab = tab;
            for hidden in [false, true] {
                m.preferences.interface.preview_hidden = hidden;
                m.preferences.interface.fixed_theme = false;
                render(&mut m, Some(blue));
                m.preferences.interface.fixed_theme = true;
                render(&mut m, None);
            }
        }
        m.preferences.interface.fixed_theme = false;
        m.profile.values.insert("background".into(), json!([251, 218, 192]));
        render(&mut m, Some(Color32::from_rgb(251, 218, 192)));
        m.status = json!({});
        render(&mut m, None);
    }

    #[test]
    fn launch_in_settings_loads_only_the_current_cover_and_keeps_live_samples_on_return() {
        let root = tempfile::tempdir().unwrap();
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(root.path().into(), tx, rx);
        let cover = Color32::from_rgb(33, 41, 66);
        image::RgbaImage::from_pixel(24, 9, image::Rgba(cover.to_array()))
            .save(root.path().join("preview.png")).unwrap();
        m.setup_complete = true;
        m.tab = 3;
        m.status = json!({"running":true,"paused":true,"packId":"current"});
        m.packs = vec![
            json!({"id":"other","path":root.path()}),
            json!({"id":"current","path":root.path()}),
            json!({"id":"missing","path":root.path().join("missing")}),
        ].into();
        m.filter_wallpapers();
        let ctx = egui::Context::default();
        ctx.style_mut(|style| style.animation_time = 0.);
        let settle = |m: &mut Manager, id: &str| {
            let deadline = Instant::now() + Duration::from_secs(5);
            loop {
                let _ = ctx.run(RawInput::default(), |ctx| m.update_live(ctx));
                assert!(m.live.active.is_none());
                assert!(m.live.cover.is_none());
                assert!(!m.previews.checked("other"));
                if m.previews.checked(id) { break; }
                assert!(Instant::now() < deadline, "cover did not settle");
                std::thread::sleep(Duration::from_millis(1));
            }
        };
        m.preferences.interface.fixed_theme = false;
        settle(&mut m, "current");
        assert_eq!(m.live.ground(&ctx), Some((cover, 1.)));
        // A saved preset may look completely different from its thumbnail.
        m.live.sampled = Some((Source::Independent, m.profile.preview_stamp()));
        m.live.base = Some(Color32::BLACK);
        m.live.highlight = Some(Color32::RED);
        m.tab = crate::PERFORMANCE_TAB;
        settle(&mut m, "current");
        assert_eq!(m.live.ground(&ctx), Some((Color32::BLACK, 1.)));
        assert_eq!(crate::frost::light(&ctx), Some((Color32::RED, 1.)));
        m.status["packId"] = json!("missing");
        settle(&mut m, "missing");
        assert_eq!(m.live.ground(&ctx), None);
        assert_eq!(crate::frost::light(&ctx), None);
    }

    #[test]
    fn reversing_preview_and_navigation_is_continuous_and_has_no_paused_stream() {
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.status = json!({"running":true,"packId":"demo","paused":true});
        m.packs = vec![json!({"name":"Demo","id":"demo"})].into();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let mut frame = |n, hide| {
            m.preferences.interface.preview_hidden = hide;
            m.preferences.interface.navigation_hidden = hide;
            let mut width = 0.;
            let _ = ctx.run(
                RawInput {
                    time: Some(f64::from(n) / 60.),
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(1080., 680.))),
                    ..Default::default()
                },
                |ctx| {
                    m.update_live(ctx);
                    m.header(ctx);
                    width = 1080. - ctx.available_rect().width();
                },
            );
            assert!(m.live.active.is_none());
            (m.live.reveal, width)
        };
        assert_eq!(frame(0, false), (1., crate::frost::RAIL_WIDTH));
        let mut previous = (1., crate::frost::RAIL_WIDTH);
        for n in 1..=34 {
            let current = frame(n, n < 6 || n >= 12);
            assert!((current.0 - previous.0).abs() < 0.17);
            assert!((current.1 - previous.1).abs() < 20.);
            assert!((current.1 - current.0 * crate::frost::RAIL_WIDTH).abs() < 1.1);
            previous = current;
        }
        assert_eq!(previous, (0., 0.));
    }

    #[test]
    fn preview_alone_keeps_navigation_fixed_and_moves_the_library_continuously() {
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.status = json!({"running":true,"packId":"demo","paused":true});
        m.packs = vec![json!({"name":"Demo","id":"demo"})].into();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let mut frame = |n, hide| {
            m.preferences.interface.preview_hidden = hide;
            let mut top = 0.;
            let _ = ctx.run(
                RawInput {
                    time: Some(f64::from(n) / 60.),
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(1080., 680.))),
                    ..Default::default()
                },
                |ctx| {
                    m.update_live(ctx);
                    m.top_bar(ctx);
                    m.header(ctx);
                    egui::CentralPanel::default().show(ctx, |ui| {
                        m.live.show(ui, 680. * 0.36);
                        top = ui.available_rect_before_wrap().top();
                    });
                },
            );
            let nav = crate::NAVIGATION.map(|(_, name, _)|
                ctx.read_response(egui::Id::new(("nav-tab", name))).unwrap().rect);
            (top, nav, m.live.reveal)
        };
        let (closed, nav, _) = frame(0, true);
        let mut last = closed;
        for n in 1..=64 {
            let hide = (9..14).contains(&n) || n >= 38;
            let (top, buttons, reveal) = frame(n, hide);
            assert_eq!(buttons, nav);
            assert!((top - last).abs() < 26., "jump at frame {n}");
            assert!((top - closed - reveal * (680. * 0.36 + ctx.style().spacing.item_spacing.y)).abs() < 1.1);
            if n == 37 { assert_eq!(reveal, 1.); }
            last = top;
        }
        assert_eq!(last, closed);
    }

    #[test]
    fn reduced_motion_settles_immediately() {
        let ctx = egui::Context::default();
        ctx.style_mut(|s| s.animation_time = 0.);
        let _ = ctx.run(RawInput::default(), |ctx| {
            let id = egui::Id::new("no-motion");
            assert_eq!(ui_style::animate(ctx, id, true, 0.22), 1.);
            assert_eq!(ui_style::animate(ctx, id, false, 0.22), 0.);
        });
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "requires ACTION75_PREVIEW_TEST_ROOT with a native player and silk-nebula pack"]
    fn minimized_stage_releases_preview_and_restores_latest_edit() {
        use eframe::App;
        use std::{sync::mpsc, time::Instant};

        let root = std::env::var_os("ACTION75_PREVIEW_TEST_ROOT").unwrap();
        let (tx, jobs) = mpsc::channel();
        let (_events, rx) = mpsc::channel();
        let mut manager = Manager::with_channels(root.into(), tx, rx);
        let id = "silk-nebula";
        manager.status = json!({"running":true, "packId":id});
        manager.packs = vec![json!({"id":id, "name":"Test"})].into();
        manager.preferences.interface.preview_hidden = false;
        let selection = manager.profile.select(id.into());
        let bundle = serde_json::from_value(json!({
            "packId":id, "schema":{"groups":[]},
            "values":{"backgroundStyle":1, "backgroundColor":[255,0,0], "foregroundOpacity":0}
        })).unwrap();
        assert!(manager.profile.load(id, selection, bundle));

        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let mut frame = eframe::Frame::_new_kittest();
        let start = Instant::now();
        let mut draw = |manager: &mut Manager, minimized| {
            let mut input = RawInput {
                time: Some(start.elapsed().as_secs_f64()),
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(1080., 680.))),
                ..Default::default()
            };
            input.viewports.get_mut(&egui::ViewportId::ROOT).unwrap().minimized = Some(minimized);
            let output = ctx.run(input, |ctx| manager.update(ctx, &mut frame));
            output.textures_delta.set.into_iter().find_map(|(_, delta)| {
                let egui::ImageData::Color(image) = delta.image;
                (image.size == [768, 288]).then(|| image[(0, 0)])
            })
        };
        for expected in [Color32::RED, Color32::GREEN] {
            let deadline = Instant::now() + Duration::from_secs(40);
            loop {
                if let Some(pixel) = draw(&mut manager, false) {
                    assert_eq!(pixel, expected);
                    break;
                }
                assert!(manager.live.error.is_none(), "{:?}", manager.live.error);
                assert!(Instant::now() < deadline, "missing preview");
                std::thread::sleep(Duration::from_millis(10));
            }
            assert!(manager.live.active.is_some());
            if expected == Color32::RED {
                manager.profile.values.insert("backgroundColor".into(), json!([0, 255, 0]));
                manager.profile.changed(["backgroundColor".into()]);
            }
            assert!(draw(&mut manager, true).is_none());
            assert!(manager.live.active.is_none());
            action75_manager::preview_stream::drain_on_exit();
        }
        assert!(jobs.try_iter().all(|job| matches!(job, action75_manager::Job::Status)));
    }
}
