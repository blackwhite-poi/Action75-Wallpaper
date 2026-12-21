use crate::{GalleryCategory, Manager};
use eframe::egui;
use action75_manager::background_binding::{self, read};
use serde_json::Value;
use std::path::Path;

pub fn eligible(packs: &[Value], id: &str) -> bool {
    !id.is_empty()
        && packs.iter().any(|p| {
            p["id"] == id
                && p["supported"] != false
                && (GalleryCategory::Image.matches(p) || GalleryCategory::Video.matches(p))
        })
}

#[derive(Default)]
pub struct Backgrounds {
    selected: String,
    load_failed: bool,
}

impl Backgrounds {
    pub fn load(root: &Path) -> Self {
        match read(root) {
            Ok(selected) => Self { selected, load_failed: false },
            Err(_) => Self { selected: String::new(), load_failed: true },
        }
    }

    fn notice(&self, status: &Value) -> Option<&'static str> {
        let online = status["running"] == true;
        let id = status["mediaBackgroundId"].as_str().unwrap_or_default();
        if self.load_failed && (!online || id.is_empty()) {
            return Some("背景媒体配置无法读取，已保留原文件。请检查 data/interactive-backgrounds.json。");
        }
        if !online || status["mediaBackgroundError"].as_str()?.trim().is_empty() {
            return None;
        }
        if id.is_empty() {
            return Some("背景媒体配置无法读取，请检查 data/interactive-backgrounds.json。");
        }
        if id != self.selected {
            // A status reply for the previous selection can arrive after a successful edit.
            return None;
        }
        Some("背景媒体无法播放。请检查文件或视频编码，在壁纸库重新勾选或更换背景媒体。")
    }

    fn set(&mut self, root: &Path, id: &str) -> Result<(), String> {
        background_binding::set(root, id)?;
        id.clone_into(&mut self.selected);
        self.load_failed = false;
        Ok(())
    }

    pub fn reload(&mut self, root: &Path) -> bool {
        let current = Self::load(root);
        let changed = current.selected != self.selected;
        *self = current;
        changed
    }
}

impl Manager {
    pub(super) fn media_background_notice(&self) -> Option<&'static str> {
        self.backgrounds.notice(&self.status)
    }

    pub(super) fn background_checkbox(&mut self, ui: &mut egui::Ui, id: &str) {
        let mut checked = self.backgrounds.selected == id;
        let enabled = !self.selecting && !self.deleting && !self.migrating && !self.restart_pending;
        let response = ui.push_id(("media-background", id), |ui| {
            ui.add_enabled(enabled, egui::Checkbox::new(&mut checked, "作为背景媒体"))
                .on_hover_text("所有互动壁纸共用，仅在透明区域显示。勾选其他图片或视频即可替换。")
        });
        if response.inner.changed() {
            match self.backgrounds.set(&self.root, if checked { id } else { "" }) {
                Ok(()) => self.live.suspend(),
                Err(e) => self.error = format!("保存背景失败，{e}"),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use background_binding::CONFIG;
    use serde_json::json;
    use std::fs;

    #[test]
    fn one_global_selection_replaces_legacy_entries_and_survives_reopen() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let file = root.join(CONFIG);
        let mut bg = Backgrounds::load(root);
        assert!(bg.selected.is_empty() && !file.exists());
        fs::create_dir(root.join("data")).unwrap();
        fs::write(&file, r#"{"fir":"photo","other":"movie"}"#).unwrap();
        assert!(Backgrounds::load(root).selected.is_empty());
        bg.set(root, "photo").unwrap();
        assert_eq!(Backgrounds::load(root).selected, "photo");
        bg.set(root, "movie").unwrap();
        assert_eq!(fs::read_to_string(&file).unwrap(), r#"{"*":"movie"}"#);
        let mut bg = Backgrounds::load(root);
        assert!(!background_binding::clear_if_selected(root, "photo").unwrap());
        assert!(!bg.reload(root));
        assert_eq!(read(root).unwrap(), "movie");
        assert!(background_binding::clear_if_selected(root, "movie").unwrap());
        assert!(bg.reload(root));
        assert_eq!(fs::read_to_string(&file).unwrap(), "{}");
        bg.set(root, "photo").unwrap();
        bg.set(root, "").unwrap();
        assert!(Backgrounds::load(root).selected.is_empty());
        assert_eq!(fs::read_to_string(&file).unwrap(), "{}");
    }

    #[test]
    fn bad_config_does_not_replace_file_or_change_checked_state() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let mut bg = Backgrounds::default();
        bg.set(root, "photo").unwrap();
        fs::write(root.join(CONFIG), "bad").unwrap();
        assert!(bg.set(root, "movie").is_err());
        assert_eq!(bg.selected, "photo");
        assert_eq!(fs::read_to_string(root.join(CONFIG)).unwrap(), "bad");
    }

    #[test]
    fn background_notice_tracks_player_failure_recovery_and_selection() {
        let dir = tempfile::tempdir().unwrap();
        let mut bg = Backgrounds::load(dir.path());
        bg.set(dir.path(), "video").unwrap();
        let mut status = json!({"running":true, "packId":"interactive",
            "mediaBackgroundId":"video", "mediaBackgroundError":"decode failed"});
        assert!(bg.notice(&status).unwrap().contains("重新勾选"));
        status["running"] = json!(false);
        assert!(bg.notice(&status).is_none());
        status["running"] = json!(true);
        status["mediaBackgroundError"] = json!("");
        assert!(bg.notice(&status).is_none());
        status["mediaBackgroundError"] = json!("failed");
        bg.set(dir.path(), "photo").unwrap();
        assert!(bg.notice(&status).is_none());
        status["mediaBackgroundId"] = json!("");
        assert!(bg.notice(&status).unwrap().contains("配置"));
        assert!(bg.notice(&json!({"running":true})).is_none());
    }

    #[test]
    fn invalid_background_at_startup_is_reported_without_overwriting_it() {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join(CONFIG);
        fs::create_dir(dir.path().join("data")).unwrap();
        fs::write(&file, "bad").unwrap();
        let mut bg = Backgrounds::load(dir.path());
        assert!(bg.notice(&Value::Null).unwrap().contains("配置"));
        assert_eq!(fs::read_to_string(&file).unwrap(), "bad");
        fs::write(&file, "{}").unwrap();
        bg.set(dir.path(), "photo").unwrap();
        assert!(bg.notice(&Value::Null).is_none());
    }

    #[test]
    fn only_media_details_offer_background_selection() {
        let packs = vec![
            json!({"id":"i","kind":"native","supportsMediaBackground":true}),
            json!({"id":"v","kind":"video","supportsMediaBackground":false}),
            json!({"id":"p","kind":"image"}),
            json!({"id":"bad","kind":"image","supported":false}),
            json!({"id":"x"}),
        ];
        assert!(eligible(&packs, "v") && eligible(&packs, "p"));
        for id in ["i", "bad", "x", "missing", ""] {
            assert!(!eligible(&packs, id));
        }
    }
}
