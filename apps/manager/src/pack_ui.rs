use action75_manager::{Settings, i18n};
#[cfg(test)]
use eframe::egui::Rect;
use eframe::egui::{self, RichText};
use serde_json::{Map, Value, json};
#[cfg(test)]
use std::collections::BTreeMap;

mod action_previews;
mod layered;
mod slider;
mod variant_playback;

#[derive(Default)]
pub struct Outcome {
    pub changed_fields: Vec<String>,
    #[cfg(test)]
    pub rendered: BTreeMap<String, Rect>,
    pub errors: Vec<String>,
    #[cfg(test)]
    pub palette_editors: BTreeMap<String, Vec<Rect>>,
}

impl Outcome {
    fn set_value(&mut self, values: &mut Map<String, Value>, id: &str, value: Value) {
        values.insert(id.into(), value);
        self.changed_fields.push(id.into());
    }
}

pub struct Panel<'a> {
    schema: &'a Value,
    layout: Option<layered::Layout<'a>>,
}

impl<'a> Panel<'a> {
    #[cfg(test)]
    pub fn expand_for_test(&mut self) {
        if let Some(layout) = self.layout.as_mut() {
            layout.expand_for_test();
        }
    }

    pub fn new(schema: &'a Value) -> Self {
        let layout = (schema["presentation"] == "layered" && schema["version"] == 1)
            .then(|| {
                schema["groups"]
                    .as_array()
                    .map(|groups| layered::Layout::build(groups))
            })
            .flatten();
        Self { schema, layout }
    }

    pub fn navigation(&mut self, ui: &mut egui::Ui, values: &Map<String, Value>) {
        if let Some(layout) = &mut self.layout {
            layout.navigation(ui, values);
        }
    }

    pub fn scroll_key(&self) -> (u8, bool) {
        self.layout.as_ref().map_or((0, false), |l| l.scroll_key())
    }

    pub fn reset_scroll(&self) -> bool {
        self.layout.as_ref().is_some_and(|l| l.reset_scroll())
    }

    pub fn show(
        &self,
        ui: &mut egui::Ui,
        values: &mut Map<String, Value>,
        palettes: &[Value],
    ) -> Outcome {
        let schema = self.schema;
        let mut out = Outcome::default();
        if schema.is_null() {
            return out;
        }
        if schema["version"] != 1 {
            out.errors.push("不支持的壁纸配置版本".into());
            return out;
        }
        let Some(groups) = schema["groups"].as_array() else {
            out.errors.push("壁纸配置缺少 groups".into());
            return out;
        };

        if let Some(layout) = &self.layout {
            layout.show(ui, values, palettes, &mut out);
        } else {
            for group in groups {
                if variant_playback::is_group(group) {
                    if let Err(error) = variant_playback::show(ui, group, values, &mut out) {
                        out.errors.push(error.into());
                    }
                } else if let Some(label) =
                    i18n::display(group, "label", "labelEn").filter(|label| !label.is_empty())
                {
                    ui.label(RichText::new(label).size(16.).strong());
                }
                if group["controls"].is_array() {
                    show_controls(
                        ui,
                        variant_playback::regular_controls(group),
                        values,
                        palettes,
                        &mut out,
                        Labels::Full,
                    );
                    ui.add_space(10.);
                } else {
                    out.errors.push("配置组缺少 controls".into());
                }
            }
        }
        for error in &out.errors {
            ui.colored_label(ui.visuals().error_fg_color, error);
        }
        out
    }
}

fn control_visible(control: &Value, values: &Map<String, Value>) -> bool {
    control.get("visibleWhen").is_none_or(|condition| {
        let actual = values.get(condition["id"].as_str().unwrap_or(""));
        let expected = condition.get("equals");
        match (actual, expected) {
            (Some(Value::Number(a)), Some(Value::Number(b))) if a.is_f64() || b.is_f64() => {
                a.as_f64() == b.as_f64()
            }
            _ => actual == expected,
        }
    })
}

fn palettes_for<'a>(control: &'a Value, legacy: &'a [Value]) -> Result<Vec<&'a Value>, String> {
    static CUSTOM: std::sync::LazyLock<Value> =
        std::sync::LazyLock::new(|| json!({"id":"custom","name":"自定义","colors":[]}));
    let mut options: Vec<_> = if let Some(inline) = control.get("palettes") {
        inline
            .as_array()
            .ok_or("palettes 必须是数组")?
            .iter()
            .collect()
    } else {
        let presets = control["presets"].as_array();
        legacy
            .iter()
            .filter(|p| presets.is_none_or(|ids| ids.contains(&p["id"])))
            .collect()
    };
    if !options.iter().any(|p| p["id"] == "custom") {
        options.push(&CUSTOM);
    }
    Ok(options)
}
#[derive(Clone, Copy)]
enum Labels<'a> {
    Full,
    Background,
    Common {
        title: &'a str,
        controls: &'a [&'a Value],
    },
}

impl Labels<'_> {
    fn display<'a>(self, control: &'a Value, id: &'a str) -> &'a str {
        if matches!(self, Self::Background) {
            return layered::master_label(control);
        }
        let label = i18n::display(control, "label", "labelEn").unwrap_or(id);
        let Self::Common { title, controls } = self else {
            return label;
        };
        // Only omit a subject that is visible in the heading. Retain authored
        // wording in search results, translations and ambiguous groups.
        if i18n::english() || title.is_empty() {
            return label;
        }
        let Some(short) = label.strip_prefix(title).or_else(|| {
            title
                .strip_prefix("按键")
                .and_then(|subject| label.strip_prefix(subject))
        }) else {
            return label;
        };
        if !matches!(short, "亮度" | "色相" | "饱和度" | "颜色" | "不透明度")
            || controls.iter().any(|other| {
                !std::ptr::eq(*other, control)
                    && other["label"].as_str().is_some_and(|text| text.ends_with(short))
            })
        {
            return label;
        }
        if short == "不透明度" && title.contains('与') {
            "整体不透明度"
        } else {
            short
        }
    }
}

fn show_controls<'a>(
    ui: &mut egui::Ui,
    controls: impl Iterator<Item = &'a Value>,
    values: &mut Map<String, Value>,
    palettes: &[Value],
    out: &mut Outcome,
    labels: Labels<'_>,
) {
    for control in controls {
        let Some(id) = control["id"].as_str() else {
            out.errors.push("配置控件缺少 id".into());
            continue;
        };
        if !control_visible(control, values) {
            continue;
        }
        #[cfg(test)]
        assert!(!out.rendered.contains_key(id), "重复渲染控件 {id}");
        if control.get("default").is_none() {
            out.errors.push(format!("控件 {id} 缺少 default"));
            continue;
        }
        let label = labels.display(control, id);
        let mut value = values.get(id).unwrap_or(&control["default"]).clone();
        let result = ui
            .push_id(("schema-control", id), |ui| -> Result<bool, String> {
                let right = ui.max_rect().right().min(ui.clip_rect().right());
                ui.set_width((right - ui.cursor().left()).max(1.));
                let mut changed = false;
                match control["type"].as_str().unwrap_or("") {
                    "slider" => {
                        let (min, max, step) = (
                            control["min"].as_f64().ok_or("slider 缺少 min")?,
                            control["max"].as_f64().ok_or("slider 缺少 max")?,
                            control["step"].as_f64().unwrap_or(1.),
                        );
                        if !min.is_finite()
                            || !max.is_finite()
                            || min >= max
                            || !step.is_finite()
                            || step <= 0.
                            || (control.get("step").is_some() && step > max - min)
                        {
                            return Err("slider 范围无效".into());
                        }
                        let mut number = value.as_f64().ok_or("slider 当前值不是数字")?;
                        let step = slider::edit_step(control, min, max, step);
                        let formatted = if matches!(labels, Labels::Background) && control["unit"] == "×" {
                            slider::percent(number * 100., step * 100.)
                        } else {
                            slider::label(control, number, min, max, step)
                        };
                        let response = super::percent_ui::slider_row(ui, label, formatted, |ui| {
                            let response = ui.add(
                                egui::Slider::new(&mut number, min..=max)
                                    .show_value(false)
                                    .handle_shape(egui::style::HandleShape::Circle)
                                    .step_by(step),
                            );
                            (response, ((number - min) / (max - min)) as f32)
                        });
                        #[cfg(test)]
                        out.rendered.insert(id.into(), response.rect);
                        // Slider can mark itself changed just by rounding an
                        // off-step migrated value during layout. Only user
                        // manipulation may replace the canonical JSON value.
                        if super::percent_ui::slider_reset(ui, &response) && control["default"].is_number() {
                            value = control["default"].clone();
                            changed = true;
                        } else if super::percent_ui::slider_edited(ui, &response) {
                            let number = slider::canonical(number, min, max, step);
                            if value.as_f64() == Some(number) {
                                return Ok(false);
                            }
                            value = if number.fract() == 0. && number.abs() < 9e15 {
                                json!(number as i64)
                            } else {
                                json!(number)
                            };
                            changed = true;
                        }
                    }
                    "toggle" => {
                        let mut enabled = value.as_bool().ok_or("toggle 当前值不是布尔值")?;
                        let r = ui.checkbox(&mut enabled, label);
                        #[cfg(test)]
                        out.rendered.insert(id.into(), r.rect);
                        if r.changed() {
                            value = json!(enabled);
                            changed = true;
                        }
                    }
                    "select" => {
                        if let Some(checklist) = control.get("checklist") {
                            let path = checklist["path"].as_str().ok_or("缺少特效选择路径")?;
                            let selected = value
                                .pointer_mut(path)
                                .and_then(Value::as_array_mut)
                                .ok_or("特效选择格式无效")?;
                            let groups = checklist["groups"].as_array().ok_or("缺少特效分组")?;
                            let heading = format!("{label} · 已选 {} 项", selected.len());
                            let has_previews = checklist["previewSet"] == "patatap-126";
                            let viewer = ui.make_persistent_id("action-preview");
                            let _response = egui::CollapsingHeader::new(heading)
                                .id_salt("checklist")
                                .show(ui, |ui| {
                                    let thumbnails = has_previews
                                        .then(|| action_previews::thumbnails(ui.ctx()))
                                        .flatten();
                                    ui.horizontal_wrapped(|ui| {
                                        if ui.small_button("全选").clicked() {
                                            selected.clear();
                                            selected.extend(
                                                groups
                                                    .iter()
                                                    .filter_map(|group| group["items"].as_array())
                                                    .flatten()
                                                    .map(|item| item["value"].clone()),
                                            );
                                            changed = true;
                                        }
                                        if ui.small_button("清空").clicked() && !selected.is_empty()
                                        {
                                            selected.clear();
                                            changed = true;
                                        }
                                    });
                                    for group in groups {
                                        let name = i18n::display(group, "label", "labelEn").unwrap_or("特效");
                                        let Some(items) = group["items"].as_array() else {
                                            continue;
                                        };
                                        egui::CollapsingHeader::new(name).show(ui, |ui| {
                                            for item in items {
                                                let effect = &item["value"];
                                                let name = i18n::display(item, "label", "labelEn").unwrap_or("特效");
                                                let mut enabled = selected.contains(effect);
                                                let checked = if let (Some(atlas), Some(index)) =
                                                    (&thumbnails, effect.as_u64())
                                                {
                                                    ui.push_id(index, |ui| {
                                                        ui.horizontal(|ui| {
                                                            let toggle =
                                                                ui.checkbox(&mut enabled, "");
                                                            toggle.widget_info(|| {
                                                                egui::WidgetInfo::selected(
                                                                    egui::WidgetType::Checkbox,
                                                                    toggle.enabled(),
                                                                    enabled,
                                                                    name,
                                                                )
                                                            });
                                                            action_previews::button(
                                                                ui,
                                                                atlas,
                                                                index as usize,
                                                                name,
                                                                viewer,
                                                            );
                                                            let name_clicked =
                                                                ui
                                                                    .add(
                                                                        egui::Label::new(name)
                                                                            .wrap()
                                                                            .sense(
                                                                                egui::Sense::click(
                                                                                ),
                                                                            ),
                                                                    )
                                                                    .clicked();
                                                            if name_clicked {
                                                                enabled = !enabled;
                                                            }
                                                            toggle.changed() || name_clicked
                                                        })
                                                        .inner
                                                    })
                                                    .inner
                                                } else {
                                                    ui.checkbox(&mut enabled, name).changed()
                                                };
                                                if checked {
                                                    if enabled {
                                                        selected.push(effect.clone());
                                                    } else {
                                                        selected.retain(|entry| entry != effect);
                                                    }
                                                    changed = true;
                                                }
                                            }
                                        });
                                    }
                                });
                            if has_previews {
                                action_previews::viewer(ui.ctx(), viewer);
                            }
                            #[cfg(test)]
                            out.rendered
                                .insert(id.into(), _response.header_response.rect);
                            return Ok(changed);
                        }
                        ui.label(RichText::new(label).size(14.));
                        let options = control["options"].as_array().ok_or("select 缺少 options")?;
                        let caption = options
                            .iter()
                            .find(|o| o.get("value").unwrap_or(o) == &value)
                            .map(|o| {
                                i18n::display(o, "label", "labelEn")
                                    .map(str::to_owned)
                                    .unwrap_or_else(|| o.to_string())
                            })
                            .unwrap_or_else(|| value.to_string());
                        ui.spacing_mut().interact_size.y = 36.;
                        let _response = egui::ComboBox::from_id_salt("select")
                            .width(ui.available_width())
                            .wrap_mode(egui::TextWrapMode::Truncate)
                            .selected_text(&caption)
                            .show_ui(ui, |ui| {
                                for option in options {
                                    let v = option.get("value").unwrap_or(option);
                                    let name = i18n::display(option, "label", "labelEn")
                                        .map(str::to_owned)
                                        .unwrap_or_else(|| {
                                            v.as_str()
                                                .map(str::to_owned)
                                                .unwrap_or_else(|| v.to_string())
                                        });
                                    if ui.selectable_value(&mut value, v.clone(), name).changed() {
                                        changed = true;
                                    }
                                }
                            });
                        if action75_manager::i18n::english() {
                            _response.response.clone().on_hover_text(&caption);
                        }
                        #[cfg(test)]
                        out.rendered.insert(id.into(), _response.response.rect);
                    }
                    "color" => {
                        let mut rgb: [u8; 3] = serde_json::from_value(value.clone())
                            .map_err(|_| "color 必须是 RGB 数组")?;
                        let r = ui
                            .horizontal(|ui| {
                                ui.with_layout(
                                    egui::Layout::right_to_left(egui::Align::Center),
                                    |ui| {
                                        let response = ui.color_edit_button_srgb(&mut rgb);
                                        ui.with_layout(
                                            egui::Layout::left_to_right(egui::Align::Center),
                                            |ui| {
                                                ui.add(egui::Label::new(RichText::new(label).size(14.)).wrap());
                                            },
                                        );
                                        response
                                    },
                                )
                                .inner
                            })
                            .inner;
                        #[cfg(test)]
                        out.rendered.insert(id.into(), r.rect);
                        if r.changed() {
                            value = json!(rgb);
                            changed = true;
                        }
                    }
                    "palette" => {
                        ui.label(RichText::new(label).size(14.));
                        let mut bridge = Settings::default();
                        bridge.palette = value["preset"]
                            .as_str()
                            .ok_or("palette 缺少 preset")?
                            .into();
                        bridge.palette_colors = serde_json::from_value(value["colors"].clone())
                            .map_err(|_| "palette 缺少 RGB colors")?;
                        let max = control["maxColors"].as_u64().unwrap_or(9).clamp(1, 9) as usize;
                        if bridge.palette_colors.is_empty() || bridge.palette_colors.len() > max {
                            return Err("palette 颜色数量超出配置".into());
                        }
                        let filtered = palettes_for(control, palettes)?;
                        let trace =
                            super::palette_ui::show_with_limit(ui, &mut bridge, &filtered, max);
                        #[cfg(test)]
                        out.palette_editors.insert(id.into(), trace.editors.clone());
                        #[cfg(test)]
                        if let Some(rect) = trace.combo {
                            out.rendered.insert(id.into(), rect);
                        }
                        changed |= trace.changed;
                        if control["allowSingleHue"] == true {
                            if let Some((_, edited)) =
                                super::percent_ui::single_color_hue(ui, &mut bridge)
                            {
                                changed |= edited;
                            }
                        }
                        if changed {
                            value["preset"] = json!(bridge.palette);
                            value["colors"] = json!(bridge.palette_colors);
                        }
                    }
                    unknown => return Err(format!("不支持的控件类型：{unknown}")),
                }
                Ok(changed)
            })
            .inner;
        match result {
            Ok(true) => {
                out.set_value(values, id, value);
            }
            Ok(false) => {}
            Err(e) => {
                out.errors.push(format!("{label}：{e}"));
            }
        }
        ui.add_space(if ui.available_width() >= 230. { 9. } else { 4. });
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    use egui::{Pos2, RawInput, vec2};

    fn show(
        ui: &mut egui::Ui,
        schema: &Value,
        values: &mut Map<String, Value>,
        palettes: &[Value],
    ) -> Outcome {
        let mut panel = Panel::new(schema);
        panel.navigation(ui, values);
        panel.show(ui, values, palettes)
    }

    #[test]
    fn clicking_a_rendered_action_thumbnail_plays_without_editing_the_checklist() {
        use egui::{Event, Modifiers, PointerButton, Shape};
        let schema = json!({"version":1,"presentation":"layered","groups":[{
            "id":"actions","label":"动作","controls":[{
                "id":"profile","label":"自选按键特效","type":"select","appearance":"style",
                "default":{"settings":{"selectedActions":[0]}},
                "checklist":{"path":"/settings/selectedActions","previewSet":"patatap-126",
                    "groups":[{"label":"基础造型","items":[{"value":0,"label":"细线圆环"}]}]}
            }]
        }]});
        let ctx = egui::Context::default();
        ctx.memory_mut(|memory| memory.set_everything_is_visible(true));
        let mut values = action75_manager::pack_model::defaults(&schema);
        let mut draw = |time, events| {
            ctx.run(
                RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(600., 600.))),
                    time: Some(time),
                    events,
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        let outcome = show(ui, &schema, &mut values, &[]);
                        assert!(outcome.changed_fields.is_empty());
                        assert!(outcome.errors.is_empty());
                    });
                },
            )
        };
        let initial = draw(0., vec![]);
        let thumbs = action_previews::thumbnails(&ctx).unwrap().id();
        let position = initial
            .shapes
            .iter()
            .find_map(|shape| match &shape.shape {
                Shape::Rect(rect)
                    if rect
                        .brush
                        .as_ref()
                        .is_some_and(|b| b.fill_texture_id == thumbs) =>
                {
                    Some(rect.rect.center())
                }
                _ => None,
            })
            .unwrap();
        let click = |pressed| Event::PointerButton {
            pos: position,
            button: PointerButton::Primary,
            pressed,
            modifiers: Modifiers::NONE,
        };
        draw(0.02, vec![Event::PointerMoved(position), click(true)]);
        draw(0.04, vec![click(false)]);
        let opened = draw(0.07, vec![]);
        let advanced = draw(0.19, vec![]);
        let animation_uv = |frame: &egui::FullOutput| {
            frame
                .shapes
                .iter()
                .find_map(|shape| match &shape.shape {
                    Shape::Rect(rect) => rect
                        .brush
                        .as_ref()
                        .filter(|brush| brush.fill_texture_id != thumbs)
                        .map(|brush| brush.uv),
                    _ => None,
                })
                .expect("preview modal did not paint its animation texture")
        };
        assert_ne!(animation_uv(&opened), animation_uv(&advanced));
        assert_eq!(values["profile"]["settings"]["selectedActions"], json!([0]));
    }

    #[test]
    fn bundled_controls_fit_a_narrow_inspector_with_advanced_sections_open() {
        let packs =
            std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../wallpapers-native");
        for entry in std::fs::read_dir(packs).unwrap() {
            let path = entry.unwrap().path().join("settings.json");
            if !path.is_file() {
                continue;
            }
            let schema: Value = serde_json::from_slice(&std::fs::read(&path).unwrap()).unwrap();
            let mut values: Map<_, _> = schema["groups"]
                .as_array()
                .unwrap()
                .iter()
                .flat_map(|group| group["controls"].as_array().unwrap())
                .map(|c| (c["id"].as_str().unwrap().to_owned(), c["default"].clone()))
                .collect();
            let ctx = egui::Context::default();
            ctx.memory_mut(|mem| mem.set_everything_is_visible(true));
            let before = values.clone();
            let _ = ctx.run(
                RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(220., 9000.))),
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        ui.set_width(159.);
                        let right = ui.max_rect().right();
                        let out = show(ui, &schema, &mut values, &[]);
                        assert!(out.errors.is_empty(), "{path:?}: {:?}", out.errors);
                        assert!(out.changed_fields.is_empty(), "{path:?}");
                        assert_eq!(values, before, "{path:?}");
                        for group in schema["groups"].as_array().unwrap() {
                            for control in variant_playback::regular_controls(group) {
                                let id = control["id"].as_str().unwrap();
                                assert_eq!(
                                    out.rendered.contains_key(id),
                                    control_visible(control, &before),
                                    "{path:?}: {id}"
                                );
                            }
                        }
                        for (id, rect) in out.rendered {
                            assert!(
                                rect.right() <= right + 1.,
                                "{path:?} {id}: {rect:?} > {right}"
                            );
                        }
                    });
                },
            );
        }
    }

    #[test]
    fn advanced_sliders_keep_values_and_rails_inside_the_same_right_edge() {
        use egui::ViewportId;

        let schema = json!({"version":1,"presentation":"layered","groups":[{"controls":[
            {"id":"duration","type":"slider","label":"消散时长","appearance":"brightness","default":0.9,"min":0.2,"max":3,"step":0.01,"unit":"秒","binding":{"target":"duration"}},
            {"id":"size","type":"slider","label":"轨道大小与键盘相对比例","default":2.75,"min":0.5,"max":3,"step":0.05,"unit":"×","advanced":true,"binding":{"target":"size"}},
            {"id":"quality","type":"select","label":"细节档位","default":1,"options":[{"value":1,"label":"标准档位的完整说明文字"}]},
            {"id":"saturation","type":"slider","label":"饱和度","default":78,"min":0,"max":100,"unit":"%","advanced":true,"binding":{"target":"saturation"}},
            {"id":"hue","type":"slider","label":"色相","default":0,"min":0,"max":360,"unit":"°","surface":"background","appearance":"hue","binding":{"target":"hue"}}
        ]}]});
        for (width, scale) in [(197., 1.25), (159., 1.25), (159., 1.5)] {
            let ctx = egui::Context::default();
            crate::ui_style::install_fonts(&ctx);
            ctx.style_mut(|style| style.animation_time = 0.);
            let mut values = Map::new();
            let mut frame = |events| {
                let mut input = RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 500.))),
                    events,
                    ..Default::default()
                };
                input
                    .viewports
                    .get_mut(&ViewportId::ROOT)
                    .unwrap()
                    .native_pixels_per_point = Some(scale);
                let mut right = 0.;
                let mut out = Outcome::default();
                let output = ctx.run(input, |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        ui.set_width(width);
                        right = ui.max_rect().right();
                        let clip = ui.clip_rect();
                        ui.set_clip_rect(clip.with_max_x(right + 8.));
                        out = show(ui, &schema, &mut values, &[]);
                    });
                });
                (output, out, right)
            };
            let (initial, common, _) = frame(vec![]);
            assert!(common.rendered.contains_key("duration"));
            assert!(!common.rendered.contains_key("size"));
            let pos = initial
                .shapes
                .iter()
                .find_map(|clipped| match &clipped.shape {
                    egui::Shape::Text(text) if text.galley.job.text == "细节" => {
                        Some(text.visual_bounding_rect().center())
                    }
                    _ => None,
                })
                .unwrap();
            crate::click_at(&mut frame, pos);
            let (output, out, right) = frame(vec![]);
            assert!(out.errors.is_empty());
            assert!(out.changed_fields.is_empty());
            assert!(out.rendered["quality"].right() <= right + 1. / scale);
            assert!(!out.rendered.contains_key("duration"));
            assert!(!out.rendered.contains_key("hue"));
            for (id, value) in [("size", "2.75×"), ("saturation", "78%")] {
                assert!(
                    (out.rendered[id].right() - right).abs() <= 1. / scale,
                    "{id}"
                );
                let (edge, clip) = output
                    .shapes
                    .iter()
                    .find_map(|clipped| match &clipped.shape {
                        egui::Shape::Text(text) if text.galley.job.text == value => {
                            assert!(!text.galley.elided);
                            Some((
                                text.pos.x + text.galley.rect.right(),
                                clipped.clip_rect.right(),
                            ))
                        }
                        _ => None,
                    })
                    .unwrap();
                assert!((edge - right).abs() <= 1. / scale && edge < clip, "{value}");
            }
        }
    }

    #[test]
    fn basic_appearance_is_ordered_by_layer_and_role_before_effects() {
        let schema = json!({"version":1,"presentation":"layered","groups":[{"controls":[
            {"id":"hidden","type":"toggle","label":"Hidden","default":false,"advanced":true},
            {"id":"size","type":"toggle","label":"Size","default":false},
            {"id":"bg","type":"toggle","label":"BG","default":false,"surface":"background","appearance":"style"},
            {"id":"sat","type":"toggle","label":"Sat","default":false,"appearance":"saturation","advanced":true},
            {"id":"light","type":"toggle","label":"Light","default":false,"appearance":"brightness"}
        ]}]});
        let ctx = egui::Context::default();
        let mut out = Outcome::default();
        let _ = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                out = show(ui, &schema, &mut Map::new(), &[]);
            });
        });
        assert!(out.errors.is_empty());
        assert!(!out.rendered.contains_key("hidden"));
        assert!(!out.rendered.contains_key("size"));
        assert!(!out.rendered.contains_key("sat"));
        assert!(out.rendered.contains_key("light"));
        assert!(!out.rendered.contains_key("bg"));
    }

    #[test]
    fn black_hole_uses_pack_entities_and_separate_appearance_controls() {
        let schema: Value = serde_json::from_str(include_str!(
            "../../../wallpapers-native/black-hole/settings.json"
        ))
        .unwrap();
        let ctx = egui::Context::default();
        let result = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                let out = show(ui, &schema, &mut Map::new(), &[]);
                assert!(out.rendered["diskPalette"].bottom() < out.rendered["starBrightness"].top());
                assert!(out.rendered.contains_key("starColor"));
                assert!(!out.rendered.contains_key("skyMode"));
                assert!(!out.rendered.contains_key("lensStrength"));
            });
        });
        let headings: Vec<_> = result
            .shapes
            .iter()
            .filter_map(|s| match &s.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            })
            .filter(|s| ["黑洞与吸积盘", "按键恒星", "恒星", "远景天空", "前景", "背景"].contains(s))
            .collect();
        assert_eq!(headings, ["背景", "黑洞与吸积盘", "按键恒星"]);
        let labels = result
            .shapes
            .iter()
            .filter_map(|s| match &s.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            })
            .collect::<Vec<_>>();
        for expected in [
            "吸积盘亮度",
            "整体不透明度",
            "亮度",
            "不透明度",
            "色相",
            "饱和度",
            "颜色",
        ] {
            assert!(labels.contains(&expected), "{expected}: {labels:?}");
        }
    }

    #[test]
    fn repeated_properties_keep_their_authored_subjects() {
        let star = json!({"label":"恒星亮度"});
        let tail = json!({"label":"拖尾亮度"});
        let labels = Labels::Common {
            title: "按键恒星",
            controls: &[&star, &tail],
        };
        assert_eq!(labels.display(&star, "stars"), "恒星亮度");
        assert_eq!(labels.display(&tail, "tails"), "拖尾亮度");
        assert_eq!(Labels::Full.display(&star, "stars"), "恒星亮度");
    }

    #[test]
    fn only_the_target_slider_lights_up_and_double_tap_restores_its_default() {
        let schema = json!({"version":1,"groups":[{"id":"test","controls":[
            {"id":"a","type":"slider","label":"First","default":60,"min":0,"max":100},
            {"id":"b","type":"slider","label":"Second","default":25,"min":0,"max":100}
        ]}]});
        let ctx = egui::Context::default();
        ctx.style_mut(|s| s.animation_time = 0.);
        let mut values = Map::from_iter([("a".into(), json!(15)), ("b".into(), json!(70))]);
        let mut frame = |events| {
            let mut out = Outcome::default();
            let mut accent = egui::Color32::TRANSPARENT;
            let output = ctx.run(
                RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(320., 320.))),
                    events,
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default()
                        .show(ctx, |ui| {
                            accent = crate::frost::accent(ui);
                            out = show(ui, &schema, &mut values, &[]);
                        })
                        .inner
                },
            );
            let active: Vec<_> = output
                .shapes
                .iter()
                .filter_map(|s| match &s.shape {
                    egui::Shape::Circle(c) if c.fill == accent && c.radius == 6. => Some(c.center),
                    _ => None,
                })
                .collect();
            (out.rendered["a"], active, values.clone())
        };
        let (first, idle, initial) = frame(vec![]);
        assert!(first.height() >= 22. && idle.is_empty());
        let pos = first.center();
        let (_, active, untouched) = frame(vec![egui::Event::PointerMoved(pos)]);
        assert_eq!(active.len(), 1);
        assert!(first.contains(active[0]));
        assert_eq!(untouched, initial);
        crate::click_at(&mut frame, pos);
        assert_eq!(frame(vec![]).2["a"], 50);
        crate::click_at(&mut frame, pos);
        assert_eq!(frame(vec![]).2["a"], 60);
        assert_eq!(values["b"], initial["b"]);
    }

    #[test]
    fn native_schema_fields_render_without_renderer_bindings() {
        let schema = json!({"version":1,"presentation":"layered","groups":[{"id":"new","label":"New Group","controls":[
            {"id":"excitation","type":"slider","label":"Excitation","default":17,"min":0,"max":70,"step":1},
            {"id":"stars","type":"toggle","label":"Stars","default":true},
            {"id":"gradient","type":"select","label":"Gradient","default":"cool","options":[
                {"value":"cool","label":"Cool"},{"value":"warm","label":"Warm"}
            ]},
            {"id":"tint","type":"color","label":"Tint","default":[255,250,240],"surface":"background"}
        ]}]});
        let ctx = egui::Context::default();
        ctx.memory_mut(|m| m.set_everything_is_visible(true));
        let mut values = Map::new();
        let mut out = Outcome::default();
        let _ = ctx.run(
            RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 400.))),
                ..Default::default()
            },
            |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    out = show(ui, &schema, &mut values, &[]);
                });
            },
        );
        for id in ["excitation", "stars", "gradient", "tint"] {
            assert!(out.rendered.contains_key(id), "{id}");
        }
        assert!(out.changed_fields.is_empty());
        assert!(out.errors.is_empty());
    }
    #[test]
    fn staged_background_schema_controls_render_and_edit_from_files() {
        use egui::{Event, Modifiers, PointerButton};
        let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures/background-schemas");
        let mut tested = 0;
        for entry in std::fs::read_dir(root).unwrap() {
            let path = entry.unwrap().path().join("settings.json");
            if !path.is_file() {
                continue;
            }
            let complete: Value = serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap();
            let background = complete["groups"]
                .as_array()
                .unwrap()
                .iter()
                .find(|g| g["id"] == "background")
                .unwrap()
                .clone();
            let controls = background["controls"].as_array().unwrap().clone();
            assert_eq!(controls.len(), 4);
            assert_eq!(controls.iter().filter(|c| c["type"] == "slider").count(), 3);
            assert_eq!(controls.iter().filter(|c| c["type"] == "color").count(), 1);
            let schema = json!({"version":complete["version"],"groups":[background]});
            let baseline = action75_manager::pack_model::defaults(&complete);
            let mut values = baseline.clone();
            let ctx = egui::Context::default();
            let mut out = Outcome::default();
            let mut frame = |events| {
                let _ = ctx.run(
                    RawInput {
                        screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 500.))),
                        events,
                        ..Default::default()
                    },
                    |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| {
                            out = show(ui, &schema, &mut values, &[]);
                        });
                    },
                );
                assert!(out.errors.is_empty());
                out.rendered.clone()
            };
            let rects = frame(vec![]);
            assert_eq!(rects.len(), controls.len());
            for control in controls.iter().filter(|c| c["type"] == "slider") {
                let id = control["id"].as_str().unwrap();
                let rect = rects[id];
                let p = Pos2::new(rect.right() - 1., rect.center().y);
                frame(vec![Event::PointerMoved(p)]);
                for pressed in [true, false] {
                    frame(vec![Event::PointerButton {
                        pos: p,
                        button: PointerButton::Primary,
                        pressed,
                        modifiers: Modifiers::NONE,
                    }]);
                }
            }
            for control in controls.iter().filter(|c| c["type"] == "slider") {
                let id = control["id"].as_str().unwrap();
                assert_eq!(values[id], control["max"]);
            }
            for (id, value) in &baseline {
                if !controls
                    .iter()
                    .any(|c| c["type"] == "slider" && c["id"] == id.as_str())
                {
                    assert_eq!(&values[id], value);
                }
            }
            tested += 1;
        }
        assert_eq!(tested, 7);
    }
    #[test]
    fn visible_when_and_unknown_widget_are_safe() {
        let schema = json!({"version":1,"groups":[{"id":"g","label":"Group","controls":[{"id":"shown","type":"toggle","label":"Show","default":false,"binding":{"target":"x"}},{"id":"conditional","type":"slider","label":"Conditional","default":2,"min":0,"max":4,"binding":{"target":"y"},"visibleWhen":{"id":"shown","equals":true}},{"id":"future","type":"future-widget","label":"Future","default":0,"binding":{"target":"z"}}]}]});
        let ctx = egui::Context::default();
        let mut values = Map::from_iter([("shown".into(), json!(false))]);
        let mut out = Outcome::default();
        let _ = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                out = show(ui, &schema, &mut values, &[]);
            });
        });
        assert!(!out.rendered.contains_key("conditional"));
        assert!(out.errors.iter().any(|e| e.contains("future-widget")));
    }

    #[test]
    fn visible_when_matches_equal_numeric_representations() {
        let control = json!({"visibleWhen":{"id":"mode","equals":1.0}});
        for (value, visible) in [
            (json!(1), true),
            (json!(1.0), true),
            (json!(2), false),
            (json!("1"), false),
            (json!(true), false),
        ] {
            assert_eq!(
                control_visible(&control, &Map::from_iter([("mode".into(), value)])),
                visible
            );
        }
    }

    #[test]
    fn opening_a_single_color_palette_keeps_rgb_and_emits_no_edit() {
        let schema = json!({"version":1,"groups":[{"controls":[{"id":"tint","type":"palette","maxColors":1,
            "allowSingleHue":true,"default":{"preset":"custom","colors":[[255,23,72]]}}]}]});
        let mut values = action75_manager::pack_model::defaults(&schema);
        let original = values.clone();
        let ctx = egui::Context::default();
        let _ = ctx.run(RawInput::default(), |ctx| {
            egui::CentralPanel::default().show(ctx, |ui| {
                let out = show(ui, &schema, &mut values, &[]);
                assert!(out.errors.is_empty());
                assert!(out.changed_fields.is_empty());
            });
        });
        assert_eq!(values, original);
    }
    #[test]
    fn arbitrary_slider_changes_only_its_canonical_value_on_real_input() {
        use egui::Event;
        for (min, max, initial, step, expected) in [
            (0., 70., 17., 1., json!(70)),
            (0.4, 1.8, 1.2, 0.05, json!(1.8)),
        ] {
            let schema = json!({"version":1,"groups":[{"id":"extension","label":"Extension","controls":[{"id":"brand_new_parameter","type":"slider","label":"New parameter","default":initial,"min":min,"max":max,"step":step,"binding":{"target":"plugin.custom"}}]}]});
            let ctx = egui::Context::default();
            let mut values = Map::from_iter([("unrelated".into(), json!(44))]);
            let mut out = Outcome::default();
            let mut frame = |events: Vec<Event>| {
                let _ = ctx.run(
                    RawInput {
                        screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 400.))),
                        events,
                        ..Default::default()
                    },
                    |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| {
                            out = show(ui, &schema, &mut values, &[]);
                        });
                    },
                );
                (out.rendered["brand_new_parameter"], values.get("brand_new_parameter").cloned())
            };
            let rect = frame(vec![]).0;
            let pos = Pos2::new(rect.right() - 1., rect.center().y);
            crate::click_at(&mut frame, pos);
            assert_eq!(frame(vec![]).1, Some(expected));
            // Two fast taps at opposite ends are distinct edits, not a reset.
            let left = Pos2::new(rect.left() + 1., rect.center().y);
            crate::click_at(&mut frame, left);
            assert_eq!(values["brand_new_parameter"].as_f64(), Some(min));
            assert_eq!(values["unrelated"], 44);
        }
    }
    #[test]
    fn empty_frames_preserve_non_step_migrated_json_and_emit_no_patch() {
        let schema = json!({"version":1,"groups":[{"id":"g","label":"Controls","controls":[
            {"id":"brightness","type":"slider","label":"Brightness","default":50,"min":0,"max":100,"step":1,"binding":{"target":"x"}},
            {"id":"size","type":"slider","label":"Size","default":1,"min":0.5,"max":3,"step":0.05,"binding":{"target":"y"}},
            {"id":"duration","type":"slider","label":"Duration","default":0.63,"min":0.2,"max":2.5,"step":0.01,"binding":{"target":"z"}}
        ]}]});
        let original = serde_json::from_value::<Map<String, Value>>(
            json!({"brightness":89.44271909999159,"size":1.200000047,"duration":0.63}),
        )
        .unwrap();
        let exact = serde_json::to_vec(&original).unwrap();
        let mut draft = action75_manager::pack_model::Draft::default();
        let selection = draft.select("migrated".into());
        draft.load(
            "migrated",
            selection,
            action75_manager::pack_model::Bundle {
                pack_id: "migrated".into(),
                schema: schema.clone(),
                values: original,
                revision: json!(2),
            },
        );
        let ctx = egui::Context::default();
        for _ in 0..5 {
            let mut out = Outcome::default();
            let _ = ctx.run(
                RawInput {
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 600.))),
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| {
                        out = show(ui, &schema, &mut draft.values, &[]);
                    });
                },
            );
            assert!(out.changed_fields.is_empty());
            assert!(out.errors.is_empty());
            assert!(draft.patch().is_empty());
            assert_eq!(serde_json::to_vec(&draft.values).unwrap(), exact);
        }
    }
    #[test]
    fn inline_same_id_palettes_use_each_files_name_and_rgb_not_global() {
        let legacy = vec![json!({"id":"same","name":"GLOBAL MUST NOT APPEAR","colors":[[1,2,3]]})];
        let a = json!({"palettes":[{"id":"same","name":"File Red","colors":[[240,50,80],[255,180,70]]}]});
        let b = json!({"palettes":[{"id":"same","name":"File Blue","colors":[[40,150,240],[90,220,200]]}]});
        let pa = palettes_for(&a, &legacy).unwrap();
        let pb = palettes_for(&b, &legacy).unwrap();
        assert_eq!(pa[0]["id"], pb[0]["id"]);
        assert_ne!(pa[0]["name"], pb[0]["name"]);
        assert_ne!(pa[0]["colors"], pb[0]["colors"]);
        assert_eq!(pa.len(), 2);
        assert_eq!(pa[1]["id"], "custom");
        assert!(palettes_for(&json!({"palettes":null}), &legacy).is_err());
    }
    #[test]
    fn actual_inline_preset_color_click_edits_that_files_colors() {
        use egui::{Event, Modifiers, PointerButton};
        for (name, rgb) in [
            ("File Red", json!([[240, 50, 80], [255, 180, 70]])),
            ("File Blue", json!([[40, 150, 240], [90, 220, 200]])),
        ] {
            let schema = json!({"version":1,"groups":[{"id":"g","label":"Colors","controls":[{"id":"combination","type":"palette","label":"Color set","default":{"preset":"same","colors":[[120,120,120]]},"maxColors":9,"allowSingleHue":true,"binding":{"target":"palette"},"palettes":[{"id":"same","name":name,"colors":rgb}]}]}]});
            let legacy =
                vec![json!({"id":"same","name":"GLOBAL MUST NOT APPEAR","colors":[[1,2,3]]})];
            let mut values = Map::from_iter([(
                "combination".into(),
                json!({"preset":"same","colors":[[120,120,120]]}),
            )]);
            let ctx = egui::Context::default();
            let mut out = Outcome::default();
            let mut output = egui::FullOutput::default();
            let mut frame = |events: Vec<Event>| {
                output = ctx.run(
                    RawInput {
                        screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(550., 650.))),
                        events,
                        ..Default::default()
                    },
                    |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| {
                            out = show(ui, &schema, &mut values, &legacy);
                        });
                    },
                );
                out.palette_editors["combination"][0]
            };
            let rect = frame(vec![]);
            let p = rect.center();
            frame(vec![Event::PointerMoved(p)]);
            frame(vec![Event::PointerButton {
                pos: p,
                button: PointerButton::Primary,
                pressed: true,
                modifiers: Modifiers::NONE,
            }]);
            frame(vec![Event::PointerButton {
                pos: p,
                button: PointerButton::Primary,
                pressed: false,
                modifiers: Modifiers::NONE,
            }]);
            assert_eq!(values["combination"]["preset"], "custom");
            assert_eq!(values["combination"]["colors"], rgb);
            assert!(egui::Popup::is_any_open(&ctx));
        }
    }
}
