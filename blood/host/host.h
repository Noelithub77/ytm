// The desktop side of the Blood app: network (libcurl), pictures (gdk-pixbuf), sound
// (libmpv), the saved sign-in (libsecret) and desktop controls (sd-bus, a Unix socket).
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
    uint64_t generation; // of the last song loaded
    uint32_t playing;    // sound is coming out (not paused, not loading)
    uint32_t loading;
    uint32_t ended;      // the song played to its end
    uint32_t failed;     // it couldn't be played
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

// Network. `head` is header lines split by \n; an empty body means GET.
void ytmh_request(uint64_t id, const uint8_t *url, size_t url_n, const uint8_t *head, size_t head_n,
                  const uint8_t *body, size_t body_n, uint32_t timeout_ms);
int32_t ytmh_reply_wait(HostEvent *out);          // waits; 0 once stopped
void ytmh_ask(void); // makes reply_wait return HOST_ASK: the UI has something for the worker
uint64_t ytmh_reply_take(uint8_t *out, size_t n); // the reply just waited for

// Pictures: from the disk cache or the network, cropped square and scaled to px by px.
void ytmh_image(uint64_t id, const uint8_t *url, size_t url_n, uint32_t px);
int32_t ytmh_image_next(HostEvent *out);
uint64_t ytmh_image_take(uint8_t *out, size_t n);
// px 0: the cover becomes the moving background, and the event's color is its accent.
int32_t ytmh_sky(uint8_t *out, size_t n, uint32_t w, uint32_t h, int32_t moving, uint32_t piece, const float *at, size_t at_n);

// Sound.
void ytmh_play(const uint8_t *url, size_t n, uint64_t generation, double at, uint32_t paused);
void ytmh_pause(uint32_t paused);
void ytmh_seek(double seconds);
void ytmh_volume(double percent);
void ytmh_filter(const uint8_t *af, size_t n);
void ytmh_speed(double speed);
void ytmh_player(PlayerState *out);

// The sign-in, under the Rust app's own keyring entry.
uint64_t ytmh_secret_load(uint8_t *out, size_t n); // waits
int32_t ytmh_secret_save(const uint8_t *s, size_t n); // waits

// Desktop controls: commands in as JSON lines, state and lyrics out.
int32_t ytmh_command_next(uint8_t *out, size_t n);
void ytmh_publish(uint32_t which, const uint8_t *line, size_t n); // 0 state, 1 lyrics
void ytmh_media(const uint8_t *fields, size_t n, uint32_t playing, double position, double duration, double volume);
int32_t ytmh_owns_desktop(void); // this app, not the Rust one, has the socket and media keys

// The disk cache. `get` returns the length even when it didn't fit; an empty body deletes.
uint64_t ytmh_store_get(const uint8_t *key, size_t key_n, uint8_t *out, size_t n);
int32_t ytmh_store_put(const uint8_t *key, size_t key_n, const uint8_t *body, size_t n);
int64_t ytmh_store_age(const uint8_t *key, size_t key_n); // seconds, -1: not there

// Small things the standard library has no call for.
uint64_t ytmh_sha1_hex(const uint8_t *s, size_t n, uint8_t *out, size_t out_n);
uint64_t ytmh_timezone(uint8_t *out, size_t n);
int32_t ytmh_utc_offset_minutes(void);

// Internal.
char *host_dup(const uint8_t *s, size_t n);
const char *host_data_dir(void);
int net_start(void);
void net_stop(void);
void sky_start(void);
uint32_t sky_cover(const uint8_t *rgba); // 64 by 64
int image_start(void);
void image_stop(void);
int player_start(void);
void player_stop(void);
int desktop_start(void);
void desktop_stop(void);
void net_get_image(uint64_t id, char *url, uint32_t px, uint64_t cache_key); // frees url
void image_decode(uint64_t id, uint8_t *bytes, size_t n, uint32_t px, uint64_t cache_key);
int store_start(void);
void store_stop(void);
uint8_t *store_picture(uint64_t key, size_t *n); // caller frees
void store_put_picture(uint64_t key, const uint8_t *body, size_t n);
void desktop_command(const char *json);
