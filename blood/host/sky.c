// The moving background: the playing cover blurred, tinted and slowly warped, as the Rust app
// draws it (`art.rs`, `shader.rs`). So blurred a picture fits in a few thousand pixels, which
// are worked out here and stretched over the window by the GPU.
#include "host.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define N 64
#define BINS 12
typedef float Px[3];

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static Px art[2][N * N];
static float bright[2];
static double changed, moved, last, beat_at;
static float beat;
static int serial;
// Each piece as last drawn: the cover's number, and where it was.
static struct { int serial; float at[8]; } drawn[5] = { { -1, { 0 } }, { -1, { 0 } }, { -1, { 0 } }, { -1, { 0 } }, { -1, { 0 } } };

static float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }
static float smooth(float a, float b, float x) { float t = clampf((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t); }
static float luma(const float *c) { return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2]; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void lift(const float *c, float cap, float *out) {
    float hi = fmaxf(fmaxf(c[0], c[1]), fmaxf(c[2], 1));
    float k = clampf(220 / hi, 1, cap);
    for (int i = 0; i < 3; i++) out[i] = floorf(fminf(c[i] * k, 255));
}

// The cover's strongest visible hue, and how colourful it is overall.
static float analyse(const Px *px, float *accent) {
    float sum[3] = { 0 }, chroma = 0, bins[BINS][5] = { { 0 } }, vivid = 0, n = N * N;
    for (int i = 0; i < N * N; i++) {
        float c[3] = { px[i][0] / 255, px[i][1] / 255, px[i][2] / 255 };
        for (int k = 0; k < 3; k++) sum[k] += c[k];
        float hi = fmaxf(c[0], fmaxf(c[1], c[2])), lo = fminf(c[0], fminf(c[1], c[2])), d = hi - lo;
        chroma += d;
        if (hi <= 0.45f) continue;
        float sat = d / hi, score = sat * sat * (1 - fabsf(hi - 0.75f)) * smooth(0.45f, 0.6f, hi);
        if (score <= 0.05f) continue;
        float h = hi == c[0] ? fmodf((c[1] - c[2]) / d + 6, 6) : hi == c[1] ? (c[2] - c[0]) / d + 2 : (c[0] - c[1]) / d + 4;
        int b = (int)(h / 6 * BINS);
        if (b > BINS - 1) b = BINS - 1;
        for (int k = 0; k < 3; k++) bins[b][k] += c[k] * score;
        bins[b][3] += score; bins[b][4] += 1; vivid += 1;
    }
    float mean[3] = { sum[0] / n * 255, sum[1] / n * 255, sum[2] / n * 255 };
    float colour = smooth(0.05f, 0.26f, clampf(chroma / n + vivid / n * 0.35f, 0, 1));
    float neutral = luma(mean) / 255 > 0.6f ? 140 : 210, best[5] = { 0 };
    // Each hue with its neighbours, so one on an edge isn't split.
    for (int i = 0; i < BINS; i++) {
        float g[5];
        for (int k = 0; k < 5; k++) g[k] = bins[(i + BINS - 1) % BINS][k] + bins[i][k] + bins[(i + 1) % BINS][k];
        if (bins[i][3] * 4 >= g[3] && g[4] / n >= 0.015f && g[3] >= best[3]) memcpy(best, g, sizeof g);
    }
    if (best[3] > 0) {
        float c[3] = { best[0] / best[3] * 255, best[1] / best[3] * 255, best[2] / best[3] * 255 };
        lift(c, 3.5f, accent);
    } else if (colour <= 0) accent[0] = accent[1] = accent[2] = neutral;
    else {
        lift(mean, 3, accent);
        float keep = fminf(colour * 2, 1);
        for (int k = 0; k < 3; k++) accent[k] = floorf(neutral + (accent[k] - neutral) * keep);
    }
    return colour;
}

static void blur(Px *px, Px *tmp) {
    enum { R = 6 };
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) for (int c = 0; c < 3; c++) {
            float acc = 0;
            for (int o = -R; o <= R; o++) {
                int sx = pass ? x : x + o, sy = pass ? y + o : y;
                sx = sx < 0 ? 0 : sx > N - 1 ? N - 1 : sx;
                sy = sy < 0 ? 0 : sy > N - 1 ? N - 1 : sy;
                acc += px[sy * N + sx][c];
            }
            tmp[y * N + x][c] = acc / (2 * R + 1);
        }
        memcpy(px, tmp, sizeof(Px) * N * N);
    }
}

static void take(Px *px, float b) {
    pthread_mutex_lock(&mu);
    memcpy(art[0], art[1], sizeof art[0]);
    memcpy(art[1], px, sizeof art[1]);
    bright[0] = bright[1];
    bright[1] = b;
    changed = now();
    serial++;
    pthread_mutex_unlock(&mu);
}

// Before any cover.
void sky_start(void) {
    Px *px = malloc(sizeof(Px) * N * N);
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
        float u = (float)x / N, v = (float)y / N, *p = px[y * N + x];
        p[0] = 40 + 70 * (1 - v) * u; p[1] = 18 + 10 * v; p[2] = 46 + 60 * v * (1 - u);
    }
    take(px, 0);
    take(px, 0);
    changed = 0;
    free(px);
}

// Takes a cover `N` pixels square; answers with the accent for the controls.
uint32_t sky_cover(const uint8_t *rgba) {
    Px *px = malloc(sizeof(Px) * N * N), *tmp = malloc(sizeof(Px) * N * N);
    for (int i = 0; i < N * N; i++) for (int c = 0; c < 3; c++) px[i][c] = rgba[i * 4 + c];
    float accent[3], colour = analyse(px, accent), tint[3], sum = 0;
    float k = luma(accent) > 110 ? 110 / luma(accent) : 1;
    for (int c = 0; c < 3; c++) tint[c] = accent[c] * k;
    for (int i = 0; i < N * N; i++) {
        float l = luma(px[i]) / 255, pull = (1 - smooth(0, 0.5f, l)) * 0.45f * colour;
        sum += l;
        for (int c = 0; c < 3; c++) px[i][c] += (tint[c] - px[i][c]) * pull;
    }
    for (int i = 0; i < 3; i++) blur(px, tmp);
    take(px, sum / (N * N));
    free(px); free(tmp);
    float t = clampf((90 - luma(accent)) / (255 - luma(accent)), 0, 1);
    uint32_t out = 0;
    for (int c = 0; c < 3; c++) out = out << 8 | (uint32_t)(accent[c] + (255 - accent[c]) * t);
    return out;
}

// The colours of a video's frame, for the light around it.
void sky_light(const uint8_t *rgbx, size_t stride, uint32_t w, uint32_t h) {
    Px *px = malloc(sizeof(Px) * N * N), *tmp = malloc(sizeof(Px) * N * N);
    float sum = 0;
    for (uint32_t y = 0; y < N; y++) for (uint32_t x = 0; x < N; x++) {
        const uint8_t *p = rgbx + (size_t)((y * 2 + 1) * h / (2 * N)) * stride + (size_t)((x * 2 + 1) * w / (2 * N)) * 4;
        for (int c = 0; c < 3; c++) px[y * N + x][c] = p[c];
        sum += luma(px[y * N + x]) / 255;
    }
    for (int i = 0; i < 3; i++) blur(px, tmp);
    take(px, sum / (N * N));
    free(px); free(tmp);
}

static float mod289(float x) { return x - floorf(x / 289) * 289; }
static float permute(float x) { return mod289((x * 34 + 1) * x); }
static float corner(float x, float y, float p) {
    float m = fmaxf(0.5f - x * x - y * y, 0), f = p * 0.024390243902439f, gx = 2 * (f - floorf(f)) - 1;
    float h = fabsf(gx) - 0.5f, a = gx - floorf(gx + 0.5f);
    m *= m; m *= m;
    return m * (1.79284291400159f - 0.85373472095314f * (a * a + h * h)) * (a * x + h * y);
}
static float noise(float x, float y) {
    float s = (x + y) * 0.366025403784439f, i = floorf(x + s), j = floorf(y + s), t = (i + j) * 0.211324865405187f;
    float x0 = x - i + t, y0 = y - j + t, a = x0 > y0, b = 1 - a, c = 0.211324865405187f;
    i = mod289(i); j = mod289(j);
    return 130 * (corner(x0, y0, permute(permute(j) + i)) + corner(x0 - a + c, y0 - b + c, permute(permute(j + b) + i + a))
        + corner(x0 - 1 + 2 * c, y0 - 1 + 2 * c, permute(permute(j + 1) + i + 1)));
}

static float shown_dim(float b, float dim, int keep) {
    if (!keep) return dim;
    float shown = b * dim * (1 - 0.335f);
    return shown <= 0.2f ? dim : dim * (0.2f + 0.1f * (1 - expf(-(shown - 0.2f) / 0.1f))) / shown;
}

static void sample(const Px *p, float u, float v, float *out) {
    float x = clampf(u * N - 0.5f, 0, N - 1), y = clampf(v * N - 0.5f, 0, N - 1);
    int x0 = (int)x, y0 = (int)y, x1 = x0 < N - 1 ? x0 + 1 : x0, y1 = y0 < N - 1 ? y0 + 1 : y0;
    float a = x - x0, b = y - y0;
    for (int c = 0; c < 3; c++) {
        float top = p[y0 * N + x0][c] * (1 - a) + p[y0 * N + x1][c] * a, low = p[y1 * N + x0][c] * (1 - a) + p[y1 * N + x1][c] * a;
        out[c] = top * (1 - b) + low * b;
    }
}

// Draws one piece of it `w` by `h`: the part of the window at `at` (x, y, width and height from 0
// to 1), darkened by at[4] for a pane. at[5] is how bright and at[6] how fast the listener wants
// it, at[7] whether bright covers are dimmed. Piece 4 is Now Playing's, brighter. 0 when it's as it was.
int32_t ytmh_sky(uint8_t *out, size_t n, uint32_t w, uint32_t h, int32_t moving, uint32_t piece, const float *at, size_t at_n) {
    if (n < (size_t)w * h * 4 || piece > 4 || at_n < 8) return 0;
    int full = piece == 4;
    double t = now(), dt = t - last;
    pthread_mutex_lock(&mu);
    float blend = smooth(0, 1, clampf((float)((t - changed) / 1.4), 0, 1));
    if (moving && dt > 0 && dt < 0.25) moved += dt * at[6];
    if (moving) last = t;
    if (!moving && drawn[piece].serial == serial && !memcmp(drawn[piece].at, at, sizeof drawn[piece].at)) { pthread_mutex_unlock(&mu); return 0; }
    drawn[piece].serial = blend >= 1 ? serial : -1;
    memcpy(drawn[piece].at, at, sizeof drawn[piece].at);
    // The pane's dark is laid over in linear light, as the GPU would.
    float pane = powf(1 - at[4], 1 / 2.2f);
    float b = bright[0] + (bright[1] - bright[0]) * blend, dim = shown_dim(b, fminf((full ? 0.85f : 0.5f) * at[5], 1), at[7] > 0);
    // The same for all the pieces of a frame, or they'd come apart at the edges.
    if (t - beat_at > 0.01) { float to = moving ? dsp_pulse() : 0; beat += (to - beat) * (to > beat ? 0.5f : 0.2f); beat_at = t; }
    float scale = (full ? 1.2f : 1.0f) + beat * (full ? 0.12f : 0.08f), strength = full ? 1.0f : 0.9f, sat = full ? 1.5f : 1.35f;
    float from = full ? 0.18f : 0.12f, to = full ? 0.42f : 0.55f, s = (float)moved * 0.05f;
    enum { GX = 20, GY = 12 };
    // The warp changes slowly across the picture: worked out at a few points and joined.
    float warp[GY + 1][GX + 1][2];
    for (int j = 0; j <= GY; j++) for (int i = 0; i <= GX; i++) {
        float u = ((float)i / GX - 0.5f) / scale + 0.5f, v = ((float)j / GY - 0.5f) / scale + 0.5f;
        float mid = (1 - smooth(0, 0.7f, hypotf(u - 0.5f, v - 0.5f))) * strength;
        warp[j][i][0] = (noise(u * 0.35f + s, v * 0.35f + s * 0.7f) * 0.65f + noise(u * 0.9f + s * 1.2f + 100, v * 0.9f - s) * 0.35f) * mid;
        warp[j][i][1] = (noise(u * 0.35f - s * 0.8f + 50, v * 0.35f + s * 0.5f + 50) * 0.65f + noise(u * 0.9f - s, v * 0.9f + s * 1.1f + 100) * 0.35f) * mid;
    }
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        float px = at[0] + (x + 0.5f) / w * at[2], py = at[1] + (y + 0.5f) / h * at[3], gx = px * GX, gy = py * GY, d[2];
        int i = (int)gx, j = (int)gy;
        float a = smooth(0, 1, gx - i), e = smooth(0, 1, gy - j);
        for (int c = 0; c < 2; c++) d[c] = (warp[j][i][c] * (1 - a) + warp[j][i + 1][c] * a) * (1 - e) + (warp[j + 1][i][c] * (1 - a) + warp[j + 1][i + 1][c] * a) * e;
        float u = clampf((px - 0.5f) / scale + 0.5f + d[0], 0, 1), v = clampf((py - 0.5f) / scale + 0.5f + d[1], 0, 1), new[3], old[3];
        sample(art[1], u, v, new);
        if (blend < 1) { sample(art[0], u, v, old); for (int c = 0; c < 3; c++) new[c] = old[c] + (new[c] - old[c]) * blend; }
        float k = (1 - ((px - 0.5f) * (px - 0.5f) + (py - 0.5f) * (py - 0.5f)) * 0.3f) * dim * pane * (1 - (from + (to - from) * py)), grey = luma(new);
        // Half a step of noise, or the darks would show their bands.
        float grain = ((x * 7 + y * 13 + (x ^ y) * 5) % 16) / 16.0f;
        uint8_t *o = out + ((size_t)y * w + x) * 4;
        for (int c = 0; c < 3; c++) o[c] = (uint8_t)clampf((grey + (new[c] - grey) * sat) * k + grain, 0, 255);
        o[3] = 255;
    }
    pthread_mutex_unlock(&mu);
    return 1;
}
