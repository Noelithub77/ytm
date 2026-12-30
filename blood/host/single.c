// One copy of the app per desktop, so only it has the media keys and the now-playing socket.
// It holds a lock for as long as it runs; one started after it has it show its window, or
// open an address, and leaves.
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

// Tells the running copy. 0 when it isn't listening: still starting, or on its way out.
static int hand_over(const uint8_t *address, size_t n) {
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || snprintf(a.sun_path, sizeof a.sun_path, "%s/ytm.sock", dir) >= (int)sizeof a.sun_path) return 0;
    char line[4096] = "{\"cmd\":\"raise\"}\n";
    size_t k = strlen(line);
    if (n && n < 1024) {
        k += (size_t)sprintf(line + k, "{\"cmd\":\"open\",\"url\":\"");
        for (size_t i = 0; i < n; i++) {
            if (address[i] < 0x20) continue;
            if (address[i] == '"' || address[i] == '\\') line[k++] = '\\';
            line[k++] = (char)address[i];
        }
        k += (size_t)sprintf(line + k, "\"}\n");
    }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int told = !connect(s, (struct sockaddr *)&a, sizeof a) && send(s, line, k, MSG_NOSIGNAL) == (ssize_t)k;
    close(s);
    return told;
}

int32_t ytmh_claim(const uint8_t *address, size_t n) {
    // Test runs open beside the app the user has.
    if (getenv("YTM_NO_DESKTOP")) return 1;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !*dir) return 1;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/ytm.lock", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    // Without a lock to ask, opening twice is better than not opening.
    if (fd < 0) return 1;
    // It keeps trying both: the other copy may be starting, or quitting and about to let go.
    for (int i = 0; i < 100; i++) {
        int mine = !flock(fd, LOCK_EX | LOCK_NB) || errno != EWOULDBLOCK;
        // One that answers without the lock is from before there was one, or its file was removed.
        if (hand_over(address, n)) { window_focus(); break; }
        if (mine) return 1; // held until this process ends
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    }
    close(fd);
    return 0;
}
