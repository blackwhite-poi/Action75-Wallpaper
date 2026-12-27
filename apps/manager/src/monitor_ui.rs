pub mod guide;
pub mod layout;
use crate::ui_style;
use eframe::egui::{self, Align2, FontId, Rect, Sense, Stroke, StrokeKind, pos2, vec2};
use serde_json::{Value, json};

pub fn selection_key(monitor: &Value) -> Option<&str> {
    if monitor["primary"] == true {
        return None;
    }
    let device = monitor["device"].as_str().filter(|name| !name.is_empty())?;
    match monitor.get("monitorIdentity") {
        Some(identity) => identity.as_str().filter(|path| !path.is_empty()),
        None => Some(device),
    }
}

pub fn keyboard_resolution(m: &Value) -> bool {
    selection_key(m).is_some() && m["width"] == 1920 && m["height"] == 720
}

pub fn same_choice(a: &Value, b: &Value) -> bool {
    selection_key(a).is_some()
        && selection_key(a) == selection_key(b)
        && a["width"] == b["width"]
        && a["height"] == b["height"]
}

// Project the complete virtual desktop into one viewport. In particular, a
// display to the left of or above the primary has a negative Windows origin.
fn project(monitors: &[Value], viewport: Rect) -> Option<Vec<Rect>> {
    let mut screens = Vec::with_capacity(monitors.len());
    let mut desktop = Rect::NOTHING;
    for m in monitors {
        let screen = Rect::from_min_size(
            pos2(m["x"].as_i64()? as f32, m["y"].as_i64()? as f32),
            vec2(m["width"].as_u64()? as f32, m["height"].as_u64()? as f32),
        );
        if !screen.is_positive() || screens.iter().any(|&r| screen.intersect(r).is_positive()) {
            // Missing or mirrored positions must not create ambiguous hit targets.
            return None;
        }
        desktop = desktop.union(screen);
        screens.push(screen);
    }
    if !desktop.is_positive() || !viewport.is_positive() {
        return None;
    }
    let scale = (viewport.width() / desktop.width()).min(viewport.height() / desktop.height());
    for rect in &mut screens {
        let center = viewport.center() + (rect.center() - desktop.center()) * scale;
        *rect = Rect::from_center_size(center, rect.size() * scale);
    }
    Some(screens)
}

fn role(m: &Value) -> &'static str {
    if m["primary"] == true {
        "主屏 · 锁定"
    } else if selection_key(m).is_none() {
        "无法识别"
    } else if m["selected"] == true {
        "键盘副屏 · 当前输出"
    } else if keyboard_resolution(m) {
        "键盘副屏候选"
    } else {
        "扩展屏"
    }
}

fn screen(ui: &egui::Ui, rect: Rect, m: &Value, index: usize, compact: bool) -> bool {
    let key = selection_key(m);
    let selected = key.is_some() && m["selected"] == true;
    let enabled = key.is_some() && !selected;
    let id = ui
        .id()
        .with(("display-map", key, m["device"].as_str(), index));
    let sense = if enabled {
        Sense::click()
    } else {
        Sense::hover()
    };
    let response = ui.interact(rect, id, sense);
    let resolution = format!("{} × {}", m["width"], m["height"]);
    let name = role(m);
    let label = format!("{name} · {resolution}");
    response.widget_info(|| {
        egui::WidgetInfo::selected(
            egui::WidgetType::SelectableLabel,
            enabled && ui.is_enabled(),
            selected,
            &label,
        )
    });
    let hover = ui_style::animate(
        ui.ctx(),
        id.with("hover"),
        enabled && (response.hovered() || response.has_focus()),
        ui_style::FEEDBACK,
    );
    let active = ui_style::animate(ui.ctx(), id.with("active"), selected, ui_style::PAGE);
    let p = ui.painter();
    let v = ui.visuals();
    let ink = v.text_color();
    let muted = v.weak_text_color();
    p.rect_filled(rect, 4, v.window_fill);
    let amount = active.max(0.55 * hover);
    if amount > 0. {
        p.rect_filled(rect, 4, v.selection.bg_fill.gamma_multiply(amount));
    }
    if m["primary"] == true {
        // Fine hatching keeps the locked monitor distinct in both themes.
        let hatch = p.with_clip_rect(rect.shrink(2.));
        for x in (0..(rect.width() + rect.height()) as usize).step_by(10) {
            let from = rect.left_bottom() + vec2(x as f32, 0.);
            hatch.line_segment(
                [from, from - vec2(rect.height(), rect.height())],
                Stroke::new(1_f32, muted.gamma_multiply(0.09)),
            );
        }
    }
    p.rect_stroke(
        rect,
        4,
        Stroke::new(
            1. + active,
            ink.gamma_multiply(0.23 + 0.65 * active.max(hover)),
        ),
        StrokeKind::Inside,
    );
    if active > 0. {
        let y = rect.bottom() - 1.;
        let half = rect.width().min(22.) * 0.5 * active;
        p.hline(
            rect.center().x - half..=rect.center().x + half,
            y,
            Stroke::new(2_f32, ink),
        );
    }
    let color = if key.is_some() { ink } else { muted };
    let text = |y, label: &str, size, color| {
        p.text(
            rect.center() + vec2(0., y),
            Align2::CENTER_CENTER,
            label,
            FontId::proportional(size),
            color,
        );
    };
    if compact {
        text(0., &(index + 1).to_string(), 13., color);
    } else if rect.height() < 44. || rect.width() < 108. {
        text(-7., if selected { "键盘副屏" } else { name }, 11., color);
        text(7., &resolution, 10.5, muted);
    } else {
        text(
            -9.,
            if selected && rect.width() < 136. {
                "键盘副屏"
            } else {
                name
            },
            13.,
            color,
        );
        text(9., &resolution, 12., muted);
    }
    let response = response.on_hover_ui(|ui| {
        if m["primary"] == true {
            ui.label("主屏不可作为键盘副屏");
        } else if key.is_none() {
            ui.label("无法识别此屏幕，请重新连接后刷新设备");
        } else if enabled {
            ui.label(format!("选择为壁纸输出 · {label}"));
        } else {
            ui.label(label);
        }
    });
    enabled
        && response
            .on_hover_cursor(egui::CursorIcon::PointingHand)
            .clicked()
}

fn paint_grid(ui: &egui::Ui, area: Rect) {
    let v = ui.visuals();
    let base = if v.dark_mode {
        egui::Color32::from_black_alpha(98)
    } else {
        egui::Color32::from_white_alpha(151)
    };
    ui.painter().rect(
        area,
        16,
        base,
        Stroke::new(1_f32, v.weak_text_color().gamma_multiply(0.15)),
        StrokeKind::Inside,
    );

    // Batch the quiet alignment dots into one mesh, drawn only while visible.
    let mut mesh = egui::Mesh::default();
    let dot = v.weak_text_color().gamma_multiply(0.30);
    for y in (10..(area.height() - 8.) as usize).step_by(20) {
        for x in (10..(area.width() - 8.) as usize).step_by(20) {
            let pt = area.min + vec2(x as f32, y as f32);
            mesh.add_colored_rect(Rect::from_center_size(pt, vec2(1.4, 1.4)), dot);
        }
    }
    ui.painter().add(mesh);
}

/// Only return an explicit choice. The manager still validates the physical
/// identity and confirms non-keyboard resolutions through its usual path.
pub fn topology(ui: &mut egui::Ui, monitors: &[Value], layout: layout::Layout) -> Option<Value> {
    if monitors.is_empty() {
        ui.weak("暂无显示器信息");
        return None;
    }
    let height = (ui.ctx().content_rect().height() - 416.)
        .min(ui.available_width() * 0.62)
        .clamp(202., 460.);
    let size = vec2(ui.available_width(), height);
    let viewport = Rect::from_min_size(egui::Pos2::ZERO, size).shrink(20.);
    if layout == layout::Layout::Overlap && guide::conflict_map(ui, monitors, size) {
        // Only rows may be clicked when two hit regions intersect.
        if monitors
            .iter()
            .any(|m| selection_key(m).is_some() && m["selected"] != true)
        {
            return ui
                .collapsing("选择其他输出屏幕", |ui| {
                    let mut choice = None;
                    for m in monitors {
                        if show(ui, m, None).clicked() && m["selected"] != true {
                            choice = Some(m.clone());
                        }
                    }
                    choice
                })
                .body_returned
                .flatten();
        }
        return None;
    }
    let mut choice = None;
    let mut numbered = false;
    if let Some(rects) = project(monitors, viewport)
        && rects.iter().all(|r| r.width() >= 30. && r.height() >= 30.)
    {
        let (area, _) = ui.allocate_exact_size(size, Sense::hover());
        numbered = rects.iter().any(|r| r.width() < 91. || r.height() < 37.);
        if ui.is_rect_visible(area) {
            paint_grid(ui, area);
            let rects: Vec<_> = rects
                .into_iter()
                .map(|r| r.translate(area.min.to_vec2()))
                .collect();
            guide::envelope(ui, layout, monitors, &rects);
            for (i, (m, rect)) in monitors.iter().zip(rects).enumerate() {
                let rect = rect.shrink(1.5);
                if screen(ui, rect, m, i, numbered) {
                    choice = Some(m.clone());
                }
            }
        }
        if !numbered {
            return choice;
        }
    }
    // Provide full-sized, readable controls for dense layouts and old players.
    for (i, m) in monitors.iter().enumerate() {
        if show(ui, m, numbered.then_some(i + 1)).clicked() && m["selected"] != true {
            choice = Some(m.clone());
        }
    }
    choice
}

fn show(ui: &mut egui::Ui, monitor: &Value, number: Option<usize>) -> egui::Response {
    let primary = monitor["primary"] == true;
    let key = selection_key(monitor);
    let name = monitor["label"].as_str().unwrap_or("显示器");
    let mut label = if primary {
        format!("{name} · 不可作为键盘副屏")
    } else if key.is_none() {
        format!("{name} · 无法识别此屏幕，请重新连接后刷新设备")
    } else if monitor["selected"] == true {
        format!("{name} · 当前输出")
    } else {
        name.to_owned()
    };
    if let Some(number) = number {
        label = format!("{number}   {label}");
    }
    ui.push_id((monitor["device"].as_str().unwrap_or(name), key), |ui| {
        ui.add_enabled_ui(key.is_some() && monitor["selected"] != true, |ui| {
            ui.selectable_label(monitor["selected"] == true, label)
        })
        .inner
    })
    .inner
}

pub fn selection_request(monitor: &Value) -> Option<Value> {
    selection_key(monitor)?;
    let mut settings = json!({"monitorDevice":monitor["device"]});
    if let Some(identity) = monitor.get("monitorIdentity") {
        settings["monitorIdentity"] = identity.clone();
    }
    Some(json!({"action":"setSettings","settings":settings}))
}

#[cfg(test)]
mod tests {
    use super::*;
    use egui::{Event, Modifiers, PointerButton, Pos2, RawInput, Rect, vec2};

    fn frame(ctx: &egui::Context, monitor: &Value, events: Vec<Event>) -> (Rect, Option<Value>) {
        let mut rect = Rect::NOTHING;
        let mut request = None;
        let _ = ctx.run(
            RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(600., 320.))),
                events,
                ..Default::default()
            },
            |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    rect = ui
                        .scope(|ui| {
                            request = topology(
                                ui,
                                std::slice::from_ref(monitor),
                                layout::Layout::Unknown,
                            )
                            .and_then(|choice| selection_request(&choice));
                        })
                        .response
                        .rect;
                });
            },
        );
        (rect, request)
    }

    fn click_monitor(monitor: &Value) -> Option<Value> {
        let ctx = egui::Context::default();
        let p = frame(&ctx, monitor, vec![]).0.center();
        frame(&ctx, monitor, vec![Event::PointerMoved(p)]);
        let down = frame(
            &ctx,
            monitor,
            vec![Event::PointerButton {
                pos: p,
                button: PointerButton::Primary,
                pressed: true,
                modifiers: Modifiers::NONE,
            }],
        )
        .1;
        let up = frame(
            &ctx,
            monitor,
            vec![Event::PointerButton {
                pos: p,
                button: PointerButton::Primary,
                pressed: false,
                modifiers: Modifiers::NONE,
            }],
        )
        .1;
        down.or(up)
    }

    #[test]
    fn actual_primary_row_click_never_emits_monitor_request() {
        for selected in [false, true] {
            assert!(
                click_monitor(&json!({"device":"DISPLAY1","label":"Primary",
                "primary":true,"selected":selected}))
                .is_none()
            );
        }
    }

    #[test]
    fn actual_secondary_row_click_emits_its_device_only() {
        assert_eq!(
            click_monitor(&json!({"device":"DISPLAY2","label":"Action75",
                "primary":false,"selected":false})),
            Some(json!({"action":"setSettings","settings":{"monitorDevice":"DISPLAY2"}}))
        );
    }

    #[test]
    fn identified_monitor_click_carries_the_physical_identity() {
        assert_eq!(
            click_monitor(
                &json!({"device":"DISPLAY2","label":"Action75","primary":false,
                "monitorIdentity":"target-a"})
            )
            .unwrap()["settings"],
            json!({"monitorDevice":"DISPLAY2","monitorIdentity":"target-a"})
        );
        assert!(
            click_monitor(
                &json!({"device":"DISPLAY2","label":"Action75","primary":false,
            "monitorIdentity":""})
            )
            .is_none()
        );
    }

    #[test]
    fn virtual_desktop_preserves_negative_origins_offsets_and_scale() {
        let monitors = [
            json!({"x":0,"y":0,"width":2560,"height":1440}),
            json!({"x":-1920,"y":720,"width":1920,"height":720}),
            json!({"x":0,"y":-720,"width":1920,"height":720}),
        ];
        let area = Rect::from_min_size(pos2(10., 20.), vec2(448., 216.));
        let screens = project(&monitors, area).unwrap();
        assert_eq!(
            screens[0],
            Rect::from_min_size(pos2(202., 92.), vec2(256., 144.))
        );
        assert_eq!(
            screens[1],
            Rect::from_min_size(pos2(10., 164.), vec2(192., 72.))
        );
        assert_eq!(
            screens[2],
            Rect::from_min_size(pos2(202., 20.), vec2(192., 72.))
        );
    }

    #[test]
    fn ambiguous_geometry_falls_back_to_rows() {
        let area = Rect::from_min_size(Pos2::ZERO, vec2(700., 160.));
        let m = json!({"x":0,"y":0,"width":1920,"height":720});
        assert!(project(&[m.clone(), m], area).is_none());
        assert!(project(&[json!({"width":1920,"height":720})], area).is_none());
        assert!(project(&[json!({"x":0,"y":0,"width":0,"height":720})], area).is_none());
    }

    #[test]
    fn topology_click_requires_an_identified_unselected_secondary() {
        let mut monitor = json!({"x":-1920,"y":0,"width":1920,"height":720,
            "device":"DISPLAY2","monitorIdentity":"target-b"});
        assert_eq!(click_monitor(&monitor), selection_request(&monitor));
        monitor["selected"] = json!(true);
        assert!(click_monitor(&monitor).is_none());
        monitor["selected"] = json!(false);
        monitor["primary"] = json!(true);
        assert!(click_monitor(&monitor).is_none());
        monitor["primary"] = json!(false);
        monitor["monitorIdentity"] = json!("");
        assert!(click_monitor(&monitor).is_none());
    }
}
