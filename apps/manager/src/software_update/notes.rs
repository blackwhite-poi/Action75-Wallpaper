//! A release announcement never authorizes installation. Only the running
//! version and a completed local version transition can trigger it.
use super::{Path, Version, Write, fs, read_metadata, repository};
use serde::{Deserialize, Serialize};

const INSTALLED: &str = "data/release-installed.txt";
const SEEN: &str = "data/release-seen.txt";
const CACHE: &str = "data/release-notes.json";
pub const CURRENT: &str = env!("CARGO_PKG_VERSION");

fn stable(text: &str) -> Option<Version> {
    Version::parse(text)
        .ok()
        .filter(|v| v.pre.is_empty() && v.build.is_empty())
}

fn save(root: &Path, name: &str, bytes: &[u8]) -> std::io::Result<()> {
    let mut file = tempfile::NamedTempFile::new_in(root.join("data"))?;
    file.write_all(bytes)?;
    file.as_file().sync_all()?;
    file.persist(root.join(name))?;
    Ok(())
}

fn record(path: &Path) -> Option<String> {
    use std::io::Read;
    let mut text = String::new();
    fs::File::open(path)
        .ok()?
        .take(160)
        .read_to_string(&mut text)
        .ok()?;
    (text.len() < 160).then(|| text.trim().to_owned())
}

#[derive(Debug)]
pub struct Startup {
    pub pending: bool,
    highest: Version,
}

impl Startup {
    pub fn read(root: &Path, failed: bool) -> Option<Self> {
        Self::inspect(root, CURRENT, failed)
    }

    fn inspect(root: &Path, running: &str, failed: bool) -> Option<Self> {
        let current = stable(running)?;
        let mut last = record(&root.join(SEEN)).and_then(|s| stable(&s));
        let mut eligible = !failed;
        if let Some(marker) = record(&root.join(INSTALLED)) {
            match marker.split_once('|') {
                Some(("", target)) if target == running => last = None,
                Some((old, target)) if target == running => {
                    // The installer bridges upgrades from builds predating this file.
                    last = last.max(stable(old));
                }
                _ => eligible = false,
            }
        }
        Some(Self {
            pending: eligible && last.as_ref().is_some_and(|v| v < &current),
            highest: last.unwrap_or_else(|| current.clone()).max(current),
        })
    }

    // Call from the single-instance panel only, after drawing a pending notice.
    pub fn remember(self, root: &Path) {
        let version = self.highest.to_string();
        if record(&root.join(SEEN)).as_deref() != Some(&version)
            && save(root, SEEN, version.as_bytes()).is_err()
        {
            crate::storage::log(root, "WARN", "无法保存更新内容显示记录");
            return;
        }
        let _ = fs::remove_file(root.join(INSTALLED));
    }
}

#[derive(Deserialize, Serialize, Debug)]
pub struct Notes {
    tag_name: String,
    draft: bool,
    prerelease: bool,
    name: Option<String>,
    pub body: Option<String>,
    published_at: Option<String>,
}

impl Notes {
    pub fn title(&self) -> Option<&str> {
        self.name
            .as_deref()
            .map(str::trim)
            .filter(|s| !s.is_empty() && *s != self.tag_name)
    }

    pub fn date(&self) -> Option<&str> {
        self.published_at.as_deref()?.get(..10).filter(|s| {
            s.bytes().enumerate().all(|(i, c)| {
                if i == 4 || i == 7 {
                    c == b'-'
                } else {
                    c.is_ascii_digit()
                }
            })
        })
    }

    fn matches(&self, version: &str) -> bool {
        stable(version).is_some()
            && !self.draft
            && !self.prerelease
            && self.tag_name.strip_prefix('v').unwrap_or(&self.tag_name) == version
            && self.name.as_ref().is_none_or(|s| s.len() <= 1024)
            && self.body.as_ref().is_none_or(|s| s.len() <= 256 * 1024)
    }

    fn decode(bytes: &[u8], version: &str) -> Option<Self> {
        serde_json::from_slice::<Self>(bytes)
            .ok()
            .filter(|r| r.matches(version))
    }

    fn store(&self, root: &Path) {
        if let Ok(repo) = repository()
            && let Ok(bytes) = serde_json::to_vec(&(repo, self))
            && save(root, CACHE, &bytes).is_err()
        {
            crate::storage::log(root, "WARN", "无法缓存 GitHub 更新内容");
        }
    }
}

pub(super) fn cache_response(root: &Path, version: &str, bytes: &[u8]) {
    if let Some(notes) = Notes::decode(bytes, version) {
        notes.store(root);
    }
}

pub fn cached(root: &Path, version: &str) -> Option<Notes> {
    let bytes = read_metadata(fs::File::open(root.join(CACHE)).ok()?).ok()?;
    let (repo, notes): (String, Notes) = serde_json::from_slice(&bytes).ok()?;
    (repo == repository().ok()? && notes.matches(version)).then_some(notes)
}

pub fn original(notes: Option<&Notes>) -> Option<String> {
    let repo = repository().ok()?;
    stable(CURRENT)?;
    let tag = notes
        .filter(|n| n.matches(CURRENT))
        .map_or_else(|| format!("v{CURRENT}"), |n| n.tag_name.clone());
    Some(format!("https://github.com/{repo}/releases/tag/{tag}"))
}

#[cfg(feature = "update-qa")]
fn request(_version: &str) -> Option<Vec<u8>> {
    read_metadata(fs::File::open(super::fixture().ok()?.join("release.json")).ok()?).ok()
}

#[cfg(not(feature = "update-qa"))]
fn request(version: &str) -> Option<Vec<u8>> {
    let repo = repository().ok()?;
    let client = super::client(std::time::Duration::from_secs(5)).ok()?;
    for prefix in ["v", ""] {
        let response = client
            .get(format!(
                "https://api.github.com/repos/{repo}/releases/tags/{prefix}{version}"
            ))
            .header(super::ACCEPT, "application/vnd.github+json")
            .header("X-GitHub-Api-Version", "2022-11-28")
            .send()
            .ok()?;
        if response.status().as_u16() == 404 && prefix == "v" {
            continue;
        }
        return super::read_release_response(response).ok();
    }
    None
}

/// Blocking. Called only on a worker, including for mirror downloads.
pub fn load(root: &Path, version: &str) -> Option<Notes> {
    if let Some(notes) = cached(root, version) {
        return Some(notes);
    }
    stable(version)?;
    let notes = Notes::decode(&request(version)?, version)?;
    notes.store(root);
    Some(notes)
}

#[cfg(test)]
mod tests;
