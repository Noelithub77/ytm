// Small jobs for the desktop that may take their time, on a thread of their own: Discord's
// "Listening to" card, song notifications, keeping the computer awake, and opening links.
#include "host.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>


#define DISCORD_APP "1521756469433991299"
#define RETRY 15

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static int started, stopping;
static char *card, *note; // what Discord should show ("" for nothing), and a song to tell of
static int card_new, awake, awake_new;

static time_t secs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }

// ---- Discord: frames of an opcode, a length and JSON over its socket

static int discord = -1;

static int say(uint32_t op, const char *json) {
    uint32_t n = (uint32_t)strlen(json), head[2] = { op, n };
    return send(discord, head, 8, MSG_NOSIGNAL) == 8 && send(discord, json, n, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}
static int hear(void) { // its answer, which must be read or the pipe fills
    uint32_t head[2];
    char buf[4096];
    if (recv(discord, head, 8, MSG_WAITALL) != 8 || head[1] > 1u << 20) return -1;
    int refused = 0;
    for (uint32_t left = head[1]; left;) {
        ssize_t k = recv(discord, buf, left < sizeof buf - 1 ? left : sizeof buf - 1, 0);
        if (k <= 0) return -1;
        buf[k] = 0;
        if (left == head[1] && strstr(buf, "\"evt\":\"ERROR\"")) { refused = 1; fprintf(stderr, "Discord: %.300s\n", buf); }
        left -= (uint32_t)k;
    }
    return head[0] == 2 ? -1 : refused; // 2: it's closing
}
static void hang_up(void) { if (discord >= 0) close(discord); discord = -1; }

static int reach_discord(void) {
    static const char *const in[] = { "", "app/com.discordapp.Discord/", ".flatpak/com.discordapp.Discord/xdg-run/", "app/dev.vencord.Vesktop/", ".flatpak/dev.vencord.Vesktop/xdg-run/", "snap.discord/" };
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir) return -1;
    struct timeval wait = { .tv_sec = 3 };
    for (size_t k = 0; k < sizeof in / sizeof *in; k++) for (int i = 0; i < 10; i++) {
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        if (snprintf(a.sun_path, sizeof a.sun_path, "%s/%sdiscord-ipc-%d", dir, in[k], i) >= (int)sizeof a.sun_path) continue;
        discord = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        setsockopt(discord, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
        setsockopt(discord, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait);
        if (!connect(discord, (struct sockaddr *)&a, sizeof a) && !say(0, "{\"v\":1,\"client_id\":\"" DISCORD_APP "\"}") && hear() >= 0) return 0;
        hang_up();
    }
    return -1;
}

static int show_card(const char *json) {
    if (discord < 0 && reach_discord()) return -1;
    static unsigned nonce;
    size_t n = strlen(json) + 200;
    char *s = malloc(n);
    snprintf(s, n, "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\",\"args\":{\"pid\":%d,\"activity\":%s}}", ++nonce, (int)getpid(), *json ? json : "null");
    int bad = say(1, s) || hear() < 0;
    free(s);
    if (bad) hang_up();
    return bad;
}

// ---- The session bus

static sd_bus *bus;
static char hold[256]; // the portal's request that keeps the computer awake

static void stay_awake(int level) { // 1: no sleep; 2: the screen stays on too
    char was[256];
    memcpy(was, hold, sizeof was);
    *hold = 0;
    if (level) {
        sd_bus_message *r = NULL;
        const char *path;
        if (sd_bus_call_method(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Inhibit", "Inhibit", NULL, &r,
                "sua{sv}", "", level > 1 ? 4u | 8u : 4u, 1, "reason", "s", "Playing music") >= 0 && sd_bus_message_read(r, "o", &path) >= 0)
            snprintf(hold, sizeof hold, "%s", path);
        sd_bus_message_unref(r);
    }
    if (*was) sd_bus_call_method(bus, "org.freedesktop.portal.Desktop", was, "org.freedesktop.portal.Request", "Close", NULL, NULL, "");
}

static size_t to_file(char *p, size_t s, size_t n, void *f) { return fwrite(p, s, n, f); }

static void tell_of(char *song) { // title, artist and cover address, split by \x1f
    static uint32_t last;
    char *s = song, *title = strsep(&s, "\x1f"), *artist = strsep(&s, "\x1f"), *cover = strsep(&s, "\x1f"), file[4200] = "";
    if (cover && !strncmp(cover, "https://", 8)) {
        snprintf(file, sizeof file, "%s/notify.jpg", host_data_dir());
        FILE *f = fopen(file, "wb");
        CURL *c = f ? curl_easy_init() : NULL;
        if (c) {
            curl_easy_setopt(c, CURLOPT_URL, cover);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, to_file);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
            curl_easy_setopt(c, CURLOPT_TIMEOUT, 5L);
            curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
            if (curl_easy_perform(c)) *file = 0;
            curl_easy_cleanup(c);
        } else *file = 0;
        if (f) fclose(f);
    }
    // The text is markup, the title isn't.
    char body[2048];
    size_t o = 0;
    for (const char *c = artist ? artist : ""; *c && o + 8 < sizeof body; c++) {
        const char *as = *c == '&' ? "&amp;" : *c == '<' ? "&lt;" : *c == '>' ? "&gt;" : NULL;
        if (as) { strcpy(body + o, as); o += strlen(as); } else body[o++] = *c;
    }
    body[o] = 0;
    sd_bus_message *m = NULL, *r = NULL;
    if (sd_bus_message_new_method_call(bus, &m, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify") < 0) return;
    sd_bus_message_append(m, "susssas", "ytm", last, "ytm", title ? title : "", body, 0);
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_append(m, "{sv}", "suppress-sound", "b", 1);
    sd_bus_message_append(m, "{sv}", "urgency", "y", 0);
    sd_bus_message_append(m, "{sv}", "desktop-entry", "s", "ytm");
    if (*file) sd_bus_message_append(m, "{sv}", "image-path", "s", file);
    sd_bus_message_close_container(m);
    sd_bus_message_append(m, "i", -1);
    if (sd_bus_call(bus, m, 3000000, NULL, &r) >= 0) sd_bus_message_read(r, "u", &last);
    sd_bus_message_unref(m);
    sd_bus_message_unref(r);
}

static void *run(void *_) {
    (void)_;
    char *want = strdup("");
    int owed = 0, held = 0;
    time_t next = 0;
    if (sd_bus_open_user(&bus) >= 0) sd_bus_set_method_call_timeout(bus, 3000000);
    pthread_mutex_lock(&mu);
    while (!stopping) {
        if (!card_new && !note && !awake_new) {
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_sec += RETRY;
            if (owed) pthread_cond_timedwait(&ready, &mu, &t); else pthread_cond_wait(&ready, &mu);
            if (stopping) break;
        }
        // Skipping through songs: only where it stops.
        pthread_mutex_unlock(&mu);
        usleep(300000);
        pthread_mutex_lock(&mu);
        if (card_new) { free(want); want = card; card = NULL; card_new = 0; owed = 1; }
        char *song = note;
        note = NULL;
        int level = awake;
        awake_new = 0;
        pthread_mutex_unlock(&mu);
        if (owed && (discord >= 0 || secs() >= next)) {
            // With nothing to show and no line to Discord there's nothing to take back.
            if (discord < 0 && !*want) owed = 0;
            else if (!show_card(want)) owed = 0;
            else next = secs() + RETRY;
        }
        if (bus) {
            if (song) tell_of(song);
            if (level != held) { held = level; stay_awake(level); }
            while (sd_bus_process(bus, NULL) > 0) {}
        }
        free(song);
        pthread_mutex_lock(&mu);
    }
    pthread_mutex_unlock(&mu);
    hang_up(); // which takes the card down
    if (bus) sd_bus_flush_close_unref(bus); // and this the hold
    free(want);
    return NULL;
}

static void later(char **slot, char *s) { free(*slot); *slot = s; }

void ytmh_card(const uint8_t *json, size_t n) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    later(&card, host_dup(json, n));
    card_new = 1;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}
void ytmh_notify(const uint8_t *song, size_t n) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    later(&note, host_dup(song, n));
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}
void ytmh_awake(uint32_t level) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    awake = (int)level;
    awake_new = 1;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}
void ytmh_open(const uint8_t *url, size_t n) {
    char *u = host_dup(url, n), *argv[] = { "xdg-open", u, NULL };
    pid_t pid;
    if (!strncmp(u, "https://", 8) && !getenv("YTM_NO_DESKTOP") && !posix_spawnp(&pid, "xdg-open", NULL, NULL, argv, host_env())) waitpid(pid, NULL, WNOHANG);
    free(u);
}

int chores_start(void) {
    if (getenv("YTM_NO_DESKTOP") && !getenv("YTM_CHORES")) return 0;
    started = !pthread_create(&thread, NULL, run, NULL);
    return 0;
}
void chores_stop(void) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
    pthread_join(thread, NULL);
}

// ---- The mini player's window. An app can't size its own on Wayland: Hyprland is asked to.

static void hypr(const char *what) {
    char line[512];
    snprintf(line, sizeof line, "hl.dsp.%s", what);
    char *argv[] = { "hyprctl", "dispatch", line, NULL };
    posix_spawn_file_actions_t quiet;
    posix_spawn_file_actions_init(&quiet);
    posix_spawn_file_actions_addopen(&quiet, 1, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    if (!posix_spawnp(&pid, argv[0], &quiet, NULL, argv, host_env())) waitpid(pid, NULL, 0);
    posix_spawn_file_actions_destroy(&quiet);
}
#define MINE "window = \"class:^(ytm)$\""
void window_focus(void) { if (getenv("HYPRLAND_INSTANCE_SIGNATURE")) hypr("focus({ " MINE " })"); }
void ytmh_window_small(uint32_t on, uint32_t w, uint32_t h) {
    if (!getenv("HYPRLAND_INSTANCE_SIGNATURE") || getenv("YTM_NO_DESKTOP")) return;
    // Whether it floated before, from its line in the list of windows.
    static int floated;
    char s[256];
    if (on) {
        FILE *f = popen("hyprctl clients -j | tr -d '\\n' | grep -o '\"floating\": [a-z]*[^{]*\"class\": \"ytm\"' | tail -n 1", "r");
        *s = 0;
        if (f) { if (!fgets(s, sizeof s, f)) *s = 0; pclose(f); }
        floated = !strncmp(s, "\"floating\": true", 16);
        hypr("window.float({ action = \"set\", " MINE " })");
        snprintf(s, sizeof s, "window.resize({ x = %u, y = %u, " MINE " })", w, h);
        hypr(s);
    } else if (!floated) hypr("window.float({ action = \"unset\", " MINE " })");
    else hypr("window.resize({ x = 1280, y = 800, " MINE " })");
}
