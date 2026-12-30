# Notes for coding agents

**The app is `blood/`.** It is written in Blood, installed as `ytm`, and is the one Noel uses. Requests about "the app" or "ytm" mean it, and new work goes there. The Rust code at the root is the old version it was ported from: kept as a reference, not installed. Change it only when asked to.

## This fork

This repository began as Noel's personal fork, `Noelithub77/ytm`, of [`grapedjuice/ytm-rs`](https://github.com/grapedjuice/ytm-rs). It replaced a Pear Desktop fork (archived at `Noelithub77/pear-desktop`). The upstream notes below still apply to code style and checks; its pull request rules apply only to changes sent upstream.

**Remotes.** `origin` is the fork. Upstream's remote is named `grapedjuice`, not `upstream`: T3 Code treats a remote called `upstream` as the project's repository and would list upstream's pull requests here.

**Syncing with upstream.** `./ops sync-upstream` fetches `grapedjuice` and merges its `main` (by hand: `git fetch grapedjuice && git merge grapedjuice/main`). Merge, don't rebase: `main` is pushed. Then `./ops check`. The old Rust version's changes are kept small and in few places so merges stay easy:

| Change | Where |
| --- | --- |
| Sidebar order Home, Liked songs, History, Charts, Library; Liked songs and History left the Library tabs, and Liked Music left the playlists under them (its nav row takes dropped songs and has its menu); on the rail each tooltip names its key; Explore and Listen together show only when the sidebar is expanded | `ui/shell.rs` (`nav`, `expanded_nav`), `ui/pages.rs` (`library`, `charts`), `ui/mod.rs` (`Page::Charts`) |
| Charts page: Top 100 Music Videos for the Song info country or the United States (a chevron swaps them) beside the world's, a rule between, each row its rank, move and views. Rank moves come from YouTube Music's chart playlist, views from youtube.com's page of the same playlist | `ytm.rs` (`top_charts`, `chart_moves`, `video_views`), `ytmapi.rs` (`call_youtube`), `ui/pages.rs` (`charts`, `chart_list`) |
| `.` / L / H (or E) / C, alone or with Alt, go to Home / Liked songs / History / Charts (Charts is Alt+G: Hyprland has Alt+C; shown in the open sidebar and the rail's tooltips; pressed on their own page they toggle back to Home, and `.` on Home to the page before; Library has no key by choice; upstream's L for lyrics is gone, they open from their button); Ctrl+Tab / Ctrl+Shift+Tab and Ctrl+Down / Ctrl+Up step through the sidebar tabs in order; Alt+K and `/` focus search, as Ctrl+F does; Up toggles Now Playing and Down closes it | `ui/actions.rs` (`page_shortcuts`, `shortcuts`, `page_key`), `ui/shell.rs` (`nav`, search box) |
| Stale-while-revalidate caching & disk persistence for Home, History, Charts, Library, and Explore (`pages/`), History refreshed 20 s after each song starts; one-time fast page entrance animations (cached revisits and background refreshes never flash or replay) | `ui/page_store.rs` (`PagesFresh`), `ui/mod.rs` (`load_page`), `ui/responses.rs`, `ui/pages.rs`, `ui/arrive.rs`, `backend.rs` |
| UI frame optimizations: off-thread thumbnail decoding (`AsyncImages`), 160 MB GPU texture budget with paced uploads & O(1) `end_pass`, single texture lookup without opaque placeholder bleed, multi-frame `GalleyCache` retention, cached play-count labels, frame benchmark (`ui_bench`) | `images.rs` (`AsyncImages`, `Textures`), `ui/widgets.rs`, `vendor/epaint/src/text/galley_cache.rs`, `ui/bench.rs` |
| Now-playing bridge: `$XDG_RUNTIME_DIR/ytm-rs.sock`, state and lyrics out, remote commands (plus `seek`) in; `hearts` in the state counts `like` commands, for the widget's toast | `bridge.rs`, `ui/integrations.rs` (`sync_bridge`), `remote.rs` (`Cmd::Seek`) |
| Queue drawer (`Q`) open by default on startup/restart | `ui/mod.rs` (`queue_open`) |
| YouTube Music's own icon by default | `appicon.rs` (`DEFAULT`) |
| Speed dial: two full-width rows atop Home with rounded `picture_wash` scrim, keys 1–9 play the first nine, clickable pin badge on each tile + Pin/Unpin in song/card menus, drag-and-drop tile reordering (persisted as `speed_dial_order`). Pins are YouTube Music's own ("Pin to Listen again") | `ui/speed_dial.rs`, `ytm.rs` (`speed_dial`, `dial_token`, `read_dial`), `model.rs` (`Shelf::dials`), `ui/pages.rs` (`home`), `ui/widgets.rs` (menus) |

The bridge's client is the `noel.shibumi.media` Omarchy shell plugin in `~/dotfiles` (`YtmBridge.qml`): it shows the app's lyrics instead of looking them up, and a toast when a `like` command (Caps+Shift+W) turns the heart or a `pin` command (Caps+Shift+S) turns the Speed dial pin (both `socat` lines to the main app's `ytm.sock` in `~/.config/hypr/bindings.lua`). Keep the line format in `bridge.rs`'s module comment in step with it.

**Live tests.** The `#[ignore]`d `*_live` tests call YouTube for real. Signed in, they need `YTM_TEST_KEYRING=1` as well as `YTM_DATA_DIR`: tests leave the desktop keyring alone otherwise (`vault.rs`, `use_store`) and run signed out without a word.

**The main app.** Its commands, layout, desktop names and what keeps it smooth are in [blood/README.md](blood/README.md); what isn't ported is in [plan/blood-port/README.md](plan/blood-port/README.md). Its side of the bridge is `blood/host/desktop.c`, with the line format in `src/bridge.rs`'s module comment. It needs nothing of the Rust version's to build or run but the fonts and icon in `assets/`.

**Operating it.** `./ops --help` lists the commands. `./ops deploy` builds and installs the app. `./ops rust` would install the old Rust version beside it as "ytm Rust" (the `local` profile: release with thin LTO, much quicker than upstream's fat LTO). Each keeps the binary before it for `./ops rollback [--rust]`; `--restart` restarts a running app. `./ops rust` removes upstream's `install.txt`, which would otherwise let the app replace itself with an upstream release. The Rust app's id stays `ytm-rs` (window class, MPRIS `org.mpris.MediaPlayer2.ytm_rs`, data folder); Noel's Hyprland bindings use the main app's, `ytm`.

## Upstream's notes

Read [CONTRIBUTING.md](CONTRIBUTING.md) before you change anything or open a pull request. In short:

- At most two open pull requests per person at a time. Wait until one is merged or closed before you open another.
- Text people see is American English ("color", "center"), through `tr!` and `locales/en-US/`.
- One pull request, one change. Fill in the [pull request template](.github/pull_request_template.md).
- Before you open it, `cargo clippy --locked --all-targets -- -D warnings` and `cargo test --locked` must pass. Then run the app and say what you tried. A build alone is not a check.
