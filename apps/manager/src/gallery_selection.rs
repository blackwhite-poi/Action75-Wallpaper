use eframe::egui::{
    self, Color32, Painter, Pos2, Rect, Shape, Stroke, StrokeKind, TextureHandle, Vec2,
    epaint::RectShape, layers::ShapeIdx, pos2,
};

use std::sync::Arc;

use crate::ui_style;

pub struct Tile {
    pub rect: Rect,
    pub cell: Vec2,
    pub frost: Option<Arc<egui::ColorImage>>,
}

struct Slide {
    from: Vec2,
    to: Vec2,
    started: f64,
}

impl Slide {
    fn position(&self, now: f64, duration: f32) -> Vec2 {
        let elapsed = (now - self.started) as f32;
        if elapsed >= duration {
            return self.to;
        }
        self.from + (self.to - self.from) * ui_style::ease_out((elapsed / duration).max(0.))
    }
}

#[derive(Default)]
pub struct SelectionFrame {
    slide: Option<Slide>,
    columns: usize,
    frost: Option<(Arc<egui::ColorImage>, TextureHandle)>,
}

impl SelectionFrame {
    pub fn reset(&mut self) {
        self.slide = None;
        self.frost = None;
    }

    fn follow(&mut self, ctx: &egui::Context, cell: Vec2, columns: usize) -> Vec2 {
        // Tile selection is quicker than revealing the entire preview.
        let duration = ui_style::motion_duration(ctx, 0.22);
        if self.columns != columns || duration == 0. {
            self.slide = None;
            self.columns = columns;
        }
        let now = ctx.input(|input| input.time);
        let slide = self.slide.get_or_insert(Slide {
            from: cell,
            to: cell,
            started: now,
        });
        if slide.to != cell {
            *slide = Slide {
                from: slide.position(now, duration),
                to: cell,
                started: now,
            };
        }
        let position = slide.position(now, duration);
        if position != cell {
            ctx.request_repaint();
        }
        position
    }

    pub fn paint(
        &mut self,
        painter: &Painter,
        slot: ShapeIdx,
        tile: Option<Tile>,
        columns: usize,
        step: Vec2,
    ) {
        let Some(tile) = tile else {
            self.reset();
            return;
        };
        // Measure the motion in grid cells so scrolling moves the glass with the artwork.
        let position = self.follow(painter.ctx(), tile.cell, columns);
        let rect = tile.rect.translate((position - tile.cell) * step);
        if !rect.intersects(painter.clip_rect()) {
            return;
        }
        let style = painter.ctx().style();
        let colors = style.visuals.selection;
        let tint = colors.bg_fill.gamma_multiply(0.22);
        let rim = Stroke::new(1_f32, colors.stroke.color.gamma_multiply(0.05));
        let mut shapes = vec![Shape::from(
            RectShape::new(rect, 14, tint, rim, StrokeKind::Inside).with_round_to_pixels(false),
        )];
        if let Some(mask) = tile.frost {
            // Only the selected card displays this mask. Keep one texture for it.
            let (previous, texture) = self.frost.get_or_insert_with(|| {
                (
                    mask.clone(),
                    painter.ctx().load_texture(
                        "wallpaper selection glass",
                        mask.clone(),
                        egui::TextureOptions::LINEAR,
                    ),
                )
            });
            if !Arc::ptr_eq(previous, &mask) {
                if previous.size == mask.size {
                    texture.set_partial([0, 0], mask.clone(), egui::TextureOptions::LINEAR);
                } else {
                    // Preview aspect ratios differ. A partial update cannot resize
                    // the existing texture or discard pixels outside the new mask.
                    texture.set(mask.clone(), egui::TextureOptions::LINEAR);
                }
                *previous = mask;
            }
            shapes.push(Shape::from(
                RectShape::filled(rect.shrink(1.), 13, Color32::WHITE.gamma_multiply(0.22))
                    .with_round_to_pixels(false)
                    .with_texture(texture.id(), Rect::from_min_max(Pos2::ZERO, pos2(1., 1.))),
            ));
        } else {
            self.frost = None;
        }
        painter.set(slot, Shape::Vec(shapes));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use egui::{RawInput, ViewportId, vec2};
    use std::time::Duration;

    #[test]
    fn library_tools_wrap_without_clipping_and_caption_favorite_does_not_select_a_card() {
        use crate::{InterfaceEdit, Job, Manager};
        use std::sync::mpsc;

        let root = tempfile::tempdir().unwrap();
        let (tx, jobs) = mpsc::channel();
        let (_events, rx) = mpsc::channel();
        let mut manager = Manager::with_channels(root.path().into(), tx, rx);
        manager.packs = vec![serde_json::json!({"id":"card","name":"Wallpaper"})].into();
        manager.status = serde_json::json!({"running":true,"packId":"other"});
        manager.filter_wallpapers();
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        ctx.style_mut(|style| style.animation_time = 0.);
        let mut frame = |width, events| {
            ctx.run(
                RawInput {
                    events,
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(width, 540.))),
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| manager.gallery(ui));
                },
            )
        };
        for (width, inline) in [(416., false), (560., false), (840., true), (1060., true)] {
            let output = frame(width, vec![]);
            let bounds = |label: &str| {
                output.shapes.iter().find_map(|shape| match &shape.shape {
                    Shape::Text(t) if t.galley.text() == label => {
                        let r = t.visual_bounding_rect();
                        assert!(shape.clip_rect.contains_rect(r), "{width}: {label} clipped");
                        Some(r)
                    }
                    _ => None,
                }).unwrap_or_else(|| panic!("missing {label} at {width}"))
            };
            let tabs = ["全部", "互动壁纸", "图片", "视频", "喜欢"].map(bounds);
            let tools = ["在线壁纸", "导入", "收起预览"].map(bounds);
            assert_eq!(tools[0].top() < tabs[0].bottom(), inline);
            let globe = output.shapes.iter().find_map(|s| match &s.shape {
                Shape::Circle(c) if (c.radius - 7.).abs() < 0.1 && c.center.x < tools[0].left()
                    && tools[0].left() - c.center.x < 24. => Some(c.center),
                _ => None,
            }).expect("online globe");
            assert!((globe.y - tools[0].center().y).abs() < 1., "online label off axis");
            assert!(tabs.windows(2).all(|pair| pair[0].right() < pair[1].left()));
            assert!(tools.windows(2).all(|pair| pair[0].right() < pair[1].left()));
            if inline {
                assert!(tabs[4].right() < tools[0].left());
            }
        }
        let output = frame(1060., vec![]);
        let cover = output.shapes.iter().find_map(|shape| match &shape.shape {
            Shape::Rect(r) if r.rect.width() > 200.
                && (r.rect.width() * 0.375 - r.rect.height()).abs() < 1. => Some(r.rect),
            _ => None,
        }).unwrap();
        let heart_visible = |output: &egui::FullOutput| {
            output.shapes.iter().any(|s| matches!(&s.shape,
                Shape::Path(path) if path.closed && path.points.len() == 48))
        };
        let move_to = |pos| vec![egui::Event::PointerMoved(pos)];
        assert!(heart_visible(&output));
        let caption = crate::gallery_card::caption(cover).center();
        assert!(heart_visible(&frame(1060., move_to(caption))));
        assert!(heart_visible(&frame(1060., move_to(cover.center()))));
        let heart = crate::gallery_card::caption(cover).right_center() - vec2(56., 0.);
        crate::click_at(&mut |events| frame(1060., events), heart);
        assert!(matches!(
            jobs.try_recv(),
            Ok(Job::SaveInterface(InterfaceEdit::Favorite { id, liked: true })) if id == "card"
        ));
        assert!(jobs.try_recv().is_err());
        assert_eq!(manager.status["packId"], "other");
    }

    #[test]
    fn selection_mask_reuses_one_texture_and_releases_it_when_hidden() {
        let ctx = egui::Context::default();
        let mut frame = SelectionFrame::default();
        let mut render = |mask: Option<Arc<egui::ColorImage>>| {
            ctx.run(RawInput::default(), |ctx| {
                let painter = ctx.debug_painter();
                let slot = painter.add(Shape::Noop);
                let tile = mask.clone().map(|mask| Tile {
                    rect: Rect::from_min_size(Pos2::ZERO, vec2(100., 50.)),
                    cell: Vec2::ZERO,
                    frost: Some(mask),
                });
                frame.paint(&painter, slot, tile, 1, vec2(100., 50.));
            })
        };
        let mask = |c| Arc::new(egui::ColorImage::filled([24, 9], c));
        let first = mask(Color32::GRAY);
        let initial = render(Some(first.clone()));
        let id = initial
            .textures_delta
            .set
            .iter()
            .find(|(_, delta)| delta.image.size() == [24, 9])
            .unwrap()
            .0;
        let stable = render(Some(first));
        assert!(
            stable
                .textures_delta
                .set
                .iter()
                .all(|(other, _)| *other != id)
        );
        let changed = render(Some(mask(Color32::WHITE)));
        assert!(
            changed
                .textures_delta
                .set
                .iter()
                .any(|(other, delta)| { *other == id && delta.pos == Some([0, 0]) })
        );
        assert!(render(None).textures_delta.free.contains(&id));
    }

    #[test]
    fn selecting_different_preview_aspect_ratios_replaces_the_whole_mask() {
        let ctx = egui::Context::default();
        let mut selection = SelectionFrame::default();
        let mut texture_id = None;
        for size in [[24, 9], [9, 9], [24, 9]] {
            let mask = Arc::new(egui::ColorImage::filled(size, Color32::WHITE));
            let output = ctx.run(RawInput::default(), |ctx| {
                let painter = ctx.debug_painter();
                let slot = painter.add(Shape::Noop);
                selection.paint(
                    &painter,
                    slot,
                    Some(Tile {
                        rect: Rect::from_min_size(Pos2::ZERO, vec2(100., 50.)),
                        cell: Vec2::ZERO,
                        frost: Some(mask.clone()),
                    }),
                    1,
                    vec2(100., 50.),
                );
            });
            let id = selection.frost.as_ref().unwrap().1.id();
            if let Some(previous) = texture_id {
                assert_eq!(id, previous);
            }
            texture_id = Some(id);
            let delta = &output
                .textures_delta
                .set
                .iter()
                .find(|(key, _)| *key == id)
                .unwrap()
                .1;
            assert_eq!(
                delta.pos, None,
                "different dimensions require a full upload"
            );
            assert_eq!(delta.image.size(), size);
            assert_eq!(ctx.tex_manager().read().meta(id).unwrap().size, size);
        }
    }

    #[test]
    fn slide_retargets_from_the_in_flight_position_and_stops_repainting() {
        let ctx = egui::Context::default();
        let mut selection = SelectionFrame::default();
        let mut frame = |time, cell| {
            let mut position = Vec2::ZERO;
            let output = ctx.run(
                RawInput {
                    time: Some(time),
                    ..Default::default()
                },
                |ctx| position = selection.follow(ctx, cell, 3),
            );
            (
                position,
                output.viewport_output[&ViewportId::ROOT].repaint_delay,
            )
        };
        let first = Vec2::ZERO;
        let second = vec2(2., 0.);
        let last = vec2(1., 2.);
        assert_eq!(frame(0., first).0, first);
        assert_eq!(frame(0.05, second).0, first);
        let halfway = frame(0.11, second).0;
        assert!(first.x < halfway.x && halfway.x < second.x);
        assert_eq!(frame(0.11, last).0, halfway);
        assert!(frame(0.16, last).0.y > 0.);
        assert_eq!(frame(0.38, last).0, last);
        assert_eq!(frame(0.40, last).1, Duration::MAX);

        ctx.style_mut(|style| style.animation_time = 0.);
        assert_eq!(frame(0.41, first).0, first);
    }
}

/// A critically damped spring moves only the artwork away from the insertion
/// line. The hit rectangles stay fixed, including during Esc and reversal.
#[derive(Clone, Copy, Default)]
struct Insertion {
    position: f32,
    velocity: f32,
    at: f64,
}

impl Insertion {
    fn step(&mut self, now: f64, target: f32) {
        let dt = ((now - self.at) as f32).clamp(0., 0.05);
        self.at = now;
        let omega = 34.;
        let distance = self.position - target;
        let rate = self.velocity + omega * distance;
        let attenuation = (-omega * dt).exp();
        self.position = target + (distance + dt * rate) * attenuation;
        self.velocity = (self.velocity - dt * omega * rate) * attenuation;
        if (self.position - target).abs() < 0.02 && self.velocity.abs() < 0.5 {
            self.position = target;
            self.velocity = 0.;
        }
    }
}

pub fn insertion_offset(ctx: &egui::Context, id: egui::Id, target: f32) -> f32 {
    if ui_style::motion_duration(ctx, 1.) == 0. {
        return 0.;
    }
    let now = ctx.input(|i| i.time);
    let mut motion = ctx.data(|d| d.get_temp::<Insertion>(id));
    if motion.is_none() && target == 0. {
        return 0.;
    }
    let spring = motion.get_or_insert(Insertion {
        at: now,
        ..Default::default()
    });
    spring.step(now, target);
    if spring.position != target || spring.velocity != 0. {
        ctx.request_repaint();
    }
    if spring.position == 0. && target == 0. {
        ctx.data_mut(|d| d.remove::<Insertion>(id));
    } else {
        ctx.data_mut(|d| d.insert_temp(id, *spring));
    }
    spring.position
}
