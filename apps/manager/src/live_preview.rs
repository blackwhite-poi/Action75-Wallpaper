//! The stage and selected tile share one native texture. All simulated keys
//! belong to the private renderer, never to the desktop playback connection.
pub(crate) mod backdrop;
use crate::{GalleryCategory, Manager, ui_style};
use action75_manager::preview_stream::Stream;
use eframe::egui::{self, Color32, Pos2, Rect, TextureHandle, TextureOptions, vec2};
use std::time::Duration;

#[derive(Default)]
pub struct Stage {
    id: String,
    stream: Option<Stream>,
    texture: Option<TextureHandle>,
    previous: Option<TextureHandle>,
    backdrop_slot: Option<egui::layers::ShapeIdx>,
    cover: Option<TextureHandle>,
    blend_start: f64,
    blend: f32,
    reveal: f32,
    ready_at: f64,
    sent: Option<(u64, u64)>,
    touch: Option<Pos2>,
    manual: bool,
    following: Option<u32>,
    actual_frames: bool,
    card_alpha: f32,
    interactive: bool,
    card_visible: bool,
    card_until: f64,
    color: Option<Color32>,
    color_from: Option<Color32>,
    color_started: f64,
    base: Option<Color32>,
    pulse: Option<f64>,
    error: Option<String>,
    failures: u8,
    retry_at: f64,
}

// A collapsed card wakes on a local gesture. The open stage can follow
// the selected physical device even when another window has focus.
fn preview_source(status: &serde_json::Value, expanded: bool) -> Option<u32> {
    if !expanded || (status["previewFrames"] != true &&
        (status["previewKeyMirror"] != true || status["selectedKeyboardDevices"].as_u64().unwrap_or(0) == 0))
    {
        return None;
    }
    u32::try_from(status["playerPid"].as_u64()?).ok().filter(|pid| *pid != 0)
}

impl Manager {
    pub(super) fn update_live(&mut self, ctx: &egui::Context) {
        let now = ctx.input(|i| i.time);
        let gallery = self.tab == 0 && !self.online_wallpapers.visible() && self.setup_complete;
        let showing = gallery && !self.preferences.interface.preview_hidden;
        let s = &mut self.live;
        let id = self.status["packId"].as_str().unwrap_or_default();
        let enabled = gallery
            && self.status["running"] == true
            && !self.migrating
            && !self.restart_pending
            && !self.deleting
            && self.delete_confirmation.is_none()
            && !self.wallpaper_import.busy();
        let pack = self.packs.iter().find(|p| p["id"] == id);
        let have_selection = !id.is_empty() && pack.is_some();
        let expanded = showing && have_selection;
        s.reveal = ui_style::animate(
            ctx,
            egui::Id::new("stage-reveal"),
            expanded,
            ui_style::PANEL,
        );
        if s.id != id {
            s.transition(now);
            s.suspend();
            if !s.id.is_empty() && gallery {
                s.pulse = Some(now);
            }
            s.id = id.to_owned();
            s.cover = None;
            s.color_from = s.current_color(now);
            s.ready_at = now + 0.15;
            s.card_until = 0.;
            s.base = None;
            s.error = None;
        }
        s.interactive = pack.is_some_and(|p| GalleryCategory::Interactive.matches(p));
        if (gallery || s.reveal > 0.)
            && let Some(cover) = self.previews.get(id)
            && s.cover.as_ref().map(TextureHandle::id) != Some(cover.image.id())
        {
            s.cover = Some(cover.image.clone());
            s.base = Some(cover.color);
            if s.texture.is_none() {
                s.blend_start = now;
            }
        }
        let solid = if self.profile.selected == id {
            backdrop::solid(&self.profile.values)
        } else {
            None
        };
        if let Some(color) = solid.or(s.base)
            && s.color != Some(color)
        {
            s.set_color(now, color);
        }
        let focused = ctx.input(|i| i.focused);
        let newer_revision = pack.is_some_and(|p| p["importUpdatePending"] == true);
        if newer_revision {
            s.error = Some("壁纸包已更新，重新选择后可预览新版本".to_owned());
            s.texture = None;
        }
        let ready = enabled
            && !newer_revision
            && self.status["visible"] != false
            && have_selection
            && self.status["paused"] != true
            && self.profile.selected == id
            && self.profile.bundle.is_some()
            && !self.selecting
            && self.queued_wallpaper.is_none();
        let following = preview_source(&self.status, expanded && s.interactive);
        let actual_frames = following.is_some() && self.status["previewFrames"] == true;
        if ready && expanded && s.stream.is_some()
            && (s.following != following || s.actual_frames != actual_frames)
        {
            s.detach();
        }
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
        let stamp = (self.profile.selection, self.profile.edit);
        let edited = self.pending.is_some() && s.sent != Some(stamp);
        if ready && (pressed || edited) {
            if visible && !expanded {
                s.card_until = now + 4.;
            }
            if pressed {
                s.pulse = Some(now);
            }
        }
        // When collapsed a visible card may wake briefly on direct input.
        // No periodic preview, hidden animation or wallpaper wash runs then.
        let wake_card = gallery && visible && focused && now < s.card_until;
        // Keep the current frame source through a short reversal of the
        // drawer. Once fully closed there is no idle stream to maintain.
        let closing = gallery && s.reveal > 0. && s.stream.is_some();
        if !ready || !(expanded || wake_card || closing) {
            s.suspend();
            if s.reveal == 0. && !wake_card {
                s.texture = None;
                s.previous = None;
                s.cover = None;
            }
        } else if now < s.retry_at {
            // Key repeats must not bypass backoff or respawn a broken plugin.
            if s.retry_at.is_finite() {
                ctx.request_repaint_after(Duration::from_secs_f64(s.retry_at - now));
            }
        } else if now < s.ready_at && !pressed {
            ctx.request_repaint_after(Duration::from_secs_f64(s.ready_at - now));
        } else {
            if !expanded && wake_card {
                ctx.request_repaint_after(Duration::from_secs_f64(s.card_until - now));
            }
            let stream = s.stream.get_or_insert_with(|| {
                s.following = following;
                s.actual_frames = actual_frames;
                s.sent = Some(stamp);
                s.error = None;
                Stream::following(
                    &self.root, id, self.profile.values.clone(), ctx.clone(), following, actual_frames,
                )
            });
            if s.sent != Some(stamp) {
                stream.settings(self.profile.values.clone());
                s.sent = Some(stamp);
            }
            if keyboard && s.following.is_none() {
                ctx.input(|i| {
                    for (code, down) in i.events.iter().filter_map(key_event) {
                        stream.key(0.5, 0.5, &code, down);
                    }
                });
            } else if s.manual {
                stream.reset();
                s.touch = None;
            }
            s.manual = keyboard && s.following.is_none();
            if let Some(error) = stream.error() {
                s.preview_failed(now, error);
                ctx.request_repaint();
            } else if let Some(frame) = stream.take_frame() {
                // Packs without a cover can contribute their first idle frame
                // once. Keys, subsequent frames and parameter previews never
                // feed back into the shell color.
                if s.base.is_none() && s.texture.is_none() {
                    s.base = Some(backdrop::sample(&frame).unwrap_or(Color32::BLACK));
                    ctx.request_repaint();
                }
                if let Some(image) = &mut s.texture {
                    if image.size() == frame.size {
                        image.set_partial([0, 0], frame, TextureOptions::LINEAR);
                    } else {
                        image.set(frame, TextureOptions::LINEAR);
                    }
                } else {
                    if s.previous.is_none() || s.blend > 0.5 {
                        s.previous = s.cover.clone();
                    }
                    s.texture =
                        Some(ctx.load_texture("live wallpaper", frame, TextureOptions::LINEAR));
                    s.blend_start = now;
                }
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

    fn preview_failed(&mut self, now: f64, error: String) {
        self.detach();
        self.texture = None;
        self.error = Some(error);
        self.failures = self.failures.saturating_add(1);
        self.retry_at = now + match self.failures {
            1 => 0.5,
            2 => 2.,
            _ => f64::INFINITY,
        };
    }

    pub fn retry_failed(&mut self) {
        if self.failures > 0 && self.error.is_some() {
            self.suspend();
            self.error = None;
        }
    }

    pub fn suspend(&mut self) {
        self.detach();
        self.failures = 0;
        self.retry_at = 0.;
    }

    fn detach(&mut self) {
        self.stream = None;
        self.touch = None;
        self.manual = false;
        self.following = None;
        self.sent = None;
    }

    fn transition(&mut self, now: f64) {
        if self.blend >= 0.5 || self.previous.is_none() {
            self.previous = self.texture.take().or_else(|| self.cover.clone());
        }
        self.texture = None;
        self.blend_start = now;
    }

    fn set_color(&mut self, now: f64, next: Color32) {
        self.color_from = self.current_color(now);
        self.color = Some(next);
        self.color_started = now;
    }

    fn current_color(&self, now: f64) -> Option<Color32> {
        let color = self.color?;
        Some(ui_style::mix(
            self.color_from.unwrap_or(color),
            color,
            ui_style::smooth(((now - self.color_started) as f32 / 0.32).clamp(0., 1.)),
        ))
    }

    pub fn accent(&self, ctx: &egui::Context) -> Color32 {
        let style = ctx.style();
        let ink = style.visuals.text_color();
        self.current_color(ctx.input(|i| i.time)).map_or(ink, |c| {
            ui_style::mix(c, ink, if style.visuals.dark_mode { 0.34 } else { 0.38 })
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
                .corner_radius(3)
                .tint(Color32::WHITE.gamma_multiply(self.card_alpha))
                .paint_at(ui, image);
        }
    }

    pub fn show(&mut self, ui: &mut egui::Ui) {
        if self.reveal <= 0. {
            return;
        }
        let h = (ui.available_width() * 0.375)
            .min(ui.ctx().content_rect().height() * 0.36)
            .min((ui.available_height() - 204.).max(72.));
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
                shape = view.shape(old, alpha * (1. - self.blend.powi(3)));
            }
            if let Some(image) = displayed {
                let next = view.shape(image, alpha * self.blend);
                shape = if self.previous.is_some() {
                    egui::Shape::Vec(vec![shape, next])
                } else {
                    next
                };
            }
            ui.ctx()
                .layer_painter(egui::LayerId::background())
                .with_clip_rect(view.area)
                .set(slot, shape);
        }
        if let Some(error) = &self.error {
            let text = if self.failures > 0 {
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
        if !self.interactive || opacity < 0.99 {
            return;
        }
        let Some(stream) = &self.stream else {
            return;
        };
        let response = ui
            .interact(
                view.input,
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
            stream.key(xy.x, xy.y, pointer_code(&self.id), true);
            self.touch = Some(xy);
            self.pulse = Some(now);
            ui.ctx().request_repaint();
        }
        if !down && let Some(pos) = self.touch.take() {
            stream.key(pos.x, pos.y, pointer_code(&self.id), false);
        }
    }

    pub fn ground(&self, ctx: &egui::Context) -> Option<(Color32, f32)> {
        if self.reveal <= 0. {
            return None;
        }
        let now = ctx.input(|i| i.time);
        let duration = ui_style::motion_duration(ctx, 0.32);
        if duration == 0. {
            return Some((self.color?, self.reveal));
        }
        let progress = ((now - self.color_started) as f32 / duration).clamp(0., 1.);
        if progress < 1. {
            ctx.request_repaint();
        }
        let strength = if self.color_from.is_some() {
            self.reveal
        } else {
            self.reveal.min(ui_style::smooth(progress))
        };
        Some((self.current_color(now)?, strength))
    }

    pub fn paint_shell(&mut self, ctx: &egui::Context) {
        let now = ctx.input(|i| i.time);
        let painter = ctx.layer_painter(egui::LayerId::background());
        let rect = ctx.content_rect();
        // The panels have not been laid out yet. Reserve the background
        // before the title and navigation, then fill it using their final bounds.
        self.backdrop_slot = (self.reveal > 0.).then(|| painter.add(egui::Shape::Noop));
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
    fn open_stage_uses_one_physical_source_and_keeps_local_fallback() {
        let mut s = json!({"playerPid":42,"selectedKeyboardDevices":1});
        assert_eq!(preview_source(&s, true), None);
        s["previewKeyMirror"] = json!(true);
        assert_eq!(preview_source(&s, true), Some(42));
        assert_eq!(preview_source(&s, false), None);
        s["selectedKeyboardDevices"] = json!(0);
        assert_eq!(preview_source(&s, true), None);
        s["previewFrames"] = json!(true);
        assert_eq!(preview_source(&s, true), Some(42));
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
        stage.sent = Some((1, 9));
        stage.manual = true;
        stage.preview_failed(1., "error".into());
        assert_eq!(stage.retry_at, 1.5);
        assert!(!stage.manual && stage.sent.is_none() && stage.stream.is_none());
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
    fn reversing_preview_and_navigation_is_continuous_and_has_no_paused_stream() {
        let (tx, _) = std::sync::mpsc::channel();
        let (_, rx) = std::sync::mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.status = json!({"running":true,"packId":"demo","paused":true});
        m.packs = vec![json!({"name":"Demo","id":"demo"})];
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
            assert!(m.live.stream.is_none());
            (m.live.reveal, width)
        };
        assert_eq!(frame(0, false), (1., 122.));
        let mut previous = (1., 122.);
        for n in 1..=34 {
            let current = frame(n, n < 6 || n >= 12);
            assert!((current.0 - previous.0).abs() < 0.17);
            assert!((current.1 - previous.1).abs() < 20.);
            assert!((current.1 - current.0 * 122.).abs() < 1.1);
            previous = current;
        }
        assert_eq!(previous, (0., 0.));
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
}
