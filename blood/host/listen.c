// "Recognize song": listens to what the computer plays (the output's monitor, through
// `parec`, never the microphone) and asks Shazam about it after 4, 8 and 12 seconds, each time
// about all it has heard, until there's an answer.
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { RATE = 16000, MOST = 13 * RATE, BARS = 24, N = 2048, QUIET_MS = 10000 };
static const int64_t ask_at[] = { 4000, 8000, 12000 };

typedef struct { uint64_t id; uint32_t skip_ms, run; } Job;
typedef struct { float *heard; size_t n; char *said; long status, wait_s; _Atomic int done; } Question;

static _Atomic uint32_t run_now, phase; // phase: LISTEN_*
static _Atomic int64_t not_before;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static float bars[BARS];
static _Thread_local uint32_t mine;

static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static int cancelled(void) { return atomic_load(&run_now) != mine; }

typedef struct { Question *q; uint32_t run; } Asking;
static void *ask(void *arg) {
    Asking a = *(Asking *)arg;
    free(arg);
    mine = a.run;
    a.q->said = shazam_ask(a.q->heard, a.q->n, &a.q->status, &a.q->wait_s, cancelled);
    atomic_store(&a.q->done, 1);
    return NULL;
}

// 24 bars from low to high, 0 to 1, of the latest sound. Music is quieter up high: tilted
// 3 dB an octave about 1 kHz, so they're about as busy across.
static void meter(const float *latest) {
    float power[N / 2 + 1], to[BARS];
    shazam_spectrum(latest, power);
    for (int b = 0; b < BARS; b++) {
        float lo = 60 * powf(8000 / 60.0f, (float)b / BARS), hi = 60 * powf(8000 / 60.0f, (float)(b + 1) / BARS), hz = (float)RATE / N, top = 0;
        int i = (int)(lo / hz), end = (int)(hi / hz);
        do top = fmaxf(top, power[i]); while (++i < end && i <= N / 2);
        float db = 10 * log10f(fmaxf(top / (N / 4.0f * N / 4.0f), 1e-18f)) + 3 * log2f(lo / 1000);
        to[b] = fminf(fmaxf((db + 70) / 58, 0), 1);
    }
    pthread_mutex_lock(&mu);
    memcpy(bars, to, sizeof bars);
    pthread_mutex_unlock(&mu);
}

static pid_t record(int *from) {
    const char *bin = getenv("YTM_PAREC"); // tests hand it a file's sound instead
    char *argv[] = { (char *)(bin && *bin ? bin : "parec"), "--device=@DEFAULT_MONITOR@", "--raw", "--format=float32le", "--channels=1", "--rate=16000", "--latency-msec=50", "--client-name=ytm", NULL };
    int out[2];
    if (pipe2(out, O_CLOEXEC)) return 0;
    posix_spawn_file_actions_t acts;
    posix_spawn_file_actions_init(&acts);
    posix_spawn_file_actions_adddup2(&acts, out[1], 1);
    posix_spawn_file_actions_addopen(&acts, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&acts, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv[0], &acts, NULL, argv, host_env());
    posix_spawn_file_actions_destroy(&acts);
    close(out[1]);
    if (rc) { close(out[0]); return 0; }
    *from = out[0];
    return pid;
}

// What it comes to: Shazam's answer, or "" for no match, or "failed …" with the reason.
static char *listen_to(const Job *job) {
    int64_t wait = (atomic_load(&not_before) - now_ms() + 999) / 1000;
    char why[96];
    if (wait > 0) { snprintf(why, sizeof why, "failed Too many tries. Again in %lld s.", (long long)wait); return strdup(why); }
    int from = -1;
    pid_t pid = record(&from);
    if (!pid) return strdup("failed Needs parec, from the libpulse package");
    float *heard = malloc(MOST * sizeof *heard);
    uint8_t odd[4];
    size_t n = 0, half = 0, metered = 0, asked = 0;
    int64_t start = now_ms();
    int next = 0, due = 0, any = 0, recording = 1;
    Question *q = NULL;
    pthread_t asker;
    char *said = NULL;
    while (heard && !said && !cancelled()) {
        struct pollfd p = { .fd = recording ? from : -1, .events = POLLIN };
        poll(&p, 1, 30);
        int64_t t = now_ms() - start;
        if (p.revents) {
            uint8_t b[16384];
            ssize_t got = read(from, b, sizeof b);
            if (got == 0 || (got < 0 && errno != EINTR)) { said = strdup(t < 1000 ? "failed There's no sound output to listen to" : "failed The sound output changed. Try again."); break; }
            // Our own pause fades out first: not worth hearing.
            if (got > 0 && t >= job->skip_ms) {
                for (ssize_t i = 0; i < got; i++) {
                    odd[half++] = b[i];
                    if (half < 4) continue;
                    half = 0;
                    float x;
                    memcpy(&x, odd, 4);
                    if (n < MOST) heard[n++] = isfinite(x) ? x : 0;
                    if (!any && fabsf(x) > 1e-4f) { any = 1; atomic_store(&phase, LISTEN_HEARS); }
                }
            }
            if (n >= N && n >= metered + RATE / 30) { metered = n; meter(heard + n - N); }
        }
        if (recording && t >= ask_at[next]) {
            due = 1;
            if (++next == 3) { recording = 0; atomic_store(&phase, LISTEN_ASKS); }
        }
        if (q && atomic_load(&q->done)) {
            pthread_join(asker, NULL);
            if (q->status == 429) {
                long s = q->wait_s ? q->wait_s : 60;
                atomic_store(&not_before, now_ms() + s * 1000);
                snprintf(why, sizeof why, "failed Too many tries. Again in %ld s.", s);
                said = strdup(why);
            } else if (q->status == 0) said = strdup("failed Couldn't reach Shazam. Check your connection.");
            else if (q->status / 100 != 2) said = strdup("failed Shazam didn't answer. Try again in a moment.");
            else if (strstr(q->said, "\"track\":")) { said = q->said; q->said = NULL; }
            free(q->said); free(q->heard); free(q);
            q = NULL;
        }
        // Not about silence, nor again about the same sound.
        if (due && !q && !said) {
            due = 0;
            if (any && n > asked && n >= 2 * RATE) {
                asked = n;
                Asking *a = malloc(sizeof *a);
                q = calloc(1, sizeof *q);
                if (q) q->heard = malloc(n * sizeof *heard);
                if (a && q && q->heard) { memcpy(q->heard, heard, n * sizeof *heard); q->n = n; *a = (Asking){ q, job->run }; }
                if (!a || !q || !q->heard || pthread_create(&asker, NULL, ask, a)) { free(a); if (q) free(q->heard); free(q); q = NULL; said = strdup("failed Out of memory"); }
            }
        }
        if (!said && !any && t >= QUIET_MS + job->skip_ms) said = strdup("failed Nothing is playing");
        if (!said && !recording && !due && !q) said = strdup("");
    }
    if (q) { pthread_join(asker, NULL); free(q->said); free(q->heard); free(q); }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    close(from);
    free(heard);
    return said ? said : strdup("cancelled");
}

static void *run(void *arg) {
    Job job = *(Job *)arg;
    free(arg);
    mine = job.run;
    char *said = listen_to(&job);
    if (!cancelled()) atomic_store(&phase, LISTEN_OFF);
    net_answer(job.id, 200, (uint8_t *)said, said ? strlen(said) : 0);
    return NULL;
}

void ytmh_listen(uint64_t id, uint32_t skip_ms) {
    pthread_t t;
    Job *job = malloc(sizeof *job);
    if (job) *job = (Job){ id, skip_ms, atomic_fetch_add(&run_now, 1) + 1 };
    pthread_mutex_lock(&mu);
    memset(bars, 0, sizeof bars);
    pthread_mutex_unlock(&mu);
    atomic_store(&phase, LISTEN_WAITS);
    if (!job || pthread_create(&t, NULL, run, job)) { free(job); net_answer(id, 0, NULL, 0); }
    else pthread_detach(t);
}
void ytmh_listen_stop(void) { atomic_fetch_add(&run_now, 1); atomic_store(&phase, LISTEN_OFF); }
uint32_t ytmh_listening(float *out, size_t n) {
    pthread_mutex_lock(&mu);
    for (size_t i = 0; i < n && i < BARS; i++) out[i] = bars[i];
    pthread_mutex_unlock(&mu);
    return atomic_load(&phase);
}
