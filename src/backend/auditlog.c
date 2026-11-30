/* auditlog.c: the append-only, hash-chained audit log (DENG-957, Disegno DBE-R37).
 *
 * One table for the whole deployment: who (actor), in which tenant (NULL = deployment-wide), on
 * what (target), what (action), why (reason), when (at) and in which request (request_id). Each
 * record holds the SHA-256 of its own fields and of the record before it, so altering or removing
 * a past record breaks the chain and de_backend_auditlog_verify reports where (DBE-R37.AC1).
 * Triggers refuse UPDATE and DELETE; only retention pruning removes old records, and it first
 * stores an anchor (the last removed id and its hash) that the chain then starts from.
 *
 * Callers never pass secrets: tokens, removal codes and request bodies stay out. The admin gate
 * records the route path without its query string. */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define FIELD_MAX 2048u
#define HASH_LEN  32u

static const de_backend_migration k_auditlog_migrations[] = {
    {1, "CREATE TABLE audit_log(id INTEGER PRIMARY KEY, at INTEGER NOT NULL,"
        " actor INTEGER NOT NULL, tenant TEXT, target TEXT, action TEXT NOT NULL, reason TEXT,"
        " detail TEXT, request_id TEXT, prev_hash BLOB NOT NULL, hash BLOB NOT NULL) STRICT;"
        "CREATE INDEX audit_log_tenant ON audit_log(tenant, id);"
        "CREATE TABLE audit_anchor(last_id INTEGER PRIMARY KEY, hash BLOB NOT NULL,"
        " pruned_at INTEGER NOT NULL) STRICT;"
        "CREATE TRIGGER audit_log_no_update BEFORE UPDATE ON audit_log"
        " BEGIN SELECT RAISE(ABORT, 'audit_log is append-only'); END;"
        "CREATE TRIGGER audit_log_no_delete BEFORE DELETE ON audit_log"
        " WHEN OLD.id > (SELECT COALESCE(MAX(last_id), 0) FROM audit_anchor)"
        " BEGIN SELECT RAISE(ABORT, 'audit_log is append-only'); END;"
        "CREATE TRIGGER audit_anchor_no_update BEFORE UPDATE ON audit_anchor"
        " BEGIN SELECT RAISE(ABORT, 'audit_anchor is append-only'); END;"
        "CREATE TRIGGER audit_anchor_no_delete BEFORE DELETE ON audit_anchor"
        " BEGIN SELECT RAISE(ABORT, 'audit_anchor is append-only'); END;"},
};

de_result de_backend_auditlog_migrate(de_backend_db *db) {
    if (!db)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auditlog_migrate: NULL database");
    return de_backend_db_migrate(
        db, "auditlog", k_auditlog_migrations,
        (u32)(sizeof k_auditlog_migrations / sizeof k_auditlog_migrations[0]));
}

/* ---------- Hashing ---------- */

static void put_u64(de__sha256_ctx *h, u64 v) {
    u8 b[8];
    for (u32 i = 0; i < 8; ++i)
        b[i] = (u8)(v >> (8 * i));
    de__sha256_update(h, b, sizeof b);
}

/* A NULL string and an empty one hash differently. */
static void put_str(de__sha256_ctx *h, de_str s) {
    const u8 present = s.ptr ? 1 : 0;
    de__sha256_update(h, &present, 1);
    if (!s.ptr)
        return;
    put_u64(h, (u64)s.len);
    if (s.len)
        de__sha256_update(h, s.ptr, s.len);
}

typedef struct rec {
    i64 id, at, actor;
    de_str tenant, target, action, reason, detail, request_id;
} rec;

static void record_hash(const u8 prev[HASH_LEN], const rec *r, u8 out[HASH_LEN]) {
    static const char k_prefix[] = "de_backend-audit-v1";
    de__sha256_ctx h;
    de__sha256_init(&h);
    de__sha256_update(&h, k_prefix, sizeof k_prefix - 1);
    de__sha256_update(&h, prev, HASH_LEN);
    put_u64(&h, (u64)r->id);
    put_u64(&h, (u64)r->at);
    put_u64(&h, (u64)r->actor);
    put_str(&h, r->tenant);
    put_str(&h, r->target);
    put_str(&h, r->action);
    put_str(&h, r->reason);
    put_str(&h, r->detail);
    put_str(&h, r->request_id);
    de__sha256_final(&h, out);
}

/* ---------- Small statement helpers (literal SQL only; see check_backend_sql) ---------- */

static de_result bind_str(de_backend_stmt *st, u32 i, de_str s) {
    return s.ptr ? de_backend_stmt_bind_text(st, i, s) : de_backend_stmt_bind_null(st, i);
}

static de_str col_str(de_backend_stmt *st, u32 col) {
    if (de_backend_stmt_column_is_null(st, col))
        return (de_str){NULL, 0};
    const de_str s = de_backend_stmt_column_text(st, col);
    return s.ptr ? s : (de_str){"", 0};
}

/* The id and hash the next record follows: the last record, else the newest anchor, else 0 and
 * 32 zero bytes. */
static de_result chain_head(de_backend_db *db, i64 *last_id, u8 hash[HASH_LEN]) {
    *last_id = 0;
    memset(hash, 0, HASH_LEN);
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, "SELECT id, hash FROM audit_log ORDER BY id DESC LIMIT 1",
                                 &st));
    bool row = false;
    de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        *last_id = de_backend_stmt_column_i64(st, 0);
        const de_str b = de_backend_stmt_column_blob(st, 1);
        if (b.len == HASH_LEN)
            memcpy(hash, b.ptr, HASH_LEN);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK || row)
        return r;
    DE_TRY(de_backend_db_prepare(
        db, "SELECT last_id, hash FROM audit_anchor ORDER BY last_id DESC LIMIT 1", &st));
    r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        *last_id = de_backend_stmt_column_i64(st, 0);
        const de_str b = de_backend_stmt_column_blob(st, 1);
        if (b.len == HASH_LEN)
            memcpy(hash, b.ptr, HASH_LEN);
    }
    de_backend_stmt_finalize(st);
    return r;
}

static bool field_ok(de_str s) {
    return !s.ptr || (s.len <= FIELD_MAX && de__utf8_valid(s.ptr, s.len));
}

static de_result insert_record(de_backend_db *db, const rec *r, const u8 prev[HASH_LEN],
                               const u8 hash[HASH_LEN]) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(
        db,
        "INSERT INTO audit_log(id, at, actor, tenant, target, action, reason, detail, request_id,"
        " prev_hash, hash) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)",
        &st));
    de_result res = de_backend_stmt_bind_i64(st, 1, r->id);
    if (res == DE_OK)
        res = de_backend_stmt_bind_i64(st, 2, r->at);
    if (res == DE_OK)
        res = de_backend_stmt_bind_i64(st, 3, r->actor);
    if (res == DE_OK)
        res = bind_str(st, 4, r->tenant);
    if (res == DE_OK)
        res = bind_str(st, 5, r->target);
    if (res == DE_OK)
        res = bind_str(st, 6, r->action);
    if (res == DE_OK)
        res = bind_str(st, 7, r->reason);
    if (res == DE_OK)
        res = bind_str(st, 8, r->detail);
    if (res == DE_OK)
        res = bind_str(st, 9, r->request_id);
    if (res == DE_OK)
        res = de_backend_stmt_bind_blob(st, 10, prev, HASH_LEN);
    if (res == DE_OK)
        res = de_backend_stmt_bind_blob(st, 11, hash, HASH_LEN);
    bool row = false;
    if (res == DE_OK)
        res = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    return res;
}

/* Appends inside the caller's savepoint. */
static de_result append_locked(de_backend_db *db, rec *r) {
    i64 last = 0;
    u8 prev[HASH_LEN];
    DE_TRY(chain_head(db, &last, prev));
    r->id = last + 1;
    u8 hash[HASH_LEN];
    record_hash(prev, r, hash);
    return insert_record(db, r, prev, hash);
}

static de_result savepoint_end(de_backend_db *db, de_result r) {
    if (r == DE_OK)
        return de_backend_db_exec(db, "RELEASE auditlog_append");
    /* Keep the first error; the rollback only undoes this append. */
    const de_error *e = de_error_last();
    char msg[256];
    (void)snprintf(msg, sizeof msg, "%s", e ? e->message : "audit append failed");
    (void)de_backend_db_exec(db, "ROLLBACK TO auditlog_append");
    (void)de_backend_db_exec(db, "RELEASE auditlog_append");
    return DE_FAIL(r, "de_backend_auditlog_append: %s", msg);
}

de_result de_backend_auditlog_append(de_backend_db *db, const de_backend_auditlog_entry *e) {
    if (!db || !e || !e->action.ptr || e->action.len == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auditlog_append: missing action");
    rec r = {0};
    r.at = e->at > 0 ? e->at : (i64)time(NULL);
    r.actor = e->actor > 0 ? e->actor : 0;
    r.tenant = e->tenant.len ? e->tenant : (de_str){NULL, 0};
    r.target = e->target.len ? e->target : (de_str){NULL, 0};
    r.action = e->action;
    r.reason = e->reason.len ? e->reason : (de_str){NULL, 0};
    r.detail = e->detail.len ? e->detail : (de_str){NULL, 0};
    de_backend_request *cur = de__backend_current_request();
    if (cur) {
        const char *rid = de_backend_request_id(cur);
        if (rid && rid[0])
            r.request_id = de_str_from_cstr(rid);
        /* An admin write carries its reason in the query (the admin gate checked it). */
        if (!r.reason.ptr && de__backend_request_scope(cur) == DE_BACKEND_SCOPE_ADMIN) {
            const de_str q = de_backend_request_query(cur, "reason");
            if (q.len)
                r.reason = q;
        }
    }
    if (!field_ok(r.tenant) || !field_ok(r.target) || !field_ok(r.action) || !field_ok(r.reason) ||
        !field_ok(r.detail))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_auditlog_append: a field is not UTF-8 or longer than %u bytes",
                       FIELD_MAX);
    DE_TRY(de_backend_db_exec(db, "SAVEPOINT auditlog_append"));
    return savepoint_end(db, append_locked(db, &r));
}

/* ---------- Verify (DBE-R37.AC1) ---------- */

de_result de_backend_auditlog_verify(de_backend_db *db, de_backend_auditlog_check *out) {
    if (!db || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auditlog_verify: NULL argument");
    memset(out, 0, sizeof *out);
    out->ok = true;
    out->problem = "";
    i64 expect_id = 1;
    u8 prev[HASH_LEN];
    memset(prev, 0, HASH_LEN);
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(
        db, "SELECT last_id, hash FROM audit_anchor ORDER BY last_id DESC LIMIT 1", &st));
    bool row = false;
    de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        out->pruned_through = de_backend_stmt_column_i64(st, 0);
        expect_id = out->pruned_through + 1;
        const de_str b = de_backend_stmt_column_blob(st, 1);
        if (b.len == HASH_LEN)
            memcpy(prev, b.ptr, HASH_LEN);
    }
    de_backend_stmt_finalize(st);
    DE_TRY(r);
    DE_TRY(de_backend_db_prepare(db,
                                 "SELECT id, at, actor, tenant, target, action, reason, detail,"
                                 " request_id, prev_hash, hash FROM audit_log WHERE id >= ?1"
                                 " ORDER BY id",
                                 &st));
    r = de_backend_stmt_bind_i64(st, 1, out->pruned_through > 0 ? out->pruned_through + 1 : 1);
    /* Records at or below the anchor would be left over from a pruning that did not finish. */
    while (r == DE_OK) {
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        rec x;
        x.id = de_backend_stmt_column_i64(st, 0);
        x.at = de_backend_stmt_column_i64(st, 1);
        x.actor = de_backend_stmt_column_i64(st, 2);
        x.tenant = col_str(st, 3);
        x.target = col_str(st, 4);
        x.action = col_str(st, 5);
        x.reason = col_str(st, 6);
        x.detail = col_str(st, 7);
        x.request_id = col_str(st, 8);
        const de_str ph = de_backend_stmt_column_blob(st, 9);
        const de_str hh = de_backend_stmt_column_blob(st, 10);
        const char *problem = NULL;
        i64 bad = x.id;
        u8 want[HASH_LEN];
        if (x.id != expect_id) {
            problem = "missing record";
            bad = expect_id;
        } else if (ph.len != HASH_LEN || !de__ct_equal(ph.ptr, prev, HASH_LEN)) {
            problem = "chain broken";
        } else {
            record_hash(prev, &x, want);
            if (hh.len != HASH_LEN || !de__ct_equal(hh.ptr, want, HASH_LEN))
                problem = "record altered";
        }
        if (problem) {
            out->ok = false;
            out->first_bad_id = bad;
            out->problem = problem;
            break;
        }
        memcpy(prev, hh.ptr, HASH_LEN);
        expect_id = x.id + 1;
        out->checked++;
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Retention (DBE-R37: kept 2 years) ---------- */

static de_result prune_locked(de_backend_db *db, i64 before, i64 now, u64 *removed) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(
        db, "SELECT id, hash FROM audit_log WHERE at < ?1 ORDER BY id DESC LIMIT 1", &st));
    de_result r = de_backend_stmt_bind_i64(st, 1, before);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    i64 last = 0;
    u8 hash[HASH_LEN] = {0};
    if (r == DE_OK && row) {
        last = de_backend_stmt_column_i64(st, 0);
        const de_str b = de_backend_stmt_column_blob(st, 1);
        if (b.len == HASH_LEN)
            memcpy(hash, b.ptr, HASH_LEN);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK || last <= 0)
        return r;
    DE_TRY(de_backend_db_prepare(
        db, "INSERT INTO audit_anchor(last_id, hash, pruned_at) VALUES(?1,?2,?3)", &st));
    r = de_backend_stmt_bind_i64(st, 1, last);
    if (r == DE_OK)
        r = de_backend_stmt_bind_blob(st, 2, hash, HASH_LEN);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 3, now);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    DE_TRY(r);
    DE_TRY(de_backend_db_prepare(db, "DELETE FROM audit_log WHERE id <= ?1", &st));
    r = de_backend_stmt_bind_i64(st, 1, last);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    DE_TRY(r);
    const u64 n = (u64)de_backend_db_changes(db);
    if (removed)
        *removed = n;
    char detail[64];
    (void)snprintf(detail, sizeof detail, "through=%lld removed=%llu", (long long)last,
                   (unsigned long long)n);
    rec x = {0};
    x.at = now;
    x.action = DE_STR("audit_pruned");
    x.detail = de_str_from_cstr(detail);
    return append_locked(db, &x);
}

de_result de_backend_auditlog_prune(de_backend_db *db, i64 before, i64 now, u64 *removed) {
    if (!db)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auditlog_prune: NULL database");
    if (removed)
        *removed = 0;
    if (now <= 0)
        now = (i64)time(NULL);
    DE_TRY(de_backend_db_exec(db, "SAVEPOINT auditlog_append"));
    return savepoint_end(db, prune_locked(db, before, now, removed));
}

/* ---------- Reading ---------- */

static void write_opt(de_backend_jw *w, const char *key, de_str s) {
    de_backend_jw_key(w, de_str_from_cstr(key));
    if (s.ptr)
        de_backend_jw_string(w, s);
    else
        de_backend_jw_null(w);
}

static void write_hex(de_backend_jw *w, const char *key, de_str b) {
    static const char k_hex[] = "0123456789abcdef";
    char text[HASH_LEN * 2 + 1];
    const size_t n = b.len > HASH_LEN ? HASH_LEN : b.len;
    for (size_t i = 0; i < n; ++i) {
        text[2 * i] = k_hex[(u8)b.ptr[i] >> 4];
        text[2 * i + 1] = k_hex[(u8)b.ptr[i] & 15];
    }
    de_backend_jw_key(w, de_str_from_cstr(key));
    de_backend_jw_string(w, (de_str){text, n * 2});
}

/* Writes the rows of `st` (the column order of the audit_log SELECTs below) as a "records" array
 * and the next cursor. `limit` rows at most; one more row tells there is a next page. */
static de_result write_rows(de_backend_stmt *st, u32 limit, de_backend_jw *w) {
    de_backend_jw_key(w, DE_STR("records"));
    de_backend_jw_array_begin(w);
    u32 n = 0;
    i64 last = 0;
    bool more = false;
    de_result r = DE_OK;
    for (;;) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        if (n == limit) {
            more = true;
            break;
        }
        last = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("id"));
        de_backend_jw_i64(w, last);
        de_backend_jw_key(w, DE_STR("at"));
        de_backend_jw_i64(w, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(w, DE_STR("actor"));
        de_backend_jw_i64(w, de_backend_stmt_column_i64(st, 2));
        write_opt(w, "tenant", col_str(st, 3));
        write_opt(w, "target", col_str(st, 4));
        write_opt(w, "action", col_str(st, 5));
        write_opt(w, "reason", col_str(st, 6));
        write_opt(w, "detail", col_str(st, 7));
        write_opt(w, "request_id", col_str(st, 8));
        write_hex(w, "hash", de_backend_stmt_column_blob(st, 9));
        de_backend_jw_object_end(w);
        ++n;
    }
    de_backend_jw_array_end(w);
    if (r == DE_OK)
        de_backend_page_write_next(w, more, &last, 1);
    return r;
}

de_result de__auditlog_list(de_backend_db *db, int which, de_str tenant, i64 before_id, u32 limit,
                            de_backend_jw *w) {
    de_backend_stmt *st = NULL;
    const i64 cursor = before_id > 0 ? before_id : INT64_MAX;
    if (which == DE__AUDITLOG_ALL) {
        DE_TRY(de_backend_db_prepare(db,
                                     "SELECT id, at, actor, tenant, target, action, reason, detail,"
                                     " request_id, hash FROM audit_log WHERE id < ?1"
                                     " ORDER BY id DESC LIMIT ?2",
                                     &st));
    } else if (which == DE__AUDITLOG_DEPLOYMENT) {
        DE_TRY(de_backend_db_prepare(db,
                                     "SELECT id, at, actor, tenant, target, action, reason, detail,"
                                     " request_id, hash FROM audit_log WHERE tenant IS NULL"
                                     " AND id < ?1 ORDER BY id DESC LIMIT ?2",
                                     &st));
    } else {
        /* The tenant data-access layer binds the tenant to ?1 (DBE-R10, DBE-R37.AC2). */
        DE_TRY(de_backend_tenant_prepare(db,
                                         "SELECT id, at, actor, tenant, target, action, reason,"
                                         " detail, request_id, hash FROM audit_log"
                                         " WHERE tenant = ?1 AND id < ?2 ORDER BY id DESC"
                                         " LIMIT ?3",
                                         tenant, &st));
    }
    const u32 base = which == DE__AUDITLOG_TENANT ? 2u : 1u;
    de_result r = de_backend_stmt_bind_i64(st, base, cursor);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, base + 1, (i64)limit + 1);
    if (r == DE_OK)
        r = write_rows(st, limit, w);
    de_backend_stmt_finalize(st);
    return r;
}
