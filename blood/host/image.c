// Pictures are decoded and scaled here, on two threads, to exactly the pixels drawn: the UI
// thread only copies a finished square to the GPU.
#include "host.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct Pic {
    struct Pic *next;
    uint64_t id, key;
    char *url;
    uint8_t *bytes, *rgba;
    size_t n;
    uint32_t px, color;
} Pic;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static Pic *todo, *done_first, *done_last, *taken;
static pthread_t threads[2];
static int stopping, started;

static void drop(Pic *p) {
    if (!p) return;
    free(p->url); free(p->bytes); free(p->rgba); free(p);
}

static uint64_t fnv(const char *s) {
    uint64_t h = 1469598103934665603u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211u;
    return h;
}

// The part of the picture that is the sleeve: `Thumb::square_uv` in the Rust app.
static void square(int w, int h, int *x, int *y, int *side) {
    double r = h ? (double)w / h : 1;
    *side = r > 1.6 ? h : r > 1.2 ? (int)(h * 0.75) : (w < h ? w : h);
    *x = (w - *side) / 2;
    *y = (h - *side) / 2;
}

static void decode(Pic *p) {
    GdkPixbufLoader *l = gdk_pixbuf_loader_new();
    gboolean ok = gdk_pixbuf_loader_write(l, p->bytes, p->n, NULL);
    ok = gdk_pixbuf_loader_close(l, NULL) && ok;
    GdkPixbuf *src = ok ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
    if (src) {
        int x, y, side;
        uint32_t px = p->px ? p->px : 64;
        square(gdk_pixbuf_get_width(src), gdk_pixbuf_get_height(src), &x, &y, &side);
        if (side > 0) {
            GdkPixbuf *cut = gdk_pixbuf_new_subpixbuf(src, x, y, side, side);
            GdkPixbuf *fit = gdk_pixbuf_scale_simple(cut, (int)px, (int)px, GDK_INTERP_BILINEAR);
            int ch = gdk_pixbuf_get_n_channels(fit), stride = gdk_pixbuf_get_rowstride(fit);
            const uint8_t *in = gdk_pixbuf_read_pixels(fit);
            p->rgba = malloc((size_t)px * px * 4);
            for (uint32_t j = 0; p->rgba && j < px; j++) for (uint32_t i = 0; i < px; i++) {
                const uint8_t *a = in + (size_t)j * stride + (size_t)i * ch;
                uint8_t *o = p->rgba + ((size_t)j * px + i) * 4;
                o[0] = a[0]; o[1] = a[1]; o[2] = a[2]; o[3] = ch == 4 ? a[3] : 255;
            }
            if (p->rgba && !p->px) p->color = sky_cover(p->rgba);
            g_object_unref(fit);
            g_object_unref(cut);
        }
    }
    g_object_unref(l);
}

static void finish(Pic *p) {
    p->next = NULL;
    pthread_mutex_lock(&mu);
    if (done_last) done_last->next = p; else done_first = p;
    done_last = p;
    pthread_mutex_unlock(&mu);
    ytmh_wake();
}

static void *run(void *_) {
    (void)_;
    for (;;) {
        pthread_mutex_lock(&mu);
        while (!stopping && !todo) pthread_cond_wait(&ready, &mu);
        if (stopping) { pthread_mutex_unlock(&mu); return NULL; }
        Pic *p = todo;
        todo = p->next;
        int fresh = 0;
        pthread_mutex_unlock(&mu);
        if (p->url) {
            p->bytes = store_picture(p->key, &p->n);
            if (!p->bytes) {
                net_get_image(p->id, p->url, p->px, p->key);
                p->url = NULL;
                drop(p);
                continue;
            }
        } else if (p->bytes) fresh = 1;
        if (p->bytes) decode(p);
        if (fresh && p->rgba) {
            // Shown first, kept after.
            uint8_t *b = p->bytes;
            size_t n = p->n;
            uint64_t key = p->key;
            p->bytes = NULL;
            finish(p);
            store_put_picture(key, b, n);
            free(b);
        } else finish(p);
    }
}

int image_start(void) {
    sky_start();
    for (int i = 0; i < 2; i++) if (pthread_create(&threads[i], NULL, run, NULL)) return -1;
    started = 1;
    return 0;
}
void image_stop(void) {
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_cond_broadcast(&ready);
    pthread_mutex_unlock(&mu);
    for (int i = 0; started && i < 2; i++) pthread_join(threads[i], NULL);
}

// Newest first: what was just scrolled to matters more than what went by.
static void submit(Pic *p) {
    pthread_mutex_lock(&mu);
    p->next = todo;
    todo = p;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}

void ytmh_image(uint64_t id, const uint8_t *url, size_t n, uint32_t px) {
    Pic *p = calloc(1, sizeof *p);
    p->id = id;
    p->px = px;
    p->url = host_dup(url, n);
    p->key = fnv(p->url);
    submit(p);
}

void image_decode(uint64_t id, uint8_t *bytes, size_t n, uint32_t px, uint64_t key) {
    Pic *p = calloc(1, sizeof *p);
    p->id = id; p->bytes = bytes; p->n = n; p->px = px; p->key = key;
    submit(p);
}

int32_t ytmh_image_next(HostEvent *out) {
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&mu);
    drop(taken);
    taken = done_first;
    if (taken && !(done_first = taken->next)) done_last = NULL;
    pthread_mutex_unlock(&mu);
    if (!taken) return 0;
    out->kind = HOST_IMAGE;
    out->id = taken->id;
    out->color = taken->color;
    if (taken->rgba && taken->px) { out->w = out->h = taken->px; out->len = (uint64_t)taken->px * taken->px * 4; }
    return 1;
}
uint64_t ytmh_image_take(uint8_t *out, size_t n) {
    if (!taken || !taken->rgba) return 0;
    size_t k = (size_t)taken->px * taken->px * 4;
    if (n < k) return 0;
    memcpy(out, taken->rgba, k);
    return k;
}
