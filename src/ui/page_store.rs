//! Disk cache and stale-while-revalidate (SWR) freshness state for pages.
//!
//! Cached pages (Home, History, Charts, Library, Explore) show immediately at launch and on
//! every revisit without flashing or replaying entrance animations. A page only revalidates
//! quietly in the background once its freshness window expires, after a mutation, or on an
//! explicit refresh — never on every tab switch.

use std::collections::HashMap;
use std::path::Path;
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use serde::de::DeserializeOwned;

/// The folder in the data folder, cleared by Settings › Storage (`cache::DIRS`).
pub const DIR: &str = "pages";
pub(super) const HISTORY: &str = "history.json";
pub(super) const CHARTS: &str = "top_charts.json";
pub(super) const LIBRARY: &str = "library.json";
pub(super) const EXPLORE: &str = "explore.json";

/// Stale-while-revalidate windows per page. Within these windows a revisit serves memory
/// directly with zero network calls; past them it serves cached content immediately and
/// revalidates quietly in the background.
pub(super) const TTL_HOME: Duration = Duration::from_secs(5 * 60);
pub(super) const TTL_HISTORY: Duration = Duration::from_secs(2 * 60);
pub(super) const TTL_CHARTS: Duration = Duration::from_secs(30 * 60);
pub(super) const TTL_LIBRARY: Duration = Duration::from_secs(5 * 60);
pub(super) const TTL_EXPLORE: Duration = Duration::from_secs(15 * 60);
pub(super) const TTL_ARTIST: Duration = Duration::from_secs(5 * 60);
pub(super) const TTL_UPLOADS: Duration = Duration::from_secs(5 * 60);

/// If an in-flight request never answers, allow another try after this long.
const IN_FLIGHT_TIMEOUT: Duration = Duration::from_secs(30);

/// Locale-tagged disk cache wrapper (for Explore).
#[derive(Serialize, Deserialize)]
pub(super) struct LocaleCache<T> {
    pub hl: String,
    pub gl: String,
    pub data: T,
}

/// Stale-while-revalidate state for one page.
#[derive(Default, Clone, Copy)]
pub(super) struct Freshness {
    /// When a live fetch last landed (`None` when loaded from disk or invalidated).
    fetched: Option<Instant>,
    /// When a live fetch was last started and hasn't answered yet.
    in_flight: Option<Instant>,
}

impl Freshness {
    pub fn is_fresh(&self, ttl: Duration, now: Instant) -> bool {
        self.fetched.is_some_and(|t| now.saturating_duration_since(t) < ttl)
    }

    pub fn in_flight(&self, now: Instant) -> bool {
        self.in_flight.is_some_and(|t| now.saturating_duration_since(t) < IN_FLIGHT_TIMEOUT)
    }

    /// Whether a visit should trigger a fetch (initial load, stale SWR, or forced refresh).
    pub fn should_fetch(&self, has_data: bool, ttl: Duration, force: bool, now: Instant) -> bool {
        if self.in_flight(now) && !force {
            return false;
        }
        force || !has_data || !self.is_fresh(ttl, now)
    }

    pub fn mark_started(&mut self, now: Instant) {
        self.in_flight = Some(now);
    }

    pub fn mark_fresh(&mut self, now: Instant) {
        self.fetched = Some(now);
        self.in_flight = None;
    }

    pub fn mark_done(&mut self) {
        self.in_flight = None;
    }

    pub fn invalidate(&mut self) {
        self.fetched = None;
    }
}

/// Tracks SWR freshness for every main page.
#[derive(Default)]
pub(super) struct PagesFresh {
    pub home: Freshness,
    pub explore: Freshness,
    pub charts: Freshness,
    pub library: Freshness,
    pub history: Freshness,
    pub uploads: Freshness,
    pub artists: HashMap<String, Freshness>,
}

impl PagesFresh {
    pub fn artist(&mut self, id: &str) -> &mut Freshness {
        self.artists.entry(id.to_owned()).or_default()
    }

    /// Account changed: cached account data is wiped, so freshness resets.
    pub fn invalidate_account(&mut self) {
        self.home.invalidate();
        self.library.invalidate();
        self.history.invalidate();
        self.uploads.invalidate();
        self.artists.clear();
    }

    /// Language/country changed: locale-dependent pages become stale.
    pub fn invalidate_locale(&mut self) {
        self.home.invalidate();
        self.explore.invalidate();
        self.charts.invalidate();
        self.library.invalidate();
        self.artists.clear();
    }

    /// A failed request clears in-flight guards so the next visit or retry can try again.
    pub fn clear_in_flight(&mut self) {
        self.home.mark_done();
        self.explore.mark_done();
        self.charts.mark_done();
        self.library.mark_done();
        self.history.mark_done();
        self.uploads.mark_done();
        for f in self.artists.values_mut() {
            f.mark_done();
        }
    }
}

pub(super) fn load<T: DeserializeOwned>(data_dir: &Path, file: &str) -> Option<T> {
    let bytes = std::fs::read(data_dir.join(DIR).join(file)).ok()?;
    serde_json::from_slice(&bytes).inspect_err(|e| log::debug!("{file}: {e}")).ok()
}

/// Writes `value` (`None` removes the file) off the UI thread. Per file, a write started
/// later always wins, and a half-written file is never left behind.
pub(super) fn store<T: Serialize>(data_dir: &Path, file: &'static str, value: Option<&T>) {
    static STARTED: AtomicU64 = AtomicU64::new(0);
    static WRITTEN: Mutex<Option<HashMap<&'static str, u64>>> = Mutex::new(None);
    let n = STARTED.fetch_add(1, Ordering::Relaxed) + 1;
    let json = value.and_then(|v| serde_json::to_vec(v).ok());
    let dir = data_dir.join(DIR);
    std::thread::spawn(move || {
        let mut written = WRITTEN.lock().unwrap_or_else(|e| e.into_inner());
        let last = written.get_or_insert_default().entry(file).or_default();
        if *last > n {
            return;
        }
        *last = n;
        let path = dir.join(file);
        let result = match json {
            Some(json) => {
                let tmp = path.with_extension("json.tmp");
                std::fs::create_dir_all(&dir).and_then(|_| std::fs::write(&tmp, json)).and_then(|_| std::fs::rename(&tmp, &path))
            }
            None => std::fs::remove_file(&path).or_else(|e| if e.kind() == std::io::ErrorKind::NotFound { Ok(()) } else { Err(e) }),
        };
        if let Err(e) = result {
            log::debug!("{file}: {e}");
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn swr_skips_fresh_revisits_and_dedups_in_flight() {
        let mut f = Freshness::default();
        let t0 = Instant::now();
        // Disk-cached data (fetched == None) revalidates once in background.
        assert!(f.should_fetch(true, TTL_HOME, false, t0));
        f.mark_started(t0);
        // While in flight, another visit does not double-fire.
        assert!(!f.should_fetch(true, TTL_HOME, false, t0 + Duration::from_secs(1)));
        // Once fresh, revisits within TTL fire zero requests.
        f.mark_fresh(t0 + Duration::from_secs(2));
        assert!(!f.should_fetch(true, TTL_HOME, false, t0 + Duration::from_secs(30)));
        // Past TTL, stale-while-revalidate fires once.
        assert!(f.should_fetch(true, TTL_HOME, false, t0 + TTL_HOME + Duration::from_secs(5)));
        // Explicit refresh always fetches.
        assert!(f.should_fetch(true, TTL_HOME, true, t0 + Duration::from_secs(3)));
    }
}
