//! The editor owns selection, IME and cursor painting. Paint the empty hint
//! only after it has handled this frame's mouse and keyboard focus changes.
use eframe::egui::{self, Id, Response, Stroke, TextEdit, Ui};

pub(crate) fn single(
    ui: &mut Ui,
    id: Id,
    edit: TextEdit<'_>,
    hint: &str,
) -> Response {
    let edit = edit.vertical_align(egui::Align::Center);
    let ink = ui.visuals().text_color();
    let previous = ui.visuals().text_cursor.clone();
    let blink = ui.style().animation_time > 0.;
    // A keyboard shortcut can land mid-way through the native blink cycle.
    let entering = ui.memory(|m| m.has_focus(id) && !m.had_focus_last_frame(id));
    let cursor = &mut ui.visuals_mut().text_cursor;
    cursor.stroke = Stroke::new(1.6_f32, ink);
    cursor.preview = false;
    cursor.blink = blink && !entering;
    cursor.on_duration = 0.70;
    cursor.off_duration = 0.40;
    let out = edit.id(id).show(ui);
    ui.visuals_mut().text_cursor = previous;
    if entering && blink && out.response.has_focus() {
        ui.ctx().request_repaint_after_secs(0.70);
    }
    if out.galley.text().is_empty() && !ui.memory(|m| m.has_focus(id)) && !hint.is_empty() {
        let rect = out.text_clip_rect;
        let font = egui::TextStyle::Body.resolve(ui.style());
        let color = ui.visuals().weak_text_color();
        let painter = ui.painter_at(rect);
        let galley = painter.layout_no_wrap(hint.to_owned(), font, color);
        let origin = egui::pos2(rect.left(), rect.center().y - galley.mesh_bounds.center().y);
        painter.galley(origin, galley, color);
    }
    out.response
}

#[cfg(test)]
mod tests {
    use super::*;
    use egui::{Event, Shape, vec2};

    #[test]
    fn click_exchanges_hint_for_one_centered_caret_and_preserves_typed_text() {
        for dark in [true, false] {
            let ctx = egui::Context::default();
            ctx.set_visuals(if dark { egui::Visuals::dark() } else { egui::Visuals::light() });
            crate::ui_style::install_fonts(&ctx);
            let mut value = String::new();
            let id = Id::new("input-focus-test");
            let mut draw = |time, events| {
                let mut area = egui::Rect::NOTHING;
                let out = ctx.run(egui::RawInput { time:Some(time), events, ..Default::default() }, |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        area = single(ui, id, TextEdit::singleline(&mut value)
                            .layouter(&mut action75_manager::i18n::editable)
                            .min_size(vec2(190., 36.)), "Placeholder").rect;
                    });
                });
                let mut hint = false;
                let mut carets = 0;
                for item in out.shapes {
                    match item.shape {
                        Shape::Text(t) if t.galley.text() == "Placeholder" => {
                            hint = true;
                            assert!((t.visual_bounding_rect().center().y - area.center().y).abs() < 1.1);
                        }
                        Shape::LineSegment { points, stroke } if stroke.width > 1.5
                            && points[0].x == points[1].x && points[1].y - points[0].y > 8. => {
                            carets += 1;
                            assert!(((points[0].y + points[1].y) * 0.5 - area.center().y).abs() < 1.1);
                        }
                        _ => {}
                    }
                }
                (area, hint, carets, value.clone())
            };
            let (area, hint, carets, _) = draw(0., vec![]);
            assert!(hint && carets == 0);
            let pos = area.center();
            let press = |pressed| Event::PointerButton { pos, pressed,
                button:egui::PointerButton::Primary, modifiers:egui::Modifiers::NONE };
            draw(0.01, vec![Event::PointerMoved(pos)]);
            draw(0.02, vec![press(true)]);
            assert_eq!(draw(0.03, vec![press(false)]), (area, false, 1, String::new()));
            assert_eq!(draw(0.81, vec![]), (area, false, 0, String::new()));
            assert_eq!(draw(1.22, vec![]), (area, false, 1, String::new()));
            ctx.memory_mut(|m| m.surrender_focus(id));
            assert!(draw(1.25, vec![]).1);
            ctx.memory_mut(|m| m.request_focus(id));
            let typed = draw(1.28, vec![Event::Text("花海".into())]);
            assert_eq!(typed.3, "花海");
            ctx.memory_mut(|m| m.surrender_focus(id));
            assert_eq!(draw(1.31, vec![]), (area, false, 0, "花海".into()));
        }
    }
}
