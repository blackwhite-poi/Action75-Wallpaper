use eframe::egui;
use reqwest::{Url, blocking::Client, redirect::Policy};
use serde::Deserialize;
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::{
    collections::{HashMap, HashSet},
    fs::{self, File},
    io::{Cursor, Read, Write},
    path::{Path, PathBuf},
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
        mpsc,
    },
    time::{Duration, Instant},
};

const GITHUB: &str =
    "https://raw.githubusercontent.com/blackwhite-poi/Action75-Wallpaper-Library/main";
const GITEE: &str = "https://gitee.com/black_and_white_poi/Action75-Wallpaper-Library/raw/main";
const MIRROR_PATH: &str = "/black_and_white_poi/Action75-Wallpaper-Library/raw/main/";
const CATALOG_LIMIT: u64 = 256 * 1024;
const COVER_LIMIT: u64 = 2 * 1024 * 1024;
const PACKAGE_LIMIT: u64 = 130 * 1024 * 1024;

#[derive(Clone, Copy)]
enum Source {
    GitHub,
    Gitee,
}

impl Source {
    fn base(self) -> &'static str {
        match self {
            Self::GitHub => GITHUB,
            Self::Gitee => GITEE,
        }
    }

    fn name(self) -> &'static str {
        match self {
            Self::GitHub => "GitHub",
            Self::Gitee => "Gitee",
        }
    }

    fn fallback(self) -> Self {
        match self {
            Self::GitHub => Self::Gitee,
            Self::Gitee => Self::GitHub,
        }
    }
}

#[derive(Clone, Deserialize)]
pub struct Entry {
    pub id: String,
    name: String,
    #[serde(default, rename = "nameEn")]
    name_en: Value,
    preview: String,
    download: String,
    size: u64,
    sha256: String,
}

#[derive(Deserialize)]
struct Catalog {
    version: u32,
    wallpapers: Vec<Entry>,
}

fn file_segment(name: &str) -> bool {
    !name.is_empty()
        && name != "."
        && name != ".."
        && name.len() <= 384
        && !name
            .chars()
            .any(|ch| ch.is_control() || "/\\:?#".contains(ch))
}

fn package_segment(url: &str) -> Option<&str> {
    let name = url.strip_prefix(GITHUB)?.strip_prefix("/packs/")?;
    (file_segment(name)
        && name.ends_with(".zip")
        && name
            .bytes()
            .all(|ch| ch.is_ascii_alphanumeric() || b"-_.~%".contains(&ch))
        && !["%2f", "%5c", "%2e"]
            .iter()
            .any(|part| name.to_ascii_lowercase().contains(part)))
    .then_some(name)
}

fn parse(data: &[u8]) -> Result<Vec<Entry>, String> {
    let catalog: Catalog = serde_json::from_slice(data).map_err(|_| "在线目录格式无效")?;
    let mut ids = HashSet::new();
    if catalog.version != 1
        || catalog.wallpapers.is_empty()
        || catalog.wallpapers.len() > 128
        || !catalog.wallpapers.iter().all(|item| {
            !item.id.is_empty()
                && item.id.len() <= 64
                && item
                    .id
                    .bytes()
                    .all(|ch| ch.is_ascii_alphanumeric() || b"_-".contains(&ch))
                && ids.insert(item.id.to_ascii_lowercase())
                && !item.name.trim().is_empty()
                && item.name.chars().count() <= 80
                && item
                    .preview
                    .strip_prefix("previews/")
                    .is_some_and(file_segment)
                && package_segment(&item.download).is_some()
                && (1..=PACKAGE_LIMIT).contains(&item.size)
                && item.sha256.len() == 64
                && item.sha256.bytes().all(|ch| ch.is_ascii_hexdigit())
        })
    {
        return Err("在线目录包含无效壁纸".into());
    }
    Ok(catalog.wallpapers)
}

fn client(timeout: Duration) -> Result<Client, String> {
    Client::builder()
        .connect_timeout(Duration::from_secs(4))
        .timeout(timeout)
        .user_agent(concat!("Action75/", env!("CARGO_PKG_VERSION")))
        .redirect(Policy::custom(|attempt| {
            let url = attempt.url();
            if attempt.previous().len() == 1
                && attempt.previous()[0].host_str() == Some("gitee.com")
                && attempt.previous()[0].path() == url.path()
                && url.scheme() == "https"
                && url.host_str() == Some("raw.giteeusercontent.com")
                && url.port().is_none()
                && url.username().is_empty()
                && url.password().is_none()
                && url.path().starts_with(MIRROR_PATH)
            {
                attempt.follow()
            } else {
                attempt.error("invalid wallpaper mirror redirect")
            }
        }))
        .build()
        .map_err(|_| "无法建立网络连接".into())
}

fn read_bounded(reader: impl Read, limit: u64) -> Result<Vec<u8>, String> {
    let mut data = Vec::new();
    reader
        .take(limit + 1)
        .read_to_end(&mut data)
        .map_err(|_| "读取壁纸资源失败")?;
    if data.len() as u64 > limit {
        return Err("壁纸资源超过大小限制".into());
    }
    Ok(data)
}

fn get(client: &Client, source: Source, url: &str) -> Result<reqwest::blocking::Response, String> {
    client
        .get(url)
        .send()
        .and_then(reqwest::blocking::Response::error_for_status)
        .map_err(|_| format!("无法读取 {} 壁纸资源", source.name()))
}

fn cover_url(source: Source, preview: &str) -> Result<Url, String> {
    let name = preview
        .strip_prefix("previews/")
        .filter(|name| file_segment(name))
        .ok_or("封面路径无效")?;
    let mut url = Url::parse(source.base()).map_err(|_| "封面地址无效")?;
    url.path_segments_mut()
        .map_err(|_| "封面地址无效")?
        .extend(["previews", name]);
    Ok(url)
}

fn decode_cover(data: &[u8]) -> Result<egui::ColorImage, String> {
    let mut reader = image::ImageReader::new(Cursor::new(data))
        .with_guessed_format()
        .map_err(|_| "封面格式无效")?;
    let mut limits = image::Limits::default();
    limits.max_image_width = Some(4096);
    limits.max_image_height = Some(4096);
    limits.max_alloc = Some(32 * 1024 * 1024);
    reader.limits(limits);
    let cover = reader
        .decode()
        .map_err(|_| "无法读取封面")?
        .thumbnail(576, 216)
        .to_rgba8();
    Ok(egui::ColorImage::from_rgba_unmultiplied(
        [cover.width() as usize, cover.height() as usize],
        cover.as_raw(),
    ))
}

fn cache_file(path: &Path, bytes: &[u8], cancelled: &AtomicBool) {
    let Some(parent) = path.parent() else { return };
    if fs::create_dir_all(parent).is_ok()
        && let Ok(mut file) = tempfile::NamedTempFile::new_in(parent)
        && file.write_all(bytes).is_ok()
        && !cancelled.load(Ordering::Acquire)
    {
        let _ = file.persist(path);
    }
}

#[derive(Clone)]
pub struct Package {
    pub id: String,
    entry: Entry,
    source: Source,
}

impl Package {
    pub fn download(&self, path: &Path, cancel: &AtomicBool) -> Result<(), String> {
        check_download(cancel)?;
        // Bound each blocking read so cancellation and mirror fallback
        // do not have to wait 90 seconds on a stalled socket.
        let client = client(Duration::from_secs(8))?;
        self.download_from(&client, self.source, path, cancel)
            .or_else(|primary| {
                check_download(cancel)?;
                self.download_from(&client, self.source.fallback(), path, cancel)
                    .map_err(|fallback| format!("{primary}，{fallback}"))
            })
    }

    fn download_from(
        &self,
        client: &Client,
        source: Source,
        path: &Path,
        cancel: &AtomicBool,
    ) -> Result<(), String> {
        check_download(cancel)?;
        let name = package_segment(&self.entry.download).ok_or("壁纸下载地址无效")?;
        let url = format!("{}/packs/{name}", source.base());
        let response = get(client, source, &url)?;
        check_download(cancel)?;
        self.save_verified(response, source, path, cancel)
    }

    fn save_verified(
        &self,
        response: impl Read,
        source: Source,
        path: &Path,
        cancel: &AtomicBool,
    ) -> Result<(), String> {
        let mut response = response.take(self.entry.size + 1);
        // Do not expose a partial ZIP between attempts or truncate an existing
        // file on a failed download. Persist only after the final cancellation
        // check and verification of both length and digest.
        check_download(cancel)?;
        let mut file = tempfile::NamedTempFile::new_in(path.parent().ok_or("壁纸文件目录无效")?)
            .map_err(|_| "无法创建临时壁纸文件")?;
        let mut digest = Sha256::new();
        let mut size = 0;
        let mut buffer = [0; 64 * 1024];
        loop {
            check_download(cancel)?;
            let bytes = response.read(&mut buffer).map_err(|_| "下载壁纸失败")?;
            check_download(cancel)?;
            if bytes == 0 {
                break;
            }
            size += bytes as u64;
            if size > self.entry.size {
                break;
            }
            file.write_all(&buffer[..bytes])
                .map_err(|_| "无法保存临时壁纸文件")?;
            digest.update(&buffer[..bytes]);
        }
        if size != self.entry.size
            || !format!("{:x}", digest.finalize()).eq_ignore_ascii_case(&self.entry.sha256)
        {
            return Err(format!("{} 壁纸包校验失败", source.name()));
        }
        file.flush().map_err(|_| "无法保存临时壁纸文件")?;
        check_download(cancel)?;
        file.persist(path).map_err(|_| "无法保存临时壁纸文件")?;
        Ok(())
    }
}

fn check_download(cancel: &AtomicBool) -> Result<(), String> {
    if cancel.load(Ordering::Acquire) {
        return Err("已取消下载".into());
    }
    Ok(())
}

enum Message {
    Cached(Vec<Entry>),
    Catalog(Vec<Entry>, Option<Source>),
    Cover(String, egui::ColorImage),
    Failed(String),
}

fn load(
    cache: PathBuf,
    sources: &[Source],
    cancelled: &AtomicBool,
    publish: impl Fn(Message) -> bool + Sync,
) -> Result<(), String> {
    let catalog_path = cache.join("catalog.json");
    let cached = File::open(&catalog_path)
        .ok()
        .and_then(|f| read_bounded(f, CATALOG_LIMIT).ok())
        .and_then(|bytes| parse(&bytes).ok());
    let mut covers = Covers::new(&cache, cancelled);
    // Show the last usable catalog and every local cover before doing any
    // network I/O, including the initial request on a cold start.
    if let Some(entries) = &cached
        && (!publish(Message::Cached(entries.clone())) || !covers.local(entries, &publish))
    {
        return Ok(());
    }
    if cancelled.load(Ordering::Acquire) {
        return Ok(());
    }
    if !sources.is_empty() && let Ok(client) = client(Duration::from_secs(7)) {
        let allow_write = !action75_manager::game_compat::is_elevated().unwrap_or(true);
        for &source in sources {
            if cancelled.load(Ordering::Acquire) {
                return Ok(());
            }
            let url = format!("{}/catalog.json", source.base());
            if let Ok(bytes) =
                get(&client, source, &url).and_then(|response| read_bounded(response, CATALOG_LIMIT))
                && let Ok(entries) = parse(&bytes)
            {
                if cancelled.load(Ordering::Acquire) {
                    return Ok(());
                }
                if allow_write {
                    cache_file(&catalog_path, &bytes, cancelled);
                }
                if publish(Message::Catalog(entries.clone(), Some(source)))
                    && covers.local(&entries, &publish)
                {
                    covers.refresh(&entries, &client, source, allow_write, &publish);
                }
                return Ok(());
            }
        }
    }
    if let Some(entries) = cached {
        publish(Message::Catalog(entries, None));
        Ok(())
    } else {
        Err("无法连接 Gitee 或 GitHub".into())
    }
}

// Store the revision and the cover together in a single atomic replacement.
// Old raw cache files are still usable offline, but refreshed once online.
const COVER_HEADER: &[u8] = b"A75-cover-v1\0";
const COVER_WORKERS: usize = 3;

fn cover_revision(entry: &Entry) -> [u8; 32] {
    let mut hash = Sha256::new();
    hash.update(entry.sha256.as_bytes());
    hash.update(entry.preview.as_bytes());
    hash.finalize().into()
}

fn cached_cover(path: &Path) -> Option<(Option<[u8; 32]>, egui::ColorImage)> {
    let bytes = read_bounded(File::open(path).ok()?, COVER_LIMIT + COVER_HEADER.len() as u64 + 32).ok()?;
    if let Some(body) = bytes.strip_prefix(COVER_HEADER) {
        let (revision, image) = body.split_at_checked(32)?;
        Some((Some(revision.try_into().ok()?), decode_cover(image).ok()?))
    } else {
        Some((None, decode_cover(&bytes).ok()?))
    }
}

fn cover_bytes(entry: &Entry, bytes: &[u8]) -> Vec<u8> {
    [COVER_HEADER, &cover_revision(entry), bytes].concat()
}

struct Covers<'a> {
    cache: &'a Path,
    cancelled: &'a AtomicBool,
    displayed: HashMap<String, Option<[u8; 32]>>,
}

impl<'a> Covers<'a> {
    fn new(cache: &'a Path, cancelled: &'a AtomicBool) -> Self {
        Self { cache, cancelled, displayed: HashMap::new() }
    }

    fn path(&self, entry: &Entry) -> PathBuf {
        self.cache.join(format!("wallpaper-{}.cover", entry.id))
    }

    fn local(&mut self, entries: &[Entry], publish: &impl Fn(Message) -> bool) -> bool {
        for entry in entries {
            if self.cancelled.load(Ordering::Acquire) {
                return false;
            }
            if !self.displayed.contains_key(&entry.id)
                && let Some((revision, image)) = cached_cover(&self.path(entry))
            {
                if !publish(Message::Cover(entry.id.clone(), image)) {
                    return false;
                }
                self.displayed.insert(entry.id.clone(), revision);
            }
        }
        true
    }

    fn pending<'b>(&self, entries: &'b [Entry]) -> Vec<&'b Entry> {
        entries.iter().filter(|entry| {
            self.displayed.get(&entry.id).copied().flatten() != Some(cover_revision(entry))
        }).collect()
    }

    fn refresh(
        &self,
        entries: &[Entry],
        client: &Client,
        source: Source,
        allow_write: bool,
        publish: &(impl Fn(Message) -> bool + Sync),
    ) {
        load_pending(&self.pending(entries), self.cancelled, |entry| {
            for mirror in [source, source.fallback()] {
                if self.cancelled.load(Ordering::Acquire) {
                    return false;
                }
                let Ok(url) = cover_url(mirror, &entry.preview) else { continue };
                let Ok(bytes) = get(client, mirror, url.as_str())
                    .and_then(|response| read_bounded(response, COVER_LIMIT))
                else { continue };
                if self.cancelled.load(Ordering::Acquire) {
                    return false;
                }
                let Ok(cover) = decode_cover(&bytes) else { continue };
                if allow_write {
                    cache_file(&self.path(entry), &cover_bytes(entry, &bytes), self.cancelled);
                }
                return !self.cancelled.load(Ordering::Acquire)
                    && publish(Message::Cover(entry.id.clone(), cover));
            }
            true
        });
    }
}

// The existing catalog thread is one of the workers. Each worker takes the
// next item in display order; the receiver supplies backpressure on upload.
fn load_pending(
    entries: &[&Entry],
    cancelled: &AtomicBool,
    load: impl Fn(&Entry) -> bool + Sync,
) {
    if entries.is_empty() {
        return;
    }
    let next = std::sync::atomic::AtomicUsize::new(0);
    let run = || {
        while !cancelled.load(Ordering::Acquire) {
            let Some(entry) = entries.get(next.fetch_add(1, Ordering::Relaxed)) else { break };
            if !load(entry) {
                cancelled.store(true, Ordering::Release);
                break;
            }
        }
    };
    std::thread::scope(|scope| {
        for _ in 1..COVER_WORKERS.min(entries.len()) {
            // If a helper cannot start, keep serving the queue on this thread.
            let _ = std::thread::Builder::new().name("online-cover".into()).spawn_scoped(scope, &run);
        }
        run();
    });
}

// Each view owns its own receiver. Dropping it also unblocks a producer
// waiting for room and prevents late covers from entering the next view.
struct CatalogWorker {
    receive: mpsc::Receiver<Message>,
    cancelled: Arc<AtomicBool>,
}

impl Drop for CatalogWorker {
    fn drop(&mut self) {
        self.cancelled.store(true, Ordering::Release);
    }
}

#[derive(Default)]
pub struct OnlineWallpapers {
    visible: bool,
    entries: Vec<Entry>,
    textures: HashMap<String, egui::TextureHandle>,
    source: Option<Source>,
    loaded_at: Option<Instant>,
    error: Option<String>,
    worker: Option<CatalogWorker>,
}

impl OnlineWallpapers {
    pub fn loading(&self) -> bool {
        self.worker.is_some()
    }

    pub fn visible(&self) -> bool {
        self.visible
    }

    pub fn close(&mut self) {
        self.visible = false;
        self.worker = None;
        self.textures.clear();
    }

    pub fn open(&mut self, root: &Path, ctx: &egui::Context) {
        self.visible = true;
        if self.worker.is_none() {
            self.start(root, ctx, self.reuse_catalog());
        }
    }

    fn reuse_catalog(&self) -> bool {
        // A cache hit during an outage must not pin this view offline for
        // the entire process lifetime. Reopening after a short interval
        // retries the catalog; explicit refresh always skips the cache.
        let ttl = if self.source.is_some() {
            Duration::from_secs(300)
        } else {
            Duration::from_secs(30)
        };
        !self.entries.is_empty() && self.loaded_at.is_some_and(|t| t.elapsed() < ttl)
    }

    fn start(&mut self, root: &Path, ctx: &egui::Context, reopen: bool) {
        self.error = None;
        let cached = reopen.then(|| (self.entries.clone(), self.source));
        let cache = root.join("data/online-wallpapers-v1");
        let (send, receive) = mpsc::sync_channel(4);
        let cancelled = Arc::new(AtomicBool::new(false));
        let stop = Arc::clone(&cancelled);
        let ctx = ctx.clone();
        match std::thread::Builder::new()
            .name("online-wallpapers".into())
            .spawn(move || {
                let publish = |item| {
                    let ok = send.send(item).is_ok();
                    ctx.request_repaint();
                    ok
                };
                let result = if let Some((entries, source)) = cached {
                    let mut covers = Covers::new(&cache, &stop);
                    if covers.local(&entries, &publish)
                        && let Some(source) = source
                        && !covers.pending(&entries).is_empty()
                        && let Ok(client) = client(Duration::from_secs(7))
                    {
                        let allow_write = !action75_manager::game_compat::is_elevated().unwrap_or(true);
                        covers.refresh(&entries, &client, source, allow_write, &publish);
                    }
                    Ok(())
                } else {
                    load(cache, &[Source::Gitee, Source::GitHub], &stop, &publish)
                };
                if let Err(error) = result {
                    publish(Message::Failed(error));
                }
                drop(send);
                ctx.request_repaint();
            }) {
            Ok(_) => self.worker = Some(CatalogWorker { receive, cancelled }),
            Err(_) => self.error = Some("无法加载在线壁纸，请刷新后重试".into()),
        }
    }

    pub fn poll(&mut self, ctx: &egui::Context) {
        let Some(worker) = &self.worker else { return };
        // Keep a warm-cache burst from uploading the entire catalog in a frame.
        for _ in 0..4 {
            match worker.receive.try_recv() {
                Ok(Message::Cached(entries)) => {
                    self.entries = entries;
                    self.source = None;
                    self.loaded_at = None;
                }
                Ok(Message::Catalog(entries, source)) => {
                    self.entries = entries;
                    self.source = source;
                    self.loaded_at = Some(Instant::now());
                    self.textures
                        .retain(|id, _| self.entries.iter().any(|entry| entry.id == *id));
                }
                Ok(Message::Cover(id, image)) => {
                    let texture = ctx.load_texture(
                        format!("online-{id}"),
                        image,
                        egui::TextureOptions::LINEAR,
                    );
                    self.textures.insert(id, texture);
                }
                Ok(Message::Failed(error)) => self.error = Some(error),
                Err(mpsc::TryRecvError::Empty) => return,
                Err(mpsc::TryRecvError::Disconnected) => {
                    self.worker = None;
                    return;
                }
            }
        }
        ctx.request_repaint();
    }

    fn package(&self, entry: &Entry) -> Package {
        Package {
            id: entry.id.clone(),
            entry: entry.clone(),
            source: self.source.unwrap_or(Source::Gitee),
        }
    }

    pub fn show(
        &mut self,
        ui: &mut egui::Ui,
        root: &Path,
        installed: &[Value],
        enabled: bool,
    ) -> Option<Package> {
        ui.horizontal_wrapped(|ui| {
            ui.label(egui::RichText::new("在线壁纸").font(crate::ui_style::display_font(33.)));
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                if ui.button("返回壁纸库").clicked() {
                    self.close();
                }
                if ui
                    .add_enabled(self.worker.is_none(), egui::Button::new("刷新"))
                    .clicked()
                {
                    self.start(root, ui.ctx(), false);
                }
            });
        });
        if !self.visible {
            return None;
        }
        ui.horizontal_wrapped(|ui| {
            if self.worker.is_some() {
                ui.spinner();
            }
            if let Some(error) = &self.error {
                ui.colored_label(ui.visuals().error_fg_color, error);
            } else if let Some(source) = self.source {
                ui.weak(format!("{} 款 · {}", self.entries.len(), source.name()));
            } else if !self.entries.is_empty() && self.worker.is_some() && self.loaded_at.is_none() {
                ui.weak("显示缓存，正在检查更新…");
            } else if !self.entries.is_empty() {
                ui.weak("离线，显示上次加载的壁纸");
            } else {
                ui.weak("正在加载在线壁纸…");
            }
        });
        ui.add_space(10.);
        let columns = ((ui.available_width() + 18.) / 260.).floor().clamp(1., 4.) as usize;
        let mut selected = None;
        egui::ScrollArea::vertical()
            .id_salt("online-wallpapers")
            .show(ui, |ui| {
                for row in self.entries.chunks(columns) {
                    ui.columns(columns, |cells| {
                        for (entry, cell) in row.iter().zip(cells) {
                            let size = egui::vec2(
                                cell.available_width().max(1.),
                                cell.available_width().max(1.) * 3. / 8.,
                            );
                            if let Some(texture) = self.textures.get(&entry.id) {
                                cell.add(egui::Image::new((texture.id(), size)).corner_radius(3.));
                            } else {
                                let (rect, _) =
                                    cell.allocate_exact_size(size, egui::Sense::hover());
                                cell.painter()
                                    .rect_filled(rect, 3., cell.visuals().faint_bg_color);
                            }
                            cell.horizontal(|ui| {
                                let name = entry.name_en.as_str().map(str::trim)
                                    .filter(|s| action75_manager::i18n::english() && !s.is_empty())
                                    .unwrap_or(&entry.name);
                                ui.add(egui::Label::new(name).truncate())
                                    .on_hover_text(name);
                                ui.with_layout(
                                    egui::Layout::right_to_left(egui::Align::Center),
                                    |ui| {
                                        if in_library(installed, &entry.id) {
                                            ui.weak("已在库中");
                                        } else if ui
                                            .add_enabled(enabled, egui::Button::new("下载并导入"))
                                            .clicked()
                                        {
                                            selected = Some(self.package(entry));
                                        }
                                    },
                                );
                            });
                        }
                    });
                    ui.add_space(16.);
                }
            });
        selected
    }
}

fn in_library(installed: &[Value], id: &str) -> bool {
    installed.iter().any(|pack| {
        pack["id"]
            .as_str()
            .is_some_and(|stored| stored.eq_ignore_ascii_case(id))
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn entry() -> Value {
        json!({
            "id": "sample",
            "name": "样本",
            "description": "封面与壁纸包",
            "preview": "previews/样本.jpg",
            "download": format!("{GITHUB}/packs/%E6%A0%B7%E6%9C%AC.zip"),
            "size": 100,
            "sha256": "01".repeat(32)
        })
    }

    #[test]
    fn catalog_only_accepts_the_official_repository_and_single_file_paths() {
        let mut item = entry();
        let encode =
            |items| serde_json::to_vec(&json!({"version": 1, "wallpapers": items})).unwrap();
        assert!(parse(&encode(vec![item.clone()])).is_ok());
        assert!(parse(&encode(vec![item.clone(), item.clone()])).is_err());
        item["preview"] = json!("previews/../local.png");
        assert!(parse(&encode(vec![item])).is_err());
        let mut item = entry();
        item["download"] = json!(format!("{GITHUB}/packs/folder%2Fpack.zip"));
        assert!(parse(&encode(vec![item])).is_err());
        let mut item = entry();
        item["download"] = json!("https://example.com/self.zip");
        assert!(parse(&encode(vec![item])).is_err());
        assert_eq!(
            cover_url(Source::Gitee, "previews/样本.jpg")
                .unwrap()
                .as_str(),
            format!("{GITEE}/previews/%E6%A0%B7%E6%9C%AC.jpg"),
        );
    }

    #[test]
    fn download_cancellation_stops_after_a_read_and_integrity_checks_still_apply() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("partial.zip");
        let body = vec![0x34u8; 130_000];
        let mut item: Entry = serde_json::from_value(entry()).unwrap();
        item.size = body.len() as u64;
        item.sha256 = format!("{:x}", Sha256::digest(&body));
        let package = Package {
            id: item.id.clone(),
            entry: item,
            source: Source::GitHub,
        };
        let cancel = AtomicBool::new(true);
        assert!(package.download(&path, &cancel).is_err());
        assert!(!path.exists());
        struct CancelOnRead<'a>(&'a AtomicBool);
        impl Read for CancelOnRead<'_> {
            fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
                assert!(!self.0.swap(true, Ordering::AcqRel));
                buf.fill(0x34);
                Ok(buf.len())
            }
        }
        cancel.store(false, Ordering::Release);
        let save =
            |reader: &mut dyn Read| package.save_verified(reader, package.source, &path, &cancel);
        assert_eq!(save(&mut CancelOnRead(&cancel)).unwrap_err(), "已取消下载");
        assert!(!path.exists());
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 0);
        fs::write(&path, b"existing").unwrap();
        cancel.store(false, Ordering::Release);
        assert!(save(&mut Cursor::new(&body[..400])).is_err());
        assert!(save(&mut Cursor::new(vec![0; body.len()])).is_err());
        assert!(save(&mut Cursor::new(vec![0; body.len() + 1])).is_err());
        assert_eq!(fs::read(&path).unwrap(), b"existing");
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 1);
        save(&mut Cursor::new(&body)).unwrap();
        assert_eq!(fs::read(path).unwrap(), body);
    }

    #[test]
    fn closing_discards_covers_and_disconnects_even_with_pending_images() {
        let (send, receive) = mpsc::sync_channel(6);
        let cancelled = Arc::new(AtomicBool::new(false));
        let mut view = OnlineWallpapers {
            visible: true,
            worker: Some(CatalogWorker {
                receive,
                cancelled: cancelled.clone(),
            }),
            ..Default::default()
        };
        let ctx = egui::Context::default();
        for i in 0..6 {
            send.send(Message::Cover(
                i.to_string(),
                egui::ColorImage::filled([2, 2], egui::Color32::RED),
            ))
            .unwrap();
        }
        view.poll(&ctx);
        assert_eq!(view.textures.len(), 4);
        view.close();
        assert!(!view.visible() && !view.loading() && view.textures.is_empty());
        assert!(cancelled.load(Ordering::Acquire));
        assert!(send.try_send(Message::Failed("late".into())).is_err());
    }

    #[test]
    fn reopening_keeps_the_catalog_and_decodes_cached_covers_offline() {
        let root = tempfile::tempdir().unwrap();
        let cache = root.path().join("data/online-wallpapers-v1");
        let path = cache.join("wallpaper-sample.cover");
        let png = include_bytes!("../../../assets/app.png");
        cache_file(&path, png, &AtomicBool::new(false));
        cache_file(&path, b"stale", &AtomicBool::new(true));
        assert_eq!(fs::read(path).unwrap(), png);
        let mut view = OnlineWallpapers {
            entries: vec![serde_json::from_value(entry()).unwrap()],
            loaded_at: Some(Instant::now()),
            ..Default::default()
        };
        let ctx = egui::Context::default();
        for _ in 0..2 {
            view.open(root.path(), &ctx);
            let deadline = std::time::Instant::now() + Duration::from_secs(5);
            while view.loading() {
                assert!(std::time::Instant::now() < deadline);
                view.poll(&ctx);
                std::thread::sleep(Duration::from_millis(10));
            }
            assert!(view.textures.contains_key("sample"));
            view.close();
            assert_eq!(view.entries.len(), 1);
            assert!(view.textures.is_empty());
        }
    }

    #[test]
    fn offline_and_online_catalogs_expire_on_reopen() {
        let (send, receive) = mpsc::sync_channel(1);
        let mut view = OnlineWallpapers {
            worker: Some(CatalogWorker {
                receive,
                cancelled: Arc::new(AtomicBool::new(false)),
            }),
            ..Default::default()
        };
        send.send(Message::Catalog(
            vec![serde_json::from_value(entry()).unwrap()],
            None,
        ))
        .unwrap();
        view.poll(&egui::Context::default());
        view.close();
        assert!(view.reuse_catalog());
        view.loaded_at = Some(Instant::now() - Duration::from_secs(35));
        assert!(!view.reuse_catalog());
        view.source = Some(Source::Gitee);
        assert!(view.reuse_catalog());
        view.loaded_at = Some(Instant::now() - Duration::from_secs(301));
        assert!(!view.reuse_catalog());
    }

    #[test]
    fn local_covers_publish_first_and_only_stale_or_missing_entries_need_mirrors() {
        let cache = tempfile::tempdir().unwrap();
        let stop = AtomicBool::new(false);
        let mut covers = Covers::new(cache.path(), &stop);
        let entries: Vec<Entry> = (0..19).map(|n| {
            let mut item: Entry = serde_json::from_value(entry()).unwrap();
            item.id = format!("card-{n}");
            item
        }).collect();
        let png = include_bytes!("../../../assets/app.png");
        let mut latest = entries.clone();
        for item in &entries[..17] {
            cache_file(&covers.path(item), &cover_bytes(item, png), &stop);
        }
        // A previous-release cache file without a revision remains displayable.
        cache_file(&covers.path(&entries[17]), png, &stop);
        latest[1].sha256 = "ab".repeat(32);
        latest[3].preview = "previews/new.png".into();
        let (tx, rx) = mpsc::channel();
        assert!(covers.local(&entries, &|msg| tx.send(msg).is_ok()));
        assert!(covers.local(&latest, &|msg| tx.send(msg).is_ok()));
        assert_eq!(rx.try_iter().count(), 18, "cached covers should only be decoded once");
        let pending = covers.pending(&latest);
        let ids: Vec<_> = pending.iter().map(|item| item.id.as_str()).collect();
        assert_eq!(ids, ["card-1", "card-3", "card-17", "card-18"]);
        let pkg = OnlineWallpapers::default().package(&entries[0]);
        assert!(matches!(pkg.source, Source::Gitee));
    }

    #[test]
    fn a_slow_first_cover_does_not_block_others_and_cancel_prevents_queued_requests() {
        use std::sync::{Mutex, atomic::AtomicUsize};
        let mut entries = vec![serde_json::from_value::<Entry>(entry()).unwrap(); 19];
        for (index, item) in entries.iter_mut().enumerate() {
            item.id = index.to_string();
        }
        let queue: Vec<_> = entries.iter().collect();
        let cancel = AtomicBool::new(false);
        let active = AtomicUsize::new(0);
        let peak = AtomicUsize::new(0);
        let calls = AtomicUsize::new(0);
        let (tx, rx) = mpsc::channel();
        let wake = Mutex::new(rx);
        load_pending(&queue, &cancel, |item| {
            peak.fetch_max(active.fetch_add(1, Ordering::SeqCst) + 1, Ordering::SeqCst);
            calls.fetch_add(1, Ordering::SeqCst);
            if item.id == "0" {
                wake.lock().unwrap().recv_timeout(Duration::from_secs(2)).unwrap();
            } else {
                cancel.store(true, Ordering::Release);
                tx.send(()).unwrap();
            }
            active.fetch_sub(1, Ordering::SeqCst);
            true
        });
        assert!((2..=COVER_WORKERS).contains(&calls.load(Ordering::SeqCst)));
        assert!(peak.load(Ordering::SeqCst) <= COVER_WORKERS);
        load_pending(&queue, &cancel, |_| panic!("cancelled queue resumed"));
    }

    #[test]
    fn offline_load_returns_the_last_valid_catalog() {
        let cache = tempfile::tempdir().unwrap();
        cache_file(
            &cache.path().join("catalog.json"),
            &serde_json::to_vec(&json!({"version": 1, "wallpapers": [entry()]})).unwrap(),
            &AtomicBool::new(false),
        );
        let (tx, rx) = mpsc::channel();
        load(
            cache.path().to_owned(),
            &[],
            &AtomicBool::new(false),
            |item| tx.send(item).is_ok(),
        )
        .unwrap();
        assert!(matches!(rx.recv().unwrap(), Message::Cached(_)));
        let Message::Catalog(entries, source) = rx.recv().unwrap() else {
            panic!("missing cached catalog")
        };
        assert!(source.is_none());
        assert_eq!(entries[0].id, "sample");
    }

    #[test]
    #[ignore = "requires access to the public GitHub and Gitee wallpaper repositories"]
    fn public_sources_serve_the_same_verified_catalog_package() {
        let scratch = tempfile::tempdir().unwrap();
        let client = client(Duration::from_secs(15)).unwrap();
        for source in [Source::GitHub, Source::Gitee] {
            let response =
                get(&client, source, &format!("{}/catalog.json", source.base())).unwrap();
            let items = parse(&read_bounded(response, CATALOG_LIMIT).unwrap()).unwrap();
            let entry = items
                .into_iter()
                .find(|item| item.id == "meniscus-ferrofluid-v1")
                .unwrap();
            let url = cover_url(source, &entry.preview).unwrap();
            let cover = get(&client, source, url.as_str()).unwrap();
            assert!(decode_cover(&read_bounded(cover, COVER_LIMIT).unwrap()).is_ok());
            let path = scratch.path().join("official.zip");
            let package = Package {
                id: entry.id.clone(),
                entry,
                source,
            };
            package
                .download_from(&client, source, &path, &AtomicBool::new(false))
                .unwrap();
        }
    }
}
