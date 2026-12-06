//! History and the Charts page saved between launches, so their pages and shortcuts show
//! at once, before the fresh copies arrive. Like `home.json`, they're only a cache.

use std::collections::HashMap;
use std::path::Path;
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};

use serde::Serialize;
use serde::de::DeserializeOwned;

/// The folder in the data folder, cleared by Settings › Storage (`cache::DIRS`).
pub const DIR: &str = "pages";
pub(super) const HISTORY: &str = "history.json";
pub(super) const CHARTS: &str = "top_charts.json";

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
