use serde_json::Value;
use std::{
    collections::HashSet,
    fs,
    io::Read,
    path::{Path, PathBuf},
    sync::LazyLock,
};

pub(crate) const REVISION: &str = "_action75Revision";
pub(crate) const VERSIONS: &str = ".action75-versions";

static INVENTORY: LazyLock<Value> = LazyLock::new(|| {
    serde_json::from_str(include_str!("../../../tools/release-assets.json"))
        .expect("release-assets.json must be valid JSON")
});

static BUNDLED_IDS: LazyLock<HashSet<String>> = LazyLock::new(|| {
    let inventory = &*INVENTORY;
    // This is an allowlist for the secondary install directory only. The
    // public and licensed editions of stillwater share one catalog slot.
    let keys = |group: &str| {
        inventory[group]
            .as_object()
            .expect("wallpaper inventory must be an object")
            .keys()
            .map(String::as_str)
    };
    keys("wallpapers")
        .chain(keys("bundlePacks"))
        .chain(
            inventory["christmasPacks"]
                .as_array()
                .expect("Christmas inventory must be a list")
                .iter()
                .map(|id| id.as_str().expect("invalid Christmas pack ID")),
        )
        .map(str::to_ascii_lowercase)
        .collect()
});

pub(crate) fn bundled_id(id: &str) -> bool {
    BUNDLED_IDS.contains(&id.to_ascii_lowercase())
}

// Keep the same byte comparison and bound as WallpaperCatalog.cpp. An
// unrelated license, a link or a read error must not hide a flat private pack.
fn license_bytes(path: &Path) -> Option<Vec<u8>> {
    const LIMIT: u64 = 64 * 1024;
    let info = fs::symlink_metadata(path).ok()?;
    if !info.is_file() || !(1..=LIMIT).contains(&info.len()) {
        return None;
    }
    #[cfg(windows)]
    if std::os::windows::fs::MetadataExt::file_attributes(&info) & 0x400 != 0 {
        return None;
    }
    let mut bytes = Vec::with_capacity(info.len() as usize);
    fs::File::open(path).ok()?.take(LIMIT + 1).read_to_end(&mut bytes).ok()?;
    (bytes.len() as u64 == info.len()).then_some(bytes)
}

// The public DX12 water pack predates the licensed collection.
pub(crate) fn legacy_import(root: &Path, directory: &Path, id: &str, dx12: bool) -> bool {
    INVENTORY["bundlePacks"].get(id.to_ascii_lowercase()).is_some()
        && !(id.eq_ignore_ascii_case("stillwater") && dx12)
        && !license_bytes(&directory.join("LICENSE.txt")).is_some_and(|bytes| {
            license_bytes(&root.join("BUNDLE-LICENSE.txt")).as_ref() == Some(&bytes)
        })
}

pub(crate) fn bundled_manifest(directory: &Path, manifest: &Value) -> bool {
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

pub(crate) fn sources(root: &Path, configured: PathBuf) -> Vec<(PathBuf, bool)> {
    let bundled = root.join("wallpapers-native");
    let same_library = configured == bundled
        || fs::canonicalize(&configured)
            .ok()
            .zip(fs::canonicalize(&bundled).ok())
            .is_some_and(|(left, right)| left == right);
    let mut directories = vec![
        (configured, false),
        (root.join("data/native-wallpapers"), false),
    ];
    if !same_library {
        directories.push((bundled, true));
    }
    directories
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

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
        assert!(!legacy_import(root, &custom, "stillwater", true));
        let packs = crate::local_packs(root);
        assert_eq!(packs.len(), 52);
        for id in ["cw-snow", "stillwater", "fir-bells", "botanical-gale", "kg-eclipse", "afterimage"] {
            let row = packs.iter().find(|p| p["id"] == id).unwrap();
            let expected = if matches!(id, "cw-snow" | "botanical-gale" | "stillwater") { &custom } else { &installed };
            assert_eq!(Path::new(row["path"].as_str().unwrap()), expected.join(id));
        }
    }

    #[test]
    fn wallpaper_library_only_matches_the_installed_license_bytes() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let dir = root.join("private");
        fs::create_dir(&dir).unwrap();
        let file = dir.join("LICENSE.txt");
        let reference = root.join("BUNDLE-LICENSE.txt");
        let private = || legacy_import(root, &dir, "GD-REEDS", true);
        fs::write(&file, b"Edition\r\n").unwrap();
        assert!(private());
        fs::write(&reference, b"Edition\r\n").unwrap();
        assert!(!private());
        for value in [b"edition\r\n".as_slice(), b"Edition\n", b""] {
            fs::write(&file, value).unwrap();
            assert!(private());
        }
        fs::write(&reference, b"").unwrap();
        assert!(private());
        fs::write(&file, vec![0; 65537]).unwrap();
        fs::copy(&file, &reference).unwrap();
        assert!(private());
    }
}
