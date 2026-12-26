// The Google sign-in window, a program of its own: `ytm-login` opens Google's page in WebKitGTK,
// waits until it lands on YouTube Music signed in, and prints "cookie …", "cancelled" or
// "failed …". On its own so that the app never loads a browser, and nothing of it stays.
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

int main(int argc, char **argv) {
    // WebKit's newer renderer draws nothing with NVIDIA's own driver.
    if (!access("/proc/driver/nvidia/version", F_OK)) setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
    g_set_prgname("ytm-login");
    if (!gtk_init_check(&argc, &argv)) { puts("failed There's no display"); return 1; }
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
