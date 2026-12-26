// Checks the sound's sums against what they should come to: ./sound. Built by tests/run.sh.
#include "../host.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct D { unsigned long id; const char *l; int p; const char *n, *m, *c; unsigned long ports; const int *k; const char *const *pn; const void *h; void *data;
    void *(*open)(const struct D *, unsigned long); void (*connect)(void *, unsigned long, float *); void (*activate)(void *); void (*run)(void *, unsigned long); } D;
extern const D *ladspa_descriptor(unsigned long);

enum { RATE = 48000, N = RATE };
static float in[2][N], out[2][N];
static const D *d;
static void *h;
static int bad;

static void pass(void) { d->run(h, N); }
static void tone(double hz, double left, double right) { for (int i = 0; i < N; i++) { double s = sin(2 * M_PI * hz * i / RATE); in[0][i] = (float)(s * left); in[1][i] = (float)(s * right); } }
static double db(int side) { double p = 0; for (int i = N / 2; i < N; i++) p += out[side][i] * out[side][i]; return 10 * log10(fmax(p / (N / 2) * 2, 1e-12)); }
static void near(const char *what, double got, double want, double by) { if (fabs(got - want) > by) { printf("%s: %.2f, not %.2f\n", what, got, want); bad = 1; } }

int main(void) {
    dsp_start();
    d = ladspa_descriptor(0);
    h = d->open(d, RATE);
    for (int i = 0; i < 2; i++) { d->connect(h, i, in[i]); d->connect(h, i + 2, out[i]); }

    tone(1000, 0.5, 0.5); pass(); pass();
    near("untouched", db(0), -6.02, 0.01);

    const float sliders[10] = { 6, 5, 4, 2, 0.5f, 0, -12, 0, 0, 3 }, hz[10] = { 31.25f, 62.5f, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };
    ytmh_eq(sliders, 10, 1, 0);
    for (int i = 0; i < 10; i++) { char s[32]; snprintf(s, sizeof s, "%g Hz", hz[i]); tone(hz[i], 0.1, 0.1); pass(); pass(); near(s, db(0) + 20, sliders[i], 0.3); }
    ytmh_eq(sliders, 10, 1, 1);
    tone(31.25, 1, 1); pass(); pass();
    if (db(0) > 0.1) { printf("the equalizer clips with clipping prevented: %.2f\n", db(0)); bad = 1; }
    ytmh_eq(sliders, 10, 0, 0);

    dsp_gain(0, 6);
    tone(300, 1, 1); pass(); pass();
    double top = 0;
    for (int i = 0; i < N; i++) top = fmax(top, fabs(out[0][i]));
    if (top > 0.9) { printf("a song turned up goes past the limiter: %.3f\n", top); bad = 1; }
    dsp_gain(0, 0);

    ytmh_stereo(0, 1, 0);
    tone(1000, 0.5, 0); pass(); pass();
    near("mono, left", db(0), -12.04, 0.05); near("mono, right", db(1), -12.04, 0.05);
    ytmh_stereo(0, 0, 1);
    tone(1000, 0.25, 0.25); pass(); pass();
    near("all to the right", db(1), -12.04 + 3.01, 0.05);
    if (db(0) > -60) { printf("balance leaves the far side on: %.1f\n", db(0)); bad = 1; }
    ytmh_stereo(3, 0, 0);
    tone(100, 0.5, 0.5); pass(); pass();
    near("crossfeed keeps bass in the middle", db(0), -6.02, 0.3);
    ytmh_stereo(0, 0, 0);

    ytmh_reverb(1, 2);
    tone(500, 0.3, 0.3); pass();
    tone(500, 0, 0); d->run(h, N);
    if (db(0) < -60) { printf("a big hall doesn't ring\n"); bad = 1; }
    for (int i = 0; i < N; i++) if (!isfinite(out[0][i])) { printf("the reverb breaks\n"); bad = 1; break; }
    ytmh_reverb(0, 0); pass(); pass();

    // Half way through a crossfade each song is 3 dB down, so together they're as loud.
    tone(1000, 0.5, 0.5);
    dsp_ramp(0, 1, 0, 1);
    pass();
    double p = 0;
    for (int i = N / 2 - 480; i < N / 2 + 480; i++) p += out[0][i] * out[0][i];
    near("half way out", 10 * log10(p / 480), -9.03, 0.2);
    if (!dsp_ramped(0)) { printf("the crossfade doesn't end\n"); bad = 1; }
    puts(bad ? "failed" : "ok");
    return bad;
}
