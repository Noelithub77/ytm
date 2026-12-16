//! The desktop's now-playing widget's own link to the player (Linux): a Unix socket at
//! `$XDG_RUNTIME_DIR/ytm-rs.sock`, one JSON object per line each way. MPRIS has no room
//! for the lyrics the app already has, so the widget reads them here instead of looking
//! them up again.
//!
//! To the client, on connect and whenever one changes:
//! - `{"type":"state", "video_id", "title", "artist", "album", "cover_url", "playing",
//!   "liked", "repeat", "shuffle", "volume", "position", "duration", "hearts"}` (seconds;
//!   `hearts` counts the `like` commands taken this run, so a client can confirm the
//!   heart its command turned, and not one that changed otherwise; `pinned` and `pins`
//!   are the same for Speed dial's pin and `pin` commands)
//! - `{"type":"lyrics", "video_id", "status", "source", "lines": [{"time", "text"}]}`:
//!   `status` is `loading`, `synced`, `plain` or `none`; `time` is seconds, -1 when plain.
//!
//! From the client: the remote control's commands (`remote::parse_cmd`), such as
//! `{"cmd":"toggle"}`, `{"cmd":"like"}` (toggles the heart), `{"cmd":"pin"}` (toggles the
//! Speed dial pin) or `{"cmd":"seek","value":42.5}`.
//!
//! The runtime folder is the user's alone (0700), so only their own programs reach it.

use std::path::PathBuf;
use std::sync::Arc;

use crossbeam_channel::{Receiver, Sender, unbounded};
use serde::Serialize;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{oneshot, watch};

use crate::remote::{Cmd, Snapshot, parse_cmd};

const SOCKET: &str = "ytm-rs.sock";
/// Longer command lines are dropped, as the remote's frames are.
const MAX_LINE: usize = 4096;

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct State {
    pub video_id: String,
    #[serde(flatten)]
    pub snap: Snapshot,
    pub hearts: u64,
    pub pinned: bool,
    pub pins: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum LyricsStatus {
    Loading,
    Synced,
    Plain,
    None,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct LyricLine {
    pub time: f64,
    pub text: String,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct Lyrics {
    pub video_id: String,
    pub status: LyricsStatus,
    /// The source's key (`lyrics::Provider::key`), empty without lyrics.
    pub source: String,
    pub lines: Vec<LyricLine>,
}

#[derive(Serialize)]
#[serde(tag = "type", rename_all = "lowercase")]
enum Out<'a> {
    State(&'a State),
    Lyrics(&'a Lyrics),
}

fn line(out: &Out) -> String {
    let mut s = serde_json::to_string(out).unwrap_or_else(|_| "{}".into());
    s.push('\n');
    s
}

pub struct Bridge {
    cmds: Receiver<Cmd>,
    cmd_tx: Sender<Cmd>,
    state: watch::Sender<String>,
    lyrics: watch::Sender<String>,
    /// What the lyrics line was built from, so it's built again only when that changes.
    lyrics_key: Option<String>,
    /// `like` commands taken, for [`State::hearts`].
    hearts: u64,
    /// `pin` commands taken, for [`State::pins`].
    pins: u64,
    stop: Option<oneshot::Sender<()>>,
}

impl Bridge {
    pub fn new() -> Self {
        let (cmd_tx, cmds) = unbounded();
        Self {
            cmds,
            cmd_tx,
            state: watch::channel(String::new()).0,
            lyrics: watch::channel(String::new()).0,
            lyrics_key: None,
            hearts: 0,
            pins: 0,
            stop: None,
        }
    }

    pub fn is_running(&self) -> bool {
        self.stop.is_some()
    }

    /// Listen until dropped. Without a runtime folder there's no socket, and no bridge.
    pub fn start(&mut self, wake: impl Fn() + Send + Sync + 'static) {
        if self.stop.is_some() {
            return;
        }
        let Some(path) = socket_path() else {
            log::info!("now-playing bridge: no XDG_RUNTIME_DIR");
            return;
        };
        let (stop_tx, stop_rx) = oneshot::channel();
        let (cmd_tx, state, lyrics) = (self.cmd_tx.clone(), self.state.subscribe(), self.lyrics.subscribe());
        let wake: Arc<dyn Fn() + Send + Sync> = Arc::new(wake);
        let spawned = std::thread::Builder::new().name("bridge".into()).spawn(move || {
            let rt = match tokio::runtime::Builder::new_current_thread().enable_all().build() {
                Ok(rt) => rt,
                Err(e) => return log::warn!("now-playing bridge: {e}"),
            };
            rt.block_on(run(path, cmd_tx, state, lyrics, wake, stop_rx));
        });
        match spawned {
            Ok(_) => self.stop = Some(stop_tx),
            Err(e) => log::warn!("now-playing bridge: {e}"),
        }
    }

    pub fn publish_state(&self, state: &State) {
        let json = line(&Out::State(state));
        self.state.send_if_modified(|cur| {
            let changed = *cur != json;
            if changed {
                *cur = json;
            }
            changed
        });
    }

    /// Whether lyrics made from `key` would be news: build them only then.
    pub fn lyrics_stale(&self, key: &str) -> bool {
        self.lyrics_key.as_deref() != Some(key)
    }

    pub fn publish_lyrics(&mut self, key: String, lyrics: &Lyrics) {
        self.lyrics_key = Some(key);
        self.lyrics.send_replace(line(&Out::Lyrics(lyrics)));
    }

    pub fn drain(&mut self) -> Vec<Cmd> {
        let cmds: Vec<Cmd> = self.cmds.try_iter().collect();
        self.hearts += cmds.iter().filter(|c| matches!(c, Cmd::Like(_))).count() as u64;
        self.pins += cmds.iter().filter(|c| matches!(c, Cmd::Pin(_))).count() as u64;
        cmds
    }

    pub fn hearts(&self) -> u64 {
        self.hearts
    }

    pub fn pins(&self) -> u64 {
        self.pins
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        // Only one that listened: the file is otherwise another running app's.
        let Some(stop) = self.stop.take() else { return };
        let _ = stop.send(());
        if let Some(path) = socket_path() {
            let _ = std::fs::remove_file(path);
        }
    }
}

fn socket_path() -> Option<PathBuf> {
    // Tests build whole apps: they'd take the socket from the one running on the desktop.
    if cfg!(test) {
        return None;
    }
    let dir = std::env::var_os("XDG_RUNTIME_DIR").filter(|d| !d.is_empty())?;
    Some(PathBuf::from(dir).join(SOCKET))
}

async fn run(
    path: PathBuf,
    cmds: Sender<Cmd>,
    state: watch::Receiver<String>,
    lyrics: watch::Receiver<String>,
    wake: Arc<dyn Fn() + Send + Sync>,
    mut stop: oneshot::Receiver<()>,
) {
    // One left by a run that didn't end cleanly would refuse the bind.
    let _ = std::fs::remove_file(&path);
    let listener = match UnixListener::bind(&path) {
        Ok(l) => l,
        Err(e) => return log::warn!("now-playing bridge on {}: {e}", path.display()),
    };
    log::info!("now-playing bridge on {}", path.display());
    loop {
        tokio::select! {
            _ = &mut stop => return,
            accepted = listener.accept() => {
                let Ok((stream, _)) = accepted else { continue };
                let (state, lyrics, cmds, wake) = (state.clone(), lyrics.clone(), cmds.clone(), wake.clone());
                tokio::spawn(async move {
                    if let Err(e) = serve(stream, state, lyrics, cmds, wake).await {
                        log::debug!("now-playing bridge client: {e}");
                    }
                });
            }
        }
    }
}

async fn serve(
    stream: UnixStream,
    mut state: watch::Receiver<String>,
    mut lyrics: watch::Receiver<String>,
    cmds: Sender<Cmd>,
    wake: Arc<dyn Fn() + Send + Sync>,
) -> std::io::Result<()> {
    let (read, mut write) = stream.into_split();
    let mut lines = BufReader::new(read).lines();
    for rx in [&mut state, &mut lyrics] {
        let first = rx.borrow_and_update().clone();
        if !first.is_empty() {
            write.write_all(first.as_bytes()).await?;
        }
    }
    loop {
        tokio::select! {
            changed = state.changed() => {
                if changed.is_err() {
                    return Ok(());
                }
                let json = state.borrow_and_update().clone();
                write.write_all(json.as_bytes()).await?;
            }
            changed = lyrics.changed() => {
                if changed.is_err() {
                    return Ok(());
                }
                let json = lyrics.borrow_and_update().clone();
                write.write_all(json.as_bytes()).await?;
            }
            got = lines.next_line() => {
                let Some(text) = got? else { return Ok(()) };
                match (text.len() <= MAX_LINE).then(|| parse_cmd(&text)).flatten() {
                    Some(cmd) => {
                        let _ = cmds.send(cmd);
                        wake();
                    }
                    None => log::debug!("now-playing bridge: ignored a line of {} bytes", text.len()),
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn state_line_is_one_flat_object() {
        let s = State { video_id: "abc".into(), snap: Snapshot { title: "Song".into(), playing: true, ..Snapshot::default() }, hearts: 0, pinned: false, pins: 0 };
        let text = line(&Out::State(&s));
        assert!(text.ends_with('\n') && !text.trim_end().contains('\n'));
        let v: serde_json::Value = serde_json::from_str(&text).unwrap();
        assert_eq!((v["type"].as_str(), v["video_id"].as_str(), v["title"].as_str(), v["playing"].as_bool()), (Some("state"), Some("abc"), Some("Song"), Some(true)));
    }

    #[tokio::test]
    async fn a_client_gets_both_lines_and_its_commands_arrive() {
        let dir = std::env::temp_dir().join(format!("ytm-bridge-test-{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let path = dir.join(SOCKET);
        let (cmd_tx, cmd_rx) = unbounded();
        let (state_tx, state) = watch::channel("{\"type\":\"state\"}\n".to_owned());
        let (_lyrics_tx, lyrics) = watch::channel("{\"type\":\"lyrics\"}\n".to_owned());
        let (_stop_tx, stop) = oneshot::channel();
        let server = tokio::spawn(run(path.clone(), cmd_tx, state, lyrics, Arc::new(|| {}), stop));
        let mut client = loop {
            match UnixStream::connect(&path).await {
                Ok(c) => break c,
                Err(_) => tokio::task::yield_now().await,
            }
        };
        client.write_all(b"{\"cmd\":\"seek\",\"value\":42.5}\nnot json\n").await.unwrap();
        let mut got = BufReader::new(&mut client).lines();
        assert_eq!(got.next_line().await.unwrap().as_deref(), Some("{\"type\":\"state\"}"));
        assert_eq!(got.next_line().await.unwrap().as_deref(), Some("{\"type\":\"lyrics\"}"));
        state_tx.send_replace("{\"type\":\"state\",\"n\":2}\n".to_owned());
        assert_eq!(got.next_line().await.unwrap().as_deref(), Some("{\"type\":\"state\",\"n\":2}"));
        assert_eq!(cmd_rx.recv_timeout(std::time::Duration::from_secs(2)), Ok(Cmd::Seek(42.5)));
        server.abort();
        let _ = std::fs::remove_dir_all(dir);
    }
}
