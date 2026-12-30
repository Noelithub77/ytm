// The desktop side of the Blood app: network (libcurl), pictures (gdk-pixbuf), sound
// (libmpv, dsp.c), the saved sign-in (libsecret) and desktop controls (sd-bus, a Unix socket).
// Every call returns at once unless it says it waits; work runs on threads of this library.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Flat for Blood's FFI (`@repr(C)` in app/host.blood). Keep the two in step.
typedef struct {
    uint32_t kind;   // HOST_* below; 0: nothing waiting
    uint32_t status; // HTTP status, or 0 when the request never got an answer
    uint64_t id;     // the caller's own number for the request
    uint64_t len;    // bytes the matching *_take copies
    uint32_t w, h;   // pictures: their size
    uint32_t color;  // pictures: 0xRRGGBB, the average of their most vivid pixels
    uint32_t extra_len; // replies: bytes of Set-Cookie lines after the body
} HostEvent;

enum { HOST_REPLY = 1, HOST_IMAGE = 2, HOST_ASK = 3 };

typedef struct {
    double position, duration;
    uint64_t generation; // of the song playing: a queued one's once it has started by itself
    uint32_t playing;    // sound is coming out (not paused, not loading)
    uint32_t loading;
    uint32_t ended;      // the song played to its end
    uint32_t failed;     // it couldn't be played
    uint32_t quiet_ms;   // how long it has been silent
    uint32_t slept;      // the sleep timer paused it
} PlayerState;

int32_t ytmh_start(void);
void ytmh_stop(void);
uint64_t ytmh_rust_file(const uint8_t *name, size_t n, uint8_t *out, size_t cap); uint64_t ytmh_gpu_us(void);
int32_t ytmh_readable(const uint8_t *path, size_t n);
uint64_t ytmh_work(void);
uint64_t ytmh_cpu_us(void); // this thread's own work so far, for timing frames
int32_t ytmh_wake_fd(void); // readable whenever the UI has something to look at
void ytmh_wake(void);
void ytmh_wake_clear(void);

// The desktop's slower jobs (chores.c).
void ytmh_card(const uint8_t *json, size_t n); // Discord's activity; empty takes it down
void ytmh_notify(const uint8_t *song, size_t n); // title, artist and cover address, split by \x1f
void ytmh_awake(uint32_t level); // 1: no sleep, 2: the screen stays on too, 0: neither
void ytmh_open(const uint8_t *url, size_t n); // in the browser

// Network. `head` is header lines split by \n; an empty body means GET.
void ytmh_request(uint64_t id, const uint8_t *url, size_t url_n, const uint8_t *head, size_t head_n,
                  const uint8_t *body, size_t body_n, uint32_t timeout_ms);
int32_t ytmh_reply_wait(HostEvent *out);          // waits; 0 once stopped
// Downloads a song and tags it; answers with the path it got. Fields split by \x1f: fetch.c.
void ytmh_fetch(uint64_t id, const uint8_t *fields, size_t n);
int32_t ytmh_remove(const uint8_t *path, size_t n);
void ytmh_browser_check(uint64_t id); // Better Lyrics' own page in a web view, by the Rust app; its answer comes as a reply
void ytmh_sign_in(uint64_t id); // the same for the Google sign-in window: "cookie …"
// Listens to what the computer plays and asks Shazam what it is (listen.c). The reply is
// Shazam's JSON, "" for no match, "cancelled", or "failed …". `skip_ms`: how much to leave out first.
void ytmh_listen(uint64_t id, uint32_t skip_ms);
void ytmh_listen_stop(void);
uint32_t ytmh_listening(float *bars, size_t n); // 24 bars of what it hears; LISTEN_*
enum { LISTEN_OFF, LISTEN_WAITS, LISTEN_HEARS, LISTEN_ASKS };
void ytmh_ask(void); // makes reply_wait return HOST_ASK: the UI has something for the worker
uint64_t ytmh_reply_take(uint8_t *out, size_t n); // the reply just waited for

// Pictures: from the disk cache or the network, cropped square and scaled to px by px.
void ytmh_image(uint64_t id, const uint8_t *url, size_t url_n, uint32_t px);
int32_t ytmh_image_next(HostEvent *out);
uint64_t ytmh_image_take(uint8_t *out, size_t n);
// px 0: the cover becomes the moving background, and the event's color is its accent.
int32_t ytmh_sky(uint8_t *out, size_t n, uint32_t w, uint32_t h, int32_t moving, uint32_t piece, const float *at, size_t at_n);

// Sound. `gain` is the song's own level in dB. With `fade` seconds the song before, still
// playing, goes down as this one comes up.
void ytmh_play(const uint8_t *url, size_t n, uint64_t generation, double at, uint32_t paused, double gain, double fade);
// The song to go on with when this one ends, without a gap; an empty url takes it back.
void ytmh_queue(const uint8_t *url, size_t n, uint64_t generation, double gain);
void ytmh_gain(double gain);
void ytmh_pause(uint32_t paused, uint32_t fade_ms);
void ytmh_seek(double seconds);
void ytmh_volume(double percent);
void ytmh_tempo(double speed, double pitch, uint32_t keep_pitch);
void ytmh_player(PlayerState *out);
void ytmh_sleep(double seconds); // pauses after that long, fading out at the end; 0 calls it off
uint64_t ytmh_outputs(uint8_t *out, size_t n); // mpv's audio-device-list, as JSON
void ytmh_output(const uint8_t *name, size_t n);
void ytmh_eq(const float *sliders, size_t sn, uint32_t on, uint32_t no_clip);
void ytmh_eq_curve(const float *sliders, size_t sn, float *out, size_t n);
void ytmh_stereo(uint32_t crossfeed, uint32_t mono, float balance); // crossfeed 0 to 3, balance -1 to 1
void ytmh_reverb(float amount, uint32_t room); // 0 to 1; a room, a hall or a big hall
void ytmh_bars_on(uint32_t bars, uint32_t pulse); // the visualizer's, and the background's
void ytmh_bars(float *out, size_t n); // 24 bars from 0 to 1, then how loud it is

// Under the Rust app's own keyring entries: 0 the sign-in, 1 ListenBrainz (saving nothing
// removes that one).
uint64_t ytmh_secret_load(uint32_t which, uint8_t *out, size_t n); // waits
int32_t ytmh_secret_save(uint32_t which, const uint8_t *s, size_t n); // waits

// Desktop controls: commands in as JSON lines, state and lyrics out.
int32_t ytmh_command_next(uint8_t *out, size_t n);
void ytmh_publish(uint32_t which, const uint8_t *line, size_t n); // 0 state, 1 lyrics
void ytmh_media(const uint8_t *fields, size_t n, uint32_t playing, double position, double duration, double volume);
// Moving pictures, silent: `loop` for a cover's clip, else in time with the clock it's told.
// `size` is the new frame's width << 32 | height, or 0; `take` copies it out as RGBA.
void ytmh_video(const uint8_t *url, size_t n, uint32_t loop, uint32_t height);
void ytmh_video_clock(double position, uint32_t playing, double speed);
uint64_t ytmh_video_size(void);
int32_t ytmh_video_take(uint8_t *out, size_t n, uint32_t glow); // `glow`: the background follows it
void sky_light(const uint8_t *rgbx, size_t stride, uint32_t w, uint32_t h);
void ytmh_window_small(uint32_t on, uint32_t w, uint32_t h); // to the mini player's size and back (Hyprland)
void window_focus(void);
void video_stop(void);
const char *host_gpu(void); // its /dev/dri node, or ""
char **host_env(void);      // for programs started from here
void ytmh_tray(uint32_t on, uint32_t playing, uint32_t shown, const uint8_t *song, size_t n);
void tray_stop(void);
int32_t ytmh_claim(const uint8_t *address, size_t n); // before `start`: 0 when a running copy was told instead
int32_t ytmh_owns_desktop(void); // this app, not the Rust one, has the socket and media keys

// The disk cache. `get` returns the length even when it didn't fit; an empty body deletes.
uint64_t ytmh_store_get(const uint8_t *key, size_t key_n, uint8_t *out, size_t n);
int32_t ytmh_store_put(const uint8_t *key, size_t key_n, const uint8_t *body, size_t n);
int64_t ytmh_store_age(const uint8_t *key, size_t key_n); // seconds, -1: not there

// Small things the standard library has no call for.
uint64_t ytmh_sha1_hex(const uint8_t *s, size_t n, uint8_t *out, size_t out_n);
uint64_t ytmh_sha256_hex(const uint8_t *s, size_t n, uint8_t *out, size_t out_n);
uint64_t ytmh_timezone(uint8_t *out, size_t n);
int32_t ytmh_utc_offset_minutes(void);

// Internal.
void shazam_spectrum(const float *in, float *out); // 2048 samples to 1025 squared strengths
uint8_t *shazam_signature(const float *samples, size_t n, size_t *len); // 16 kHz mono
char *shazam_ask(const float *samples, size_t n, long *status, long *wait_s, int (*cancelled)(void));
void net_answer(uint64_t id, uint32_t status, uint8_t *data, size_t n); // a reply from elsewhere; takes data
char *host_dup(const uint8_t *s, size_t n);
const char *host_data_dir(void);
int net_start(void);
void net_stop(void);
void sky_start(void);
uint32_t sky_cover(const uint8_t *rgba); // 64 by 64
int image_start(void);
void image_stop(void);
float dsp_pulse(void); // how loud it is, up to 0.5, when the background goes by it
void dsp_start(void);
void dsp_gain(int deck, double db);
void dsp_ramp(int deck, float from, float to, float secs); // from < 0: from where it is
int dsp_ramped(int deck);
uint32_t dsp_quiet_ms(int deck);
int player_start(void);
void player_stop(void);
int chores_start(void);
void chores_stop(void);
int desktop_start(void);
void desktop_stop(void);
void net_get_image(uint64_t id, char *url, uint32_t px, uint64_t cache_key); // frees url
void image_decode(uint64_t id, uint8_t *bytes, size_t n, uint32_t px, uint64_t cache_key);
int store_start(void);
void store_stop(void);
uint8_t *store_picture(uint64_t key, size_t *n); // caller frees
void store_put_picture(uint64_t key, const uint8_t *body, size_t n);
void desktop_command(const char *json);
