// The Google sign-in window, a program of its own: `ytm-login` opens Google's page in WebKitGTK,
// waits until it lands on YouTube Music signed in, and prints "cookie …", "cancelled" or
// "failed …". On its own so that the app never loads a browser, and nothing of it stays.
//
// `ytm-login --check PROFILE` is Better Lyrics' browser check: its own page runs Cloudflare's
// widget, unseen unless that wants a person, and this prints "token …" or "failed …".
#include <libsoup/soup.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <webkit2/webkit2.h>

#define HOME "https://music.youtube.com/"
#define START "https://accounts.google.com/ServiceLogin?service=youtube&continue=https%3A%2F%2Fmusic.youtube.com%2F"

static int said;

static void say(const char *what, const char *more) {
    if (said) return;
    said = 1;
    printf("%s%s\n", what, more);
    fflush(stdout);
    gtk_main_quit();
}

static void cookies_in(GObject *jar, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *e = NULL;
    GList *all = webkit_cookie_manager_get_cookies_finish(WEBKIT_COOKIE_MANAGER(jar), res, &e);
    if (e) { say("failed ", e->message); g_error_free(e); return; }
    GString *line = g_string_new(NULL);
    int in = 0;
    for (GList *c = all; c; c = c->next) {
        const char *name = soup_cookie_get_name(c->data);
        // Only a signed-in session has it; the page is reached signed out too.
        if (!strcmp(name, "SAPISID")) in = 1;
        g_string_append_printf(line, "%s%s=%s", line->len ? "; " : "", name, soup_cookie_get_value(c->data));
    }
    g_list_free_full(all, (GDestroyNotify)soup_cookie_free);
    if (in) say("cookie ", line->str);
    g_string_free(line, TRUE);
}

static void loaded(WebKitWebView *view, WebKitLoadEvent ev, gpointer data) {
    (void)data;
    const char *at = webkit_web_view_get_uri(view);
    if (ev != WEBKIT_LOAD_FINISHED || !at || strncmp(at, HOME, strlen(HOME))) return;
    webkit_cookie_manager_get_cookies(webkit_web_context_get_cookie_manager(webkit_web_view_get_context(view)), HOME, NULL, cookies_in, NULL);
}

static void closed(GtkWidget *w, gpointer data) { (void)w; (void)data; say("cancelled", ""); }

#define CHALLENGE "https://lyrics.api.dacubeking.com/challenge"
enum { SHOW_S = 15, RETRY_S = 20, GIVE_UP_S = 120 };

// The page posts to its parent, which is itself here. It doesn't say when the widget wants a
// person, so the widget gets a callback for that too, before it's drawn.
static const char BRIDGE[] =
    "const tell = m => window.webkit.messageHandlers.ytm.postMessage(m);"
    "addEventListener('message', e => { if (e.data && String(e.data.type).startsWith('turnstile-')) tell({ type: e.data.type, token: String(e.data.token ?? ''), error: Number(e.data.error) || 0 }) });"
    "window.ytmAsks = () => tell({ type: 'turnstile-interactive', token: '', error: 0 });"
    "document.addEventListener('DOMContentLoaded', () => document.querySelectorAll('.cf-turnstile').forEach(el => {"
    " if (!el.getAttribute('data-before-interactive-callback')) el.setAttribute('data-before-interactive-callback', 'ytmAsks') }));";

static guint retry;

static gboolean show(gpointer win) { gtk_widget_show(win); return G_SOURCE_REMOVE; }
static gboolean give_up(gpointer why) { say("failed ", why); return G_SOURCE_REMOVE; }

static void checked(WebKitUserContentManager *m, WebKitJavascriptResult *r, gpointer win) {
    (void)m;
    JSCValue *v = webkit_javascript_result_get_js_value(r);
    g_autoptr(JSCValue) t = jsc_value_object_get_property(v, "type"), k = jsc_value_object_get_property(v, "token"), e = jsc_value_object_get_property(v, "error");
    g_autofree char *type = jsc_value_to_string(t), *token = jsc_value_to_string(k);
    int code = jsc_value_to_int32(e);
    if (!strcmp(type, "turnstile-token")) { if (*token) say("token ", token); else say("failed ", "empty token"); }
    else if (!strcmp(type, "turnstile-timeout")) say("failed ", "timed out");
    else if (!strcmp(type, "turnstile-expired")) webkit_web_view_evaluate_javascript(g_object_get_data(win, "view"), "turnstile.reset()", -1, NULL, NULL, NULL, NULL, NULL);
    else if (!strcmp(type, "turnstile-interactive")) { if (retry) g_source_remove(retry); retry = 0; show(win); }
    else if (!strcmp(type, "turnstile-error")) {
        // The ones Cloudflare says pass by themselves: the widget tries again.
        int again = code == 110600 || code == 110620 || code == 200500 || code / 1000 == 300 || code / 1000 == 600;
        if (!again) say("failed ", "the check was refused");
        else if (!retry) retry = g_timeout_add_seconds(RETRY_S, give_up, "the check kept failing");
    }
}

// In case the widget never says that it wants a person.
static void check_loaded(WebKitWebView *view, WebKitLoadEvent ev, gpointer win) {
    (void)view;
    static int once;
    if (ev == WEBKIT_LOAD_FINISHED && !once++) g_timeout_add_seconds(SHOW_S, show, win);
}

static void check(const char *profile) {
    WebKitWebsiteDataManager *data = webkit_website_data_manager_new("base-data-directory", profile, "base-cache-directory", profile, NULL);
    WebKitWebContext *ctx = webkit_web_context_new_with_website_data_manager(data);
    g_autofree char *cookies = g_build_filename(profile, "cookies", NULL);
    webkit_cookie_manager_set_persistent_storage(webkit_web_context_get_cookie_manager(ctx), cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_TEXT);
    WebKitUserContentManager *page = webkit_user_content_manager_new();
    webkit_user_content_manager_add_script(page, webkit_user_script_new(BRIDGE, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL));
    GtkWidget *view = g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", ctx, "user-content-manager", page, NULL);
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g_object_set_data(G_OBJECT(win), "view", view);
    g_signal_connect(page, "script-message-received::ytm", G_CALLBACK(checked), win);
    webkit_user_content_manager_register_script_message_handler(page, "ytm");
    gtk_window_set_title(GTK_WINDOW(win), "Lyrics check");
    // Of one size, so that a tiling desktop floats it.
    gtk_widget_set_size_request(view, 360, 160);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    gtk_container_add(GTK_CONTAINER(win), view);
    g_signal_connect(view, "load-changed", G_CALLBACK(check_loaded), win);
    g_signal_connect(win, "destroy", G_CALLBACK(closed), NULL);
    gtk_widget_show(view);
    gtk_widget_realize(view);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), CHALLENGE);
    g_timeout_add_seconds(GIVE_UP_S, give_up, "nothing came of the check");
    gtk_main();
}

int main(int argc, char **argv) {
    // WebKit's newer renderer draws nothing with NVIDIA's own driver.
    if (!access("/proc/driver/nvidia/version", F_OK)) setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
    g_set_prgname("ytm-login");
    if (!gtk_init_check(&argc, &argv)) { puts("failed There's no display"); return 1; }
    if (argc == 3 && !strcmp(argv[1], "--check")) { check(argv[2]); return 0; }
    // Nothing is kept on disk: a second copy of the session would go stale, and Google takes
    // a stale one for stolen.
    WebKitWebContext *ctx = webkit_web_context_new_ephemeral();
    GtkWidget *view = webkit_web_view_new_with_context(ctx);
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "Sign in to YouTube Music");
    gtk_window_set_default_size(GTK_WINDOW(win), 480, 720);
    gtk_container_add(GTK_CONTAINER(win), view);
    g_signal_connect(view, "load-changed", G_CALLBACK(loaded), NULL);
    g_signal_connect(win, "destroy", G_CALLBACK(closed), NULL);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), START);
    gtk_widget_show_all(win);
    gtk_main();
    return 0;
}
