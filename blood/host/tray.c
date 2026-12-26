// The icon in the bar's tray and its menu, there only when the app keeps running without its
// window: a StatusNotifierItem and a com.canonical.dbusmenu on the session bus.
#include "host.h"
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define ITEM "org.kde.StatusNotifierItem"
#define MENU "com.canonical.dbusmenu"
#define WATCHER "org.kde.StatusNotifierWatcher"

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static int up, stop, fresh, nudge = -1;
static char song[256], icon[512];
static int playing, shown;
static uint32_t revision = 1;

enum { ROOT, SONG, PLAY, NEXT, PREV, HEAR, RULE, SHOW, QUIT, ITEMS };

typedef struct { char label[256]; int enabled, rule; } Entry;
static Entry entry(int id) {
    pthread_mutex_lock(&mu);
    Entry e = { .enabled = 1 };
    const char *s = "";
    switch (id) {
        case SONG: s = *song ? song : "Nothing playing"; e.enabled = 0; break;
        case PLAY: s = playing ? "Pause" : "Play"; e.enabled = !!*song; break;
        case NEXT: s = "Next"; e.enabled = !!*song; break;
        case PREV: s = "Previous"; e.enabled = !!*song; break;
        case HEAR: s = "Recognize song"; break;
        case RULE: e.rule = 1; break;
        case SHOW: s = shown ? "Hide" : "Show"; break;
        case QUIT: s = "Quit"; break;
    }
    // An underscore marks an access key; two are one.
    size_t n = 0;
    for (; *s && n + 2 < sizeof e.label; s++) { if (*s == '_') e.label[n++] = '_'; e.label[n++] = *s; }
    pthread_mutex_unlock(&mu);
    return e;
}

static void press(int id) {
    static const char *const to[ITEMS] = { [PLAY] = "toggle", [NEXT] = "next", [PREV] = "prev", [HEAR] = "recognize", [SHOW] = "window", [QUIT] = "quit" };
    char line[64];
    if (id <= 0 || id >= ITEMS || !to[id]) return;
    snprintf(line, sizeof line, "{\"cmd\":\"%s\"}", to[id]);
    desktop_command(line);
}

static int item_get(sd_bus *b, const char *path, const char *iface, const char *p, sd_bus_message *r, void *u, sd_bus_error *e) {
    (void)b; (void)path; (void)iface; (void)u; (void)e;
    if (!strcmp(p, "ItemIsMenu")) return sd_bus_message_append(r, "b", 0);
    if (!strcmp(p, "Menu")) return sd_bus_message_append(r, "o", "/MenuBar");
    if (!strcmp(p, "ToolTip")) { Entry s = entry(SONG); return sd_bus_message_append(r, "(sa(iiay)ss)", "", 0, "ytm", s.label); }
    return sd_bus_message_append(r, "s", !strcmp(p, "Category") ? "ApplicationStatus" : !strcmp(p, "Id") ? "ytm" : !strcmp(p, "Title") ? "ytm" : !strcmp(p, "Status") ? "Active" : !strcmp(p, "IconName") ? icon : "");
}
static int item_call(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u; (void)e;
    const char *name = sd_bus_message_get_member(m);
    if (!strcmp(name, "Activate")) press(SHOW);
    else if (!strcmp(name, "SecondaryActivate")) press(PLAY);
    else if (!strcmp(name, "Scroll")) { int by = 0; if (sd_bus_message_read(m, "i", &by) >= 0 && by) desktop_command(by > 0 ? "{\"cmd\":\"volume_up\"}" : "{\"cmd\":\"volume_down\"}"); }
    return sd_bus_reply_method_return(m, "");
}
static const sd_bus_vtable item_table[] = {
    SD_BUS_VTABLE_START(0),
#define P(n, t) SD_BUS_PROPERTY(n, t, item_get, 0, 0)
    P("Category", "s"), P("Id", "s"), P("Title", "s"), P("Status", "s"), P("IconName", "s"), P("ToolTip", "(sa(iiay)ss)"), P("ItemIsMenu", "b"), P("Menu", "o"),
#undef P
#define M(n, t) SD_BUS_METHOD(n, t, "", item_call, SD_BUS_VTABLE_UNPRIVILEGED)
    M("Activate", "ii"), M("SecondaryActivate", "ii"), M("ContextMenu", "ii"), M("Scroll", "is"),
#undef M
    SD_BUS_SIGNAL("NewToolTip", "", 0),
    SD_BUS_VTABLE_END,
};

static int put_entry(sd_bus_message *r, int id) { // its properties
    if (id == ROOT) return sd_bus_message_append(r, "a{sv}", 1, "children-display", "s", "submenu");
    Entry e = entry(id);
    if (e.rule) return sd_bus_message_append(r, "a{sv}", 1, "type", "s", "separator");
    return sd_bus_message_append(r, "a{sv}", 2, "label", "s", e.label, "enabled", "b", e.enabled);
}
static int menu_call(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u; (void)e;
    const char *name = sd_bus_message_get_member(m);
    sd_bus_message *r = NULL;
    int id = 0, rc = sd_bus_message_new_method_return(m, &r);
    if (rc < 0) return rc;
    if (!strcmp(name, "GetLayout")) {
        sd_bus_message_read(m, "i", &id);
        sd_bus_message_append(r, "u", revision);
        sd_bus_message_open_container(r, 'r', "ia{sv}av");
        sd_bus_message_append(r, "i", id);
        put_entry(r, id);
        sd_bus_message_open_container(r, 'a', "v");
        for (int k = SONG; id == ROOT && k < ITEMS; k++) {
            sd_bus_message_open_container(r, 'v', "(ia{sv}av)");
            sd_bus_message_open_container(r, 'r', "ia{sv}av");
            sd_bus_message_append(r, "i", k);
            put_entry(r, k);
            sd_bus_message_append(r, "av", 0);
            sd_bus_message_close_container(r);
            sd_bus_message_close_container(r);
        }
        sd_bus_message_close_container(r);
        sd_bus_message_close_container(r);
    } else if (!strcmp(name, "GetGroupProperties")) {
        int any = 0;
        sd_bus_message_open_container(r, 'a', "(ia{sv})");
        sd_bus_message_enter_container(m, 'a', "i");
        while (sd_bus_message_read(m, "i", &id) > 0) { any = 1; if (id >= 0 && id < ITEMS) { sd_bus_message_open_container(r, 'r', "ia{sv}"); sd_bus_message_append(r, "i", id); put_entry(r, id); sd_bus_message_close_container(r); } }
        for (id = 0; !any && id < ITEMS; id++) { sd_bus_message_open_container(r, 'r', "ia{sv}"); sd_bus_message_append(r, "i", id); put_entry(r, id); sd_bus_message_close_container(r); }
        sd_bus_message_close_container(r);
    } else if (!strcmp(name, "Event")) {
        const char *what = "";
        if (sd_bus_message_read(m, "is", &id, &what) >= 0 && !strcmp(what, "clicked")) press(id);
    } else if (!strcmp(name, "EventGroup")) {
        const char *what = "";
        sd_bus_message_enter_container(m, 'a', "(isvu)");
        while (sd_bus_message_enter_container(m, 'r', "isvu") > 0) {
            if (sd_bus_message_read(m, "is", &id, &what) >= 0 && !strcmp(what, "clicked")) press(id);
            sd_bus_message_skip(m, "vu");
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_append(r, "ai", 0);
    } else if (!strcmp(name, "AboutToShow")) sd_bus_message_append(r, "b", 0);
    else sd_bus_message_append(r, "aiai", 0, 0);
    rc = sd_bus_send(NULL, r, NULL);
    sd_bus_message_unref(r);
    return rc < 0 ? rc : 1;
}
static int menu_get(sd_bus *b, const char *path, const char *iface, const char *p, sd_bus_message *r, void *u, sd_bus_error *e) {
    (void)b; (void)path; (void)iface; (void)u; (void)e;
    if (!strcmp(p, "Version")) return sd_bus_message_append(r, "u", 3);
    if (!strcmp(p, "IconThemePath")) return sd_bus_message_append(r, "as", 0);
    return sd_bus_message_append(r, "s", !strcmp(p, "Status") ? "normal" : "ltr");
}
static const sd_bus_vtable menu_table[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Version", "u", menu_get, 0, 0), SD_BUS_PROPERTY("Status", "s", menu_get, 0, 0), SD_BUS_PROPERTY("TextDirection", "s", menu_get, 0, 0), SD_BUS_PROPERTY("IconThemePath", "as", menu_get, 0, 0),
#define M(n, in, out) SD_BUS_METHOD(n, in, out, menu_call, SD_BUS_VTABLE_UNPRIVILEGED)
    M("GetLayout", "iias", "u(ia{sv}av)"), M("GetGroupProperties", "aias", "a(ia{sv})"), M("Event", "isvu", ""), M("EventGroup", "a(isvu)", "ai"), M("AboutToShow", "i", "b"), M("AboutToShowGroup", "ai", "aiai"),
#undef M
    SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
    SD_BUS_VTABLE_END,
};

static void enlist(sd_bus *b) {
    const char *me = NULL;
    if (sd_bus_get_unique_name(b, &me) >= 0) sd_bus_call_method_async(b, NULL, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem", NULL, NULL, "s", me);
}
// The bar was restarted: it doesn't know of the icon any more.
static int on_owner(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u; (void)e;
    const char *name, *old, *now;
    if (sd_bus_message_read(m, "sss", &name, &old, &now) >= 0 && *now) enlist(sd_bus_message_get_bus(m));
    return 0;
}

static void *run(void *_) {
    (void)_;
    sd_bus *b = NULL;
    if (sd_bus_open_user(&b) < 0) return NULL;
    sd_bus_add_object_vtable(b, NULL, "/StatusNotifierItem", ITEM, item_table, NULL);
    sd_bus_add_object_vtable(b, NULL, "/MenuBar", MENU, menu_table, NULL);
    sd_bus_match_signal_async(b, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameOwnerChanged", on_owner, NULL, NULL);
    sd_bus_add_match_async(b, NULL, "type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" WATCHER "'", NULL, NULL, NULL);
    enlist(b);
    for (;;) {
        int r;
        while ((r = sd_bus_process(b, NULL)) > 0) {}
        if (r < 0) break;
        pthread_mutex_lock(&mu);
        int out = stop, new = fresh;
        fresh = 0;
        if (new) revision++;
        pthread_mutex_unlock(&mu);
        if (out) break;
        if (new) {
            sd_bus_emit_signal(b, "/MenuBar", MENU, "LayoutUpdated", "ui", revision, 0);
            sd_bus_emit_signal(b, "/StatusNotifierItem", ITEM, "NewToolTip", "");
        }
        sd_bus_flush(b);
        struct pollfd p[2] = { { sd_bus_get_fd(b), (short)sd_bus_get_events(b), 0 }, { nudge, POLLIN, 0 } };
        poll(p, 2, -1);
        uint64_t n;
        if (p[1].revents) (void)!read(nudge, &n, sizeof n);
    }
    sd_bus_flush_close_unref(b);
    return NULL;
}

void tray_stop(void) {
    if (!up) return;
    pthread_mutex_lock(&mu);
    stop = 1;
    pthread_mutex_unlock(&mu);
    uint64_t one = 1;
    (void)!write(nudge, &one, sizeof one);
    pthread_join(thread, NULL);
    up = stop = 0;
}

void ytmh_tray(uint32_t on, uint32_t is_playing, uint32_t is_shown, const uint8_t *now, size_t n) {
    if (!on || getenv("YTM_NO_DESKTOP")) { tray_stop(); return; }
    pthread_mutex_lock(&mu);
    snprintf(song, sizeof song, "%.*s", (int)(n < 90 ? n : 90), (const char *)now);
    // Never half a letter at the end.
    for (size_t k = strlen(song); k && n > 90 && (song[k - 1] & 0x80);) { char c = song[--k]; song[k] = 0; if ((c & 0xC0) == 0xC0) break; }
    playing = (int)is_playing;
    shown = (int)is_shown;
    fresh = 1;
    pthread_mutex_unlock(&mu);
    uint64_t one = 1;
    if (up) { (void)!write(nudge, &one, sizeof one); return; }
    const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    snprintf(icon, sizeof icon, "%s%s/ytm-rs/icons/official.png", data && *data ? data : home ? home : "", data && *data ? "" : "/.local/share");
    if (access(icon, R_OK)) strcpy(icon, "ytm-rs");
    if (nudge < 0) nudge = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    up = !pthread_create(&thread, NULL, run, NULL);
}
