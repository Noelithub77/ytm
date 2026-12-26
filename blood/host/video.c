// Moving pictures: a song's music video, in time with the sound, and covers that move. A second,
// silent mpv decodes them (on the GPU where it can) and hands over finished frames.
#include "host.h"
#include <mpv/client.h>
#include <mpv/render.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stir;
static pthread_t thread;
static int up, stopping, due, fresh, looped, asked;
static char *want; // the next address, "" for none; NULL: no news
static uint32_t tallest = 720;
static double at = 0, at_when = 0, pace = 1;
static int playing;
static uint8_t *front, *back;
static size_t room;
static uint32_t fw, fh;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void on_update(void *_) { (void)_; pthread_mutex_lock(&mu); due = 1; pthread_cond_signal(&stir); pthread_mutex_unlock(&mu); }
static void on_event(void *_) { (void)_; pthread_mutex_lock(&mu); asked = 1; pthread_cond_signal(&stir); pthread_mutex_unlock(&mu); }

static void draw(mpv_handle *m, mpv_render_context *r) {
    int64_t w = 0, h = 0;
    if (mpv_get_property(m, "dwidth", MPV_FORMAT_INT64, &w) < 0 || mpv_get_property(m, "dheight", MPV_FORMAT_INT64, &h) < 0 || w < 2 || h < 2) w = h = 0;
    if (h > tallest) { w = w * tallest / h; h = tallest; }
    w &= ~1; h &= ~1;
    if (!w || !h) { int skip = 1; mpv_render_context_render(r, (mpv_render_param[]){ { MPV_RENDER_PARAM_SKIP_RENDERING, &skip }, { 0, NULL } }); return; }
    // Rows start on 64 bytes, as mpv likes them; the copy out drops the rest.
    size_t stride = ((size_t)w * 4 + 63) & ~(size_t)63, n = stride * (size_t)h;
    if (n > room) {
        pthread_mutex_lock(&mu);
        free(front); free(back);
        front = aligned_alloc(64, n); back = aligned_alloc(64, n);
        room = n; fresh = 0;
        pthread_mutex_unlock(&mu);
    }
    int size[2] = { (int)w, (int)h }, block = 0;
    if (mpv_render_context_render(r, (mpv_render_param[]){ { MPV_RENDER_PARAM_SW_SIZE, size }, { MPV_RENDER_PARAM_SW_FORMAT, "rgb0" }, { MPV_RENDER_PARAM_SW_STRIDE, &stride }, { MPV_RENDER_PARAM_SW_POINTER, back }, { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block }, { 0, NULL } }) < 0) return;
    pthread_mutex_lock(&mu);
    uint8_t *was = front; front = back; back = was;
    fw = (uint32_t)w; fh = (uint32_t)h;
    // What was still coming when it was turned off isn't shown.
    if (!want) fresh = 1;
    pthread_mutex_unlock(&mu);
    ytmh_wake();
}

// Keeps the picture with the sound: small differences are run off, large ones jumped.
static void keep_time(mpv_handle *m) {
    pthread_mutex_lock(&mu);
    double p = pace, to = at + (playing ? (now() - at_when) * pace : 0), have = 0;
    int go = playing, l = looped;
    pthread_mutex_unlock(&mu);
    int hold = !go;
    static int held = -1;
    static double ran = -1;
    if (hold != held) { mpv_set_property(m, "pause", MPV_FORMAT_FLAG, &hold); held = hold; }
    if (l) p = 1;
    else if (mpv_get_property(m, "time-pos", MPV_FORMAT_DOUBLE, &have) >= 0) {
        int busy = 0;
        mpv_get_property(m, "seeking", MPV_FORMAT_FLAG, &busy);
        double off = have - to;
        if (!busy && (off > 1 || off < -1 || (!go && (off > 0.1 || off < -0.1)))) {
            char s[32];
            snprintf(s, sizeof s, "%.3f", to);
            mpv_command_async(m, 0, (const char *[]){ "seek", s, "absolute+exact", NULL });
        } else if (off > 0.03 || off < -0.03) { double k = off * 0.6; p *= 1 - (k > 0.15 ? 0.15 : k < -0.15 ? -0.15 : k); }
    }
    if (p != ran) { mpv_set_property(m, "speed", MPV_FORMAT_DOUBLE, &p); ran = p; }
}

static void choose_gpu(mpv_handle *m) {
    const char *path = host_gpu();
    if (!*path) return;
    mpv_set_option_string(m, "vaapi-device", path);
    mpv_set_option_string(m, "hwdec", "vaapi-copy");
}

static void *run(void *_) {
    (void)_;
    mpv_handle *m = mpv_create();
    if (!m) return NULL;
    static const char *const set[][2] = {
        { "config", "no" }, { "terminal", "no" }, { "vo", "libmpv" }, { "aid", "no" }, { "sid", "no" }, { "keep-open", "yes" },
        { "video-timing-offset", "0" }, { "osd-level", "0" }, { "cache", "yes" }, { "demuxer-max-bytes", "12MiB" }, { "demuxer-max-back-bytes", "12MiB" },
        { "vd-lavc-threads", "2" }, { "sws-fast", "yes" }, { "sws-scaler", "bilinear" }, { "hls-bitrate", "3000000" }, { "ytdl", "no" }, { "load-scripts", "no" }, { "input-default-bindings", "no" },
        { "user-agent", "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15" },
    };
    for (size_t i = 0; i < sizeof set / sizeof *set; i++) mpv_set_option_string(m, set[i][0], set[i][1]);
    choose_gpu(m);
    if (getenv("YTM_VIDEO_LOG")) mpv_set_option_string(m, "terminal", "yes");
    mpv_render_context *r = NULL;
    if (mpv_initialize(m) < 0 || mpv_render_context_create(&r, m, (mpv_render_param[]){ { MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_SW }, { 0, NULL } }) < 0) { mpv_terminate_destroy(m); return NULL; }
    mpv_render_context_set_update_callback(r, on_update, NULL);
    mpv_set_wakeup_callback(m, on_event, NULL);
    int on = 0;
    for (;;) {
        pthread_mutex_lock(&mu);
        if (!stopping && !due && !asked && !want) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            t.tv_nsec += 200000000;
            if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
            if (on) pthread_cond_timedwait(&stir, &mu, &t); else pthread_cond_wait(&stir, &mu);
        }
        int out = stopping, frame = due;
        char *url = want;
        want = NULL;
        due = asked = 0;
        double from = looped ? 0 : at;
        int l = looped;
        pthread_mutex_unlock(&mu);
        if (out) { free(url); break; }
        if (url && !*url) { mpv_command(m, (const char *[]){ "stop", NULL }); on = 0; }
        else if (url) {
            char s[32];
            snprintf(s, sizeof s, "%.3f", from);
            mpv_set_property_string(m, "start", s);
            mpv_set_property_string(m, "loop-file", l ? "inf" : "no");
            mpv_command(m, (const char *[]){ "loadfile", url, NULL });
            on = 1;
        }
        free(url);
        for (mpv_event *e; (e = mpv_wait_event(m, 0))->event_id != MPV_EVENT_NONE;)
            if (e->event_id == MPV_EVENT_END_FILE && ((mpv_event_end_file *)e->data)->reason == MPV_END_FILE_REASON_ERROR) fprintf(stderr, "video: %s\n", mpv_error_string(((mpv_event_end_file *)e->data)->error));
        if (frame && (mpv_render_context_update(r) & MPV_RENDER_UPDATE_FRAME)) draw(m, r);
        if (on) keep_time(m);
    }
    mpv_render_context_free(r);
    mpv_terminate_destroy(m);
    return NULL;
}

void ytmh_video(const uint8_t *url, size_t n, uint32_t loop, uint32_t height) {
    pthread_mutex_lock(&mu);
    if (!up && n) {
        pthread_condattr_t c;
        pthread_condattr_init(&c);
        pthread_condattr_setclock(&c, CLOCK_MONOTONIC);
        pthread_cond_init(&stir, &c);
        up = !pthread_create(&thread, NULL, run, NULL);
    }
    if (up) {
        free(want);
        want = host_dup(url, n);
        looped = (int)loop;
        tallest = height ? height : 720;
        fresh = 0;
        pthread_cond_signal(&stir);
    }
    pthread_mutex_unlock(&mu);
}

void ytmh_video_clock(double position, uint32_t is_playing, double speed) {
    pthread_mutex_lock(&mu);
    at = position; at_when = now(); pace = speed; playing = (int)is_playing;
    pthread_mutex_unlock(&mu);
}

// A new frame's width in the high half and height in the low one, or 0.
uint64_t ytmh_video_size(void) {
    pthread_mutex_lock(&mu);
    uint64_t s = fresh ? (uint64_t)fw << 32 | fh : 0;
    pthread_mutex_unlock(&mu);
    return s;
}
int32_t ytmh_video_take(uint8_t *out, size_t n, uint32_t glow) {
    static double lit;
    pthread_mutex_lock(&mu);
    size_t row = (size_t)fw * 4, stride = (row + 63) & ~(size_t)63;
    int ok = fresh && n == row * fh;
    for (size_t y = 0; ok && y < fh; y++) {
        const uint32_t *s = (const uint32_t *)(const void *)(front + y * stride);
        uint8_t *d = out + y * row;
        for (size_t x = 0; x < fw; x++) { uint32_t p = s[x] | 0xFF000000u; memcpy(d + x * 4, &p, 4); }
    }
    // As long as the background takes to go from one picture to the next.
    if (ok && glow && now() - lit > 1.5) { lit = now(); sky_light(front, stride, fw, fh); }
    fresh = 0;
    pthread_mutex_unlock(&mu);
    return ok;
}

void video_stop(void) {
    if (!up) return;
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_cond_signal(&stir);
    pthread_mutex_unlock(&mu);
    pthread_join(thread, NULL);
    up = 0;
}
