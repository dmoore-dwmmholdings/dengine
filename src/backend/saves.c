/* saves.c: de_backend cloud saves (DENG-952, Disegno DBE-R15).
 *
 * One row per (tenant, account, slot). A write is a compare-and-set on the version counter inside
 * one BEGIN IMMEDIATE transaction: the second of two writes from the same base version sees the
 * new version, gets 409 version_conflict and changes nothing (DBE-R15.AC1). The size limit comes
 * from the tenant's "saves" config and is checked on the decoded bytes (DBE-R15.AC2). */
#include "play_common.h"

#include <stdio.h>

#define SAVE_DEFAULT_BYTES 1048576
#define SAVE_DEFAULT_SLOTS 16
#define SLOT_MAX           64u
#define SCHEMA_MAX         64u

struct de_backend_saves {
    const de_allocator *alloc;
    u32 tag;
    de_backend_db *db;
    de_backend_tenancy *tc;
    de_backend_clock_fn clock;
    void *clock_user;
    u32 bytes_ceiling; /* DENG-1356: server-wide ceilings for a tenant's limits */
    u32 slots_ceiling;
};

static const de_backend_migration k_saves_migrations[] = {
    {1, "CREATE TABLE save_slot(tenant TEXT NOT NULL, account_id INTEGER NOT NULL,"
        " slot TEXT NOT NULL, schema TEXT NOT NULL, version INTEGER NOT NULL,"
        " size INTEGER NOT NULL, hash TEXT NOT NULL, data BLOB NOT NULL,"
        " updated_at INTEGER NOT NULL, PRIMARY KEY(tenant, account_id, slot)) STRICT;"
        "CREATE TABLE save_config(tenant TEXT PRIMARY KEY, max_bytes INTEGER NOT NULL,"
        " max_slots INTEGER NOT NULL) STRICT;"},
};

static i64 now_s(const de_backend_saves *s) {
    return play_now(s->clock, s->clock_user);
}

/* ---------- Config section "saves" ---------- */

/* The limits of a tenant without a "saves" section: today's defaults, clamped to the ceilings. */
static i64 def_bytes(const de_backend_saves *s) {
    return SAVE_DEFAULT_BYTES < (i64)s->bytes_ceiling ? SAVE_DEFAULT_BYTES : (i64)s->bytes_ceiling;
}
static i64 def_slots(const de_backend_saves *s) {
    return SAVE_DEFAULT_SLOTS < (i64)s->slots_ceiling ? SAVE_DEFAULT_SLOTS : (i64)s->slots_ceiling;
}

/* 4xx with details {"limit":n} (DENG-1356). */
static void fail_limit(de_backend_response *resp, u16 status, const char *code, const char *msg,
                       i64 limit) {
    char d[48];
    const int n = snprintf(d, sizeof d, "{\"limit\":%lld}", (long long)limit);
    de_backend_respond_error(resp, status, code, msg, (de_str){d, n > 0 ? (size_t)n : 0});
}

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    (void)tenant;
    const de_backend_saves *s = user;
    if (!value)
        return;
    if (!play_is_object(value)) {
        de_backend_config_error(errs, "saves", "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        const de_str key = de_backend_json_key_at(value, i);
        i64 n = 0;
        const bool num = de_backend_json_i64(de_backend_json_at(value, i), &n);
        if (de_str_eq(key, DE_STR("max_bytes"))) {
            if (!num || n < 1 || n > (i64)s->bytes_ceiling) {
                char msg[48];
                snprintf(msg, sizeof msg, "must be 1..%u", (unsigned)s->bytes_ceiling);
                de_backend_config_error(errs, "saves.max_bytes", msg);
            }
        } else if (de_str_eq(key, DE_STR("max_slots"))) {
            if (!num || n < 1 || n > (i64)s->slots_ceiling) {
                char msg[48];
                snprintf(msg, sizeof msg, "must be 1..%u", (unsigned)s->slots_ceiling);
                de_backend_config_error(errs, "saves.max_slots", msg);
            }
        } else {
            de_backend_config_error(errs, "saves", "unknown key (only \"max_bytes\", \"max_slots\")");
        }
    }
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_saves *s = user;
    i64 bytes = def_bytes(s), slots = def_slots(s);
    if (value) {
        (void)de_backend_json_i64(de_backend_json_get(value, "max_bytes"), &bytes);
        (void)de_backend_json_i64(de_backend_json_get(value, "max_slots"), &slots);
    }
    const arg args[] = {AI(bytes), AI(slots)};
    return tq(s->db,
              "INSERT OR REPLACE INTO save_config(tenant, max_bytes, max_slots) VALUES(?1,?2,?3)",
              de_str_from_cstr(tenant), args, 2, NULL, NULL);
}

static void section_remove(const char *tenant, void *user) {
    de_backend_saves *s = user;
    if (tq(s->db, "DELETE FROM save_config WHERE tenant = ?1", de_str_from_cstr(tenant), NULL, 0,
           NULL, NULL) != DE_OK)
        de_error_clear();
}

static de_result limits_of(de_backend_saves *s, de_str tenant, i64 *bytes, i64 *slots) {
    *bytes = def_bytes(s);
    *slots = def_slots(s);
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(s->db, "SELECT max_bytes, max_slots FROM save_config WHERE tenant = ?1", tenant,
                 NULL, 0, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        *bytes = de_backend_stmt_column_i64(st, 0);
        *slots = de_backend_stmt_column_i64(st, 1);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Tenant data (DBE-R41) ---------- */

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_saves *s = user;
    static const table_dump tables[] = {
        {"slots",
         "SELECT account_id, slot, schema, version, size, hash, updated_at, data FROM save_slot"
         " WHERE tenant = ?1 ORDER BY account_id, slot",
         "account_id,slot,schema,version,size,hash,updated_at,data", "ittiitib"},
        {"config", "SELECT max_bytes, max_slots FROM save_config WHERE tenant = ?1",
         "max_bytes,max_slots", "ii"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(play_dump(s->alloc, s->tag, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM save_slot WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM save_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* One player's slots (DBE-R43, DBE-R44). */
static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_saves *s = user;
    static const table_dump tables[] = {
        {"slots",
         "SELECT slot, schema, version, size, hash, updated_at, data FROM save_slot"
         " WHERE tenant = ?1 AND account_id = ?2 ORDER BY slot",
         "slot,schema,version,size,hash,updated_at,data", "ttiitib"},
    };
    return play_dump_account(s->alloc, s->tag, db, tenant, account, jw, tables, 1);
}

static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const arg args[] = {AI(account)};
    return tq(db, "DELETE FROM save_slot WHERE tenant = ?1 AND account_id = ?2",
              de_str_from_cstr(tenant), args, 1, NULL, NULL);
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    DE_TRY(tq(
        db, "UPDATE OR IGNORE save_slot SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
        t, a, 2, NULL, NULL));
    return DE_OK;
}

/* ---------- Routes ---------- */

typedef struct reqctx {
    de_backend_saves *s;
    de_str tenant;
    i64 caller;
    de_str slot;
} reqctx;

static bool start(de_backend_saves *s, de_backend_request *req, de_backend_response *resp,
                  reqctx *rc, bool want_slot) {
    rc->s = s;
    rc->tenant = de_backend_request_tenant(req);
    rc->caller = play_caller(req);
    if (!rc->caller || !rc->tenant.len) {
        play_fail(resp, 401, "unauthenticated", "sign in first");
        return false;
    }
    if (want_slot) {
        rc->slot = de_backend_request_param(req, "slot");
        if (!play_valid_name(rc->slot, SLOT_MAX, false)) {
            play_fail(resp, 422, "invalid_slot", "slot must match ^[a-z0-9][a-z0-9_.-]{0,63}$");
            return false;
        }
    }
    return true;
}

/* Writes the slot columns 0..5 of `st` (and data at column 6 when `data`) as members. */
static bool write_slot_members(de_backend_saves *s, de_backend_jw *jw, de_backend_stmt *st,
                               bool data) {
    de_backend_jw_key(jw, DE_STR("slot"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 0));
    de_backend_jw_key(jw, DE_STR("schema"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 3));
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 4));
    de_backend_jw_key(jw, DE_STR("updated_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 5));
    if (!data)
        return true;
    const de_str b = de_backend_stmt_column_blob(st, 6);
    const size_t cap = de__b64url_encoded_len(b.len) + 1;
    char *buf = (char *)DE_ALLOC(s->alloc, cap, 1, s->tag);
    if (!buf)
        return false;
    const size_t len = de__b64url_encode(b.ptr, b.len, buf);
    de_backend_jw_key(jw, DE_STR("data"));
    de_backend_jw_string(jw, (de_str){buf, len});
    DE_FREE(s->alloc, buf, cap);
    return true;
}

/* Opens the caller's slot: slot, schema, version, size, hash, updated_at, data. */
static de_result slot_stmt(reqctx *rc, de_backend_stmt **st) {
    const arg args[] = {AI(rc->caller), AS(rc->slot)};
    return tstmt(rc->s->db,
                 "SELECT slot, schema, version, size, hash, updated_at, data FROM save_slot WHERE tenant = ?1 AND account_id = ?2"
                 " AND slot = ?3",
                 rc->tenant, args, 2, st);
}

static void h_list(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc, false))
        return;
    /* Oldest slot first; the cursor holds the rowid of the last slot sent (DBE-R28.AC1). A slot
     * written again keeps its row, so it never moves across a cursor. */
    de_backend_page pg;
    if (de_backend_page_read(req, resp, 50, 100, 1, &pg) != DE_OK) {
        de_error_clear();
        return;
    }
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(rc.caller), AI(pg.has_cursor ? pg.keys[0] : 0), AI((i64)pg.limit + 1)};
    if (tstmt(rc.s->db,
              "SELECT slot, schema, version, size, hash, updated_at, rowid FROM save_slot"
              " WHERE tenant = ?1 AND account_id = ?2 AND rowid > ?3 ORDER BY rowid LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        play_fail_db(rc.s->db, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("slots"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK || !row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 6);
        de_backend_jw_object_begin(jw);
        (void)write_slot_members(rc.s, jw, st, false);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
    de_error_clear();
}

static void h_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc, true))
        return;
    de_backend_stmt *st = NULL;
    bool row = false;
    if (slot_stmt(&rc, &st) != DE_OK || de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        play_fail_db(rc.s->db, resp, false);
        return;
    }
    if (!row) {
        de_backend_stmt_finalize(st);
        play_fail(resp, 404, "save_not_found", "no such save slot");
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    const bool ok = write_slot_members(rc.s, jw, st, true);
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
    if (!ok)
        play_fail(resp, 500, "internal_error", "out of memory");
}

/* 409 version_conflict with {"base_version","current_version","current":{...}|null}. */
static void respond_conflict(reqctx *rc, de_backend_response *resp, i64 base) {
    de_backend_jw *jw = NULL;
    if (de_backend_jw_create(rc->s->alloc, &jw) != DE_OK) {
        de_error_clear();
        play_fail(resp, 409, "version_conflict", "the save changed since base_version");
        return;
    }
    de_backend_stmt *st = NULL;
    bool row = false;
    i64 current = 0;
    bool ok = slot_stmt(rc, &st) == DE_OK && de_backend_stmt_step(st, &row) == DE_OK;
    if (ok && row)
        current = de_backend_stmt_column_i64(st, 2);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("base_version"));
    de_backend_jw_i64(jw, base);
    de_backend_jw_key(jw, DE_STR("current_version"));
    de_backend_jw_i64(jw, current);
    de_backend_jw_key(jw, DE_STR("current"));
    if (ok && row) {
        de_backend_jw_object_begin(jw);
        ok = write_slot_members(rc->s, jw, st, true);
        de_backend_jw_object_end(jw);
    } else {
        de_backend_jw_null(jw);
    }
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
    de_str details = {NULL, 0};
    if (!ok || de_backend_jw_text(jw, &details) != DE_OK)
        details = (de_str){NULL, 0};
    de_error_clear();
    de_backend_respond_error(resp, 409, "version_conflict", "the save changed since base_version",
                             details);
    de_backend_jw_destroy(jw);
}

static void h_put(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc, true))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!play_is_object(body)) {
        play_fail(resp, 422, "invalid_body", "body must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(body); ++i) {
        const de_str k = de_backend_json_key_at(body, i);
        if (!de_str_eq(k, DE_STR("schema")) && !de_str_eq(k, DE_STR("base_version")) &&
            !de_str_eq(k, DE_STR("data"))) {
            play_fail(resp, 422, "invalid_body", "unknown key");
            return;
        }
    }
    const de_str schema = de_backend_json_string(de_backend_json_get(body, "schema"));
    i64 base = -1;
    const de_backend_json *dv = de_backend_json_get(body, "data");
    if (!play_valid_name(schema, SCHEMA_MAX, false)) {
        play_fail(resp, 422, "invalid_schema", "schema must match ^[a-z0-9][a-z0-9_.-]{0,63}$");
        return;
    }
    if (!de_backend_json_i64(de_backend_json_get(body, "base_version"), &base) || base < 0) {
        play_fail(resp, 422, "invalid_base_version", "base_version must be an integer >= 0");
        return;
    }
    if (de_backend_json_type_of(dv) != DE_BACKEND_JSON_STRING) {
        play_fail(resp, 422, "invalid_data", "data must be a base64url string");
        return;
    }
    i64 max_bytes = 0, max_slots = 0;
    if (limits_of(rc.s, rc.tenant, &max_bytes, &max_slots) != DE_OK) {
        play_fail_db(rc.s->db, resp, false);
        return;
    }
    const de_str enc = de_backend_json_string(dv);
    /* Decoded bytes are 3/4 of the text; anything longer than the limit allows is too large. */
    if ((u64)enc.len > ((u64)max_bytes * 4u + 2u) / 3u) {
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    const size_t cap = (size_t)max_bytes + 3u;
    u8 *data = (u8 *)DE_ALLOC(rc.s->alloc, cap, 1, rc.s->tag);
    if (!data) {
        play_fail(resp, 500, "internal_error", "out of memory");
        return;
    }
    size_t len = 0;
    if (!de__b64url_decode(enc, data, cap, &len)) {
        DE_FREE(rc.s->alloc, data, cap);
        play_fail(resp, 422, "invalid_data", "data must be a base64url string");
        return;
    }
    if (len > (size_t)max_bytes) {
        DE_FREE(rc.s->alloc, data, cap);
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    u8 h[32];
    char hex[65];
    de__sha256(data, len, h);
    play_hex32(h, hex);

    de_backend_db *db = rc.s->db;
    if (de_backend_db_begin(db) != DE_OK) {
        DE_FREE(rc.s->alloc, data, cap);
        play_fail_db(db, resp, false);
        return;
    }
    i64 current = 0;
    bool found = false;
    const arg a_key[] = {AI(rc.caller), AS(rc.slot)};
    de_result r = tq(db,
                     "SELECT version FROM save_slot WHERE tenant = ?1 AND account_id = ?2"
                     " AND slot = ?3",
                     rc.tenant, a_key, 2, &current, &found);
    if (!found)
        current = 0;
    if (r == DE_OK && current != base) {
        (void)de_backend_db_rollback(db);
        DE_FREE(rc.s->alloc, data, cap);
        respond_conflict(&rc, resp, base);
        return;
    }
    if (r == DE_OK && !found) {
        i64 count = 0;
        const arg a_acc[] = {AI(rc.caller)};
        r = tq(db, "SELECT COUNT(*) FROM save_slot WHERE tenant = ?1 AND account_id = ?2",
               rc.tenant, a_acc, 1, &count, NULL);
        if (r == DE_OK && count >= max_slots) {
            (void)de_backend_db_rollback(db);
            DE_FREE(rc.s->alloc, data, cap);
            fail_limit(resp, 422, "too_many_slots", "the account has no free save slot", max_slots);
            return;
        }
    }
    const i64 now = now_s(rc.s);
    if (r == DE_OK) {
        const arg args[] = {AI(rc.caller), AS(rc.slot), AS(schema), AI(current + 1),
                            AI((i64)len), AC(hex), AB(data, len), AI(now)};
        /* An upsert keeps the row (and its rowid, the paging key of GET saves). */
        r = tq(db,
               "INSERT INTO save_slot(tenant, account_id, slot, schema, version, size,"
               " hash, data, updated_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)"
               " ON CONFLICT(tenant, account_id, slot) DO UPDATE SET schema = excluded.schema,"
               " version = excluded.version, size = excluded.size, hash = excluded.hash,"
               " data = excluded.data, updated_at = excluded.updated_at",
               rc.tenant, args, 8, NULL, NULL);
    }
    DE_FREE(rc.s->alloc, data, cap);
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("slot"));
    de_backend_jw_string(jw, rc.slot);
    de_backend_jw_key(jw, DE_STR("schema"));
    de_backend_jw_string(jw, schema);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, current + 1);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, (i64)len);
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_cstr(jw, hex);
    de_backend_jw_key(jw, DE_STR("updated_at"));
    de_backend_jw_i64(jw, now);
    de_backend_jw_object_end(jw);
}

static void h_delete(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc, true))
        return;
    i64 version = 0;
    if (!play_parse_id(de_backend_request_query(req, "version"), &version)) {
        play_fail(resp, 422, "invalid_version", "?version= must name the version to delete");
        return;
    }
    de_backend_db *db = rc.s->db;
    if (de_backend_db_begin(db) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    i64 current = 0;
    bool found = false;
    const arg a_key[] = {AI(rc.caller), AS(rc.slot)};
    de_result r = tq(db,
                     "SELECT version FROM save_slot WHERE tenant = ?1 AND account_id = ?2"
                     " AND slot = ?3",
                     rc.tenant, a_key, 2, &current, &found);
    if (r == DE_OK && !found) {
        (void)de_backend_db_rollback(db);
        play_fail(resp, 404, "save_not_found", "no such save slot");
        return;
    }
    if (r == DE_OK && current != version) {
        (void)de_backend_db_rollback(db);
        respond_conflict(&rc, resp, version);
        return;
    }
    if (r == DE_OK)
        r = tq(db, "DELETE FROM save_slot WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3",
               rc.tenant, a_key, 2, NULL, NULL);
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* ---------- Lifetime ---------- */

de_result de_backend_saves_create(de_backend_server *srv, const de_backend_saves_desc *desc,
                                  de_backend_saves **out) {
    if (!srv || !desc || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_saves_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_saves *s =
        (de_backend_saves *)DE_ALLOC(alloc, sizeof *s, DE_ALIGNOF(de_backend_saves), tag);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_saves_create: no memory");
    memset(s, 0, sizeof *s);
    s->alloc = alloc;
    s->tag = tag;
    s->db = de_backend_server_db(srv);
    s->tc = desc->tenancy;
    s->clock = desc->clock;
    s->clock_user = desc->clock_user;
    s->bytes_ceiling = desc->limits.max_bytes_ceiling ? desc->limits.max_bytes_ceiling
                                                      : DE_BACKEND_SAVE_BYTES_MAX;
    s->slots_ceiling = desc->limits.max_slots_ceiling ? desc->limits.max_slots_ceiling
                                                      : DE_BACKEND_SAVE_SLOTS_MAX;
    if (s->bytes_ceiling > DE_BACKEND_SAVE_BYTES_HARD_MAX ||
        s->slots_ceiling > DE_BACKEND_SAVE_SLOTS_HARD_MAX) {
        DE_FREE(alloc, s, sizeof *s);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_saves_create: ceiling over the hard maximum");
    }
    de_result r = de_backend_db_migrate(
        s->db, "saves", k_saves_migrations,
        (u32)(sizeof k_saves_migrations / sizeof k_saves_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"saves", section_validate, section_apply,
                                                    section_remove, s};
        r = de_backend_tenancy_add_section(s->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "saves",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = s,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
        r = de_backend_tenancy_add_data(s->tc, &data);
    }
    const u32 put_body = (u32)de__b64url_encoded_len(s->bytes_ceiling) + 1024u;
    const play_route routes[] = {
        {DE_BACKEND_GET, "saves", h_list, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_GET, "saves/{slot}", h_get, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_PUT, "saves/{slot}", h_put, put_body, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_DELETE, "saves/{slot}", h_delete, 0, DE_BACKEND_CLASS_SAVES},
    };
    if (r == DE_OK)
        r = play_add_routes(srv, routes, (u32)(sizeof routes / sizeof routes[0]), s);
    if (r != DE_OK) {
        DE_FREE(alloc, s, sizeof *s);
        return r;
    }
    *out = s;
    return DE_OK;
}

void de_backend_saves_destroy(de_backend_saves *s) {
    if (!s)
        return;
    DE_FREE(s->alloc, s, sizeof *s);
}
