# Port to Blood

Goal: the Rust app's interface and behaviour in Blood, with a faster interface and quicker builds. Both stay installed to compare.

## Decisions

- **[chosen]** System libraries for the engine: interface, state and YouTube logic in Blood, with libcurl, libmpv, libsecret and D-Bus behind a small C library that is rarely rebuilt.
- **[chosen]** SQLite (WAL) on disk with pages in memory on top. Every page shows what was kept and refreshes behind it.
- Intel GPU by default, as the desktop is set up.

## Not ported yet

- Search suggestions, command palette, undo, mini player, song info, account menu
- Downloads, playlist editing, transfer, find, sort and selection in lists
- Dragging songs in the queue, resizing the sidebar and the queue
- Equalizer, tempo, crossfade, visualizer and sound-reactive background
- Song or video switch, casting, Listen together, recognizing songs
- Themes, most settings, lyrics romanization and translation, scrobbling, Discord
- The mouse's back button, which the toolkit doesn't report

## Not tested against the account

Likes, dislikes, pins and adding to a playlist are written but were only run read-only.
