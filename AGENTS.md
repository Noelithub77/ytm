# Notes for coding agents

## This fork

This repository is Noel's personal fork, `Noelithub77/ytm`, of [`grapedjuice/ytm-rs`](https://github.com/grapedjuice/ytm-rs). It replaced a Pear Desktop fork (archived at `Noelithub77/pear-desktop`). The upstream notes below still apply to code style and checks; its pull request rules apply only to changes sent upstream.

**Remotes.** `origin` is the fork. Upstream's remote is named `grapedjuice`, not `upstream`: T3 Code treats a remote called `upstream` as the project's repository and would list upstream's pull requests here.

**Syncing with upstream.** `./ops sync-upstream` fetches `grapedjuice` and merges its `main` (by hand: `git fetch grapedjuice && git merge grapedjuice/main`). Merge, don't rebase: `main` is pushed. Then `./ops check`. The fork's changes are kept small and in few places so merges stay easy:

| Change | Where |
| --- | --- |
| History and Charts in the sidebar after Library; History left the Library tabs | `ui/shell.rs` (`nav`), `ui/pages.rs` (`library`, `charts`), `ui/mod.rs` (`Page::Charts`) |
| Charts page: Top 100 Music Videos for the Song info country or the United States (a chevron swaps them) beside the world's, a rule between, each row its rank, move and views. Rank moves come from YouTube Music's chart playlist, views from youtube.com's page of the same playlist | `ytm.rs` (`top_charts`, `chart_moves`, `video_views`), `ytmapi.rs` (`call_youtube`), `ui/pages.rs` (`charts`, `chart_list`) |
| `.` / H / C go to Home / History / Charts (shown in the open sidebar); Ctrl+Tab and Ctrl+Shift+Tab cycle them; Alt+K and `/` focus search, as Ctrl+F does | `ui/actions.rs` (`page_shortcuts`, `PAGE_KEYS`), `ui/shell.rs` (`nav`, search box) |
| History and Charts asked for at launch, saved under `pages/` in the data folder, History asked again 20 s after each song starts | `ui/page_store.rs`, `ui/responses.rs`, `backend.rs` (`Req::History`/`Req::Charts` `warm`) |
| Now-playing bridge: `$XDG_RUNTIME_DIR/ytm-rs.sock`, state and lyrics out, remote commands (plus `seek`) in; `hearts` in the state counts `like` commands, for the widget's toast | `bridge.rs`, `ui/integrations.rs` (`sync_bridge`), `remote.rs` (`Cmd::Seek`) |
| YouTube Music's own icon by default | `appicon.rs` (`DEFAULT`) |
| Speed dial: Listen again's first nine as a 3×3 grid atop Home, keys 1–9 play a tile, Pin/Unpin to speed dial in song and card menus. The pins are YouTube Music's own ("Pin to Listen again", a feedback token), so they're the phone app's | `ui/speed_dial.rs`, `ytm.rs` (`speed_dial`, `dial_token`, `read_dial`), `model.rs` (`Shelf::dials`), `ui/pages.rs` (`home`), `ui/widgets.rs` (menus) |

The bridge's client is the `noel.shibumi.media` Omarchy shell plugin in `~/dotfiles` (`YtmBridge.qml`): it shows the app's lyrics instead of looking them up, and a toast when a `like` command (Caps+Shift+W, a `socat` line in `~/.config/hypr/bindings.lua`) turns the heart. Keep the line format in `bridge.rs`'s module comment in step with it.

**Live tests.** The `#[ignore]`d `*_live` tests call YouTube for real. Signed in, they need `YTM_TEST_KEYRING=1` as well as `YTM_DATA_DIR`: tests leave the desktop keyring alone otherwise (`vault.rs`, `use_store`) and run signed out without a word.

**Operating it.** `./ops --help` lists the commands. `./ops deploy` builds the `local` profile (release with thin LTO, much quicker than upstream's fat LTO) and installs it over `~/.local/lib/ytm-rs/ytm-rs`, keeping `ytm-rs.previous` (`./ops rollback`); `--restart` restarts a running app. It removes upstream's `install.txt`, which would otherwise let the app replace itself with an upstream release. The app's id stays `ytm-rs` (window class, MPRIS `org.mpris.MediaPlayer2.ytm_rs`, data folder), which Noel's Hyprland bindings use.

## Upstream's notes

Read [CONTRIBUTING.md](CONTRIBUTING.md) before you change anything or open a pull request. In short:

- At most two open pull requests per person at a time. Wait until one is merged or closed before you open another.
- Text people see is American English ("color", "center"), through `tr!` and `locales/en-US/`.
- One pull request, one change. Fill in the [pull request template](.github/pull_request_template.md).
- Before you open it, `cargo clippy --locked --all-targets -- -D warnings` and `cargo test --locked` must pass. Then run the app and say what you tried. A build alone is not a check.
