// Shazam's audio signature (peaks picked from a 16 kHz mono spectrogram, in Shazam's binary
// format) and the question that takes it.
//
// Ported from SongRec 0.8.2 (src/core/fingerprinting/), copyright marin-m and the SongRec
// contributors, https://github.com/marin-m/SongRec, GNU GPL v3, by way of ../../src/recognize.
// Changed in December 2026: in C, the Hanning window computed rather than tabled, encoding
// only, and a peak too flat to place is skipped.
#include "host.h"
#include <curl/curl.h>
#include <math.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { N = 2048, BINS = 1025, KEPT = 256, HOP = 128 };

static float window[N], turn_re[N / 2], turn_im[N / 2];
static void tables(void) {
    for (int i = 0; i < N; i++) window[i] = (float)(0.5 - 0.5 * cos(2 * M_PI * (i + 1) / 2049.0));
    for (int i = 0; i < N / 2; i++) { turn_re[i] = (float)cos(2 * M_PI * i / N); turn_im[i] = (float)-sin(2 * M_PI * i / N); }
}

// The squared strength of each frequency in `in`, windowed.
void shazam_spectrum(const float *in, float *out) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, tables);
    float re[N], im[N] = { 0 };
    for (unsigned i = 0; i < N; i++) {
        unsigned j = 0;
        for (unsigned b = 0; b < 11; b++) j |= ((i >> b) & 1) << (10 - b);
        re[j] = in[i] * window[i];
    }
    for (int len = 2; len <= N; len *= 2) for (int at = 0; at < N; at += len) for (int k = 0; k < len / 2; k++) {
        float c = turn_re[k * (N / len)], s = turn_im[k * (N / len)];
        int a = at + k, b = a + len / 2;
        float x = re[b] * c - im[b] * s, y = re[b] * s + im[b] * c;
        re[b] = re[a] - x; im[b] = im[a] - y; re[a] += x; im[a] += y;
    }
    for (int i = 0; i < BINS; i++) out[i] = re[i] * re[i] + im[i] * im[i];
}

typedef struct { uint8_t *d; size_t n, cap; } Bytes;
static void put(Bytes *b, const void *d, size_t n) {
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        uint8_t *to = realloc(b->d, b->cap);
        if (!to) abort();
        b->d = to;
    }
    memcpy(b->d + b->n, d, n);
    b->n += n;
}
static void put32(Bytes *b, uint32_t v) { put(b, &v, 4); }

static uint32_t crc32_of(const uint8_t *d, size_t n) {
    uint32_t c = ~0u;
    while (n--) { c ^= *d++; for (int i = 0; i < 8; i++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); }
    return ~c;
}

typedef struct { float ffts[KEPT][BINS], spread[KEPT][BINS]; Bytes bands[4]; uint32_t last[4]; } Work;

static float strength(float v) { return fmaxf(logf(v), 1 / 64.0f) * 1477.3f + 6144; }

static void peaks(Work *w, uint8_t at, uint32_t pass) {
    static const int beside[] = { -10, -7, -4, -3, 1, 2, 5, 8 };
    static const int then[] = { -53, -45, 165, 172, 179, 186, 193, 200, 214, 221, 228, 235, 242, 249 };
    const float *now = w->ffts[(uint8_t)(at - 46)], *wide = w->spread[(uint8_t)(at - 49)];
    for (int bin = 10; bin <= 1014; bin++) {
        float v = now[bin], around = 0;
        if (v < 1 / 64.0f || v < wide[bin - 1]) continue;
        for (size_t i = 0; i < sizeof beside / sizeof *beside; i++) around = fmaxf(around, wide[bin + beside[i]]);
        if (v <= around) continue;
        for (size_t i = 0; i < sizeof then / sizeof *then; i++) around = fmaxf(around, w->spread[(uint8_t)(at + then[i])][bin - 1]);
        if (v <= around) continue;
        float m = strength(v), before = strength(now[bin - 1]), after = strength(now[bin + 1]), bend = m * 2 - before - after;
        if (!(bend > 0) || !isfinite(bend)) continue;
        uint16_t place = (uint16_t)(bin * 64 + (int)((after - before) * 32 / bend)), loud = (uint16_t)m;
        int hz = (int)(place * (16000.0f / 2 / 1024 / 64));
        int band = hz < 250 ? -1 : hz < 520 ? 0 : hz < 1450 ? 1 : hz < 3500 ? 2 : hz <= 5500 ? 3 : -1;
        if (band < 0) continue;
        Bytes *b = &w->bands[band];
        if (pass - w->last[band] >= 255) { put(b, "\xff", 1); put32(b, pass); w->last[band] = pass; }
        uint8_t gap = (uint8_t)(pass - w->last[band]);
        put(b, &gap, 1); put(b, &loud, 2); put(b, &place, 2);
        w->last[band] = pass;
    }
}

uint8_t *shazam_signature(const float *samples, size_t n, size_t *len) {
    Work *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    float ring[N] = { 0 }, in[N];
    uint8_t at = 0;
    for (size_t c = 0; c < n / HOP; c++) {
        size_t from = c * HOP % N;
        // To 16 bits and back, as Shazam's own sums take it.
        for (int i = 0; i < HOP; i++) ring[from + i] = truncf(fminf(fmaxf(samples[c * HOP + i] * 32768, -32768), 32767));
        for (int i = 0; i < N; i++) in[i] = ring[(from + HOP + i) % N];
        float *f = w->ffts[at], *s = w->spread[at];
        shazam_spectrum(in, f);
        for (int i = 0; i < BINS; i++) f[i] = fmaxf(f[i] / (1 << 17), 1e-10f);
        memcpy(s, f, sizeof w->spread[0]);
        for (int i = 0; i <= 1022; i++) s[i] = fmaxf(s[i], fmaxf(s[i + 1], s[i + 2]));
        for (int k = 0; k < 3; k++) {
            float *was = w->spread[(uint8_t)(at - (int[]){ 1, 3, 6 }[k])];
            for (int i = 0; i < BINS; i++) was[i] = fmaxf(was[i], s[i]);
        }
        at++;
        if (c + 1 >= 46) peaks(w, at, (uint32_t)(c + 1 - 46));
    }
    Bytes b = { 0 };
    const uint32_t head[] = { 0xcafe2580, 0, 0, 0x94119c00, 0, 0, 0, 3u << 27, 0, 0, (uint32_t)n + 3840, (15u << 19) + 0x40000, 0x40000000, 0 };
    put(&b, head, sizeof head);
    for (uint32_t i = 0; i < 4; i++) {
        Bytes *p = &w->bands[i];
        if (p->n) { put32(&b, 0x60030040 + i); put32(&b, (uint32_t)p->n); put(&b, p->d, p->n); put(&b, "\0\0\0", (4 - p->n % 4) % 4); }
        free(p->d);
    }
    free(w);
    uint32_t size = (uint32_t)b.n - 48;
    memcpy(b.d + 8, &size, 4); memcpy(b.d + 52, &size, 4);
    uint32_t crc = crc32_of(b.d + 8, b.n - 8);
    memcpy(b.d + 4, &crc, 4);
    *len = b.n;
    return b.d;
}

static size_t on_data(char *p, size_t s, size_t k, void *u) {
    Bytes *b = u;
    if (b->n + s * k > 4u << 20) return 0;
    put(b, p, s * k);
    return s * k;
}
static int on_step(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) { (void)a; (void)b; (void)c; (void)d; return ((int (*)(void))u)(); }
static void uuid(char out[40], int upper) {
    FILE *f = fopen("/proc/sys/kernel/random/uuid", "r");
    if (!f || !fgets(out, 37, f)) strcpy(out, "00000000-0000-4000-8000-000000000000");
    if (f) fclose(f);
    if (upper) for (char *c = out; *c; c++) if (*c >= 'a' && *c <= 'f') *c -= 32;
}

// Asks what the sound is: Shazam's answer (JSON, the caller's to free), or NULL with `status` 0
// when it couldn't be reached. Only the signature is sent; the place and time zone are made up.
char *shazam_ask(const float *samples, size_t n, long *status, long *wait_s, int (*cancelled)(void)) {
    *status = 0; *wait_s = 0;
    size_t len = 0;
    uint8_t *sig = shazam_signature(samples, n, &len);
    CURL *c = sig ? curl_easy_init() : NULL;
    size_t room = len * 4 / 3 + 1024;
    char *body = malloc(room), *code = malloc(len * 4 / 3 + 8), one[40], two[40], url[400];
    Bytes got = { 0 };
    if (c && body && code) {
        EVP_EncodeBlock((uint8_t *)code, sig, (int)len);
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        long long ms = t.tv_sec * 1000LL + t.tv_nsec / 1000000;
        snprintf(body, room, "{\"geolocation\":{\"altitude\":300,\"latitude\":45,\"longitude\":2},\"signature\":{\"samplems\":%zu,\"timestamp\":%lld,\"uri\":\"data:audio/vnd.shazam.sig;base64,%s\"},\"timestamp\":%lld,\"timezone\":\"Europe/Paris\"}", n / 16, ms, code, ms);
        uuid(one, 1); uuid(two, 0);
        snprintf(url, sizeof url, "https://amp.shazam.com/discovery/v5/en/US/android/-/tag/%s/%s?sync=true&webv3=true&sampling=true&connected=&shazamapiversion=v3&sharehub=true&video=v3", one, two);
        struct curl_slist *h = curl_slist_append(NULL, "Content-Type: application/json");
        h = curl_slist_append(h, "Content-Language: en_US");
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "Dalvik/2.1.0 (Linux; U; Android 6.0.1; SM-G920F Build/MMB29K)");
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 8000L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &got);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_step);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void *)cancelled);
        if (curl_easy_perform(c) == CURLE_OK) {
            curl_off_t after = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, status);
            curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &after);
            *wait_s = after > 3600 ? 3600 : (long)after;
        }
        curl_slist_free_all(h);
    }
    if (c) curl_easy_cleanup(c);
    free(sig); free(body); free(code);
    put(&got, "", 1);
    return (char *)got.d;
}
