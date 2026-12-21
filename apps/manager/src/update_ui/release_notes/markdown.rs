//! Deliberately text-only. No web view, URL handlers, image or font loads.
use eframe::egui::{self, Color32, FontId, Stroke, TextFormat, Ui, text::LayoutJob};

#[derive(Debug, PartialEq)]
enum Kind<'a> {
    Heading,
    Bullet,
    Number(&'a str),
    Quote,
    Code,
    Paragraph,
}

fn classify(line: &str) -> (Kind<'_>, &str) {
    let hashes = line.bytes().take_while(|&c| c == b'#').count();
    if (1..=6).contains(&hashes) && line[hashes..].starts_with(' ') {
        return (Kind::Heading, line[hashes..].trim_start());
    }
    if let Some(text) = line.strip_prefix('>') {
        return (Kind::Quote, text.trim_start());
    }
    if line.starts_with(['-', '*', '+']) && line.as_bytes().get(1) == Some(&b' ') {
        return (Kind::Bullet, line[2..].trim_start());
    }
    let n = line.bytes().take_while(u8::is_ascii_digit).count();
    if (1..=4).contains(&n) && (line[n..].starts_with(". ") || line[n..].starts_with(") ")) {
        return (Kind::Number(&line[..n + 1]), line[n + 2..].trim_start());
    }
    (Kind::Paragraph, line)
}

fn inline(mut text: &str, base: TextFormat, accent: Color32) -> LayoutJob {
    let mut job = LayoutJob::default();
    // A pathological line with thousands of unmatched brackets must not
    // rescan its entire remainder per character, or create a widget per span.
    if text.len() > 4096 || text.matches(['*', '`', '~', '[', '_']).nth(128).is_some() {
        job.append(text, 0., base);
        return job;
    }
    while !text.is_empty() {
        let Some(i) = text.find(['*', '`', '~', '[', '_']) else {
            break;
        };
        job.append(&text[..i], 0., base.clone());
        text = &text[i..];
        let mut format = base.clone();
        let delimiter = if text.starts_with("**") || text.starts_with("__") {
            format.color = accent;
            format.font_id.size += 0.75;
            &text[..2]
        } else if text.starts_with("~~") {
            format.strikethrough = Stroke::new(1_f32, base.color);
            "~~"
        } else if text.starts_with('`') {
            format.font_id = FontId::monospace(13.);
            format.background = accent.gamma_multiply(0.12);
            "`"
        } else if text.starts_with('*') {
            format.italics = true;
            "*"
        } else if let Some(link) = text.strip_prefix('[')
            && let Some((label, rest)) = link.split_once("](")
            && let Some((_, tail)) = rest.split_once(')')
        {
            // Display the link caption. The only actionable URL is in the footer.
            format.color = accent;
            job.append(label, 0., format);
            text = tail;
            continue;
        } else {
            job.append(&text[..1], 0., base.clone());
            text = &text[1..];
            continue;
        };
        let after = &text[delimiter.len()..];
        if let Some((span, tail)) = after.split_once(delimiter) {
            job.append(span, 0., format);
            text = tail;
        } else {
            job.append(delimiter, 0., base.clone());
            text = after;
        }
    }
    job.append(text, 0., base);
    job
}

fn label(ui: &mut Ui, mut job: LayoutJob) {
    job.wrap.max_width = ui.available_width().max(1.);
    // The manager translates ordinary labels globally. Release text and
    // version titles are publisher content, even if a line matches a UI key.
    let galley = ui.fonts_mut(|f| f.layout_job_verbatim(job));
    ui.add(egui::Label::new(galley).selectable(true));
}

pub(super) fn body(ui: &mut Ui, title: Option<&str>, text: &str, accent: Color32) {
    let ink = ui.visuals().text_color();
    let muted = ui.visuals().weak_text_color();
    ui.spacing_mut().item_spacing.y = 4.;
    if let Some(title) = title {
        label(
            ui,
            LayoutJob::simple(title.to_owned(), FontId::proportional(20.), ink, 0.),
        );
        ui.add_space(6.);
    }
    // Preserve unusually large changelogs as one wrapped, selectable text
    // block instead of allocating an unbounded number of interactive rows.
    if text.lines().nth(1024).is_some() {
        label(
            ui,
            LayoutJob::simple(text.to_owned(), FontId::proportional(15.), ink, 0.),
        );
        return;
    }
    let mut fence = None;
    let mut gap = false;
    for raw in text.lines() {
        let line = raw.trim();
        if let Some(marker) = fence {
            if line.starts_with(marker) {
                fence = None;
                gap = true;
                continue;
            }
        } else if line.starts_with("```") || line.starts_with("~~~") {
            fence = Some(&line[..3]);
            continue;
        } else if line.is_empty() {
            gap = true;
            continue;
        } else if matches!(line, "---" | "***" | "___") {
            ui.separator();
            continue;
        }
        let (kind, value) = if fence.is_some() {
            (Kind::Code, raw)
        } else {
            classify(line)
        };
        if gap || kind == Kind::Heading {
            ui.add_space(7.);
            gap = false;
        }
        let mut format = TextFormat {
            font_id: FontId::proportional(15.),
            color: ink,
            line_height: Some(23.),
            ..Default::default()
        };
        let indent = match kind {
            Kind::Heading => {
                format.font_id = FontId::proportional(18.);
                format.line_height = Some(28.);
                0.
            }
            Kind::Quote => {
                format.color = muted;
                14.
            }
            Kind::Number(n) => (n.len() as f32 * 9.) + 6.,
            Kind::Bullet => 18. + (raw.len() - raw.trim_start().len()).min(6) as f32 * 7.,
            Kind::Code => {
                format.font_id = FontId::monospace(13.);
                format.background = accent.gamma_multiply(0.09);
                12.
            }
            Kind::Paragraph => 0.,
        };
        let job = if kind == Kind::Code {
            let mut job = LayoutJob::default();
            job.append(value, 0., format);
            job
        } else {
            inline(value, format, accent)
        };
        ui.horizontal_top(|ui| {
            let start = ui.next_widget_position();
            if indent > 0. {
                ui.add_space(indent);
            }
            label(ui, job);
            match kind {
                Kind::Bullet => {
                    ui.painter()
                        .circle_filled(start + egui::vec2(indent - 12., 12.), 2.7, accent);
                }
                Kind::Number(n) => {
                    ui.painter().text(
                        start + egui::vec2(0., 11.),
                        egui::Align2::LEFT_CENTER,
                        n,
                        FontId::proportional(14.),
                        accent,
                    );
                }
                Kind::Quote => {
                    ui.painter().vline(
                        start.x + 2.,
                        start.y + 2. ..=ui.min_rect().bottom() - 2.,
                        Stroke::new(2.5_f32, accent),
                    );
                }
                _ => {}
            }
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn plain_text_only() {
        assert_eq!(classify("12. 中文"), (Kind::Number("12."), "中文"));
        assert_eq!(classify("## 更新"), (Kind::Heading, "更新"));
        assert_eq!(classify("- 一"), (Kind::Bullet, "一"));
        let job = inline(
            "**版本** `A` ~~删除~~ [原文](file:///bad) *新* _x",
            TextFormat::default(),
            Color32::BLUE,
        );
        assert_eq!(job.text, "版本 A 删除 原文 新 _x");
        let raw = "[".repeat(2000);
        let job = inline(&raw, TextFormat::default(), Color32::BLUE);
        assert_eq!(job.text, raw);
        assert_eq!(job.sections.len(), 1);
    }
}
