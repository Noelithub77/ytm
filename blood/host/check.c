// Better Lyrics gives a day's pass to whoever gets through its browser check. The Rust app has
// a window for that page (`ytm-rs --turnstile PROFILE`), shown only when the check wants a
// person, and prints "token …". This runs it and hands back what it printed; and the same for
// `ytm-login`, the Google sign-in window (login/login.c).
#include "host.h"
#include <errno.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>


typedef struct { uint64_t id; int login; } Job;

static void *run(void *arg) {
    Job job = *(Job *)arg;
    free(arg);
    uint64_t id = job.id;
    char bin[4096], profile[4096];
    const char *off = getenv("YTM_CHECK"); // "0" in offscreen runs: it may open a window
    if (off && !strcmp(off, "0")) { net_answer(id, 0, NULL, 0); return NULL; }
    if (job.login) {
        // Installed beside the app.
        ssize_t len = readlink("/proc/self/exe", bin, sizeof bin - 16);
        bin[len > 0 ? len : 0] = 0;
        char *cut = strrchr(bin, '/');
        strcpy(cut ? cut + 1 : bin, "ytm-login");
    } else snprintf(bin, sizeof bin, "%s/.local/lib/ytm-rs/ytm-rs", getenv("HOME"));
    snprintf(profile, sizeof profile, "%s/webview-lyrics", host_data_dir());
    char *check[] = { bin, "--turnstile", profile, "en-US", NULL }, *login[] = { bin, NULL };
    char **argv = job.login ? login : check;
    enum { MOST = 65536 };
    int out[2];
    uint8_t *said = malloc(MOST);
    size_t n = 0;
    if (!said || pipe2(out, O_CLOEXEC)) { free(said); net_answer(id, 0, NULL, 0); return NULL; }
    posix_spawn_file_actions_t acts;
    posix_spawn_file_actions_init(&acts);
    posix_spawn_file_actions_adddup2(&acts, out[1], 1);
    posix_spawn_file_actions_addopen(&acts, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, bin, &acts, NULL, argv, host_env());
    posix_spawn_file_actions_destroy(&acts);
    close(out[1]);
    if (!rc) {
        ssize_t got;
        while (n < MOST && ((got = read(out[0], said + n, MOST - n)) > 0 || (got < 0 && errno == EINTR))) if (got > 0) n += (size_t)got;
    }
    close(out[0]);
    if (!rc) while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    net_answer(id, rc ? 0 : 200, said, n);
    return NULL;
}

static void begin(uint64_t id, int login) {
    pthread_t t;
    Job *job = malloc(sizeof *job);
    if (job) *job = (Job){ id, login };
    if (!job || pthread_create(&t, NULL, run, job)) { free(job); net_answer(id, 0, NULL, 0); }
    else pthread_detach(t);
}

void ytmh_browser_check(uint64_t id) { begin(id, 0); }
void ytmh_sign_in(uint64_t id) { begin(id, 1); }
