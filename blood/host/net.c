// One thread runs every transfer on one curl multi handle, so requests to the same server
// share a warm HTTP/2 connection.
#include "host.h"
#include <curl/curl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct Job {
    struct Job *next;
    uint64_t id, cache_key;
    char *url, *body, *cookies;
    uint8_t *data;
    size_t body_n, n, cap, cookies_n;
    struct curl_slist *head;
    uint32_t timeout_ms, px, status;
    CURL *easy;
} Job;

typedef struct { Job *first, *last; } List;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static List todo, done;
static Job *taken;
static CURLM *multi;
static pthread_t thread;
static int stopping, started, asked;

static void push(List *l, Job *j) {
    j->next = NULL;
    if (l->last) l->last->next = j; else l->first = j;
    l->last = j;
}
static Job *pop(List *l) {
    Job *j = l->first;
    if (j && !(l->first = j->next)) l->last = NULL;
    return j;
}
static void drop(Job *j) {
    if (!j) return;
    curl_slist_free_all(j->head);
    free(j->url); free(j->body); free(j->cookies); free(j->data); free(j);
}

static size_t on_body(char *p, size_t s, size_t k, void *u) {
    Job *j = u;
    size_t n = s * k;
    if (j->n + n > 64u << 20) return 0;
    if (j->n + n > j->cap) {
        size_t cap = j->cap ? j->cap : 64 << 10;
        while (cap < j->n + n) cap *= 2;
        uint8_t *d = realloc(j->data, cap);
        if (!d) return 0;
        j->data = d; j->cap = cap;
    }
    memcpy(j->data + j->n, p, n);
    j->n += n;
    return n;
}

static size_t on_header(char *p, size_t s, size_t k, void *u) {
    Job *j = u;
    size_t n = s * k;
    if (n > 11 && !strncasecmp(p, "set-cookie:", 11)) {
        char *c = realloc(j->cookies, j->cookies_n + n);
        if (c) {
            size_t v = n - 11;
            memcpy(c + j->cookies_n, p + 11, v);
            j->cookies = c;
            j->cookies_n += v;
        }
    }
    return n;
}

static void begin(Job *j) {
    CURL *e = curl_easy_init();
    j->easy = e;
    curl_easy_setopt(e, CURLOPT_URL, j->url);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(e, CURLOPT_PRIVATE, j);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(e, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(e, CURLOPT_PIPEWAIT, 1L);
    curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, (long)j->timeout_ms);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, j->head);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, j);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, j);
    if (j->body_n) {
        curl_easy_setopt(e, CURLOPT_POSTFIELDS, j->body);
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)j->body_n);
    }
    curl_multi_add_handle(multi, e);
}

static void *run(void *_) {
    (void)_;
    for (;;) {
        pthread_mutex_lock(&mu);
        int stop = stopping;
        Job *j;
        while (!stop && (j = pop(&todo))) begin(j);
        pthread_mutex_unlock(&mu);
        if (stop) break;
        int running = 0;
        curl_multi_perform(multi, &running);
        CURLMsg *m;
        int left;
        while ((m = curl_multi_info_read(multi, &left))) {
            if (m->msg != CURLMSG_DONE) continue;
            CURL *e = m->easy_handle;
            CURLcode rc = m->data.result;
            long status = 0;
            curl_easy_getinfo(e, CURLINFO_PRIVATE, &j);
            curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &status);
            j->status = rc == CURLE_OK ? (uint32_t)status : 0;
            curl_multi_remove_handle(multi, e);
            curl_easy_cleanup(e);
            j->easy = NULL;
            if (j->px) {
                if (j->status == 200) { image_decode(j->id, j->data, j->n, j->px, j->cache_key); j->data = NULL; }
                else image_decode(j->id, NULL, 0, j->px, 0);
                drop(j);
                continue;
            }
            pthread_mutex_lock(&mu);
            push(&done, j);
            pthread_cond_signal(&ready);
            pthread_mutex_unlock(&mu);
        }
        curl_multi_poll(multi, NULL, 0, 60000, NULL);
    }
    return NULL;
}

int net_start(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    multi = curl_multi_init();
    if (!multi) return -1;
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 4L);
    started = !pthread_create(&thread, NULL, run, NULL);
    return started ? 0 : -1;
}

void net_stop(void) {
    pthread_mutex_lock(&mu);
    stopping = 1;
    pthread_cond_broadcast(&ready);
    pthread_mutex_unlock(&mu);
    if (started) { curl_multi_wakeup(multi); pthread_join(thread, NULL); }
}

static void submit(Job *j) {
    pthread_mutex_lock(&mu);
    push(&todo, j);
    pthread_mutex_unlock(&mu);
    curl_multi_wakeup(multi);
}

void ytmh_request(uint64_t id, const uint8_t *url, size_t url_n, const uint8_t *head, size_t head_n,
                  const uint8_t *body, size_t body_n, uint32_t timeout_ms) {
    Job *j = calloc(1, sizeof *j);
    j->id = id;
    j->url = host_dup(url, url_n);
    j->body = host_dup(body, body_n);
    j->body_n = body_n;
    j->timeout_ms = timeout_ms;
    char *lines = host_dup(head, head_n), *save = NULL;
    for (char *l = strtok_r(lines, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) j->head = curl_slist_append(j->head, l);
    // No "Expect: 100-continue" wait on larger bodies.
    j->head = curl_slist_append(j->head, "Expect:");
    free(lines);
    submit(j);
}

void net_get_image(uint64_t id, char *url, uint32_t px, uint64_t cache_key) {
    Job *j = calloc(1, sizeof *j);
    j->id = id;
    j->url = url;
    j->cache_key = cache_key;
    j->px = px;
    j->timeout_ms = 15000;
    submit(j);
}

void net_answer(uint64_t id, uint32_t status, uint8_t *data, size_t n) {
    Job *j = calloc(1, sizeof *j);
    j->id = id;
    j->status = status;
    j->data = data;
    j->n = n;
    pthread_mutex_lock(&mu);
    push(&done, j);
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}

void ytmh_ask(void) {
    pthread_mutex_lock(&mu);
    asked = 1;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mu);
}

int32_t ytmh_reply_wait(HostEvent *out) {
    pthread_mutex_lock(&mu);
    drop(taken);
    taken = NULL;
    while (!stopping && !done.first && !asked) pthread_cond_wait(&ready, &mu);
    // What was just clicked goes before what is coming in.
    int ask = asked && !stopping;
    asked = 0;
    if (!stopping && !ask) taken = pop(&done);
    pthread_mutex_unlock(&mu);
    memset(out, 0, sizeof *out);
    if (ask) { out->kind = HOST_ASK; return 1; }
    if (!taken) return 0;
    out->kind = HOST_REPLY;
    out->id = taken->id;
    out->status = taken->status;
    out->len = taken->n;
    out->extra_len = (uint32_t)taken->cookies_n;
    return 1;
}

uint64_t ytmh_reply_take(uint8_t *out, size_t n) {
    if (!taken || n < taken->n + taken->cookies_n) return 0;
    if (taken->n) memcpy(out, taken->data, taken->n);
    if (taken->cookies_n) memcpy(out + taken->n, taken->cookies, taken->cookies_n);
    return taken->n + taken->cookies_n;
}
