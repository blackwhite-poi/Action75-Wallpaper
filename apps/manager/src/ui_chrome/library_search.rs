use super::{Icon, focus_outline, paint_icon, ui_style};
use eframe::egui::{self, Rect, Response, Sense, Stroke, StrokeKind, Ui, vec2};

/// The row always owns the same space. Only the field's clip animates,
/// so typing and clearing cannot move adjacent gallery actions.
pub fn library_search(ui: &mut Ui, query: &mut String, width: f32) -> Response {
    let id = ui.make_persistent_id("wallpaper-search");
    let expanded = id.with("open");
    let compact = width < 124.;
    let mut open = ui
        .data(|d| d.get_temp::<bool>(expanded))
        .unwrap_or(!query.is_empty());
    let (row, _) = ui.allocate_exact_size(vec2(width.max(36.), 36.), Sense::hover());
    let lens = Rect::from_min_size(row.min, vec2(36., 36.));
    let mut button = ui
        .interact(lens, id.with("icon"), Sense::click())
        .on_hover_cursor(egui::CursorIcon::PointingHand);
    button.widget_info(|| {
        egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), "搜索壁纸")
    });
    let shortcut = ui.is_enabled()
        && !ui.ctx().wants_keyboard_input()
        && !egui::Popup::is_any_open(ui.ctx())
        && ui.input_mut(|i| i.consume_key(egui::Modifiers::NONE, egui::Key::Slash));
    if shortcut {
        ui.input_mut(|i| {
            i.events
                .retain(|e| !matches!(e,egui::Event::Text(t) if t=="/"))
        });
    }
    let escape = ui.is_enabled()
        && open
        && (ui.memory(|m| m.has_focus(id) || m.had_focus_last_frame(id))
            || !ui.ctx().wants_keyboard_input())
        && ui.input_mut(|i| i.consume_key(egui::Modifiers::NONE, egui::Key::Escape));
    let focus = shortcut || (button.clicked() && !open);
    if escape || button.clicked() && open {
        if !query.is_empty() {
            query.clear();
            button.mark_changed();
        }
        open = false;
        ui.memory_mut(|m| m.surrender_focus(id));
    } else if focus {
        open = true;
    } else if !compact
        && query.is_empty()
        && ui.input(|i| {
            i.pointer.any_pressed() && i.pointer.interact_pos().is_some_and(|p| !row.contains(p))
        })
    {
        open = false;
        ui.memory_mut(|m| m.surrender_focus(id));
    }

    let t = ui_style::animate(ui.ctx(), id.with("reveal"), open && !compact, 0.24);
    let accent = crate::frost::accent(ui);
    let reveal = row.with_max_x(egui::lerp(
        lens.right()..=row.right(),
        ui_style::ease_out(t),
    ));
    if t > 0. {
        let active = focus || ui.memory(|m| m.has_focus(id));
        let dark = ui.visuals().dark_mode;
        let ink = ui.visuals().text_color();
        let border = if active { accent } else { ink };
        let opacity = if active { 0.50 } else { 0.16 };
        ui.painter().rect(
            reveal,
            11,
            ui.visuals().window_fill().gamma_multiply(0.64 * t),
            Stroke::new(1_f32, border.gamma_multiply(opacity * t)),
            StrokeKind::Inside,
        );
        ui.painter().rect_filled(
            reveal.shrink(1.),
            10,
            egui::Color32::WHITE.gamma_multiply(t * if dark { 0.045 } else { 0.22 }),
        );
    } else if button.hovered() || !query.is_empty() {
        ui.painter()
            .rect_filled(lens, 10, accent.gamma_multiply(0.13));
    }
    paint_icon(
        ui,
        Icon::Search,
        lens.center(),
        17.,
        if open || !query.is_empty() {
            accent
        } else {
            ui.visuals().text_color()
        },
    );
    focus_outline(ui, &button);
    let response = if compact && open {
        // Keep the full field accessible even when the toolbar fits only the icon.
        egui::Popup::from_response(&button)
            .open_bool(&mut open)
            .close_behavior(egui::PopupCloseBehavior::CloseOnClickOutside)
            .gap(5.)
            .width(206.)
            .show(|ui| {
                let (area, _) = ui.allocate_exact_size(vec2(198., 34.), Sense::hover());
                field(ui, id, query, area, area, focus, 1.)
            })
            .map(|result| result.inner)
    } else if open {
        let area = row.with_min_x(lens.right());
        Some(field(ui, id, query, area, reveal, focus, t))
    } else {
        None
    };
    let result = if let Some((text, close)) = response {
        if close {
            open = false;
            ui.memory_mut(|m| m.surrender_focus(id));
        }
        text
    } else {
        button
    };
    ui.data_mut(|d| d.insert_temp(expanded, open));
    result
}

fn field(
    ui: &mut Ui,
    id: egui::Id,
    query: &mut String,
    area: Rect,
    reveal: Rect,
    focus: bool,
    t: f32,
) -> (Response, bool) {
    let clear = area.with_min_x(area.right() - 36.);
    let edit = area.with_max_x(clear.left());
    let mut row = ui.new_child(
        egui::UiBuilder::new()
            .max_rect(edit)
            .layout(egui::Layout::left_to_right(egui::Align::Center)),
    );
    row.set_clip_rect(ui.clip_rect().intersect(edit).intersect(reveal));
    row.multiply_opacity(t);
    let mut text = super::input::single(
        &mut row, id,
        egui::TextEdit::singleline(query)
            .layouter(&mut action75_manager::i18n::editable)
            .margin(egui::Margin::symmetric(3, 0))
            .min_size(edit.size())
            .desired_width(f32::INFINITY)
            .frame(false),
        if focus { "" } else { "搜索壁纸" },
    );
    // A click on the magnifier is outside the editor. When the press and
    // release arrive together egui may have cleared focus while building it.
    // During a compact popup's sizing pass the child is temporarily
    // disabled. The trigger already checks the parent before opening.
    if focus {
        text.request_focus();
        row.ctx().request_repaint();
    }
    if t < 0.72 {
        return (text, false);
    }
    let reset = ui
        .interact(clear, id.with("clear"), Sense::click())
        .on_hover_cursor(egui::CursorIcon::PointingHand);
    reset.widget_info(|| {
        egui::WidgetInfo::labeled(egui::WidgetType::Button, ui.is_enabled(), "清空搜索")
    });
    let ink = if reset.hovered() {
        ui.visuals().text_color()
    } else {
        ui.visuals().weak_text_color()
    };
    paint_icon(
        ui,
        Icon::CloseWindow,
        clear.center(),
        16.,
        ink.gamma_multiply(t),
    );
    focus_outline(ui, &reset);
    if reset.clicked() && !query.is_empty() {
        query.clear();
        text.mark_changed();
    }
    (text, reset.clicked())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clicking_the_lens_focuses_the_field_without_a_second_click() {
        for width in [36., 206.] {
            let ctx = egui::Context::default();
            ui_style::install_fonts(&ctx);
            let mut value = String::new();
            let mut draw = |time, events| {
                let mut center = egui::Pos2::ZERO;
                let output = ctx.run(egui::RawInput {
                    time: Some(time), events, ..Default::default()
                }, |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        center = ui.cursor().min + vec2(18.,18.);
                        library_search(ui, &mut value, width);
                    });
                });
                let hint = output.shapes.iter().any(|s| matches!(&s.shape,
                    egui::Shape::Text(t) if t.galley.text() == "搜索壁纸"));
                (center, hint, value.clone())
            };
            let pos = draw(0., vec![]).0;
            let button = |pressed| egui::Event::PointerButton {
                pos, pressed, button: egui::PointerButton::Primary, modifiers: egui::Modifiers::NONE
            };
            draw(0.02, vec![egui::Event::PointerMoved(pos)]);
            draw(0.04, vec![button(true),button(false)]);
            assert!(!draw(0.3, vec![]).1);
            assert_eq!(draw(0.4, vec![egui::Event::Text("夜".into())]).2,"夜","width {width}");
        }
    }

    #[test]
    fn search_shortcut_does_not_reflow_the_row_or_type_slash() {
        for width in [36., 124., 206.] {
            let ctx = egui::Context::default();
            ui_style::install_fonts(&ctx);
            ctx.style_mut(|s| s.animation_time = 0.);
            let mut value = String::new();
            let mut frame = |events| {
                let mut changed = false;
                let mut next_x = 0.;
                let _ = ctx.run(
                    egui::RawInput {
                        events,
                        ..Default::default()
                    },
                    |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| {
                            ui.horizontal(|ui| {
                                changed = library_search(ui, &mut value, width).changed();
                                next_x = ui.cursor().left();
                            });
                        });
                    },
                );
                (next_x, value.clone(), changed)
            };
            let key = |key| egui::Event::Key {
                key,
                physical_key: Some(key),
                pressed: true,
                repeat: false,
                modifiers: egui::Modifiers::NONE,
            };
            let x = frame(vec![]).0;
            assert_eq!(
                frame(vec![key(egui::Key::Slash), egui::Event::Text("/".into())]),
                (x, String::new(), false)
            );
            let _ = frame(vec![]);
            assert_eq!(
                frame(vec![egui::Event::Text("光".into())]),
                (x, "光".into(), true),
                "width {width}"
            );
            assert_eq!(
                frame(vec![key(egui::Key::Escape)]),
                (x, String::new(), true)
            );
            assert_eq!(frame(vec![]), (x, String::new(), false));
        }
    }
}
