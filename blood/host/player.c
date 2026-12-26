#include "host.h"
#include <locale.h>
#include <mpv/client.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static mpv_handle *mpv;
static pthread_t thread;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static PlayerState st;
static double at; // monotonic seconds when `st.position` was right
static double speed = 1;
static int paused = 1, idle = 1, started;
// Pausing fades out and playing fades in, over 200 ms: how loud now, and where that's going.
static double level = 100, faded = 1, fade_to = 1;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void settle(void) { st.playing = !paused && !idle && !st.loading; }

static void flag(const char *name, int v) { mpv_set_property_async(mpv, 0, name, MPV_FORMAT_FLAG, &v); }
static void number(const char *name, double v) { mpv_set_property_async(mpv, 0, name, MPV_FORMAT_DOUBLE, &v); }

// A step of the fade; whether there's more of it.
static int fade(void) {
    pthread_mutex_lock(&mu);
    double was = faded;
    if (faded < fade_to) faded = faded + 0.05 > fade_to ? fade_to : faded + 0.05;
    else if (faded > fade_to) faded = faded - 0.05 < fade_to ? fade_to : faded - 0.05;
    double v = level * faded;
    int more = faded != fade_to, silent = faded <= 0;
    pthread_mutex_unlock(&mu);
    if (was != faded) { number("volume", v); if (silent) flag("pause", 1); }
    return more;
}

static void *run(void *_) {
    (void)_;
    int more = 0;
    for (;;) {
        mpv_event *e = mpv_wait_event(mpv, more ? 0.01 : -1);
        more = fade();
        if (e->event_id == MPV_EVENT_SHUTDOWN) return NULL;
        int tell = 1;
        pthread_mutex_lock(&mu);
        if (e->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property *p = e->data;
            if (p->format == MPV_FORMAT_DOUBLE && !strcmp(p->name, "time-pos")) {
                // The UI carries the position on by itself between these.
                st.position = *(double *)p->data;
                at = now();
                tell = 0;
            } else if (p->format == MPV_FORMAT_DOUBLE && !strcmp(p->name, "duration")) st.duration = *(double *)p->data;
            else if (p->format == MPV_FORMAT_FLAG && !strcmp(p->name, "pause")) paused = *(int *)p->data;
            else if (p->format == MPV_FORMAT_FLAG && !strcmp(p->name, "core-idle")) idle = *(int *)p->data;
            else tell = 0;
        } else if (e->event_id == MPV_EVENT_PLAYBACK_RESTART) { st.loading = 0; at = now(); }
        else if (e->event_id == MPV_EVENT_END_FILE) {
            mpv_event_end_file *f = e->data;
            if (f->reason == MPV_END_FILE_REASON_EOF) st.ended = 1;
            else if (f->reason == MPV_END_FILE_REASON_ERROR) { st.failed = 1; st.loading = 0; }
            else tell = 0;
        } else tell = 0;
        settle();
        pthread_mutex_unlock(&mu);
        if (tell) ytmh_wake();
    }
}

int player_start(void) {
    setlocale(LC_NUMERIC, "C"); // libmpv refuses to start in any other
    mpv = mpv_create();
    if (!mpv) return -1;
    mpv_set_option_string(mpv, "vid", "no");
    mpv_set_option_string(mpv, "idle", "yes");
    mpv_set_option_string(mpv, "gapless-audio", "yes");
    mpv_set_option_string(mpv, "audio-client-name", "YT Music");
    mpv_set_option_string(mpv, "cache", "yes");
    mpv_set_option_string(mpv, "demuxer-max-bytes", "24MiB");
    mpv_set_option_string(mpv, "demuxer-max-back-bytes", "8MiB");
    mpv_set_option_string(mpv, "ytdl", "yes");
    mpv_set_option_string(mpv, "ytdl-format", "bestaudio");
    mpv_set_option_string(mpv, "input-default-bindings", "no");
    const char *ao = getenv("YTM_AO"); // "null" for silent test runs
    if (ao) mpv_set_option_string(mpv, "ao", ao);
    if (mpv_initialize(mpv) < 0) return -1;
    mpv_observe_property(mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv, 0, "core-idle", MPV_FORMAT_FLAG);
    started = !pthread_create(&thread, NULL, run, NULL);
    return started ? 0 : -1;
}

void player_stop(void) {
    if (!started) return;
    mpv_command_async(mpv, 0, (const char *[]){ "quit", NULL });
    pthread_join(thread, NULL);
    mpv_destroy(mpv);
}

void ytmh_play(const uint8_t *url, size_t n, uint64_t generation, double from, uint32_t hold) {
    char *u = host_dup(url, n), opts[64];
    pthread_mutex_lock(&mu);
    st = (PlayerState){ .position = from, .generation = generation, .loading = 1 };
    at = now();
    settle();
    faded = fade_to = hold ? 0 : 1;
    double v = level * faded;
    pthread_mutex_unlock(&mu);
    number("volume", v);
    snprintf(opts, sizeof opts, "start=%.3f", from);
    flag("pause", hold != 0);
    if (*u) mpv_command_async(mpv, 0, (const char *[]){ "loadfile", u, "replace", "-1", opts, NULL });
    else mpv_command_async(mpv, 0, (const char *[]){ "stop", NULL });
    free(u);
}
void ytmh_pause(uint32_t p) {
    pthread_mutex_lock(&mu);
    fade_to = p ? 0 : 1;
    pthread_mutex_unlock(&mu);
    if (!p) flag("pause", 0);
    mpv_wakeup(mpv);
}
void ytmh_seek(double s) {
    char t[32];
    snprintf(t, sizeof t, "%.3f", s);
    pthread_mutex_lock(&mu);
    st.position = s;
    at = now();
    pthread_mutex_unlock(&mu);
    mpv_command_async(mpv, 0, (const char *[]){ "seek", t, "absolute+exact", NULL });
}
void ytmh_volume(double v) {
    pthread_mutex_lock(&mu);
    level = v;
    v *= faded;
    pthread_mutex_unlock(&mu);
    number("volume", v);
}
void ytmh_speed(double v) { speed = v; number("speed", v); }
void ytmh_filter(const uint8_t *af, size_t n) {
    char *s = host_dup(af, n);
    mpv_set_property_async(mpv, 0, "af", MPV_FORMAT_STRING, &s);
    free(s);
}
void ytmh_player(PlayerState *out) {
    pthread_mutex_lock(&mu);
    *out = st;
    if (st.playing) out->position += (now() - at) * speed;
    if (out->duration > 0 && out->position > out->duration) out->position = out->duration;
    pthread_mutex_unlock(&mu);
}
