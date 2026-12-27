//! A taskbar restore reveals the page inside the existing window. The HWND,
//! acrylic, split regions, title-bar targets and shadow never move.
use crate::{ui_style, window_frame::WindowFrame};
use eframe::egui::{self, emath::TSTransform, vec2};

const DURATION: f32 = 0.21;

#[derive(Clone, Copy, Default)]
struct Timing {
    minimized: bool,
    started: Option<f64>,
}

impl Timing {
    fn remaining(
        &mut self,
        now: f64,
        minimized: Option<bool>,
        restored: bool,
        duration: f32,
    ) -> f32 {
        if minimized == Some(true) {
            self.minimized = true;
            self.started = None;
            return 0.;
        }
        if restored || (self.minimized && minimized == Some(false)) {
            self.minimized = false;
            self.started = Some(now);
        }
        let Some(started) = self.started else {
            return 0.;
        };
        let elapsed = (now - started).max(0.) as f32;
        if elapsed >= duration {
            self.started = None;
            return 0.;
        }
        1. - ui_style::ease_out(elapsed / duration)
    }
}

#[derive(Clone, Copy)]
pub(crate) struct Reveal(f32);

pub(crate) fn observe(
    ctx: &egui::Context,
    window: Option<&WindowFrame>,
    minimized: Option<bool>,
) -> Reveal {
    let hidden = minimized == Some(true) || window.is_some_and(WindowFrame::native_minimized);
    // A stale viewport flag may accompany the first native restore. Keep the
    // edge until the page can actually be drawn, and never wake an idle window.
    let restored = !hidden && window.is_some_and(WindowFrame::take_restore);
    let minimized = if hidden { Some(true) } else { minimized };
    let (now, input_active) =
        ctx.input(|i| (i.time, i.pointer.any_down() || i.pointer.any_pressed()));
    let duration = if input_active || hidden {
        0.
    } else {
        ui_style::motion_duration(ctx, DURATION)
    };
    let remaining = ctx.data_mut(|d| {
        d.get_temp_mut_or_default::<Timing>(egui::Id::new("taskbar-restore"))
            .remaining(now, minimized, restored, duration)
    });
    if remaining > 0. {
        ctx.request_repaint();
    }
    Reveal(remaining)
}

impl Reveal {
    pub(crate) fn show(self, ui: &mut egui::Ui, page: impl FnOnce(&mut egui::Ui)) {
        if self.0 == 0. {
            return page(ui);
        }
        // Translate only the page's paint commands. A temporary child scope
        // would change widget IDs, dropping keyboard focus or scroll state.
        let layer = ui.layer_id();
        let first = ui.ctx().graphics_mut(|g| g.entry(layer).next_idx());
        ui.multiply_opacity(1. - 0.36 * self.0);
        page(ui);
        let scale = ui.pixels_per_point();
        let dy = (14. * self.0 * scale).round() / scale;
        let transform = TSTransform::from_translation(vec2(0., dy));
        ui.ctx().graphics_mut(|g| {
            let list = g.entry(layer);
            list.transform_range(first, list.next_idx(), transform);
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn animation_requires_a_restore_and_finishes_after_its_deadline() {
        let mut t = Timing::default();
        assert_eq!(t.remaining(0., Some(false), false, DURATION), 0.);
        assert_eq!(t.remaining(1., Some(true), false, DURATION), 0.);
        assert_eq!(t.remaining(3., None, false, DURATION), 0.);
        assert_eq!(t.remaining(4., Some(false), false, DURATION), 1.);
        let mid = t.remaining(4.1, Some(false), false, DURATION);
        assert!(mid > 0. && mid < 1.);
        assert_eq!(t.remaining(4.22, Some(false), false, DURATION), 0.);
        assert!(t.started.is_none());
    }

    #[test]
    fn native_restore_without_hidden_frame_and_reduced_motion() {
        let mut t = Timing::default();
        assert_eq!(t.remaining(1., None, true, DURATION), 1.);
        assert!(t.remaining(1.04, Some(false), false, DURATION) < 1.);
        assert_eq!(t.remaining(1.05, Some(true), false, DURATION), 0.);
        assert_eq!(t.remaining(1.1, Some(false), true, 0.), 0.);
        assert_eq!(t.remaining(1.11, Some(false), false, DURATION), 0.);
        assert!(t.started.is_none());
    }
}
