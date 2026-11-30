/* db.c: SQLite storage and forward migrations of the backend (DENG-938, DBE-R1, DBE-R1.AC2).
 *
 * A thin wrapper over the vendored SQLite (third_party/sqlite). Statements are the SQLite
 * statements themselves behind the opaque de_backend_stmt type, so no allocation per prepare.
 * SQLite keeps its own heap (sqlite3_config is process-global, and the engine has no hidden
 * globals), so the allocator in the desc covers the wrapper only.
 *
 * Migrations: the table de_schema(component, version) holds each component's version. Every step
 * above it runs in its own BEGIN IMMEDIATE transaction together with the version update. */
#include "backend/backend_internal.h"

#include <sqlite3.h>
#include <string.h>

struct de_backend_db {
    sqlite3 *h;
    const de_allocator *alloc;
};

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
    *out = db;
    return DE_OK;
}

void de_backend_db_close(de_backend_db *db) {
    if (!db)
        return;
    (void)sqlite3_close_v2(db->h); /* finalizes lazily if a statement leaked */
    DE_FREE(db->alloc, db, sizeof *db);
}

de_result de_backend_db_exec(de_backend_db *db, const char *sql) {
    if (!db || !sql)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_exec: NULL argument");
    const int rc = sqlite3_exec(db->h, sql, NULL, NULL, NULL);
    return rc == SQLITE_OK ? DE_OK : fail_db(db->h, rc, "exec");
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

de_result de_backend_db_prepare(de_backend_db *db, const char *sql, de_backend_stmt **out) {
    if (!db || !sql || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_db_prepare: NULL argument");
    *out = NULL;
    sqlite3_stmt *s = NULL;
    const char *tail = NULL;
    const int rc = sqlite3_prepare_v3(db->h, sql, -1, 0, &s, &tail);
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
    *out = (de_backend_stmt *)(void *)s;
    return DE_OK;
}

void de_backend_stmt_finalize(de_backend_stmt *st) {
    if (st)
        (void)sqlite3_finalize(S(st));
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
