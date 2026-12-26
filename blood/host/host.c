#include "host.h"
#include <dirent.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <openssl/evp.h>
#include <libsecret/secret.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int wake = -1;

char *host_dup(const uint8_t *s, size_t n) {
    char *d = malloc(n + 1);
    if (!d) return NULL;
    if (n) memcpy(d, s, n);
    d[n] = 0;
    return d;
}

const char *host_data_dir(void) {
    static char dir[PATH_MAX];
    if (!dir[0]) {
        const char *own = getenv("YTM_BLOOD_DATA_DIR"), *x = getenv("XDG_DATA_HOME");
        if (own && *own) snprintf(dir, sizeof dir, "%s", own);
        else if (x && *x) snprintf(dir, sizeof dir, "%s/ytm-blood", x);
        else snprintf(dir, sizeof dir, "%s/.local/share/ytm-blood", getenv("HOME"));
        mkdir(dir, 0700);
    }
    return dir;
}

// The built-in GPU's node, "" without one.
const char *host_gpu(void) {
    static char node[96];
    for (int i = 128; !*node && i < 136; i++) {
        char vendor[16] = "";
        snprintf(node, sizeof node, "/sys/class/drm/renderD%d/device/vendor", i);
        FILE *f = fopen(node, "r");
        *node = 0;
        if (!f) continue;
        if (fgets(vendor, sizeof vendor, f) && (!strncmp(vendor, "0x8086", 6) || !strncmp(vendor, "0x1002", 6))) snprintf(node, sizeof node, "/dev/dri/renderD%d", i);
        fclose(f);
    }
    return node;
}

#define HIDE "VK_LOADER_DRIVERS_DISABLE"
#define EGL "__EGL_VENDOR_LIBRARY_FILENAMES"
#define MESA "/usr/share/glvnd/egl_vendor.d/50_mesa.json"
// What programs started from here get: the environment without this app's own choice of GPU.
static int chosen;
char **host_env(void) {
    static char *out[1024];
    size_t n = 0;
    for (char **e = environ; *e && n < 1023; e++) if (!chosen || (strncmp(*e, HIDE "=", sizeof HIDE) && strncmp(*e, EGL "=", sizeof EGL))) out[n++] = *e;
    out[n] = NULL;
    return out;
}

int32_t ytmh_start(void) {
    // Drawing and video stay on the built-in GPU: a separate NVIDIA one would be woken, and
    // kept from sleeping. `VK_DRIVER_FILES` (noel-nvidia-run) still chooses it.
    if (*host_gpu() && !getenv("VK_DRIVER_FILES")) {
        chosen = 1;
        setenv(HIDE, "*nvidia*", 0);
        if (!getenv(EGL) && !access(MESA, R_OK)) setenv(EGL, MESA, 0);
    }
    host_data_dir();
    wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake < 0) return -1;
    store_start(); // without a disk cache everything still loads, only slower
    if (image_start() || net_start() || player_start()) return -1;
    chores_start();
    desktop_start(); // without a session bus the app still plays
    return 0;
}

void ytmh_stop(void) {
    desktop_stop();
    tray_stop();
    chores_stop();
    video_stop();
    player_stop();
    net_stop();
    image_stop();
    store_stop();
}

int32_t ytmh_wake_fd(void) { return wake; }

uint64_t ytmh_rust_file(const uint8_t *name, size_t n, uint8_t *out, size_t cap) {
    char path[PATH_MAX];
    const char *own = getenv("YTM_DATA_DIR"), *x = getenv("XDG_DATA_HOME");
    if (own && *own) snprintf(path, sizeof path, "%s/%.*s", own, (int)n, name);
    else if (x && *x) snprintf(path, sizeof path, "%s/ytm-rs/%.*s", x, (int)n, name);
    else snprintf(path, sizeof path, "%s/.local/share/ytm-rs/%.*s", getenv("HOME"), (int)n, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t got = fread(out, 1, cap, f);
    fclose(f);
    return got;
}

int32_t ytmh_readable(const uint8_t *path, size_t n) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%.*s", (int)n, path);
    return access(p, R_OK) == 0;
}

// The Rust app shares the login and renews it itself.
int32_t ytmh_twin(void) {
    DIR *d = opendir("/proc");
    int found = 0;
    for (struct dirent *e; d && !found && (e = readdir(d));) {
        if (*e->d_name < '1' || *e->d_name > '9') continue;
        char path[300], name[32] = "";
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        if (fgets(name, sizeof name, f)) found = !strcmp(name, "ytm-rs\n");
        fclose(f);
    }
    if (d) closedir(d);
    return found;
}

uint64_t ytmh_cpu_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
// Instructions this thread has run, on either kind of core: a measure that a busy machine
// doesn't change.
uint64_t ytmh_work(void) {
    static int fd[2] = { -1, -1 }, tried;
    static const char *const kinds[2] = { "/sys/devices/cpu_core/type", "/sys/devices/cpu_atom/type" };
    uint64_t sum = 0, n;
    for (int i = 0; i < 2; i++) {
        if (!tried) {
            uint64_t type = 0;
            FILE *f = fopen(kinds[i], "r");
            if (f) { if (fscanf(f, "%" SCNu64, &type) != 1) type = 0; fclose(f); }
            if (type || !i) {
                struct perf_event_attr a = { .type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = type << 32 | PERF_COUNT_HW_INSTRUCTIONS, .exclude_kernel = 1, .exclude_hv = 1 };
                fd[i] = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
            }
        }
        if (fd[i] >= 0 && read(fd[i], &n, sizeof n) == sizeof n) sum += n;
    }
    tried = 1;
    return sum;
}
void ytmh_wake(void) {
    uint64_t one = 1;
    if (wake >= 0) (void)!write(wake, &one, sizeof one);
}
void ytmh_wake_clear(void) {
    uint64_t n;
    if (wake >= 0) (void)!read(wake, &n, sizeof n);
}

// The attributes the Rust `keyring` crate stores under: service, username, target "default".
static const SecretSchema *schema(void) {
    static const SecretSchema s = { "org.freedesktop.Secret.Generic", SECRET_SCHEMA_DONT_MATCH_NAME,
        { { "service", SECRET_SCHEMA_ATTRIBUTE_STRING }, { "username", SECRET_SCHEMA_ATTRIBUTE_STRING }, { NULL, 0 } } };
    return &s;
}
#define ENTRY(user) "service", "ytm-rs", "username", user, NULL
static const char *const USERS[] = { "google session", "listenbrainz" };

uint64_t ytmh_secret_load(uint32_t which, uint8_t *out, size_t n) {
    GError *e = NULL;
    SecretValue *v = secret_password_lookup_binary_sync(schema(), NULL, &e, ENTRY(USERS[which]));
    if (e) { fprintf(stderr, "keyring: %s\n", e->message); g_error_free(e); }
    if (!v) return 0;
    gsize len = 0;
    const char *s = secret_value_get(v, &len);
    uint64_t got = len <= n ? len : 0;
    if (got) memcpy(out, s, got);
    secret_value_unref(v);
    return got;
}

// Changes the secret of the entry that is there, so its other attributes stay as they are
// and the Rust app keeps finding it. The sign-in itself is never created here, or removed.
int32_t ytmh_secret_save(uint32_t which, const uint8_t *s, size_t n) {
    GError *e = NULL;
    GHashTable *a = secret_attributes_build(schema(), ENTRY(USERS[which]));
    GList *items = secret_service_search_sync(NULL, schema(), a, SECRET_SEARCH_UNLOCK, NULL, &e);
    int32_t ok = 0;
    SecretValue *v = secret_value_new((const char *)s, (gssize)n, "application/octet-stream");
    if (items && n) ok = secret_item_set_secret_sync(items->data, v, NULL, &e);
    else if (items && which) ok = secret_item_delete_sync(items->data, NULL, &e);
    else if (n && which && !e) {
        g_hash_table_replace(a, g_strdup("target"), g_strdup("default"));
        ok = secret_service_store_sync(NULL, NULL, a, SECRET_COLLECTION_DEFAULT, "ytm-rs", v, NULL, &e);
    }
    secret_value_unref(v);
    g_hash_table_unref(a);
    g_list_free_full(items, g_object_unref);
    if (e) { fprintf(stderr, "keyring: %s\n", e->message); g_error_free(e); }
    return ok;
}

static uint64_t hash_hex(const EVP_MD *kind, const uint8_t *s, size_t n, uint8_t *out, size_t out_n) {
    uint8_t d[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    if (!EVP_Digest(s, n, d, &len, kind, NULL) || out_n < len * 2) return 0;
    for (unsigned i = 0; i < len; i++) {
        out[i * 2] = "0123456789abcdef"[d[i] >> 4];
        out[i * 2 + 1] = "0123456789abcdef"[d[i] & 15];
    }
    return len * 2;
}
uint64_t ytmh_sha1_hex(const uint8_t *s, size_t n, uint8_t *out, size_t out_n) { return hash_hex(EVP_sha1(), s, n, out, out_n); }
uint64_t ytmh_sha256_hex(const uint8_t *s, size_t n, uint8_t *out, size_t out_n) { return hash_hex(EVP_sha256(), s, n, out, out_n); }

uint64_t ytmh_timezone(uint8_t *out, size_t n) {
    char link[PATH_MAX];
    ssize_t len = readlink("/etc/localtime", link, sizeof link - 1);
    const char *name = "UTC";
    if (len > 0) {
        link[len] = 0;
        char *z = strstr(link, "zoneinfo/");
        if (z) name = z + 9;
    }
    size_t k = strlen(name);
    if (k > n) return 0;
    memcpy(out, name, k);
    return k;
}

int32_t ytmh_utc_offset_minutes(void) {
    time_t now = time(NULL);
    struct tm tm;
    return localtime_r(&now, &tm) ? (int32_t)(tm.tm_gmtoff / 60) : 0;
}

// The Intel GPU's time spent on this app so far, for timing frames.
uint64_t ytmh_gpu_us(void) {
    DIR *d = opendir("/proc/self/fdinfo");
    uint64_t best = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        char path[300], line[200];
        snprintf(path, sizeof path, "/proc/self/fdinfo/%s", e->d_name);
        FILE *f = fopen(path, "r");
        uint64_t ns;
        while (f && fgets(line, sizeof line, f)) if (sscanf(line, "drm-engine-render: %lu ns", &ns) == 1 && ns / 1000 > best) best = ns / 1000;
        if (f) fclose(f);
    }
    if (d) closedir(d);
    return best;
}
