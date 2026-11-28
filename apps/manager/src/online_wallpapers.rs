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
    sync::mpsc,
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

fn cache_file(path: &Path, bytes: &[u8]) {
    let Some(parent) = path.parent() else { return };
    if fs::create_dir_all(parent).is_ok()
        && let Ok(mut file) = tempfile::NamedTempFile::new_in(parent)
        && file.write_all(bytes).is_ok()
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
    pub fn download(&self, path: &Path) -> Result<(), String> {
        let client = client(Duration::from_secs(90))?;
        self.download_from(&client, self.source, path)
            .or_else(|primary| {
                self.download_from(&client, self.source.fallback(), path)
                    .map_err(|fallback| format!("{primary}，{fallback}"))
            })
    }

    fn download_from(&self, client: &Client, source: Source, path: &Path) -> Result<(), String> {
        let name = package_segment(&self.entry.download).ok_or("壁纸下载地址无效")?;
        let url = format!("{}/packs/{name}", source.base());
        let response = get(client, source, &url)?;
        let mut response = response.take(self.entry.size + 1);
        let mut file = File::create(path).map_err(|_| "无法创建临时壁纸文件")?;
        let mut digest = Sha256::new();
        let mut size = 0;
        let mut buffer = [0; 64 * 1024];
        loop {
            let bytes = response.read(&mut buffer).map_err(|_| "下载壁纸失败")?;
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

enum Message {
    Catalog(Vec<Entry>, Option<Source>),
    Cover(String, egui::ColorImage),
    Failed(String),
}

fn load(
    cache: PathBuf,
    sources: &[Source],
    publish: impl Fn(Message) -> bool,
) -> Result<(), String> {
    let client = client(Duration::from_secs(7))?;
    let allow_write = !action75_manager::game_compat::is_elevated().unwrap_or(true);
    let catalog_path = cache.join("catalog.json");
    let mut catalog = None;
    for &source in sources {
        let url = format!("{}/catalog.json", source.base());
        if let Ok(bytes) =
            get(&client, source, &url).and_then(|response| read_bounded(response, CATALOG_LIMIT))
            && let Ok(entries) = parse(&bytes)
        {
            if allow_write {
                cache_file(&catalog_path, &bytes);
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
    for entry in entries {
        let path = cache.join(format!("wallpaper-{}.cover", entry.id));
        let local = || {
            File::open(&path)
                .ok()
                .and_then(|file| read_bounded(file, COVER_LIMIT).ok())
                .and_then(|bytes| decode_cover(&bytes).ok())
        };
        let cover = source
            .and_then(|preferred| {
                [preferred, preferred.fallback()]
                    .into_iter()
                    .find_map(|mirror| {
                        let url = cover_url(mirror, &entry.preview).ok()?;
                        let bytes =
                            read_bounded(get(&client, mirror, url.as_str()).ok()?, COVER_LIMIT)
                                .ok()?;
                        let cover = decode_cover(&bytes).ok()?;
                        if allow_write {
                            cache_file(&path, &bytes);
                        }
                        Some(cover)
                    })
            })
            .or_else(local);
        if let Some(cover) = cover
            && !publish(Message::Cover(entry.id, cover))
        {
            break;
        }
    }
    Ok(())
}

#[derive(Default)]
pub struct OnlineWallpapers {
    visible: bool,
    entries: Vec<Entry>,
    textures: HashMap<String, egui::TextureHandle>,
    source: Option<Source>,
    error: Option<String>,
    worker: Option<mpsc::Receiver<Message>>,
    resumed: Option<String>,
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
        self.resumed = None;
    }

    pub fn open(&mut self, root: &Path, ctx: &egui::Context) {
        self.visible = true;
        if self.entries.is_empty() && self.worker.is_none() {
            self.refresh(root, ctx);
        }
    }

    pub fn resume(&mut self, id: String, root: &Path, ctx: &egui::Context) {
        self.resumed = Some(id);
        self.open(root, ctx);
    }

    fn refresh(&mut self, root: &Path, ctx: &egui::Context) {
        self.error = None;
        let cache = root.join("data/online-wallpapers-v1");
        let (send, receive) = mpsc::channel();
        let ctx = ctx.clone();
        match std::thread::Builder::new()
            .name("online-wallpapers".into())
            .spawn(move || {
                let publish = |item| {
                    let ok = send.send(item).is_ok();
                    ctx.request_repaint();
                    ok
                };
                if let Err(error) = load(cache, &[Source::GitHub, Source::Gitee], &publish) {
                    publish(Message::Failed(error));
                }
                drop(send);
                ctx.request_repaint();
            }) {
            Ok(_) => self.worker = Some(receive),
            Err(_) => self.error = Some("无法加载在线壁纸，请刷新后重试".into()),
        }
    }

    pub fn poll(&mut self, ctx: &egui::Context) {
        let Some(receive) = &self.worker else { return };
        loop {
            match receive.try_recv() {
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
                Err(mpsc::TryRecvError::Empty) => break,
                Err(mpsc::TryRecvError::Disconnected) => {
                    self.worker = None;
                    break;
                }
            }
        }
    }

    pub fn take_resumed(&mut self, installed: &[Value]) -> Option<Package> {
        let id = self.resumed.as_ref()?;
        if let Some(entry) = self.entries.iter().find(|entry| entry.id == *id) {
            self.resumed = None;
            if in_library(installed, &entry.id) {
                return None;
            }
            Some(self.package(entry))
        } else {
            if self.worker.is_none() {
                self.resumed = None;
                self.error
                    .get_or_insert_with(|| "这款壁纸已从在线壁纸库下架".into());
            }
            None
        }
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
                    self.refresh(root, ui.ctx());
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
    fn offline_load_returns_the_last_valid_catalog() {
        let cache = tempfile::tempdir().unwrap();
        cache_file(
            &cache.path().join("catalog.json"),
            &serde_json::to_vec(&json!({"version": 1, "wallpapers": [entry()]})).unwrap(),
        );
        let (tx, rx) = mpsc::channel();
        load(cache.path().to_owned(), &[], |item| tx.send(item).is_ok()).unwrap();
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
            package.download_from(&client, source, &path).unwrap();
        }
    }
}
