// Only one copy may run: of many started at once one stays, the rest hand over and leave,
// and the next one can start as soon as it's gone, however it ended.
#include "../host.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

void window_focus(void) {}
static int bad;
static void check(int ok, const char *what) { if (!ok) { printf("FAILED %s\n", what); bad = 1; } }

static struct sockaddr_un at = { .sun_family = AF_UNIX };
static int listen_here(void) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    unlink(at.sun_path);
    if (bind(s, (struct sockaddr *)&at, sizeof at) || listen(s, 16)) { perror("listen"); exit(1); }
    return s;
}

int main(void) {
    snprintf(at.sun_path, sizeof at.sun_path, "%s/ytm.sock", getenv("XDG_RUNTIME_DIR"));
    enum { N = 8 };
    pid_t pid[N];
    int up[2];
    if (pipe(up)) return 1;
    for (int i = 0; i < N; i++) if (!(pid[i] = fork())) {
        if (!ytmh_claim((const uint8_t *)"", 0)) _exit(0);
        usleep(300000); // the others arrive before this one listens
        listen_here();
        (void)!write(up[1], &i, sizeof i);
        pause();
    }
    int who = -1, left = 0;
    (void)!read(up[0], &who, sizeof who);
    for (int i = 0; i < N; i++) if (i != who) { int st; waitpid(pid[i], &st, 0); left += WIFEXITED(st) && !WEXITSTATUS(st); }
    check(left == N - 1, "one of eight started together stays");
    kill(pid[who], SIGKILL);
    waitpid(pid[who], NULL, 0);
    if (!(pid[0] = fork())) _exit(ytmh_claim((const uint8_t *)"", 0));
    int st;
    waitpid(pid[0], &st, 0);
    check(WEXITSTATUS(st) == 1, "a killed copy, its socket left behind, doesn't stop the next");

    int s = listen_here();
    const char *address = "https://x/\"\\";
    check(!ytmh_claim((const uint8_t *)address, strlen(address)), "one that answers without holding the lock counts");
    char got[256] = "";
    int c = accept(s, NULL, NULL);
    (void)!read(c, got, sizeof got - 1);
    check(!strcmp(got, "{\"cmd\":\"raise\"}\n{\"cmd\":\"open\",\"url\":\"https://x/\\\"\\\\\"}\n"), "the address arrives whole");
    if (!bad) puts("one copy only: ok");
    return bad;
}
