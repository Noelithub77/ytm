// The disk cache: one SQLite file for pages, replies, lyrics and pictures. Each thread has
// its own connection, so in WAL mode a write never holds up a read.
#include "host.h"
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PICTURES_MAX (200ll << 20)

enum { GET, PUT, AGE, DEL, PIC_GET, PIC_PUT, PIC_USED, STATEMENTS };
static const char *const sql[STATEMENTS] = {
    [GET] = "SELECT body FROM page WHERE key=?1",
    [PUT] = "INSERT INTO page(key,body,at) VALUES(?1,?2,unixepoch()) ON CONFLICT(key) DO UPDATE SET body=excluded.body, at=excluded.at",
    [AGE] = "SELECT unixepoch()-at FROM page WHERE key=?1",
    [DEL] = "DELETE FROM page WHERE key=?1",
    [PIC_GET] = "SELECT body, unixepoch()-used FROM picture WHERE key=?1",
    [PIC_PUT] = "INSERT OR REPLACE INTO picture(key,body,used) VALUES(?1,?2,unixepoch())",
    [PIC_USED] = "UPDATE picture SET used=unixepoch() WHERE key=?1",
};
typedef struct { sqlite3 *db; sqlite3_stmt *st[STATEMENTS]; } Conn;

static pthread_key_t key;
static int ready;

static void conn_close(void *p) {
    Conn *c = p;
    for (int i = 0; i < STATEMENTS; i++) sqlite3_finalize(c->st[i]);
    sqlite3_close(c->db);
    free(c);
}

static sqlite3 *open_db(void) {
    char path[4200];
    snprintf(path, sizeof path, "%s/cache.db", host_data_dir());
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL)) {
        fprintf(stderr, "cache: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 2000);
    sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA mmap_size=268435456;", NULL, NULL, NULL);
    return db;
}

int store_start(void) {
    if (pthread_key_create(&key, conn_close)) return -1;
    sqlite3 *db = open_db();
    if (!db) return -1;
    char *e = NULL;
    int rc = sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS page(key TEXT PRIMARY KEY, body BLOB NOT NULL, at INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS picture(key INTEGER PRIMARY KEY, body BLOB NOT NULL, used INTEGER NOT NULL);"
        "CREATE INDEX IF NOT EXISTS picture_used ON picture(used);", NULL, NULL, &e);
    if (rc) { fprintf(stderr, "cache: %s\n", e); sqlite3_free(e); }
    sqlite3_close(db);
    ready = !rc;
    return rc ? -1 : 0;
}

static sqlite3_stmt *stmt(int which) {
    if (!ready) return NULL;
    Conn *c = pthread_getspecific(key);
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!(c->db = open_db())) { free(c); return NULL; }
        pthread_setspecific(key, c);
    }
    if (!c->st[which] && sqlite3_prepare_v3(c->db, sql[which], -1, SQLITE_PREPARE_PERSISTENT, &c->st[which], NULL)) {
        fprintf(stderr, "cache: %s\n", sqlite3_errmsg(c->db));
        return NULL;
    }
    return c->st[which];
}
static void rest(sqlite3_stmt *s) { sqlite3_reset(s); sqlite3_clear_bindings(s); }

uint64_t ytmh_store_get(const uint8_t *k, size_t kn, uint8_t *out, size_t n) {
    sqlite3_stmt *s = stmt(GET);
    if (!s) return 0;
    sqlite3_bind_text(s, 1, (const char *)k, (int)kn, SQLITE_STATIC);
    uint64_t len = 0;
    if (sqlite3_step(s) == SQLITE_ROW) {
        len = (uint64_t)sqlite3_column_bytes(s, 0);
        if (len && len <= n) memcpy(out, sqlite3_column_blob(s, 0), len);
    }
    rest(s);
    return len;
}

int32_t ytmh_store_put(const uint8_t *k, size_t kn, const uint8_t *b, size_t n) {
    sqlite3_stmt *s = stmt(n ? PUT : DEL);
    if (!s) return 0;
    sqlite3_bind_text(s, 1, (const char *)k, (int)kn, SQLITE_STATIC);
    if (n) sqlite3_bind_blob64(s, 2, b, n, SQLITE_STATIC);
    int ok = sqlite3_step(s) == SQLITE_DONE;
    rest(s);
    return ok;
}

int64_t ytmh_store_age(const uint8_t *k, size_t kn) {
    sqlite3_stmt *s = stmt(AGE);
    if (!s) return -1;
    sqlite3_bind_text(s, 1, (const char *)k, (int)kn, SQLITE_STATIC);
    int64_t age = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : -1;
    rest(s);
    return age;
}

uint8_t *store_picture(uint64_t k, size_t *n) {
    sqlite3_stmt *s = stmt(PIC_GET);
    if (!s) return NULL;
    uint8_t *out = NULL;
    int64_t idle = 0;
    sqlite3_bind_int64(s, 1, (int64_t)k);
    if (sqlite3_step(s) == SQLITE_ROW) {
        *n = (size_t)sqlite3_column_bytes(s, 0);
        idle = sqlite3_column_int64(s, 1);
        if (*n && (out = malloc(*n))) memcpy(out, sqlite3_column_blob(s, 0), *n);
    }
    rest(s);
    // Once a day is enough to know which pictures are still looked at.
    if (out && idle > 86400 && (s = stmt(PIC_USED))) {
        sqlite3_bind_int64(s, 1, (int64_t)k);
        sqlite3_step(s);
        rest(s);
    }
    return out;
}

void store_put_picture(uint64_t k, const uint8_t *b, size_t n) {
    sqlite3_stmt *s = stmt(PIC_PUT);
    if (!s) return;
    sqlite3_bind_int64(s, 1, (int64_t)k);
    sqlite3_bind_blob64(s, 2, b, n, SQLITE_STATIC);
    sqlite3_step(s);
    rest(s);
}

// At quit: the pictures not seen for longest go when they take more than PICTURES_MAX.
void store_stop(void) {
    if (!ready) return;
    sqlite3 *db = open_db();
    if (!db) return;
    char q[400];
    snprintf(q, sizeof q,
        "DELETE FROM picture WHERE key IN (SELECT key FROM (SELECT key, sum(length(body)) OVER (ORDER BY used DESC, key) AS total FROM picture) WHERE total > %lld);"
        "PRAGMA optimize;", PICTURES_MAX);
    sqlite3_exec(db, q, NULL, NULL, NULL);
    sqlite3_close(db);
}
