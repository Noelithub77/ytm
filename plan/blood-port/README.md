# Port to Blood

Goal: the Rust app's interface and behaviour in Blood, with a faster interface and quicker builds. Done: the Blood app is the main one, `ytm`, and the Rust one was uninstalled on 31 December 2026. Its code stays in the repository as a reference.

## Decisions

- **[chosen]** System libraries for the engine: interface, state and YouTube logic in Blood, with libcurl, libmpv, libsecret and D-Bus behind a small C library that is rarely rebuilt.
- **[chosen]** SQLite (WAL) on disk with pages in memory on top. Every page shows what was kept and refreshes behind it.
- Intel GPU by default, as the desktop is set up.

## Not ported

Noel doesn't need these (27 December 2026): the port is complete without them.

| What | Rust code it stands on |
| --- | --- |
| Playlist transfer (Spotify and others) | `transfer/`, about 2,500 lines |
| Casting (Chromecast, AirPlay) | `chromecast.rs`, `airplay/`, about 3,000 |
| Listen together | `jam.rs`, `ui/jam.rs`, about 1,800 |
| Light mode, accent, font and size choices, the 29 other themes | `theme.rs`, `preset.rs`, `assets/themes/` |
| Uploads, animation speed, NetEase lyrics, a folder for each downloaded list, 256 kbps audio | |
| Mouse and touch: middle-click autoscroll, A-B repeat, swiping the player bar | `ui/autoscroll.rs`, `ui/ab_loop.rs`, `ui/bar_swipe.rs` |
| Ratings: safe liked songs (hold to remove), dim disliked songs, dislike skips | `ui/ratings.rs` |
| Settings: page zoom, open when you sign in, proxy, clear cache, Restricted Mode, app icons, flat background, frosted glass, playlist collaborators | `proxy.rs`, `autostart.rs`, `appicon.rs`, `ui/dialogs.rs` |
| The 20 languages besides English, Stream Deck, shortcuts of the app's own that work system-wide | `locales/`, `remote.rs`, `hotkeys.rs` |

The mouse's side buttons aren't reported by the toolkit. Last.fm needs an API key at build, which this machine's Rust build doesn't have either.

## Different on purpose

- "Download liked songs" starts off: with both apps installed each would save every new like.
- Ctrl+Q is "close the window" to the toolkit, so with "Keep playing when closed" on it goes to the tray, whose menu quits.

## Not tested against the account

Likes, dislikes, pins, subscriptions, saving, comments, switching channels, and making, changing, ordering and deleting playlists are written but were only run read-only. ListenBrainz has not been run with a real token.
