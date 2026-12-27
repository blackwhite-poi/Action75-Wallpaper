//! Playback facts shared by ordinary launch and installer handoff.

use serde::{Deserialize, Serialize};
use serde_json::Value;

// Keep the 0.5.3 update handoff fields. Earlier handoffs may omit the whole
// record. A pending wallpaper still has an identity even with no active pack.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub(crate) struct Playback {
    pub pack: String,
    revision: Option<String>,
    paused: Option<bool>,
    pub visible: Option<bool>,
    pub output_ready: bool,
    monitor: Option<String>,
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Selection {
    Same,
    Deferred { revision_matches: bool },
    Missing,
    Different,
}

pub(crate) struct Comparison {
    pub selection: Selection,
    pub controls_match: bool,
    pub monitor_matches: bool,
    pub ready: Option<bool>,
    pub detached: bool,
}

impl Playback {
    fn capture(status: &Value) -> Option<Self> {
        let active = status["packId"].as_str()?;
        let pack = deferred_wallpaper(status).unwrap_or(active);
        Some(Self {
            pack: pack.to_owned(),
            revision: status["importedRevision"].as_str().map(str::to_owned),
            paused: status["paused"].as_bool(),
            visible: status["visible"].as_bool(),
            output_ready: status["outputReady"] == true,
            monitor: status["monitorDevice"].as_str().map(str::to_owned),
        })
    }

    pub fn for_ordinary(status: &Value) -> Option<Self> {
        let expected = Self::capture(status)?;
        expected.revision.as_ref()?;
        expected.paused?;
        expected.visible?;
        expected.monitor.as_ref()?;
        status["outputReady"].as_bool()?;
        Some(expected)
    }

    // Only the updater permits absent expectations in legacy records.
    pub fn for_update(status: &Value) -> Option<Self> {
        let mut expected = Self::capture(status)?;
        expected.revision = expected.revision.filter(|v| !v.is_empty());
        expected.monitor = expected.monitor.filter(|v| !v.is_empty());
        Some(expected)
    }

    pub fn compare(&self, status: &Value) -> Comparison {
        let active = status["packId"].as_str();
        let revision = status["importedRevision"].as_str();
        let monitor = status["monitorDevice"].as_str();
        let ready = status["outputReady"].as_bool();
        let disconnected = status["monitorConnected"] == false;
        let pending = deferred_wallpaper(status);
        let revision_matches = self.revision.as_deref().is_none_or(|r| revision == Some(r));
        let selection = match active {
            Some("") if pending.is_some() => {
                if disconnected
                    && ready == Some(false)
                    && pending == Some(self.pack.as_str())
                    && revision.is_none_or(str::is_empty)
                {
                    Selection::Deferred { revision_matches }
                } else {
                    Selection::Different
                }
            }
            Some("") if !self.pack.is_empty() && revision == Some("") => Selection::Missing,
            Some(id) if id == self.pack && revision_matches => Selection::Same,
            _ => Selection::Different,
        };
        Comparison {
            selection,
            controls_match: self.paused.is_none_or(|v| status["paused"] == v)
                && self.visible.is_none_or(|v| status["visible"] == v),
            monitor_matches: self.monitor.as_deref().is_none_or(|m| monitor == Some(m)),
            ready,
            detached: disconnected && monitor == Some("") && ready == Some(false),
        }
    }
}

pub(crate) fn deferred_wallpaper(status: &Value) -> Option<&str> {
    status["deferredWallpaperId"].as_str().filter(|id| status["packId"] == "" && !id.is_empty())
}

#[cfg(test)]
pub(crate) mod tests {
    use serde_json::{Value, json};

    // The same observations must identify the same session before either
    // caller applies its own permissions or compatibility policy.
    pub(crate) fn check_sessions(accepts: impl Fn(&Value, &Value) -> bool) {
        let playing = json!({
            "running":true, "inputElevated":false, "packId":"sky", "importedRevision":"r2",
            "paused":true, "visible":false, "monitorConnected":true,
            "monitorDevice":"panel", "outputReady":true, "deviceGroup":"keyboard",
            "calibrationRevision":7, "exclusiveDisplay":true, "hideKeyboardTaskbar":false
        });
        assert!(accepts(&playing, &playing));
        for (key, value) in [
            ("paused", json!(false)), ("visible", json!(true)), ("packId", json!("other")),
            ("importedRevision", json!("r1")), ("monitorDevice", json!("another")),
            ("outputReady", json!(false)),
        ] {
            let mut changed = playing.clone();
            changed[key] = value;
            assert!(!accepts(&playing, &changed), "{key}");
        }
        let waiting = json!({
            "running":true, "inputElevated":false, "packId":"", "importedRevision":"",
            "paused":false, "visible":true, "monitorConnected":false, "monitorDevice":"",
            "monitorError":"screen disconnected", "outputReady":false, "deferredWallpaperId":"sky"
        });
        assert!(accepts(&waiting, &waiting));
        let mut changed = waiting.clone();
        changed["deferredWallpaperId"] = json!("other");
        assert!(!accepts(&waiting, &changed), "different deferred wallpaper");
        changed["deferredWallpaperId"] = json!("");
        assert!(accepts(&changed, &changed));
        assert!(!accepts(&changed, &waiting), "an empty session cannot acquire a pending wallpaper");
        assert!(!accepts(&waiting, &changed), "the deferred selection was lost");
    }
}
