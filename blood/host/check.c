// Better Lyrics gives a day's pass to whoever gets through its browser check. The Rust app has
// a window for that page (`ytm-rs --turnstile PROFILE`), shown only when the check wants a
// person, and prints "token …". This runs it and hands back what it printed.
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

extern char **environ;

static void *run(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    char bin[4096], profile[4096];
    const char *off = getenv("YTM_CHECK"); // "0" in offscreen runs: it may open a window
    if (off && !strcmp(off, "0")) { net_answer(id, 0, NULL, 0); return NULL; }
    snprintf(bin, sizeof bin, "%s/.local/lib/ytm-rs/ytm-rs", getenv("HOME"));
    snprintf(profile, sizeof profile, "%s/webview-lyrics", host_data_dir());
    char *argv[] = { bin, "--turnstile", profile, "en-US", NULL };
    int out[2];
    uint8_t *said = malloc(8192);
    size_t n = 0;
    if (!said || pipe2(out, O_CLOEXEC)) { free(said); net_answer(id, 0, NULL, 0); return NULL; }
    posix_spawn_file_actions_t acts;
    posix_spawn_file_actions_init(&acts);
    posix_spawn_file_actions_adddup2(&acts, out[1], 1);
    posix_spawn_file_actions_addopen(&acts, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, bin, &acts, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&acts);
    close(out[1]);
    if (!rc) {
        ssize_t got;
        while (n < 8192 && ((got = read(out[0], said + n, 8192 - n)) > 0 || (got < 0 && errno == EINTR))) if (got > 0) n += (size_t)got;
    }
    close(out[0]);
    if (!rc) while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    net_answer(id, rc ? 0 : 200, said, n);
    return NULL;
}

void ytmh_browser_check(uint64_t id) {
    pthread_t t;
    if (pthread_create(&t, NULL, run, (void *)(uintptr_t)id)) net_answer(id, 0, NULL, 0);
    else pthread_detach(t);
}
