use super::*;
use egui::{Event, Key, Modifiers, RawInput, Rect, pos2};
use serde_json::json;

fn sample() -> Notes {
    serde_json::from_value(json!({
        "tag_name":format!("v{CURRENT}"), "name":"Release", "draft":false, "prerelease":false,
        "published_at":"2026-12-21T01:02:03Z",
        "body":format!("## 设备与输出\n{}\n{}", "X".repeat(700), "- one **two** `three`\n".repeat(80))
    })).unwrap()
}

#[test]
fn dialog_keeps_actions_visible_and_escape_closes_even_with_a_long_release() {
    for (en, width, height) in [(true, 342., 290.), (false, 460., 330.), (true, 1080., 680.)] {
        let notes = sample();
        let ctx = egui::Context::default();
        crate::ui_style::install_fonts(&ctx);
        let rect = Rect::from_min_size(pos2(0., 0.), vec2(width, height));
        let frame = |events| {
            let mut close = false;
            let result = ctx.run(
                RawInput {
                    screen_rect: Some(rect),
                    events,
                    ..Default::default()
                },
                |ctx| {
                    close = view(ctx, Some(&notes), false, en).close;
                },
            );
            (result, close)
        };
        for _ in 0..3 {
            let _ = frame(vec![]);
        }
        let (out, closed) = frame(vec![]);
        assert!(!closed);
        let texts: Vec<_> = out
            .shapes
            .iter()
            .filter_map(|s| match &s.shape {
                egui::Shape::Text(t) => {
                    Some((t.galley.text(), Rect::from_min_size(t.pos, t.galley.size())))
                }
                _ => None,
            })
            .collect();
        for text in [
            if en { "What's new" } else { "更新内容" },
            if en { "Got it" } else { "知道了" },
            "设备与输出",
        ] {
            let (_, bounds) = texts
                .iter()
                .find(|(s, _)| *s == text)
                .unwrap_or_else(|| panic!("missing {text}"));
            assert!(rect.contains_rect(*bounds), "{rect:?} {text} = {bounds:?}");
        }
        let (_, closed) = frame(vec![Event::Key {
            key: Key::Escape,
            physical_key: None,
            pressed: true,
            repeat: false,
            modifiers: Modifiers::NONE,
        }]);
        assert!(closed);
    }
}

#[test]
#[cfg(not(feature = "update-qa"))]
fn manual_upgrade_can_show_local_notes_without_a_published_release() {
    if CURRENT != "0.6.0" {
        return;
    }
    let temp = tempfile::tempdir().unwrap();
    let root = temp.path();
    std::fs::create_dir(root.join("data")).unwrap();
    std::fs::write(root.join("data/release-installed.txt"), "0.5.3|0.6.0").unwrap();
    let ctx = egui::Context::default();
    crate::ui_style::install_fonts(&ctx);
    let dialog = Dialog::start(root, &ctx, false).unwrap();
    assert!(dialog.notes.is_none() && dialog.loading.is_none());
    for (english, heading) in [
        (false, "相较于 0.5.3 的主要更新"),
        (true, "What's new since 0.5.3"),
    ] {
        let frame = || ctx.run(RawInput::default(), |ctx| {
            view(ctx, None, false, english);
        });
        let _ = frame();
        let output = frame();
        assert!(output.shapes.iter().any(|shape| matches!(
            &shape.shape, egui::Shape::Text(t) if t.galley.text().contains(heading)
        )));
        assert!(!output.shapes.iter().any(|shape| matches!(
            &shape.shape, egui::Shape::Text(t) if t.galley.text().contains("GitHub")
        )));
    }
    assert!(!root.join("data/release-notes.json").exists());
}

#[test]
fn cached_upgrade_is_acknowledged_only_after_display() {
    let temp = tempfile::tempdir().unwrap();
    let root = temp.path();
    std::fs::create_dir(root.join("data")).unwrap();
    std::fs::write(
        root.join("data/release-installed.txt"),
        format!("0.0.1|{CURRENT}"),
    )
    .unwrap();
    let repo = option_env!("ACTION75_UPDATE_REPO").unwrap_or("blackwhite-poi/Action75-Wallpaper");
    std::fs::write(
        root.join("data/release-notes.json"),
        serde_json::to_vec(&(repo, sample())).unwrap(),
    )
    .unwrap();
    let ctx = egui::Context::default();
    crate::ui_style::install_fonts(&ctx);
    let mut dialog = Dialog::start(root, &ctx, false).unwrap();
    assert!(dialog.loading.is_none());
    assert!(Startup::read(root, false).unwrap().pending);
    for _ in 0..3 {
        let _ = ctx.run(RawInput::default(), |ctx| {
            dialog.show(root, ctx);
        });
    }
    assert!(Dialog::start(root, &ctx, false).is_none());
}
