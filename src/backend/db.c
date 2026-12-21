/* db.c: SQLite storage and forward migrations of the backend (DENG-938, DBE-R1, DBE-R1.AC2).
 *
 * A thin wrapper over the vendored SQLite (third_party/sqlite). Statements are the SQLite
 * statements themselves behind the opaque de_backend_stmt type, so no allocation per prepare.
 * SQLite keeps its own heap (sqlite3_config is process-global, and the engine has no hidden
 * globals), so the allocator in the desc covers the wrapper only.
 *
 * Migrations: the table de_schema(component, version) holds each component's version. Every step
 * above it runs in its own BEGIN IMMEDIATE transaction together with the version update.
 *
 * Statement cache (DENG-1427): each connection keeps up to DE__BACKEND_STMT_CACHE_CAP prepared
 * DML statements (SELECT, INSERT, UPDATE, DELETE, REPLACE, WITH, VALUES), keyed by the SQL text
 * (hash, length and bytes). de_backend_db_prepare hands out an idle cached statement for the same
 * SQL; de_backend_stmt_finalize resets it and clears its bindings and puts it back instead of
 * finalizing it. The same SQL open twice gets a second statement (re-entrancy). When every slot
 * is taken, the least recently used idle statement is finalized (eviction); when none is idle the
 * new statement is not cached and finalize really finalizes it. Schema changes: SQLite re-prepares
 * a stale statement itself on step (sqlite3_prepare_v3 keeps the SQL), and the idle statements are
 * finalized after de_backend_db_exec runs anything other than transaction control, and after an
 * uncached writing statement that is not DML (DDL through prepare). Close finalizes every idle
 * statement; one the caller still holds stays valid until it finalizes it (sqlite3_close_v2). The
 * statement is found again from its connection with sqlite3_get_clientdata. */
#include "backend/backend_internal.h"

#include <sqlite3.h>
#include <string.h>

typedef struct de__stmt_slot {
    sqlite3_stmt *stmt; /* NULL: free slot */
    char *sql;          /* owned copy of the key, len + 1 bytes */
    size_t len;
    u64 hash;
    u64 last_use; /* LRU tick */
    u32 tags;     /* de__backend_db_prepare_checked: checks this SQL has passed */
    bool in_use;
} de__stmt_slot;

struct de_backend_db {
    sqlite3 *h;
    const de_allocator *alloc;
    bool cache_on;
    u64 tick;
    de__backend_db_cache_stats stats;
    de__stmt_slot slots[DE__BACKEND_STMT_CACHE_CAP];
};

static const char k_clientdata_key[] = "de_backend_db";

static de_result map_rc(int rc) {
    switch (rc & 0xFF) {
    case SQLITE_OK:
    case SQLITE_ROW:
    case SQLITE_DONE: return DE_OK;
    case SQLITE_CONSTRAINT: return DE_ERR_ALREADY_EXISTS;
    case SQLITE_BUSY:
    case SQLITE_LOCKED: return DE_ERR_BUSY;
    case SQLITE_NOMEM: return DE_ERR_OUT_OF_MEMORY;
    case SQLITE_CANTOPEN:
    case SQLITE_IOERR:
    case SQLITE_FULL:
    case SQLITE_READONLY:
    case SQLITE_PERM: return DE_ERR_IO;
    case SQLITE_RANGE:
    case SQLITE_MISUSE: return DE_ERR_INVALID_ARGUMENT;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB: return DE_ERR_PARSE;
    default: return DE_ERR_INTERNAL;
    }
}

static de_result fail_db(sqlite3 *h, int rc, const char *what) {
    return DE_FAIL(map_rc(rc), "backend db: %s: %s", what, h ? sqlite3_errmsg(h) : sqlite3_errstr(rc));
}

de_result de_backend_db_open(const de_backend_db_desc *desc, de_backend_db **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_open: NULL out");
    *out = NULL;
    const de_backend_db_desc d = desc ? *desc : (de_backend_db_desc){0};
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    const bool memory = !d.path || strcmp(d.path, ":memory:") == 0;
    de_backend_db *db = DE_NEW(a, de_backend_db, de__backend_tag());
    if (!db)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_db_open: no memory");
    memset(db, 0, sizeof *db);
    db->alloc = a;
    db->cache_on = true;
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX |
                      SQLITE_OPEN_EXRESCODE;
    int rc = sqlite3_open_v2(memory ? ":memory:" : d.path, &db->h, flags, NULL);
    if (rc != SQLITE_OK) {
        const de_result r = fail_db(db->h, rc, "open");
        sqlite3_close(db->h);
        DE_FREE(a, db, sizeof *db);
        return r;
    }
    (void)sqlite3_busy_timeout(db->h, d.busy_timeout_ms ? (int)d.busy_timeout_ms : 5000);
    const char *pragmas = memory ? "PRAGMA foreign_keys=ON;"
                                 : "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
                                   " PRAGMA foreign_keys=ON;";
    rc = sqlite3_exec(db->h, pragmas, NULL, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(db->h,
                          "CREATE TABLE IF NOT EXISTS de_schema("
                          "component TEXT PRIMARY KEY NOT NULL, version INTEGER NOT NULL)"
                          " STRICT;",
                          NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        const de_result r = fail_db(db->h, rc, "configure");
        sqlite3_close(db->h);
        DE_FREE(a, db, sizeof *db);
        return r;
    }
    rc = sqlite3_set_clientdata(db->h, k_clientdata_key, db, NULL);
    if (rc != SQLITE_OK) {
        const de_result r = fail_db(db->h, rc, "clientdata");
        sqlite3_close(db->h);
        DE_FREE(a, db, sizeof *db);
        return r;
    }
    *out = db;
    return DE_OK;
}

/* ---------- Statement cache helpers ---------- */

static void slot_clear(de_backend_db *db, de__stmt_slot *sl) {
    if (sl->sql)
        DE_FREE(db->alloc, sl->sql, sl->len + 1);
    memset(sl, 0, sizeof *sl);
}

/* Finalizes every idle cached statement (schema change, cache off, close). */
static void cache_flush_idle(de_backend_db *db) {
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
        de__stmt_slot *sl = &db->slots[i];
        if (sl->stmt && !sl->in_use) {
            (void)sqlite3_finalize(sl->stmt);
            slot_clear(db, sl);
        }
    }
}

/* True when the first keyword of sql is one of the NULL-terminated list (ASCII, any case). */
static bool first_keyword_in(const char *sql, const char *const *words) {
    while (*sql == ' ' || *sql == '\n' || *sql == '\t' || *sql == '\r' || *sql == '(')
        sql++;
    for (const char *const *w = words; *w; ++w) {
        size_t n = 0;
        while ((*w)[n] && (sql[n] | 0x20) == ((*w)[n] | 0x20))
            n++;
        if (!(*w)[n]) {
            const char c = sql[n];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_'))
                return true;
        }
    }
    return false;
}

static bool sql_is_dml(const char *sql) {
    static const char *const k[] = {"select", "insert", "update", "delete", "replace",
                                    "with",   "values", NULL};
    return first_keyword_in(sql, k);
}

static bool sql_is_txn_control(const char *sql) {
    static const char *const k[] = {"begin",    "commit",  "end", "rollback",
                                    "savepoint", "release", NULL};
    return first_keyword_in(sql, k);
}

void de_backend_db_close(de_backend_db *db) {
    if (!db)
        return;
    /* Statements the caller still holds are not cached any more: their finalize finds no db and
     * finalizes them, which completes the lazy close of sqlite3_close_v2. */
    (void)sqlite3_set_clientdata(db->h, k_clientdata_key, NULL, NULL);
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
        de__stmt_slot *sl = &db->slots[i];
        if (sl->stmt && !sl->in_use)
            (void)sqlite3_finalize(sl->stmt);
        if (sl->stmt)
            slot_clear(db, sl);
    }
    (void)sqlite3_close_v2(db->h); /* finalizes lazily if a statement leaked */
    DE_FREE(db->alloc, db, sizeof *db);
}

de_result de_backend_db_exec(de_backend_db *db, const char *sql) {
    if (!db || !sql)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_exec: NULL argument");
    const int rc = sqlite3_exec(db->h, sql, NULL, NULL, NULL);
    const de_result r = rc == SQLITE_OK ? DE_OK : fail_db(db->h, rc, "exec");
    if (!sql_is_txn_control(sql))
        cache_flush_idle(db); /* may have changed the schema */
    return r;
}

de_result de_backend_db_begin(de_backend_db *db) {
    return de_backend_db_exec(db, "BEGIN IMMEDIATE");
}

de_result de_backend_db_commit(de_backend_db *db) {
    return de_backend_db_exec(db, "COMMIT");
}

de_result de_backend_db_rollback(de_backend_db *db) {
    if (!db)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_rollback: NULL db");
    if (sqlite3_get_autocommit(db->h))
        return DE_OK; /* nothing open (SQLite may already have rolled back) */
    return de_backend_db_exec(db, "ROLLBACK");
}

i64 de_backend_db_last_insert_id(const de_backend_db *db) {
    return db ? (i64)sqlite3_last_insert_rowid(db->h) : 0;
}

i64 de_backend_db_changes(const de_backend_db *db) {
    return db ? (i64)sqlite3_changes64(db->h) : 0;
}

/* ---------- Statements ---------- */

static sqlite3_stmt *S(de_backend_stmt *st) {
    return (sqlite3_stmt *)(void *)st;
}

/* Prepares exactly one statement, as before the cache. */
static de_result prepare_one(de_backend_db *db, const char *sql, unsigned flags,
                             sqlite3_stmt **out) {
    sqlite3_stmt *s = NULL;
    const char *tail = NULL;
    const int rc = sqlite3_prepare_v3(db->h, sql, -1, flags, &s, &tail);
    if (rc != SQLITE_OK)
        return fail_db(db->h, rc, "prepare");
    if (!s)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_prepare: empty statement");
    while (tail && (*tail == ' ' || *tail == '\n' || *tail == '\t' || *tail == '\r' || *tail == ';'))
        tail++;
    if (tail && *tail) {
        sqlite3_finalize(s);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_db_prepare: more than one statement (use de_backend_db_exec)");
    }
    *out = s;
    return DE_OK;
}

de_result de__backend_db_prepare_checked(de_backend_db *db, const char *sql, u32 tag,
                                         de__backend_sql_check_fn check, void *user,
                                         de_backend_stmt **out) {
    if (!db || !sql || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_prepare: NULL argument");
    *out = NULL;
    const bool cacheable = db->cache_on && sql_is_dml(sql);
    u64 hash = 1469598103934665603ull; /* FNV-1a */
    size_t len = 0;
    de__stmt_slot *idle = NULL;
    bool known = false;
    if (cacheable) {
        for (const unsigned char *p = (const unsigned char *)sql; *p; ++p, ++len)
            hash = (hash ^ *p) * 1099511628211ull;
        for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
            de__stmt_slot *sl = &db->slots[i];
            if (!sl->stmt || sl->hash != hash || sl->len != len || memcmp(sl->sql, sql, len) != 0)
                continue;
            if (tag && (sl->tags & tag))
                known = true;
            if (!sl->in_use && !idle)
                idle = sl;
        }
    }
    if (check)
        DE_TRY(check(sql, known, user));
    if (idle) {
        idle->in_use = true;
        idle->last_use = ++db->tick;
        idle->tags |= tag;
        db->stats.hits++;
        *out = (de_backend_stmt *)(void *)idle->stmt;
        return DE_OK;
    }
    sqlite3_stmt *s = NULL;
    if (!cacheable) {
        DE_TRY(prepare_one(db, sql, 0, &s));
        *out = (de_backend_stmt *)(void *)s;
        return DE_OK;
    }
    db->stats.misses++;
    /* A free slot, else the least recently used idle one; none: the statement is not cached. */
    de__stmt_slot *slot = NULL;
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
        de__stmt_slot *sl = &db->slots[i];
        if (!sl->stmt) {
            slot = sl;
            break;
        }
        if (!sl->in_use && (!slot || sl->last_use < slot->last_use))
            slot = sl;
    }
    DE_TRY(prepare_one(db, sql, slot ? SQLITE_PREPARE_PERSISTENT : 0, &s));
    *out = (de_backend_stmt *)(void *)s;
    if (!slot)
        return DE_OK;
    char *copy = (char *)DE_ALLOC(db->alloc, len + 1, 1, de__backend_tag());
    if (!copy)
        return DE_OK; /* not cached; finalize really finalizes it */
    if (slot->stmt) {
        (void)sqlite3_finalize(slot->stmt);
        slot_clear(db, slot);
        db->stats.evictions++;
    }
    memcpy(copy, sql, len + 1);
    slot->stmt = s;
    slot->sql = copy;
    slot->len = len;
    slot->hash = hash;
    slot->last_use = ++db->tick;
    slot->tags = tag;
    slot->in_use = true;
    return DE_OK;
}

de_result de_backend_db_prepare(de_backend_db *db, const char *sql, de_backend_stmt **out) {
    return de__backend_db_prepare_checked(db, sql, 0, NULL, NULL, out);
}

void de_backend_stmt_finalize(de_backend_stmt *st) {
    if (!st)
        return;
    sqlite3_stmt *s = S(st);
    sqlite3 *h = sqlite3_db_handle(s);
    de_backend_db *db = (de_backend_db *)sqlite3_get_clientdata(h, k_clientdata_key);
    if (db) {
        for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
            de__stmt_slot *sl = &db->slots[i];
            if (sl->stmt == s && sl->in_use) {
                (void)sqlite3_reset(s);
                (void)sqlite3_clear_bindings(s);
                sl->in_use = false;
                return;
            }
        }
    }
    const char *sql = sqlite3_sql(s);
    const bool schema_change = db && !sqlite3_stmt_readonly(s) && sql && !sql_is_dml(sql) &&
                               !sql_is_txn_control(sql);
    (void)sqlite3_finalize(s);
    if (schema_change)
        cache_flush_idle(db);
}

void de_backend_stmt_reset(de_backend_stmt *st) {
    if (!st)
        return;
    (void)sqlite3_reset(S(st));
    (void)sqlite3_clear_bindings(S(st));
}

static de_result bind_rc(de_backend_stmt *st, int rc) {
    return rc == SQLITE_OK ? DE_OK : fail_db(sqlite3_db_handle(S(st)), rc, "bind");
}

de_result de_backend_stmt_bind_i64(de_backend_stmt *st, u32 index, i64 v) {
    if (!st)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "bind: NULL statement");
    return bind_rc(st, sqlite3_bind_int64(S(st), (int)index, (sqlite3_int64)v));
}

de_result de_backend_stmt_bind_f64(de_backend_stmt *st, u32 index, f64 v) {
    if (!st)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "bind: NULL statement");
    return bind_rc(st, sqlite3_bind_double(S(st), (int)index, v));
}

de_result de_backend_stmt_bind_text(de_backend_stmt *st, u32 index, de_str v) {
    if (!st || (!v.ptr && v.len))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "bind: NULL argument");
    return bind_rc(st, sqlite3_bind_text64(S(st), (int)index, v.ptr ? v.ptr : "",
                                           (sqlite3_uint64)v.len, SQLITE_TRANSIENT, SQLITE_UTF8));
}

de_result de_backend_stmt_bind_blob(de_backend_stmt *st, u32 index, const void *data,
                                    size_t size) {
    if (!st || (!data && size))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "bind: NULL argument");
    static const char empty = 0;
    return bind_rc(st, sqlite3_bind_blob64(S(st), (int)index, data ? data : &empty,
                                           (sqlite3_uint64)size, SQLITE_TRANSIENT));
}

de_result de_backend_stmt_bind_null(de_backend_stmt *st, u32 index) {
    if (!st)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "bind: NULL statement");
    return bind_rc(st, sqlite3_bind_null(S(st), (int)index));
}

de_result de_backend_stmt_step(de_backend_stmt *st, bool *has_row) {
    if (has_row)
        *has_row = false;
    if (!st)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_stmt_step: NULL statement");
    const int rc = sqlite3_step(S(st));
    if (rc == SQLITE_ROW) {
        if (has_row)
            *has_row = true;
        return DE_OK;
    }
    if (rc == SQLITE_DONE)
        return DE_OK;
    return fail_db(sqlite3_db_handle(S(st)), rc, "step");
}

bool de_backend_stmt_column_is_null(de_backend_stmt *st, u32 col) {
    return !st || sqlite3_column_type(S(st), (int)col) == SQLITE_NULL;
}

i64 de_backend_stmt_column_i64(de_backend_stmt *st, u32 col) {
    return st ? (i64)sqlite3_column_int64(S(st), (int)col) : 0;
}

f64 de_backend_stmt_column_f64(de_backend_stmt *st, u32 col) {
    return st ? sqlite3_column_double(S(st), (int)col) : 0.0;
}

de_str de_backend_stmt_column_text(de_backend_stmt *st, u32 col) {
    if (!st)
        return (de_str){NULL, 0};
    const unsigned char *t = sqlite3_column_text(S(st), (int)col);
    const int n = sqlite3_column_bytes(S(st), (int)col);
    return (de_str){(const char *)t, t ? (size_t)n : 0};
}

de_str de_backend_stmt_column_blob(de_backend_stmt *st, u32 col) {
    if (!st)
        return (de_str){NULL, 0};
    const void *b = sqlite3_column_blob(S(st), (int)col);
    const int n = sqlite3_column_bytes(S(st), (int)col);
    return (de_str){(const char *)b, b ? (size_t)n : 0};
}

/* ---------- Statement cache (internal, DENG-1427) ---------- */

void de__backend_db_cache_stats_get(const de_backend_db *db, de__backend_db_cache_stats *out) {
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    if (!db)
        return;
    *out = db->stats;
    out->cached = 0;
    out->in_use = 0;
    for (u32 i = 0; i < DE__BACKEND_STMT_CACHE_CAP; ++i) {
        if (db->slots[i].stmt) {
            out->cached++;
            if (db->slots[i].in_use)
                out->in_use++;
        }
    }
}

void de__backend_db_set_cache(de_backend_db *db, bool on) {
    if (!db)
        return;
    db->cache_on = on;
    if (!on)
        cache_flush_idle(db);
}

struct sqlite3 *de__backend_db_handle(de_backend_db *db) {
    return db ? db->h : NULL;
}

/* ---------- Migrations ---------- */

de_result de_backend_db_schema_version(de_backend_db *db, const char *component, u32 *out) {
    if (!db || !component || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_schema_version: NULL argument");
    *out = 0;
    de_backend_stmt *st;
    DE_TRY(de_backend_db_prepare(db, "SELECT version FROM de_schema WHERE component = ?1", &st));
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(component));
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        const i64 v = de_backend_stmt_column_i64(st, 0);
        if (v < 0 || v > (i64)UINT32_MAX)
            r = DE_FAIL(DE_ERR_PARSE, "de_schema: bad version for '%s'", component);
        else
            *out = (u32)v;
    }
    de_backend_stmt_finalize(st);
    return r;
}

static de_result set_version(de_backend_db *db, const char *component, u32 version) {
    de_backend_stmt *st;
    DE_TRY(de_backend_db_prepare(db,
                                 "INSERT INTO de_schema(component, version) VALUES(?1, ?2)"
                                 " ON CONFLICT(component) DO UPDATE SET version = excluded.version",
                                 &st));
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(component));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, (i64)version);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, NULL);
    de_backend_stmt_finalize(st);
    return r;
}

de_result de_backend_db_migrate(de_backend_db *db, const char *component,
                                const de_backend_migration *steps, u32 count) {
    if (!db || !component || !*component || (!steps && count))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_migrate: NULL argument");
    for (u32 i = 0; i < count; ++i) {
        if (steps[i].version != i + 1 || !steps[i].sql)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_backend_db_migrate: '%s' step %u has version %u (want %u)",
                           component, i, steps[i].version, i + 1);
    }
    u32 cur = 0;
    DE_TRY(de_backend_db_schema_version(db, component, &cur));
    if (cur > count)
        return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                       "de_backend_db_migrate: '%s' schema is at version %u, this build knows %u",
                       component, cur, count);
    for (u32 v = cur + 1; v <= count; ++v) {
        DE_TRY(de_backend_db_begin(db));
        de_result r = de_backend_db_exec(db, steps[v - 1].sql);
        if (r == DE_OK)
            r = set_version(db, component, v);
        if (r == DE_OK)
            r = de_backend_db_commit(db);
        if (r != DE_OK) {
            (void)de_backend_db_rollback(db);
            return DE_FAIL_WRAP(r, "de_backend_db_migrate: '%s' step %u failed", component, v);
        }
    }
    return DE_OK;
}

/* ---------- Core schema ---------- */

/* Append new steps at the end; never edit a step that has shipped (DBE-R1.AC2). */
const de_backend_migration de__backend_core_migrations[] = {
    {1, "CREATE TABLE de_tenant("
        " id TEXT PRIMARY KEY NOT NULL,"
        " created_at INTEGER NOT NULL"
        ") STRICT;"},
    /* Idempotency-Key replays of tenant POSTs (DENG-954, DBE-R22.AC3). */
    {2, "CREATE TABLE de_idempotency("
        " tenant TEXT NOT NULL, account_id INTEGER NOT NULL, key TEXT NOT NULL,"
        " method_path TEXT NOT NULL, status INTEGER NOT NULL, body TEXT NOT NULL,"
        " created_at INTEGER NOT NULL, PRIMARY KEY(tenant, account_id, key)) STRICT;"
        "CREATE INDEX de_idempotency_age ON de_idempotency(created_at);"},
    /* DBE-R28.AC2: a retry must send the same body; the SHA-256 (hex) of the first is kept. */
    {3, "ALTER TABLE de_idempotency ADD COLUMN body_hash TEXT NOT NULL DEFAULT '';"},
};
const u32 de__backend_core_migration_count =
    (u32)(sizeof de__backend_core_migrations / sizeof de__backend_core_migrations[0]);
