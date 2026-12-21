//! Keep retired snapshots until the player can confirm its live and fallback revisions.
use super::*;

fn protected(root: &Path, id: &str) -> Result<Value, String> {
    crate::command(root, json!({"action":"getProtectedImportRevisions", "id":id}))
}

// Only the existing library lock owner may retire a revision. A directory on
// disk is never authority to delete another path supplied in a marker.
fn prune(folder: &Path, current: &str, previous: &str, answer: &Value) -> bool {
    let Some(keep) = answer.as_array().filter(|list| {
        list.iter().all(|v| v.as_str().is_some_and(valid_revision))
    }) else {
        return false;
    };
    let Ok(entries) = fs::read_dir(folder) else { return false };
    let mut done = true;
    for entry in entries {
        let Ok(item) = entry else { return false };
        let name = item.file_name();
        let Some(name) = name.to_str().filter(|v| valid_revision(v)) else { continue };
        if name == current || name == previous {
            continue;
        }
        if !keep.iter().any(|v| v.as_str() == Some(name)) {
            remove_owned_directory(folder, &item.path());
        }
        // A still protected snapshot or a transient file lock needs another pass.
        done &= matches!(fs::symlink_metadata(item.path()), Err(e) if e.kind() == io::ErrorKind::NotFound);
    }
    done
}

pub(super) fn after_publish(root: &Path, stage: &Stage, old: &Installed, folder: &Path) {
    let Some(previous) = old.revision.as_deref() else { return };
    let marker = stage.parent.join(format!("cleanup-{}.json", old.id));
    // Publication already succeeded. Failure to record housekeeping must not
    // roll it back. A subsequent update can still collect any missed versions.
    let pending = stage.directory.join("cleanup.json");
    if let Err(error) = write_json(&pending, &json!([stage.revision, previous]))
        .and_then(|_| crate::atomic_replace(&pending, &marker))
    {
        crate::storage::log(root, "WARN", &format!("版本清理登记失败 {} {error}", old.id));
        return;
    }
    if let Ok(keep) = protected(root, &old.id)
        && prune(folder, &stage.revision, previous, &keep)
    {
        let _ = fs::remove_file(marker);
    }
}

pub(crate) fn retry_deferred_cleanup(root: &Path) {
    retry_with(root, |id| protected(root, id));
}

pub(super) fn retry_with(root: &Path, mut query: impl FnMut(&str) -> Result<Value, String>) {
    let Ok(prefs) = crate::storage::Preferences::load_checked(root) else { return };
    let Ok(library) = plain_directory(&prefs.wallpapers(root)) else { return };
    let Ok(parent) = plain_directory(&library.join(STAGING)) else { return };
    if parent.parent() != Some(library.as_path()) { return }
    let Ok(entries) = fs::read_dir(&parent) else { return };
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(id) = name.to_str().and_then(|s| s.strip_prefix("cleanup-"))
            .and_then(|s| s.strip_suffix(".json")).filter(|s| valid_id(s)) else { continue };
        let path = entry.path();
        let Ok(bytes) = read_small(&parent, &path) else { continue };
        let Ok([current, previous]) = serde_json::from_slice::<[String;2]>(&bytes) else { continue };
        if !valid_revision(&current) || !valid_revision(&previous) || current == previous { continue }
        // Do not hold the import lock while waiting for IPC. A concurrent
        // publisher replaces this marker, which we recheck under the lock.
        let Ok(answer) = query(id) else { return };
        let Ok(_lock) = Stage::lock(&parent) else { return };
        if read_small(&parent, &path).ok().as_ref() != Some(&bytes) { continue }
        let Ok(Some(pack)) = find_installed(root, &library, id) else { continue };
        if pack.directory.parent() != Some(library.as_path()) || pack.id != id
            || pack.revision.as_ref() != Some(&current) { continue }
        let Ok(versions) = plain_directory(&pack.directory.join(VERSIONS)) else { continue };
        if versions.parent() == Some(pack.directory.as_path())
            && plain_directory(&versions.join(&current)).is_ok()
            && prune(&versions, &current, &previous, &answer)
        {
            let _ = fs::remove_file(path);
        }
    }
}
