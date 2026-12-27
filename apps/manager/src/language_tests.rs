use super::*;
use action75_manager::i18n::{self, Language};
use eframe::App;
mod capture;

fn labels(output: &egui::FullOutput) -> impl Iterator<Item = (&str, egui::Rect)> {
    output.shapes.iter().filter_map(|s| match &s.shape {
        egui::Shape::Text(t) => Some((
            t.galley.job.text.as_str(),
            t.galley.rect.translate(t.pos.to_vec2()),
        )),
        _ => None,
    })
}

// Exercise the actual app without a player, input hooks or a native window.
// The language and font callbacks are process-wide, so run alone with --ignored.
#[test]
#[ignore = "run language_tests::switch_and_persist alone with --ignored --test-threads=1"]
fn switch_and_persist() {
    let scratch = tempfile::tempdir().unwrap();
    let root = scratch.path();
    std::fs::create_dir_all(root.join("data")).unwrap();
    let path = root.join("data/app-settings.json");
    let initial =
        json!({"favoriteWallpapers":["kg-eclipse"],"unknownField":42,"setupComplete":true});
    std::fs::write(&path, initial.to_string()).unwrap();
    let (tx, jobs) = mpsc::channel();
    let (_events, rx) = mpsc::channel();
    let mut m = Manager::with_channels(root.to_owned(), tx, rx);
    m.tab = 3;
    let ctx = egui::Context::default();
    ui_style::install_fonts(&ctx);
    i18n::install(m.preferences.interface.language);
    assert!(!i18n::english());
    let mut frame = eframe::Frame::_new_kittest();
    let mut time = 0.;
    let mut draw = |m: &mut Manager, events: Vec<egui::Event>| {
        time += 0.25;
        let output = ctx.run(
            egui::RawInput {
                time: Some(time),
                events,
                screen_rect: Some(egui::Rect::from_min_size(
                    egui::Pos2::ZERO,
                    vec2(1080., 680.),
                )),
                ..Default::default()
            },
            |ctx| m.update(ctx, &mut frame),
        );
        output
    };
    let settle =
        |m: &mut Manager,
         draw: &mut dyn FnMut(&mut Manager, Vec<egui::Event>) -> egui::FullOutput| {
            for _ in 0..5 {
                let _ = draw(m, vec![]);
            }
            draw(m, vec![])
        };
    let mut out = settle(&mut m, &mut draw);
    capture::capture(&ctx, &out, "zh");
    for (caption, language, heading) in [
        ("English", Language::English, "Settings"),
        ("中文", Language::Chinese, "设置"),
    ] {
        let pos = labels(&out)
            .find(|(s, _)| *s == caption)
            .expect("language control")
            .1
            .center();
        for pressed in [true, false] {
            draw(
                &mut m,
                vec![
                    egui::Event::PointerMoved(pos),
                    egui::Event::PointerButton {
                        pos,
                        pressed,
                        button: egui::PointerButton::Primary,
                        modifiers: Default::default(),
                    },
                ],
            );
        }
        let edit = jobs
            .try_iter()
            .find_map(|job| {
                if let Job::SaveInterface(edit) = job {
                    Some(edit)
                } else {
                    None
                }
            })
            .unwrap();
        let mut preferences = core::storage::Preferences::load_checked(root).unwrap();
        edit.apply(&mut preferences.interface);
        preferences.save(root).unwrap();
        let reloaded = core::storage::Preferences::load_checked(root).unwrap();
        assert_eq!(reloaded.interface.language, language);
        let after: Value = serde_json::from_slice(&std::fs::read(&path).unwrap()).unwrap();
        for (k, v) in initial.as_object().unwrap() {
            assert_eq!(after[k], *v);
        }
        assert_eq!(
            after["language"],
            if language == Language::English {
                "en-US"
            } else {
                "zh-CN"
            }
        );
        out = settle(&mut m, &mut draw);
        assert!(labels(&out).any(|(s, _)| s == heading));
        let pack = json!({"id":"custom", "name":"手作云岛", "nameEn":"Cloud Isle",
                          "description":"云岛飘浮", "descriptionEn":"A floating island."});
        m.packs = vec![pack.clone()].into();
        m.favorites_only = false;
        for query in ["手作云岛", "cloud isle", "custom"] {
            m.search = query.into();
            m.filter_wallpapers();
            assert_eq!(m.visible_packs, [0]);
        }
        m.search.clear();
        check_authored_fields(language, &pack);
        let previous = std::mem::replace(&mut m.status, json!({
            "running":true,"packId":"in-flight","presentation":"unknown","outputReady":false,
            "settling":true,"presentAttempt":7,"lastConfirmedPackId":"custom","lastConfirmedAgeMs":4205
        }));
        m.error = "test-error".into();
        out = settle(&mut m, &mut draw);
        let expected = if language == Language::English {
            "Display submission unconfirmed · Last confirmed “Cloud Isle” · 4 s ago"
        } else {
            "画面提交结果未知 · 上次确认「手作云岛」 · 4 秒前"
        };
        let shown = labels(&out).map(|(s, _)| s).collect::<Vec<_>>();
        assert!(shown.contains(&expected) && shown.contains(&"test-error"), "{shown:?}");
        m.status["lastConfirmedAgeMs"] = json!(42);
        let report = diagnostics::report("OpenGL", &m.status, "");
        let diagnostic = if language == Language::English {
            "Display submission unconfirmed · Last confirmed “custom” · 42 ms ago · Submission number 7"
        } else {
            "画面提交结果未知 · 上次确认「custom」 · 42 毫秒前 · 提交序号 7"
        };
        assert!(report.contains(diagnostic) && !report.contains("in-flight"), "{report}");
        m.status = previous;
        m.error.clear();
        out = settle(&mut m, &mut draw);
        assert!(!labels(&out).any(|(s, _)| s == expected));
        if language == Language::English {
            let diagnostics = diagnostics::report("OpenGL", &json!({
                "running":true, "monitorConnected":true, "outputReady":false,
                "rawInputRegistered":true, "selectedKeyboardDevices":1,
                "keyDownEvents":23, "keyUpEvents":21, "rawInputReadErrors":2,
                "rawInputPackets":60, "framesRendered":51,
                "presentsCompleted":47, "presentsBusy":3, "desktopLayerPending":true,
                "desktopLayerIssue":"access-blocked", "keyboardTaskbarFailed":true,
            }), "");
            assert!(diagnostics.contains("Successful presents 47 · Input packets 60 · Rendered frames 51"), "{diagnostics}");
            assert!(!diagnostics.chars().any(|c| ('\u{3400}'..='\u{9fff}').contains(&c)), "{diagnostics}");
            assert_eq!(i18n::tr("删除「水波」？"), "Delete Water Ripples?");
            assert_eq!(
                i18n::tr("无法选择文件夹，D:/用户文档"),
                "Cannot select folder. D:/用户文档"
            );
            assert_eq!(i18n::tr("下载 0.5.3"), "Download 0.5.3");
            m.packs = vec![json!({"id":"kg-eclipse","name":"阈环 · Phase Gate"})].into();
            m.favorites_only = true;
            for query in ["阈环", "phase gate", "kg-eclipse"] {
                m.search = query.into();
                m.filter_wallpapers();
                assert_eq!(m.visible_packs, [0]);
            }
            m.search.clear();
            inspect_local_catalog();
            for tab in [0, 1, 2, PERFORMANCE_TAB, 3] {
                m.tab = tab;
                out = settle(&mut m, &mut draw);
                capture::capture(&ctx, &out, &format!("tab{tab}"));
                let mut missing = vec![];
                for (label, rect) in labels(&out) {
                    println!("tab {tab} {rect:?} {label}");
                    if label != "中文"
                        && label
                            .chars()
                            .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c))
                    {
                        missing.push(label);
                    }
                }
                assert!(missing.is_empty(), "{missing:?}");
            }
        }
    }
}

fn check_authored_fields(language: Language, pack: &Value) {
    let en = language == Language::English;
    assert_eq!(i18n::pack_title(pack, ""), if en { "Cloud Isle" } else { "手作云岛" });
    assert_eq!(i18n::pack_description(pack), if en { "A floating island." } else { "云岛飘浮" });
    assert_eq!(i18n::pack_title(&json!({"name":"水波","nameEn":"  "}), ""), if en { "Water Ripples" } else { "水波" });
    let schema = json!({"version":1,"presentation":"layered","groups":[{
        "id":"isle","entity":"浮岛","entityEn":"Island","label":"云组","labelEn":"Clouds",
        "advancedLabel":"阵风","advancedLabelEn":"Gusts","controls":[
            {"id":"cover","type":"select","advanced":false,"label":"覆盖面","labelEn":"Cover",
             "default":"low","options":[{"label":"云丝","labelEn":"Wisps","value":"low"}]},
            {"id":"drift","type":"slider","label":"漂浮期","labelEn":"Drift","unit":"昼夜","unitEn":"days",
             "default":2,"min":1,"max":7,"step":1}
        ]}]});
    let mut values = core::pack_model::defaults(&schema);
    let before = values.clone();
    let ctx = egui::Context::default();
    ui_style::install_fonts(&ctx);
    let out = ctx.run(Default::default(), |ctx| {
        egui::CentralPanel::default().show(ctx, |ui| {
            let mut panel = pack_ui::Panel::new(&schema);
            panel.expand_for_test();
            let result = panel.show(ui, &mut values, &[]);
            assert!(result.changed_fields.is_empty() && result.errors.is_empty());
        });
    });
    let visible = labels(&out).map(|(s, _)| s).collect::<Vec<_>>();
    for (zh, english) in [("浮岛","Island"),("覆盖面","Cover"),("云丝","Wisps"),
                          ("阵风","Gusts"),("漂浮期","Drift"),("2昼夜","2 days")] {
        assert!(visible.contains(&if en {english} else {zh}), "{visible:?}");
    }
    assert_eq!(values, before);
}

fn inspect_local_catalog() {
    let Ok(root) = std::env::var("A75_LANGUAGE_QA") else {
        return;
    };
    let path = Path::new(&root).join("cases.json");
    let cases: Vec<(Value, Value)> = serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap();
    let ctx = egui::Context::default();
    ui_style::install_fonts(&ctx);
    let mut controls = 0;
    let mut errors = Vec::new();
    for (manifest, schema) in &cases {
        let id = manifest["id"].as_str().unwrap();
        let name = manifest["name"].as_str().unwrap();
        let title = i18n::pack_title(manifest, name);
        let description = i18n::pack_description(manifest);
        for value in [title, description] {
            assert!(
                !value.trim().is_empty()
                    && !value
                        .chars()
                        .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c)),
                "{id} {value}"
            );
        }
        if schema.get("groups").is_none() {
            continue;
        }
        let mut values: Map<String, Value> = schema["groups"]
            .as_array()
            .unwrap()
            .iter()
            .flat_map(|group| group["controls"].as_array().into_iter().flatten())
            .filter_map(|control| {
                Some((
                    control["id"].as_str()?.to_owned(),
                    control.get("default")?.clone(),
                ))
            })
            .collect();
        let original = values.clone();
        let out = ctx.run(
            egui::RawInput {
                screen_rect: Some(egui::Rect::from_min_size(
                    egui::Pos2::ZERO,
                    vec2(224., 16000.),
                )),
                ..Default::default()
            },
            |ctx| {
                egui::CentralPanel::default().show(ctx, |ui| {
                    ui.set_width(186.);
                    ui.push_id(id, |ui| {
                        let mut panel = pack_ui::Panel::new(schema);
                        panel.navigation(ui, &values);
                        panel.expand_for_test();
                        let result = panel.show(
                            ui,
                            &mut values,
                            manifest["palettes"]
                                .as_array()
                                .map(Vec::as_slice)
                                .unwrap_or_default(),
                        );
                        if !result.changed_fields.is_empty() {
                            errors
                                .push((id, format!("unexpected edit {:?}", result.changed_fields)));
                        }
                        if !result.errors.is_empty() {
                            println!("schema {id} {:?}", result.errors);
                        }
                        controls += result.rendered.len();
                    });
                });
            },
        );
        assert_eq!(values, original, "{id} changed on display");
        if id == "im-inflate" && values["randomSize"] == true {
            for text in ["Random size", "Minimum size", "Maximum size"] {
                assert!(labels(&out).any(|(s, _)| s == text), "Missing {text}");
            }
        }
        if matches!(
            id,
            "im-inflate" | "cm-pop" | "sb-crumbles" | "stillwater" | "kg-eclipse"
        ) {
            capture::capture(&ctx, &out, id);
        }
        for (label, rect) in labels(&out) {
            if label
                .chars()
                .any(|c| ('\u{3400}'..='\u{9fff}').contains(&c))
            {
                errors.push((id, label.to_string()));
            }
            if rect.right() > 224. {
                println!("wide {id} {rect:?} {label}");
            }
        }
    }
    println!("Checked {} wallpapers, {controls} controls", cases.len());
    assert!(errors.is_empty(), "{errors:?}");
}
