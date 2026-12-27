#[cfg(test)]
use action75_manager::PercentScale;
use action75_manager::{Settings, single_color_hue_visible};
use eframe::egui::{self, Align, Color32, RichText};

pub fn slider_row(
    ui: &mut egui::Ui,
    label: &str,
    value: String,
    add_slider: impl FnOnce(&mut egui::Ui) -> (egui::Response, f32),
) -> egui::Response {
    // Advanced controls inherit the panel style, but their indent reduces the row width.
    let width = ui.available_width();
    let size = if width < 200. { 13. } else { 14. };
    let (label_id, response, fraction) = ui
        .scope(|ui| {
            ui.spacing_mut().item_spacing.y = 2.;
            let label_id = ui
                .horizontal(|ui| {
                    ui.with_layout(egui::Layout::right_to_left(Align::Center), |ui| {
                        ui.add(egui::Label::new(RichText::new(value).size(size)).wrap());
                        ui.with_layout(egui::Layout::left_to_right(Align::Center), |ui| {
                            let ink = crate::ui_style::mix(
                                ui.visuals().text_color(),
                                ui.visuals().weak_text_color(),
                                0.48,
                            );
                            ui.add(egui::Label::new(RichText::new(label).size(size).color(ink)).wrap())
                                .id
                        })
                        .inner
                    })
                    .inner
                })
                .inner;
            // Keep egui's full hit area, keyboard controls, smart aim and step handling.
            // Only replace the paint so the thumb can be smaller than its hit area.
            ui.spacing_mut().slider_width = width;
            ui.spacing_mut().interact_size.y = 22.;
            ui.set_opacity(0.);
            let (response, fraction) = add_slider(ui);
            (label_id, response, fraction)
        })
        .inner;
    if ui.is_rect_visible(response.rect) {
        paint_slider(ui, &response, fraction);
    }
    response.labelled_by(label_id)
}

pub(crate) fn paint_slider(ui: &egui::Ui, response: &egui::Response, fraction: f32) {
    use crate::ui_style::{self, mix};
    use egui::{Stroke, pos2, vec2};
    let rect = response.rect;
    // Match the native circular slider's end stops in egui 0.33.
    let inset = (rect.height() / 2.5).min(rect.width() * 0.5);
    let center = pos2(
        egui::lerp(rect.left() + inset..=rect.right() - inset, fraction.clamp(0., 1.)),
        rect.center().y,
    );
    let engaged = response.enabled()
        && (response.hovered() || response.is_pointer_button_down_on() || response.has_focus());
    let t = ui_style::animate(ui.ctx(), response.id.with("accent"), engaged, ui_style::FEEDBACK);
    let accent = crate::frost::accent(ui);
    let dark = ui.visuals().dark_mode;
    let (rail, fill, thumb) = if dark {
        (
            Color32::from_white_alpha(45),
            Color32::from_rgb(201, 202, 216),
            Color32::from_gray(248),
        )
    } else {
        (
            Color32::from_black_alpha(36),
            Color32::from_rgb(91, 99, 117),
            Color32::from_rgb(54, 62, 78),
        )
    };
    let p = ui.painter();
    let track = egui::Rect::from_center_size(rect.center(), vec2(rect.width(), 3.));
    p.rect_filled(track, 2, rail);
    let resting = crate::frost::light(ui.ctx()).map_or(0., |(_, strength)| strength * 0.62);
    let end = mix(fill, accent, egui::lerp(resting..=1., t));
    let start = mix(end, if dark { Color32::from_gray(94) } else { Color32::WHITE }, 0.26);
    let mut gradient = egui::Mesh::default();
    for (point, color) in [
        (track.left_top(), start), (track.left_bottom(), start),
        (pos2(center.x, track.top()), end), (pos2(center.x, track.bottom()), end)
    ] { gradient.colored_vertex(point, color); }
    gradient.add_triangle(0,1,2);
    gradient.add_triangle(2,1,3);
    p.add(gradient);
    if t > 0. {
        p.circle_filled(center, 10., accent.gamma_multiply(0.18 * t));
    }
    p.circle_filled(center + vec2(0., 1.), 6.5, Color32::from_black_alpha(38));
    p.circle_filled(center, 6., mix(thumb, accent, egui::lerp(resting * 0.48..=1., t)));
    p.circle_stroke(center, 5.7, Stroke::new(0.7_f32, Color32::from_white_alpha(118)));
    p.circle_filled(center + vec2(-1., -1.6), 3.9, Color32::from_white_alpha(if dark {91} else {21}));
}

pub fn slider_reset(ui: &egui::Ui, response: &egui::Response) -> bool {
    // Slider senses drags, so a tap can arrive as a drag release. egui's
    // pointer double-click count is global, even across different controls.
    if !response.enabled() || !response.contains_pointer() || !(response.drag_stopped() || response.clicked())
    {
        return false;
    }
    let Some((now, pos, double)) = ui.input(|i| {
        let primary = egui::PointerButton::Primary;
        i.pointer.button_clicked(primary).then_some((
            i.time,
            i.pointer.interact_pos()?,
            i.pointer.button_double_clicked(primary),
        ))
    }) else {
        return false;
    };
    let (delay, distance) = ui.ctx().options(|o| {
        (
            o.input_options.max_double_click_delay,
            o.input_options.max_click_dist,
        )
    });
    let key = response.id.with("last-primary-tap");
    ui.data_mut(|d| {
        let previous = d.remove_temp::<(f64, egui::Pos2)>(key);
        if double
            && previous.is_some_and(|(time, point)| now - time < delay && pos.distance(point) <= distance)
        {
            return true;
        }
        d.insert_temp(key, (now, pos));
        false
    })
}

pub fn slider_edited(ui: &egui::Ui, response: &egui::Response) -> bool {
    response.changed()
        && response.enabled()
        && (response.dragged()
            || response.is_pointer_button_down_on()
            || response.clicked()
            || (response.has_focus()
                && ui.input(|i| {
                    i.key_pressed(egui::Key::ArrowLeft) || i.key_pressed(egui::Key::ArrowRight)
                })))
}

#[cfg(test)]
pub fn slider(
    ui: &mut egui::Ui,
    label: &str,
    factor: &mut f32,
    scale: PercentScale,
) -> egui::Response {
    let mut percent = scale.percent(*factor);
    let response = slider_row(ui, label, format!("{percent:.0}"), |ui| {
        let response = ui.add(
            egui::Slider::new(&mut percent, 0.0..=100.0)
                .show_value(false)
                .step_by(1.0),
        );
        (response, percent / 100.)
    });
    if response.changed() {
        *factor = scale.factor(percent);
    }
    ui.add_space(8.);
    response
}
pub fn single_color_hue(
    ui: &mut egui::Ui,
    settings: &mut Settings,
) -> Option<(egui::Response, bool)> {
    if !single_color_hue_visible(settings) {
        return None;
    }
    let c = settings.palette_colors[0];
    let mut hsv = egui::ecolor::Hsva::from(Color32::from_rgb(c[0], c[1], c[2]));
    let mut degrees = hsv.h * 360.;
    let response = slider_row(ui, "色相", format!("{degrees:.0}°"), |ui| {
        let response = ui.add(
            egui::Slider::new(&mut degrees, 0.0..=360.0)
                .show_value(false)
                .step_by(1.),
        );
        (response, degrees / 360.)
    });
    let edited = slider_edited(ui, &response);
    if edited {
        hsv.h = (degrees / 360.).rem_euclid(1.);
        let c = Color32::from(hsv).to_array();
        settings.palette_colors[0] = [c[0], c[1], c[2]];
        settings.hue = 0.;
    }
    Some((response, edited))
}

#[cfg(test)]
mod tests {
    use super::*;
    use egui::{Event, Modifiers, PointerButton, Pos2, RawInput, Rect, vec2};
    fn frame(
        ctx: &egui::Context,
        factor: &mut f32,
        scale: PercentScale,
        events: Vec<Event>,
    ) -> Rect {
        let mut rect = Rect::NOTHING;
        let _ = ctx.run(
            RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(500., 350.))),
                events,
                ..Default::default()
            },
            |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    ui.set_width(260.);
                    rect = slider(ui, "Brightness", factor, scale).rect;
                });
            },
        );
        rect
    }
    #[test]
    fn real_percent_sliders_reach_zero_and_maximum() {
        for (scale, max) in [
            (PercentScale::Brightness, 4.),
            (PercentScale::Saturation, 2.5),
            (PercentScale::Intensity, 3.),
        ] {
            let ctx = egui::Context::default();
            let mut factor = 1.;
            let rect = frame(&ctx, &mut factor, scale, vec![]);
            for (x, expected) in [(rect.left() + 1., 0.), (rect.right() - 1., max)] {
                let pos = Pos2::new(x, rect.center().y);
                frame(&ctx, &mut factor, scale, vec![Event::PointerMoved(pos)]);
                frame(
                    &ctx,
                    &mut factor,
                    scale,
                    vec![Event::PointerButton {
                        pos,
                        button: PointerButton::Primary,
                        pressed: true,
                        modifiers: Modifiers::NONE,
                    }],
                );
                frame(
                    &ctx,
                    &mut factor,
                    scale,
                    vec![Event::PointerButton {
                        pos,
                        button: PointerButton::Primary,
                        pressed: false,
                        modifiers: Modifiers::NONE,
                    }],
                );
                assert!(
                    (factor - expected).abs() < 1e-5,
                    "{scale:?}: {factor} != {expected}"
                );
            }
        }
    }
    #[test]
    fn hue_widget_hidden_for_original_and_multiple_colors() {
        let ctx = egui::Context::default();
        let mut settings = Settings::default();
        for (palette, colors, visible) in [
            ("original", vec![[255, 0, 0]], false),
            ("custom", vec![[255, 0, 0], [0, 255, 0]], false),
            ("candy", vec![[255, 0, 0]], false),
            ("custom", vec![[255, 0, 0]], true),
        ] {
            settings.palette = palette.into();
            settings.palette_colors = colors;
            let mut shown = false;
            let output = ctx.run(RawInput::default(), |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    shown = single_color_hue(ui, &mut settings).is_some();
                });
            });
            assert_eq!(shown, visible);
            if !visible {
                assert!(!output.shapes.iter().any(
                    |s| matches!(&s.shape,egui::Shape::Text(t)if t.galley.job.text.contains("色相"))
                ));
            }
        }
    }
    #[test]
    fn single_hue_slider_changes_absolute_rgb_and_clears_legacy_hue() {
        fn draw(ctx: &egui::Context, settings: &mut Settings, events: Vec<Event>) -> Rect {
            let mut rect = Rect::NOTHING;
            let _ = ctx.run(
                RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(500., 350.))),
                    events,
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        rect = single_color_hue(ui, settings).unwrap().0.rect;
                    });
                },
            );
            rect
        }
        let ctx = egui::Context::default();
        let mut settings = Settings::default();
        settings.palette = "custom".into();
        settings.palette_colors = vec![[255, 0, 0]];
        settings.hue = 75.;
        settings.brightness = 4.;
        settings.intensity = 0.8;
        settings.scale = 1.2;
        let rect = draw(&ctx, &mut settings, vec![]);
        let pos = rect.center();
        draw(&ctx, &mut settings, vec![Event::PointerMoved(pos)]);
        draw(
            &ctx,
            &mut settings,
            vec![Event::PointerButton {
                pos,
                button: PointerButton::Primary,
                pressed: true,
                modifiers: Modifiers::NONE,
            }],
        );
        draw(
            &ctx,
            &mut settings,
            vec![Event::PointerButton {
                pos,
                button: PointerButton::Primary,
                pressed: false,
                modifiers: Modifiers::NONE,
            }],
        );
        let c = settings.palette_colors[0];
        assert!(c[0] < 5 && c[1] > 250 && c[2] > 250);
        assert_eq!(settings.hue, 0.);
        assert_eq!(
            (settings.brightness, settings.intensity, settings.scale),
            (4., 0.8, 1.2)
        );
    }
}
