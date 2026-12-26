// Everything done to the sound between mpv's decoder and the device: the song's own level, the
// equalizer, crossfeed, mono, balance, reverb, a crossfade's ramps and a peak limiter, and what
// the visualizer hears. mpv loads this very library as its audio filter (LADSPA's interface), so
// a slider writes a number here and the sound glides to it, with nothing rebuilt.
// The sums are the Rust app's (src/audio/*.rs).
#include "host.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { BANDS = 10, BARS = 24, BLOCK = 64, WINDOW = 1024, HISTORY = 64 };
static const float FREQ[BANDS] = { 31.25f, 62.5f, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };

static _Atomic float want_eq[BANDS], want_pre, want_pan, want_wet, want_mono;
static _Atomic int want_feed, want_room, want_bars, want_pulse;

typedef struct { double b0, b1, b2, a1, a2; } Coefs;
typedef struct { float line[8192]; int len, at; float store; } Delay;

typedef struct {
    double rate;
    float *in[2], *out[2];
    // Set from other threads.
    _Atomic float want_gain;       // the song's own level
    _Atomic float env_to, env_secs; // a crossfade's ramp
    _Atomic int env_snap;
    _Atomic uint32_t quiet_ms;     // how long it has been silent
    _Atomic int env_done;
    // The audio thread's own.
    float eq[BANDS], pre, pre_to, gain, env, pan, mono, mix, wet, side[2], feedback, damp;
    Coefs c[BANDS];
    double z[BANDS][2][2];
    int feed;
    double fc[6], lo[2], hi[2], last[2];
    Delay *comb[2], *pass[2];
    float delay[2][512];
    int at, look;
    float hold, lim;
    // The visualizer: a band-pass each.
    float bp[BARS][3], bz[BARS][4], power[BARS], shown[BARS], rms, smooth;
    int counted;
} Deck;

static Deck deck[2];
// What it heard, kept a little: the filter runs ahead of the speakers.
static struct { float bars[BARS], level; } heard[HISTORY];
static _Atomic uint32_t heard_n;
static _Atomic int heard_deck;

static float toward(float v, float to, float step) { return fabsf(to - v) <= step ? to : v + copysignf(step, to - v); }

static Coefs peak(int i, double db, double rate) {
    if (FREQ[i] >= rate * 0.45) return (Coefs){ 1, 0, 0, 0, 0 };
    double a = pow(10, db / 40), w = 2 * M_PI * FREQ[i] / rate, s = sin(w), c = cos(w);
    double alpha = s * sinh(asinh(0.5) * w / s), a0 = 1 + alpha / a;
    return (Coefs){ (1 + alpha * a) / a0, -2 * c / a0, (1 - alpha * a) / a0, -2 * c / a0, (1 - alpha / a) / a0 };
}

static double power_at(const Coefs *c, double f, double rate) {
    double s = sin(M_PI * f / rate), p = 4 * s * s;
    double n = (c->b0 + c->b1 + c->b2) * (c->b0 + c->b1 + c->b2) - p * (c->b0 * c->b1 + c->b1 * c->b2 + 4 * c->b0 * c->b2) + p * p * c->b0 * c->b2;
    double d = (1 + c->a1 + c->a2) * (1 + c->a1 + c->a2) - p * (c->a1 + c->a1 * c->a2 + 4 * c->a2) + p * p * c->a2;
    return n / d;
}

// The gain each band needs of its own for the curve they make together to meet every slider:
// neighbours spill into each other. Least squares, after Välimäki and Liski (2017).
static void fit(const float *sliders, float *out) {
    const double rate = 48000;
    double at[BANDS];
    int flat = 1;
    for (int i = 0; i < BANDS; i++) { at[i] = 17; out[i] = 0; flat &= sliders[i] == 0; }
    if (flat) return;
    for (int round = 0; round < 3; round++) {
        double a[BANDS][BANDS] = { 0 }, b[BANDS] = { 0 }, x[BANDS];
        Coefs c[BANDS];
        for (int m = 0; m < BANDS; m++) c[m] = peak(m, at[m], rate);
        for (int k = 0; k < 2 * BANDS - 1; k++) {
            int i = k / 2, j = (k + 1) / 2;
            double f = sqrt((double)FREQ[i] * FREQ[j]), t = (sliders[i] + sliders[j]) / 2.0, w = k % 2 ? 1 : 30, row[BANDS];
            for (int m = 0; m < BANDS; m++) row[m] = 10 * log10(power_at(&c[m], f, rate)) / at[m];
            for (int p = 0; p < BANDS; p++) { b[p] += w * row[p] * t; for (int q = 0; q < BANDS; q++) a[p][q] += w * row[p] * row[q]; }
        }
        // Positive definite: no pivoting needed.
        for (int p = 0; p < BANDS; p++) for (int r = p + 1; r < BANDS; r++) {
            double k = a[r][p] / a[p][p];
            for (int q = p; q < BANDS; q++) a[r][q] -= k * a[p][q];
            b[r] -= k * b[p];
        }
        for (int p = BANDS - 1; p >= 0; p--) {
            double s = b[p];
            for (int q = p + 1; q < BANDS; q++) s -= a[p][q] * x[q];
            x[p] = s / a[p][p];
        }
        for (int m = 0; m < BANDS; m++) { out[m] = (float)fmax(-36, fmin(36, x[m])); at[m] = fmax(1, fmin(36, fabs(x[m]))); }
    }
}

// The curve the sliders make, `n` points from the first band to the last, in dB.
void ytmh_eq_curve(const float *sliders, size_t sn, float *out, size_t n) {
    float own[BANDS];
    if (sn < BANDS) return;
    fit(sliders, own);
    Coefs c[BANDS];
    for (int m = 0; m < BANDS; m++) c[m] = peak(m, own[m], 48000);
    for (size_t k = 0; k < n; k++) {
        double p = 1, f = FREQ[0] * pow(2, 9.0 * (double)k / (double)(n > 1 ? n - 1 : 1));
        for (int m = 0; m < BANDS; m++) p *= power_at(&c[m], f, 48000);
        out[k] = (float)(10 * log10(p));
    }
}

void ytmh_eq(const float *sliders, size_t sn, uint32_t on, uint32_t no_clip) {
    float own[BANDS] = { 0 }, curve[181], top = 0;
    if (sn < BANDS) return;
    if (on) fit(sliders, own);
    if (on && no_clip) { ytmh_eq_curve(sliders, sn, curve, 181); for (int i = 0; i < 181; i++) top = fmaxf(top, curve[i]); }
    for (int i = 0; i < BANDS; i++) atomic_store(&want_eq[i], own[i]);
    atomic_store(&want_pre, -top);
}

void ytmh_stereo(uint32_t crossfeed, uint32_t mono, float balance) {
    atomic_store(&want_feed, crossfeed > 3 ? 0 : (int)crossfeed);
    atomic_store(&want_mono, mono ? 1 : 0);
    atomic_store(&want_pan, fmaxf(-1, fminf(1, balance)));
}

void ytmh_reverb(float amount, uint32_t room) {
    atomic_store(&want_room, room > 2 ? 0 : (int)room);
    atomic_store(&want_wet, fmaxf(0, fminf(1, amount)));
}

void dsp_gain(int d, double db) { atomic_store(&deck[d].want_gain, (float)pow(10, db / 20)); }

void dsp_ramp(int d, float from, float to, float secs) {
    atomic_store(&deck[d].env_done, 0);
    atomic_store(&deck[d].env_secs, secs);
    atomic_store(&deck[d].env_to, to);
    if (from >= 0) atomic_store(&deck[d].env_snap, 1 + (int)(from * 1000));
    if (to > 0) atomic_store(&heard_deck, d);
}

int dsp_ramped(int d) { return atomic_load(&deck[d].env_done); }
uint32_t dsp_quiet_ms(int d) { return atomic_load(&deck[d].quiet_ms); }

void ytmh_bars_on(uint32_t on, uint32_t pulse) { atomic_store(&want_bars, on != 0); atomic_store(&want_pulse, pulse != 0); }
float dsp_pulse(void) { float b[BARS + 1]; if (!atomic_load(&want_pulse)) return 0; ytmh_bars(b, BARS + 1); return fminf(b[BARS], 0.5f); }

// The bars and, after them, how loud it is: as it was when what's coming out now went by.
void ytmh_bars(float *out, size_t n) {
    uint32_t at = atomic_load(&heard_n), back = 10; // about 0.2 s, mpv's own buffer
    if (n < BARS + 1) return;
    if (at < back) { memset(out, 0, sizeof(float) * (BARS + 1)); return; }
    memcpy(out, heard[(at - back) % HISTORY].bars, sizeof(float) * BARS);
    out[BARS] = heard[(at - back) % HISTORY].level;
}

static void feed_set(Deck *d, int kind) {
    static const double CUT[4] = { 0, 650, 700, 700 }, DOWN[4] = { 0, 9.5, 6, 4.5 };
    d->feed = kind;
    memset(d->lo, 0, sizeof d->lo); memset(d->hi, 0, sizeof d->hi); memset(d->last, 0, sizeof d->last);
    if (!kind) return;
    double lo_db = DOWN[kind] * -5 / 6 - 3, hi_db = DOWN[kind] / 6 - 3, gl = pow(10, lo_db / 20), gh = 1 - pow(10, hi_db / 20);
    double cut = CUT[kind] * pow(2, (lo_db - 20 * log10(gh)) / 12), xl = exp(-2 * M_PI * CUT[kind] / d->rate), xh = exp(-2 * M_PI * cut / d->rate);
    double c[6] = { gl * (1 - xl), xl, 1 - gh * (1 - xh), -xh, xh, 1 / (1 - gh + gl) };
    memcpy(d->fc, c, sizeof c);
}

static void room_open(Deck *d) {
    static const int COMB[8] = { 1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617 }, PASS[4] = { 556, 441, 341, 225 };
    for (int s = 0; s < 2; s++) {
        d->comb[s] = calloc(8, sizeof(Delay));
        d->pass[s] = calloc(4, sizeof(Delay));
        for (int i = 0; i < 12; i++) {
            Delay *l = i < 8 ? &d->comb[s][i] : &d->pass[s][i - 8];
            int n = (int)lround(((i < 8 ? COMB[i] : PASS[i - 8]) + s * 23) * d->rate / 44100);
            l->len = n < 1 ? 1 : n > 8192 ? 8192 : n;
        }
    }
}
static void room_close(Deck *d) {
    for (int s = 0; s < 2; s++) { free(d->comb[s]); free(d->pass[s]); d->comb[s] = d->pass[s] = NULL; }
}

static float room_run(Deck *d, int s, float x) {
    float sum = 0;
    for (int i = 0; i < 8; i++) {
        Delay *l = &d->comb[s][i];
        float o = l->line[l->at];
        l->store = o + (l->store - o) * d->damp;
        l->line[l->at] = x + l->store * d->feedback;
        if (++l->at == l->len) l->at = 0;
        sum += o;
    }
    for (int i = 0; i < 4; i++) {
        Delay *l = &d->pass[s][i];
        float o = l->line[l->at];
        l->line[l->at] = sum + o * 0.5f;
        if (++l->at == l->len) l->at = 0;
        sum = o - sum;
    }
    return sum;
}

// What the visualizer and the silence at a song's end go by: the song as it is.
static void listen(Deck *d, float x) {
    int bars = atomic_load_explicit(&want_bars, memory_order_relaxed);
    d->rms += x * x;
    for (int i = 0; bars && i < BARS; i++) {
        float *c = d->bp[i], *z = d->bz[i], y = c[0] * (x - z[1]) - c[1] * z[2] - c[2] * z[3];
        z[1] = z[0]; z[0] = x; z[3] = z[2]; z[2] = fabsf(y) < 1e-20f ? 0 : y;
        d->power[i] += y * y;
    }
    if (++d->counted < WINDOW) return;
    float rms = sqrtf(d->rms / WINDOW);
    d->smooth += (rms - d->smooth) * (rms > d->smooth ? 0.6f : 0.08f);
    uint32_t q = atomic_load(&d->quiet_ms);
    atomic_store(&d->quiet_ms, rms < 0.001f ? q + (uint32_t)(WINDOW * 1000 / d->rate) : 0);
    for (int i = 0; i < BARS; i++) {
        float v = (10 * log10f(fmaxf(d->power[i] / WINDOW * 2, 1e-12f)) + 60) / 60;
        v = fmaxf(0, fminf(1, v));
        d->shown[i] += (v - d->shown[i]) * (v > d->shown[i] ? 0.6f : 0.15f);
        d->power[i] = 0;
    }
    if (atomic_load(&heard_deck) == d - deck) {
        uint32_t n = atomic_load(&heard_n);
        memcpy(heard[n % HISTORY].bars, d->shown, sizeof d->shown);
        heard[n % HISTORY].level = d->smooth;
        atomic_store(&heard_n, n + 1);
    }
    d->rms = 0; d->counted = 0;
}

static void run(void *h, unsigned long n) {
    Deck *d = h;
    const float ms = 1000 / (float)d->rate, eps = 1e-20f;
    for (unsigned long i = 0; i < n; i++) {
        if (i % BLOCK == 0) {
            // The equalizer moves 60 dB a second at least, so a preset lands in a tenth.
            for (int b = 0; b < BANDS; b++) {
                float to = atomic_load(&want_eq[b]);
                if (d->eq[b] == to) continue;
                d->eq[b] = toward(d->eq[b], to, fmaxf(0.08f, fabsf(to - d->eq[b]) * 0.06f));
                d->c[b] = peak(b, d->eq[b], d->rate);
            }
            d->pre_to = powf(10, atomic_load(&want_pre) / 20);
            int room = atomic_load(&want_room);
            d->feedback = room == 0 ? 0.80f : room == 1 ? 0.88f : 0.93f;
            d->damp = room == 0 ? 0.35f : room == 1 ? 0.25f : 0.2f;
        }
        int snap = atomic_load_explicit(&d->env_snap, memory_order_relaxed);
        if (snap) { d->env = (float)(snap - 1) / 1000; atomic_store(&d->env_snap, 0); }
        float to = atomic_load_explicit(&d->env_to, memory_order_relaxed);
        if (d->env != to) {
            float secs = atomic_load_explicit(&d->env_secs, memory_order_relaxed);
            d->env = toward(d->env, to, secs > 0 ? 1 / (secs * (float)d->rate) : 1);
            if (d->env == to) atomic_store(&d->env_done, 1);
        }
        d->gain = toward(d->gain, atomic_load_explicit(&d->want_gain, memory_order_relaxed), ms / 100);
        d->pre = toward(d->pre, d->pre_to, ms / 50);
        float x[2] = { d->in[0][i], d->in[1][i] };
        for (int c = 0; c < 2; c++) if (!isfinite(x[c])) x[c] = 0;
        listen(d, (x[0] + x[1]) / 2);
        // Equal power, so the middle of a crossfade doesn't dip.
        float level = d->gain * d->pre * (d->env >= 1 ? 1 : sinf(d->env * (float)M_PI_2));
        for (int c = 0; c < 2; c++) {
            double v = x[c] * level;
            for (int b = 0; b < BANDS; b++) {
                if (d->eq[b] == 0) continue;
                const Coefs *k = &d->c[b];
                double *z = d->z[b][c], y = k->b0 * v + z[0];
                z[0] = k->b1 * v - k->a1 * y + z[1];
                z[1] = k->b2 * v - k->a2 * y;
                if (fabs(z[0]) < eps) z[0] = 0;
                if (fabs(z[1]) < eps) z[1] = 0;
                v = y;
            }
            x[c] = (float)v;
        }
        float mono = atomic_load_explicit(&want_mono, memory_order_relaxed), pan = atomic_load_explicit(&want_pan, memory_order_relaxed);
        int feed = atomic_load_explicit(&want_feed, memory_order_relaxed);
        if (d->mix == 0 && d->feed != feed) feed_set(d, feed);
        d->mix = toward(d->mix, d->feed && d->feed == feed && mono == 0, ms / 20);
        d->mono = toward(d->mono, mono, ms / 20);
        if (d->pan != pan || d->side[0] == 0) {
            d->pan = toward(d->pan, pan, ms / 10);
            float t = (d->pan + 1) * (float)M_PI_4;
            d->side[0] = d->pan == 0 ? 1 : fmaxf(1e-9f, (float)M_SQRT2 * cosf(t));
            d->side[1] = d->pan == 0 ? 1 : (float)M_SQRT2 * sinf(t);
        }
        if (d->mix > 0) {
            for (int c = 0; c < 2; c++) {
                d->lo[c] = d->fc[0] * x[c] + d->fc[1] * d->lo[c];
                d->hi[c] = d->fc[2] * x[c] + d->fc[3] * d->last[c] + d->fc[4] * d->hi[c];
                d->last[c] = x[c];
                if (fabs(d->lo[c]) < eps) d->lo[c] = 0;
                if (fabs(d->hi[c]) < eps) d->hi[c] = 0;
            }
            for (int c = 0; c < 2; c++) x[c] += d->mix * ((float)((d->hi[c] + d->lo[1 - c]) * d->fc[5]) - x[c]);
        }
        if (d->mono > 0) { float mid = (x[0] + x[1]) / 2; for (int c = 0; c < 2; c++) x[c] += d->mono * (mid - x[c]); }
        x[0] *= d->side[0]; x[1] *= d->side[1];
        float wet = atomic_load_explicit(&want_wet, memory_order_relaxed);
        if (wet > 0 && !d->comb[0]) room_open(d);
        if (d->comb[0]) {
            d->wet = toward(d->wet, wet, ms / 50);
            float in = (x[0] + x[1]) * 0.015f + eps;
            for (int c = 0; c < 2; c++) x[c] = x[c] * (1 - 0.25f * d->wet) + room_run(d, c, in) * 0.6f * d->wet;
            if (d->wet == 0 && wet == 0) room_close(d);
        }
        // The limiter: down within the 2 ms it looks ahead, back over a tenth of a second.
        float top = fmaxf(fabsf(x[0]), fabsf(x[1])), need = top > 0.891f ? 0.891f / top : 1;
        d->hold = fminf(need, d->hold + (1 - d->hold) * (ms / 100));
        d->lim = d->hold < d->lim ? d->lim + (d->hold - d->lim) * (6 / (float)d->look) : d->hold;
        for (int c = 0; c < 2; c++) { float o = d->delay[c][d->at]; d->delay[c][d->at] = x[c]; d->out[c][i] = o * fminf(d->lim, 1); }
        if (++d->at >= d->look) d->at = 0;
    }
}

// LADSPA's interface, version 1.1, as much of it as a filter needs.
typedef struct { int hint; float low, high; } Hint;
typedef struct Descriptor {
    unsigned long id; const char *label; int properties; const char *name, *maker, *copyright;
    unsigned long ports; const int *port_kinds; const char *const *port_names; const Hint *hints; void *data;
    void *(*instantiate)(const struct Descriptor *, unsigned long);
    void (*connect_port)(void *, unsigned long, float *);
    void (*activate)(void *);
    void (*run)(void *, unsigned long);
    void (*run_adding)(void *, unsigned long);
    void (*set_run_adding_gain)(void *, float);
    void (*deactivate)(void *);
    void (*cleanup)(void *);
} Descriptor;

static void connect_port(void *h, unsigned long port, float *at) { Deck *d = h; if (port < 2) d->in[port] = at; else d->out[port - 2] = at; }
static void done(void *h) { (void)h; }

// Each player has a deck of its own, kept from song to song: a room rings on into the next.
static void *open_deck(const Descriptor *of, unsigned long rate) {
    Deck *d = &deck[of->id - 1];
    if (d->rate == (double)rate) return d;
    d->rate = (double)rate;
    room_close(d);
    d->wet = 0;
    d->look = (int)(rate / 500) > 511 ? 511 : (int)(rate / 500);
    d->at = 0;
    memset(d->delay, 0, sizeof d->delay);
    memset(d->z, 0, sizeof d->z);
    memset(d->bz, 0, sizeof d->bz);
    d->lim = d->hold = 1;
    for (int b = 0; b < BANDS; b++) { d->eq[b] = atomic_load(&want_eq[b]); d->c[b] = peak(b, d->eq[b], d->rate); }
    d->pre = powf(10, atomic_load(&want_pre) / 20);
    d->gain = atomic_load(&d->want_gain);
    feed_set(d, atomic_load(&want_feed));
    float high = fminf(16000, (float)rate * 0.45f), step = powf(high / 40, 1.0f / (BARS - 1)), q = sqrtf(step) / (step - 1);
    for (int i = 0; i < BARS; i++) {
        float w = 2 * (float)M_PI * 40 * powf(step, (float)i) / (float)rate, al = sinf(w) / (2 * q), a0 = 1 + al;
        d->bp[i][0] = al / a0; d->bp[i][1] = -2 * cosf(w) / a0; d->bp[i][2] = (1 - al) / a0;
    }
    return d;
}

const Descriptor *ladspa_descriptor(unsigned long i) {
    static const int KIND[4] = { 9, 9, 10, 10 }; // audio in, audio out
    static const char *const NAME[4] = { "Left in", "Right in", "Left out", "Right out" };
    static const Hint HINT[4];
#define DECK(n, l) { n, l, 0, l, "ytm", "", 4, KIND, NAME, HINT, NULL, open_deck, connect_port, NULL, run, NULL, NULL, done, done }
    static const Descriptor D[2] = { DECK(1, "deck0"), DECK(2, "deck1") };
#undef DECK
    return i < 2 ? &D[i] : NULL;
}

void dsp_start(void) {
    for (int i = 0; i < 2; i++) { atomic_store(&deck[i].want_gain, 1); atomic_store(&deck[i].env_to, 1); deck[i].env = 1; }
}
