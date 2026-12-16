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
    time::Duration,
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
        let client = client(Duration::from_secs(90))?;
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
        let mut file = File::create(path).map_err(|_| "无法创建临时壁纸文件")?;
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
        file.flush().map_err(|_| "无法保存临时壁纸文件".into())
    }
}

fn check_download(cancel: &AtomicBool) -> Result<(), String> {
    if cancel.load(Ordering::Acquire) {
        return Err("已取消下载".into());
    }
    Ok(())
}

enum Message {
    Catalog(Vec<Entry>, Option<Source>),
    Cover(String, egui::ColorImage),
    Failed(String),
}

fn load(
    cache: PathBuf,
    sources: &[Source],
    cancelled: &AtomicBool,
    publish: impl Fn(Message) -> bool,
) -> Result<(), String> {
    let client = client(Duration::from_secs(7))?;
    let allow_write = !action75_manager::game_compat::is_elevated().unwrap_or(true);
    let catalog_path = cache.join("catalog.json");
    let mut catalog = None;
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
            catalog = Some((entries, Some(source)));
            break;
        }
    }
    let (entries, source) = match catalog {
        Some(online) => online,
        None => {
            let file = File::open(catalog_path).map_err(|_| "无法连接 GitHub 或 Gitee")?;
            let entries = parse(&read_bounded(file, CATALOG_LIMIT)?)?;
            (entries, None)
        }
    };
    if !publish(Message::Catalog(entries.clone(), source)) {
        return Ok(());
    }
    Covers {
        cache,
        client,
        source,
        allow_write,
        cancelled,
    }
    .load(entries, false, publish);
    Ok(())
}

struct Covers<'a> {
    cache: PathBuf,
    client: Client,
    source: Option<Source>,
    allow_write: bool,
    cancelled: &'a AtomicBool,
}

impl Covers<'_> {
    fn load(self, entries: Vec<Entry>, prefer_cache: bool, publish: impl Fn(Message) -> bool) {
        let Self {
            cache,
            client,
            source,
            allow_write,
            cancelled,
        } = self;
        for entry in entries {
            if cancelled.load(Ordering::Acquire) {
                break;
            }
            let path = cache.join(format!("wallpaper-{}.cover", entry.id));
            let local = || {
                File::open(&path)
                    .ok()
                    .and_then(|file| read_bounded(file, COVER_LIMIT).ok())
                    .and_then(|bytes| decode_cover(&bytes).ok())
            };
            let remote = || {
                source.and_then(|preferred| {
                    [preferred, preferred.fallback()]
                        .into_iter()
                        .find_map(|mirror| {
                            if cancelled.load(Ordering::Acquire) {
                                return None;
                            }
                            let url = cover_url(mirror, &entry.preview).ok()?;
                            let bytes =
                                read_bounded(get(&client, mirror, url.as_str()).ok()?, COVER_LIMIT)
                                    .ok()?;
                            if cancelled.load(Ordering::Acquire) {
                                return None;
                            }
                            let cover = decode_cover(&bytes).ok()?;
                            if allow_write {
                                cache_file(&path, &bytes, cancelled);
                            }
                            Some(cover)
                        })
                })
            };
            let cover = if prefer_cache {
                local().or_else(remote)
            } else {
                remote().or_else(|| {
                    if cancelled.load(Ordering::Acquire) {
                        None
                    } else {
                        local()
                    }
                })
            };
            if let Some(cover) = cover
                && !publish(Message::Cover(entry.id, cover))
            {
                break;
            }
        }
    }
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
            self.start(root, ctx, !self.entries.is_empty());
        }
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
                    client(Duration::from_secs(7)).map(|client| {
                        let allow_write =
                            !action75_manager::game_compat::is_elevated().unwrap_or(true);
                        Covers {
                            cache,
                            client,
                            source,
                            allow_write,
                            cancelled: &stop,
                        }
                        .load(entries, true, &publish);
                    })
                } else {
                    load(cache, &[Source::GitHub, Source::Gitee], &stop, &publish)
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
                Ok(Message::Catalog(entries, source)) => {
                    self.entries = entries;
                    self.source = source;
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
            source: self.source.unwrap_or(Source::GitHub),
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
                                ui.add(egui::Label::new(&entry.name).truncate())
                                    .on_hover_text(&entry.name);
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
        assert_eq!(fs::metadata(&path).unwrap().len(), 0);
        cancel.store(false, Ordering::Release);
        assert!(save(&mut Cursor::new(&body[..400])).is_err());
        assert!(save(&mut Cursor::new(vec![0; body.len()])).is_err());
        assert!(save(&mut Cursor::new(vec![0; body.len() + 1])).is_err());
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
