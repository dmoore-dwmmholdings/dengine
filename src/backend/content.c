/* content.c: de_backend content versions, publishing, ratings, reports and moderation (DENG-951,
 * Disegno DBE-R5, DBE-R6, DBE-R8, DBE-R9).
 *
 * Items belong to one tenant; every statement goes through de_backend_tenant_prepare() with the
 * tenant at ?1, so an id from another tenant is simply not found (DBE-R10). Versions are rows
 * whose bytes are written once and never updated (DBE-R5.AC1); only collect() may set them to
 * NULL, and never for a kept version (latest, listed, pinned, queued or taken down; DBE-R5.AC2).
 *
 * The listing state lives on the item: draft until the first publish, then private, link_shared,
 * pending_review, public or taken_down. Other players see the listed version only. Moderator
 * routes need the moderator role in the request's tenant (admin holds every role, DBE-R9.AC2) and
 * write a moderation_audit row with actor, target, reason and time (DBE-R9.AC3). Tenant bans go
 * through the auth module's ban check, so they close one tenant only (DBE-R9.AC4). */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define TYPES_MAX        32u
#define TYPE_ID_MAX      32u
#define TENANT_ID_MAX    32u
#define REASONS_MAX      16u
#define REASON_LEN       200u
#define TITLE_MAX        120u
#define DESCRIPTION_MAX  4000u
#define TAGS_MAX         16u
#define TAG_MAX          32u
#define CHANGELOG_MAX    2000u
#define REVIEW_MAX       2000u
#define NOTE_MAX         1000u
#define MOD_REASON_MAX   500u
#define HOLDER_MAX       64u
#define LIST_DEFAULT     50
#define LIST_MAX         100
#define SHARE_BYTES      16u
#define DEFAULT_VERSION  1048576u
#define SMALL_BODY       16384u
#define STATE_BITS                                                                                 \
    ((1u << DE_BACKEND_LISTING_PRIVATE) | (1u << DE_BACKEND_LISTING_LINK_SHARED) |                \
     (1u << DE_BACKEND_LISTING_PUBLIC))

typedef enum rating_mode { RATE_ANY = 0, RATE_HOOK, RATE_OFF } rating_mode;

typedef struct ctype {
    char id[TYPE_ID_MAX + 1];
    char tenant[TENANT_ID_MAX + 1]; /* "" = every tenant */
    de_backend_content_type_desc d;
} ctype;

typedef struct policy {
    u32 allowed;
    u32 review;
    u32 max_bytes;
    rating_mode rating;
} policy;

struct de_backend_content {
    const de_allocator *alloc;
    u32 tag;
    de_backend_server *srv;
    de_backend_db *db;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_clock_fn clock;
    void *clock_user;
    ctype types[TYPES_MAX];
    u32 type_count;
};

struct de_backend_hook_reasons {
    u32 count;
    char text[REASONS_MAX][REASON_LEN + 1];
};

static const de_backend_migration k_content_migrations[] = {
    {1, "CREATE TABLE content_item(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " type TEXT NOT NULL, owner INTEGER NOT NULL, title TEXT NOT NULL,"
        " description TEXT NOT NULL, tags TEXT NOT NULL, state INTEGER NOT NULL,"
        " prev_state INTEGER NOT NULL DEFAULT 0, latest INTEGER NOT NULL DEFAULT 0,"
        " listed_version INTEGER NOT NULL DEFAULT 0, share_code TEXT NOT NULL,"
        " created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL) STRICT;"
        "CREATE INDEX content_item_list ON content_item(tenant, state, type, id);"
        "CREATE INDEX content_item_owner ON content_item(tenant, owner, id);"
        "CREATE TABLE content_version(tenant TEXT NOT NULL, item_id INTEGER NOT NULL,"
        " version INTEGER NOT NULL, hash TEXT NOT NULL, size INTEGER NOT NULL,"
        " changelog TEXT NOT NULL, data BLOB, published INTEGER NOT NULL DEFAULT 0,"
        " created_at INTEGER NOT NULL, collected_at INTEGER,"
        " PRIMARY KEY(item_id, version)) STRICT;"
        "CREATE TABLE content_pin(tenant TEXT NOT NULL, item_id INTEGER NOT NULL,"
        " version INTEGER NOT NULL, holder TEXT NOT NULL, at INTEGER NOT NULL,"
        " PRIMARY KEY(item_id, version, holder)) STRICT;"
        "CREATE TABLE content_rating(tenant TEXT NOT NULL, item_id INTEGER NOT NULL,"
        " account_id INTEGER NOT NULL, stars INTEGER NOT NULL, review TEXT NOT NULL,"
        " at INTEGER NOT NULL, PRIMARY KEY(item_id, account_id)) STRICT;"
        "CREATE TABLE moderation_queue(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " kind TEXT NOT NULL, item_id INTEGER NOT NULL, version INTEGER NOT NULL,"
        " target_state INTEGER NOT NULL DEFAULT 0, reporter INTEGER, reason TEXT NOT NULL,"
        " note TEXT NOT NULL, status TEXT NOT NULL DEFAULT 'open', resolution TEXT,"
        " resolved_by INTEGER, resolved_at INTEGER, created_at INTEGER NOT NULL) STRICT;"
        "CREATE INDEX moderation_queue_open ON moderation_queue(tenant, status, id);"
        "CREATE TABLE tenant_ban(tenant TEXT NOT NULL, account_id INTEGER NOT NULL,"
        " reason TEXT NOT NULL, banned_by INTEGER NOT NULL, at INTEGER NOT NULL,"
        " PRIMARY KEY(tenant, account_id)) STRICT;"
        "CREATE TABLE moderation_audit(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " at INTEGER NOT NULL, actor INTEGER NOT NULL, action TEXT NOT NULL,"
        " target_kind TEXT NOT NULL, target INTEGER NOT NULL, reason TEXT NOT NULL) STRICT;"
        "CREATE TABLE content_notice(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " account_id INTEGER NOT NULL, item_id INTEGER NOT NULL, kind TEXT NOT NULL,"
        " reason TEXT NOT NULL, at INTEGER NOT NULL) STRICT;"
        "CREATE TABLE content_type_config(tenant TEXT NOT NULL, type TEXT NOT NULL,"
        " states INTEGER, review INTEGER, max_bytes INTEGER, rating INTEGER,"
        " PRIMARY KEY(tenant, type)) STRICT;"},
};

static const char *const k_listing_names[] = {"draft",          "private", "link_shared",
                                              "pending_review", "public",  "taken_down"};

const char *de_backend_listing_name(de_backend_listing state) {
    return (u32)state < (u32)DE_BACKEND_LISTING_COUNT_ ? k_listing_names[state] : "";
}

static bool listing_from(de_str s, de_backend_listing *out) {
    for (u32 i = 0; i < (u32)DE_BACKEND_LISTING_COUNT_; ++i) {
        if (de_str_eq(s, de_str_from_cstr(k_listing_names[i]))) {
            *out = (de_backend_listing)i;
            return true;
        }
    }
    return false;
}

void de_backend_hook_reason(de_backend_hook_reasons *reasons, const char *reason) {
    if (!reasons || !reason || reasons->count >= REASONS_MAX)
        return;
    char *dst = reasons->text[reasons->count++];
    size_t n = 0;
    for (const char *p = reason; *p && n < REASON_LEN; ++p)
        dst[n++] = ((unsigned char)*p < 0x20 || *p == 0x7f) ? ' ' : *p;
    /* Do not end inside a UTF-8 sequence. */
    while (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0x80)
        --n;
    if (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0xC0)
        --n;
    dst[n] = '\0';
}

/* ---------- Small helpers ---------- */

static i64 now_s(const de_backend_content *c) {
    return c->clock ? c->clock(c->clock_user) : (i64)time(NULL);
}

static void fail(de_backend_response *resp, u16 status, const char *code, const char *msg) {
    de_backend_respond_error(resp, status, code, msg, (de_str){NULL, 0});
}

static void fail_db(de_backend_content *c, de_backend_response *resp, bool in_tx) {
    if (in_tx)
        (void)de_backend_db_rollback(c->db);
    de_error_clear();
    fail(resp, 500, "internal_error", "storage error");
}

static bool to_cstr(de_str s, char *out, size_t cap) {
    if (s.len + 1 > cap)
        return false;
    if (s.len)
        memcpy(out, s.ptr, s.len);
    out[s.len] = '\0';
    return true;
}

/* A decimal id of 1..18 digits. */
static bool parse_id(de_str s, i64 *out) {
    if (s.len < 1 || s.len > 18)
        return false;
    i64 v = 0;
    for (size_t i = 0; i < s.len; ++i) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9')
            return false;
        v = v * 10 + (s.ptr[i] - '0');
    }
    if (v <= 0)
        return false;
    *out = v;
    return true;
}

static bool valid_type_id(de_str s) {
    if (s.len < 1 || s.len > TYPE_ID_MAX || !(s.ptr[0] >= 'a' && s.ptr[0] <= 'z'))
        return false;
    for (size_t i = 1; i < s.len; ++i) {
        const char ch = s.ptr[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
              ch == '-'))
            return false;
    }
    return true;
}

/* A word of [a-z0-9_-], starting with a letter or digit (tags and report reason codes). */
static bool valid_word(de_str s, size_t max) {
    if (s.len < 1 || s.len > max)
        return false;
    for (size_t i = 0; i < s.len; ++i) {
        const char ch = s.ptr[i];
        const bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
        if (!alnum && (i == 0 || (ch != '_' && ch != '-')))
            return false;
    }
    return true;
}

/* At most `max` bytes, no control characters (newlines and tabs when `multiline`). The JSON
 * parser has already checked the UTF-8. */
static bool text_ok(de_str s, size_t max, bool multiline) {
    if (s.len > max)
        return false;
    for (size_t i = 0; i < s.len; ++i) {
        const unsigned char ch = (unsigned char)s.ptr[i];
        if (ch == 0x7f || (ch < 0x20 && !(multiline && (ch == '\n' || ch == '\t'))))
            return false;
    }
    return true;
}

static i64 actor_of(const de_backend_request *req) {
    de_backend_principal p;
    return de_backend_auth_principal(req, &p) ? p.account_id : 0;
}

static i64 list_limit(de_backend_request *req) {
    i64 n = 0;
    if (!parse_id(de_backend_request_query(req, "limit"), &n))
        return LIST_DEFAULT;
    return n > LIST_MAX ? LIST_MAX : n;
}

static i64 list_before(de_backend_request *req) {
    i64 n = 0;
    return parse_id(de_backend_request_query(req, "before"), &n) ? n : INT64_MAX;
}

/* The string member `key`: false when present and not a string. */
static bool get_str(const de_backend_json *obj, const char *key, de_str *out, bool *present) {
    const de_backend_json *v = de_backend_json_get(obj, key);
    *present = v != NULL;
    *out = (de_str){NULL, 0};
    if (!v)
        return true;
    if (de_backend_json_type_of(v) != DE_BACKEND_JSON_STRING)
        return false;
    *out = de_backend_json_string(v);
    return true;
}

static bool is_object(const de_backend_json *v) {
    return v && de_backend_json_type_of(v) == DE_BACKEND_JSON_OBJECT;
}

/* ---------- Tenant-scoped query runner (literal SQL only; see check_backend_sql) ---------- */

typedef enum arg_type { A_I64, A_TEXT, A_BLOB, A_NULL } arg_type;

typedef struct arg {
    arg_type t;
    i64 i;
    de_str s;
} arg;

#define AI(v)    ((arg){A_I64, (i64)(v), {NULL, 0}})
#define AS(v)    ((arg){A_TEXT, 0, (v)})
#define AC(v)    ((arg){A_TEXT, 0, de_str_from_cstr(v)})
#define AB(p, n) ((arg){A_BLOB, 0, (de_str){(const char *)(p), (n)}})
#define ANULL    ((arg){A_NULL, 0, {NULL, 0}})

/* Binds `args` from ?`first`. */
static de_result bind_args(de_backend_stmt *st, u32 first, const arg *args, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        de_result r = DE_OK;
        switch (args[i].t) {
        case A_I64: r = de_backend_stmt_bind_i64(st, first + i, args[i].i); break;
        case A_TEXT: r = de_backend_stmt_bind_text(st, first + i, args[i].s); break;
        case A_BLOB:
            r = de_backend_stmt_bind_blob(st, first + i, args[i].s.ptr, args[i].s.len);
            break;
        case A_NULL: r = de_backend_stmt_bind_null(st, first + i); break;
        }
        if (r != DE_OK)
            return r;
    }
    return DE_OK;
}

/* Prepares `sql` for `tenant` (?1) with `args` at ?2... */
static de_result tstmt(de_backend_db *db, const char *sql, de_str tenant, const arg *args, u32 n,
                       de_backend_stmt **out) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(db, sql, tenant, &st));
    const de_result r = bind_args(st, 2, args, n);
    if (r != DE_OK) {
        de_backend_stmt_finalize(st);
        return r;
    }
    *out = st;
    return DE_OK;
}

/* Runs a tenant statement; `*out` gets column 0 of the first row (INT64_MIN for NULL). */
static de_result tq(de_backend_db *db, const char *sql, de_str tenant, const arg *args, u32 n,
                    i64 *out, bool *found) {
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(db, sql, tenant, args, n, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row && out)
        *out = de_backend_stmt_column_is_null(st, 0) ? INT64_MIN
                                                     : de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    if (found)
        *found = row;
    return r;
}

/* A deployment-wide statement (garbage collection only). */
static de_result q(de_backend_db *db, const char *sql, const arg *args, u32 n) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, sql, &st));
    de_result r = bind_args(st, 1, args, n);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    return r;
}

static de_result mod_audit(de_backend_content *c, de_str tenant, i64 actor, const char *action,
                           const char *target_kind, i64 target, de_str reason) {
    const arg args[] = {AI(now_s(c)), AI(actor), AC(action), AC(target_kind), AI(target),
                        AS(reason)};
    return tq(c->db,
              "INSERT INTO moderation_audit(tenant, at, actor, action, target_kind, target, reason)"
              " VALUES(?1,?2,?3,?4,?5,?6,?7)",
              tenant, args, 6, NULL, NULL);
}

static de_result notice(de_backend_content *c, de_str tenant, i64 account, i64 item,
                        const char *kind, de_str reason) {
    const arg args[] = {AI(account), AI(item), AC(kind), AS(reason), AI(now_s(c))};
    return tq(c->db,
              "INSERT INTO content_notice(tenant, account_id, item_id, kind, reason, at)"
              " VALUES(?1,?2,?3,?4,?5,?6)",
              tenant, args, 5, NULL, NULL);
}

/* ---------- Types and policy ---------- */

static const ctype *find_type(const de_backend_content *c, de_str tenant, de_str id) {
    const ctype *any = NULL;
    for (u32 i = 0; i < c->type_count; ++i) {
        const ctype *t = &c->types[i];
        if (!de_str_eq(id, de_str_from_cstr(t->id)))
            continue;
        if (!t->tenant[0])
            any = t;
        else if (de_str_eq(tenant, de_str_from_cstr(t->tenant)))
            return t;
    }
    return any;
}

static de_result policy_of(de_backend_content *c, de_str tenant, const ctype *t, policy *p) {
    p->allowed = t->d.allowed_states ? t->d.allowed_states : STATE_BITS;
    p->review = t->d.review_states;
    p->max_bytes = t->d.max_version_bytes ? t->d.max_version_bytes : DEFAULT_VERSION;
    p->rating = t->d.rating_hook ? RATE_HOOK : RATE_ANY;
    de_backend_stmt *st = NULL;
    const arg args[] = {AC(t->id)};
    DE_TRY(tstmt(c->db,
                 "SELECT states, review, max_bytes, rating FROM content_type_config"
                 " WHERE tenant = ?1 AND type = ?2",
                 tenant, args, 1, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        if (!de_backend_stmt_column_is_null(st, 0))
            p->allowed = (u32)de_backend_stmt_column_i64(st, 0);
        if (!de_backend_stmt_column_is_null(st, 1))
            p->review = (u32)de_backend_stmt_column_i64(st, 1);
        if (!de_backend_stmt_column_is_null(st, 2))
            p->max_bytes = (u32)de_backend_stmt_column_i64(st, 2);
        if (!de_backend_stmt_column_is_null(st, 3))
            p->rating = (rating_mode)de_backend_stmt_column_i64(st, 3);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Tenant config section "content" ---------- */

static bool state_list(const de_backend_json *v, u32 *mask) {
    if (!v || de_backend_json_type_of(v) != DE_BACKEND_JSON_ARRAY)
        return false;
    *mask = 0;
    for (u32 i = 0; i < de_backend_json_count(v); ++i) {
        const de_backend_json *e = de_backend_json_at(v, i);
        de_backend_listing s;
        if (de_backend_json_type_of(e) != DE_BACKEND_JSON_STRING ||
            !listing_from(de_backend_json_string(e), &s) || !(STATE_BITS & (1u << s)))
            return false;
        *mask |= 1u << s;
    }
    return true;
}

static bool rating_from(const de_backend_json *v, rating_mode *out) {
    if (!v || de_backend_json_type_of(v) != DE_BACKEND_JSON_STRING)
        return false;
    const de_str s = de_backend_json_string(v);
    if (de_str_eq(s, DE_STR("any")))
        *out = RATE_ANY;
    else if (de_str_eq(s, DE_STR("hook")))
        *out = RATE_HOOK;
    else if (de_str_eq(s, DE_STR("off")))
        *out = RATE_OFF;
    else
        return false;
    return true;
}

static void cfg_error(de_backend_config_errors *errs, de_str type, const char *field,
                      const char *msg) {
    char path[96];
    if (type.len)
        snprintf(path, sizeof path, "content.types.%.*s%s%s", (int)type.len, type.ptr,
                 field ? "." : "", field ? field : "");
    else
        snprintf(path, sizeof path, "content%s%s", field ? "." : "", field ? field : "");
    de_backend_config_error(errs, path, msg);
}

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    const de_backend_content *c = user;
    if (!value)
        return;
    const de_str none = {NULL, 0};
    if (!is_object(value)) {
        cfg_error(errs, none, NULL, "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        if (!de_str_eq(de_backend_json_key_at(value, i), DE_STR("types")))
            cfg_error(errs, none, NULL, "unknown key (only \"types\")");
    }
    const de_backend_json *types = de_backend_json_get(value, "types");
    if (!types)
        return;
    if (!is_object(types)) {
        cfg_error(errs, none, "types", "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(types); ++i) {
        const de_str id = de_backend_json_key_at(types, i);
        const de_backend_json *tv = de_backend_json_at(types, i);
        const ctype *t = find_type(c, de_str_from_cstr(tenant), id);
        if (!t) {
            cfg_error(errs, id, NULL, "no such content type is registered for this tenant");
            continue;
        }
        if (!is_object(tv)) {
            cfg_error(errs, id, NULL, "must be an object");
            continue;
        }
        for (u32 k = 0; k < de_backend_json_count(tv); ++k) {
            const de_str key = de_backend_json_key_at(tv, k);
            const de_backend_json *v = de_backend_json_at(tv, k);
            u32 mask = 0;
            rating_mode rm;
            i64 n = 0;
            if (de_str_eq(key, DE_STR("states"))) {
                if (!state_list(v, &mask))
                    cfg_error(errs, id, "states",
                              "must list \"private\", \"link_shared\" or \"public\"");
            } else if (de_str_eq(key, DE_STR("review"))) {
                if (!state_list(v, &mask))
                    cfg_error(errs, id, "review", "must list \"link_shared\" or \"public\"");
            } else if (de_str_eq(key, DE_STR("max_version_bytes"))) {
                if (!de_backend_json_i64(v, &n) || n < 1 || n > DE_BACKEND_CONTENT_VERSION_MAX)
                    cfg_error(errs, id, "max_version_bytes", "must be 1..4194304");
            } else if (de_str_eq(key, DE_STR("rating"))) {
                if (!rating_from(v, &rm))
                    cfg_error(errs, id, "rating", "must be \"any\", \"hook\" or \"off\"");
                else if (rm == RATE_HOOK && !t->d.rate_eligible)
                    cfg_error(errs, id, "rating", "the content type has no eligibility hook");
            } else {
                cfg_error(errs, id, NULL, "unknown key");
            }
        }
    }
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_content *c = user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(c->db, "DELETE FROM content_type_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    const de_backend_json *types = value ? de_backend_json_get(value, "types") : NULL;
    for (u32 i = 0; types && i < de_backend_json_count(types); ++i) {
        const de_backend_json *tv = de_backend_json_at(types, i);
        u32 states = 0, review = 0;
        i64 max = 0;
        rating_mode rm = RATE_ANY;
        const bool has_states = state_list(de_backend_json_get(tv, "states"), &states);
        const bool has_review = state_list(de_backend_json_get(tv, "review"), &review);
        const de_backend_json *mv = de_backend_json_get(tv, "max_version_bytes");
        const bool has_max = de_backend_json_i64(mv, &max);
        const bool has_rating = rating_from(de_backend_json_get(tv, "rating"), &rm);
        const arg args[] = {AS(de_backend_json_key_at(types, i)),
                            has_states ? AI(states) : ANULL, has_review ? AI(review) : ANULL,
                            has_max ? AI(max) : ANULL, has_rating ? AI(rm) : ANULL};
        DE_TRY(tq(c->db,
                  "INSERT INTO content_type_config(tenant, type, states, review, max_bytes, rating)"
                  " VALUES(?1,?2,?3,?4,?5,?6)",
                  t, args, 5, NULL, NULL));
    }
    return DE_OK;
}

static void section_remove(const char *tenant, void *user) {
    de_backend_content *c = user;
    if (tq(c->db, "DELETE FROM content_type_config WHERE tenant = ?1", de_str_from_cstr(tenant),
           NULL, 0, NULL, NULL) != DE_OK)
        de_error_clear();
}

/* ---------- Tenant data: export and purge (DBE-R41) ---------- */

typedef struct table_dump {
    const char *key;
    const char *sql;
    const char *cols; /* comma-separated names */
    const char *types; /* one per column: i integer, t text, b blob (base64url), f real */
} table_dump;

static de_result dump_table(de_backend_content *c, de_backend_db *db, de_str tenant,
                            de_backend_jw *jw, const table_dump *t) {
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(db, t->sql, tenant, NULL, 0, &st));
    de_backend_jw_key(jw, de_str_from_cstr(t->key));
    de_backend_jw_array_begin(jw);
    de_result r = DE_OK;
    for (;;) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        const char *name = t->cols;
        for (u32 col = 0; t->types[col]; ++col) {
            const char *end = strchr(name, ',');
            const size_t n = end ? (size_t)(end - name) : strlen(name);
            de_backend_jw_key(jw, (de_str){name, n});
            name = end ? end + 1 : name + n;
            if (de_backend_stmt_column_is_null(st, col)) {
                de_backend_jw_null(jw);
                continue;
            }
            switch (t->types[col]) {
            case 'i': de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, col)); break;
            case 'f': de_backend_jw_f64(jw, de_backend_stmt_column_f64(st, col)); break;
            case 't': de_backend_jw_string(jw, de_backend_stmt_column_text(st, col)); break;
            default: {
                const de_str b = de_backend_stmt_column_blob(st, col);
                const size_t cap = de__b64url_encoded_len(b.len) + 1;
                char *buf = (char *)DE_ALLOC(c->alloc, cap, 1, c->tag);
                if (!buf) {
                    r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "content export: no memory");
                    break;
                }
                const size_t len = de__b64url_encode(b.ptr, b.len, buf);
                de_backend_jw_string(jw, (de_str){buf, len});
                DE_FREE(c->alloc, buf, cap);
                break;
            }
            }
        }
        de_backend_jw_object_end(jw);
        if (r != DE_OK)
            break;
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_content *c = user;
    static const table_dump tables[] = {
        {"items",
         "SELECT id, type, owner, title, description, tags, state, prev_state, latest,"
         " listed_version, created_at, updated_at FROM content_item WHERE tenant = ?1 ORDER BY id",
         "id,type,owner,title,description,tags,state,prev_state,latest,listed_version,created_at,"
         "updated_at",
         "ititttiiiiii"},
        {"versions",
         "SELECT item_id, version, hash, size, changelog, published, created_at, collected_at,"
         " data FROM content_version WHERE tenant = ?1 ORDER BY item_id, version",
         "item_id,version,hash,size,changelog,published,created_at,collected_at,data",
         "iititiiib"},
        {"ratings",
         "SELECT item_id, account_id, stars, review, at FROM content_rating WHERE tenant = ?1"
         " ORDER BY item_id, account_id",
         "item_id,account_id,stars,review,at", "iiiti"},
        {"moderation_queue",
         "SELECT id, kind, item_id, version, target_state, reporter, reason, note, status,"
         " resolution, resolved_by, resolved_at, created_at FROM moderation_queue"
         " WHERE tenant = ?1 ORDER BY id",
         "id,kind,item_id,version,target_state,reporter,reason,note,status,resolution,"
         "resolved_by,resolved_at,created_at",
         "itiiiittttiii"},
        {"bans",
         "SELECT account_id, reason, banned_by, at FROM tenant_ban WHERE tenant = ?1"
         " ORDER BY account_id",
         "account_id,reason,banned_by,at", "itii"},
        {"moderation_audit",
         "SELECT id, at, actor, action, target_kind, target, reason FROM moderation_audit"
         " WHERE tenant = ?1 ORDER BY id",
         "id,at,actor,action,target_kind,target,reason", "iiittit"},
        {"notices",
         "SELECT id, account_id, item_id, kind, reason, at FROM content_notice WHERE tenant = ?1"
         " ORDER BY id",
         "id,account_id,item_id,kind,reason,at", "iiitti"},
        {"pins",
         "SELECT item_id, version, holder, at FROM content_pin WHERE tenant = ?1"
         " ORDER BY item_id, version, holder",
         "item_id,version,holder,at", "iiti"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(dump_table(c, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM content_pin WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_rating WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM moderation_queue WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM tenant_ban WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM moderation_audit WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_notice WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_version WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_item WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM content_type_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* ---------- Bans ---------- */

static de_result ban_check(i64 account_id, de_str tenant, bool *banned, void *user) {
    de_backend_content *c = user;
    const arg args[] = {AI(account_id)};
    return tq(c->db, "SELECT 1 FROM tenant_ban WHERE tenant = ?1 AND account_id = ?2", tenant,
              args, 1, NULL, banned);
}

de_result de_backend_content_is_banned(de_backend_content *c, const char *tenant, i64 account_id,
                                       bool *out) {
    if (!c || !tenant || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_is_banned: NULL argument");
    return ban_check(account_id, de_str_from_cstr(tenant), out, c);
}

/* ---------- Hooks ---------- */

typedef struct hook_run {
    de_backend_hook_result result;
    de_backend_hook_reasons reasons;
} hook_run;

static void run_hook(de_backend_content_hook_fn fn, const de_backend_content_ctx *ctx, void *user,
                     hook_run *out) {
    out->reasons.count = 0;
    out->result = fn ? fn(ctx, &out->reasons, user) : DE_BACKEND_HOOK_ALLOW;
    if ((u32)out->result > (u32)DE_BACKEND_HOOK_ERROR)
        out->result = DE_BACKEND_HOOK_ERROR;
}

/* Answers a refused hook: 503 for an error, else `status` `code` with {"reasons":[...]}. */
static void fail_hook(de_backend_content *c, de_backend_response *resp, const hook_run *h,
                      u16 status, const char *code, const char *msg) {
    if (h->result == DE_BACKEND_HOOK_ERROR) {
        fail(resp, 503, "hook_failed", "the game's content hook failed");
        return;
    }
    de_backend_jw *jw = NULL;
    de_str text = {NULL, 0};
    if (de_backend_jw_create(c->alloc, &jw) == DE_OK) {
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("reasons"));
        de_backend_jw_array_begin(jw);
        for (u32 i = 0; i < h->reasons.count; ++i)
            de_backend_jw_cstr(jw, h->reasons.text[i]);
        de_backend_jw_array_end(jw);
        de_backend_jw_object_end(jw);
        if (de_backend_jw_text(jw, &text) != DE_OK)
            text = (de_str){NULL, 0};
    }
    de_backend_respond_error(resp, status, code, msg, text);
    de_backend_jw_destroy(jw);
    de_error_clear();
}

/* ---------- Items ---------- */

typedef struct reqctx {
    de_backend_content *c;
    de_str tenant;
    char tenant_c[TENANT_ID_MAX + 1];
    i64 caller;
} reqctx;

typedef struct item {
    i64 id, owner, latest, listed;
    de_backend_listing state, prev_state;
    char type[TYPE_ID_MAX + 1];
    char share[32];
} item;

static bool start(de_backend_content *c, de_backend_request *req, de_backend_response *resp,
                  reqctx *rc) {
    rc->c = c;
    rc->tenant = de_backend_request_tenant(req);
    rc->caller = actor_of(req);
    if (!rc->caller || !to_cstr(rc->tenant, rc->tenant_c, sizeof rc->tenant_c)) {
        fail(resp, 401, "unauthenticated", "sign in first");
        return false;
    }
    return true;
}

/* Loads the item named by the `param` route parameter. 0: found; 1: answered (404 or 500). */
static int load_item_id(reqctx *rc, de_backend_response *resp, i64 id, item *it) {
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id)};
    if (tstmt(rc->c->db,
              "SELECT id, owner, latest, listed_version, state, prev_state, type, share_code"
              " FROM content_item WHERE tenant = ?1 AND id = ?2",
              rc->tenant, args, 1, &st) != DE_OK) {
        fail_db(rc->c, resp, false);
        return 1;
    }
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        it->id = de_backend_stmt_column_i64(st, 0);
        it->owner = de_backend_stmt_column_i64(st, 1);
        it->latest = de_backend_stmt_column_i64(st, 2);
        it->listed = de_backend_stmt_column_i64(st, 3);
        it->state = (de_backend_listing)de_backend_stmt_column_i64(st, 4);
        it->prev_state = (de_backend_listing)de_backend_stmt_column_i64(st, 5);
        (void)to_cstr(de_backend_stmt_column_text(st, 6), it->type, sizeof it->type);
        (void)to_cstr(de_backend_stmt_column_text(st, 7), it->share, sizeof it->share);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        fail_db(rc->c, resp, false);
        return 1;
    }
    if (!row) {
        fail(resp, 404, "item_not_found", "no such item");
        return 1;
    }
    return 0;
}

static bool load_item(reqctx *rc, de_backend_request *req, de_backend_response *resp, item *it) {
    i64 id = 0;
    if (!parse_id(de_backend_request_param(req, "id"), &id)) {
        fail(resp, 404, "item_not_found", "no such item");
        return false;
    }
    return load_item_id(rc, resp, id, it) == 0;
}

static bool is_owner(const reqctx *rc, const item *it) {
    return it->owner == rc->caller;
}

/* Whether the caller may see the item: the owner always; others when it is public, or link
 * shared and the request carries its share code. A taken-down item answers 451 to others. */
static bool visible(reqctx *rc, de_backend_request *req, de_backend_response *resp,
                    const item *it) {
    if (is_owner(rc, it))
        return true;
    if (it->state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 451, "taken_down", "the item was taken down by a moderator");
        return false;
    }
    if (it->state == DE_BACKEND_LISTING_PUBLIC && it->listed > 0)
        return true;
    if (it->state == DE_BACKEND_LISTING_LINK_SHARED && it->listed > 0) {
        const de_str share = de_backend_request_query(req, "share");
        if (share.len && de_str_eq(share, de_str_from_cstr(it->share)))
            return true;
    }
    fail(resp, 404, "item_not_found", "no such item");
    return false;
}

#define ITEM_SELECT                                                                                \
    "SELECT i.id, i.type, i.owner, i.title, i.description, i.tags, i.state, i.latest,"           \
    " i.listed_version, i.share_code, i.created_at, i.updated_at,"                               \
    " coalesce((SELECT avg(r.stars) FROM content_rating r WHERE r.item_id = i.id), 0),"          \
    " (SELECT count(*) FROM content_rating r WHERE r.item_id = i.id) FROM content_item i"

static void write_tags(de_backend_jw *jw, de_str tags) {
    de_backend_jw_array_begin(jw);
    size_t start_at = 0;
    for (size_t i = 0; i <= tags.len; ++i) {
        if (i == tags.len || tags.ptr[i] == ',') {
            if (i > start_at)
                de_backend_jw_string(jw, (de_str){tags.ptr + start_at, i - start_at});
            start_at = i + 1;
        }
    }
    de_backend_jw_array_end(jw);
}

/* Writes the ITEM_SELECT row as an item. The owner also sees share_code and latest. */
static void write_item(de_backend_jw *jw, de_backend_stmt *st, i64 caller) {
    const bool owner = de_backend_stmt_column_i64(st, 2) == caller;
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    de_backend_jw_key(jw, DE_STR("type"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
    de_backend_jw_key(jw, DE_STR("owner"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
    de_backend_jw_key(jw, DE_STR("title"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
    de_backend_jw_key(jw, DE_STR("description"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 4));
    de_backend_jw_key(jw, DE_STR("tags"));
    write_tags(jw, de_backend_stmt_column_text(st, 5));
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, de_backend_listing_name(
                               (de_backend_listing)de_backend_stmt_column_i64(st, 6)));
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 8));
    if (owner) {
        de_backend_jw_key(jw, DE_STR("latest"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 7));
        de_backend_jw_key(jw, DE_STR("share_code"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 9));
    }
    de_backend_jw_key(jw, DE_STR("created_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 10));
    de_backend_jw_key(jw, DE_STR("updated_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 11));
    de_backend_jw_key(jw, DE_STR("rating"));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("average"));
    de_backend_jw_f64(jw, de_backend_stmt_column_f64(st, 12));
    de_backend_jw_key(jw, DE_STR("count"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 13));
    de_backend_jw_object_end(jw);
    de_backend_jw_object_end(jw);
}

/* Answers with one item (ITEM_SELECT ... WHERE i.tenant = ?1 AND i.id = ?2). */
static void respond_item(reqctx *rc, de_backend_response *resp, u16 status, i64 id) {
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id)};
    if (tstmt(rc->c->db, ITEM_SELECT " WHERE i.tenant = ?1 AND i.id = ?2", rc->tenant, args, 1,
              &st) != DE_OK) {
        fail_db(rc->c, resp, false);
        return;
    }
    bool row = false;
    if (de_backend_stmt_step(st, &row) != DE_OK || !row) {
        de_backend_stmt_finalize(st);
        fail_db(rc->c, resp, false);
        return;
    }
    write_item(de_backend_respond_writer(resp, status), st, rc->caller);
    de_backend_stmt_finalize(st);
}

/* Writes every row of `st` (ITEM_SELECT) as an array of items under {"items": [...]}. */
static void respond_items(reqctx *rc, de_backend_response *resp, de_backend_stmt *st) {
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("items"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc->c, resp, false);
            return;
        }
        if (!row)
            break;
        write_item(jw, st, rc->caller);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

/* Reads "title", "description" and "tags" (all optional when !create). Answers 400 on errors. */
typedef struct item_fields {
    bool has_title, has_description, has_tags;
    de_str title, description;
    char tags[TAGS_MAX * (TAG_MAX + 1)];
} item_fields;

static bool read_fields(const de_backend_json *body, bool create, de_backend_response *resp,
                        item_fields *f) {
    if (!get_str(body, "title", &f->title, &f->has_title) ||
        (f->has_title && (f->title.len < 1 || !text_ok(f->title, TITLE_MAX, false))) ||
        (create && !f->has_title)) {
        fail(resp, 400, "invalid_title", "title must be 1..120 bytes of text");
        return false;
    }
    if (!get_str(body, "description", &f->description, &f->has_description) ||
        !text_ok(f->description, DESCRIPTION_MAX, true)) {
        fail(resp, 400, "invalid_description", "description must be at most 4000 bytes of text");
        return false;
    }
    const de_backend_json *tags = de_backend_json_get(body, "tags");
    f->has_tags = tags != NULL;
    f->tags[0] = '\0';
    if (!tags)
        return true;
    if (de_backend_json_type_of(tags) != DE_BACKEND_JSON_ARRAY ||
        de_backend_json_count(tags) > TAGS_MAX) {
        fail(resp, 400, "invalid_tags", "tags must be an array of at most 16 words");
        return false;
    }
    size_t n = 0;
    for (u32 i = 0; i < de_backend_json_count(tags); ++i) {
        const de_backend_json *t = de_backend_json_at(tags, i);
        const de_str s = de_backend_json_string(t);
        if (de_backend_json_type_of(t) != DE_BACKEND_JSON_STRING || !valid_word(s, TAG_MAX)) {
            fail(resp, 400, "invalid_tags", "a tag is 1..32 of [a-z0-9_-]");
            return false;
        }
        if (n)
            f->tags[n++] = ',';
        memcpy(f->tags + n, s.ptr, s.len);
        n += s.len;
        f->tags[n] = '\0';
    }
    return true;
}

static void h_create(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    de_str type;
    bool has_type = false;
    if (!is_object(body) || !get_str(body, "type", &type, &has_type) || !has_type ||
        !valid_type_id(type)) {
        fail(resp, 400, "invalid_type", "type must name a content type");
        return;
    }
    if (!find_type(rc.c, rc.tenant, type)) {
        fail(resp, 422, "unknown_type", "this game has no such content type");
        return;
    }
    item_fields f;
    if (!read_fields(body, true, resp, &f))
        return;
    u8 raw[SHARE_BYTES];
    char share[32];
    if (de__backend_random(raw, sizeof raw) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    share[de__b64url_encode(raw, sizeof raw, share)] = '\0';
    const i64 now = now_s(rc.c);
    const arg args[] = {AS(type),          AI(rc.caller), AS(f.title), AS(f.description),
                        AC(f.tags),        AI(DE_BACKEND_LISTING_DRAFT), AC(share), AI(now)};
    if (tq(rc.c->db,
           "INSERT INTO content_item(tenant, type, owner, title, description, tags, state,"
           " share_code, created_at, updated_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?9)",
           rc.tenant, args, 8, NULL, NULL) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_item(&rc, resp, 201, de_backend_db_last_insert_id(rc.c->db));
}

static void h_browse(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_str type = de_backend_request_query(req, "type");
    const de_str sort = de_backend_request_query(req, "sort");
    if (type.len && !valid_type_id(type)) {
        fail(resp, 400, "invalid_type", "bad type");
        return;
    }
    const bool top = de_str_eq(sort, DE_STR("top"));
    if (sort.len && !top && !de_str_eq(sort, DE_STR("new"))) {
        fail(resp, 400, "invalid_sort", "sort is new or top");
        return;
    }
    /* Public items only: a link-shared item never appears here (DBE-R6.AC1). */
    const arg args[] = {AS(type), AI(DE_BACKEND_LISTING_PUBLIC), AI(list_before(req)),
                        AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    const de_result r =
        top ? tstmt(rc.c->db,
                    ITEM_SELECT " WHERE i.tenant = ?1 AND (?2 = '' OR i.type = ?2) AND i.state = ?3"
                                " AND i.listed_version > 0 AND i.id < ?4"
                                " ORDER BY 13 DESC, 14 DESC, i.id DESC LIMIT ?5",
                    rc.tenant, args, 4, &st)
            : tstmt(rc.c->db,
                    ITEM_SELECT " WHERE i.tenant = ?1 AND (?2 = '' OR i.type = ?2)"
                                " AND i.state = ?3 AND i.listed_version > 0 AND i.id < ?4"
                                " ORDER BY i.id DESC LIMIT ?5",
                    rc.tenant, args, 4, &st);
    if (r != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_items(&rc, resp, st);
}

static void h_mine(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const arg args[] = {AI(rc.caller), AI(list_before(req)), AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              ITEM_SELECT " WHERE i.tenant = ?1 AND i.owner = ?2 AND i.id < ?3"
                          " ORDER BY i.id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_items(&rc, resp, st);
}

static void h_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    respond_item(&rc, resp, 200, it.id);
}

static void h_patch(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    if (!is_owner(&rc, &it)) {
        fail(resp, 403, "not_owner", "only the item's owner can change it");
        return;
    }
    if (it.state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 409, "taken_down", "the item was taken down by a moderator");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    item_fields f;
    if (!is_object(body)) {
        fail(resp, 400, "invalid_body", "the body must be an object");
        return;
    }
    if (!read_fields(body, false, resp, &f))
        return;
    const arg args[] = {AI(it.id),
                        AI(f.has_title),
                        AS(f.title),
                        AI(f.has_description),
                        AS(f.description),
                        AI(f.has_tags),
                        AC(f.tags),
                        AI(now_s(rc.c))};
    if (tq(rc.c->db,
           "UPDATE content_item SET title = CASE WHEN ?3 THEN ?4 ELSE title END,"
           " description = CASE WHEN ?5 THEN ?6 ELSE description END,"
           " tags = CASE WHEN ?7 THEN ?8 ELSE tags END, updated_at = ?9"
           " WHERE tenant = ?1 AND id = ?2",
           rc.tenant, args, 8, NULL, NULL) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_item(&rc, resp, 200, it.id);
}

/* ---------- Versions ---------- */

static void ctx_init(de_backend_content_ctx *x, const reqctx *rc, const item *it) {
    memset(x, 0, sizeof *x);
    x->tenant = rc->tenant_c;
    x->type = it->type;
    x->item_id = it->id;
    x->account_id = rc->caller;
}

static void h_add_version(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    if (!is_owner(&rc, &it)) {
        fail(resp, 403, "not_owner", "only the item's owner can add versions");
        return;
    }
    if (it.state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 409, "taken_down", "the item was taken down by a moderator");
        return;
    }
    const ctype *t = find_type(rc.c, rc.tenant, de_str_from_cstr(it.type));
    policy pol;
    if (!t) {
        fail(resp, 409, "unknown_type", "the item's content type is no longer registered");
        return;
    }
    if (policy_of(rc.c, rc.tenant, t, &pol) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    de_str changelog, data64;
    bool has_cl = false, has_data = false;
    if (!is_object(body) || !get_str(body, "changelog", &changelog, &has_cl) ||
        !text_ok(changelog, CHANGELOG_MAX, true)) {
        fail(resp, 400, "invalid_changelog", "changelog must be at most 2000 bytes of text");
        return;
    }
    if (!get_str(body, "data", &data64, &has_data) || !has_data) {
        fail(resp, 400, "invalid_data", "data must be base64url");
        return;
    }
    /* Reject by encoded length first, so an oversized body is never decoded. */
    if (data64.len > de__b64url_encoded_len(pol.max_bytes)) {
        fail(resp, 413, "version_too_large", "the version is larger than this type allows");
        return;
    }
    const size_t cap = data64.len + 1;
    u8 *data = (u8 *)DE_ALLOC(rc.c->alloc, cap, 1, rc.c->tag);
    if (!data) {
        fail(resp, 503, "out_of_memory", "out of memory");
        return;
    }
    size_t size = 0;
    if (!de__b64url_decode(data64, data, cap, &size)) {
        DE_FREE(rc.c->alloc, data, cap);
        fail(resp, 400, "invalid_data", "data must be base64url");
        return;
    }
    if (size > pol.max_bytes) {
        DE_FREE(rc.c->alloc, data, cap);
        fail(resp, 413, "version_too_large", "the version is larger than this type allows");
        return;
    }
    de_backend_content_ctx x;
    ctx_init(&x, &rc, &it);
    x.version = it.latest + 1;
    x.data = (de_str){(const char *)data, size};
    x.changelog = changelog;
    hook_run h;
    run_hook(t->d.validate, &x, t->d.user, &h);
    if (h.result != DE_BACKEND_HOOK_ALLOW) {
        DE_FREE(rc.c->alloc, data, cap);
        fail_hook(rc.c, resp, &h, 422, "invalid_content",
                  "the content type's validator refused it");
        return;
    }
    u8 digest[32];
    char hex[65];
    de__sha256(data, size, digest);
    for (u32 i = 0; i < 32; ++i) {
        static const char k_hex[] = "0123456789abcdef";
        hex[2 * i] = k_hex[digest[i] >> 4];
        hex[2 * i + 1] = k_hex[digest[i] & 15];
    }
    hex[64] = '\0';
    const i64 now = now_s(rc.c);
    bool ok = de_backend_db_begin(rc.c->db) == DE_OK;
    if (!ok) {
        DE_FREE(rc.c->alloc, data, cap);
        fail_db(rc.c, resp, false);
        return;
    }
    /* The next number comes from the stored rows inside the transaction, so it never repeats. */
    i64 next = 0;
    const arg a_next[] = {AI(it.id)};
    ok = tq(rc.c->db,
            "SELECT coalesce(max(version), 0) + 1 FROM content_version"
            " WHERE tenant = ?1 AND item_id = ?2",
            rc.tenant, a_next, 1, &next, NULL) == DE_OK;
    const arg a_ins[] = {AI(it.id), AI(next), AC(hex), AI((i64)size), AS(changelog),
                         AB(data, size), AI(now)};
    ok = ok && tq(rc.c->db,
                  "INSERT INTO content_version(tenant, item_id, version, hash, size, changelog,"
                  " data, created_at) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
                  rc.tenant, a_ins, 7, NULL, NULL) == DE_OK;
    const arg a_upd[] = {AI(it.id), AI(next), AI(now)};
    ok = ok && tq(rc.c->db,
                  "UPDATE content_item SET latest = ?3, updated_at = ?4"
                  " WHERE tenant = ?1 AND id = ?2",
                  rc.tenant, a_upd, 3, NULL, NULL) == DE_OK;
    ok = ok && de_backend_db_commit(rc.c->db) == DE_OK;
    DE_FREE(rc.c->alloc, data, cap);
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, next);
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_cstr(jw, hex);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, (i64)size);
    de_backend_jw_object_end(jw);
}

static void h_versions(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    /* Others see only versions that were published (listed at some time). */
    const arg args[] = {AI(it.id), AI(is_owner(&rc, &it) ? 0 : 1)};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT version, hash, size, changelog, created_at, data IS NULL FROM content_version"
              " WHERE tenant = ?1 AND item_id = ?2 AND published >= ?3 ORDER BY version DESC",
              rc.tenant, args, 2, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("versions"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("version"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("hash"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
        de_backend_jw_key(jw, DE_STR("size"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_key(jw, DE_STR("changelog"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
        de_backend_jw_key(jw, DE_STR("created_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
        de_backend_jw_key(jw, DE_STR("collected"));
        de_backend_jw_bool(jw, de_backend_stmt_column_i64(st, 5) != 0);
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

static void h_version(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    /* Download of a taken-down item is refused for everyone, at once (DBE-R9.AC1). */
    if (it.state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 451, "taken_down", "the item was taken down by a moderator");
        return;
    }
    if (!visible(&rc, req, resp, &it))
        return;
    const bool owner = is_owner(&rc, &it);
    const de_str vs = de_backend_request_param(req, "v");
    i64 v = 0;
    if (de_str_eq(vs, DE_STR("latest")))
        v = owner ? it.latest : it.listed;
    else if (!parse_id(vs, &v))
        v = 0;
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(it.id), AI(v), AI(owner ? 0 : 1)};
    if (tstmt(rc.c->db,
              "SELECT version, hash, size, changelog, created_at, data FROM content_version"
              " WHERE tenant = ?1 AND item_id = ?2 AND version = ?3 AND published >= ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    bool row = false;
    if (de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        fail_db(rc.c, resp, false);
        return;
    }
    if (!row) {
        de_backend_stmt_finalize(st);
        fail(resp, 404, "version_not_found", "no such version");
        return;
    }
    if (de_backend_stmt_column_is_null(st, 5)) {
        de_backend_stmt_finalize(st);
        fail(resp, 410, "version_collected", "the version is no longer kept");
        return;
    }
    const de_str data = de_backend_stmt_column_blob(st, 5);
    const size_t cap = de__b64url_encoded_len(data.len) + 1;
    char *enc = (char *)DE_ALLOC(rc.c->alloc, cap, 1, rc.c->tag);
    if (!enc) {
        de_backend_stmt_finalize(st);
        fail(resp, 503, "out_of_memory", "out of memory");
        return;
    }
    const size_t enc_len = de__b64url_encode(data.ptr, data.len, enc);
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("item"));
    de_backend_jw_i64(jw, it.id);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
    de_backend_jw_key(jw, DE_STR("changelog"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
    de_backend_jw_key(jw, DE_STR("created_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
    de_backend_jw_key(jw, DE_STR("data"));
    de_backend_jw_string(jw, (de_str){enc, enc_len});
    de_backend_jw_object_end(jw);
    DE_FREE(rc.c->alloc, enc, cap);
    de_backend_stmt_finalize(st);
}

/* ---------- Publishing ---------- */

static void respond_state(de_backend_response *resp, u16 status, de_backend_listing state,
                          i64 version, i64 entry) {
    de_backend_jw *jw = de_backend_respond_writer(resp, status);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, de_backend_listing_name(state));
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, version);
    if (entry > 0) {
        de_backend_jw_key(jw, DE_STR("queue_entry"));
        de_backend_jw_i64(jw, entry);
    }
    de_backend_jw_object_end(jw);
}

static void h_publish(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    if (!is_owner(&rc, &it)) {
        fail(resp, 403, "not_owner", "only the item's owner can publish it");
        return;
    }
    if (it.state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 409, "taken_down", "the item was taken down by a moderator");
        return;
    }
    if (it.state == DE_BACKEND_LISTING_PENDING_REVIEW) {
        fail(resp, 409, "pending_review", "a moderator is reviewing this item");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    de_str state_s;
    bool has_state = false;
    de_backend_listing target = DE_BACKEND_LISTING_DRAFT;
    if (!is_object(body) || !get_str(body, "state", &state_s, &has_state) || !has_state ||
        !listing_from(state_s, &target) || !(STATE_BITS & (1u << target))) {
        fail(resp, 400, "invalid_state", "state is private, link_shared or public");
        return;
    }
    i64 v = it.latest;
    const de_backend_json *vj = de_backend_json_get(body, "version");
    if (vj && (!de_backend_json_i64(vj, &v) || v < 1)) {
        fail(resp, 400, "invalid_version", "version must be a version number");
        return;
    }
    if (v < 1) {
        fail(resp, 409, "no_version", "add a version before publishing");
        return;
    }
    const ctype *t = find_type(rc.c, rc.tenant, de_str_from_cstr(it.type));
    policy pol;
    if (!t) {
        fail(resp, 409, "unknown_type", "the item's content type is no longer registered");
        return;
    }
    if (policy_of(rc.c, rc.tenant, t, &pol) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    if (!(pol.allowed & (1u << target))) {
        fail(resp, 422, "state_not_allowed", "this game does not allow that state for the type");
        return;
    }
    de_backend_stmt *st = NULL;
    const arg a_v[] = {AI(it.id), AI(v)};
    if (tstmt(rc.c->db,
              "SELECT data, changelog FROM content_version"
              " WHERE tenant = ?1 AND item_id = ?2 AND version = ?3",
              rc.tenant, a_v, 2, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    bool row = false;
    if (de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        fail_db(rc.c, resp, false);
        return;
    }
    if (!row || de_backend_stmt_column_is_null(st, 0)) {
        de_backend_stmt_finalize(st);
        fail(resp, row ? 410 : 404, row ? "version_collected" : "version_not_found",
             row ? "the version is no longer kept" : "no such version");
        return;
    }
    bool review = false;
    if (target != DE_BACKEND_LISTING_PRIVATE) {
        /* The validator, then the publish hook (DBE-R6). */
        de_backend_content_ctx x;
        ctx_init(&x, &rc, &it);
        x.version = v;
        x.data = de_backend_stmt_column_blob(st, 0);
        x.changelog = de_backend_stmt_column_text(st, 1);
        x.target = target;
        hook_run h;
        run_hook(t->d.validate, &x, t->d.user, &h);
        if (h.result != DE_BACKEND_HOOK_ALLOW) {
            de_backend_stmt_finalize(st);
            fail_hook(rc.c, resp, &h, 422, "invalid_content",
                      "the content type's validator refused it");
            return;
        }
        run_hook(t->d.publish, &x, t->d.user, &h);
        if (h.result == DE_BACKEND_HOOK_DENY || h.result == DE_BACKEND_HOOK_ERROR) {
            de_backend_stmt_finalize(st);
            /* The deny reasons go back in the error details (DBE-R6.AC3). */
            fail_hook(rc.c, resp, &h, 422, "publish_denied", "the game refused the listing");
            return;
        }
        review = h.result == DE_BACKEND_HOOK_REVIEW || (pol.review & (1u << target)) != 0;
    }
    de_backend_stmt_finalize(st);
    const i64 now = now_s(rc.c);
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    bool ok = true;
    i64 entry = 0;
    if (review) {
        /* Pending review, never public, until a moderator approves (DBE-R6.AC2). */
        const arg a_item[] = {AI(it.id), AI(DE_BACKEND_LISTING_PENDING_REVIEW), AI(it.state),
                              AI(now)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET state = ?3, prev_state = ?4, updated_at = ?5"
                " WHERE tenant = ?1 AND id = ?2",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
        const arg a_q[] = {AI(it.id), AI(v), AI(target), AI(rc.caller), AI(now)};
        ok = ok && tq(rc.c->db,
                      "INSERT INTO moderation_queue(tenant, kind, item_id, version, target_state,"
                      " reporter, reason, note, created_at)"
                      " VALUES(?1,'listing',?2,?3,?4,?5,'publish_review','',?6)",
                      rc.tenant, a_q, 5, NULL, NULL) == DE_OK;
        entry = de_backend_db_last_insert_id(rc.c->db);
    } else {
        const arg a_item[] = {AI(it.id), AI(target), AI(v), AI(now)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET state = ?3, listed_version = ?4, prev_state = 0,"
                " updated_at = ?5 WHERE tenant = ?1 AND id = ?2",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
        if (target != DE_BACKEND_LISTING_PRIVATE) {
            const arg a_pub[] = {AI(it.id), AI(v)};
            ok = ok && tq(rc.c->db,
                          "UPDATE content_version SET published = 1"
                          " WHERE tenant = ?1 AND item_id = ?2 AND version = ?3",
                          rc.tenant, a_pub, 2, NULL, NULL) == DE_OK;
        }
    }
    ok = ok && de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    if (review)
        respond_state(resp, 202, DE_BACKEND_LISTING_PENDING_REVIEW, v, entry);
    else
        respond_state(resp, 200, target, v, 0);
}

/* ---------- Ratings and reports ---------- */

static void h_rate_put(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    if (is_owner(&rc, &it)) {
        fail(resp, 403, "own_item", "you cannot rate your own item");
        return;
    }
    const ctype *t = find_type(rc.c, rc.tenant, de_str_from_cstr(it.type));
    policy pol;
    if (!t) {
        fail(resp, 409, "unknown_type", "the item's content type is no longer registered");
        return;
    }
    if (policy_of(rc.c, rc.tenant, t, &pol) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    if (pol.rating == RATE_OFF) {
        fail(resp, 403, "rating_disabled", "this game does not take ratings for the type");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    i64 stars = 0;
    if (!is_object(body) || !de_backend_json_i64(de_backend_json_get(body, "stars"), &stars) ||
        stars < 1 || stars > 5) {
        fail(resp, 400, "invalid_stars", "stars must be 1..5");
        return;
    }
    de_str review;
    bool has_review = false;
    if (!get_str(body, "review", &review, &has_review) || !text_ok(review, REVIEW_MAX, true)) {
        fail(resp, 400, "invalid_review", "review must be at most 2000 bytes of text");
        return;
    }
    de_backend_content_ctx x;
    ctx_init(&x, &rc, &it);
    x.version = it.listed;
    hook_run h;
    if (pol.rating == RATE_HOOK) {
        run_hook(t->d.rate_eligible, &x, t->d.user, &h);
        if (h.result != DE_BACKEND_HOOK_ALLOW && h.result != DE_BACKEND_HOOK_REVIEW) {
            fail_hook(rc.c, resp, &h, 403, "not_eligible", "you cannot rate this item yet");
            return;
        }
    }
    if (review.len) {
        x.text = review;
        run_hook(t->d.text_filter, &x, t->d.user, &h);
        if (h.result != DE_BACKEND_HOOK_ALLOW) {
            fail_hook(rc.c, resp, &h, 422, "review_rejected", "the review text was refused");
            return;
        }
    }
    /* One rating per account per item; a second PUT replaces it (DBE-R8.AC1). */
    const arg args[] = {AI(it.id), AI(rc.caller), AI(stars), AS(review), AI(now_s(rc.c))};
    if (tq(rc.c->db,
           "INSERT INTO content_rating(tenant, item_id, account_id, stars, review, at)"
           " VALUES(?1,?2,?3,?4,?5,?6) ON CONFLICT(item_id, account_id) DO UPDATE SET"
           " stars = excluded.stars, review = excluded.review, at = excluded.at",
           rc.tenant, args, 5, NULL, NULL) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("stars"));
    de_backend_jw_i64(jw, stars);
    de_backend_jw_key(jw, DE_STR("review"));
    de_backend_jw_string(jw, review);
    de_backend_jw_object_end(jw);
}

static void h_rate_delete(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    const arg args[] = {AI(it.id), AI(rc.caller)};
    if (tq(rc.c->db,
           "DELETE FROM content_rating WHERE tenant = ?1 AND item_id = ?2 AND account_id = ?3",
           rc.tenant, args, 2, NULL, NULL) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    if (de_backend_db_changes(rc.c->db) == 0) {
        fail(resp, 404, "rating_not_found", "you have not rated this item");
        return;
    }
    de_backend_respond_empty(resp, 204);
}

static void h_ratings(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    const arg args[] = {AI(it.id), AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT account_id, stars, review, at,"
              " (SELECT avg(stars) FROM content_rating WHERE tenant = ?1 AND item_id = ?2),"
              " (SELECT count(*) FROM content_rating WHERE tenant = ?1 AND item_id = ?2)"
              " FROM content_rating WHERE tenant = ?1 AND item_id = ?2 ORDER BY at DESC LIMIT ?3",
              rc.tenant, args, 2, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("ratings"));
    de_backend_jw_array_begin(jw);
    f64 avg = 0;
    i64 count = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        avg = de_backend_stmt_column_f64(st, 4);
        count = de_backend_stmt_column_i64(st, 5);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("stars"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("review"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 2));
        de_backend_jw_key(jw, DE_STR("at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 3));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_key(jw, DE_STR("average"));
    de_backend_jw_f64(jw, avg);
    de_backend_jw_key(jw, DE_STR("count"));
    de_backend_jw_i64(jw, count);
    de_backend_jw_object_end(jw);
}

static void h_report(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    de_str reason, note;
    bool has_reason = false, has_note = false;
    if (!is_object(body) || !get_str(body, "reason", &reason, &has_reason) || !has_reason ||
        !valid_word(reason, 32)) {
        fail(resp, 400, "invalid_reason", "reason is a code of 1..32 of [a-z0-9_-]");
        return;
    }
    if (!get_str(body, "note", &note, &has_note) || !text_ok(note, NOTE_MAX, true)) {
        fail(resp, 400, "invalid_note", "note must be at most 1000 bytes of text");
        return;
    }
    /* The entry records the version the reporter sees, the reporter and the reason
     * (DBE-R8.AC2). */
    const i64 version = is_owner(&rc, &it) ? it.latest : it.listed;
    const arg args[] = {AI(it.id), AI(version), AI(rc.caller), AS(reason), AS(note),
                        AI(now_s(rc.c))};
    if (tq(rc.c->db,
           "INSERT INTO moderation_queue(tenant, kind, item_id, version, reporter, reason, note,"
           " created_at) VALUES(?1,'report',?2,?3,?4,?5,?6,?7)",
           rc.tenant, args, 6, NULL, NULL) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, de_backend_db_last_insert_id(rc.c->db));
    de_backend_jw_object_end(jw);
}

static void h_notices(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const arg args[] = {AI(rc.caller), AI(list_before(req)), AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT id, item_id, kind, reason, at FROM content_notice"
              " WHERE tenant = ?1 AND account_id = ?2 AND id < ?3 ORDER BY id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("notices"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("item"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("kind"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 2));
        de_backend_jw_key(jw, DE_STR("reason"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
        de_backend_jw_key(jw, DE_STR("at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

/* ---------- Moderation ---------- */

/* The moderator role in this tenant (admin holds every role; DBE-R9.AC2), and the "reason". */
static bool moderator(reqctx *rc, de_backend_request *req, de_backend_response *resp,
                      de_str *reason) {
    if (!de_backend_tenancy_require_role(rc->c->tc, req, resp, DE_BACKEND_ROLE_MODERATOR))
        return false;
    if (!reason)
        return true;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return false;
    bool has = false;
    if (!is_object(body) || !get_str(body, "reason", reason, &has) || reason->len < 1 ||
        !text_ok(*reason, MOD_REASON_MAX, true)) {
        fail(resp, 400, "reason_required", "every moderation action needs a reason (1..500)");
        return false;
    }
    return true;
}

static void write_queue_row(de_backend_jw *jw, de_backend_stmt *st) {
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    de_backend_jw_key(jw, DE_STR("kind"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
    de_backend_jw_key(jw, DE_STR("item"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 3));
    de_backend_jw_key(jw, DE_STR("target_state"));
    const i64 ts = de_backend_stmt_column_i64(st, 4);
    if (ts > 0)
        de_backend_jw_cstr(jw, de_backend_listing_name((de_backend_listing)ts));
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("reporter"));
    if (de_backend_stmt_column_is_null(st, 5))
        de_backend_jw_null(jw);
    else
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 5));
    de_backend_jw_key(jw, DE_STR("reason"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 6));
    de_backend_jw_key(jw, DE_STR("note"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 7));
    de_backend_jw_key(jw, DE_STR("status"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 8));
    de_backend_jw_key(jw, DE_STR("resolution"));
    if (de_backend_stmt_column_is_null(st, 9))
        de_backend_jw_null(jw);
    else
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 9));
    de_backend_jw_key(jw, DE_STR("created_at"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 10));
    de_backend_jw_key(jw, DE_STR("title"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 11));
    de_backend_jw_key(jw, DE_STR("type"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 12));
    de_backend_jw_key(jw, DE_STR("item_state"));
    de_backend_jw_cstr(jw, de_backend_listing_name(
                               (de_backend_listing)de_backend_stmt_column_i64(st, 13)));
    de_backend_jw_object_end(jw);
}

static void h_queue(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, NULL))
        return;
    const de_str status = de_backend_request_query(req, "status");
    if (status.len && !de_str_eq(status, DE_STR("open")) &&
        !de_str_eq(status, DE_STR("resolved"))) {
        fail(resp, 400, "invalid_status", "status is open or resolved");
        return;
    }
    const arg args[] = {AS(status.len ? status : DE_STR("open")), AI(list_before(req)),
                        AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT q.id, q.kind, q.item_id, q.version, q.target_state, q.reporter, q.reason,"
              " q.note, q.status, q.resolution, q.created_at, i.title, i.type, i.state"
              " FROM moderation_queue q JOIN content_item i ON i.id = q.item_id"
              " WHERE q.tenant = ?1 AND q.status = ?2 AND q.id < ?3 ORDER BY q.id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("entries"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        write_queue_row(jw, st);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

/* Takes `it` down inside the caller's transaction: hidden from lists and downloads at once,
 * kept for appeal, open entries resolved, the creator notified and the action audited. */
static bool take_down(reqctx *rc, const item *it, de_str reason) {
    const i64 now = now_s(rc->c);
    const de_backend_listing prev =
        it->state == DE_BACKEND_LISTING_PENDING_REVIEW ? DE_BACKEND_LISTING_PRIVATE : it->state;
    const arg a_item[] = {AI(it->id), AI(DE_BACKEND_LISTING_TAKEN_DOWN), AI(prev), AI(now)};
    const arg a_q[] = {AI(it->id), AI(rc->caller), AI(now)};
    return tq(rc->c->db,
              "UPDATE content_item SET state = ?3, prev_state = ?4, updated_at = ?5"
              " WHERE tenant = ?1 AND id = ?2",
              rc->tenant, a_item, 4, NULL, NULL) == DE_OK &&
           tq(rc->c->db,
              "UPDATE moderation_queue SET status = 'resolved', resolution = 'takedown',"
              " resolved_by = ?3, resolved_at = ?4"
              " WHERE tenant = ?1 AND item_id = ?2 AND status = 'open'",
              rc->tenant, a_q, 3, NULL, NULL) == DE_OK &&
           notice(rc->c, rc->tenant, it->owner, it->id, "takedown", reason) == DE_OK &&
           mod_audit(rc->c, rc->tenant, rc->caller, "takedown", "item", it->id, reason) == DE_OK;
}

static bool restore(reqctx *rc, const item *it, de_str reason) {
    de_backend_listing back = it->prev_state;
    if (back == DE_BACKEND_LISTING_TAKEN_DOWN || back == DE_BACKEND_LISTING_PENDING_REVIEW ||
        (u32)back >= (u32)DE_BACKEND_LISTING_COUNT_)
        back = DE_BACKEND_LISTING_PRIVATE;
    if (it->latest == 0)
        back = DE_BACKEND_LISTING_DRAFT;
    const arg args[] = {AI(it->id), AI(back), AI(now_s(rc->c))};
    return tq(rc->c->db,
              "UPDATE content_item SET state = ?3, prev_state = 0, updated_at = ?4"
              " WHERE tenant = ?1 AND id = ?2",
              rc->tenant, args, 3, NULL, NULL) == DE_OK &&
           notice(rc->c, rc->tenant, it->owner, it->id, "restored", reason) == DE_OK &&
           mod_audit(rc->c, rc->tenant, rc->caller, "restore", "item", it->id, reason) == DE_OK;
}

static void h_queue_action(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    de_str reason;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, &reason))
        return;
    const de_str action = de_backend_request_param(req, "action");
    const bool approve = de_str_eq(action, DE_STR("approve"));
    const bool reject = de_str_eq(action, DE_STR("reject"));
    const bool dismiss = de_str_eq(action, DE_STR("dismiss"));
    const bool takedown = de_str_eq(action, DE_STR("takedown"));
    if (!approve && !reject && !dismiss && !takedown) {
        fail(resp, 404, "unknown_action", "the action is approve, reject, dismiss or takedown");
        return;
    }
    i64 entry = 0;
    if (!parse_id(de_backend_request_param(req, "entry"), &entry)) {
        fail(resp, 404, "entry_not_found", "no such queue entry");
        return;
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_stmt *st = NULL;
    const arg a_e[] = {AI(entry)};
    if (tstmt(rc.c->db,
              "SELECT kind, item_id, version, target_state, status FROM moderation_queue"
              " WHERE tenant = ?1 AND id = ?2",
              rc.tenant, a_e, 1, &st) != DE_OK) {
        fail_db(rc.c, resp, true);
        return;
    }
    bool row = false;
    if (de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        fail_db(rc.c, resp, true);
        return;
    }
    if (!row) {
        de_backend_stmt_finalize(st);
        (void)de_backend_db_rollback(rc.c->db);
        fail(resp, 404, "entry_not_found", "no such queue entry");
        return;
    }
    const bool listing = de_str_eq(de_backend_stmt_column_text(st, 0), DE_STR("listing"));
    const i64 item_id = de_backend_stmt_column_i64(st, 1);
    const i64 version = de_backend_stmt_column_i64(st, 2);
    const i64 target = de_backend_stmt_column_i64(st, 3);
    const bool open = de_str_eq(de_backend_stmt_column_text(st, 4), DE_STR("open"));
    de_backend_stmt_finalize(st);
    if (!open) {
        (void)de_backend_db_rollback(rc.c->db);
        fail(resp, 409, "already_resolved", "the entry was already resolved");
        return;
    }
    if ((listing && dismiss) || (!listing && (approve || reject))) {
        (void)de_backend_db_rollback(rc.c->db);
        fail(resp, 409, "wrong_kind",
             listing ? "a listing is approved, rejected or taken down"
                     : "a report is dismissed or taken down");
        return;
    }
    item it;
    if (load_item_id(&rc, resp, item_id, &it) != 0) {
        (void)de_backend_db_rollback(rc.c->db);
        return;
    }
    const i64 now = now_s(rc.c);
    bool ok = true;
    const char *resolution = "takedown";
    if (takedown) {
        if (it.state == DE_BACKEND_LISTING_TAKEN_DOWN) {
            const arg a_r[] = {AI(entry), AI(rc.caller), AI(now)};
            ok = tq(rc.c->db,
                    "UPDATE moderation_queue SET status = 'resolved', resolution = 'takedown',"
                    " resolved_by = ?3, resolved_at = ?4 WHERE tenant = ?1 AND id = ?2",
                    rc.tenant, a_r, 3, NULL, NULL) == DE_OK &&
                 mod_audit(rc.c, rc.tenant, rc.caller, "takedown", "queue_entry", entry,
                           reason) == DE_OK;
        } else {
            ok = take_down(&rc, &it, reason);
        }
    } else {
        resolution = approve ? "approved" : reject ? "rejected" : "dismissed";
        if (approve && it.state == DE_BACKEND_LISTING_PENDING_REVIEW) {
            const arg a_i[] = {AI(it.id), AI(target), AI(version), AI(now)};
            const arg a_v[] = {AI(it.id), AI(version)};
            ok = tq(rc.c->db,
                    "UPDATE content_item SET state = ?3, listed_version = ?4, prev_state = 0,"
                    " updated_at = ?5 WHERE tenant = ?1 AND id = ?2",
                    rc.tenant, a_i, 4, NULL, NULL) == DE_OK &&
                 tq(rc.c->db,
                    "UPDATE content_version SET published = 1"
                    " WHERE tenant = ?1 AND item_id = ?2 AND version = ?3",
                    rc.tenant, a_v, 2, NULL, NULL) == DE_OK &&
                 notice(rc.c, rc.tenant, it.owner, it.id, "listing_approved", reason) == DE_OK;
        } else if (reject && it.state == DE_BACKEND_LISTING_PENDING_REVIEW) {
            de_backend_listing back = it.prev_state;
            if (!(STATE_BITS & (1u << back)) && back != DE_BACKEND_LISTING_DRAFT)
                back = DE_BACKEND_LISTING_PRIVATE;
            const arg a_i[] = {AI(it.id), AI(back), AI(now)};
            ok = tq(rc.c->db,
                    "UPDATE content_item SET state = ?3, prev_state = 0, updated_at = ?4"
                    " WHERE tenant = ?1 AND id = ?2",
                    rc.tenant, a_i, 3, NULL, NULL) == DE_OK &&
                 notice(rc.c, rc.tenant, it.owner, it.id, "listing_rejected", reason) == DE_OK;
        }
        const arg a_r[] = {AI(entry), AC(resolution), AI(rc.caller), AI(now)};
        ok = ok &&
             tq(rc.c->db,
                "UPDATE moderation_queue SET status = 'resolved', resolution = ?3,"
                " resolved_by = ?4, resolved_at = ?5 WHERE tenant = ?1 AND id = ?2",
                rc.tenant, a_r, 4, NULL, NULL) == DE_OK &&
             mod_audit(rc.c, rc.tenant, rc.caller,
                       approve ? "approve" : reject ? "reject" : "dismiss", "queue_entry", entry,
                       reason) == DE_OK;
    }
    ok = ok && de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, entry);
    de_backend_jw_key(jw, DE_STR("status"));
    de_backend_jw_cstr(jw, "resolved");
    de_backend_jw_key(jw, DE_STR("resolution"));
    de_backend_jw_cstr(jw, resolution);
    de_backend_jw_object_end(jw);
}

static void h_item_action(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    de_str reason;
    item it;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, &reason) ||
        !load_item(&rc, req, resp, &it))
        return;
    const de_str action = de_backend_request_param(req, "action");
    const bool takedown = de_str_eq(action, DE_STR("takedown"));
    if (!takedown && !de_str_eq(action, DE_STR("restore"))) {
        fail(resp, 404, "unknown_action", "the action is takedown or restore");
        return;
    }
    const bool down = it.state == DE_BACKEND_LISTING_TAKEN_DOWN;
    if (takedown == down) {
        fail(resp, 409, down ? "already_taken_down" : "not_taken_down",
             down ? "the item is already taken down" : "the item is not taken down");
        return;
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    const bool ok = (takedown ? take_down(&rc, &it, reason) : restore(&rc, &it, reason)) &&
                    de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    respond_item(&rc, resp, 200, it.id);
}

static void h_account_action(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    de_str reason;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, &reason))
        return;
    const de_str action = de_backend_request_param(req, "action");
    const bool ban = de_str_eq(action, DE_STR("ban"));
    if (!ban && !de_str_eq(action, DE_STR("unban"))) {
        fail(resp, 404, "unknown_action", "the action is ban or unban");
        return;
    }
    i64 account = 0;
    bool in = false;
    if (!parse_id(de_backend_request_param(req, "account_id"), &account)) {
        fail(resp, 404, "account_not_found", "no such account in this game");
        return;
    }
    if (de__auth_account_in_tenant(rc.c->auth, account, rc.tenant_c, &in) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    if (!in) {
        fail(resp, 404, "account_not_found", "no such account in this game");
        return;
    }
    if (account == rc.caller) {
        fail(resp, 409, "own_account", "you cannot ban yourself");
        return;
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    bool ok;
    if (ban) {
        /* A tenant ban: only this tenant's routes and sign-ins refuse it (DBE-R9.AC4). */
        const arg args[] = {AI(account), AS(reason), AI(rc.caller), AI(now_s(rc.c))};
        ok = tq(rc.c->db,
                "INSERT INTO tenant_ban(tenant, account_id, reason, banned_by, at)"
                " VALUES(?1,?2,?3,?4,?5) ON CONFLICT(tenant, account_id) DO UPDATE SET"
                " reason = excluded.reason, banned_by = excluded.banned_by, at = excluded.at",
                rc.tenant, args, 4, NULL, NULL) == DE_OK;
    } else {
        const arg args[] = {AI(account)};
        ok = tq(rc.c->db, "DELETE FROM tenant_ban WHERE tenant = ?1 AND account_id = ?2",
                rc.tenant, args, 1, NULL, NULL) == DE_OK;
    }
    ok = ok &&
         mod_audit(rc.c, rc.tenant, rc.caller, ban ? "ban" : "unban", "account", account, reason) ==
             DE_OK &&
         de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("banned"));
    de_backend_jw_bool(jw, ban);
    de_backend_jw_object_end(jw);
}

static void h_audit(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, NULL))
        return;
    const arg args[] = {AI(list_before(req)), AI(list_limit(req))};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT id, at, actor, action, target_kind, target, reason FROM moderation_audit"
              " WHERE tenant = ?1 AND id < ?2 ORDER BY id DESC LIMIT ?3",
              rc.tenant, args, 2, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("audit"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_key(jw, DE_STR("actor"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_key(jw, DE_STR("action"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
        de_backend_jw_key(jw, DE_STR("target_kind"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 4));
        de_backend_jw_key(jw, DE_STR("target"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 5));
        de_backend_jw_key(jw, DE_STR("reason"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 6));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

/* ---------- Public API ---------- */

de_result de_backend_content_register_type(de_backend_content *c,
                                           const de_backend_content_type_desc *d) {
    if (!c || !d || !d->id || !valid_type_id(de_str_from_cstr(d->id)))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_register_type: bad type id");
    if (d->tenant && (!d->tenant[0] || strlen(d->tenant) > TENANT_ID_MAX))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_register_type: bad tenant");
    if (d->max_version_bytes > DE_BACKEND_CONTENT_VERSION_MAX ||
        (d->allowed_states & ~STATE_BITS) || (d->review_states & ~STATE_BITS))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_register_type: bad limits");
    if (d->rating_hook && !d->rate_eligible)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_content_register_type: rating_hook needs rate_eligible");
    const char *tenant = d->tenant ? d->tenant : "";
    for (u32 i = 0; i < c->type_count; ++i) {
        if (strcmp(c->types[i].id, d->id) == 0 && strcmp(c->types[i].tenant, tenant) == 0)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_backend_content_register_type: '%s' exists",
                           d->id);
    }
    if (c->type_count >= TYPES_MAX)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_content_register_type: too many types");
    ctype *t = &c->types[c->type_count++];
    snprintf(t->id, sizeof t->id, "%s", d->id);
    snprintf(t->tenant, sizeof t->tenant, "%s", tenant);
    t->d = *d;
    t->d.id = t->id;
    t->d.tenant = d->tenant ? t->tenant : NULL;
    return DE_OK;
}

static bool valid_holder(const char *h) {
    const size_t n = h ? strlen(h) : 0;
    return n >= 1 && n <= HOLDER_MAX;
}

de_result de_backend_content_pin(de_backend_content *c, const char *tenant, i64 item_id,
                                 i64 version, const char *holder) {
    if (!c || !tenant || !valid_holder(holder))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_pin: bad argument");
    const de_str t = de_str_from_cstr(tenant);
    bool found = false;
    const arg a_v[] = {AI(item_id), AI(version)};
    DE_TRY(tq(c->db,
              "SELECT 1 FROM content_version WHERE tenant = ?1 AND item_id = ?2 AND version = ?3"
              " AND data IS NOT NULL",
              t, a_v, 2, NULL, &found));
    if (!found)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_content_pin: no such kept version");
    const arg args[] = {AI(item_id), AI(version), AC(holder), AI(now_s(c))};
    return tq(c->db,
              "INSERT OR IGNORE INTO content_pin(tenant, item_id, version, holder, at)"
              " VALUES(?1,?2,?3,?4,?5)",
              t, args, 4, NULL, NULL);
}

de_result de_backend_content_unpin(de_backend_content *c, const char *tenant, i64 item_id,
                                   i64 version, const char *holder) {
    if (!c || !tenant || !valid_holder(holder))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_unpin: bad argument");
    const arg args[] = {AI(item_id), AI(version), AC(holder)};
    return tq(c->db,
              "DELETE FROM content_pin WHERE tenant = ?1 AND item_id = ?2 AND version = ?3"
              " AND holder = ?4",
              de_str_from_cstr(tenant), args, 3, NULL, NULL);
}

de_result de_backend_content_collect(de_backend_content *c, u32 *removed) {
    if (!c)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_collect: NULL argument");
    /* Kept: the latest and the listed version, pinned versions, versions an open queue entry
     * names, and every version of a taken-down item (DBE-R5.AC2, DBE-R9). */
    const arg args[] = {AI(now_s(c)), AI(DE_BACKEND_LISTING_TAKEN_DOWN)};
    DE_TRY(q(c->db,
             "UPDATE content_version SET data = NULL, collected_at = ?1 WHERE data IS NOT NULL"
             " AND EXISTS (SELECT 1 FROM content_item i WHERE i.id = content_version.item_id"
             " AND i.latest <> content_version.version"
             " AND i.listed_version <> content_version.version AND i.state <> ?2)"
             " AND NOT EXISTS (SELECT 1 FROM content_pin p WHERE p.item_id ="
             " content_version.item_id AND p.version = content_version.version)"
             " AND NOT EXISTS (SELECT 1 FROM moderation_queue m WHERE m.item_id ="
             " content_version.item_id AND m.version = content_version.version"
             " AND m.status = 'open')",
             args, 2));
    if (removed)
        *removed = (u32)de_backend_db_changes(c->db);
    return DE_OK;
}

de_result de_backend_content_create(de_backend_server *srv, const de_backend_content_desc *desc,
                                    de_backend_content **out) {
    if (!srv || !desc || !desc->auth || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_content *c =
        (de_backend_content *)DE_ALLOC(alloc, sizeof *c, DE_ALIGNOF(de_backend_content), tag);
    if (!c)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_content_create: no memory");
    memset(c, 0, sizeof *c);
    c->alloc = alloc;
    c->tag = tag;
    c->srv = srv;
    c->db = de_backend_server_db(srv);
    c->auth = desc->auth;
    c->tc = desc->tenancy;
    c->clock = desc->clock;
    c->clock_user = desc->clock_user;
    de_result r = de_backend_db_migrate(
        c->db, "content", k_content_migrations,
        (u32)(sizeof k_content_migrations / sizeof k_content_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"content", section_validate, section_apply,
                                                    section_remove, c};
        r = de_backend_tenancy_add_section(c->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {"content", data_export, data_purge, c};
        r = de_backend_tenancy_add_data(c->tc, &data);
    }
    const u32 version_body =
        (u32)de__b64url_encoded_len(DE_BACKEND_CONTENT_VERSION_MAX) + SMALL_BODY;
    const struct {
        de_backend_method m;
        const char *pattern;
        de_backend_handler_fn fn;
        u32 body;
        de_backend_route_class cls;
    } routes[] = {
        {DE_BACKEND_POST, "items", h_create, SMALL_BODY, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items", h_browse, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/mine", h_mine, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}", h_get, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_PATCH, "items/{id}", h_patch, SMALL_BODY, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/versions", h_add_version, version_body,
         DE_BACKEND_CLASS_UPLOAD},
        {DE_BACKEND_GET, "items/{id}/versions", h_versions, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}/versions/{v}", h_version, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/publish", h_publish, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_PUT, "items/{id}/rating", h_rate_put, SMALL_BODY, DE_BACKEND_CLASS_API},
        {DE_BACKEND_DELETE, "items/{id}/rating", h_rate_delete, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}/ratings", h_ratings, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/reports", h_report, 0, DE_BACKEND_CLASS_REPORTS},
        {DE_BACKEND_GET, "notices", h_notices, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/queue", h_queue, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/queue/{entry}/{action}", h_queue_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/items/{id}/{action}", h_item_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/accounts/{account_id}/{action}", h_account_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/audit", h_audit, 0, DE_BACKEND_CLASS_API},
    };
    for (u32 i = 0; r == DE_OK && i < sizeof routes / sizeof routes[0]; ++i) {
        de_backend_route_desc rd = {0};
        rd.method = routes[i].m;
        rd.scope = DE_BACKEND_SCOPE_TENANT;
        rd.pattern = routes[i].pattern;
        rd.handler = routes[i].fn;
        rd.user = c;
        rd.max_body_bytes = routes[i].body ? routes[i].body : 4096u;
        rd.route_class = routes[i].cls;
        r = de_backend_server_add_route(srv, &rd);
    }
    if (r != DE_OK) {
        DE_FREE(alloc, c, sizeof *c);
        return r;
    }
    de__auth_set_ban_check(c->auth, ban_check, c);
    *out = c;
    return DE_OK;
}

void de_backend_content_destroy(de_backend_content *c) {
    if (!c)
        return;
    de__auth_set_ban_check(c->auth, NULL, NULL);
    DE_FREE(c->alloc, c, sizeof *c);
}
