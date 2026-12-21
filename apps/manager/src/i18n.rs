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

static WORDS: LazyLock<HashMap<String, String>> = LazyLock::new(|| {
    serde_json::from_str(include_str!("i18n/en.json")).expect("embedded English catalog")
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
impl Template {
    fn render(&self, input: &str, depth: usize) -> Option<String> {
        let mut rest = input.strip_prefix(self.parts[0])?;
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
    for template in MESSAGES.iter() {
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
