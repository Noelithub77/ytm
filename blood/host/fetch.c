// Saves a song: its sound in pieces (YouTube slows one long download to playing speed), then
// ffmpeg puts it in its file with the cover and the names other players show.
#include "host.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#define PIECE (8l << 20)

typedef struct { uint64_t id; char *all; } Job;
enum { URL, AGENT, COVER, PATH, TITLE, ARTIST, FIRST, ALBUM, LYRICS, FIELDS }; // split by \x1f

typedef struct { FILE *f; size_t n; } Into;
static size_t put(char *p, size_t s, size_t n, void *u) { Into *i = u; size_t k = fwrite(p, 1, s * n, i->f); i->n += k; return k; }

// The bytes of `url` in `path`, in ranges when `pieces`.
static int fetch(const char *url, const char *agent, const char *path, int pieces) {
    FILE *f = fopen(path, "wb");
    CURL *c = f ? curl_easy_init() : NULL;
    int ok = 0;
    if (c) {
        Into in = { f, 0 };
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_USERAGENT, agent);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1000L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, put);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &in);
        for (int tries = 0; tries < 4;) {
            size_t was = in.n;
            char range[64];
            snprintf(range, sizeof range, "%zu-%zu", in.n, in.n + PIECE - 1);
            curl_easy_setopt(c, CURLOPT_RANGE, pieces ? range : NULL);
            CURLcode rc = curl_easy_perform(c);
            long status = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
            // Asked for more past a file that ended exactly at a piece.
            if (status == 416 && was) { ok = 1; break; }
            if (rc) { tries++; if (!pieces) { if (fseek(f, 0, SEEK_SET) || ftruncate(fileno(f), 0)) break; in.n = 0; } usleep(500000); continue; }
            if (!pieces || in.n - was < (size_t)PIECE || status != 206) { ok = in.n > 0; break; }
        }
        curl_easy_cleanup(c);
    }
    if (f && fclose(f)) ok = 0;
    return ok;
}

static int tool(char *const argv[]) {
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 0, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &a, NULL, argv, environ), st = 1;
    posix_spawn_file_actions_destroy(&a);
    if (!rc) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return !rc && WIFEXITED(st) && !WEXITSTATUS(st);
}

static void folders(char *path) { for (char *s = path + 1; (s = strchr(s, '/')); s++) { *s = 0; mkdir(path, 0755); *s = '/'; } }

static void *run(void *arg) {
    Job *j = arg;
    char *f[FIELDS], *s = j->all;
    for (int i = 0; i < FIELDS; i++) { f[i] = strsep(&s, "\x1f"); if (!f[i]) f[i] = ""; }
    // A name that's taken gets a number, never another song's file.
    char path[4096], stem[4000], raw[4200], art[4200], done[4200];
    const char *dot = strrchr(f[PATH], '.');
    snprintf(stem, sizeof stem, "%.*s", dot ? (int)(dot - f[PATH]) : 0, f[PATH]);
    snprintf(path, sizeof path, "%s%s", stem, dot ? dot : "");
    for (int n = 2; dot && !access(path, F_OK) && n < 100; n++) snprintf(path, sizeof path, "%s (%d)%s", stem, n, dot);
    snprintf(raw, sizeof raw, "%s/fetch-%llu.part", host_data_dir(), (unsigned long long)j->id);
    snprintf(art, sizeof art, "%s/fetch-%llu.jpg", host_data_dir(), (unsigned long long)j->id);
    snprintf(done, sizeof done, "%s.part%s", path, dot ? dot : "");
    int ok = 0;
    if (dot && *stem) {
        folders(path);
        ok = fetch(f[URL], f[AGENT], raw, 1);
        int cover = ok && *f[COVER] && !strcmp(dot, ".m4a") && fetch(f[COVER], f[AGENT], art, 0);
        char title[1100], artist[1100], first[1100], album[1100], *lyrics = NULL;
        snprintf(title, sizeof title, "title=%s", f[TITLE]);
        snprintf(artist, sizeof artist, "artist=%s", f[ARTIST]);
        snprintf(first, sizeof first, "album_artist=%s", f[FIRST]);
        snprintf(album, sizeof album, "album=%s", f[ALBUM]);
        if (*f[LYRICS] && strlen(f[LYRICS]) < 100000 && asprintf(&lyrics, "lyrics=%s", f[LYRICS]) < 0) lyrics = NULL;
        for (int with = cover; ok && with >= 0; with--) { // again without a cover it can't take
            char *argv[48];
            int n = 0;
            for (char **a = (char *[]){ "ffmpeg", "-v", "error", "-nostdin", "-y", "-i", raw, NULL }; *a; a++) argv[n++] = *a;
            if (with) for (char **a = (char *[]){ "-i", art, "-map", "0:a", "-map", "1:v", "-disposition:v", "attached_pic", NULL }; *a; a++) argv[n++] = *a;
            for (char **a = (char *[]){ "-c", "copy", "-metadata", title, "-metadata", artist, "-metadata", first, "-metadata", album, NULL }; *a; a++) argv[n++] = *a;
            if (lyrics) { argv[n++] = "-metadata"; argv[n++] = lyrics; }
            argv[n++] = done;
            argv[n] = NULL;
            if (tool(argv)) { ok = !rename(done, path); break; }
            unlink(done);
            if (!with) ok = 0;
        }
        free(lyrics);
        unlink(raw);
        unlink(art);
    }
    net_answer(j->id, ok ? 200 : 0, (uint8_t *)strdup(path), ok ? strlen(path) : 0);
    free(j->all);
    free(j);
    return NULL;
}

void ytmh_fetch(uint64_t id, const uint8_t *fields, size_t n) {
    Job *j = malloc(sizeof *j);
    *j = (Job){ id, host_dup(fields, n) };
    pthread_t t;
    if (pthread_create(&t, NULL, run, j)) { net_answer(id, 0, NULL, 0); free(j->all); free(j); }
    else pthread_detach(t);
}

int32_t ytmh_remove(const uint8_t *path, size_t n) {
    char *p = host_dup(path, n);
    int rc = unlink(p);
    free(p);
    return rc ? -1 : 0;
}
