use super::{FILE_BYTES, MAX_DEPTH, MAX_ENTRIES, PACKAGE_BYTES, Preparation, prepare};
use std::{
    fs::{self, File},
    io::{self, Read},
    path::{Path, PathBuf},
};
use zip::{ZipArchive, result::ZipError};

const COPY_CHUNK: u64 = 64 * 1024;

fn check_cancelled(cancelled: bool) -> Result<(), String> {
    if cancelled {
        return Err("已取消导入".to_owned());
    }
    Ok(())
}

pub fn prepare_zip(root: &Path, source: &Path) -> Result<Preparation, String> {
    prepare_archive(root, source, None, None)
}

pub fn prepare_catalog_zip(root: &Path, source: &Path, id: &str) -> Result<Preparation, String> {
    prepare_archive(root, source, Some(id), None)
}

pub fn prepare_zip_cancellable(
    root: &Path,
    source: &Path,
    id: Option<&str>,
    cancel: &std::sync::atomic::AtomicBool,
) -> Result<Preparation, String> {
    prepare_archive(root, source, id, Some(cancel))
}

fn prepare_archive(
    root: &Path,
    source: &Path,
    id: Option<&str>,
    cancel: Option<&std::sync::atomic::AtomicBool>,
) -> Result<Preparation, String> {
    let cancelled = || cancel.is_some_and(|flag| flag.load(std::sync::atomic::Ordering::Acquire));
    check_cancelled(cancelled())?;
    let scratch = tempfile::tempdir().map_err(|e| e.to_string())?;
    let file = File::open(source).map_err(|e| format!("无法打开 ZIP 文件，{e}"))?;
    let package = extract(file, scratch.path(), cancelled)?;
    if let Some(id) = id {
        let file = File::open(package.join("manifest.json")).map_err(|_| "壁纸包缺少清单")?;
        let mut bytes = Vec::new();
        file.take(super::MANIFEST_BYTES + 1)
            .read_to_end(&mut bytes)
            .map_err(|_| "无法读取壁纸包清单")?;
        let manifest = super::parse_manifest(&bytes)?;
        if manifest["id"].as_str() != Some(id) {
            return Err("下载的壁纸与在线目录不匹配".into());
        }
    }
    match cancel {
        Some(flag) => super::prepare_cancellable(root, &package, flag),
        None => prepare(root, &package),
    }
}

fn package_path(name: &str) -> Result<PathBuf, String> {
    let mut path = PathBuf::new();
    for part in name.trim_end_matches(['/', '\\']).split(['/', '\\']) {
        let stem = part
            .split('.')
            .next()
            .unwrap_or_default()
            .trim_end()
            .to_ascii_uppercase();
        let reserved = matches!(
            stem.as_str(),
            "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$"
        ) || stem
            .strip_prefix("COM")
            .or_else(|| stem.strip_prefix("LPT"))
            .is_some_and(|s| {
                matches!(
                    s,
                    "0" | "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³"
                )
            });
        if part.is_empty()
            || part.ends_with(['.', ' '])
            || reserved
            || part.contains([':', '<', '>', '|', '"', '?', '*'])
            || part.chars().any(char::is_control)
        {
            return Err(format!("ZIP 内含无效路径：{name}"));
        }
        path.push(part);
    }
    if path.components().count() > MAX_DEPTH + 2 {
        return Err("ZIP 内的目录过深".into());
    }
    Ok(path)
}

fn archive_error(error: ZipError) -> String {
    match error {
        ZipError::InvalidArchive(_) => {
            "无法读取 ZIP，文件可能已损坏或下载不完整，请重新下载".into()
        }
        ZipError::UnsupportedArchive(ZipError::PASSWORD_REQUIRED) | ZipError::InvalidPassword => {
            "无法读取加密的 ZIP，请先解压，再用「壁纸文件夹」导入".into()
        }
        ZipError::UnsupportedArchive(_) => {
            "不支持这个 ZIP 的压缩格式，请先解压，再用「壁纸文件夹」导入".into()
        }
        _ => format!("无法读取 ZIP，{error}"),
    }
}

fn extract(file: File, dest: &Path, mut cancelled: impl FnMut() -> bool) -> Result<PathBuf, String> {
    if file.metadata().map_err(|e| e.to_string())?.len() > PACKAGE_BYTES + 2 * 1024 * 1024 {
        return Err("壁纸 ZIP 超过大小限制".into());
    }
    let mut zip = ZipArchive::new(file).map_err(archive_error)?;
    if zip.len() > MAX_ENTRIES + 1 {
        return Err("ZIP 内的文件和目录过多".into());
    }
    let mut total = 0;
    for i in 0..zip.len() {
        check_cancelled(cancelled())?;
        let mut entry = zip.by_index(i).map_err(archive_error)?;
        let path = dest.join(package_path(entry.name())?);
        if entry
            .unix_mode()
            .is_some_and(|mode| !matches!(mode & 0o170000, 0 | 0o040000 | 0o100000))
        {
            return Err("ZIP 内不能包含链接或特殊文件".into());
        }
        if entry.is_dir() {
            fs::create_dir_all(path).map_err(|e| e.to_string())?;
            continue;
        }
        let size = entry.size();
        if size > FILE_BYTES || total + size > PACKAGE_BYTES {
            return Err("ZIP 内单个文件限 64 MiB，解压总量限 128 MiB".into());
        }
        fs::create_dir_all(path.parent().unwrap()).map_err(|e| e.to_string())?;
        let mut out = File::create_new(path).map_err(|e| format!("无法写入 ZIP 条目，{e}"))?;
        // Keep the extra byte for size/CRC validation, but bound work between cancellation checks.
        let mut source = (&mut entry).take(size + 1);
        let mut copied = 0;
        loop {
            check_cancelled(cancelled())?;
            let n = io::copy(&mut (&mut source).take(COPY_CHUNK), &mut out)
                .map_err(|e| format!("ZIP 解压失败，{e}"))?;
            copied += n;
            if n < COPY_CHUNK {
                break;
            }
        }
        if copied != size {
            return Err("ZIP 条目的实际大小与目录记录不符".into());
        }
        total += copied;
    }
    check_cancelled(cancelled())?;
    let mut root = dest.to_owned();
    while !root.join("manifest.json").is_file() {
        let mut files = fs::read_dir(&root).map_err(|e| e.to_string())?;
        match (files.next(), files.next()) {
            (Some(Ok(entry)), None) if entry.path().is_dir() => root = entry.path(),
            _ => {
                return Err(
                    "请选择只包含一个 Action75 壁纸包的 ZIP，包内需要 manifest.json".into(),
                );
            }
        }
    }
    Ok(root)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use tempfile::tempdir;
    use zip::{ZipWriter, write::SimpleFileOptions};

    fn unzip(names: &[&str], dir: &Path) -> Result<PathBuf, String> {
        let mut writer = ZipWriter::new(tempfile::tempfile().unwrap());
        for name in names {
            writer
                .start_file(*name, SimpleFileOptions::default())
                .unwrap();
            writer.write_all(b"{}").unwrap();
        }
        extract(writer.finish().unwrap(), dir, || false)
    }

    #[test]
    fn cancellation_stops_inside_a_large_entry_and_cleans_only_the_current_package() {
        let batch = tempdir().unwrap();
        let published = batch.path().join("previous");
        fs::write(&published, b"already imported").unwrap();
        let scratch = tempfile::tempdir_in(batch.path()).unwrap();
        let partial = scratch.path().join("large.bin");
        let mut writer = ZipWriter::new(tempfile::tempfile().unwrap());
        writer.start_file("large.bin", SimpleFileOptions::default()).unwrap();
        writer.write_all(&vec![42; 3 * COPY_CHUNK as usize]).unwrap();
        writer.start_file("manifest.json", SimpleFileOptions::default()).unwrap();
        writer.write_all(b"{}").unwrap();

        // Stop at the second copy checkpoint, independent of scheduler or disk speed.
        let mut started = false;
        let result = extract(writer.finish().unwrap(), scratch.path(), || {
            partial.exists() && std::mem::replace(&mut started, true)
        });
        assert_eq!(result.unwrap_err(), "已取消导入");
        assert_eq!(fs::metadata(&partial).unwrap().len(), COPY_CHUNK);
        assert!(!scratch.path().join("manifest.json").exists());
        drop(scratch);
        assert!(!partial.parent().unwrap().exists());
        assert_eq!(fs::read(published).unwrap(), b"already imported");
    }

    #[test]
    fn cancellation_between_directory_entries_skips_the_next_entry() {
        let dir = tempdir().unwrap();
        let mut writer = ZipWriter::new(tempfile::tempfile().unwrap());
        writer.add_directory("first/", SimpleFileOptions::default()).unwrap();
        writer.add_directory("next/", SimpleFileOptions::default()).unwrap();
        let result = extract(writer.finish().unwrap(), dir.path(), || {
            dir.path().join("first").is_dir()
        });
        assert_eq!(result.unwrap_err(), "已取消导入");
        assert!(!dir.path().join("next").exists());
    }

    #[test]
    fn uninterrupted_extraction_keeps_exact_chunk_boundaries() {
        for size in [COPY_CHUNK, COPY_CHUNK + 1] {
            let dir = tempdir().unwrap();
            let mut writer = ZipWriter::new(tempfile::tempfile().unwrap());
            writer.start_file("manifest.json", SimpleFileOptions::default()).unwrap();
            let data = vec![42; size as usize];
            writer.write_all(&data).unwrap();
            let root = extract(writer.finish().unwrap(), dir.path(), || false).unwrap();
            assert_eq!(fs::read(root.join("manifest.json")).unwrap(), data);
        }
    }

    #[test]
    fn accepts_flat_and_wrapped_packages() {
        for prefix in ["", "磁流体/"] {
            let dir = tempdir().unwrap();
            let root = unzip(&[&format!("{prefix}manifest.json")], dir.path()).unwrap();
            assert_eq!(fs::read(root.join("manifest.json")).unwrap(), b"{}");
        }
    }

    #[test]
    fn rejects_multiple_packages_and_invalid_windows_names() {
        let dir = tempdir().unwrap();
        assert!(unzip(&["a/manifest.json", "b/manifest.json"], dir.path()).is_err());
        for name in [
            "../file",
            r"a\..\file",
            "/file",
            "x:stream",
            "dir/NUL.txt",
            "a./file",
            r"\server\file",
        ] {
            assert!(package_path(name).is_err(), "{name}");
        }
    }
}
