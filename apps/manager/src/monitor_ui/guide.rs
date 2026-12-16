//! The dotted desktop shows live geometry. The smaller diagram is always
//! labelled as an example and never changes the user's display arrangement.
use super::layout::{Layout, excluded};
use eframe::egui::{
    self, Align2, Color32, FontId, Painter, Rect, RichText, Sense, Stroke, StrokeKind, Ui, pos2,
    vec2,
};
use serde_json::Value;

pub fn accent(ui: &Ui, problem: bool) -> Color32 {
    match (ui.visuals().dark_mode, problem) {
        (true, true) => Color32::from_rgb(249, 189, 120),
        (false, true) => Color32::from_rgb(151, 78, 20),
        (true, false) => Color32::from_rgb(128, 213, 190),
        (false, false) => Color32::from_rgb(34, 106, 90),
    }
}

fn dashed(p: &Painter, rect: Rect, ink: Color32) {
    let path = [
        rect.left_top(),
        rect.right_top(),
        rect.right_bottom(),
        rect.left_bottom(),
        rect.left_top(),
    ];
    p.extend(egui::Shape::dashed_line(
        &path,
        Stroke::new(1.2_f32, ink),
        5.,
        3.,
    ));
}

fn hatch(p: &Painter, rect: Rect, ink: Color32) {
    let p = p.with_clip_rect(rect);
    p.rect_filled(rect, 0, ink.gamma_multiply(0.11));
    for i in (0..(rect.width() + rect.height()) as usize).step_by(7) {
        let point = rect.left_top() + vec2(i as f32, 0.);
        p.line_segment(
            [point, point + vec2(-rect.height(), rect.height())],
            Stroke::new(1_f32, ink.gamma_multiply(0.36)),
        );
    }
}

/// Draw beneath the monitor faces. Only the holes in the union are visible.
pub(super) fn envelope(ui: &Ui, layout: Layout, monitors: &[Value], screens: &[Rect]) {
    if layout == Layout::Unknown {
        return;
    }
    if matches!(layout, Layout::Gap | Layout::Intrusion) {
        for (monitor, rect) in monitors.iter().zip(screens) {
            if !excluded(monitor) {
                dashed(ui.painter(), rect.expand(2.), accent(ui, false));
            }
        }
        return;
    }
    let mut bounds = Rect::NOTHING;
    for (monitor, rect) in monitors.iter().zip(screens) {
        if !excluded(monitor) {
            bounds = bounds.union(*rect);
        }
    }
    if !bounds.is_positive() {
        return;
    }
    let ink = accent(ui, layout != Layout::Ready);
    if layout != Layout::Ready {
        hatch(ui.painter(), bounds, ink);
    }
    dashed(ui.painter(), bounds.expand(3.), ink);
}

#[derive(Clone, Copy, PartialEq)]
enum Example {
    Pair,
    Offset,
    Raised,
    Stacked,
    Between,
}

#[cfg(test)]
fn direction(monitors: &[Value]) -> (&'static str, Example) {
    let mut ordinary = monitors.iter().filter(|m| !excluded(m));
    if let (Some(a), Some(b), None) = (ordinary.next(), ordinary.next(), ordinary.next()) {
        let x = |m: &Value| m["x"].as_i64().unwrap_or_default();
        let y = |m: &Value| m["y"].as_i64().unwrap_or_default();
        if a["height"] == b["height"] {
            let (l, r) = if x(a) < x(b) { (a, b) } else { (b, a) };
            if x(l) + l["width"].as_i64().unwrap_or_default() == x(r) {
                if y(l) < y(r) {
                    return (
                        if l["primary"] == true {
                            "将右侧扩展屏往上拖，与主屏顶边对齐。"
                        } else if r["primary"] == true {
                            "将左侧扩展屏往下拖，与主屏顶边对齐。"
                        } else {
                            "将右侧屏幕往上拖，与左侧顶边对齐。"
                        },
                        Example::Offset,
                    );
                }
                if y(l) > y(r) {
                    return (
                        if l["primary"] == true {
                            "将右侧扩展屏往下拖，与主屏顶边对齐。"
                        } else if r["primary"] == true {
                            "将左侧扩展屏往上拖，与主屏顶边对齐。"
                        } else {
                            "将右侧屏幕往下拖，与左侧顶边对齐。"
                        },
                        Example::Raised,
                    );
                }
            }
            return (
                "将两块屏幕左右并排，贴紧相邻的边，并对齐顶边。",
                Example::Offset,
            );
        }
        if a["width"] == b["width"] {
            return (
                "将两块屏幕上下排列，贴紧相邻的边，并对齐左边缘。",
                Example::Stacked,
            );
        }
        return (
            "先将两屏的分辨率调到相同高度，再左右贴齐。",
            Example::Offset,
        );
    }
    (
        "移动日常使用的屏幕，填满虚线框内的斜纹缺口。",
        Example::Offset,
    )
}

fn indicator(ui: &mut Ui, text: &str, state: Layout) {
    let bad = matches!(state, Layout::Overlap | Layout::Unknown);
    let color = if state == Layout::Unknown {
        ui.visuals().weak_text_color()
    } else {
        accent(ui, bad)
    };
    ui.horizontal(|ui| {
        ui.spacing_mut().item_spacing.x = 7.;
        let (r, _) = ui.allocate_exact_size(vec2(18., 22.), Sense::hover());
        let p = ui.painter();
        let c = r.center();
        let stroke = Stroke::new(1.5_f32, color);
        p.circle_stroke(c, 7.5, stroke);
        if bad {
            p.line_segment([c - vec2(0., 4.), c + vec2(0., 0.6)], stroke);
            p.circle_filled(c + vec2(0., 3.6), 1., color);
        } else {
            p.add(egui::Shape::line(
                vec![c + vec2(-4., 0.), c + vec2(-1., 3.), c + vec2(4., -3.)],
                stroke,
            ));
        }
        ui.label(RichText::new(text).size(17.).strong().color(color));
    });
}

/// A small before/after comparison, independent from the clickable monitor map.
fn comparison(ui: &mut Ui, example: Example, monitors: &[Value]) {
    let (r, _) = ui.allocate_exact_size(vec2(ui.available_width(), 112.), Sense::hover());
    if !ui.is_rect_visible(r) {
        return;
    }
    let ink = ui.visuals().text_color();
    let quiet = ui.visuals().weak_text_color();
    let p = ui.painter().with_clip_rect(r);
    let inside = example == Example::Between;
    let pair = example == Example::Pair;
    let w = ((r.width() - 76.) / if inside { 5.4 } else { 4.0 }).clamp(30., 72.);
    let h = w * 0.58;
    let face = ui.visuals().window_fill;
    let cy = r.top() + 44.;
    let center = pos2(r.center().x, cy);
    let draw = |rect: Rect, name: &str, output: bool| {
        let rect = rect.shrink(1.);
        p.rect_filled(rect, 2, if output { ink } else { face });
        if !output {
            p.rect_filled(rect, 2, ink.gamma_multiply(0.055));
            p.rect_stroke(
                rect,
                2,
                Stroke::new(1_f32, quiet.gamma_multiply(0.65)),
                StrokeKind::Inside,
            );
        }
        p.text(
            rect.center(),
            Align2::CENTER_CENTER,
            name,
            FontId::proportional(if output { 10.5 } else { 12. }),
            if output { face } else { ink },
        );
    };
    if !pair {
        p.arrow(
            center - vec2(11., 0.),
            vec2(22., 0.),
            Stroke::new(1.4_f32, quiet),
        );
    }
    for first in [true, false] {
        let color = accent(ui, first && !pair);
        let x = center.x + (if first { -1. } else { 1. }) * r.width() * 0.265;
        let label = if pair {
            let main = Rect::from_center_size(
                pos2(
                    x - if first { 29. } else { 0. },
                    cy + if first { 0. } else { 13. },
                ),
                vec2(w * 1.18, h * 1.1),
            );
            draw(main, "主屏", false);
            dashed(&p, main.expand(2.), color);
            let side = if first {
                main.right_center() + vec2(32., 0.)
            } else {
                main.center_top() - vec2(0., 15.)
            };
            draw(
                Rect::from_center_size(side, vec2(55., 21.)),
                "键盘副屏",
                true,
            );
            if first {
                "放在右侧"
            } else {
                "放在上方"
            }
        } else {
            let (a, b) = if example == Example::Stacked {
                let off = if first { w * 0.2 } else { 0. };
                (
                    Rect::from_center_size(pos2(x - off, cy - 15.), vec2(w, 30.)),
                    Rect::from_center_size(pos2(x + off, cy + 15.), vec2(w, 30.)),
                )
            } else {
                let gap = if first && inside { w * 0.69 } else { 0. };
                let offset = if !first || inside {
                    0.
                } else if example == Example::Raised {
                    -h * 0.45
                } else {
                    h * 0.45
                };
                let y = cy - if !first && inside { 9. } else { offset * 0.5 };
                (
                    Rect::from_center_size(pos2(x - (w + gap) * 0.5, y), vec2(w, h)),
                    Rect::from_center_size(pos2(x + (w + gap) * 0.5, y + offset), vec2(w, h)),
                )
            };
            let bounds = a.union(b);
            if first {
                hatch(&p, bounds, color);
            }
            let first_screen = monitors.iter().filter(|m| !excluded(m)).min_by_key(|m| {
                m[if example == Example::Stacked {
                    "y"
                } else {
                    "x"
                }]
                .as_i64()
            });
            let main_first = first_screen.is_some_and(|m| m["primary"] == true);
            draw(a, if main_first { "主屏" } else { "扩展屏" }, false);
            draw(b, if main_first { "扩展屏" } else { "主屏" }, false);
            dashed(&p, bounds.expand(2.), color);
            if inside {
                let ctr = if first {
                    pos2(x, cy)
                } else {
                    pos2(x, bounds.bottom() + 14.)
                };
                draw(
                    Rect::from_center_size(ctr, vec2(w * 0.68, 19.)),
                    "副屏",
                    true,
                );
            }
            match (first, inside) {
                (true, false) => "错位有缺口",
                (false, false) => "边缘对齐",
                (true, true) => "副屏在框内",
                (false, true) => "副屏移到框外",
            }
        };
        p.text(
            pos2(x, r.bottom() - 12.),
            Align2::CENTER_CENTER,
            label,
            FontId::proportional(12.),
            color,
        );
    }
}

// Resolve in desktop coordinates first. The suggested position must clear
// every monitor, including ones outside the current intersection.
struct Move {
    screens: Vec<Rect>,
    target: usize,
    delta: egui::Vec2,
    direction: &'static str,
}

fn suggestion(monitors: &[Value]) -> Option<Move> {
    let target = monitors.iter().position(excluded)?;
    let screens = monitors
        .iter()
        .map(|m| {
            let n = |k: &str| m[k].as_i64().map(|v| v as f32);
            let r = Rect::from_min_size(pos2(n("x")?, n("y")?), vec2(n("width")?, n("height")?));
            r.is_positive().then_some(r)
        })
        .collect::<Option<Vec<_>>>()?;
    let key = screens[target];
    let other = || {
        screens
            .iter()
            .enumerate()
            .filter(|(i, _)| *i != target)
            .map(|(_, r)| *r)
    };
    let mut best = None;
    for r in other() {
        for (delta, direction) in [
            (vec2(0., r.top() - key.bottom()), "上"),
            (vec2(0., r.bottom() - key.top()), "下"),
            (vec2(r.left() - key.right(), 0.), "左"),
            (vec2(r.right() - key.left(), 0.), "右"),
        ] {
            let moved = key.translate(delta);
            let touch = moved.intersect(r);
            if (touch.width() <= 0. && touch.height() <= 0.)
                || other().any(|s| moved.intersect(s).is_positive())
            {
                continue;
            }
            if best.is_none_or(|(d, _): (egui::Vec2, &str)| delta.length_sq() < d.length_sq()) {
                best = Some((delta, direction));
            }
        }
    }
    let (delta, direction) = best?;
    Some(Move {
        screens,
        target,
        delta,
        direction,
    })
}

pub(super) fn conflict_map(ui: &mut Ui, monitors: &[Value], size: egui::Vec2) -> bool {
    let Some(Move {
        screens,
        target,
        delta,
        ..
    }) = suggestion(monitors)
    else {
        return false;
    };
    let key = screens[target];
    let unit = delta.normalized();
    // Show the suggested direction with a legible space for the arrow.
    let ghost = key.translate(unit * delta.length().max(key.size().dot(unit.abs()) * 1.42));
    let bounds = screens.iter().fold(ghost, |b, r| b.union(*r));
    let scale = ((size.x - 36.) / bounds.width()).min((size.y - 36.) / bounds.height());
    if screens
        .iter()
        .any(|r| (r.width() * scale) < 48. || (r.height() * scale) < 24.)
    {
        return false;
    }
    let (area, _) = ui.allocate_exact_size(size, Sense::hover());
    super::paint_grid(ui, area);
    let p = ui.painter().with_clip_rect(area);
    let map = |r: Rect| {
        Rect::from_center_size(
            area.center() + (r.center() - bounds.center()) * scale,
            r.size() * scale,
        )
    };
    let ink = ui.visuals().text_color();
    let warn = accent(ui, true);
    let selected = map(key);
    let dest = map(ghost);
    dashed(&p, dest, ink.gamma_multiply(0.42));
    let mid = selected.center().lerp(dest.center(), 0.5);
    p.arrow(mid - unit * 8., unit * 16., Stroke::new(1.5_f32, warn));
    for (i, r) in screens.iter().enumerate() {
        let rect = map(*r);
        p.rect_stroke(
            rect,
            2,
            Stroke::new(
                if i == target { 1.5_f32 } else { 1. },
                ink.gamma_multiply(0.65),
            ),
            StrokeKind::Inside,
        );
        if i != target && r.intersect(key).is_positive() {
            let overlap = rect.intersect(selected);
            hatch(&p, overlap, warn);
            p.rect_stroke(overlap, 0, Stroke::new(1_f32, warn), StrokeKind::Inside);
        }
        let name = if i == target {
            "键盘副屏"
        } else if monitors[i]["primary"] == true {
            "主屏 · 锁定"
        } else {
            "扩展屏"
        };
        let label = if rect.width() > 113. && rect.height() > 45. {
            format!(
                "{}\n{} × {}",
                name, monitors[i]["width"], monitors[i]["height"]
            )
        } else {
            format!("{}", i + 1)
        };
        let (pos, align) = if i == target {
            (rect.center(), Align2::CENTER_CENTER)
        } else {
            (rect.left_bottom() + vec2(10., -9.), Align2::LEFT_BOTTOM)
        };
        p.text(pos, align, label, FontId::proportional(13.), ink);
    }
    true
}

pub fn explain(ui: &mut Ui, layout: Layout, monitors: &[Value]) {
    if layout == Layout::Overlap
        && let Some(m) = suggestion(monitors)
    {
        indicator(ui, "屏幕重叠，鼠标限制暂不可用", layout);
        ui.add_space(3.);
        ui.label(format!(
            "在 Windows 显示设置中，将键盘副屏向{}移出重叠区域，点击「应用」。",
            m.direction
        ));
        return;
    }
    let pair = monitors.len() <= 2;
    let (title, body, example) = match layout {
        Layout::Ready | Layout::Gap => (
            "布局可用",
            "开启鼠标限制后，鼠标可在其他屏幕间移动，不会进入键盘副屏。",
            if pair { Example::Pair } else { Example::Offset },
        ),
        Layout::Intrusion => (
            "布局可用 · 智能边界",
            "开启后，鼠标会沿键盘副屏边缘滑动。日常屏幕可以高低错开。",
            Example::Between,
        ),
        Layout::Overlap => (
            "键盘副屏与其他屏幕重叠",
            "请使用扩展模式，并在 Windows 显示设置中分开重叠的屏幕。",
            Example::Between,
        ),
        Layout::Unknown if !monitors.iter().any(|m| m["selected"] == true) => (
            "请先选择键盘副屏",
            "选定副屏后，软件会自动选择鼠标限制方式。",
            Example::Pair,
        ),
        Layout::Unknown => (
            "暂时无法确认布局",
            "请在 Windows 中检查扩展显示设置，然后刷新设备。",
            Example::Offset,
        ),
    };
    indicator(ui, title, layout);
    ui.add_space(3.);
    ui.label(RichText::new(body).size(14.));
    if layout == Layout::Overlap {
        ui.add_space(5.);
        ui.label(RichText::new("调整示例").size(12.).weak());
        comparison(ui, example, monitors);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn suggested_display_move_clears_every_screen() {
        let a = json!({"primary":true,"x":0,"y":0,"width":2560,"height":1440});
        let b = json!({"selected":true,"device":"K","monitorIdentity":"key","primary":false,"x":2280,"y":-670,"width":1920,"height":720});
        let other = json!({"x":0,"y":-1440,"width":2560,"height":1440});
        assert_eq!(suggestion(&[a.clone(), b.clone()]).unwrap().direction, "上");
        let m = suggestion(&[a, b, other]).unwrap();
        assert_eq!(m.direction, "右");
        assert_eq!(m.delta, vec2(280., 0.));
    }

    #[test]
    fn guide_moves_the_extension_relative_to_the_primary() {
        let main = json!({"primary":true,"x":0,"y":0,"width":2560,"height":1440});
        for (x, y, expected) in [
            (2560, 480, "右侧扩展屏往上"),
            (-2560, 480, "左侧扩展屏往上"),
            (2560, -200, "右侧扩展屏往下"),
            (-2560, -200, "左侧扩展屏往下"),
        ] {
            let second = json!({"x":x,"y":y,"width":2560,"height":1440});
            assert!(direction(&[second, main.clone()]).0.contains(expected));
        }
    }

    #[test]
    fn both_keyboard_labels_stay_inside_the_example() {
        let ctx = egui::Context::default();
        crate::ui_style::install_fonts(&ctx);
        for width in [360., 480.] {
            let output = ctx.run(egui::RawInput::default(), |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    ui.set_width(width);
                    comparison(ui, Example::Pair, &[]);
                });
            });
            let mut found = 0;
            for item in output.shapes {
                if let egui::Shape::Text(t) = item.shape
                    && t.galley.job.text == "键盘副屏"
                {
                    found += 1;
                    assert!(
                        item.clip_rect
                            .contains_rect(t.galley.rect.translate(t.pos.to_vec2()))
                    );
                }
            }
            assert_eq!(found, 2);
        }
    }
}
