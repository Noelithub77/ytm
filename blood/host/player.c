// Two mpv players: one for the song, the other for the song before while they crossfade.
#include "host.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <locale.h>
#include <mpv/client.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    mpv_handle *mpv;
    pthread_t thread;
    int paused, idle;
    // mpv's number for the song asked for, which comes with its answer, and whether it has begun
    // loading: what's told before is about the song before.
    uint64_t token;
    int64_t entry;
    int begun;
} Player;

static Player players[2];
static int cur, started, leaving; // `leaving`: the other one is on its way out
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static PlayerState st;
static double at; // monotonic seconds when `st.position` was right
static double speed = 1;
static uint64_t next_generation; // queued behind this song, 0: none
static int64_t next_entry;
static uint64_t tokens;
static double next_gain, sleep_at;
// Pausing fades out and playing fades in: how loud now, and where that's going.
static double level = 100, faded = 1, fade_to = 1, fade_step = 0.05;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void settle(void) { st.playing = !players[cur].paused && !players[cur].idle && !st.loading; }

static void flag(int p, const char *name, int v) { mpv_set_property_async(players[p].mpv, 0, name, MPV_FORMAT_FLAG, &v); }
static void number(const char *name, double v) { for (int i = 0; i < 2; i++) mpv_set_property_async(players[i].mpv, 0, name, MPV_FORMAT_DOUBLE, &v); }
static void ask(int p, const char **cmd) { mpv_command_async(players[p].mpv, 0, cmd); }
static void load(int p, uint64_t token, const char *url, const char *how, const char *opts) {
    char *v[] = { "loadfile", (char *)url, (char *)how, "-1", (char *)opts };
    mpv_node a[5], cmd = { .format = MPV_FORMAT_NODE_ARRAY };
    mpv_node_list l = { .num = 5, .values = a };
    for (int i = 0; i < 5; i++) a[i] = (mpv_node){ .u.string = v[i], .format = MPV_FORMAT_STRING };
    cmd.u.list = &l;
    mpv_command_node_async(players[p].mpv, token, &cmd);
}
static int64_t entry_of(const mpv_node *n) {
    if (n->format == MPV_FORMAT_NODE_MAP) for (int i = 0; i < n->u.list->num; i++)
        if (!strcmp(n->u.list->keys[i], "playlist_entry_id")) return n->u.list->values[i].u.int64;
    return -1;
}

// With the lock held: the song before stops at once.
static void leave(void) {
    if (!leaving) return;
    leaving = 0;
    ask(!cur, (const char *[]){ "stop", NULL });
    dsp_ramp(cur, -1, 1, 0.05f);
}

// A step of the fades; whether there's more of it.
static int fade(void) {
    pthread_mutex_lock(&mu);
    double was = faded, left = sleep_at ? sleep_at - now() : 0;
    int slept = 0;
    if (sleep_at && left <= 0) { sleep_at = 0; st.slept = 1; faded = fade_to = 0; slept = 1; }
    else if (faded < fade_to) faded = faded + fade_step > fade_to ? fade_to : faded + fade_step;
    else if (faded > fade_to) faded = faded - fade_step < fade_to ? fade_to : faded - fade_step;
    double v = level * faded;
    // The sleep timer's last 20 seconds. mpv's volume is a cube, so this sounds even.
    if (sleep_at && left < 20) v *= left / 20;
    int silent = faded <= 0, more = faded != fade_to || (sleep_at && left < 20);
    if (leaving && dsp_ramped(!cur)) leave();
    more |= leaving;
    pthread_mutex_unlock(&mu);
    if (was != faded || more || slept) {
        number("volume", v);
        if (silent) for (int i = 0; i < 2; i++) flag(i, "pause", 1);
    }
    if (slept) ytmh_wake();
    return more;
}

static double nap(void) {
    pthread_mutex_lock(&mu);
    double left = sleep_at ? sleep_at - now() - 20 : -1;
    pthread_mutex_unlock(&mu);
    return left < 0 ? -1 : left + 0.01;
}

static void *run(void *arg) {
    int me = (int)(intptr_t)arg, more = 0;
    Player *p = &players[me];
    for (;;) {
        mpv_event *e = mpv_wait_event(p->mpv, more ? 0.01 : me == 0 ? nap() : -1);
        // One of them does the fading for both.
        if (me == 0) more = fade();
        if (e->event_id == MPV_EVENT_SHUTDOWN) return NULL;
        int tell = 1;
        pthread_mutex_lock(&mu);
        int mine = me == cur;
        if (e->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property *q = e->data;
            if (q->format == MPV_FORMAT_FLAG && !strcmp(q->name, "pause")) p->paused = *(int *)q->data;
            else if (q->format == MPV_FORMAT_FLAG && !strcmp(q->name, "core-idle")) p->idle = *(int *)q->data;
            else if (!mine || !p->begun) tell = 0;
            else if (q->format == MPV_FORMAT_DOUBLE && !strcmp(q->name, "time-pos")) {
                // The UI carries the position on by itself between these.
                st.position = *(double *)q->data;
                at = now();
                tell = 0;
            } else if (q->format == MPV_FORMAT_DOUBLE && !strcmp(q->name, "duration")) st.duration = *(double *)q->data;
            else tell = 0;
        } else if (e->event_id == MPV_EVENT_COMMAND_REPLY) {
            // A load's: anything else is asked with no token.
            int64_t id = e->error < 0 ? -1 : entry_of(&((mpv_event_command *)e->data)->result);
            tell = 0;
            if (e->reply_userdata && e->reply_userdata == p->token) p->entry = id;
            else if (mine && e->reply_userdata && e->reply_userdata == next_generation) next_entry = id;
        } else if (e->event_id == MPV_EVENT_START_FILE) {
            int64_t id = ((mpv_event_start_file *)e->data)->playlist_entry_id;
            if (id == p->entry) p->begun = 1;
            else if (mine && p->begun && next_generation && id == next_entry) {
                // The queued song goes on from the last one by itself.
                st = (PlayerState){ .generation = next_generation, .slept = st.slept };
                next_generation = 0;
                p->entry = id;
                at = now();
                dsp_gain(me, next_gain);
            } else tell = 0;
        } else if (mine && p->begun && e->event_id == MPV_EVENT_PLAYBACK_RESTART) { st.loading = 0; at = now(); }
        else if (mine && e->event_id == MPV_EVENT_END_FILE && ((mpv_event_end_file *)e->data)->playlist_entry_id == p->entry) {
            mpv_event_end_file *f = e->data;
            if (f->reason == MPV_END_FILE_REASON_EOF) st.ended = !next_generation;
            else if (f->reason == MPV_END_FILE_REASON_ERROR) { st.failed = 1; st.loading = 0; }
            else tell = 0;
        } else tell = 0;
        settle();
        pthread_mutex_unlock(&mu);
        if (tell) ytmh_wake();
    }
}

static int open_player(int i, const char *self) {
    mpv_handle *m = players[i].mpv = mpv_create();
    char af[256];
    if (!m) return -1;
    players[i].paused = players[i].idle = 1;
    snprintf(af, sizeof af, "lavfi=[aformat=sample_fmts=fltp:channel_layouts=stereo,ladspa=file=%s:plugin=deck%d]", self, i);
    static const char *const OPTIONS[][2] = {
        { "vid", "no" }, { "idle", "yes" }, { "gapless-audio", "yes" }, { "prefetch-playlist", "yes" },
        { "audio-client-name", "YT Music" }, { "cache", "yes" }, { "demuxer-max-bytes", "24MiB" },
        { "demuxer-max-back-bytes", "8MiB" }, { "ytdl", "yes" }, { "ytdl-format", "bestaudio" },
        { "input-default-bindings", "no" },
    };
    for (size_t k = 0; k < sizeof OPTIONS / sizeof *OPTIONS; k++) mpv_set_option_string(m, OPTIONS[k][0], OPTIONS[k][1]);
    mpv_set_option_string(m, "af", af);
    const char *ao = getenv("YTM_AO"); // "null" for silent test runs
    if (ao) mpv_set_option_string(m, "ao", ao);
    if (mpv_initialize(m) < 0) return -1;
    mpv_observe_property(m, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 0, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(m, 0, "core-idle", MPV_FORMAT_FLAG);
    if (getenv("YTM_MPV_LOG")) mpv_set_property_string(m, "msg-level", "all=v"), mpv_set_property_string(m, "terminal", "yes");
    return pthread_create(&players[i].thread, NULL, run, (void *)(intptr_t)i);
}

int player_start(void) {
    setlocale(LC_NUMERIC, "C"); // libmpv refuses to start in any other
    dsp_start();
    // This library by its open file: by name, after an update, a running app would load the
    // new one as well, whose settings nobody has set.
    Dl_info self;
    char path[64];
    if (!dladdr((void *)player_start, &self)) return -1;
    int fd = open(self.dli_fname, O_RDONLY | O_CLOEXEC);
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    if (open_player(0, path) || open_player(1, path)) return -1;
    started = 1;
    return 0;
}

void player_stop(void) {
    if (!started) return;
    for (int i = 0; i < 2; i++) ask(i, (const char *[]){ "quit", NULL });
    for (int i = 0; i < 2; i++) { pthread_join(players[i].thread, NULL); mpv_destroy(players[i].mpv); }
}

void ytmh_play(const uint8_t *url, size_t n, uint64_t generation, double from, uint32_t hold, double gain, double secs) {
    char *u = host_dup(url, n), opts[64];
    pthread_mutex_lock(&mu);
    int over = secs > 0 && st.playing && !hold && *u && faded > 0;
    leave();
    if (over) {
        cur = !cur;
        leaving = 1;
        // The song before may be chained to this one, and mustn't go on to it.
        ask(!cur, (const char *[]){ "playlist-clear", NULL });
        dsp_ramp(!cur, -1, 0, (float)secs);
        dsp_ramp(cur, 0, 1, (float)secs);
    } else dsp_ramp(cur, -1, 1, 0);
    dsp_gain(cur, gain);
    st = (PlayerState){ .position = from, .generation = generation, .loading = 1 };
    next_generation = 0;
    at = now();
    settle();
    if (!over) { faded = fade_to = hold ? 0 : 1; }
    double v = level * faded;
    int me = cur;
    // Generations are the UI's and small; these are told apart by the top bit.
    uint64_t token = players[me].token = ++tokens | 1ull << 63;
    players[me].begun = 0;
    players[me].entry = -1;
    pthread_mutex_unlock(&mu);
    number("volume", v);
    snprintf(opts, sizeof opts, "start=%.3f", from);
    flag(me, "pause", hold != 0);
    if (*u) load(me, token, u, "replace", opts);
    else ask(me, (const char *[]){ "stop", NULL });
    if (over) mpv_wakeup(players[0].mpv);
    free(u);
}

void ytmh_queue(const uint8_t *url, size_t n, uint64_t generation, double gain) {
    char *u = host_dup(url, n);
    pthread_mutex_lock(&mu);
    int me = cur;
    next_generation = *u ? generation : 0;
    next_gain = gain;
    next_entry = -1;
    pthread_mutex_unlock(&mu);
    ask(me, (const char *[]){ "playlist-clear", NULL }); // all but the song playing
    if (*u) load(me, generation, u, "append", "start=0");
    free(u);
}

void ytmh_gain(double gain) { pthread_mutex_lock(&mu); dsp_gain(cur, gain); pthread_mutex_unlock(&mu); }

void ytmh_pause(uint32_t p, uint32_t ms) {
    pthread_mutex_lock(&mu);
    fade_to = p ? 0 : 1;
    fade_step = ms < 10 ? 1 : 10.0 / ms;
    int me = cur, both = leaving;
    if (!p) st.slept = 0;
    pthread_mutex_unlock(&mu);
    if (!p) { flag(me, "pause", 0); if (both) flag(!me, "pause", 0); }
    mpv_wakeup(players[0].mpv);
}

void ytmh_sleep(double seconds) {
    pthread_mutex_lock(&mu);
    sleep_at = seconds > 0 ? now() + seconds : 0;
    double v = level * faded;
    pthread_mutex_unlock(&mu);
    number("volume", v);
    mpv_wakeup(players[0].mpv);
}

void ytmh_seek(double s) {
    char t[32];
    snprintf(t, sizeof t, "%.3f", s);
    pthread_mutex_lock(&mu);
    leave();
    st.position = s;
    at = now();
    int me = cur;
    pthread_mutex_unlock(&mu);
    ask(me, (const char *[]){ "seek", t, "absolute+exact", NULL });
}

void ytmh_volume(double v) {
    pthread_mutex_lock(&mu);
    level = v;
    v *= faded;
    pthread_mutex_unlock(&mu);
    number("volume", v);
}

void ytmh_tempo(double s, double pitch, uint32_t keep) {
    pthread_mutex_lock(&mu);
    speed = s;
    pthread_mutex_unlock(&mu);
    // Sped up as a tape would be, the pitch goes with it: so that is asked for as pitch.
    number("pitch", keep ? pitch : pitch * s);
    number("speed", s);
}

uint64_t ytmh_outputs(uint8_t *out, size_t n) {
    char *s = mpv_get_property_string(players[0].mpv, "audio-device-list");
    size_t len = s ? strlen(s) : 0;
    if (len > n) len = 0;
    if (len) memcpy(out, s, len);
    mpv_free(s);
    return len;
}

void ytmh_output(const uint8_t *name, size_t n) {
    char *s = host_dup(name, n);
    for (int i = 0; i < 2; i++) mpv_set_property_async(players[i].mpv, 0, "audio-device", MPV_FORMAT_STRING, &(char *){ *s ? s : "auto" });
    free(s);
}

void ytmh_player(PlayerState *out) {
    pthread_mutex_lock(&mu);
    *out = st;
    if (st.playing) out->position += (now() - at) * speed;
    if (out->duration > 0 && out->position > out->duration) out->position = out->duration;
    out->quiet_ms = st.playing ? dsp_quiet_ms(cur) : 0;
    pthread_mutex_unlock(&mu);
}
