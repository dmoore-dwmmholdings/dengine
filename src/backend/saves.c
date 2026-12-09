/* saves.c: de_backend cloud saves (DENG-952, Disegno DBE-R15).
 *
 * One row per (tenant, account, slot). A write is a compare-and-set on the version counter inside
 * one BEGIN IMMEDIATE transaction: the second of two writes from the same base version sees the
 * new version, gets 409 version_conflict and changes nothing (DBE-R15.AC1). The size limit comes
 * from the tenant's "saves" config and is checked on the decoded bytes (DBE-R15.AC2).
 *
 * DENG-1359: a large save can also be written as an upload session of fixed-size parts and read
 * back part by part, so the memory of one request is bounded by the chunk size, not by the save.
 * The parts wait in save_upload_part until the commit, which is the same compare-and-set as a
 * single-body write; the commit moves them into save_chunk in one transaction, so a reader sees
 * either the old save or the whole new one. A session that is not committed expires and never
 * counts against the slot limit (only a committed save takes a slot). */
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
    u32 chunk_bytes; /* DENG-1359: raw bytes of one part of a chunked save */
    i64 upload_ttl_s;
};

static const de_backend_migration k_saves_migrations[] = {
    {1, "CREATE TABLE save_slot(tenant TEXT NOT NULL, account_id INTEGER NOT NULL,"
        " slot TEXT NOT NULL, schema TEXT NOT NULL, version INTEGER NOT NULL,"
        " size INTEGER NOT NULL, hash TEXT NOT NULL, data BLOB NOT NULL,"
        " updated_at INTEGER NOT NULL, PRIMARY KEY(tenant, account_id, slot)) STRICT;"
        "CREATE TABLE save_config(tenant TEXT PRIMARY KEY, max_bytes INTEGER NOT NULL,"
        " max_slots INTEGER NOT NULL) STRICT;"},
    /* DENG-1359: chunk_bytes 0 = the save is in save_slot.data; else its parts are in save_chunk
     * (keyed by the slot's rowid, which an upsert keeps). */
    {2, "ALTER TABLE save_slot ADD COLUMN chunk_bytes INTEGER NOT NULL DEFAULT 0;"
        "CREATE TABLE save_chunk(tenant TEXT NOT NULL, slot_rowid INTEGER NOT NULL,"
        " idx INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY(tenant, slot_rowid, idx)) STRICT;"
        "CREATE TABLE save_upload(tenant TEXT NOT NULL, id TEXT NOT NULL,"
        " account_id INTEGER NOT NULL, slot TEXT NOT NULL, schema TEXT NOT NULL,"
        " base_version INTEGER NOT NULL, size INTEGER NOT NULL, chunk_bytes INTEGER NOT NULL,"
        " expires_at INTEGER NOT NULL, PRIMARY KEY(tenant, id)) STRICT;"
        "CREATE TABLE save_upload_part(tenant TEXT NOT NULL, id TEXT NOT NULL,"
        " idx INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY(tenant, id, idx)) STRICT;"},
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
         "SELECT account_id, slot, schema, version, size, hash, updated_at, data, chunk_bytes"
         " FROM save_slot WHERE tenant = ?1 ORDER BY account_id, slot",
         "account_id,slot,schema,version,size,hash,updated_at,data,chunk_bytes", "ittiitibi"},
        {"chunks",
         "SELECT s.account_id, s.slot, c.idx, c.data FROM save_chunk c JOIN save_slot s"
         " ON s.tenant = c.tenant AND s.rowid = c.slot_rowid WHERE c.tenant = ?1"
         " ORDER BY s.account_id, s.slot, c.idx",
         "account_id,slot,idx,data", "itib"},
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
    DE_TRY(tq(db, "DELETE FROM save_chunk WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM save_upload_part WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM save_upload WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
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
        {"chunks",
         "SELECT s.slot, c.idx, c.data FROM save_chunk c JOIN save_slot s"
         " ON s.tenant = c.tenant AND s.rowid = c.slot_rowid WHERE c.tenant = ?1"
         " AND s.account_id = ?2 ORDER BY s.slot, c.idx",
         "slot,idx,data", "tib"},
    };
    return play_dump_account(s->alloc, s->tag, db, tenant, account, jw, tables, 2);
}

static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const arg args[] = {AI(account)};
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db,
              "DELETE FROM save_chunk WHERE tenant = ?1 AND slot_rowid IN (SELECT rowid FROM"
              " save_slot WHERE tenant = ?1 AND account_id = ?2)",
              t, args, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM save_upload_part WHERE tenant = ?1 AND id IN (SELECT id FROM"
              " save_upload WHERE tenant = ?1 AND account_id = ?2)",
              t, args, 1, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM save_upload WHERE tenant = ?1 AND account_id = ?2", t, args, 1,
              NULL, NULL));
    return tq(db, "DELETE FROM save_slot WHERE tenant = ?1 AND account_id = ?2", t, args, 1, NULL,
              NULL);
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    const arg a_from[] = {AI(from)};
    DE_TRY(tq(db,
              "DELETE FROM save_upload_part WHERE tenant = ?1 AND id IN (SELECT id FROM"
              " save_upload WHERE tenant = ?1 AND account_id = ?2)",
              t, a_from, 1, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM save_upload WHERE tenant = ?1 AND account_id = ?2", t, a_from, 1,
              NULL, NULL));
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

/* Writes the slot columns 0..5 of `st` (and data at column 6 and chunk_bytes at column 7 when
 * `data`) as members. */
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
    /* A chunked save (DENG-1359) has no inline data: the client reads it with GET
     * saves/{slot}/chunks/{index}. */
    const i64 chunk = de_backend_stmt_column_i64(st, 7);
    if (chunk > 0) {
        const i64 size = de_backend_stmt_column_i64(st, 3);
        de_backend_jw_key(jw, DE_STR("chunk_bytes"));
        de_backend_jw_i64(jw, chunk);
        de_backend_jw_key(jw, DE_STR("chunks"));
        de_backend_jw_i64(jw, (size + chunk - 1) / chunk);
        de_backend_jw_key(jw, DE_STR("data"));
        de_backend_jw_null(jw);
        return true;
    }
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

/* Opens the caller's slot: slot, schema, version, size, hash, updated_at, data, chunk_bytes. */
static de_result slot_stmt(reqctx *rc, de_backend_stmt **st) {
    const arg args[] = {AI(rc->caller), AS(rc->slot)};
    return tstmt(rc->s->db,
                 "SELECT slot, schema, version, size, hash, updated_at, data, chunk_bytes FROM save_slot"
                 " WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3",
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

/* The slot record a write answers with. `chunk` > 0 for a chunked save. */
static void respond_saved(de_backend_response *resp, u16 status, de_str slot, de_str schema,
                          i64 version, i64 size, const char *hex, i64 now, i64 chunk) {
    de_backend_jw *jw = de_backend_respond_writer(resp, status);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("slot"));
    de_backend_jw_string(jw, slot);
    de_backend_jw_key(jw, DE_STR("schema"));
    de_backend_jw_string(jw, schema);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, version);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, size);
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_cstr(jw, hex);
    de_backend_jw_key(jw, DE_STR("updated_at"));
    de_backend_jw_i64(jw, now);
    if (chunk > 0) {
        de_backend_jw_key(jw, DE_STR("chunk_bytes"));
        de_backend_jw_i64(jw, chunk);
        de_backend_jw_key(jw, DE_STR("chunks"));
        de_backend_jw_i64(jw, (size + chunk - 1) / chunk);
    }
    de_backend_jw_object_end(jw);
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
        /* A single-body write replaces a chunked save: its chunks go in the same transaction. */
        r = tq(db,
               "DELETE FROM save_chunk WHERE tenant = ?1 AND slot_rowid IN (SELECT rowid FROM"
               " save_slot WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3)",
               rc.tenant, a_key, 2, NULL, NULL);
        /* An upsert keeps the row (and its rowid, the paging key of GET saves). */
        if (r == DE_OK)
            r = tq(db,
                   "INSERT INTO save_slot(tenant, account_id, slot, schema, version, size,"
                   " hash, data, updated_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)"
                   " ON CONFLICT(tenant, account_id, slot) DO UPDATE SET schema = excluded.schema,"
                   " version = excluded.version, size = excluded.size, hash = excluded.hash,"
                   " data = excluded.data, updated_at = excluded.updated_at, chunk_bytes = 0",
                   rc.tenant, args, 8, NULL, NULL);
    }
    DE_FREE(rc.s->alloc, data, cap);
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    respond_saved(resp, 200, rc.slot, schema, current + 1, (i64)len, hex, now, 0);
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
        r = tq(db,
               "DELETE FROM save_chunk WHERE tenant = ?1 AND slot_rowid IN (SELECT rowid FROM"
               " save_slot WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3)",
               rc.tenant, a_key, 2, NULL, NULL);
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

/* ---------- Chunked saves (DENG-1359) ---------- */

#define UPLOAD_ID_LEN    32u
#define UPLOADS_OPEN_MAX 4

typedef struct upload {
    char schema[SCHEMA_MAX + 1];
    i64 base, size, chunk, expires;
} upload;

/* 4xx with details {"<key>":n}. */
static void fail_num(de_backend_response *resp, u16 status, const char *code, const char *msg,
                     const char *key, i64 n) {
    char d[64];
    const int len = snprintf(d, sizeof d, "{\"%s\":%lld}", key, (long long)n);
    de_backend_respond_error(resp, status, code, msg, (de_str){d, len > 0 ? (size_t)len : 0});
}

static bool valid_upload_id(de_str s) {
    if (s.len != UPLOAD_ID_LEN)
        return false;
    for (size_t i = 0; i < s.len; ++i) {
        const char ch = s.ptr[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            return false;
    }
    return true;
}

/* Removes an upload session and its parts. */
static void drop_upload(reqctx *rc, de_str id) {
    const arg a[] = {AS(id)};
    if (tq(rc->s->db, "DELETE FROM save_upload_part WHERE tenant = ?1 AND id = ?2", rc->tenant, a,
           1, NULL, NULL) != DE_OK ||
        tq(rc->s->db, "DELETE FROM save_upload WHERE tenant = ?1 AND id = ?2", rc->tenant, a, 1,
           NULL, NULL) != DE_OK)
        de_error_clear();
}

/* Removes every session of the tenant that has expired (abandoned uploads, AC4). */
static de_result sweep_uploads(reqctx *rc, i64 now) {
    const arg a[] = {AI(now)};
    DE_TRY(tq(rc->s->db,
              "DELETE FROM save_upload_part WHERE tenant = ?1 AND id IN (SELECT id FROM"
              " save_upload WHERE tenant = ?1 AND expires_at <= ?2)",
              rc->tenant, a, 1, NULL, NULL));
    return tq(rc->s->db, "DELETE FROM save_upload WHERE tenant = ?1 AND expires_at <= ?2",
              rc->tenant, a, 1, NULL, NULL);
}

/* The caller's live session `id` for the slot: 1 found, 0 none (or expired), -1 storage error. */
static int upload_load(reqctx *rc, de_str id, upload *u) {
    if (!valid_upload_id(id))
        return 0;
    de_backend_stmt *st = NULL;
    const arg a[] = {AS(id), AI(rc->caller), AS(rc->slot)};
    if (tstmt(rc->s->db,
              "SELECT schema, base_version, size, chunk_bytes, expires_at FROM save_upload"
              " WHERE tenant = ?1 AND id = ?2 AND account_id = ?3 AND slot = ?4",
              rc->tenant, a, 3, &st) != DE_OK)
        return -1;
    bool row = false;
    if (de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        return -1;
    }
    if (row) {
        const de_str sc = de_backend_stmt_column_text(st, 0);
        snprintf(u->schema, sizeof u->schema, "%.*s", (int)sc.len, sc.ptr);
        u->base = de_backend_stmt_column_i64(st, 1);
        u->size = de_backend_stmt_column_i64(st, 2);
        u->chunk = de_backend_stmt_column_i64(st, 3);
        u->expires = de_backend_stmt_column_i64(st, 4);
    }
    de_backend_stmt_finalize(st);
    if (row && u->expires <= now_s(rc->s)) {
        drop_upload(rc, id);
        return 0;
    }
    return row ? 1 : 0;
}

/* Loads the session named by the {id} parameter; answers the error and returns false when it is
 * missing. */
static bool upload_of(reqctx *rc, de_backend_request *req, de_backend_response *resp, upload *u,
                      de_str *id) {
    *id = de_backend_request_param(req, "id");
    const int f = upload_load(rc, *id, u);
    if (f < 0) {
        play_fail_db(rc->s->db, resp, false);
        return false;
    }
    if (f == 0) {
        play_fail(resp, 404, "upload_not_found", "no such upload (it may have expired)");
        return false;
    }
    return true;
}

static i64 chunk_count(i64 size, i64 chunk) {
    return (size + chunk - 1) / chunk;
}

static i64 part_bytes(const upload *u, i64 idx) {
    const i64 chunks = chunk_count(u->size, u->chunk);
    return idx == chunks - 1 ? u->size - idx * u->chunk : u->chunk;
}

/* The version of the caller's slot (0 and found false when there is none). */
static de_result slot_version(reqctx *rc, i64 *version, bool *found) {
    *version = 0;
    const arg a[] = {AI(rc->caller), AS(rc->slot)};
    return tq(rc->s->db,
              "SELECT version FROM save_slot WHERE tenant = ?1 AND account_id = ?2"
              " AND slot = ?3",
              rc->tenant, a, 2, version, found);
}

/* POST saves/{slot}/uploads {"schema","base_version","size"}: opens a session. A save over the
 * limit is refused here from its declared size; a stale base_version is refused here too, so a
 * client does not send parts for a save that cannot commit (the commit checks again). */
static void h_upload_begin(de_backend_request *req, de_backend_response *resp, void *user) {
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
            !de_str_eq(k, DE_STR("size"))) {
            play_fail(resp, 422, "invalid_body", "unknown key");
            return;
        }
    }
    const de_str schema = de_backend_json_string(de_backend_json_get(body, "schema"));
    i64 base = -1, size = 0;
    if (!play_valid_name(schema, SCHEMA_MAX, false)) {
        play_fail(resp, 422, "invalid_schema", "schema must match ^[a-z0-9][a-z0-9_.-]{0,63}$");
        return;
    }
    if (!de_backend_json_i64(de_backend_json_get(body, "base_version"), &base) || base < 0) {
        play_fail(resp, 422, "invalid_base_version", "base_version must be an integer >= 0");
        return;
    }
    if (!de_backend_json_i64(de_backend_json_get(body, "size"), &size) || size < 1) {
        play_fail(resp, 422, "invalid_size", "size must be the save's byte count, at least 1");
        return;
    }
    de_backend_saves *s = rc.s;
    i64 max_bytes = 0, max_slots = 0;
    if (limits_of(s, rc.tenant, &max_bytes, &max_slots) != DE_OK) {
        play_fail_db(s->db, resp, false);
        return;
    }
    if (size > max_bytes) {
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    const i64 now = now_s(s);
    if (de_backend_db_begin(s->db) != DE_OK) {
        play_fail_db(s->db, resp, false);
        return;
    }
    i64 current = 0, count = 0;
    bool found = false;
    const arg a_slot[] = {AI(rc.caller), AS(rc.slot)};
    const arg a_acc[] = {AI(rc.caller)};
    de_result r = sweep_uploads(&rc, now);
    /* A new session for a slot replaces the client's older one for it. */
    if (r == DE_OK)
        r = tq(s->db,
               "DELETE FROM save_upload_part WHERE tenant = ?1 AND id IN (SELECT id FROM"
               " save_upload WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3)",
               rc.tenant, a_slot, 2, NULL, NULL);
    if (r == DE_OK)
        r = tq(s->db,
               "DELETE FROM save_upload WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3",
               rc.tenant, a_slot, 2, NULL, NULL);
    if (r == DE_OK)
        r = slot_version(&rc, &current, &found);
    if (r == DE_OK && current != base) {
        (void)de_backend_db_rollback(s->db);
        respond_conflict(&rc, resp, base);
        return;
    }
    if (r == DE_OK && !found) {
        r = tq(s->db, "SELECT COUNT(*) FROM save_slot WHERE tenant = ?1 AND account_id = ?2",
               rc.tenant, a_acc, 1, &count, NULL);
        if (r == DE_OK && count >= max_slots) {
            (void)de_backend_db_rollback(s->db);
            fail_limit(resp, 422, "too_many_slots", "the account has no free save slot",
                       max_slots);
            return;
        }
    }
    if (r == DE_OK)
        r = tq(s->db, "SELECT COUNT(*) FROM save_upload WHERE tenant = ?1 AND account_id = ?2",
               rc.tenant, a_acc, 1, &count, NULL);
    if (r == DE_OK && count >= UPLOADS_OPEN_MAX) {
        (void)de_backend_db_rollback(s->db);
        fail_limit(resp, 409, "too_many_uploads", "too many unfinished uploads", UPLOADS_OPEN_MAX);
        return;
    }
    u8 rnd[32];
    char hex[65];
    if (r == DE_OK)
        r = de__backend_random(rnd, sizeof rnd);
    if (r == DE_OK) {
        play_hex32(rnd, hex);
        const i64 expires = now + s->upload_ttl_s;
        const de_str id = {hex, UPLOAD_ID_LEN};
        const arg args[] = {AS(id),   AI(rc.caller), AS(rc.slot),        AS(schema),
                            AI(base), AI(size),      AI(s->chunk_bytes), AI(expires)};
        r = tq(s->db,
               "INSERT INTO save_upload(tenant, id, account_id, slot, schema, base_version,"
               " size, chunk_bytes, expires_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)",
               rc.tenant, args, 8, NULL, NULL);
        if (r == DE_OK)
            r = de_backend_db_commit(s->db);
        if (r == DE_OK) {
            de_backend_jw *jw = de_backend_respond_writer(resp, 201);
            de_backend_jw_object_begin(jw);
            de_backend_jw_key(jw, DE_STR("upload_id"));
            de_backend_jw_string(jw, id);
            de_backend_jw_key(jw, DE_STR("slot"));
            de_backend_jw_string(jw, rc.slot);
            de_backend_jw_key(jw, DE_STR("size"));
            de_backend_jw_i64(jw, size);
            de_backend_jw_key(jw, DE_STR("chunk_bytes"));
            de_backend_jw_i64(jw, s->chunk_bytes);
            de_backend_jw_key(jw, DE_STR("chunks"));
            de_backend_jw_i64(jw, chunk_count(size, s->chunk_bytes));
            de_backend_jw_key(jw, DE_STR("expires_at"));
            de_backend_jw_i64(jw, expires);
            de_backend_jw_object_end(jw);
            return;
        }
    }
    play_fail_db(s->db, resp, true);
}

/* GET saves/{slot}/uploads/{id}: what a resuming client needs. */
static void h_upload_status(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    upload u;
    de_str id;
    if (!start(user, req, resp, &rc, true) || !upload_of(&rc, req, resp, &u, &id))
        return;
    de_backend_stmt *st = NULL;
    const arg a[] = {AS(id)};
    if (tstmt(rc.s->db,
              "SELECT idx FROM save_upload_part WHERE tenant = ?1 AND id = ?2 ORDER BY idx",
              rc.tenant, a, 1, &st) != DE_OK) {
        play_fail_db(rc.s->db, resp, false);
        return;
    }
    const i64 chunks = chunk_count(u.size, u.chunk);
    i64 received = 0, next_missing = -1;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK || !row)
            break;
        if (next_missing < 0 && de_backend_stmt_column_i64(st, 0) != received)
            next_missing = received;
        ++received;
    }
    de_backend_stmt_finalize(st);
    if (next_missing < 0)
        next_missing = received; /* the first part not yet sent; == chunks when all are in */
    de_error_clear();
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("upload_id"));
    de_backend_jw_string(jw, id);
    de_backend_jw_key(jw, DE_STR("schema"));
    de_backend_jw_cstr(jw, u.schema);
    de_backend_jw_key(jw, DE_STR("base_version"));
    de_backend_jw_i64(jw, u.base);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, u.size);
    de_backend_jw_key(jw, DE_STR("chunk_bytes"));
    de_backend_jw_i64(jw, u.chunk);
    de_backend_jw_key(jw, DE_STR("chunks"));
    de_backend_jw_i64(jw, chunks);
    de_backend_jw_key(jw, DE_STR("received"));
    de_backend_jw_i64(jw, received);
    de_backend_jw_key(jw, DE_STR("next_missing"));
    de_backend_jw_i64(jw, next_missing);
    de_backend_jw_key(jw, DE_STR("expires_at"));
    de_backend_jw_i64(jw, u.expires);
    de_backend_jw_object_end(jw);
}

/* PUT saves/{slot}/uploads/{id}/parts/{idx} {"data"}: stores one part (a part may be sent again;
 * the last copy wins). Every part is chunk_bytes long except the last. The limit is checked
 * against the bytes actually received as well as against the declared size (AC3). */
static void h_upload_part(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    upload u;
    de_str id;
    if (!start(user, req, resp, &rc, true) || !upload_of(&rc, req, resp, &u, &id))
        return;
    de_backend_saves *s = rc.s;
    i64 max_bytes = 0, max_slots = 0, idx = -1;
    if (limits_of(s, rc.tenant, &max_bytes, &max_slots) != DE_OK) {
        play_fail_db(s->db, resp, false);
        return;
    }
    if (u.size > max_bytes) { /* the tenant lowered its limit during the upload */
        drop_upload(&rc, id);
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    const i64 chunks = chunk_count(u.size, u.chunk);
    if (!play_parse_i64(de_backend_request_param(req, "idx"), &idx) || idx < 0 || idx >= chunks) {
        fail_num(resp, 400, "invalid_chunk", "part index out of range", "chunks", chunks);
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!play_is_object(body) || de_backend_json_count(body) != 1 ||
        de_backend_json_type_of(de_backend_json_get(body, "data")) != DE_BACKEND_JSON_STRING) {
        play_fail(resp, 422, "invalid_body", "body must be {\"data\": base64url}");
        return;
    }
    const de_str enc = de_backend_json_string(de_backend_json_get(body, "data"));
    const size_t cap = (size_t)((enc.len / 4u) * 3u) + 3u; /* bounded by the route's body limit */
    u8 *data = (u8 *)DE_ALLOC(s->alloc, cap, 1, s->tag);
    if (!data) {
        play_fail(resp, 500, "internal_error", "out of memory");
        return;
    }
    size_t len = 0;
    if (!de__b64url_decode(enc, data, cap, &len)) {
        DE_FREE(s->alloc, data, cap);
        play_fail(resp, 422, "invalid_data", "data must be a base64url string");
        return;
    }
    i64 others = 0, received = 0;
    const arg a_idx[] = {AS(id), AI(idx)};
    de_result r = tq(s->db,
                     "SELECT COALESCE(SUM(length(data)), 0) FROM save_upload_part"
                     " WHERE tenant = ?1 AND id = ?2 AND idx <> ?3",
                     rc.tenant, a_idx, 2, &others, NULL);
    if (r != DE_OK) {
        DE_FREE(s->alloc, data, cap);
        play_fail_db(s->db, resp, false);
        return;
    }
    if (others + (i64)len > max_bytes) { /* more bytes arrived than the limit allows */
        DE_FREE(s->alloc, data, cap);
        drop_upload(&rc, id);
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    if ((i64)len != part_bytes(&u, idx)) {
        DE_FREE(s->alloc, data, cap);
        fail_num(resp, 422, "invalid_chunk_size", "the part has the wrong length", "expected",
                 part_bytes(&u, idx));
        return;
    }
    const i64 expires = now_s(s) + s->upload_ttl_s;
    const arg a_part[] = {AS(id), AI(idx), AB(data, len)};
    const arg a_exp[] = {AI(expires), AS(id)};
    const arg a_id[] = {AS(id)};
    r = de_backend_db_begin(s->db);
    if (r == DE_OK)
        r = tq(s->db,
               "INSERT OR REPLACE INTO save_upload_part(tenant, id, idx, data)"
               " VALUES(?1,?2,?3,?4)",
               rc.tenant, a_part, 3, NULL, NULL);
    DE_FREE(s->alloc, data, cap);
    if (r == DE_OK)
        r = tq(s->db, "UPDATE save_upload SET expires_at = ?2 WHERE tenant = ?1 AND id = ?3",
               rc.tenant, a_exp, 2, NULL, NULL);
    if (r == DE_OK)
        r = tq(s->db, "SELECT COUNT(*) FROM save_upload_part WHERE tenant = ?1 AND id = ?2",
               rc.tenant, a_id, 1, &received, NULL);
    if (r == DE_OK)
        r = de_backend_db_commit(s->db);
    if (r != DE_OK) {
        play_fail_db(s->db, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("upload_id"));
    de_backend_jw_string(jw, id);
    de_backend_jw_key(jw, DE_STR("index"));
    de_backend_jw_i64(jw, idx);
    de_backend_jw_key(jw, DE_STR("received"));
    de_backend_jw_i64(jw, received);
    de_backend_jw_key(jw, DE_STR("chunks"));
    de_backend_jw_i64(jw, chunks);
    de_backend_jw_object_end(jw);
}

/* DELETE saves/{slot}/uploads/{id}: abandons the session. */
static void h_upload_abort(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    upload u;
    de_str id;
    if (!start(user, req, resp, &rc, true) || !upload_of(&rc, req, resp, &u, &id))
        return;
    drop_upload(&rc, id);
    de_backend_respond_empty(resp, 204);
}

/* POST saves/{slot}/uploads/{id}/commit: the compare-and-set of the whole save. */
static void h_upload_commit(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    upload u;
    de_str id;
    if (!start(user, req, resp, &rc, true) || !upload_of(&rc, req, resp, &u, &id))
        return;
    de_backend_saves *s = rc.s;
    de_backend_db *db = s->db;
    i64 max_bytes = 0, max_slots = 0;
    if (limits_of(s, rc.tenant, &max_bytes, &max_slots) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    if (u.size > max_bytes) {
        drop_upload(&rc, id);
        fail_limit(resp, 413, "save_too_large", "the save is larger than the tenant allows",
                   max_bytes);
        return;
    }
    if (de_backend_db_begin(db) != DE_OK) {
        play_fail_db(db, resp, false);
        return;
    }
    i64 current = 0;
    bool found = false;
    de_result r = slot_version(&rc, &current, &found);
    if (r == DE_OK && current != u.base) {
        (void)de_backend_db_rollback(db);
        respond_conflict(&rc, resp, u.base);
        drop_upload(&rc, id); /* the client must read the new save and start again */
        return;
    }
    if (r == DE_OK && !found) {
        i64 count = 0;
        const arg a_acc[] = {AI(rc.caller)};
        r = tq(db, "SELECT COUNT(*) FROM save_slot WHERE tenant = ?1 AND account_id = ?2",
               rc.tenant, a_acc, 1, &count, NULL);
        if (r == DE_OK && count >= max_slots) {
            (void)de_backend_db_rollback(db);
            fail_limit(resp, 422, "too_many_slots", "the account has no free save slot",
                       max_slots);
            return;
        }
    }
    /* One pass over the parts, one at a time: the hash of the whole save, and a check that every
     * part is there and has its length. */
    de__sha256_ctx sha;
    de__sha256_init(&sha);
    const i64 chunks = chunk_count(u.size, u.chunk);
    i64 next = 0;
    if (r == DE_OK) {
        de_backend_stmt *st = NULL;
        const arg a_id[] = {AS(id)};
        r = tstmt(db,
                  "SELECT idx, data FROM save_upload_part WHERE tenant = ?1 AND id = ?2"
                  " ORDER BY idx",
                  rc.tenant, a_id, 1, &st);
        for (; r == DE_OK && next < chunks;) {
            bool row = false;
            r = de_backend_stmt_step(st, &row);
            if (r != DE_OK || !row || de_backend_stmt_column_i64(st, 0) != next)
                break;
            const de_str b = de_backend_stmt_column_blob(st, 1);
            if ((i64)b.len != part_bytes(&u, next))
                break;
            de__sha256_update(&sha, b.ptr, b.len);
            ++next;
        }
        de_backend_stmt_finalize(st);
    }
    if (r == DE_OK && next < chunks) {
        (void)de_backend_db_rollback(db);
        fail_num(resp, 409, "upload_incomplete", "a part is missing", "missing", next);
        return;
    }
    u8 h[32];
    char hex[65];
    de__sha256_final(&sha, h);
    play_hex32(h, hex);
    const i64 now = now_s(s);
    i64 rowid = 0;
    if (r == DE_OK) {
        const arg args[] = {AI(rc.caller),   AS(rc.slot), AS(de_str_from_cstr(u.schema)),
                            AI(current + 1), AI(u.size),  AC(hex),
                            AI(now),         AI(u.chunk)};
        r = tq(db,
               "INSERT INTO save_slot(tenant, account_id, slot, schema, version, size, hash,"
               " data, updated_at, chunk_bytes) VALUES(?1,?2,?3,?4,?5,?6,?7,x'',?8,?9)"
               " ON CONFLICT(tenant, account_id, slot) DO UPDATE SET schema = excluded.schema,"
               " version = excluded.version, size = excluded.size, hash = excluded.hash,"
               " data = x'', updated_at = excluded.updated_at,"
               " chunk_bytes = excluded.chunk_bytes",
               rc.tenant, args, 8, NULL, NULL);
    }
    if (r == DE_OK) {
        const arg a_key[] = {AI(rc.caller), AS(rc.slot)};
        r = tq(db,
               "SELECT rowid FROM save_slot WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3",
               rc.tenant, a_key, 2, &rowid, NULL);
    }
    if (r == DE_OK) {
        const arg a_row[] = {AI(rowid)};
        r = tq(db, "DELETE FROM save_chunk WHERE tenant = ?1 AND slot_rowid = ?2", rc.tenant,
               a_row, 1, NULL, NULL);
    }
    if (r == DE_OK) {
        const arg a_mv[] = {AS(id), AI(rowid)};
        r = tq(db,
               "INSERT INTO save_chunk(tenant, slot_rowid, idx, data) SELECT tenant, ?3, idx,"
               " data FROM save_upload_part WHERE tenant = ?1 AND id = ?2",
               rc.tenant, a_mv, 2, NULL, NULL);
    }
    if (r == DE_OK) {
        const arg a_id[] = {AS(id)};
        r = tq(db, "DELETE FROM save_upload_part WHERE tenant = ?1 AND id = ?2", rc.tenant, a_id,
               1, NULL, NULL);
        if (r == DE_OK)
            r = tq(db, "DELETE FROM save_upload WHERE tenant = ?1 AND id = ?2", rc.tenant, a_id,
                   1, NULL, NULL);
    }
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    respond_saved(resp, 200, rc.slot, de_str_from_cstr(u.schema), current + 1, u.size, hex, now,
                  u.chunk);
}

/* GET saves/{slot}/chunks/{idx}[?version=n]: one part of the saved bytes. With ?version, a save
 * that changed since is 409 version_conflict, so a client never joins parts of two saves. Works
 * for a chunked save and for a single-body one (cut into parts of the server's chunk size). */
static void h_chunk_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc, true))
        return;
    de_backend_saves *s = rc.s;
    i64 idx = -1, want = 0;
    if (!play_parse_i64(de_backend_request_param(req, "idx"), &idx) || idx < 0) {
        play_fail(resp, 400, "invalid_chunk", "part index must be an integer >= 0");
        return;
    }
    const de_str vq = de_backend_request_query(req, "version");
    if (vq.len && !play_parse_id(vq, &want)) {
        play_fail(resp, 422, "invalid_version", "?version= must be a save version");
        return;
    }
    de_backend_stmt *st = NULL;
    bool row = false;
    const arg a[] = {AI(rc.caller), AS(rc.slot)};
    if (tstmt(s->db,
              "SELECT rowid, version, size, hash, chunk_bytes, data FROM save_slot"
              " WHERE tenant = ?1 AND account_id = ?2 AND slot = ?3",
              rc.tenant, a, 2, &st) != DE_OK ||
        de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        play_fail_db(s->db, resp, false);
        return;
    }
    if (!row) {
        de_backend_stmt_finalize(st);
        play_fail(resp, 404, "save_not_found", "no such save slot");
        return;
    }
    const i64 rowid = de_backend_stmt_column_i64(st, 0);
    const i64 version = de_backend_stmt_column_i64(st, 1);
    const i64 size = de_backend_stmt_column_i64(st, 2);
    const i64 stored = de_backend_stmt_column_i64(st, 4);
    const i64 chunk = stored > 0 ? stored : (i64)s->chunk_bytes;
    const i64 chunks = chunk_count(size, chunk);
    if (want && want != version) {
        de_backend_stmt_finalize(st);
        respond_conflict(&rc, resp, want);
        return;
    }
    if (idx >= chunks) {
        de_backend_stmt_finalize(st);
        fail_num(resp, 400, "invalid_chunk", "part index out of range", "chunks", chunks);
        return;
    }
    de_str raw = {NULL, 0};
    de_backend_stmt *cs = NULL;
    if (stored > 0) {
        const arg ac[] = {AI(rowid), AI(idx)};
        bool crow = false;
        if (tstmt(s->db,
                  "SELECT data FROM save_chunk WHERE tenant = ?1 AND slot_rowid = ?2 AND idx = ?3",
                  rc.tenant, ac, 2, &cs) != DE_OK ||
            de_backend_stmt_step(cs, &crow) != DE_OK || !crow) {
            de_backend_stmt_finalize(cs);
            de_backend_stmt_finalize(st);
            play_fail_db(s->db, resp, false);
            return;
        }
        raw = de_backend_stmt_column_blob(cs, 0);
    } else {
        const de_str all = de_backend_stmt_column_blob(st, 5);
        const size_t off = (size_t)(idx * chunk);
        size_t n = off < all.len ? all.len - off : 0;
        if (n > (size_t)chunk)
            n = (size_t)chunk;
        raw = (de_str){all.ptr + off, n};
    }
    const size_t cap = de__b64url_encoded_len(raw.len) + 1;
    char *buf = (char *)DE_ALLOC(s->alloc, cap, 1, s->tag);
    if (!buf) {
        de_backend_stmt_finalize(cs);
        de_backend_stmt_finalize(st);
        play_fail(resp, 500, "internal_error", "out of memory");
        return;
    }
    const size_t enc_len = de__b64url_encode(raw.ptr, raw.len, buf);
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, version);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, size);
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
    de_backend_jw_key(jw, DE_STR("chunk_bytes"));
    de_backend_jw_i64(jw, chunk);
    de_backend_jw_key(jw, DE_STR("chunks"));
    de_backend_jw_i64(jw, chunks);
    de_backend_jw_key(jw, DE_STR("index"));
    de_backend_jw_i64(jw, idx);
    de_backend_jw_key(jw, DE_STR("data"));
    de_backend_jw_string(jw, (de_str){buf, enc_len});
    de_backend_jw_object_end(jw);
    DE_FREE(s->alloc, buf, cap);
    de_backend_stmt_finalize(cs);
    de_backend_stmt_finalize(st);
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
    s->chunk_bytes = desc->limits.chunk_bytes ? desc->limits.chunk_bytes
                                              : DE_BACKEND_SAVE_CHUNK_DEFAULT;
    s->upload_ttl_s = desc->limits.upload_ttl_s ? (i64)desc->limits.upload_ttl_s
                                                : (i64)DE_BACKEND_SAVE_UPLOAD_TTL_S;
    if (s->chunk_bytes < DE_BACKEND_SAVE_CHUNK_MIN || s->chunk_bytes > DE_BACKEND_SAVE_CHUNK_MAX) {
        DE_FREE(alloc, s, sizeof *s);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_saves_create: chunk_bytes out of range");
    }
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
    const u32 part_body = (u32)de__b64url_encoded_len(s->chunk_bytes) + 1024u;
    const play_route routes[] = {
        {DE_BACKEND_GET, "saves", h_list, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_GET, "saves/{slot}", h_get, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_PUT, "saves/{slot}", h_put, put_body, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_DELETE, "saves/{slot}", h_delete, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_GET, "saves/{slot}/chunks/{idx}", h_chunk_get, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_POST, "saves/{slot}/uploads", h_upload_begin, 0, DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_GET, "saves/{slot}/uploads/{id}", h_upload_status, 0,
         DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_DELETE, "saves/{slot}/uploads/{id}", h_upload_abort, 0,
         DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_PUT, "saves/{slot}/uploads/{id}/parts/{idx}", h_upload_part, part_body,
         DE_BACKEND_CLASS_SAVES},
        {DE_BACKEND_POST, "saves/{slot}/uploads/{id}/commit", h_upload_commit, 0,
         DE_BACKEND_CLASS_SAVES},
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
