use serde_json::Value;
use sha2::{Digest, Sha256};
use std::{
    collections::HashSet,
    fs,
    io::{self, Read},
    path::{Path, PathBuf},
    sync::LazyLock,
};

pub(crate) const REVISION: &str = "_action75Revision";
pub(crate) const VERSIONS: &str = ".action75-versions";

const RELEASE_ASSETS: &str = include_str!("../../../tools/release-assets.json");

// Flat copies need the fingerprint records. The normal bundled scan
// only needs names and can skip allocating the rest of the JSON tree.
static INVENTORY: LazyLock<Value> = LazyLock::new(|| {
    serde_json::from_str(RELEASE_ASSETS)
        .expect("release-assets.json must be valid JSON")
});

fn bundled_ids() -> HashSet<String> {
    use serde::de::IgnoredAny;
    use std::collections::HashMap;

    #[derive(serde::Deserialize)]
    #[serde(rename_all = "camelCase")]
    struct Names {
        wallpapers: HashMap<String, IgnoredAny>,
        bundle_packs: HashMap<String, IgnoredAny>,
        christmas_packs: Vec<String>,
    }
    let names: Names = serde_json::from_str(RELEASE_ASSETS)
        .expect("release-assets.json must contain the bundled wallpaper names");
    // Public and licensed stillwater share one catalog slot.
    names.wallpapers.into_keys()
        .chain(names.bundle_packs.into_keys())
        .chain(names.christmas_packs)
        .map(|mut id| {
            id.make_ascii_lowercase();
            id
        })
        .collect()
}

static BUNDLED_IDS: LazyLock<HashSet<String>> = LazyLock::new(bundled_ids);

fn bundled_id(id: &str) -> bool {
    if id.bytes().any(|b| b.is_ascii_uppercase()) {
        BUNDLED_IDS.contains(&id.to_ascii_lowercase())
    } else {
        BUNDLED_IDS.contains(id)
    }
}

// The release record covers the complete flat package, including its license.
// Missing, extra and unreadable entries all leave the user copy in front.
fn plain_metadata(path: &Path) -> Option<fs::Metadata> {
    let info = fs::symlink_metadata(path).ok()?;
    #[cfg(windows)]
    if std::os::windows::fs::MetadataExt::file_attributes(&info) & 0x400 != 0 {
        return None;
    }
    Some(info)
}

fn matches_file(path: &Path, choices: &Value, limit: u64) -> Option<()> {
    let info = plain_metadata(path)?;
    if !info.is_file() || !(1..=limit).contains(&info.len()) {
        return None;
    }
    let mut hash = Sha256::new();
    let mut file = fs::File::open(path).ok()?.take(info.len() + 1);
    if io::copy(&mut file, &mut hash).ok()? != info.len() {
        return None;
    }
    let digest = format!("{:x}", hash.finalize());
    choices.as_array()?.iter().any(|v| v == &digest).then_some(())
}

struct FlatCopy {
    directory: PathBuf,
    license: PathBuf,
    records: &'static [Value],
}

impl FlatCopy {
    fn new(root: &Path, directory: &Path, id: &str, native: bool) -> Option<Self> {
        let id = id.to_ascii_lowercase();
        // Old built-in scenes migrated to the native SDK. Keep their normal upgrade path.
        if !native && id != "stillwater" && INVENTORY["wallpapers"].get(&id).is_some() {
            return None;
        }
        let records = INVENTORY["bundleFingerprints"].get(&id)?.as_array()?;
        let license = if INVENTORY["bundlePacks"].get(&id).is_some() {
            "BUNDLE-LICENSE.txt"
        } else {
            "CHRISTMAS-LICENSE.txt"
        };
        Some(Self { directory: directory.to_owned(), license: root.join(license), records })
    }

    fn matches(&self, record: &Value) -> Option<()> {
        let files = record.as_object()?;
        // Public D3D12 water has its own complete record without a license.
        if let Some(license) = files.get("LICENSE.txt") {
            matches_file(&self.license, license, 64 * 1024)?;
        }
        let mut dirs = vec![self.directory.clone()];
        let mut count = 0;
        while let Some(dir) = dirs.pop() {
            if !plain_metadata(&dir)?.is_dir() {
                return None;
            }
            for entry in fs::read_dir(dir).ok()? {
                let entry = entry.ok()?;
                let path = entry.path();
                let relative = path.strip_prefix(&self.directory).ok()?.to_str()?.replace('\\', "/");
                if entry.file_type().ok()?.is_dir() {
                    let prefix = format!("{relative}/");
                    if !files.keys().any(|key| key.starts_with(&prefix)) {
                        return None;
                    }
                    dirs.push(path);
                } else {
                    matches_file(&path, files.get(&relative)?, 16 * 1024 * 1024)?;
                    count += 1;
                }
            }
        }
        (count == files.len()).then_some(())
    }

    fn priority(&self) -> Priority {
        if self.records.iter().any(|record| self.matches(record).is_some()) {
            Priority::Copy
        } else {
            Priority::FlatImport
        }
    }
}

fn bundled_manifest(directory: &Path, manifest: &Value) -> bool {
    directory
        .file_name()
        .and_then(|name| name.to_str())
        .is_some_and(|name| {
            bundled_id(name)
                && manifest["id"]
                    .as_str()
                    .is_some_and(|id| id.eq_ignore_ascii_case(name))
        })
        && manifest["version"] == 1
        && manifest.get(REVISION).is_none()
}

pub(crate) fn valid_revision(value: &str) -> bool {
    value.strip_prefix("v-").is_some_and(|value| {
        value.len() == 40 && value.bytes().all(|byte| byte.is_ascii_hexdigit())
    })
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Library {
    User,
    Default,
    BundledOnly,
}

pub(crate) fn sources(root: &Path, configured: PathBuf) -> Vec<(PathBuf, Library)> {
    let bundled = root.join("wallpapers-native");
    let same_library = configured == bundled
        || fs::canonicalize(&configured)
            .ok()
            .zip(fs::canonicalize(&bundled).ok())
            .is_some_and(|(left, right)| left == right);
    let primary = if same_library { Library::Default } else { Library::User };
    let mut directories = vec![
        (configured, primary),
        (root.join("data/native-wallpapers"), Library::User),
    ];
    if !same_library {
        directories.push((bundled, Library::BundledOnly));
    }
    directories
}

// Keep this order in sync with WallpaperCatalog.cpp and wallpaper_sources.json.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
enum Priority {
    Unavailable,
    Copy,
    Bundled,
    FlatImport,
    Managed,
}

pub(crate) struct Candidate<'a> {
    id: &'a str,
    priority: Priority,
    flat: Option<FlatCopy>,
    pub(crate) available: bool,
}

impl Library {
    pub(crate) fn allows(self, id: &str) -> bool {
        self != Self::BundledOnly || bundled_id(id)
    }

    pub(crate) fn candidate<'a>(
        self,
        root: &Path,
        directory: &Path,
        manifest: &'a Value,
    ) -> Option<Candidate<'a>> {
        let id = manifest["id"].as_str()?;
        let priority = self.priority(directory, manifest)?;
        // The player skips unknown versions and unresolved native entries.
        // Keep these copies for diagnostics and import conflict checks only.
        let available = manifest["version"] == 1
            && manifest.get(REVISION).is_none_or(|revision| {
                revision.as_str().is_some_and(|s| s.is_empty() || valid_revision(s))
            })
            && (manifest["kind"] != "native"
                || crate::wallpaper_import::native_catalog_available(directory, manifest));
        let flat = if available && priority == Priority::Copy {
            FlatCopy::new(root, directory, id, manifest["kind"] == "native")
        } else {
            None
        };
        Some(Candidate { id, priority, flat, available })
    }

    fn priority(self, directory: &Path, manifest: &Value) -> Option<Priority> {
        if self != Self::User && bundled_manifest(directory, manifest) {
            return Some(Priority::Bundled);
        }
        if self == Self::BundledOnly {
            return None;
        }
        if manifest[REVISION].as_str().is_some_and(valid_revision) {
            return Some(Priority::Managed);
        }
        Some(Priority::Copy)
    }
}

// Read selection and import lookup see the same candidates. Keep the first ID
// spelling even when a higher-priority copy supplies the contents.
pub(crate) struct Candidates<T> {
    id: String,
    winner: Option<(Priority, T)>,
    pending: Option<FlatCopy>,
    count: usize,
    managed: usize,
    bundled: bool,
}

impl<T> Default for Candidates<T> {
    fn default() -> Self {
        Self {
            id: String::new(),
            winner: None,
            pending: None,
            count: 0,
            managed: 0,
            bundled: false,
        }
    }
}

impl<T> Candidates<T> {
    pub(crate) fn consider(&mut self, mut candidate: Candidate<'_>, item: T) {
        self.count += 1;
        self.managed += usize::from(candidate.priority == Priority::Managed);
        self.bundled |= candidate.priority == Priority::Bundled;
        let mut priority = if candidate.available {
            candidate.priority
        } else {
            Priority::Unavailable
        };
        // Only a real collision can justify reading package contents. Managed
        // imports and sole copies never need the comparison.
        if let Some((best, _)) = &mut self.winner
            && !matches!(priority, Priority::Managed | Priority::Unavailable)
            && !matches!(best, Priority::Managed | Priority::Unavailable)
        {
            if let Some(flat) = self.pending.take() {
                *best = flat.priority();
            }
            if *best < Priority::FlatImport && let Some(flat) = candidate.flat.take() {
                priority = flat.priority();
            }
        }
        if self.winner.as_ref().is_none_or(|(best, _)| priority > *best) {
            if self.winner.as_ref().is_none_or(|(best, _)| *best == Priority::Unavailable) {
                self.id = candidate.id.to_owned();
            }
            self.winner = Some((priority, item));
            self.pending = candidate.flat;
        }
    }

    pub(crate) fn selected(self) -> Option<(String, T)> {
        self.winner.map(|(_, item)| (self.id, item))
    }

    pub(crate) fn for_import(self) -> Result<Option<(String, T)>, String> {
        // A stock upgrade can explain a duplicate. Multiple managed revisions
        // or duplicates with no stock copy still require user resolution.
        if self.count > 1 && (!self.bundled || self.managed > 1) {
            return Err(format!("壁纸库中已有多个 ID 为 {} 的包，请先解决冲突", self.id));
        }
        Ok(self.selected())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn bundled_names_match_the_full_inventory() {
        let expected: HashSet<_> = ["wallpapers", "bundlePacks"]
            .into_iter()
            .flat_map(|group| INVENTORY[group].as_object().unwrap().keys().map(String::as_str))
            .chain(INVENTORY["christmasPacks"].as_array().unwrap().iter().map(|v| v.as_str().unwrap()))
            .map(str::to_ascii_lowercase)
            .collect();
        assert_eq!(*BUNDLED_IDS, expected);
        assert!(expected.iter().all(|id| bundled_id(&id.to_ascii_uppercase())));
    }

    #[test]
    fn wallpaper_library_custom_root_merges_all_collections_and_keeps_imports() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let installed = root.join("wallpapers-native");
        let custom = root.join("custom");
        fs::create_dir_all(root.join("data")).unwrap();
        crate::storage::Preferences {
            wallpaper_dir: custom.to_str().unwrap().to_owned(),
            ..Default::default()
        }
        .save(root)
        .unwrap();
        assert_eq!(BUNDLED_IDS.len(), 52);
        let write = |base: &Path, id: &str, imported: bool| {
            let dir = base.join(id);
            fs::create_dir_all(&dir).unwrap();
            let mut m = json!({"version":1,"id":id,"name":id,"kind":"spriteBurst"});
            if imported {
                m[REVISION] = json!(format!("v-{}", "a".repeat(40)));
            }
            fs::write(dir.join("manifest.json"), m.to_string()).unwrap();
        };
        for id in BUNDLED_IDS.iter() {
            write(&installed, id, false);
        }
        write(&installed, "private-not-bundled", false);
        write(&custom, "cw-snow", true);
        write(&custom, "stillwater", false);
        write(&custom, "botanical-gale", false);
        write(&custom, "kg-eclipse", false);
        fs::write(root.join("BUNDLE-LICENSE.txt"), "bundled").unwrap();
        fs::write(custom.join("kg-eclipse/LICENSE.txt"), "bundled").unwrap();
        fs::write(custom.join("botanical-gale/LICENSE.txt"), "private").unwrap();
        fs::write(custom.join("cw-snow/LICENSE.txt"), "bundled").unwrap();
        let packs = crate::local_packs(root);
        assert_eq!(packs.len(), 52);
        for id in ["cw-snow", "stillwater", "fir-bells", "botanical-gale", "kg-eclipse", "afterimage"] {
            let row = packs.iter().find(|p| p["id"] == id).unwrap();
            let expected = if matches!(id, "cw-snow" | "botanical-gale" | "stillwater" | "kg-eclipse") { &custom } else { &installed };
            assert_eq!(Path::new(row["path"].as_str().unwrap()), expected.join(id));
        }
    }

    fn check_release_copy(source: &Path, id: &str, files: &Value) {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        let dir = root.join("data/native-wallpapers").join(id);
        let stock = root.join("wallpapers-native").join(id);
        fs::create_dir_all(&stock).unwrap();
        let manifest = json!({"id":id,"version":1,"kind":"fireworks","name":"Upgrade"});
        fs::write(stock.join("manifest.json"), manifest.to_string()).unwrap();
        for name in files.as_array().unwrap() {
            let name = name.as_str().unwrap();
            fs::create_dir_all(dir.join(name).parent().unwrap()).unwrap();
            fs::copy(source.join(id).join(name), dir.join(name)).unwrap();
        }
        let selected = || PathBuf::from(crate::local_packs(root)[0]["path"].as_str().unwrap());
        if dir.join("LICENSE.txt").is_file() {
            assert_eq!(selected(), dir);
            for file in ["BUNDLE-LICENSE.txt", "CHRISTMAS-LICENSE.txt"] {
                fs::copy(dir.join("LICENSE.txt"), root.join(file)).unwrap();
            }
        }
        assert_eq!(selected(), stock);
        let extra = dir.join("author.txt");
        fs::write(&extra, "private").unwrap();
        assert_eq!(selected(), dir);
        fs::remove_file(extra).unwrap();
        assert_eq!(selected(), stock);
        let dll = dir.join("wallpaper.dll");
        let mut bytes = fs::read(&dll).unwrap();
        bytes[1234] ^= 1;
        fs::write(dll, bytes).unwrap();
        assert_eq!(selected(), dir);
    }

    #[test]
    fn public_native_copies_require_the_full_unmodified_package() {
        let public = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../wallpapers-native");
        for id in ["stillwater", "afterimage"] {
            check_release_copy(&public, id, &INVENTORY["wallpapers"][id]);
        }
    }

    #[test]
    #[ignore = "requires ACTION75_QA_LICENSED_WALLPAPERS pointing to a licensed release"]
    fn licensed_wallpaper_copies_require_the_full_unmodified_package() {
        let library = PathBuf::from(std::env::var_os("ACTION75_QA_LICENSED_WALLPAPERS").unwrap());
        for (id, files) in INVENTORY["bundlePacks"].as_object().unwrap() {
            check_release_copy(&library, id, files);
        }
        for id in INVENTORY["christmasPacks"].as_array().unwrap() {
            check_release_copy(&library, id.as_str().unwrap(), &INVENTORY["christmasFiles"]);
        }
    }
}
