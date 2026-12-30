# ytm

The main app, written in [Blood](https://github.com/anomalyco/blood) with its native `ui` package. The Rust version it was ported from (`../src`) stays installed beside it as "ytm Rust". This one has a sign-in of its own and starts with the Rust app's settings.

## Commands

| Command | Does |
| --- | --- |
| `../ops deploy [--restart]` | Builds and installs it as `ytm`. `../ops rollback` undoes it |
| `./chk` | Type-checks, in about 6 seconds |
| `./build.sh` | Builds `target/ytm` |
| `cd app && ../compiler test` | Runs the tests |
| `host/tests/run.sh` | Checks the sound (equalizer, limiter and the rest) against what it should measure, and that only one copy runs |
| `./shoot DIR STEP...` | Runs it offscreen, silent and read-only, with `DIR` as its data folder |

`./shoot DIR wait:300 go:liked wait:2000 shot:/tmp/a.png` takes a picture. `time:500` scrolls that many frames and prints what each took, the GPU's time included (`YTM_W=2560 YTM_H=1440` for the size). `click:X,Y`, `drag:X,Y,TOX,TOY` with `up:X,Y`, `key:CODE,MODS` and `type:WORDS` act as the pointer and keyboard do. `set:KEY=VALUE` changes a setting and `open:ADDRESS` follows a link. The other steps are in `app/ui/main.blood`. Downloads go to `DIR/music`. In a window, `YTM_TRACE=1` prints each frame of a scroll.

## Layout

| Folder | Holds |
| --- | --- |
| `app/ui/` | State, updates, pages, the window around them, scrolling (`glide.blood`) and the frame loop (`main.blood`) |
| `app/` | YouTube's requests and answers (`worker`, `session`, `parse`), lyrics and their sources (`lyrics`, `lyric_ask`), downloads (`files`), videos and moving covers (`film`), links, channels and ListenBrainz (`reach`), and the Rust app's settings (`import`) |
| `host/` | The C side, `libytmhost.so`: libcurl, libmpv, libsecret, SQLite, D-Bus, the now-playing socket, Discord, notifications, the tray, downloads, video, pictures and the moving background. Rebuilt only when a file here changes |
| `cc` | The compiler Blood calls: clang with the system libraries added |

## On the desktop

| Name | Value |
| --- | --- |
| Window class and desktop entry | `ytm` |
| MPRIS | `org.mpris.MediaPlayer2.ytm` |
| Now-playing socket | `$XDG_RUNTIME_DIR/ytm.sock` |
| Data | `~/.local/share/ytm` |

Only one copy runs per desktop, so only it has the media keys and the socket: it holds a lock on `$XDG_RUNTIME_DIR/ytm.lock` (`host/single.c`). A second launch has the first show its window, or open the address it was given, and exits. Test runs (`YTM_NO_DESKTOP`) don't take part.

The toolkit makes the class from the window's first title, so `TITLE` in `main.blood` is what sets it. The Rust app keeps `ytm-rs`, `ytm_rs` and `ytm-rs.sock`, so both can run at once.

## Sound

mpv decodes and plays; everything between (the song's level, equalizer, crossfeed, balance, reverb, crossfade ramps, limiter, what the visualizer hears) is one filter in `host/dsp.c`. mpv loads `libytmhost.so` itself as a LADSPA plugin, so both are the same copy in memory and a setting is a number written there. There are two mpv players, for crossfades; a gapless next song is queued in the one playing.

Settings are one table in `app/ui/settings.blood`, with the Rust app's own keys and values. A new row there is enough for the page, its search, saving and the import.

## Recognizing songs

`host/listen.c` records the output's monitor with `parec` (libpulse) and `host/shazam.c` sends Shazam a signature of it, never the sound. Shazam's address is unofficial, so it may stop working. `app/ui/ear.blood` is the card; away from the app it has a window of its own on the overlay layer. `{"cmd":"recognize"}` on the socket starts or stops it, and `YTM_PAREC=PROGRAM` gives a test another source of 16 kHz mono floats.

## Video

`host/video.c` is a second, silent mpv that decodes on the built-in GPU and hands over whole frames. It follows the sound's clock: small differences are run off by its speed, large ones jumped. `YTM_VIDEO_LOG=1` prints what mpv says.

## The Better Lyrics pass

Better Lyrics wants a browser check once a day. `host/check.c` has the installed Rust app do it (`ytm-rs --turnstile`), so that source needs it installed. `YTM_CHECK=0` turns it off.

## Keeping it smooth

The screen is 165 Hz and wired to the Intel GPU, so a frame has 6 ms.

- A layer the size of the window costs that GPU about 2 ms, seen or not. Draw nothing that something else covers, and nothing that is there but clear: use `hover_bg`, not a fill at zero opacity.
- The panes' shading is part of the background's pictures (`sky_pieces`), so no pane is laid over it.
- What moves far or often moves once a frame in `main.blood` (`glides`, `slides`). The toolkit's own springs move 120 times a second whatever the screen does.
- It stays on the built-in GPU: an open RTX blocks its detach before sleep. `ytmh_start` hides the NVIDIA drivers from the app itself, as the session leaves them visible with a monitor on the RTX. `noel-nvidia-run ytm` uses the RTX.
- Offscreen times leave out the screen's pace. Check a real window too, with `omabox frames` at `2560x1440@165,scale=1.25`.

## Toolkit rules worth knowing

- A node with `on_drag` never gets its click: send it from `.End` when nothing moved. The node must stay in the tree until then, or the drag ends unheard.
- A layer over the whole window with `blocks_input` cuts off every key declared behind it, so a menu or sheet declares its own Escape, and only its outermost layer blocks.
- Fonts have no fallback. `face_for` picks a face by script, and `font_file` the weights the system has.

## Setting up a machine

1. Install Blood in `~/.blood`, then `blood toolchain install 0.0.25`. `./compiler` runs that version, whichever is the default.
2. Unpack a [wgpu-native](https://github.com/gfx-rs/wgpu-native/releases) release (v29) in `~/.local/wgpu-native`.
3. Install clang, `mpv`, `gdk-pixbuf2`, `libsecret`, `curl`, `sqlite` and Noto fonts.
4. Run `../ops deploy`.

The login is Blood's own keyring entry, "blood google session", never the Rust app's: Google ends a session that is renewed too often or from two places. "Sign in" in the account menu opens `ytm-login` (`host/login/`), a small WebKitGTK window in a process of its own that hands back the cookies and keeps nothing on disk. The cookies are renewed at most every ten minutes, counted across restarts. Test runs (`./shoot`) don't load the login: they show the account's pages as last kept.

Whatever is drawn from the state alone goes in a `begin_memo` stamped with `State.epoch`, which everything but scrolling moves on. A spring inside one stops it from being reused, so keep springs out of rows.

`build.sh` calls the C compiler `ytm-clang` because Blood quietly ignores `--lto` and `--pgo` when the name doesn't say Clang.
