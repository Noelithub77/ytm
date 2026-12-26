# The Blood version

The same app as the Rust one beside it, written in [Blood](https://github.com/anomalyco/blood) with its native `ui` package. It installs next to the Rust app, signs in with the same saved login and starts with its settings.

## Commands

| Command | Does |
| --- | --- |
| `../ops blood [--restart]` | Builds and installs it as "YT Music (Blood)" (`ytm-blood`) |
| `./chk` | Type-checks, in about 6 seconds |
| `./build.sh` | Builds `target/ytm-blood` |
| `cd app && blood test` | Runs the tests |
| `host/tests/run.sh` | Checks the equalizer, limiter and the rest of the sound against what they should measure |
| `./shoot DIR STEP...` | Runs it offscreen, silent and read-only, with `DIR` as its data folder |

`./shoot DIR wait:300 go:liked wait:2000 shot:/tmp/a.png` takes a picture. `time:500` scrolls that many frames and prints what each took, the GPU's time included (`YTM_W=2560 YTM_H=1440` for the size). `click:X,Y`, `drag:X,Y,TOX,TOY` with `up:X,Y`, `key:CODE,MODS` and `type:WORDS` act as the pointer and keyboard do. The other steps are in `app/ui/main.blood`. In a window, `YTM_TRACE=1` prints each frame of a scroll.

## Layout

| Folder | Holds |
| --- | --- |
| `app/ui/` | State, updates, pages, the window around them, scrolling (`glide.blood`) and the frame loop (`main.blood`) |
| `app/` | YouTube's requests and answers (`worker`, `session`, `parse`), and the Rust app's settings (`import`) |
| `host/` | The C side, `libytmhost.so`: libcurl, libmpv, libsecret, SQLite, D-Bus, the now-playing socket, pictures and the moving background. Rebuilt only when a file here changes |
| `cc` | The compiler Blood calls: clang with the system libraries added |

## Sound

mpv decodes and plays; everything between (the song's level, equalizer, crossfeed, balance, reverb, crossfade ramps, limiter, what the visualizer hears) is one filter in `host/dsp.c`. mpv loads `libytmhost.so` itself as a LADSPA plugin, so both are the same copy in memory and a setting is a number written there. There are two mpv players, for crossfades; a gapless next song is queued in the one playing.

Settings are one table in `app/ui/settings.blood`, with the Rust app's own keys and values. A new row there is enough for the page, its search, saving and the import.

## Keeping it smooth

The screen is 165 Hz and wired to the Intel GPU, so a frame has 6 ms.

- A layer the size of the window costs that GPU about 2 ms, seen or not. Draw nothing that something else covers, and nothing that is there but clear: use `hover_bg`, not a fill at zero opacity.
- The panes' shading is part of the background's pictures (`sky_pieces`), so no pane is laid over it.
- What moves far or often moves once a frame in `main.blood` (`glides`, `slides`). The toolkit's own springs move 120 times a second whatever the screen does.
- Desktop apps stay on the Intel GPU here: an open RTX blocks its detach before sleep. `noel-nvidia-run ytm-blood` uses the RTX.
- Offscreen times leave out the screen's pace. Check a real window too, with `omabox frames` at `2560x1440@165,scale=1.25`.

## Toolkit rules worth knowing

- A node with `on_drag` never gets its click: send it from `.End` when nothing moved. The node must stay in the tree until then, or the drag ends unheard.
- A layer over the whole window with `blocks_input` cuts off every key declared behind it, so a menu or sheet declares its own Escape, and only its outermost layer blocks.
- Fonts have no fallback. `face_for` picks a face by script, and `font_file` the weights the system has.

## Setting up a machine

1. Install Blood 0.0.23 in `~/.blood`.
2. Unpack a [wgpu-native](https://github.com/gfx-rs/wgpu-native/releases) release (v29) in `~/.local/wgpu-native`.
3. Install clang, `mpv`, `gdk-pixbuf2`, `libsecret`, `curl`, `sqlite` and Noto fonts.
4. Run `../ops blood`.
