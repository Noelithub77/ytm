//! Repeatable UI frame, page-switch, SWR caching, and thumbnail-decode benchmarks.
//! Run with release optimizations:
//!   cargo test --profile local -- --ignored ui_bench --nocapture

use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use crossbeam_channel::unbounded;
use egui::{Event, Key, Modifiers, Pos2, RawInput, Rect, pos2, vec2};

use super::{App, Channels, HomeCache, HomeState, LibTab, Page, page_store, pages, shell};
use crate::audio::AudioHandle;
use crate::backend::{Backend, Resp};
use crate::theme;

struct Stats {
    p50_us: f64,
    p95_us: f64,
    p99_us: f64,
    max_us: f64,
}

fn stats(samples: &[Duration]) -> Stats {
    let mut v: Vec<f64> = samples.iter().map(|d| d.as_secs_f64() * 1_000_000.0).collect();
    v.sort_by(f64::total_cmp);
    let at = |q: f64| {
        if v.is_empty() {
            return 0.0;
        }
        let idx = ((v.len() as f64 * q) as usize).min(v.len() - 1);
        v[idx]
    };
    Stats { p50_us: at(0.50), p95_us: at(0.95), p99_us: at(0.99), max_us: at(1.0) }
}

struct Harness {
    ctx: egui::Context,
    app: App,
    reqs: Arc<Mutex<Vec<String>>>,
    resp_tx: crossbeam_channel::Sender<Resp>,
    time: f64,
    screen: Rect,
    _dir: TempDir,
}

struct TempDir(PathBuf);
impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn real_data_dir() -> Option<PathBuf> {
    let home = std::env::var_os("HOME")?;
    let p = PathBuf::from(home).join(".local/share/ytm-rs");
    p.exists().then_some(p)
}

fn copy_cached_data(dst: &Path, copy_thumbs: bool) {
    let Some(src) = real_data_dir() else { return };
    for rel in ["home.json", "pages/history.json", "pages/top_charts.json"] {
        let from = src.join(rel);
        let to = dst.join(rel);
        if from.exists() {
            if let Some(p) = to.parent() {
                let _ = std::fs::create_dir_all(p);
            }
            let _ = std::fs::copy(&from, &to);
        }
    }
    if copy_thumbs {
        let from_thumbs = src.join("thumbs");
        let to_thumbs = dst.join("thumbs");
        if from_thumbs.exists() {
            // Symlink thumbs read-only? HttpImages touches mtime, so copy up to 400 thumbs.
            let _ = std::fs::create_dir_all(&to_thumbs);
            if let Ok(rd) = std::fs::read_dir(&from_thumbs) {
                for entry in rd.flatten() {
                    let p = entry.path();
                    if p.is_file() {
                        let _ = std::fs::copy(&p, to_thumbs.join(entry.file_name()));
                    }
                }
            }
        }
    }
}

impl Harness {
    fn new(copy_thumbs: bool) -> Self {
        let dir = std::env::temp_dir().join(format!("ytm-bench-{}-{}", std::process::id(), Instant::now().elapsed().as_nanos()));
        let _ = std::fs::create_dir_all(&dir);
        copy_cached_data(&dir, copy_thumbs);

        let ctx = egui::Context::default();
        let (resp_tx, resp_rx) = unbounded();
        let (_audio_tx, audio_rx) = unbounded();
        let (_media_tx, media_rx) = unbounded();
        let reqs = Arc::new(Mutex::new(Vec::new()));
        let backend = Backend::with_recorder(dir.clone(), resp_tx.clone(), AudioHandle::dummy(), Arc::new(|| {}), reqs.clone()).unwrap();

        egui_extras::install_image_loaders(&ctx);
        ctx.add_image_loader(Arc::new(crate::images::AsyncImages::new(backend.clone())));
        ctx.add_bytes_loader(Arc::new(crate::images::HttpImages::new(backend.clone())));
        ctx.add_texture_loader(Arc::new(crate::images::Textures::default()));

        let mut app = App::new(backend, AudioHandle::dummy(), Channels { resp_rx, audio_rx, media_rx }, None, None, None, None);
        // Simulate signed-in state with cached Home, History, Charts loaded as in real app.
        app.logged_in = true;
        if let Some(c) = std::fs::read(dir.join("home.json")).ok().and_then(|b| serde_json::from_slice::<HomeCache>(&b).ok()) {
            app.home = Some(HomeState { chips: c.chips, shelves: c.shelves, continuation: None, loading_more: None, picks_loading: false, picks_expanded: false });
            app.home_loading = false;
        }
        if let Some(h) = page_store::load(&dir, page_store::HISTORY) {
            app.history = Some(h);
        }
        if let Some(c) = page_store::load(&dir, page_store::CHARTS) {
            app.charts = Some(c);
        }
        // Populate Library as disk cache (`library.json`) does so sidebar isn't spinning.
        app.library = Some(crate::backend::Library {
            playlists: app.home.as_ref().and_then(|hm| hm.shelves.first()).map(|s| match &s.kind {
                crate::model::ShelfKind::Cards(c) => c.clone(),
                _ => vec![],
            }).unwrap_or_default(),
            albums: vec![],
            podcasts: vec![],
            artists: vec![],
            playlists_failed: false,
            albums_failed: false,
            artists_failed: false,
        });
        // Apply chrome once (as App::ui does on first frame).
        let look = app.look();
        theme::apply_chrome(&ctx, look, app.lyric_prefs.style(look));
        app.chrome_applied = Some(format!("{}|", look.id));
        reqs.lock().unwrap().clear();

        Self { ctx, app, reqs, resp_tx, time: 0.0, screen: Rect::from_min_size(Pos2::ZERO, vec2(1920.0, 1080.0)), _dir: TempDir(dir) }
    }

    fn step(&mut self, dt: f64, events: Vec<Event>) -> FrameSample {
        self.time += dt;
        let now = self.time;
        let raw = RawInput { screen_rect: Some(self.screen), time: Some(now), predicted_dt: dt as f32, focused: true, events, ..Default::default() };

        let t0 = Instant::now();
        // Run the same logic + UI path as App::logic + App::ui (minus OS/window/audio side effects).
        theme::set_anim_speed(&self.ctx, self.app.anim_speed);
        self.app.pump(&self.ctx, now);
        for a in std::mem::take(&mut self.app.actions) {
            self.app.apply(a);
        }
        if self.app.page_changed < 0.0 {
            self.app.page_changed = now;
        }

        let mut out = self.ctx.run_ui(raw, |ui| {
            let ctx = ui.ctx().clone();
            self.app.shortcuts(&ctx);
            let look = self.app.look();
            let app_style = &look.app;
            let accent = self.app.accent_color();
            ctx.data_mut(|d| d.insert_temp(egui::Id::unique("accent"), accent));
            self.app.publish_dials(&ctx);
            egui::Panel::bottom("player").resizable(false).exact_size(self.app.bar_height()).show_separator_line(false).show(ui, |ui| {
                shell::player_bar(&mut self.app, ui, now);
            });
            let full_side = shell::sidebar_w(&self.app, &ctx);
            let collapse = shell::sidebar_collapse(&self.app, &ctx);
            let side_w = full_side - (full_side - shell::rail_w(&self.app)) * collapse;
            egui::Panel::left("nav").resizable(false).exact_size(side_w).show_separator_line(false).show(ui, |ui| {
                shell::sidebar(&mut self.app, ui);
            });
            let _ = app_style;
            egui::CentralPanel::default().show(ui, |ui| {
                shell::top_bar(&mut self.app, ui);
                ui.add_space(6.0);
                pages::page(&mut self.app, ui, now);
            });
        });
        let ui_dur = t0.elapsed();
        out.textures_delta.clear();

        let t1 = Instant::now();
        let primitives = self.ctx.tessellate(out.shapes, out.pixels_per_point);
        let tess_dur = t1.elapsed();
        let total_dur = ui_dur + tess_dur;

        let mut tris = 0usize;
        for p in &primitives {
            if let egui::epaint::Primitive::Mesh(m) = &p.primitive {
                tris += m.indices.len() / 3;
            }
        }
        let repaint_delay = out.viewport_output.get(&egui::ViewportId::ROOT).map_or(Duration::MAX, |v| v.repaint_delay);
        let animating = repaint_delay == Duration::ZERO;
        // Detect page opacity from pages::page's calculation.
        let page_t = if theme::anim_off() || self.app.page_changed == 0.0 {
            1.0
        } else {
            theme::ease_out(((now - self.app.page_changed) / theme::secs(0.11)) as f32)
        };
        let page_opacity = 0.70 + 0.30 * page_t;

        FrameSample { ui_dur, tess_dur, total_dur, tris, shapes: primitives.len(), animating, page_opacity }
    }

    fn key(&mut self, key: Key) -> FrameSample {
        self.key_mods(key, Modifiers::NONE)
    }

    fn key_mods(&mut self, key: Key, modifiers: Modifiers) -> FrameSample {
        let evs = vec![
            Event::Key { key, physical_key: Some(key), pressed: true, repeat: false, modifiers },
            Event::Key { key, physical_key: Some(key), pressed: false, repeat: false, modifiers },
        ];
        self.step(1.0 / 60.0, evs)
    }

    fn settle(&mut self, max_frames: usize) -> (usize, Vec<FrameSample>) {
        let mut samples = Vec::new();
        for i in 0..max_frames {
            let s = self.step(1.0 / 60.0, vec![]);
            let done = !s.animating;
            samples.push(s);
            if done && i > 0 {
                return (i, samples);
            }
        }
        (max_frames, samples)
    }

    fn drain_reqs(&self) -> Vec<String> {
        std::mem::take(&mut *self.reqs.lock().unwrap())
    }
}

struct FrameSample {
    ui_dur: Duration,
    tess_dur: Duration,
    total_dur: Duration,
    tris: usize,
    shapes: usize,
    animating: bool,
    page_opacity: f32,
}

#[test]
#[ignore = "UI frame benchmark: run with `cargo test --profile local -- --ignored ui_bench --nocapture`"]
fn ui_bench() {
    println!("\n==================== YTM UI BENCHMARK ====================");

    // 1. Cold thumbnail decode storm on Home & Charts (real cached thumbs).
    {
        // Warm font atlas on a dummy frame before timing cold thumbnail decoding, so
        // frame-0 font TTF rasterization doesn't hide thumbnail decode spikes.
        let mut h = Harness::new(true);
        let warm0 = h.step(1.0 / 60.0, vec![]);
        println!("startup_font_atlas_f0    | total={:7.1}us ({:.2}ms)", warm0.total_dur.as_secs_f64() * 1e6, warm0.total_dur.as_secs_f64() * 1e3);
        let mut home_frames = Vec::new();
        // Give async disk reads + off-thread decodes a chance to complete across frames.
        for _ in 0..90 {
            let s = h.step(1.0 / 60.0, vec![]);
            home_frames.push(s.total_dur);
            std::thread::sleep(Duration::from_millis(2));
        }
        let st = stats(&home_frames);
        println!(
            "cold_thumb_decode_home   | p50={:7.1}us p95={:7.1}us p99={:7.1}us max={:7.1}us ({:.2}ms)",
            st.p50_us, st.p95_us, st.p99_us, st.max_us, st.max_us / 1000.0
        );

        // Switch to Charts for its cold thumbnail decode storm.
        h.key(Key::C);
        assert_eq!(h.app.page, Page::Charts, "C should navigate to Charts (wants_kb={})", h.ctx.egui_wants_keyboard_input());
        let mut chart_frames = Vec::new();
        for _ in 0..90 {
            let s = h.step(1.0 / 60.0, vec![]);
            chart_frames.push(s.total_dur);
            std::thread::sleep(Duration::from_millis(2));
        }
        let st = stats(&chart_frames);
        println!(
            "cold_thumb_decode_charts | p50={:7.1}us p95={:7.1}us p99={:7.1}us max={:7.1}us ({:.2}ms)",
            st.p50_us, st.p95_us, st.p99_us, st.max_us, st.max_us / 1000.0
        );

        // Switch to History for its cold thumbnail decode storm.
        h.key(Key::H);
        let mut hist_frames = Vec::new();
        for _ in 0..90 {
            let s = h.step(1.0 / 60.0, vec![]);
            hist_frames.push(s.total_dur);
            std::thread::sleep(Duration::from_millis(2));
        }
        let st = stats(&hist_frames);
        println!(
            "cold_thumb_decode_hist   | p50={:7.1}us p95={:7.1}us p99={:7.1}us max={:7.1}us ({:.2}ms)",
            st.p50_us, st.p95_us, st.p99_us, st.max_us, st.max_us / 1000.0
        );

        // Now warm steady-state benchmarks with real textures loaded!
        h.key(Key::Period);
        h.settle(120);
        h.drain_reqs();

        // 2. Home steady state (200 frames)
        let mut ui_d = Vec::new();
        let mut tess_d = Vec::new();
        let mut tot_d = Vec::new();
        let mut last_tris = 0;
        let mut last_shapes = 0;
        for _ in 0..200 {
            let s = h.step(1.0 / 60.0, vec![]);
            ui_d.push(s.ui_dur);
            tess_d.push(s.tess_dur);
            tot_d.push(s.total_dur);
            last_tris = s.tris;
            last_shapes = s.shapes;
        }
        let (su, st, sto) = (stats(&ui_d), stats(&tess_d), stats(&tot_d));
        println!(
            "home_steady (200f)       | ui_p50={:6.1}us tess_p50={:6.1}us total: p50={:6.1}us p95={:6.1}us p99={:6.1}us max={:6.1}us | tris={} shapes={}",
            su.p50_us, st.p50_us, sto.p50_us, sto.p95_us, sto.p99_us, sto.max_us, last_tris, last_shapes
        );

        // 3. Home hover sweep across Speed dial tiles
        let mut hover_d = Vec::new();
        for i in 0..120 {
            let x = 280.0 + (i as f32 * 13.0) % 1500.0;
            let y = 180.0 + ((i / 20) % 2) as f32 * 180.0;
            let s = h.step(1.0 / 60.0, vec![Event::PointerMoved(pos2(x, y))]);
            hover_d.push(s.total_dur);
        }
        let st = stats(&hover_d);
        println!(
            "home_hover_sweep (120f)  | p50={:6.1}us p95={:6.1}us p99={:6.1}us max={:6.1}us",
            st.p50_us, st.p95_us, st.p99_us, st.max_us
        );

        // 4. Home scroll
        let mut scroll_d = Vec::new();
        for i in 0..120 {
            let dy = if i < 60 { -40.0 } else { 40.0 };
            let s = h.step(1.0 / 60.0, vec![Event::MouseWheel { unit: egui::MouseWheelUnit::Point, delta: vec2(0.0, dy), phase: egui::TouchPhase::Move, modifiers: Modifiers::NONE, source: egui::MouseWheelSource::Wheel }]);
            scroll_d.push(s.total_dur);
        }
        let st = stats(&scroll_d);
        println!(
            "home_scroll (120f)       | p50={:6.1}us p95={:6.1}us p99={:6.1}us max={:6.1}us",
            st.p50_us, st.p95_us, st.p99_us, st.max_us
        );

        // 5. History scroll
        h.key(Key::H);
        h.settle(120);
        let mut hist_scroll = Vec::new();
        for i in 0..120 {
            let dy = if i < 60 { -40.0 } else { 40.0 };
            let s = h.step(1.0 / 60.0, vec![Event::MouseWheel { unit: egui::MouseWheelUnit::Point, delta: vec2(0.0, dy), phase: egui::TouchPhase::Move, modifiers: Modifiers::NONE, source: egui::MouseWheelSource::Wheel }]);
            hist_scroll.push(s.total_dur);
        }
        let st = stats(&hist_scroll);
        println!(
            "history_scroll (120f)    | p50={:6.1}us p95={:6.1}us p99={:6.1}us max={:6.1}us",
            st.p50_us, st.p95_us, st.p99_us, st.max_us
        );

        // 6. Charts scroll
        h.key(Key::C);
        h.settle(120);
        let mut chart_scroll = Vec::new();
        let mut chart_tris = 0;
        for i in 0..120 {
            let dy = if i < 60 { -40.0 } else { 40.0 };
            let s = h.step(1.0 / 60.0, vec![Event::MouseWheel { unit: egui::MouseWheelUnit::Point, delta: vec2(0.0, dy), phase: egui::TouchPhase::Move, modifiers: Modifiers::NONE, source: egui::MouseWheelSource::Wheel }]);
            chart_scroll.push(s.total_dur);
            chart_tris = s.tris;
        }
        let st = stats(&chart_scroll);
        println!(
            "charts_scroll (120f)     | p50={:6.1}us p95={:6.1}us p99={:6.1}us max={:6.1}us | tris={}",
            st.p50_us, st.p95_us, st.p99_us, st.max_us, chart_tris
        );

        // 7. Page switch cycle (cached revisits): . -> H -> C x 4 (12 switches)
        // First simulate fresh responses so pages are "freshly fetched"
        if let Some(home) = h.app.home.as_ref() {
            let hp = crate::ytm::HomePage { chips: home.chips.clone(), shelves: home.shelves.clone(), continuation: None };
            let _ = h.resp_tx.send(Resp::Home(hp));
        }
        if let Some(hist) = h.app.history.clone() {
            let _ = h.resp_tx.send(Resp::History(hist));
        }
        if let Some(ch) = h.app.charts.clone() {
            let _ = h.resp_tx.send(Resp::Charts(ch));
        }
        // Start on Charts so the first key (Period -> Home) is a real page switch, not a refresh.
        if h.app.page != Page::Charts {
            h.key(Key::C);
        }
        h.step(1.0 / 60.0, vec![]);
        h.settle(120);
        h.drain_reqs();

        let keys = [(Key::Period, Page::Home), (Key::H, Page::Library(LibTab::History)), (Key::C, Page::Charts)];
        let mut first_ui = Vec::new();
        let mut first_tess = Vec::new();
        let mut first_frames = Vec::new();
        let mut settle_counts = Vec::new();
        let mut min_op = 1.0f32;
        for _round in 0..4 {
            for (k, expected) in &keys {
                let f0 = h.key(*k);
                assert_eq!(&h.app.page, expected, "key {k:?} should go to {expected:?} (wants_kb={})", h.ctx.egui_wants_keyboard_input());
                let f1 = h.step(1.0 / 60.0, vec![]);
                first_ui.push(f0.ui_dur);
                first_tess.push(f0.tess_dur);
                first_frames.push(f0.total_dur.max(f1.total_dur));
                min_op = min_op.min(f0.page_opacity).min(f1.page_opacity);
                let (n, rest) = h.settle(150);
                for s in &rest {
                    min_op = min_op.min(s.page_opacity);
                }
                settle_counts.push(if f0.animating || f1.animating { n + 1 } else { 0 });
            }
        }
        let reqs_on_revisit = h.drain_reqs();
        let st = stats(&first_frames);
        let su = stats(&first_ui);
        let ste = stats(&first_tess);
        let avg_settle = settle_counts.iter().sum::<usize>() as f64 / settle_counts.len() as f64;
        let max_settle = *settle_counts.iter().max().unwrap_or(&0);
        println!(
            "page_switch_cached (12x) | ui_p50={:6.1}us tess_p50={:6.1}us first_p50={:6.1}us first_max={:6.1}us | settle_avg={:.1}f ({:.0}ms) settle_max={}f | min_opacity={:.2} | reqs_fired={}",
            su.p50_us, ste.p50_us, st.p50_us, st.max_us, avg_settle, avg_settle * 1000.0 / 60.0, max_settle, min_op, reqs_on_revisit.len()
        );
        if max_settle >= 150 {
            println!("  [diag] repaint causes after switch: {:?}", h.ctx.repaint_causes());
        }

        // 8. Background revalidation on Home while viewing Home (flash/re-animation check)
        h.key(Key::Period);
        h.settle(150);
        if let Some(home) = h.app.home.as_ref() {
            // Simulate YouTube returning a slightly reordered shelf list on background revalidate.
            let mut shelves = home.shelves.clone();
            if shelves.len() > 2 {
                shelves.swap(1, 2);
            }
            let hp = crate::ytm::HomePage { chips: home.chips.clone(), shelves, continuation: None };
            let _ = h.resp_tx.send(Resp::Home(hp));
        }
        let first = h.step(1.0 / 60.0, vec![]);
        let (reval_frames, _) = h.settle(150);
        println!(
            "bg_revalidate_home       | first={:6.1}us | settle={}f ({:.0}ms) | first_opacity={:.2}",
            first.total_dur.as_secs_f64() * 1_000_000.0,
            reval_frames,
            reval_frames as f64 * 1000.0 / 60.0,
            first.page_opacity
        );

        // 9. Library tab switch cycle (Playlists -> Albums -> Artists -> Playlists)
        h.app.library = Some(crate::backend::Library {
            playlists: h.app.home.as_ref().and_then(|hm| hm.shelves.first()).map(|s| match &s.kind {
                crate::model::ShelfKind::Cards(c) => c.clone(),
                _ => vec![],
            }).unwrap_or_default(),
            albums: vec![],
            podcasts: vec![],
            artists: vec![],
            playlists_failed: false,
            albums_failed: false,
            artists_failed: false,
        });
        if let Some(lib) = h.app.library.as_ref() {
            let _ = h.resp_tx.send(Resp::Library(crate::backend::Library {
                playlists: lib.playlists.clone(),
                albums: lib.albums.clone(),
                podcasts: lib.podcasts.clone(),
                artists: lib.artists.clone(),
                playlists_failed: false,
                albums_failed: false,
                artists_failed: false,
            }));
        }
        h.step(1.0 / 60.0, vec![]);
        h.drain_reqs();
        for tab in [LibTab::Playlists, LibTab::Albums, LibTab::Artists, LibTab::Playlists] {
            h.app.page = Page::Library(tab);
            h.app.page_loaded();
            h.step(1.0 / 60.0, vec![]);
        }
        let lib_reqs = h.drain_reqs();
        println!("library_tab_switch (4x)  | reqs_fired={}", lib_reqs.len());
    }

    println!("==========================================================\n");
}

#[test]
fn shortcuts_e_opens_history_and_arrows_control_now_playing() {
    let mut h = Harness::new(false);
    // Give the queue a current song so Now Playing can open.
    h.app.queue.replace(vec![crate::model::Track { id: "t1".into(), title: "Song".into(), ..Default::default() }], 0, None);
    h.step(1.0 / 60.0, vec![]);

    // E and H toggle History <-> Home; C toggles Charts <-> Home.
    h.key(Key::E);
    assert_eq!(h.app.page, Page::Library(LibTab::History));
    h.key(Key::H);
    assert_eq!(h.app.page, Page::Home);
    h.key(Key::H);
    assert_eq!(h.app.page, Page::Library(LibTab::History));
    h.key(Key::E);
    assert_eq!(h.app.page, Page::Home);
    h.key(Key::C);
    assert_eq!(h.app.page, Page::Charts);
    h.key(Key::C);
    assert_eq!(h.app.page, Page::Home);

    // L and Alt+L toggle Liked songs <-> Home, also from the list opened as a playlist.
    h.key(Key::L);
    assert_eq!(h.app.page, Page::Library(LibTab::Songs));
    h.key_mods(Key::L, Modifiers::ALT);
    assert_eq!(h.app.page, Page::Home);
    h.app.page = Page::Playlist("LM".into());
    h.key(Key::L);
    assert_eq!(h.app.page, Page::Home);

    // With Alt they toggle just the same. Charts' is G, which does nothing alone.
    h.key_mods(Key::H, Modifiers::ALT);
    assert_eq!(h.app.page, Page::Library(LibTab::History));
    h.key_mods(Key::H, Modifiers::ALT);
    assert_eq!(h.app.page, Page::Home);
    h.key(Key::G);
    assert_eq!(h.app.page, Page::Home);
    h.key_mods(Key::G, Modifiers::ALT);
    assert_eq!(h.app.page, Page::Charts);

    // On Home, its key goes back to the page before, and stays put with none before it.
    h.key_mods(Key::Period, Modifiers::ALT);
    assert_eq!(h.app.page, Page::Home);
    h.key(Key::Period);
    assert_eq!(h.app.page, Page::Charts);
    h.key(Key::Period);
    assert_eq!(h.app.page, Page::Home);
    h.app.back.clear();
    h.key(Key::Period);
    assert_eq!(h.app.page, Page::Home);

    // Ctrl+Down / Ctrl+Up step through sidebar tabs (Home -> Liked -> History -> Charts -> Library).
    h.key_mods(Key::ArrowDown, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Library(LibTab::Songs));
    h.key_mods(Key::ArrowDown, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Library(LibTab::History));
    h.key_mods(Key::ArrowDown, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Charts);
    h.key_mods(Key::ArrowDown, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Library(LibTab::Playlists));
    h.key_mods(Key::ArrowDown, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Home);
    h.key_mods(Key::ArrowUp, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Library(LibTab::Playlists));
    h.key_mods(Key::ArrowUp, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Charts);
    h.key_mods(Key::ArrowUp, Modifiers::CTRL);
    assert_eq!(h.app.page, Page::Library(LibTab::History));
    h.key(Key::Period);
    assert_eq!(h.app.page, Page::Home);

    // Up opens Now Playing; pressing Up again toggles it back down.
    assert!(!h.app.np_open);
    h.key(Key::ArrowUp);
    assert!(h.app.np_open);
    h.key(Key::ArrowUp);
    assert!(!h.app.np_open);

    // Up opens Now Playing, Down closes it.
    h.key(Key::ArrowUp);
    assert!(h.app.np_open);
    h.key(Key::ArrowDown);
    assert!(!h.app.np_open);
}
