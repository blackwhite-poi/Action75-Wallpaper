//! Borrow the controls for one frame. Page, search and scroll state are scoped
//! to the active pack. Editing one control never rewrites its neighbours.
use super::{Labels, Outcome, control_visible, show_controls, variant_playback};
use crate::ui_chrome::{self, Icon};
use eframe::egui::{self, RichText};
use serde_json::{Map, Value};
use std::collections::HashMap;

#[derive(Clone, Copy, Default, PartialEq, Eq, Hash, Debug)]
enum Page {
    #[default]
    Common,
    Background,
    Details,
}
const TABS: [(Page, &str); 3] = [
    (Page::Common, "常用"),
    (Page::Background, "背景"),
    (Page::Details, "细节"),
];

#[derive(Default, Clone, PartialEq)]
struct View {
    page: Page,
    search: Option<String>,
}

const ROLES: [&str; 8] = [
    "enabled",
    "style",
    "brightness",
    "opacity",
    "glow",
    "hue",
    "saturation",
    "color",
];

fn basic_rank(control: &Value) -> Option<usize> {
    let advanced = control["advanced"].as_bool();
    if advanced == Some(true) {
        return None;
    }
    ROLES
        .iter()
        .position(|&name| Some(name) == control["appearance"].as_str())
        .or_else(|| (advanced == Some(false)).then_some(ROLES.len()))
}

fn name<'a>(v: &'a Value, field: &str) -> Option<&'a str> {
    v[field].as_str().map(str::trim).filter(|s| !s.is_empty())
}

fn is_background(group: &Value, item: &Value) -> bool {
    // Older published packs can only be read. Keep their object boundaries
    // when they use the surface for compositing instead of panel ownership.
    if group["entity"] == "黑洞与吸积盘" {
        return false;
    }
    item["surface"] == "background"
        || matches!(
            group["entity"].as_str(),
            Some("背景" | "深空" | "夹板与底板")
        )
        || item["binding"]["target"]
            .as_str()
            .is_some_and(|s| s.starts_with("background."))
}

struct Section<'a> {
    key: &'a str,
    title: &'a str,
    title_en: Option<&'a str>,
    controls: Vec<&'a Value>,
    playback: Option<&'a Value>,
}

impl<'a> Section<'a> {
    fn new(key: &'a str, title: &'a str) -> Self {
        Self {
            key,
            title,
            title_en: None,
            controls: Vec::new(),
            playback: None,
        }
    }

    fn with_english(mut self, title: Option<&'a str>) -> Self {
        self.title_en = title;
        self
    }

    fn matches(&self, c: &Value, query: &str) -> bool {
        query.is_empty()
            || action75_manager::i18n::matches(self.title, query)
            || self.title_en.is_some_and(|s| s.to_lowercase().contains(query))
            || c["palettes"].as_array().into_iter().flatten().any(|p| {
                ["name", "nameEn"].iter().any(|k| name(p, k)
                    .is_some_and(|s| action75_manager::i18n::matches(s, query)))
            })
            || (self.key.is_empty() && action75_manager::i18n::matches(master_label(c), query))
            || c["options"].as_array().into_iter().flatten().any(|o| {
                ["label", "labelEn"].iter().any(|k| name(o, k)
                    .is_some_and(|s| action75_manager::i18n::matches(s, query)))
            })
            || ["label", "labelEn", "id"]
                .iter()
                .any(|&key| name(c, key).is_some_and(|s| action75_manager::i18n::matches(s, query)))
    }

    fn visible(&self, values: &Map<String, Value>, query: &str) -> bool {
        self.playback.is_some_and(|group| {
            self.matches(group, query)
                || "播放随机间隔顺序".contains(query)
                || "playback random interval order".contains(query)
                || group["controls"]
                    .as_array()
                    .into_iter()
                    .flatten()
                    .any(|c| self.matches(c, query))
        }) || self
            .controls
            .iter()
            .any(|c| control_visible(c, values) && self.matches(c, query))
    }
}

#[derive(Default)]
pub(super) struct Layout<'a> {
    pages: [Vec<Section<'a>>; 3],
    view: View,
    reset_scroll: bool,
}

impl<'a> Layout<'a> {
    #[cfg(test)]
    pub(super) fn expand_for_test(&mut self) {
        // An empty search shows every section without forcing color popups open.
        self.view.search = Some(String::new());
    }

    pub(super) fn build(groups: &'a [Value]) -> Self {
        let mut result = Self::default();
        let mut common = HashMap::new();
        let mut titles = HashMap::new();
        let mut backdrop = Section::new("", "背景");
        let mut light = None;
        let mut rank = u8::MAX;
        for group in groups {
            for c in group["controls"].as_array().into_iter().flatten() {
                if let Some(r) = master_rank(c)
                    && r < rank
                    && is_background(group, c)
                {
                    light = Some(c);
                    rank = r;
                }
            }
            if let (Some(entity), Some(label)) = (name(group, "entity"), name(group, "label"))
                && entity.is_ascii()
                && label
                    .chars()
                    .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c))
            {
                titles.entry(entity).or_insert(label);
            }
        }
        for group in groups {
            let id = name(group, "id").unwrap_or("");
            let label = name(group, "label").unwrap_or("外观");
            let key = name(group, "entity").unwrap_or(id);
            let title = titles
                .get(key)
                .copied()
                .or(name(group, "entity"))
                .unwrap_or(label);
            // Prefer the explicit key-triggered subject when the entity is
            // just its shorter form. Grouping still uses the declared key.
            let title = if label.strip_prefix("按键") == Some(title) { label } else { title };
            // Keep the original entity and section keys for grouping and UI state.
            let label_en = name(group, "labelEn");
            let entity_en = name(group, "entityEn").or_else(|| (title == label).then_some(label_en).flatten());
            let advanced = name(group, "advancedLabel").unwrap_or(label);
            let advanced_en = name(group, "advancedLabelEn").or_else(|| (advanced == label).then_some(label_en).flatten());
            let mut background = Section::new(id, title).with_english(entity_en);
            let mut effects = Section::new(id, advanced).with_english(advanced_en);
            let mut secondary = Section::new(id, advanced).with_english(advanced_en);
            if variant_playback::is_group(group) {
                let mut playback = Section::new(id, label).with_english(label_en);
                playback.playback = Some(group);
                result.pages[Page::Details as usize].push(playback);
            }
            for c in variant_playback::regular_controls(group) {
                let basic = basic_rank(c).is_some();
                if is_background(group, c) {
                    if c["id"] == "backgroundOpacity" || light.is_some_and(|v| std::ptr::eq(v, c)) {
                        backdrop.controls.push(c);
                    } else if basic {
                        background.controls.push(c);
                    } else {
                        secondary.controls.push(c);
                    }
                } else if basic {
                    let target = &mut result.pages[Page::Common as usize];
                    let idx = *common.entry(key).or_insert_with(|| {
                        target.push(Section::new(key, title).with_english(entity_en));
                        target.len() - 1
                    });
                    target[idx].controls.push(c);
                } else {
                    effects.controls.push(c);
                }
            }
            if !background.controls.is_empty() {
                result.pages[Page::Background as usize].push(background);
            }
            if !secondary.controls.is_empty() {
                let sections = &mut result.pages[Page::Background as usize];
                if let Some(previous) = sections.last_mut()
                    && previous.key == id
                    && previous.title == secondary.title
                {
                    previous.controls.extend(secondary.controls);
                } else {
                    sections.push(secondary);
                }
            }
            if !effects.controls.is_empty() {
                result.pages[Page::Details as usize].push(effects);
            }
        }
        // Preserve the author's order within each role. Sort only the small
        // basic groups, never the motion/interaction or calibration sequences.
        for group in &mut result.pages[Page::Common as usize] {
            group.controls.sort_by_key(|c| basic_rank(c));
        }
        if !backdrop.controls.is_empty() {
            backdrop
                .controls
                .sort_by_key(|c| c["id"] == "backgroundOpacity");
            result.pages[Page::Background as usize].insert(0, backdrop);
        }
        result
    }

    pub(super) fn navigation(&mut self, ui: &mut egui::Ui, values: &Map<String, Value>) {
        let id = ui.make_persistent_id("inspector-tabs");
        let mut state = ui.data(|d| d.get_temp::<View>(id)).unwrap_or_default();
        let before = state.clone();
        let available = |page: Page| self.pages[page as usize].iter().any(|s| s.visible(values, ""));
        if !available(state.page) {
            state.page = [Page::Common, Page::Details, Page::Background]
                .into_iter()
                .find(|p| available(*p))
                .unwrap_or_default();
        }
        let count = TABS.iter().filter(|(page, _)| available(*page)).count();
        if count == 0 {
            return;
        }
        ui.horizontal(|ui| {
            crate::frost::controls::segmented(ui, id.with("sliding-glass"), |ui| {
                if let Some(input) = &mut state.search {
                    let width = (ui.available_width() - 30.).max(60.);
                    let field = id.with("parameter-query");
                    if ui.data_mut(|d| d.remove_temp::<bool>(id.with("focus"))).is_some() {
                        ui.memory_mut(|m| m.request_focus(field));
                    }
                    ui_chrome::input::single(
                        ui, field,
                        egui::TextEdit::singleline(input)
                            .layouter(&mut action75_manager::i18n::editable)
                            .margin(egui::Margin::symmetric(8, 0))
                            .frame(false)
                            .min_size(egui::vec2(width, 30.))
                            .desired_width(width - 16.)
                            .char_limit(64),
                        "搜索所有参数",
                    );
                    if ui_chrome::icon_button(ui, Icon::CloseWindow, "退出搜索", 24.).clicked()
                        || ui.input_mut(|i| i.consume_key(egui::Modifiers::NONE, egui::Key::Escape))
                    {
                        state.search = None;
                    }
                    None
                } else {
                    let width = ((ui.available_width() - 27.) / count as f32 - 1.).clamp(34., 86.);
                    ui.spacing_mut().button_padding = egui::vec2(1., 3.);
                    let accent = crate::frost::accent(ui);
                    let mut target = None;
                    for (page, label) in TABS {
                        if !available(page) {
                            continue;
                        }
                        let active = state.page == page;
                        let text = if action75_manager::i18n::english() {
                            let short = match page {
                                Page::Common => "Main",
                                Page::Background if width < 64. => "Base",
                                Page::Background => "Backdrop",
                                Page::Details => "Details",
                            };
                            RichText::new(short).size(if width < 60. { 11. } else { 13. })
                        } else {
                            RichText::new(label).size(if width < 45. { 13. } else { 14. })
                        };
                        let key = id.with(("tab", page));
                        let fade = crate::ui_style::animate(ui.ctx(), key, active, 0.18);
                        let ink = crate::ui_style::mix(ui.visuals().weak_text_color(), accent, fade);
                        let r = ui.add_sized([width, 30.], egui::Button::new(text.color(ink)).frame(false))
                            .on_hover_cursor(egui::CursorIcon::PointingHand);
                        if r.clicked() {
                            state.page = page;
                        }
                        if state.page == page {
                            target = Some((page as usize, r.rect));
                        }
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if ui_chrome::icon_button(ui, Icon::Search, "搜索所有参数", 24.).clicked() {
                            state.search = Some(String::new());
                            ui.data_mut(|d| d.insert_temp(id.with("focus"), true));
                        }
                    });
                    target
                }
            });
        });
        ui.add_space(11.);
        self.reset_scroll = before != state;
        if self.reset_scroll {
            ui.data_mut(|d| d.insert_temp(id, state.clone()));
        }
        self.view = state;
    }

    pub(super) fn scroll_key(&self) -> (u8, bool) {
        (self.view.page as u8, self.view.search.is_some())
    }

    pub(super) fn reset_scroll(&self) -> bool {
        self.reset_scroll
    }

    pub(super) fn show(
        &self,
        ui: &mut egui::Ui,
        values: &mut Map<String, Value>,
        palettes: &[Value],
        out: &mut Outcome,
    ) {
        let query = self
            .view
            .search
            .as_deref()
            .unwrap_or_default()
            .trim()
            .to_lowercase();
        let mut first = true;
        let all = ui.memory(|m| m.everything_is_visible());
        for (page, _) in TABS {
            if !all && self.view.search.is_none() && self.view.page != page {
                continue;
            }
            let sections = &self.pages[page as usize];
            let long =
                sections.len() > 1 && sections.iter().map(|s| s.controls.len()).sum::<usize>() > 12;
            for s in sections {
                if !s.visible(values, &query) {
                    continue;
                }
                if !first {
                    ui.add_space(5.);
                    let (line, _) = ui.allocate_exact_size(
                        egui::vec2(ui.available_width(), 1.), egui::Sense::hover(),
                    );
                    ui.painter().hline(
                        line.x_range(), line.center().y,
                        egui::Stroke::new(1_f32, ui.visuals().text_color().gamma_multiply(0.12)),
                    );
                    ui.add_space(12.);
                }
                let open = first;
                first = false;
                if let Some(group) = s.playback {
                    if let Err(error) = variant_playback::show(ui, group, values, out) {
                        out.errors.push(error.into());
                    }
                    continue;
                }
                let mut draw = |ui: &mut egui::Ui| {
                    let controls = s.controls.iter().copied().filter(|c| s.matches(c, &query));
                    let labels = match page {
                        Page::Background if s.key.is_empty() => Labels::Background,
                        Page::Common if self.view.search.is_none() && !s.key.is_empty() && s.title != "背景" => {
                            Labels::Common { title: s.title, controls: &s.controls }
                        }
                        _ => Labels::Full,
                    };
                    show_controls(ui, controls, values, palettes, out, labels);
                };
                let title = if action75_manager::i18n::english() {
                    s.title_en.unwrap_or(s.title)
                } else {
                    s.title
                };
                let heading = RichText::new(title).size(16.).strong();
                if long && self.view.search.is_none() && !s.key.is_empty() && !all {
                    egui::CollapsingHeader::new(heading)
                        .id_salt(("section", page, s.key, s.title))
                        .default_open(open)
                        .show(ui, draw);
                } else {
                    if (!s.key.is_empty() && s.title != "背景") || self.view.search.is_some() {
                        ui.label(heading);
                        ui.add_space(6.);
                    }
                    draw(ui);
                }
            }
        }
        if first && self.view.search.is_some() {
            ui.weak("没有匹配的可见参数");
        }
    }
}

fn master_rank(c: &Value) -> Option<u8> {
    if c["type"] != "slider" {
        return None;
    }
    if c["id"] == "backgroundBrightness" || c["binding"]["target"] == "background.brightness" {
        return Some(0);
    }
    (c["appearance"] == "brightness" && c["advanced"] != true).then_some(1)
}

pub(super) fn master_label(c: &Value) -> &str {
    if action75_manager::i18n::english() && let Some(label) = name(c, "labelEn") {
        return label;
    }
    if c["id"] == "backgroundOpacity" {
        "背景不透明度"
    } else {
        "背景亮度"
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::collections::HashSet;

    #[test]
    fn mixed_groups_keep_light_and_opacity_first_without_stealing_the_trim() {
        let groups = json!([
            {"id":"theme","label":"外观","controls":[
                {"id":"theme","appearance":"style"},
                {"id":"backgroundOpacity","type":"slider","surface":"background","appearance":"opacity"},
                {"id":"trim","type":"slider","surface":"background","appearance":"brightness"},
                {"id":"speed","advanced":true}]},
            {"id":"back","label":"灯饰","controls":[
                {"id":"backgroundBrightness","label":"灯饰总亮度","type":"slider","surface":"background","appearance":"brightness"}]}
        ]);
        let layout = Layout::build(groups.as_array().unwrap());
        let ids = |page: Page| {
            layout.pages[page as usize]
                .iter()
                .flat_map(|s| s.controls.iter())
                .map(|c| c["id"].as_str().unwrap())
                .collect::<Vec<_>>()
        };
        assert_eq!(ids(Page::Common), ["theme"]);
        assert_eq!(
            ids(Page::Background),
            ["backgroundBrightness", "backgroundOpacity", "trim"]
        );
        assert_eq!(ids(Page::Details), ["speed"]);
        let head = &layout.pages[1][0];
        assert!(head.matches(head.controls[0], "背景亮度"));
        assert!(!head.matches(head.controls[1], "背景亮度"));
    }

    #[test]
    fn same_object_merges_basic_roles_while_details_keep_their_own_subjects() {
        let groups = json!([
            {"id":"a","label":"Look","entity":"Orb","advancedLabel":"尺寸","controls":[
                {"id":"duration","advanced":false},{"id":"light","appearance":"brightness"},
                {"id":"glow","appearance":"glow","advanced":true}]},
            {"id":"b","entity":"Shadow","label":"光球","controls":[{"id":"shadow","advanced":false}]},
            {"id":"c","entity":"Orb","label":"光球","advancedLabel":"运动","controls":[
                {"id":"speed"},{"id":"power","appearance":"brightness"}]}
        ]);
        let layout = Layout::build(groups.as_array().unwrap());
        assert_eq!(layout.pages[0].len(), 2);
        assert_eq!(layout.pages[0][0].title, "光球");
        assert_ne!(layout.pages[0][0].key, layout.pages[0][1].key);
        assert_eq!(
            layout.pages[0][0]
                .controls
                .iter()
                .map(|c| c["id"].as_str().unwrap())
                .collect::<Vec<_>>(),
            ["light", "power", "duration"]
        );
        assert_eq!(
            layout.pages[2].iter().map(|s| s.title).collect::<Vec<_>>(),
            ["尺寸", "运动"]
        );
    }

    #[test]
    fn search_finds_live_conditional_values_across_tabs_and_never_edits_them() {
        let schema = json!({"groups":[{"id":"flow","label":"光效","controls":[
            {"id":"mode","label":"开关","type":"toggle","default":false,"advanced":false},
            {"id":"basic","label":"主光","type":"toggle","default":false,"appearance":"enabled","visibleWhen":{"id":"mode","equals":true}},
            {"id":"extra","label":"余光","type":"toggle","default":true,"appearance":"color","advanced":true,"visibleWhen":{"id":"mode","equals":false}},
            {"id":"lamp","label":"灯光","type":"toggle","surface":"background","default":true}
        ]}]});
        let mut layout = Layout::build(schema["groups"].as_array().unwrap());
        layout.view.search = Some("光".into());
        let mut values = action75_manager::pack_model::defaults(&schema);
        let ctx = egui::Context::default();
        for mode in [false, true, false] {
            values.insert("mode".into(), json!(mode));
            let before = values.clone();
            let _ = ctx.run(Default::default(), |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    let mut out = Outcome::default();
                    layout.show(ui, &mut values, &[], &mut out);
                    assert!(out.errors.is_empty() && out.changed_fields.is_empty());
                    assert_eq!(before, values);
                    assert!(out.rendered.contains_key("lamp"));
                    assert!(
                        out.rendered
                            .contains_key(if mode { "basic" } else { "extra" })
                    );
                    assert!(
                        !out.rendered
                            .contains_key(if mode { "extra" } else { "basic" })
                    );
                });
            });
        }
    }

    #[test]
    fn every_installed_schema_has_exactly_one_place_for_each_control() {
        let root = std::env::var_os("ACTION75_SETTINGS_LIBRARY")
            .map(std::path::PathBuf::from)
            .unwrap_or_else(|| {
                std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../wallpapers-native")
            });
        let mut checked = 0;
        let mut total = 0;
        for dir in std::fs::read_dir(&root).unwrap() {
            let path = dir.unwrap().path().join("settings.json");
            if !path.is_file() {
                continue;
            }
            let schema: Value = serde_json::from_slice(&std::fs::read(&path).unwrap()).unwrap();
            let groups = schema["groups"].as_array().unwrap();
            let layout = Layout::build(groups);
            let expected: HashSet<_> = groups
                .iter()
                .flat_map(variant_playback::regular_controls)
                .map(|c| c["id"].as_str().unwrap())
                .collect();
            let mut seen = HashSet::new();
            for s in layout.pages.iter().flatten() {
                for c in &s.controls {
                    assert!(
                        seen.insert(c["id"].as_str().unwrap()),
                        "{path:?} duplicate {c}"
                    );
                }
            }
            assert_eq!(seen, expected, "{path:?}");
            let background = &layout.pages[Page::Background as usize];
            assert!(!background.is_empty(), "{path:?}");
            assert_eq!(background[0].key, "", "{path:?}");
            let light = background[0].controls[0];
            assert!(master_rank(light).is_some(), "{path:?} {light}");
            if expected.contains("backgroundOpacity") {
                assert_eq!(
                    background[0].controls[1]["id"], "backgroundOpacity",
                    "{path:?}"
                );
            }
            total += groups
                .iter()
                .map(|g| g["controls"].as_array().unwrap().len())
                .sum::<usize>();
            checked += 1;
        }
        assert!(checked > 0);
        println!("Checked {checked} packs and {total} controls in {root:?}");
    }
}
