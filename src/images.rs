//! egui loaders for `https://` thumbnails: download + off-thread decoding (on the backend
//! runtime, so the UI thread never stalls decoding JPEG/PNG/WebP), and GPU textures kept
//! under a memory budget with O(1) per-frame maintenance.
//!
//! Reusing the backend's reqwest client avoids a second HTTP/TLS stack in the binary.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use egui::load::{
    Bytes, BytesLoadResult, BytesLoader, BytesPoll, ImageLoadResult, ImageLoader, ImagePoll,
    LoadError, SizeHint, SizedTexture, TextureLoadResult, TextureLoader, TexturePoll,
};
use egui::{ColorImage, TextureHandle, TextureOptions, Vec2};

use crate::backend::Backend;

/// A failed download is tried again when it's next needed after this long.
const RETRY_AFTER: Duration = Duration::from_secs(30);
/// Thumbnails up to this size are also kept on disk, so the next launch shows them at
/// once (the account picture, playlist covers, the home feed).
const DISK_MAX_FILE: usize = 256 * 1024;
/// The disk cache is trimmed to this, oldest first, at launch.
const DISK_BUDGET: u64 = 64 * 1024 * 1024;
/// A page full of covers doesn't ask for them all at once.
const MAX_DOWNLOADS: usize = 12;
/// Concurrent off-thread image decodes.
const MAX_DECODES: usize = 4;
/// Downloaded pictures not made into textures yet, kept in memory.
const BYTES_BUDGET: usize = 32 * 1024 * 1024;
/// Decoded bitmaps waiting to be uploaded as GPU textures.
const DECODED_BUDGET: usize = 48 * 1024 * 1024;

enum Entry {
    Pending,
    Ready(Arc<[u8]>, Option<String>),
    Failed(String, Instant),
}

enum DecodedEntry {
    Pending,
    Ready(Arc<ColorImage>),
    Failed(String, Instant),
}

fn is_http(uri: &str) -> bool {
    uri.starts_with("https://") || uri.starts_with("http://")
}

/// A downloaded song's cover, read from its file: this and the song's id.
pub const FILE_COVER: &str = "song-cover://";

/// Off-thread image loader for `https://`, `http://`, and `song-cover://` URIs.
/// Downloads, reads the disk cache, and decodes JPEG/PNG/WebP on background threads so
/// `egui` never blocks the UI thread decoding thumbnails.
pub struct AsyncImages {
    backend: Backend,
    cache: Arc<Mutex<HashMap<String, DecodedEntry>>>,
    dir: std::path::PathBuf,
    turns: Arc<tokio::sync::Semaphore>,
    decode_turns: Arc<tokio::sync::Semaphore>,
}

impl AsyncImages {
    pub fn new(backend: Backend) -> Self {
        let dir = backend.data_dir().join("thumbs");
        let _ = std::fs::create_dir_all(&dir);
        trim(&dir);
        Self {
            backend,
            cache: Default::default(),
            dir,
            turns: Arc::new(tokio::sync::Semaphore::new(MAX_DOWNLOADS)),
            decode_turns: Arc::new(tokio::sync::Semaphore::new(MAX_DECODES)),
        }
    }
}

fn image_bytes(img: &ColorImage) -> usize {
    img.pixels.len() * std::mem::size_of::<egui::Color32>()
}

fn store_decoded(cache: &Mutex<HashMap<String, DecodedEntry>>, uri: &str, entry: DecodedEntry) {
    let mut cache = cache.lock().unwrap();
    let Some(slot) = cache.get_mut(uri) else { return };
    *slot = entry;
    let mut total: usize = cache
        .values()
        .map(|e| if let DecodedEntry::Ready(img) = e { image_bytes(img) } else { 0 })
        .sum();
    if total <= DECODED_BUDGET {
        return;
    }
    cache.retain(|k, e| {
        let DecodedEntry::Ready(img) = e else { return true };
        if total <= DECODED_BUDGET || k == uri {
            return true;
        }
        total = total.saturating_sub(image_bytes(img));
        false
    });
}

fn decode_image(bytes: &[u8]) -> Result<ColorImage, String> {
    let img = image::load_from_memory(bytes).map_err(|e| e.to_string())?;
    let rgba = img.to_rgba8();
    let size = [rgba.width() as usize, rgba.height() as usize];
    Ok(ColorImage::from_rgba_unmultiplied(size, rgba.as_raw()))
}

impl ImageLoader for AsyncImages {
    fn id(&self) -> &str {
        egui::generate_loader_id!(AsyncImages)
    }

    fn load(&self, _ctx: &egui::Context, uri: &str, _size_hint: SizeHint) -> ImageLoadResult {
        if !is_http(uri) && !uri.starts_with(FILE_COVER) {
            return Err(LoadError::NotSupported);
        }
        let mut cache = self.cache.lock().unwrap();
        match cache.get(uri) {
            Some(DecodedEntry::Ready(img)) => return Ok(ImagePoll::Ready { image: img.clone() }),
            Some(DecodedEntry::Pending) => return Ok(ImagePoll::Pending { size: None }),
            Some(DecodedEntry::Failed(e, at)) if at.elapsed() < RETRY_AFTER => return Err(LoadError::Loading(e.clone())),
            Some(DecodedEntry::Failed(..)) | None => {}
        }
        cache.insert(uri.to_owned(), DecodedEntry::Pending);
        drop(cache);

        let (http, cache, uri, backend) =
            (self.backend.http(), self.cache.clone(), uri.to_owned(), self.backend.clone());
        let turns = self.turns.clone();
        let decode_turns = self.decode_turns.clone();
        let file = disk_path(&self.dir, &uri);
        self.backend.spawn(async move {
            // 1. Acquire raw bytes (embedded file cover, disk cache, or network).
            let raw: Result<Vec<u8>, String> = if let Some(id) = uri.strip_prefix(FILE_COVER).map(str::to_owned) {
                match tokio::task::spawn_blocking(move || crate::downloads::cover(&id)).await {
                    Ok(Some(bytes)) => Ok(bytes),
                    _ => Err("no cover in the file".into()),
                }
            } else {
                let file_read = file.clone();
                let disk = tokio::task::spawn_blocking(move || {
                    let bytes = std::fs::read(&file_read).ok()?;
                    // Touch mtime so LRU trimming keeps active covers.
                    let _ = std::fs::File::options()
                        .write(true)
                        .open(&file_read)
                        .and_then(|f| f.set_modified(std::time::SystemTime::now()));
                    Some(bytes)
                })
                .await
                .ok()
                .flatten();
                if let Some(bytes) = disk {
                    Ok(bytes)
                } else {
                    let fetched: Result<_, reqwest::Error> = async {
                        let _turn = turns.acquire().await;
                        let resp = http.get(&uri).send().await?.error_for_status()?;
                        resp.bytes().await
                    }
                    .await;
                    match fetched {
                        Ok(bytes) => {
                            let vec = bytes.to_vec();
                            if vec.len() <= DISK_MAX_FILE {
                                let to_write = vec.clone();
                                let _ = tokio::task::spawn_blocking(move || {
                                    let _ = std::fs::write(&file, &to_write);
                                })
                                .await;
                            }
                            Ok(vec)
                        }
                        Err(e) => Err(e.to_string()),
                    }
                }
            };

            // 2. Decode off the UI thread under a concurrency cap.
            let entry = match raw {
                Ok(bytes) => {
                    let _dec = decode_turns.acquire().await;
                    match tokio::task::spawn_blocking(move || decode_image(&bytes)).await {
                        Ok(Ok(img)) => DecodedEntry::Ready(Arc::new(img)),
                        Ok(Err(e)) => DecodedEntry::Failed(e, Instant::now()),
                        Err(e) => DecodedEntry::Failed(e.to_string(), Instant::now()),
                    }
                }
                Err(e) => DecodedEntry::Failed(e, Instant::now()),
            };
            store_decoded(&cache, &uri, entry);
            backend.wake();
        });
        Ok(ImagePoll::Pending { size: None })
    }

    fn forget(&self, uri: &str) {
        self.cache.lock().unwrap().remove(uri);
    }

    fn forget_all(&self) {
        self.cache.lock().unwrap().clear();
    }

    fn byte_size(&self) -> usize {
        self.cache
            .lock()
            .unwrap()
            .values()
            .map(|e| match e {
                DecodedEntry::Ready(img) => image_bytes(img),
                _ => 0,
            })
            .sum()
    }

    fn has_pending(&self) -> bool {
        self.cache.lock().unwrap().values().any(|e| matches!(e, DecodedEntry::Pending))
    }
}

pub struct HttpImages {
    backend: Backend,
    cache: Arc<Mutex<HashMap<String, Entry>>>,
    dir: std::path::PathBuf,
    /// Downloads wait for one of these.
    turns: Arc<tokio::sync::Semaphore>,
}

impl HttpImages {
    pub fn new(backend: Backend) -> Self {
        let dir = backend.data_dir().join("thumbs");
        let _ = std::fs::create_dir_all(&dir);
        trim(&dir);
        Self { backend, cache: Default::default(), dir, turns: Arc::new(tokio::sync::Semaphore::new(MAX_DOWNLOADS)) }
    }
}

/// A download's outcome, unless `uri` was forgotten while in flight. Pictures that never
/// become a texture (one that can't be decoded) would otherwise stay: past the budget,
/// others go. One still wanted just comes again, mostly from the disk.
fn store(cache: &Mutex<HashMap<String, Entry>>, uri: &str, entry: Entry) {
    let mut cache = cache.lock().unwrap();
    let Some(slot) = cache.get_mut(uri) else { return };
    *slot = entry;
    let mut total: usize = cache.values().map(|e| if let Entry::Ready(b, _) = e { b.len() } else { 0 }).sum();
    if total <= BYTES_BUDGET {
        return;
    }
    cache.retain(|k, e| {
        let Entry::Ready(b, _) = e else { return true };
        if total <= BYTES_BUDGET || k == uri {
            return true;
        }
        total -= b.len();
        false
    });
}

/// Where `uri` is kept on disk. Thumbnail URLs change when the picture does.
fn disk_path(dir: &std::path::Path, uri: &str) -> std::path::PathBuf {
    use std::hash::{Hash, Hasher};
    let mut h = std::collections::hash_map::DefaultHasher::new();
    uri.hash(&mut h);
    dir.join(format!("{:016x}", h.finish()))
}

/// Keep the disk cache under its budget, dropping the least recently used files.
fn trim(dir: &std::path::Path) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let mut files: Vec<_> = rd
        .flatten()
        .filter_map(|f| {
            let m = f.metadata().ok()?;
            Some((m.modified().ok()?, m.len(), f.path()))
        })
        .collect();
    let mut total: u64 = files.iter().map(|f| f.1).sum();
    files.sort();
    for (_, len, path) in files {
        if total <= DISK_BUDGET {
            break;
        }
        if std::fs::remove_file(path).is_ok() {
            total -= len;
        }
    }
}

impl BytesLoader for HttpImages {
    fn id(&self) -> &str {
        egui::generate_loader_id!(HttpImages)
    }

    fn load(&self, _ctx: &egui::Context, uri: &str) -> BytesLoadResult {
        if !is_http(uri) && !uri.starts_with(FILE_COVER) {
            return Err(LoadError::NotSupported);
        }
        let mut cache = self.cache.lock().unwrap();
        match cache.get(uri) {
            Some(Entry::Ready(bytes, mime)) => {
                return Ok(BytesPoll::Ready {
                    size: None,
                    bytes: Bytes::Shared(bytes.clone()),
                    mime: mime.clone(),
                });
            }
            Some(Entry::Pending) => return Ok(BytesPoll::Pending { size: None }),
            Some(Entry::Failed(e, at)) if at.elapsed() < RETRY_AFTER => return Err(LoadError::Loading(e.clone())),
            Some(Entry::Failed(..)) | None => {}
        }
        cache.insert(uri.to_owned(), Entry::Pending);
        drop(cache);

        let (http, cache, uri, backend) =
            (self.backend.http(), self.cache.clone(), uri.to_owned(), self.backend.clone());
        let turns = self.turns.clone();
        let file = disk_path(&self.dir, &uri);
        self.backend.spawn(async move {
            // From the song's file, which is kept anyway: not copied to the disk cache.
            if let Some(id) = uri.strip_prefix(FILE_COVER).map(str::to_owned) {
                let entry = match tokio::task::spawn_blocking(move || crate::downloads::cover(&id)).await {
                    Ok(Some(bytes)) => Entry::Ready(Arc::from(bytes), None),
                    _ => Entry::Failed("no cover in the file".into(), Instant::now()),
                };
                store(&cache, &uri, entry);
                backend.wake();
                return;
            }
            if let Ok(bytes) = std::fs::read(&file) {
                // Touch it, so trimming drops pictures that aren't used any more.
                let _ = std::fs::File::options().write(true).open(&file).and_then(|f| f.set_modified(std::time::SystemTime::now()));
                store(&cache, &uri, Entry::Ready(Arc::from(bytes), None));
                backend.wake();
                return;
            }
            let res = async {
                let _turn = turns.acquire().await;
                let resp = http.get(&uri).send().await?.error_for_status()?;
                let mime = resp
                    .headers()
                    .get(reqwest::header::CONTENT_TYPE)
                    .and_then(|v| v.to_str().ok())
                    .map(str::to_owned);
                Ok::<_, reqwest::Error>((resp.bytes().await?, mime))
            }
            .await;
            let entry = match res {
                Ok((bytes, mime)) => {
                    if bytes.len() <= DISK_MAX_FILE {
                        let _ = std::fs::write(&file, &bytes);
                    }
                    Entry::Ready(Arc::from(&bytes[..]), mime)
                }
                Err(e) => Entry::Failed(e.to_string(), Instant::now()),
            };
            store(&cache, &uri, entry);
            backend.wake();
        });
        Ok(BytesPoll::Pending { size: None })
    }

    fn forget(&self, uri: &str) {
        self.cache.lock().unwrap().remove(uri);
    }

    fn forget_all(&self) {
        self.cache.lock().unwrap().clear();
    }

    fn byte_size(&self) -> usize {
        self.cache
            .lock()
            .unwrap()
            .values()
            .map(|e| match e {
                Entry::Ready(b, _) => b.len(),
                _ => 0,
            })
            .sum()
    }

    fn has_pending(&self) -> bool {
        self.cache.lock().unwrap().values().any(|e| matches!(e, Entry::Pending))
    }
}

/// GPU memory the thumbnails may keep before the least recently drawn are dropped.
/// Sized to keep Home, History, Charts, Library, and Explore hot across instant switches.
const TEXTURE_BUDGET: usize = 160 * 1024 * 1024;
/// A big picture (now playing's cover, a banner: 3.5 MB at 960 px) not drawn for this
/// long is dropped even under the budget: one per song played would otherwise pile up
/// until it. It comes back from the disk cache when it's next shown.
const BIG: usize = 1024 * 1024;
const BIG_UNUSED: Duration = Duration::from_secs(30);
/// Cap new GPU texture uploads per frame so a burst of newly decoded covers spreads
/// smoothly across adjacent frames instead of stalling a single frame.
const MAX_UPLOADS_PER_FRAME: usize = 8;

struct Texture {
    handle: TextureHandle,
    options: TextureOptions,
    size: Vec2,
    bytes: usize,
    last_used: u64,
    /// When it was last drawn (only tracked for `bytes >= BIG`).
    drawn: Instant,
}

struct TextureState {
    pass: u64,
    uploads_this_pass: usize,
    total_bytes: usize,
    big_count: usize,
    last_big_sweep: Instant,
    cache: HashMap<String, Texture>,
}

impl Default for TextureState {
    fn default() -> Self {
        Self {
            pass: 0,
            uploads_this_pass: 0,
            total_bytes: 0,
            big_count: 0,
            last_big_sweep: Instant::now(),
            cache: HashMap::new(),
        }
    }
}

/// Texture loader for `https://` images (and bundled previews). Unlike egui's default one it drops the
/// downloaded and decoded copies once the texture exists (only the GPU copy is
/// needed), paces burst uploads across frames, and keeps textures under [`TEXTURE_BUDGET`]
/// with O(1) steady-state per-frame maintenance.
#[derive(Default)]
pub struct Textures {
    state: Mutex<TextureState>,
}

impl TextureLoader for Textures {
    fn id(&self) -> &str {
        egui::generate_loader_id!(Textures)
    }

    fn load(&self, ctx: &egui::Context, uri: &str, options: TextureOptions, size_hint: SizeHint) -> TextureLoadResult {
        // Also the bundled theme covers and icon previews: egui's own loader would keep
        // each one decoded, as well as its texture, until the app closes.
        if !is_http(uri) && !uri.starts_with(FILE_COVER) && !uri.starts_with("bytes://theme-cover/") && !uri.starts_with("bytes://app-icon/") {
            return Err(LoadError::NotSupported);
        }
        {
            let mut state = self.state.lock().unwrap();
            let pass = state.pass;
            if let Some(t) = state.cache.get_mut(uri).filter(|t| t.options == options) {
                t.last_used = pass;
                if t.bytes >= BIG {
                    t.drawn = Instant::now();
                }
                return Ok(TexturePoll::Ready { texture: SizedTexture::new(t.handle.id(), t.size) });
            }
            if state.uploads_this_pass >= MAX_UPLOADS_PER_FRAME {
                ctx.request_repaint();
                return Ok(TexturePoll::Pending { size: None });
            }
        }
        match ctx.try_load_image(uri, size_hint)? {
            ImagePoll::Pending { size } => Ok(TexturePoll::Pending { size }),
            ImagePoll::Ready { image } => {
                let size = image.source_size;
                let handle = ctx.load_texture(uri, image, options);
                let bytes = handle.byte_size();
                let texture = SizedTexture::new(handle.id(), size);
                let loaders = ctx.loaders();
                for l in loaders.bytes.lock().iter() {
                    l.forget(uri);
                }
                for l in loaders.image.lock().iter() {
                    l.forget(uri);
                }
                let mut state = self.state.lock().unwrap();
                let last_used = state.pass;
                state.uploads_this_pass += 1;
                let now = if bytes >= BIG { Instant::now() } else { state.last_big_sweep };
                if let Some(old) = state.cache.insert(uri.to_owned(), Texture { handle, options, size, bytes, last_used, drawn: now }) {
                    state.total_bytes = state.total_bytes.saturating_sub(old.bytes);
                    if old.bytes >= BIG {
                        state.big_count = state.big_count.saturating_sub(1);
                    }
                }
                state.total_bytes += bytes;
                if bytes >= BIG {
                    state.big_count += 1;
                }
                Ok(TexturePoll::Ready { texture })
            }
        }
    }

    fn forget(&self, uri: &str) {
        let mut state = self.state.lock().unwrap();
        if let Some(old) = state.cache.remove(uri) {
            state.total_bytes = state.total_bytes.saturating_sub(old.bytes);
            if old.bytes >= BIG {
                state.big_count = state.big_count.saturating_sub(1);
            }
        }
    }

    fn forget_all(&self) {
        let mut state = self.state.lock().unwrap();
        state.cache.clear();
        state.total_bytes = 0;
        state.big_count = 0;
    }

    fn end_pass(&self, pass_index: u64) {
        let mut state = self.state.lock().unwrap();
        state.pass = pass_index;
        state.uploads_this_pass = 0;
        if state.big_count > 0 && state.last_big_sweep.elapsed() >= Duration::from_secs(1) {
            let now = Instant::now();
            state.last_big_sweep = now;
            let mut removed_bytes = 0usize;
            let mut removed_big = 0usize;
            state.cache.retain(|_, t| {
                let drop = t.bytes >= BIG && now.saturating_duration_since(t.drawn) >= BIG_UNUSED;
                if drop {
                    removed_bytes += t.bytes;
                    removed_big += 1;
                }
                !drop
            });
            state.total_bytes = state.total_bytes.saturating_sub(removed_bytes);
            state.big_count = state.big_count.saturating_sub(removed_big);
        }
        if state.total_bytes <= TEXTURE_BUDGET {
            return;
        }
        // Oldest first; anything drawn in the last couple of frames stays.
        let mut old: Vec<(u64, String)> = state
            .cache
            .iter()
            .filter(|(_, t)| t.last_used + 2 < pass_index)
            .map(|(k, t)| (t.last_used, k.clone()))
            .collect();
        old.sort_unstable();
        for (_, uri) in old {
            if state.total_bytes <= TEXTURE_BUDGET * 3 / 4 {
                break;
            }
            if let Some(t) = state.cache.remove(&uri) {
                state.total_bytes = state.total_bytes.saturating_sub(t.bytes);
                if t.bytes >= BIG {
                    state.big_count = state.big_count.saturating_sub(1);
                }
            }
        }
    }

    fn byte_size(&self) -> usize {
        self.state.lock().unwrap().total_bytes
    }
}
