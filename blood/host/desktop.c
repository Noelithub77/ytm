// Media keys (MPRIS) and the now-playing bridge, under the Rust app's names, so the
// Hyprland bindings and the shell widget work with whichever app is open. The app already
// running keeps them; this one takes over when it quits.
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define CLIENTS 16
#define LINE_MAX_IN 4096
#define NAME "org.mpris.MediaPlayer2.ytm_rs"
#define PATH "/org/mpris/MediaPlayer2"
#define PLAYER "org.mpris.MediaPlayer2.Player"

typedef struct { int fd; size_t n; char in[LINE_MAX_IN + 1]; int skip; } Client;
typedef struct Cmd { struct Cmd *next; char *line; } Cmd;
// Text fields in the order the app sends them, split by \x1f.
enum { ID, TITLE, ARTIST, ALBUM, COVER, REPEAT, SHUFFLE, FIELDS };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static int nudge = -1, listener = -1, stopping, started, owns;
static ino_t inode;
static char sock_path[108];
static Client clients[CLIENTS];
static Cmd *first, *last;
static char *lines[2];
static int lines_new[2];
static char *field[FIELDS];
static uint32_t playing;
static double position, duration, volume = 1, position_at;
static int media_new, seeked;
static sd_bus *bus;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void poke(void) { uint64_t one = 1; if (nudge >= 0) (void)!write(nudge, &one, sizeof one); }

void desktop_command(const char *json) {
    Cmd *c = calloc(1, sizeof *c);
    c->line = strdup(json);
    pthread_mutex_lock(&mu);
    if (last) last->next = c; else first = c;
    last = c;
    pthread_mutex_unlock(&mu);
    ytmh_wake();
}

int32_t ytmh_command_next(uint8_t *out, size_t n) {
    pthread_mutex_lock(&mu);
    Cmd *c = first;
    if (c && !(first = c->next)) last = NULL;
    pthread_mutex_unlock(&mu);
    if (!c) return 0;
    size_t k = strlen(c->line);
    if (k > n) k = 0;
    memcpy(out, c->line, k);
    free(c->line);
    free(c);
    return (int32_t)k;
}

void ytmh_publish(uint32_t which, const uint8_t *line, size_t n) {
    if (which > 1) return;
    char *s = malloc(n + 2);
    memcpy(s, line, n);
    s[n] = '\n';
    s[n + 1] = 0;
    pthread_mutex_lock(&mu);
    if (lines[which] && !strcmp(lines[which], s)) free(s);
    else { free(lines[which]); lines[which] = s; lines_new[which] = 1; }
    pthread_mutex_unlock(&mu);
    poke();
}

void ytmh_media(const uint8_t *fields, size_t n, uint32_t is_playing, double pos, double dur, double vol) {
    char *all = host_dup(fields, n), *s = all;
    pthread_mutex_lock(&mu);
    double was = position + (playing ? now() - position_at : 0);
    seeked |= fabs(was - pos) > 1.5;
    for (int i = 0; i < FIELDS; i++) {
        char *f = strsep(&s, "\x1f");
        free(field[i]);
        field[i] = strdup(f ? f : "");
    }
    playing = is_playing; position = pos; position_at = now(); duration = dur; volume = vol;
    media_new = 1;
    pthread_mutex_unlock(&mu);
    free(all);
    poke();
}

int32_t ytmh_owns_desktop(void) {
    pthread_mutex_lock(&mu);
    int o = owns;
    pthread_mutex_unlock(&mu);
    return o;
}

// ---- MPRIS

static int on_method(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u; (void)e;
    const char *name = sd_bus_message_get_member(m);
    char cmd[80] = "";
    if (!strcmp(name, "PlayPause")) strcpy(cmd, "{\"cmd\":\"toggle\"}");
    else if (!strcmp(name, "Next")) strcpy(cmd, "{\"cmd\":\"next\"}");
    else if (!strcmp(name, "Previous")) strcpy(cmd, "{\"cmd\":\"prev\"}");
    else if (!strcmp(name, "Play")) strcpy(cmd, "{\"cmd\":\"play\"}");
    else if (!strcmp(name, "Pause") || !strcmp(name, "Stop")) strcpy(cmd, "{\"cmd\":\"pause\"}");
    else if (!strcmp(name, "Raise")) strcpy(cmd, "{\"cmd\":\"raise\"}");
    else if (!strcmp(name, "Quit")) strcpy(cmd, "{\"cmd\":\"quit\"}");
    else if (!strcmp(name, "Seek")) {
        int64_t us = 0;
        if (sd_bus_message_read(m, "x", &us) >= 0) snprintf(cmd, sizeof cmd, "{\"cmd\":\"seek_by\",\"value\":%.3f}", (double)us / 1e6);
    } else if (!strcmp(name, "SetPosition")) {
        const char *track;
        int64_t us = 0;
        if (sd_bus_message_read(m, "ox", &track, &us) >= 0 && us >= 0) snprintf(cmd, sizeof cmd, "{\"cmd\":\"seek\",\"value\":%.3f}", (double)us / 1e6);
    }
    if (*cmd) desktop_command(cmd);
    return sd_bus_reply_method_return(m, "");
}

static int get(sd_bus *b, const char *path, const char *iface, const char *p, sd_bus_message *r, void *u, sd_bus_error *e) {
    (void)b; (void)path; (void)iface; (void)u; (void)e;
    int rc;
    pthread_mutex_lock(&mu);
    if (!strcmp(p, "Identity")) rc = sd_bus_message_append(r, "s", "YT Music");
    else if (!strcmp(p, "DesktopEntry")) rc = sd_bus_message_append(r, "s", "ytm-blood");
    else if (!strcmp(p, "PlaybackStatus")) rc = sd_bus_message_append(r, "s", playing ? "Playing" : field[ID] && *field[ID] ? "Paused" : "Stopped");
    else if (!strcmp(p, "LoopStatus")) {
        const char *v = field[REPEAT] ? field[REPEAT] : "off";
        rc = sd_bus_message_append(r, "s", !strcmp(v, "one") ? "Track" : !strcmp(v, "all") ? "Playlist" : "None");
    } else if (!strcmp(p, "Shuffle")) rc = sd_bus_message_append(r, "b", field[SHUFFLE] && !strcmp(field[SHUFFLE], "1"));
    else if (!strcmp(p, "Volume")) rc = sd_bus_message_append(r, "d", volume);
    else if (!strcmp(p, "Position")) rc = sd_bus_message_append(r, "x", (int64_t)((position + (playing ? now() - position_at : 0)) * 1e6));
    else if (!strcmp(p, "Rate") || !strcmp(p, "MinimumRate") || !strcmp(p, "MaximumRate")) rc = sd_bus_message_append(r, "d", 1.0);
    else if (!strcmp(p, "SupportedUriSchemes") || !strcmp(p, "SupportedMimeTypes")) rc = sd_bus_message_append(r, "as", 0);
    else if (!strcmp(p, "HasTrackList") || !strcmp(p, "Fullscreen")) rc = sd_bus_message_append(r, "b", 0);
    else if (!strcmp(p, "Metadata")) {
        rc = sd_bus_message_open_container(r, 'a', "{sv}");
        if (field[ID] && *field[ID]) {
            // A D-Bus path allows only letters, digits and underscores, and video ids have dashes.
            char track[160] = PATH "/track/";
            size_t o = strlen(track);
            for (const char *c = field[ID]; *c && o + 3 < sizeof track; c++)
                o += (size_t)snprintf(track + o, sizeof track - o, (*c >= '0' && *c <= '9') || ((*c | 32) >= 'a' && (*c | 32) <= 'z') ? "%c" : "_%02x", *c);
            sd_bus_message_append(r, "{sv}", "mpris:trackid", "o", track);
            sd_bus_message_append(r, "{sv}", "mpris:length", "x", (int64_t)(duration * 1e6));
            sd_bus_message_append(r, "{sv}", "xesam:title", "s", field[TITLE]);
            sd_bus_message_append(r, "{sv}", "xesam:artist", "as", 1, field[ARTIST]);
            if (*field[ALBUM]) sd_bus_message_append(r, "{sv}", "xesam:album", "s", field[ALBUM]);
            if (*field[COVER]) sd_bus_message_append(r, "{sv}", "mpris:artUrl", "s", field[COVER]);
        }
        rc = sd_bus_message_close_container(r);
    } else rc = sd_bus_message_append(r, "b", 1); // the Can… properties
    pthread_mutex_unlock(&mu);
    return rc;
}

static int set(sd_bus *b, const char *path, const char *iface, const char *p, sd_bus_message *v, void *u, sd_bus_error *e) {
    (void)b; (void)path; (void)iface; (void)u; (void)e;
    char cmd[80] = "";
    int rc = 0;
    if (!strcmp(p, "Volume")) {
        double d = 0;
        rc = sd_bus_message_read(v, "d", &d);
        if (rc >= 0 && isfinite(d)) snprintf(cmd, sizeof cmd, "{\"cmd\":\"set_volume\",\"value\":%.4f}", d < 0 ? 0 : d > 1 ? 1 : d);
    } else if (!strcmp(p, "Shuffle")) {
        int on = 0;
        rc = sd_bus_message_read(v, "b", &on);
        pthread_mutex_lock(&mu);
        int is = field[SHUFFLE] && !strcmp(field[SHUFFLE], "1");
        pthread_mutex_unlock(&mu);
        if (rc >= 0 && on != is) strcpy(cmd, "{\"cmd\":\"shuffle\"}");
    } else if (!strcmp(p, "LoopStatus")) {
        const char *s = "";
        rc = sd_bus_message_read(v, "s", &s);
        if (rc >= 0) snprintf(cmd, sizeof cmd, "{\"cmd\":\"repeat\",\"value\":\"%s\"}", !strcmp(s, "Track") ? "one" : !strcmp(s, "Playlist") ? "all" : "off");
    } else rc = sd_bus_message_skip(v, NULL);
    if (*cmd) desktop_command(cmd);
    return rc < 0 ? rc : 0;
}

#define ALLOW SD_BUS_VTABLE_UNPRIVILEGED
#define CHANGES SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE
static const sd_bus_vtable root_table[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Raise", "", "", on_method, ALLOW), SD_BUS_METHOD("Quit", "", "", on_method, ALLOW),
    SD_BUS_PROPERTY("CanQuit", "b", get, 0, 0), SD_BUS_PROPERTY("CanRaise", "b", get, 0, 0),
    SD_BUS_PROPERTY("HasTrackList", "b", get, 0, 0), SD_BUS_PROPERTY("Identity", "s", get, 0, 0),
    SD_BUS_PROPERTY("DesktopEntry", "s", get, 0, 0),
    SD_BUS_PROPERTY("SupportedUriSchemes", "as", get, 0, 0), SD_BUS_PROPERTY("SupportedMimeTypes", "as", get, 0, 0),
    SD_BUS_VTABLE_END
};
static const sd_bus_vtable player_table[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("PlayPause", "", "", on_method, ALLOW), SD_BUS_METHOD("Play", "", "", on_method, ALLOW),
    SD_BUS_METHOD("Pause", "", "", on_method, ALLOW), SD_BUS_METHOD("Stop", "", "", on_method, ALLOW),
    SD_BUS_METHOD("Next", "", "", on_method, ALLOW), SD_BUS_METHOD("Previous", "", "", on_method, ALLOW),
    SD_BUS_METHOD("Seek", "x", "", on_method, ALLOW), SD_BUS_METHOD("SetPosition", "ox", "", on_method, ALLOW),
    SD_BUS_SIGNAL("Seeked", "x", 0),
    SD_BUS_PROPERTY("PlaybackStatus", "s", get, 0, CHANGES), SD_BUS_PROPERTY("Metadata", "a{sv}", get, 0, CHANGES),
    SD_BUS_WRITABLE_PROPERTY("LoopStatus", "s", get, set, 0, CHANGES | ALLOW),
    SD_BUS_WRITABLE_PROPERTY("Shuffle", "b", get, set, 0, CHANGES | ALLOW),
    SD_BUS_WRITABLE_PROPERTY("Volume", "d", get, set, 0, CHANGES | ALLOW),
    SD_BUS_PROPERTY("Position", "x", get, 0, 0),
    SD_BUS_PROPERTY("Rate", "d", get, 0, 0), SD_BUS_PROPERTY("MinimumRate", "d", get, 0, 0), SD_BUS_PROPERTY("MaximumRate", "d", get, 0, 0),
    SD_BUS_PROPERTY("CanGoNext", "b", get, 0, 0), SD_BUS_PROPERTY("CanGoPrevious", "b", get, 0, 0),
    SD_BUS_PROPERTY("CanPlay", "b", get, 0, 0), SD_BUS_PROPERTY("CanPause", "b", get, 0, 0),
    SD_BUS_PROPERTY("CanSeek", "b", get, 0, 0), SD_BUS_PROPERTY("CanControl", "b", get, 0, 0),
    SD_BUS_VTABLE_END
};

// ---- The bridge

static void hang_up(Client *c) { close(c->fd); c->fd = -1; c->n = 0; c->skip = 0; }

// Never waits: a client that doesn't read is dropped, and gets the current lines when it
// connects again.
static void tell(Client *c, const char *line) {
    size_t n = strlen(line);
    if (send(c->fd, line, n, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)n) hang_up(c);
}

static void take_socket(void) {
    struct stat s;
    if (listener >= 0) {
        if (!stat(sock_path, &s) && s.st_ino == inode) return;
        // Another app put its own socket here, so it has the desktop now.
        close(listener);
        listener = -1;
        for (int i = 0; i < CLIENTS; i++) if (clients[i].fd >= 0) hang_up(&clients[i]);
        pthread_mutex_lock(&mu);
        owns = 0;
        pthread_mutex_unlock(&mu);
        return;
    }
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, sock_path);
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int alive = !connect(probe, (struct sockaddr *)&a, sizeof a);
    close(probe);
    if (alive) return;
    unlink(sock_path); // left by a run that didn't end cleanly
    int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 8) || stat(sock_path, &s)) { close(l); return; }
    listener = l;
    inode = s.st_ino;
    pthread_mutex_lock(&mu);
    owns = 1;
    pthread_mutex_unlock(&mu);
}

static void hear(Client *c) {
    ssize_t k = recv(c->fd, c->in + c->n, LINE_MAX_IN - c->n, MSG_DONTWAIT);
    if (k <= 0) { if (k == 0 || (errno != EAGAIN && errno != EINTR)) hang_up(c); return; }
    c->n += (size_t)k;
    char *nl;
    while ((nl = memchr(c->in, '\n', c->n))) {
        *nl = 0;
        if (!c->skip && *c->in) desktop_command(c->in);
        c->skip = 0;
        size_t used = (size_t)(nl - c->in) + 1;
        c->n -= used;
        memmove(c->in, nl + 1, c->n);
    }
    if (c->n == LINE_MAX_IN) { c->skip = 1; c->n = 0; }
}

static void *run(void *_) {
    (void)_;
    double checked = 0;
    for (;;) {
        pthread_mutex_lock(&mu);
        int stop = stopping, say[2] = { lines_new[0], lines_new[1] }, media = media_new, jump = seeked;
        lines_new[0] = lines_new[1] = media_new = seeked = 0;
        char *out[2] = { say[0] ? strdup(lines[0]) : NULL, say[1] ? strdup(lines[1]) : NULL };
        int64_t at = (int64_t)(position * 1e6);
        pthread_mutex_unlock(&mu);
        for (int w = 0; w < 2; w++) {
            for (int i = 0; out[w] && i < CLIENTS; i++) if (clients[i].fd >= 0) tell(&clients[i], out[w]);
            free(out[w]);
        }
        if (stop) return NULL;
        if (now() - checked > 2) { checked = now(); if (*sock_path) take_socket(); }
        struct pollfd p[CLIENTS + 3];
        int n = 0;
        p[n++] = (struct pollfd){ .fd = nudge, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (int i = 0; i < CLIENTS; i++) p[n++] = (struct pollfd){ .fd = clients[i].fd, .events = POLLIN };
        if (bus) {
            if (media) sd_bus_emit_properties_changed(bus, PATH, PLAYER, "PlaybackStatus", "Metadata", "LoopStatus", "Shuffle", "Volume", NULL);
            if (jump) sd_bus_emit_signal(bus, PATH, PLAYER, "Seeked", "x", at);
            int r;
            while ((r = sd_bus_process(bus, NULL)) > 0) {}
            if (r < 0) bus = sd_bus_flush_close_unref(bus);
        }
        if (bus) p[n++] = (struct pollfd){ .fd = sd_bus_get_fd(bus), .events = (short)sd_bus_get_events(bus) };
        poll(p, (nfds_t)n, 2000);
        uint64_t drain;
        if (p[0].revents) (void)!read(nudge, &drain, sizeof drain);
        if (listener >= 0 && p[1].revents) {
            int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i = 0;
            while (i < CLIENTS && clients[i].fd >= 0) i++;
            if (fd >= 0 && i == CLIENTS) close(fd);
            else if (fd >= 0) {
                clients[i].fd = fd;
                pthread_mutex_lock(&mu);
                char *hello[2] = { lines[0] ? strdup(lines[0]) : NULL, lines[1] ? strdup(lines[1]) : NULL };
                pthread_mutex_unlock(&mu);
                for (int w = 0; w < 2; w++) { if (hello[w] && clients[i].fd >= 0) tell(&clients[i], hello[w]); free(hello[w]); }
            }
        }
        for (int i = 0; i < CLIENTS; i++) if (clients[i].fd >= 0 && clients[i].fd == p[i + 2].fd && p[i + 2].revents) hear(&clients[i]);
    }
}

int desktop_start(void) {
    for (int i = 0; i < CLIENTS; i++) clients[i].fd = -1;
    // Test runs stay off the desktop the user is using.
    if (getenv("YTM_NO_DESKTOP")) return 0;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (dir && *dir && strlen(dir) < 80) snprintf(sock_path, sizeof sock_path, "%s/ytm-rs.sock", dir);
    nudge = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (sd_bus_open_user(&bus) >= 0) {
        sd_bus_add_object_vtable(bus, NULL, PATH, "org.mpris.MediaPlayer2", root_table, NULL);
        sd_bus_add_object_vtable(bus, NULL, PATH, PLAYER, player_table, NULL);
        int r = sd_bus_request_name(bus, NAME, SD_BUS_NAME_QUEUE);
        if (r < 0) fprintf(stderr, "media keys: %s\n", strerror(-r));
    }
    started = !pthread_create(&thread, NULL, run, NULL);
    return started ? 0 : -1;
}

void desktop_stop(void) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_mutex_unlock(&mu);
    poke();
    pthread_join(thread, NULL);
    if (bus) sd_bus_flush_close_unref(bus);
    struct stat s;
    if (listener >= 0 && !stat(sock_path, &s) && s.st_ino == inode) unlink(sock_path);
}
