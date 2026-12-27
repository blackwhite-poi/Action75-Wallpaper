//! The authored catalog, pack JSON, IPC and saved values always use their original keys.
//! Only localize the presentation layer. Unknown text (including file names) passes through.
use eframe::egui::{self, text::LayoutJob};
use serde::{Deserialize, Serialize};
use std::{
    borrow::Cow,
    collections::HashMap,
    sync::{
        Arc, LazyLock,
        atomic::{AtomicBool, Ordering},
    },
};

#[derive(Default, Debug, Clone, Copy, Eq, PartialEq, Serialize, Deserialize)]
pub enum Language {
    #[serde(rename = "en-US")]
    English,
    #[default]
    #[serde(rename = "zh-CN", other)]
    Chinese,
}

static ENGLISH: AtomicBool = AtomicBool::new(false);

pub fn english() -> bool {
    ENGLISH.load(Ordering::Relaxed)
}
pub fn set(language: Language) {
    ENGLISH.store(language == Language::English, Ordering::Relaxed);
}
pub fn install(language: Language) {
    set(language);
    let _ = egui::epaint::text::BEFORE_LAYOUT.set(localize_job);
}

fn wallpaper_titles() -> HashMap<String, String> {
    // The tray embeds just this JSON object as a C++ raw string.
    let raw = include_str!("../../../native/windows-player/include/WallpaperTitles.inc").trim();
    let json = raw
        .strip_prefix("R\"titles(")
        .and_then(|s| s.strip_suffix(")titles\""))
        .expect("embedded wallpaper title literal");
    serde_json::from_str(json).expect("embedded English wallpaper titles")
}

static WORDS: LazyLock<HashMap<String, String>> = LazyLock::new(|| {
    let mut words: HashMap<String, String> =
        serde_json::from_str(include_str!("i18n/en.json")).expect("embedded English catalog");
    words.extend(wallpaper_titles());
    words
});

// Match only complete, known messages. Preserve interpolated content verbatim except for
// nested known messages. The longest literal match wins over generic suffixes like counts.
struct Template {
    parts: Vec<&'static str>,
    output: &'static str,
}
static MESSAGES: LazyLock<Vec<Template>> = LazyLock::new(|| {
    let mut list = Vec::new();
    for (key, value) in WORDS.iter() {
        if !key.contains('{') {
            continue;
        }
        let mut rest = key.as_str();
        let mut parts = Vec::new();
        while let Some((before, after)) = rest.split_once('{') {
            let Some((_, tail)) = after.split_once('}') else {
                break;
            };
            parts.push(before);
            rest = tail;
        }
        parts.push(rest);
        if parts.len() > 1 {
            list.push(Template {
                parts,
                output: value,
            });
        }
    }
    list.sort_by_key(|m| {
        (
            std::cmp::Reverse(m.parts.iter().map(|x| x.len()).sum::<usize>()),
            m.output,
        )
    });
    list
});
// A template can match only its first literal's initial character (or every
// character, when the first argument comes first). Keep the existing sorted
// priority, including wildcard entries, instead of scanning the complete
// dictionary on every dynamic label and each recursive interpolation.
struct MessageIndex {
    first: HashMap<char, Vec<&'static Template>>,
    any: Vec<&'static Template>,
}
static MESSAGE_INDEX: LazyLock<MessageIndex> = LazyLock::new(|| {
    let mut first = HashMap::new();
    let mut any = Vec::new();
    for template in MESSAGES.iter() {
        if let Some(c) = template.parts[0].chars().next() {
            first.entry(c).or_insert_with(Vec::new);
        } else {
            any.push(template);
        }
    }
    for (c, candidates) in &mut first {
        candidates.extend(MESSAGES.iter().filter(|template| {
            template.parts[0].chars().next().is_none_or(|initial| initial == *c)
        }));
    }
    MessageIndex { first, any }
});

fn message_candidates(input: &str) -> &'static [&'static Template] {
    input.chars().next().and_then(|c| MESSAGE_INDEX.first.get(&c))
        .unwrap_or(&MESSAGE_INDEX.any)
}

impl Template {
    fn render(&self, input: &str, depth: usize) -> Option<String> {
        let mut rest = input.strip_prefix(self.parts[0])?;
        // In particular, avoid collecting arguments for the wildcard-prefix
        // templates that cannot match the final literal.
        if !rest.ends_with(*self.parts.last()?) {
            return None;
        }
        let mut args = Vec::new();
        for (i, part) in self.parts[1..].iter().enumerate() {
            if i + 2 == self.parts.len() {
                args.push(rest.strip_suffix(part)?);
            } else {
                let (arg, tail) = rest.split_once(part)?;
                args.push(arg);
                rest = tail;
            }
        }
        let mut out = String::new();
        let mut format = self.output;
        while let Some((prefix, tail)) = format.split_once('{') {
            out.push_str(prefix);
            let (index, suffix) = tail.split_once('}')?;
            let arg = args.get(index.parse::<usize>().ok()?)?;
            out.push_str(&translate(arg, depth + 1));
            format = suffix;
        }
        out.push_str(format);
        Some(out)
    }
}

fn translate(input: &str, depth: usize) -> Cow<'_, str> {
    if input.is_ascii() || depth > 5 {
        return Cow::Borrowed(input);
    }
    if let Some(value) = WORDS.get(input) {
        return Cow::Borrowed(value);
    }
    if !input
        .chars()
        .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c))
    {
        return Cow::Borrowed(input);
    }
    if input.contains('\n') {
        return Cow::Owned(
            input
                .split('\n')
                .map(|s| translate(s, depth + 1))
                .collect::<Vec<_>>()
                .join("\n"),
        );
    }
    // Drive and UNC paths can contain arbitrary words, including known captions.
    if input.as_bytes().get(1) == Some(&b':') || input.starts_with(r"\\") {
        return Cow::Borrowed(input);
    }
    for template in message_candidates(input) {
        if let Some(out) = template.render(input, depth) {
            return Cow::Owned(out);
        }
    }
    for sep in [" · ", "  ", "：", "，", "。", "；", " "] {
        if let Some((a, b)) = input.split_once(sep) {
            let left = translate(a, depth + 1);
            let right = translate(b, depth + 1);
            if left != a || right != b {
                let joiner = match sep {
                    "：" => ": ",
                    "，" => ", ",
                    "。" | "；" => ". ",
                    other => other,
                };
                return Cow::Owned(format!("{left}{joiner}{right}"));
            }
        }
    }
    Cow::Borrowed(input)
}

pub fn tr(text: &str) -> String {
    if english() {
        translate(text, 0).into_owned()
    } else {
        text.to_owned()
    }
}

/// Read author text from the same object, never from a global translation map.
/// An older or incomplete pack falls through to the original display logic.
pub fn authored<'a>(object: &'a serde_json::Value, key: &str) -> Option<&'a str> {
    object.get(key)?.as_str().map(str::trim).filter(|s| !s.is_empty())
}

pub fn display<'a>(object: &'a serde_json::Value, key: &str, en: &str) -> Option<&'a str> {
    if english() && let Some(value) = authored(object, en) {
        return Some(value);
    }
    object.get(key)?.as_str()
}

pub fn pack_title<'a>(pack: &'a serde_json::Value, fallback: &'a str) -> Cow<'a, str> {
    if english() && let Some(name) = authored(pack, "nameEn") {
        return Cow::Borrowed(name);
    }
    title(pack["id"].as_str().unwrap_or_default(), pack["name"].as_str().unwrap_or(fallback))
}

pub fn pack_description(pack: &serde_json::Value) -> Cow<'_, str> {
    if english() && let Some(text) = authored(pack, "descriptionEn") {
        return Cow::Borrowed(text);
    }
    description(pack["id"].as_str().unwrap_or_default(), pack["description"].as_str().unwrap_or_default())
}

pub fn matches(text: &str, lower_query: &str) -> bool {
    lower_query.is_empty()
        || text.to_lowercase().contains(lower_query)
        || WORDS
            .get(text)
            .is_some_and(|s| s.to_lowercase().contains(lower_query))
}

// Two installed works share their Chinese title. Always keep their IDs distinct.
pub fn english_title<'a>(id: &str, name: &'a str) -> Cow<'a, str> {
    if id == "ferrofluid-sculpt" && name == "磁流体" {
        Cow::Borrowed("Ferrofluid Sculpture")
    } else {
        translate(name, 0)
    }
}

pub fn title<'a>(id: &str, name: &'a str) -> Cow<'a, str> {
    if english() {
        english_title(id, name)
    } else {
        Cow::Borrowed(name)
    }
}

pub fn description<'a>(id: &str, description: &'a str) -> Cow<'a, str> {
    if !english() {
        return Cow::Borrowed(description);
    }
    if !description.is_empty() {
        return translate(description, 0);
    }
    Cow::Borrowed(match id {
        "ferrofluid-sculpt" => {
            "Raise magnetic spikes from a pool of liquid metal. Change the finish, viscosity and magnetic pull."
        }
        "game-of-life" => {
            "Seed a cellular world with each press. Choose the rules, colors and sound of each generation."
        }
        "watch-escapement" => {
            "Wind a mechanical watch as you type. Adjust the metal finish, gears and automatic winding."
        }
        _ => "",
    })
}

fn localize_job(job: &mut LayoutJob) {
    if !english() || job.text.is_ascii() || job.sections.is_empty() {
        return;
    }
    let mut result = String::with_capacity(job.text.len());
    for section in &mut job.sections {
        let start = result.len();
        result.push_str(&translate(&job.text[section.byte_range.clone()], 0));
        section.byte_range = start..result.len();
    }
    job.text = result;
}

/// TextEdit indexes into the original buffer. Never translate its contents.
pub fn editable(ui: &egui::Ui, buffer: &dyn egui::TextBuffer, _: f32) -> Arc<egui::Galley> {
    let job = LayoutJob::simple_singleline(
        buffer.as_str().to_owned(),
        egui::TextStyle::Body.resolve(ui.style()),
        ui.visuals().text_color(),
    );
    ui.fonts_mut(|fonts| fonts.layout_job_verbatim(job))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::storage::Preferences;
    use serde_json::json;

    #[test]
    fn old_and_unrecognized_preferences_default_to_chinese() {
        for value in [json!({}), json!({"language":"fr-FR"})] {
            assert_eq!(
                serde_json::from_value::<Preferences>(value)
                    .unwrap()
                    .interface
                    .language,
                Language::Chinese
            );
        }
        assert_eq!(serde_json::to_value(Language::Chinese).unwrap(), "zh-CN");
        assert_eq!(serde_json::to_value(Language::English).unwrap(), "en-US");
    }

    #[test]
    fn every_shared_title_is_unique_to_the_title_catalog_and_searchable() {
        let ui: HashMap<String, String> = serde_json::from_str(include_str!("i18n/en.json")).unwrap();
        let titles = wallpaper_titles();
        assert_eq!(titles.len(), 110);
        for (name, english) in titles {
            assert!(!ui.contains_key(&name), "duplicate title: {name}");
            assert_eq!(english_title("user", &name), english);
            assert!(matches(&name, &english.to_lowercase()), "{name}");
        }
    }

    #[test]
    fn wallpaper_titles_remain_searchable_and_distinct_from_the_tray_fallback() {
        assert_eq!(english_title("ferrofluid-sculpt", "磁流体"), "Ferrofluid Sculpture");
        assert_eq!(english_title("other", "磁流体"), "Magnetic Fluid");
        assert_eq!(english_title("other", "水波"), "Water Ripples");
        assert!(matches("水波", "ripples"));
        assert_eq!(english_title("user", "设置"), "Settings");
        assert_eq!(english_title("user", "未收录的自定义壁纸"), "未收录的自定义壁纸");
    }

    #[test]
    fn known_messages_keep_values_and_identifiers() {
        assert!(matches("黑洞 · Black Hole", "black hole"));
        assert!(matches("背景亮度", "brightness"));
        assert!(matches("背景亮度", "背景"));
        assert_eq!(translate("D:/用户/壁纸", 0), "D:/用户/壁纸");
        assert_eq!(
            translate("已导入「黑洞 · Black Hole」", 0),
            "Imported Black Hole"
        );
        assert_eq!(translate("加载中 7 秒", 0), "Loading 7 s");
        assert_eq!(translate("背景不透明度", 0), "Background opacity");
        assert_eq!(translate("特效 · 已选 17 项", 0), "Effects · 17 selected");
        assert_eq!(
            translate("壁纸 ID-78 加载失败，读取超时", 0),
            "Cannot load wallpaper ID-78. Read timed out"
        );
        assert_eq!(
            translate("ZIP 解压失败，D:/资料库", 0),
            "Extraction failed. D:/资料库"
        );
    }

    #[test]
    fn execution_choice_and_save_are_distinct_from_loading() {
        assert_eq!(translate("等待选择执行方式", 0), "Choose a mode");
        assert_eq!(translate("正在保存执行方式", 0), "Saving mode…");
        assert_eq!(translate("已等待 12 秒", 0), "Waiting 12 s");
        assert_eq!(translate("结果未知", 0), "Unconfirmed");
        assert_eq!(translate("已提交，未保存", 0), "Submitted, unsaved");
    }

    #[test]
    fn preview_distinguishes_an_unknown_target_from_an_update() {
        assert_eq!(translate("最新版本待确认", 0), "Latest version unconfirmed");
        assert_eq!(translate("壁纸包已更新", 0), "Wallpaper updated");
        assert_eq!(
            translate("壁纸库未提供目标版本，暂时无法预览这款壁纸。", 0),
            "The library did not report the target version. Preview is unavailable."
        );
    }

    #[test]
    fn unconfirmed_save_keeps_the_reason_and_full_path() {
        assert_eq!(
            translate("壁纸版本已变化，尚未确认是否为最新版本。", 0),
            "The wallpaper version changed. The latest version has not been confirmed."
        );
        for detail in ["unavailable", "播放设备已断开", "stale revision"] {
            assert_eq!(translate(&format!("上次参数已保存，但播放失败。{detail}"), 0),
                       format!("Settings were saved, but playback failed. {detail}"));
            assert_eq!(translate(&format!("壁纸参数保存结果未知。{detail}"), 0),
                       format!("Settings save unconfirmed. {detail}"));
        }
        assert_eq!(
            translate(r"上次参数已保存，但播放失败。请重试读取。\\server\壁纸\设置", 0),
            r"Settings were saved, but playback failed. Click Reload to check. \\server\壁纸\设置"
        );
        assert_eq!(
            translate("壁纸参数保存结果未知，请重试读取。读取超时", 0),
            "Settings save unconfirmed. Click Reload to check. Read timed out"
        );
        assert_eq!(
            translate(r"壁纸参数保存结果未知，请重试读取。D:\壁纸 库\已提交，未保存\设置.json", 0),
            r"Settings save unconfirmed. Click Reload to check. D:\壁纸 库\已提交，未保存\设置.json"
        );
    }

    #[test]
    fn indexed_messages_keep_all_possible_matches_in_original_order() {
        let mut samples: Vec<String> = WORDS.keys().cloned().collect();
        for template in MESSAGES.iter() {
            for arg in ["ARG", "", "壁纸 · 背景", "D:/资料库", "无法读取：设置"] {
                let sample = template.parts.join(arg);
                samples.push(format!("{sample} suffix"));
                samples.push(format!("prefix {sample}"));
                samples.push(sample);
            }
        }
        samples.extend(["任意未登记的文本", "", "ABC", "\u{1f4a1} 未知"]
            .into_iter().map(str::to_owned));
        for input in samples {
            let candidates = message_candidates(&input);
            let expected: Vec<_> = MESSAGES.iter()
                .filter(|template| input.starts_with(template.parts[0]))
                .map(|template| std::ptr::from_ref(template)).collect();
            let actual: Vec<_> = candidates.iter().copied()
                .filter(|template| input.starts_with(template.parts[0]))
                .map(std::ptr::from_ref).collect();
            assert_eq!(actual, expected, "{input}");
        }
    }

    #[test]
    fn suffix_precheck_rejects_only_impossible_template_matches() {
        for template in MESSAGES.iter() {
            for arg in ["ARG", "", "壁纸 · 背景", "D:/资料库", "无法读取：设置"] {
                let sample = template.parts.join(arg);
                for input in [sample.clone(), format!("{sample} suffix"), format!("prefix {sample}")] {
                    let expected = if let Some(mut rest) = input.strip_prefix(template.parts[0]) {
                        let mut possible = true;
                        for (i, part) in template.parts[1..].iter().enumerate() {
                            if i + 2 == template.parts.len() {
                                possible = rest.strip_suffix(part).is_some();
                            } else if let Some((_, tail)) = rest.split_once(part) {
                                rest = tail;
                            } else {
                                possible = false;
                                break;
                            }
                        }
                        possible
                    } else { false };
                    assert_eq!(template.render(&input, 0).is_some(), expected, "{input}");
                }
            }
        }
    }

    #[test]
    fn catalog_is_complete_and_templates_accept_all_arguments() {
        assert!(WORDS.len() > 5000);
        for (key, value) in WORDS.iter() {
            assert!(
                !value.trim().is_empty()
                    && !value
                        .chars()
                        .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c)),
                "{key}"
            );
        }
        for t in MESSAGES.iter() {
            let sample = t.parts.join("ARG");
            let output = t.render(&sample, 0).expect("invalid placeholder");
            assert_eq!(output.matches("ARG").count(), t.parts.len() - 1, "{sample}");
            let rendered = translate(&sample, 0);
            assert!(
                !rendered
                    .chars()
                    .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c)),
                "{sample} => {rendered}"
            );
        }
    }
}
