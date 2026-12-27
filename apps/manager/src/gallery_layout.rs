//! The preview and virtualized rows share one measurement. A saved split
//! scales with the window, while the default makes room for two full rows.
use crate::{InterfaceEdit, Manager, frost, gallery_card, ui_style};
use eframe::egui::{self, Rect, Sense, Ui, vec2};

pub const INSET: f32 = 3.;

pub struct Grid {
    pub columns: usize,
    pub width: f32,
    pub gap: f32,
    pub image_height: f32,
    pub row_height: f32,
    pub inline: bool,
    pub tools: f32,
    pub toolbar_gap: f32,
    available: f32,
    default: f32,
    min: f32,
    max: f32,
}

impl Grid {
    pub fn new(ui: &Ui, panel_open: bool) -> Self {
        let english = action75_manager::i18n::english();
        let tools = if english { 360. } else { 269. } + if panel_open { 0. } else { 36. };
        let filters = if english { 384. } else { 306. };
        let inline = ui.available_width() >= tools + filters + 52.;
        let toolbar_gap = if ui.ctx().content_rect().height() < 760. { 6. } else { 10. };
        let gap = f32::from(frost::GUTTER);
        let spacing = ui.spacing().item_spacing.y;
        let available = ui.available_height().max(1.);
        let toolbar = (36. + spacing) * if inline { 1. } else { 2. } + toolbar_gap;
        let grid = (available - toolbar - spacing - 4.).max(0.);
        let space = ui.available_width();
        let columns = if space < 500. { 2 } else if !panel_open && space >= 960. { 4 } else { 3 };
        let width = ((space - gap * (columns - 1) as f32 - 2. * INSET - 6.)
            / columns as f32).floor().max(1.);
        let image_height = width * 0.375;
        let row_height = image_height + gallery_card::TAIL + 8.;
        let min = (available * 0.16).clamp(76., 132.).min(grid * 0.5);
        let max = (grid - row_height).max(min);
        let default = (grid - row_height * 2. - spacing).clamp(min, max);
        Self { columns, width, gap, image_height, row_height, inline, tools,
            toolbar_gap, available, default, min, max }
    }

    fn height(&self, fraction: Option<f32>) -> f32 {
        fraction.filter(|n| n.is_finite()).map_or(self.default, |n| {
            (n * self.available).clamp(self.min, self.max)
        })
    }
}

impl Manager {
    pub(super) fn gallery_stage(&mut self, ui: &mut Ui, grid: &Grid) {
        let mut h = grid.height(self.preferences.interface.preview_fraction);
        if self.live.reveal() < 0.999 || grid.max <= grid.min {
            self.live.show(ui, h);
            return;
        }

        let body = ui.available_rect_before_wrap();
        let id = ui.id().with("preview-height");
        let target = Rect::from_center_size(body.center_top() + vec2(0., h), vec2(body.width(), 16.));
        let handle = ui.interact(target, id, Sense::click_and_drag());
        let hot = handle.hovered() || handle.dragged();
        if hot {
            ui.ctx().set_cursor_icon(egui::CursorIcon::ResizeVertical);
        }
        if handle.double_clicked() {
            if self.preferences.interface.preview_fraction.is_some() {
                self.remember_interface(InterfaceEdit::PreviewFraction(None));
            }
            h = grid.default;
        } else if handle.dragged() || handle.drag_stopped() {
            // Use the press position, including the drag threshold. At either
            // limit reversing direction won't move the divider off the pointer.
            let start = id.with("start");
            if handle.drag_started() {
                ui.data_mut(|data| data.insert_temp(start, h));
            }
            if let Some(delta) = ui.input(|i| Some(i.pointer.latest_pos()? - i.pointer.press_origin()?)) {
                let origin = ui.data(|data| data.get_temp::<f32>(start)).unwrap_or(h);
                h = (origin + delta.y).clamp(grid.min, grid.max);
                self.preferences.interface.preview_fraction = Some(h / grid.available);
            }
            if handle.drag_stopped() {
                self.remember_interface(InterfaceEdit::PreviewFraction(
                    self.preferences.interface.preview_fraction,
                ));
            }
        }
        self.live.show(ui, h);
        let t = ui_style::animate(ui.ctx(), id.with("hover"), hot, ui_style::FEEDBACK);
        let grip = Rect::from_center_size(body.center_top() + vec2(0., h), vec2(34. + t * 16., 3.));
        let ink = ui_style::mix(ui.visuals().text_color(), frost::accent(ui), t);
        ui.painter().rect_filled(grip, 2, ink.gamma_multiply(0.29 + 0.58 * t));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Job;
    use egui::{Event, Pos2, RawInput};
    use serde_json::json;
    use std::sync::mpsc;

    #[test]
    fn splitter_tracks_both_directions_commits_once_and_double_click_resets() {
        let (tx, jobs) = mpsc::channel();
        let (_events, rx) = mpsc::channel();
        let mut manager = Manager::with_channels(Default::default(), tx, rx);
        manager.status = json!({"running":true,"packId":"demo","paused":true});
        manager.packs = vec![json!({"id":"demo","name":"Demo"})].into();
        manager.setup_complete = true;
        let ctx = egui::Context::default();
        ctx.style_mut(|style| style.animation_time = 0.);
        let mut frame = |events| {
            let mut pos = Pos2::ZERO;
            let _ = ctx.run(RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(940., 760.))),
                events, ..Default::default()
            }, |ctx| {
                manager.update_live(ctx);
                egui::CentralPanel::default().show(ctx, |ui| {
                    let grid = Grid::new(ui, true);
                    manager.gallery_stage(ui, &grid);
                    pos = ui.available_rect_before_wrap().center_top() - vec2(0., ui.spacing().item_spacing.y);
                });
            });
            pos
        };
        let press = |pos, pressed| vec![Event::PointerButton {
            pos, pressed, button:egui::PointerButton::Primary, modifiers:egui::Modifiers::NONE,
        }];
        let start = frame(vec![]);
        frame(vec![Event::PointerMoved(start)]);
        frame(press(start,true));
        let end = start - vec2(0., 56.);
        for pos in [start + vec2(0.,44.), end] {
            assert!(frame(vec![Event::PointerMoved(pos)]).distance(pos) < 1.);
            assert!(jobs.try_recv().is_err());
        }
        assert!(frame(press(end,false)).distance(end) < 1.);
        assert!(matches!(jobs.try_recv(), Ok(Job::SaveInterface(InterfaceEdit::PreviewFraction(Some(_))))));
        for _ in 0..2 {
            frame(press(end,true));
            frame(press(end,false));
        }
        assert!(frame(vec![]).distance(start) < 1.);
        assert!(matches!(jobs.try_recv(), Ok(Job::SaveInterface(InterfaceEdit::PreviewFraction(None)))));
        assert!(jobs.try_recv().is_err());
    }

    #[test]
    fn only_the_requested_card_spins_and_the_submitted_title_stays_put() {
        let (tx, _) = mpsc::channel();
        let (_, rx) = mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.setup_complete = true;
        m.packs = ["A1", "B2", "C3"].map(|id| json!({"id":id,"name":id})).to_vec().into();
        m.status = json!({"running":true, "packId":"A1", "presentation":"submitted"});
        m.filter_wallpapers();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        ctx.style_mut(|s| s.animation_time = 0.);
        let render = |m: &mut Manager| {
            let out = ctx.run(RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(960., 600.))),
                ..Default::default()
            }, |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| m.gallery(ui));
            });
            let mut cards = Vec::new();
            let mut rings = Vec::new();
            let mut titles = Vec::new();
            for s in out.shapes {
                match s.shape {
                    egui::Shape::Rect(r) if r.rect.width() > 240.
                        && (r.rect.width() * 0.375 - r.rect.height()).abs() < 1. => cards.push(r.rect),
                    egui::Shape::Circle(c) if c.radius == 6.5 => rings.push(c.center),
                    egui::Shape::Text(t) if ["A1","B2","C3"].contains(&t.galley.text()) => titles.push(t.pos),
                    _ => {}
                }
            }
            (cards, rings, titles)
        };
        let (cards, rings, titles) = render(&mut m);
        assert_eq!(cards.len(), 3);
        assert!(rings.is_empty());
        assert_eq!(titles.len(), 3);
        assert!(titles[0].x - cards[0].left() > 30.);
        assert!(titles[1].x - cards[1].left() < 20.);
        m.profile.select("B2".into());
        m.pending_switch = Some(crate::PendingSwitch {started:std::time::Instant::now(), previous_revision:None});
        m.selecting = true;
        for (queued, target) in [(None, 1), (Some("C3".into()), 2)] {
            m.queued_wallpaper = queued;
            let (next, marks, names) = render(&mut m);
            assert_eq!(next, cards);
            assert_eq!(names, titles);
            assert_eq!(marks, [cards[target].right_top()+vec2(-21.,21.)]);
        }
        m.pending_switch = None;
        m.queued_wallpaper = None;
        m.selecting = false;
        m.status["presentation"] = json!("offscreen");
        let (next, marks, names) = render(&mut m);
        assert_eq!(next, cards);
        assert!(marks.is_empty());
        assert!(names[0].x - cards[0].left() < 20.);
    }

    #[test]
    fn two_complete_rows_by_default_and_at_least_one_after_resizing() {
        let (tx, _) = mpsc::channel();
        let (_, rx) = mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.setup_complete = true;
        m.packs = (0..18).map(|i| json!({"id":format!("tile{i}"),"name":format!("Card{i}")}))
            .collect::<Vec<_>>().into();
        m.status = json!({"running":true,"packId":"tile0","paused":true});
        m.filter_wallpapers();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        ctx.style_mut(|s| { s.animation_time = 0.; s.spacing.item_spacing.y = 8.; });
        for (w,h,panel) in [(548.,590.,true),(930.,780.,true),(1148.,790.,true),
            (1236.,710.,true),(1376.,710.,false)] {
            m.panel_open = panel;
            for fraction in [None, Some(0.99)] {
                m.preferences.interface.preview_fraction = fraction;
                let mut expected = 0;
                let output = ctx.run(RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(w,h))),
                    ..Default::default()
                }, |ctx| {
                    m.update_live(ctx);
                    egui::CentralPanel::default().show(ctx, |ui| {
                        expected = Grid::new(ui, panel).columns * if fraction.is_none() {2} else {1};
                        m.gallery(ui);
                    });
                });
                let count = output.shapes.iter().filter(|s| matches!(&s.shape, egui::Shape::Text(t)
                    if t.galley.text().starts_with("Card") &&
                        t.visual_bounding_rect().bottom() + 12. <= s.clip_rect.bottom().min(h))).count();
                assert!(count >= expected, "{w}x{h} {fraction:?} has {count} complete cards, expected {expected}");
            }
        }
    }
}
