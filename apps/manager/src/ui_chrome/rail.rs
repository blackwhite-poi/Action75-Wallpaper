use super::{Icon, paint_icon, ui_style};
use eframe::egui::{self, FontId, Rect, Response, Sense, Stroke, StrokeKind, Ui, vec2};

/// Center all five tools as one group, including during a rail reveal.
pub fn navigation_slots(rail: Rect) -> [Rect; crate::NAVIGATION.len()] {
    let scale = (rail.width() / 88.).min(rail.height() / 440.);
    let size = vec2((rail.width() - 12.).min(72.), 64. * scale);
    // Only compress the gaps if the available height falls below the window minimum.
    let step = (rail.height() / (crate::NAVIGATION.len() + 1) as f32).min(112.);
    let middle = (crate::NAVIGATION.len() - 1) as f32 * 0.5;
    std::array::from_fn(|index| {
        let center = rail.center() + vec2(0., (index as f32 - middle) * step);
        Rect::from_center_size(center, size)
    })
}

pub fn navigation(
    ui: &mut Ui,
    name: &'static str,
    glyph: Icon,
    selected: bool,
    enabled: bool,
    rect: Rect,
) -> Response {
    let mut row = ui.new_child(egui::UiBuilder::new().max_rect(rect));
    if !enabled {
        row.disable();
    }
    let ui = &mut row;
    let response = ui.interact(rect, egui::Id::new(("nav-tab", name)), Sense::click());
    response.widget_info(|| {
        egui::WidgetInfo::selected(
            egui::WidgetType::SelectableLabel,
            ui.is_enabled(),
            selected,
            name,
        )
    });
    let focused = response.has_focus();
    let hover = ui_style::animate(
        ui.ctx(),
        response.id.with("hover"),
        ui.is_enabled() && (response.hovered() || focused),
        0.19,
    );
    let press = ui_style::animate(
        ui.ctx(),
        response.id.with("down"),
        response.is_pointer_button_down_on(),
        0.09,
    );
    // Animate only the endpoints. Moving between distant slots
    // should not briefly turn every intermediate icon into a selection.
    let amount = ui_style::animate(ui.ctx(), response.id.with("active"), selected, 0.19);
    ui_style::nav_wash(ui, rect, hover * (1. - amount));
    let ink = ui.visuals().text_color();
    let quiet = ui_style::mix(ink, ui.visuals().weak_text_color(), 0.42);
    let idle = ui_style::mix(quiet, ink, hover);
    let color = ui_style::mix(idle, crate::frost::accent(ui), amount);
    let scale = rect.height() / 64.;
    let lift = (10. * scale).max(8.);
    let icon_size = (22. * scale).clamp(19., 22.) - press * 1.1;
    paint_icon(
        ui,
        glyph,
        rect.center() - vec2(0., lift * hover),
        icon_size,
        color,
    );
    // The label has no layout footprint or separate hover target. Its
    // opacity trails the icon slightly, avoiding collisions on reversal.
    let opacity = ui_style::smooth(((hover - 0.16) / 0.84).clamp(0., 1.));
    if opacity > 0. {
        let title = action75_manager::i18n::tr(name);
        let label: &str = if action75_manager::i18n::english() {
            match glyph {
                Icon::Calibration => "Keys",
                Icon::Devices => "Devices",
                Icon::Performance => "Monitor",
                _ => &title,
            }
        } else {
            &title
        };
        let size = (rect.width() / 5.5).clamp(11., 12.);
        let text_ink = color.gamma_multiply(opacity);
        let mut text =
            ui.painter()
                .layout_no_wrap(label.to_owned(), FontId::proportional(size), text_ink);
        if text.size().x > rect.width() - 3. {
            let fit = size * (rect.width() - 3.) / text.size().x;
            text =
                ui.painter()
                    .layout_no_wrap(label.to_owned(), FontId::proportional(fit), text_ink);
        }
        let middle = rect.center() + vec2(0., (13. * scale).max(11.) + 3. * (1. - hover));
        ui.painter()
            .galley(middle - text.size() * 0.5, text, text_ink);
    }
    if focused {
        ui.painter().rect_stroke(
            rect.shrink(1.),
            (rect.height() * 0.25) as u8,
            Stroke::new(1.2_f32, crate::frost::accent(ui)),
            StrokeKind::Inside,
        );
    }
    response.on_hover_cursor(egui::CursorIcon::PointingHand)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn navigation_centers_the_group_with_wide_even_gaps() {
        assert_eq!(
            crate::NAVIGATION.map(|(_, name, _)| name),
            ["壁纸库", "键位校准", "设备与输出", "性能监控", "设置"],
        );
        for (w, h) in [
            (1080., 680.),
            (1280., 800.),
            (1380., 880.),
            (1920., 1080.),
            (2560., 1440.),
        ] {
            let rail_width = crate::frost::rail_width(vec2(w, h)) * crate::frost::RAIL_FRACTION;
            let rail = Rect::from_min_size(egui::pos2(-18.5, 7.25), vec2(rail_width, h));
            let tiles = navigation_slots(rail);
            assert!(
                tiles
                    .iter()
                    .all(|r| rail.contains_rect(*r) && r.height() >= 48.)
            );
            assert!((tiles[2].center() - rail.center()).length() < 0.001);
            let top = tiles[0].top() - rail.top();
            let bottom = rail.bottom() - tiles[4].bottom();
            assert!((top - bottom).abs() < 0.001);
            for pair in tiles.windows(2) {
                assert!((pair[1].center().y - pair[0].center().y - 112.).abs() < 0.001);
                assert!((pair[1].top() - pair[0].bottom() - 58.).abs() < 0.5);
            }
        }
    }

    #[test]
    fn short_rails_reduce_spacing_without_clipping_targets() {
        let rail = Rect::from_min_size(egui::pos2(8., 8.), vec2(74., 440.));
        let slots = navigation_slots(rail);
        assert!(slots.iter().all(|slot| rail.contains_rect(*slot)));
        assert!(slots.windows(2).all(|pair| pair[1].top() - pair[0].bottom() >= 8.));
        assert!((slots[2].center() - rail.center()).length() < 0.001);
    }

    #[test]
    fn keyboard_activation_targets_each_navigation_tool() {
        let ctx = egui::Context::default();
        let slots = navigation_slots(Rect::from_min_size(egui::Pos2::ZERO, vec2(74., 680.)));
        let draw = |events| {
            let mut activated = Vec::new();
            let _ = ctx.run(egui::RawInput { events, ..Default::default() }, |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    for ((tab, label, icon), slot) in crate::NAVIGATION.into_iter().zip(slots) {
                        if navigation(ui, label, icon, tab == 0, true, slot).clicked() {
                            activated.push(tab);
                        }
                    }
                });
            });
            activated
        };
        assert!(draw(vec![]).is_empty());
        for (tab, label, _) in crate::NAVIGATION {
            ctx.memory_mut(|m| m.request_focus(egui::Id::new(("nav-tab", label))));
            let enter = |pressed| egui::Event::Key {
                key: egui::Key::Enter,
                physical_key: None,
                pressed,
                repeat: false,
                modifiers: egui::Modifiers::NONE,
            };
            assert_eq!(draw(vec![enter(true), enter(false)]), vec![tab]);
        }
    }

    #[test]
    fn wide_labels_fit_compact_rail_at_fractional_scales() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        ctx.style_mut(|s| s.animation_time = 0.);
        for width in [72., 74., 76., 88.] {
            let rail = Rect::from_min_size(egui::pos2(8., 8.), vec2(width, 680.));
            let slot = navigation_slots(rail)[2];
            for scale in [1., 1.25, 1.5, 2.] {
                let frame = || {
                    let mut input = egui::RawInput::default();
                    input
                        .viewports
                        .get_mut(&egui::ViewportId::ROOT)
                        .unwrap()
                        .native_pixels_per_point = Some(scale);
                    input.events.push(egui::Event::PointerMoved(slot.center()));
                    ctx.run(input, |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| {
                            navigation(ui, "设备与输出", Icon::Devices, true, true, slot);
                        });
                    })
                };
                let _ = frame();
                let out = frame();
                let text = out
                    .shapes
                    .iter()
                    .find_map(|s| match &s.shape {
                        egui::Shape::Text(t) => Some(t.galley.rect.translate(t.pos.to_vec2())),
                        _ => None,
                    })
                    .expect("inline label");
                assert!(slot.contains_rect(text), "slot {slot:?}, text {text:?}");
                assert!(text.top() >= slot.center().y, "text should sit below icon");
            }
        }
    }

    #[test]
    fn label_only_follows_the_pointer_without_moving_the_target() {
        let ctx = egui::Context::default();
        let slot = Rect::from_min_size(egui::pos2(20., 20.), vec2(72., 64.));
        let frame = |time, pos| {
            let output = ctx.run(
                egui::RawInput {
                    time: Some(time),
                    events: vec![egui::Event::PointerMoved(pos)],
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        let response =
                            navigation(ui, "设备与输出", Icon::Devices, true, true, slot);
                        assert_eq!(response.rect, slot);
                    });
                },
            );
            output
                .shapes
                .iter()
                .any(|s| matches!(s.shape, egui::Shape::Text(_)))
        };
        let outside = slot.max + vec2(40., 40.);
        assert!(!frame(0., outside));
        let _ = frame(0.01, slot.center());
        assert!(frame(0.35, slot.center()));
        let _ = frame(0.40, outside);
        assert!(!frame(0.80, outside));
    }
}
