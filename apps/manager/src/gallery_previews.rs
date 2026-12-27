use eframe::egui;
use serde_json::Value;
use std::{
    collections::HashMap,
    fs,
    path::{Path, PathBuf},
    sync::{Arc, atomic::{AtomicUsize, Ordering}, mpsc},
    thread,
    time::SystemTime,
};

// Visible cards are always retained, even when they exceed this scroll-back budget.
const CACHE_LIMIT: usize = 6;
const DECODE_BATCH: usize = 6;
const _: () = assert!(DECODE_BATCH <= usize::BITS as usize);
const MAX_IMAGE_SIDE: u32 = 8192;

pub struct Preview {
    pub highlight: egui::Color32,
    pub color: egui::Color32,
    pub image: egui::TextureHandle,
    pub diffusion: Arc<egui::ColorImage>,
    pub frost: Arc<egui::ColorImage>,
    pub(crate) veil: crate::gallery_card::VeilCache,
}

#[derive(PartialEq, Clone)]
struct Stamp {
    file: PathBuf,
    bytes: u64,
    modified: SystemTime,
}

struct Entry {
    directory: String,
    checked: u64,
    used: u64,
    stamp: Option<Stamp>,
    preview: Option<Preview>,
}

struct Request {
    id: String,
    directory: String,
    stamp: Option<Stamp>,
}

enum Decoded {
    Unchanged,
    Missing,
    Image {
        stamp: Option<Stamp>,
        pixels: egui::ColorImage,
        highlight: egui::Color32,
        color: egui::Color32,
        diffusion: egui::ColorImage,
        frost: egui::ColorImage,
    },
}

type Batch<T> = (u64, Vec<T>);

struct Loader {
    jobs: mpsc::SyncSender<Batch<Request>>,
    results: mpsc::Receiver<Batch<(Request, Decoded)>>,
    // Only one batch can be outstanding. One bit per position lets the
    // decoder skip work after the viewport, catalog or selected pack changes.
    pending: Vec<String>,
    wanted: Arc<AtomicUsize>,
}

impl Loader {
    fn new(repaint: egui::Context) -> Self {
        let (jobs, requests) = mpsc::sync_channel::<Batch<Request>>(1);
        let (reply, results) = mpsc::channel();
        let wanted = Arc::new(AtomicUsize::new(0));
        let active = wanted.clone();
        thread::spawn(move || {
            while let Ok((generation, requests)) = requests.recv() {
                let results = decode_batch(requests, &active);
                if reply.send((generation, results)).is_err() {
                    break;
                }
                repaint.request_repaint();
            }
        });
        Self {
            jobs,
            results,
            pending: Vec::new(),
            wanted,
        }
    }

    fn submit(&mut self, generation: u64, requests: Vec<Request>) {
        debug_assert!(self.pending.is_empty());
        self.pending.extend(requests.iter().map(|r| r.id.clone()));
        // The channel publishes the initial mask. Do not reuse it until
        // receive() consumes the reply, even when all jobs are cancelled.
        self.wanted.store(usize::MAX, Ordering::Relaxed);
        if self.jobs.try_send((generation, requests)).is_err() {
            self.pending.clear();
        }
    }
}

impl Drop for Loader {
    fn drop(&mut self) {
        self.wanted.store(0, Ordering::Relaxed);
    }
}

fn decode_batch(requests: Vec<Request>, wanted: &AtomicUsize) -> Vec<(Request, Decoded)> {
    requests.into_iter().enumerate().filter_map(|(index, request)| {
        if wanted.load(Ordering::Relaxed) & (1 << index) == 0 {
            return None;
        }
        let decoded = decode(&request);
        Some((request, decoded))
    }).collect()
}

#[derive(Default)]
pub struct Cache {
    entries: HashMap<String, Entry>,
    loader: Option<Loader>,
    generation: u64,
    frame: u64,
    hidden_since: Option<f64>,
}

impl Cache {
    pub fn show_grid(&mut self) {
        self.hidden_since = None;
    }

    /// Keep the last viewport warm across a quick tab switch or restore.
    /// After a longer absence, only the playing cover can still be needed by
    /// the stage, palette and restore animation. Dropping the loader cancels
    /// queued work and frees any unread CPU images without joining the thread.
    pub fn hide_grid(&mut self, ctx: &egui::Context, current: &str, fetching_cover: bool) -> bool {
        const GRACE_SECONDS: f64 = 6.;
        let now = ctx.input(|input| input.time);
        let elapsed = now - *self.hidden_since.get_or_insert(now);
        if elapsed < GRACE_SECONDS {
            if self.loader.is_some() || !self.entries.is_empty() {
                ctx.request_repaint_after(std::time::Duration::from_secs_f64(GRACE_SECONDS - elapsed));
            }
            return false;
        }
        self.entries.retain(|id, _| id == current);
        if !fetching_cover {
            self.loader = None;
        }
        true
    }

    fn invalidate(&mut self) {
        self.generation = self.generation.wrapping_add(1);
        if let Some(loader) = &self.loader {
            loader.wanted.store(0, Ordering::Relaxed);
        }
    }

    pub fn refresh(&mut self, packs: &[Value]) {
        self.invalidate();
        if !self.entries.is_empty() {
            let current: HashMap<_, _> = packs.iter().filter_map(source).collect();
            self.entries.retain(|id, entry| {
                current.get(id.as_str()).copied() == Some(entry.directory.as_str())
            });
        }
    }

    pub fn forget(&mut self, id: &str) {
        self.entries.remove(id);
        self.invalidate();
    }

    pub fn get(&self, id: &str) -> Option<&Preview> {
        self.entries.get(id)?.preview.as_ref()
    }

    /// A missing or invalid file is also a completed lookup until the catalog
    /// changes. Off-gallery pages should not schedule a decode on every frame.
    pub fn checked(&self, id: &str) -> bool {
        self.entries.get(id).is_some_and(|entry| entry.checked == self.generation)
    }

    pub fn prepare_visible<'a>(
        &mut self,
        ctx: &egui::Context,
        visible: impl Iterator<Item = &'a Value>,
    ) {
        let mut completed = self.receive();
        self.frame = self.frame.wrapping_add(1);
        let mut wanted = 0;
        let mut requests = Vec::new();
        for (id, directory) in visible.filter_map(source) {
            // A scroll can replace the entire viewport while a batch is in
            // flight. Upload only still-requested covers, including any pinned
            // playing cover. Drop stale decoded pixels before GPU allocation.
            if let Some(index) = completed.iter().position(|(request, _)| {
                request.id == id && request.directory == directory
            }) {
                let (request, decoded) = completed.swap_remove(index);
                self.apply(ctx, request, decoded);
            }
            let mut entry = self.entries.get_mut(id);
            if let Some(entry) = entry.as_deref_mut() {
                entry.used = self.frame;
                if entry.checked == self.generation {
                    continue;
                }
            }
            if let Some(loader) = &self.loader
                && !loader.pending.is_empty()
            {
                if let Some(index) = loader.pending.iter().position(|key| key == id) {
                    wanted |= 1 << index;
                }
            } else if requests.len() < DECODE_BATCH {
                requests.push(Request {
                    id: id.to_owned(),
                    directory: directory.to_owned(),
                    stamp: entry.and_then(|entry| entry.stamp.clone()),
                });
            }
        }

        // Keep all visible entries, even if a tall window shows more than the
        // usual cache size. Scroll history never competes with visible rows.
        while self.entries.len() > CACHE_LIMIT {
            let Some(stale) = self
                .entries
                .iter()
                .filter(|(_, entry)| entry.used != self.frame)
                .min_by_key(|(_, entry)| entry.used)
                .map(|(id, _)| id.clone())
            else {
                break;
            };
            self.entries.remove(&stale);
        }

        if !requests.is_empty() {
            let loader = self.loader.get_or_insert_with(|| Loader::new(ctx.clone()));
            loader.submit(self.generation, requests);
        } else if let Some(loader) = &self.loader
            && !loader.pending.is_empty()
        {
            // Cancellation is advisory. A decode can already be underway;
            // the visibility check above is authoritative before upload.
            loader.wanted.fetch_and(wanted, Ordering::Relaxed);
        }
    }

    fn receive(&mut self) -> Vec<(Request, Decoded)> {
        let Some(loader) = &mut self.loader else {
            return Vec::new();
        };
        let Ok((generation, results)) = loader.results.try_recv() else {
            return Vec::new();
        };
        loader.pending.clear();
        if generation != self.generation {
            return Vec::new();
        }
        results
    }

    fn apply(&mut self, ctx: &egui::Context, request: Request, decoded: Decoded) {
        let generation = self.generation;
        let id = request.id;
        let (stamp, preview) = match decoded {
            Decoded::Unchanged => {
                if let Some(entry) = self.entries.get_mut(&id) {
                    entry.checked = generation;
                }
                return;
            }
            Decoded::Missing => (None, None),
            Decoded::Image { stamp, pixels, color, highlight, diffusion, frost } => {
                let image = ctx.load_texture(&id, pixels, egui::TextureOptions::LINEAR);
                (
                    stamp,
                    Some(Preview {
                        highlight,
                        image,
                        color,
                        diffusion: Arc::new(diffusion),
                        frost: Arc::new(frost),
                        veil: Default::default(),
                    }),
                )
            }
        };
        self.entries.insert(
            id,
            Entry {
                directory: request.directory,
                checked: generation,
                used: self.frame,
                stamp,
                preview,
            },
        );
    }
}

fn source(pack: &Value) -> Option<(&str, &str)> {
    Some((pack["id"].as_str()?, pack["path"].as_str()?))
}

fn decode(request: &Request) -> Decoded {
    let dir = Path::new(&request.directory);
    let manifest = fs::read(dir.join("manifest.json"))
        .ok()
        .and_then(|bytes| serde_json::from_slice::<Value>(&bytes).ok());
    let name = manifest
        .as_ref()
        .and_then(|value| {
            value["preview"]
                .as_str()
                .or_else(|| value["background"].as_str())
        })
        .unwrap_or("preview.png");
    let file = dir.join(name);
    let Ok(metadata) = fs::metadata(&file) else {
        return Decoded::Missing;
    };
    if !metadata.is_file() || metadata.len() > 32 * 1024 * 1024 {
        return Decoded::Missing;
    }
    let stamp = metadata.modified().ok().map(|modified| Stamp {
        file: file.clone(),
        bytes: metadata.len(),
        modified,
    });
    if stamp.is_some() && stamp == request.stamp {
        return Decoded::Unchanged;
    }
    let Some(rgba) = load_preview(&file) else {
        return Decoded::Missing;
    };
    let small = image::imageops::thumbnail(&rgba, 24, 9);
    let mut frost = image::imageops::blur(&image::imageops::grayscale(&small), 1.25);
    let bottom = frost.height() - 1;
    for (_, row, pixel) in frost.enumerate_pixels_mut() {
        pixel.0[0] = 8 + pixel.0[0] / 8 + (bottom - row) as u8 * 2;
    }
    let frost = egui::ColorImage::new(
        [frost.width() as usize, frost.height() as usize],
        frost
            .iter()
            .copied()
            .map(egui::Color32::from_white_alpha)
            .collect(),
    );
    // The loader owns all per-pixel CPU work. The UI thread receives the
    // exact same premultiplied image, backdrop color and mask for upload.
    let pixels = egui::ColorImage::from_rgba_unmultiplied(
        [rgba.width() as usize, rgba.height() as usize],
        rgba.as_raw(),
    );
    let color = crate::live_preview::backdrop::sample(&pixels)
        .unwrap_or(egui::Color32::GRAY);
    let highlight = light_sample(&small).unwrap_or(color);
    let diffusion = crate::live_preview::diffusion::sample(&pixels);
    Decoded::Image { stamp, pixels, color, highlight, diffusion, frost }
}

// Use the existing 24 × 9 thumbnail, not individual frames of a running
// wallpaper. Favor colorful highlights without letting one pixel set the tint.
fn light_sample(small: &image::RgbaImage) -> Option<egui::Color32> {
    weighted_light(small.pixels().map(|pixel| pixel.0))
}

pub(crate) fn weighted_light(samples: impl Iterator<Item = [u8; 4]>) -> Option<egui::Color32> {
    let mut rgb = [0.; 3];
    let mut sum = 0.;
    for [r, g, b, alpha] in samples {
        if alpha < 128 {
            continue;
        }
        let peak = r.max(g).max(b);
        let chroma = peak - r.min(g).min(b);
        let weight = (peak as f32).powi(2) * (chroma as f32 + 12.);
        for (value, sample) in rgb.iter_mut().zip([r, g, b]) {
            *value += weight * sample as f32;
        }
        sum += weight;
    }
    if sum == 0. { return None; }
    let [r,g,b] = rgb.map(|x| (x / sum).round() as u8);
    Some(egui::Color32::from_rgb(r,g,b))
}

fn load_preview(file: &Path) -> Option<image::RgbaImage> {
    let reader = image::ImageReader::open(file)
        .ok()?
        .with_guessed_format()
        .ok()?;
    action75_manager::thumbnail::decode(reader, MAX_IMAGE_SIDE).ok()
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::time::{Duration, Instant, UNIX_EPOCH};

    struct Fixture(PathBuf);

    impl Fixture {
        fn new() -> Self {
            let nonce = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos();
            Self(
                std::env::temp_dir()
                    .join(format!("action75-previews-{}-{nonce}", std::process::id())),
            )
        }

        fn pack(&self, id: &str, subdir: &str) -> Value {
            let directory = self.0.join(subdir);
            fs::create_dir_all(&directory).unwrap();
            image::RgbaImage::from_pixel(16, 6, image::Rgba([32, 64, 96, 255]))
                .save(directory.join("preview.png"))
                .unwrap();
            json!({"id":id,"path":directory})
        }
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn settle(cache: &mut Cache, ctx: &egui::Context, visible: &[Value]) {
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            let _ = ctx.run(egui::RawInput::default(), |ctx| {
                cache.prepare_visible(ctx, visible.iter());
            });
            if cache.loader.as_ref().is_none_or(|loader| loader.pending.is_empty()) {
                break;
            }
            assert!(Instant::now() < deadline, "Visible previews did not settle");
            thread::sleep(Duration::from_millis(1));
        }
    }

    #[test]
    fn highlights_ignore_transparent_pixels_and_follow_the_cover() {
        let mut sample = image::RgbaImage::new(24, 9);
        assert_eq!(light_sample(&sample), None);
        sample.put_pixel(0, 0, image::Rgba([0, 0, 255, 0]));
        sample.put_pixel(2, 0, image::Rgba([242, 170, 92, 255]));
        let warm = light_sample(&sample).unwrap();
        assert!(warm.r() > warm.g() && warm.g() > warm.b());
        for p in sample.pixels_mut() {
            *p = image::Rgba([54, 154, 232, 255]);
        }
        let blue = light_sample(&sample).unwrap();
        assert!(blue.b() > blue.g() && blue.g() > blue.r());
    }

    #[test]
    fn decoded_cover_contains_final_premultiplied_pixels_and_backdrop_color() {
        let directory = tempfile::tempdir().unwrap();
        let file = directory.path().join("preview.png");
        let source = image::RgbaImage::from_fn(480, 180, |x, y| {
            image::Rgba([x as u8, y as u8, 80, (x + y) as u8])
        });
        source.save(&file).unwrap();
        let expected = egui::ColorImage::from_rgba_unmultiplied([480, 180], source.as_raw());
        let expected_color = crate::live_preview::backdrop::sample(&expected)
            .unwrap_or(egui::Color32::GRAY);
        let request = Request {
            id: "fixture".into(),
            directory: directory.path().to_str().unwrap().into(),
            stamp: None,
        };
        let Decoded::Image { pixels, color, stamp, .. } = decode(&request) else {
            panic!("missing preview");
        };
        assert_eq!(pixels, expected);
        assert_eq!(color, expected_color);
        assert!(matches!(decode(&Request { stamp, ..request }), Decoded::Unchanged));
    }

    #[test]
    fn gallery_decodes_large_transparent_covers_and_rejects_oversized_images() {
        let root = tempfile::tempdir().unwrap();
        let file = root.path().join("preview.png");
        let image = image::RgbaImage::from_fn(960, 360, |x, y| {
            image::Rgba([x as u8, y as u8, 80, (x + y) as u8])
        });
        image.save(&file).unwrap();
        assert_eq!(load_preview(&file).unwrap(), image::imageops::thumbnail(&image, 480, 180));
        image::RgbaImage::new(8193, 1).save(&file).unwrap();
        assert!(load_preview(&file).is_none());
    }

    #[test]
    fn rapid_scroll_cancels_stale_jobs_and_never_uploads_late_pixels() {
        let ctx = egui::Context::default();
        let fixture = Fixture::new();
        let packs: Vec<_> = (0..3).map(|n| fixture.pack(&n.to_string(), &n.to_string())).collect();
        let (jobs, requests) = mpsc::sync_channel(1);
        let (reply, results) = mpsc::channel();
        let wanted = Arc::new(AtomicUsize::new(0));
        let mut cache = Cache {
            loader: Some(Loader { jobs, results, pending: Vec::new(), wanted: wanted.clone() }),
            ..Default::default()
        };
        cache.prepare_visible(&ctx, packs.iter());
        let (generation, batch) = requests.try_recv().unwrap();
        cache.prepare_visible(&ctx, packs[..2].iter());
        let decoded = decode_batch(batch, &wanted);
        assert_eq!(decoded.len(), 2);
        reply.send((generation, decoded)).unwrap();

        // The viewport changed again after decoding, before the UI consumed it.
        let textures = ctx.tex_manager();
        let _ = textures.write().take_delta();
        cache.prepare_visible(&ctx, packs[1..].iter());
        let uploads = textures.write().take_delta().set;
        assert_eq!(uploads.len(), 1);
        assert!(cache.get("0").is_none());
        assert_eq!(uploads[0].0, cache.get("1").unwrap().image.id());
        let (_, retried) = requests.try_recv().unwrap();
        assert_eq!(retried.len(), 1);
        assert_eq!(retried[0].id, "2");
        cache.refresh(&packs);
        assert!(decode_batch(retried, &wanted).is_empty());
    }

    #[test]
    fn short_hides_keep_the_grid_and_long_hides_release_all_but_the_playing_cover() {
        let ctx = egui::Context::default();
        let fixture = Fixture::new();
        let packs: Vec<_> = (0..17).map(|n| fixture.pack(&n.to_string(), &n.to_string())).collect();
        let mut cache = Cache::default();
        settle(&mut cache, &ctx, &packs);
        let playing = cache.get("7").unwrap().image.id();
        let hidden = |cache: &mut Cache, time| {
            ctx.run(egui::RawInput { time: Some(time), ..Default::default() }, |ctx| {
                cache.hide_grid(ctx, "7", false);
            }).textures_delta.free
        };
        assert!(hidden(&mut cache, 1.).is_empty());
        assert!(hidden(&mut cache, 6.).is_empty());
        cache.show_grid();
        assert!(hidden(&mut cache, 7.).is_empty());
        assert_eq!(cache.entries.len(), 17);
        assert!(cache.loader.is_some());
        let released = hidden(&mut cache, 14.);
        assert_eq!(released.len(), 16);
        assert!(!released.contains(&playing));
        assert_eq!(cache.entries.len(), 1);
        assert!(cache.loader.is_none());
        cache.show_grid();
        settle(&mut cache, &ctx, &packs);
        assert_eq!(cache.entries.len(), 17);
        assert_eq!(cache.get("7").unwrap().image.id(), playing);
    }

    #[test]
    fn hidden_grid_keeps_an_in_flight_palette_lookup_and_drops_unread_results() {
        let fixture = Fixture::new();
        let current = fixture.pack("playing", "playing");
        let ctx = egui::Context::default();
        let mut cache = Cache::default();
        let _ = ctx.run(egui::RawInput { time: Some(1.), ..Default::default() }, |ctx| {
            cache.hide_grid(ctx, "playing", false);
        });
        let _ = ctx.run(egui::RawInput { time: Some(10.), ..Default::default() }, |ctx| {
            cache.prepare_visible(ctx, std::iter::once(&current));
            assert!(cache.hide_grid(ctx, "playing", true));
            assert!(cache.loader.is_some());
        });
        settle(&mut cache, &ctx, std::slice::from_ref(&current));
        let _ = ctx.run(egui::RawInput { time: Some(11.), ..Default::default() }, |ctx| {
            cache.prepare_visible(ctx, std::iter::once(&fixture.pack("stale", "stale")));
            let cancelled = cache.loader.as_ref().unwrap().wanted.clone();
            assert!(cache.hide_grid(ctx, "playing", false));
            assert_eq!(cancelled.load(Ordering::Relaxed), 0);
            assert!(cache.loader.is_none());
            assert!(cache.get("playing").is_some());
            assert!(cache.get("stale").is_none());
        });
    }

    #[test]
    fn only_visible_covers_load_and_scrolling_releases_old_textures() {
        let ctx = egui::Context::default();
        let fixture = Fixture::new();
        let packs = (0..CACHE_LIMIT + 12)
            .map(|n| fixture.pack(&n.to_string(), &n.to_string()))
            .collect::<Vec<_>>();
        let mut cache = Cache::default();
        cache.refresh(&packs);
        settle(&mut cache, &ctx, &packs[..2]);
        assert!(cache.get("0").is_some());
        assert!(cache.get("1").is_some());
        assert!(cache.get("2").is_none());
        let first = cache.get("0").unwrap();
        let first_id = first.image.id();
        for visible in packs[2..].chunks(3) {
            settle(&mut cache, &ctx, visible);
        }
        assert!(cache.get("0").is_none());
        assert!(cache.get(&(CACHE_LIMIT + 11).to_string()).is_some());
        let textures = ctx.tex_manager();
        assert!(textures.read().meta(first_id).is_none());
        let old_count = textures.read().num_allocated();
        cache.refresh(&[]);
        assert_eq!(old_count - textures.read().num_allocated(), CACHE_LIMIT);
        let frame = ctx.run(egui::RawInput::default(), |_| {});
        assert_eq!(frame.textures_delta.free.len(), CACHE_LIMIT);
        settle(&mut cache, &ctx, &packs[..1]);
        assert!(cache.get("0").is_some()); // No process-global stamp can suppress a reload.
    }

    #[test]
    fn refresh_reuses_current_files_and_evicts_replaced_missing_and_stale_results() {
        let ctx = egui::Context::default();
        let fixture = Fixture::new();
        let pack = fixture.pack("wallpaper", "original");
        let mut cache = Cache::default();
        cache.refresh(std::slice::from_ref(&pack));
        settle(&mut cache, &ctx, std::slice::from_ref(&pack));
        let old = cache.get("wallpaper").unwrap().image.id();
        cache.refresh(std::slice::from_ref(&pack));
        settle(&mut cache, &ctx, std::slice::from_ref(&pack));
        assert_eq!(cache.get("wallpaper").unwrap().image.id(), old);

        let preview = fixture.0.join("original/preview.png");
        let modified = fs::metadata(&preview).unwrap().modified().unwrap();
        fs::OpenOptions::new()
            .write(true)
            .open(&preview)
            .unwrap()
            .set_times(fs::FileTimes::new().set_modified(modified + Duration::from_secs(10)))
            .unwrap();
        cache.refresh(std::slice::from_ref(&pack));
        settle(&mut cache, &ctx, std::slice::from_ref(&pack));
        let new = cache.get("wallpaper").unwrap().image.id();
        assert_ne!(old, new);
        assert!(ctx.tex_manager().read().meta(old).is_none());

        fs::remove_file(preview).unwrap();
        cache.refresh(std::slice::from_ref(&pack));
        settle(&mut cache, &ctx, std::slice::from_ref(&pack));
        assert!(cache.get("wallpaper").is_none());
        assert!(ctx.tex_manager().read().meta(new).is_none());

        let alternate = fixture.pack("wallpaper", "alternate");
        cache.refresh(std::slice::from_ref(&alternate));
        cache.prepare_visible(&ctx, std::iter::once(&alternate));
        let latest = fixture.pack("wallpaper", "latest");
        cache.refresh(std::slice::from_ref(&latest));
        settle(&mut cache, &ctx, &[]);
        assert!(cache.get("wallpaper").is_none());
        settle(&mut cache, &ctx, std::slice::from_ref(&latest));
        let last = cache.get("wallpaper").unwrap().image.id();
        cache.refresh(&[alternate]);
        assert!(cache.get("wallpaper").is_none());
        assert!(ctx.tex_manager().read().meta(last).is_none());
    }
}
