//! Shared by the UI and the delete worker. Read the current binding inside
//! the same critical section as a change, never from a cached card selection.
use std::{collections::BTreeMap, fs, io::Write, path::Path, sync::Mutex};

pub const CONFIG: &str = "data/interactive-backgrounds.json";
static WRITER: Mutex<()> = Mutex::new(());

pub fn read(root: &Path) -> Result<String, String> {
    match fs::read(root.join(CONFIG)) {
        Ok(bytes) => serde_json::from_slice::<BTreeMap<String, String>>(&bytes)
            .map(|mut map| map.remove("*").unwrap_or_default())
            .map_err(|e| format!("无法读取背景配置，已保留原文件。{e}")),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(String::new()),
        Err(e) => Err(format!("无法读取背景配置。{e}")),
    }
}

pub fn set(root: &Path, id: &str) -> Result<(), String> {
    let _guard = WRITER.lock().map_err(|e| e.to_string())?;
    read(root)?; // Preserve unreadable configuration on a failed edit.
    write(root, id)
}

pub fn clear_if_selected(root: &Path, id: &str) -> Result<bool, String> {
    let _guard = WRITER.lock().map_err(|e| e.to_string())?;
    if id.is_empty() || read(root)? != id {
        return Ok(false);
    }
    write(root, "")?;
    Ok(true)
}

fn write(root: &Path, id: &str) -> Result<(), String> {
    let config = if id.is_empty() { serde_json::json!({}) } else { serde_json::json!({"*": id}) };
    let dir = root.join("data");
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let mut file = tempfile::NamedTempFile::new_in(&dir).map_err(|e| e.to_string())?;
    file.write_all(config.to_string().as_bytes()).map_err(|e| e.to_string())?;
    file.as_file().sync_all().map_err(|e| e.to_string())?;
    let temp = file.into_temp_path();
    crate::atomic_replace(&temp, &root.join(CONFIG))
}

#[test]
fn cleanup_uses_current_binding_and_preserves_unreadable_files() {
    let dir = tempfile::tempdir().unwrap();
    let root = dir.path();
    set(root, "first").unwrap();
    set(root, "second").unwrap();
    assert!(!clear_if_selected(root, "first").unwrap());
    assert_eq!(read(root).unwrap(), "second");
    assert!(clear_if_selected(root, "second").unwrap());
    assert!(read(root).unwrap().is_empty());
    fs::write(root.join(CONFIG), b"bad").unwrap();
    assert!(clear_if_selected(root, "second").is_err());
    assert_eq!(fs::read(root.join(CONFIG)).unwrap(), b"bad");
}
