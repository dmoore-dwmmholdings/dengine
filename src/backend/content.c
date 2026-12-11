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
 * through the auth module's ban check, so they close one tenant only (DBE-R9.AC4).
 *
 * DENG-954 adds item metadata checked against a schema derived from a reflected struct
 * (DBE-R24), browse filters from its searchable and filter fields, and per-tenant hook limits and
 * the default publish policy (the "hooks" config section, DBE-R25).
 *
 * DENG-1261: publishing a new version of a public item that has a listed version, when the
 * publish needs review, does not move the item to pending_review. The item stays public and
 * keeps serving its listed version; the new version is the item's pending_version and an open
 * listing queue entry names it. Approve makes it the listed version, reject or withdraw drops
 * it, and a takedown or unlist drops it too. One pending version at a time: another publish
 * while one is pending is 409 version_pending. */
#include "backend_internal.h"

#include <dengine/de_platform.h>
#include <dengine/de_reflect.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TYPES_MAX        32u
#define TYPE_ID_MAX      32u
#define TENANT_ID_MAX    32u
#define REASONS_MAX      DE__HOOK_REASONS_MAX
#define REASON_LEN       DE__HOOK_REASON_LEN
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
#define DEFAULT_ITEM     (64ull * 1024ull * 1024ull)
#define DEFAULT_ACCOUNT  (256ull * 1024ull * 1024ull)
#define CHUNK_MAX        1048576u /* the largest chunk of an upload (DBE-R4) */
#define CHUNK_DEFAULT    262144u
#define UPLOAD_TTL_S     86400    /* an upload expires a day after it starts */
#define UPLOADS_OPEN_MAX 8        /* open uploads per account and tenant */
#define META_FIELDS_MAX  DE_BACKEND_CONTENT_META_FIELDS_MAX
#define META_NAME_MAX    DE__META_NAME_MAX
#define META_TEXT_MAX    4096u
#define META_SIG_MAX     (META_FIELDS_MAX * (META_NAME_MAX + 12u))
#define FILTERS_MAX      4u
#define FILTER_VALUE_MAX 256u
#define HOOK_TIMEOUT_DEFAULT_MS 1000u
#define HOOK_TIMEOUT_MAX_MS     60000u
#define HOOK_MEMORY_DEFAULT     (64ull * 1024ull * 1024ull)
#define HOOK_MEMORY_MIN         65536ull
#define HOOK_MEMORY_MAX         (1024ull * 1024ull * 1024ull)
#define HOOK_NAME_MAX           64u
#define STATE_BITS                                                                                 \
    ((1u << DE_BACKEND_LISTING_PRIVATE) | (1u << DE_BACKEND_LISTING_LINK_SHARED) |                \
     (1u << DE_BACKEND_LISTING_PUBLIC))

typedef enum rating_mode { RATE_ANY = 0, RATE_HOOK, RATE_OFF } rating_mode;

/* Metadata field kinds (DBE-R24). */
/* The field kinds and fields live in backend_internal.h: profiles (DENG-950) share them. */
typedef de__mkind mkind;
typedef de__meta_field mfield;
#define MK_BOOL   DE__MK_BOOL
#define MK_INT    DE__MK_INT
#define MK_NUMBER DE__MK_NUMBER
#define MK_STRING DE__MK_STRING

typedef struct ctype {
    char id[TYPE_ID_MAX + 1];
    char tenant[TENANT_ID_MAX + 1]; /* "" = every tenant */
    de_backend_content_type_desc d;
    bool has_schema;
    u32 schema_version;
    u32 meta_count;
    mfield meta[META_FIELDS_MAX];
} ctype;

/* The tenant's "hooks" section (DBE-R25). */
typedef struct hook_limits {
    u32 timeout_ms;
    u32 cpu_ms; /* CPU time of one call in its worker (DENG-1043); 0: timeout_ms */
    u64 memory_bytes;
    de_backend_hook_result publish_default;
} hook_limits;

typedef struct policy {
    u32 allowed;
    u32 review;
    u32 max_bytes;     /* one blob (one version) */
    i64 max_item;      /* kept versions and open uploads of one item (DBE-R4) */
    i64 max_account;   /* ...of one account's items of the type */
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
    de_backend_mono_clock_fn hook_clock;
    void *hook_clock_user;
    bool hook_process; /* hooks run in sandboxed workers (DENG-1043, DBE-R25.AC2) */
    de__hook_lanes *lanes; /* per-tenant hook lanes, made on first use (DENG-1030, DBE-R12.AC1) */
    de_log_category log_cat;
    ctype types[TYPES_MAX];
    u32 type_count;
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
    /* DENG-954: item metadata and its schema versions (DBE-R24), hook limits (DBE-R25). */
    {2, "ALTER TABLE content_item ADD COLUMN metadata TEXT NOT NULL DEFAULT '{}';"
        "CREATE TABLE content_schema(tenant TEXT NOT NULL, type TEXT NOT NULL,"
        " version INTEGER NOT NULL, fields TEXT NOT NULL, PRIMARY KEY(tenant, type)) STRICT;"
        "CREATE TABLE content_hook_config(tenant TEXT PRIMARY KEY, timeout_ms INTEGER,"
        " memory_bytes INTEGER, publish_default INTEGER, module TEXT,"
        " session_plugin TEXT) STRICT;"},
    /* DENG-956: what a player's deletion does to their published items (DBE-R43). */
    {3, "CREATE TABLE content_privacy_config(tenant TEXT PRIMARY KEY,"
        " keep_published INTEGER NOT NULL) STRICT;"},
    /* DENG-991: content-addressed blobs, resumable uploads and per-item/account limits (DBE-R4).
     * A version with blob = 1 keeps its bytes in content_blob under its hash; older rows keep
     * them in content_version.data. */
    {4, "ALTER TABLE content_version ADD COLUMN blob INTEGER NOT NULL DEFAULT 0;"
        "CREATE TABLE content_blob(tenant TEXT NOT NULL, hash TEXT NOT NULL, key TEXT NOT NULL,"
        " size INTEGER NOT NULL, data BLOB NOT NULL, created_at INTEGER NOT NULL,"
        " PRIMARY KEY(tenant, hash), UNIQUE(key)) STRICT;"
        "ALTER TABLE content_type_config ADD COLUMN max_item_bytes INTEGER;"
        "ALTER TABLE content_type_config ADD COLUMN max_account_bytes INTEGER;"
        "CREATE TABLE content_upload(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " item_id INTEGER NOT NULL, account_id INTEGER NOT NULL, type TEXT NOT NULL,"
        " size INTEGER NOT NULL, hash TEXT NOT NULL, chunk_size INTEGER NOT NULL,"
        " chunks INTEGER NOT NULL, received INTEGER NOT NULL DEFAULT 0,"
        " changelog TEXT NOT NULL, metadata TEXT, created_at INTEGER NOT NULL,"
        " expires_at INTEGER NOT NULL) STRICT;"
        "CREATE INDEX content_upload_account ON content_upload(tenant, account_id, type);"
        "CREATE INDEX content_upload_item ON content_upload(tenant, item_id);"
        "CREATE TABLE content_upload_chunk(tenant TEXT NOT NULL, upload_id INTEGER NOT NULL,"
        " n INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY(upload_id, n)) STRICT;"},
    /* DENG-994: a tenant ban may expire (DBE-R45.AC5); NULL = no expiry. */
    {5, "ALTER TABLE tenant_ban ADD COLUMN expires_at INTEGER;"},
    {6, "ALTER TABLE content_hook_config ADD COLUMN cpu_ms INTEGER;"},
    /* DENG-1244: account warnings. DENG-1245: an item action's audit row names the item's owner
     * (NULL for account and queue-entry actions written before or without one). */
    {7, "CREATE TABLE moderation_warning(id INTEGER PRIMARY KEY, tenant TEXT NOT NULL,"
        " account_id INTEGER NOT NULL, reason TEXT NOT NULL, warned_by INTEGER NOT NULL,"
        " at INTEGER NOT NULL) STRICT;"
        "CREATE INDEX moderation_warning_account ON moderation_warning(tenant, account_id, id);"
        "ALTER TABLE moderation_audit ADD COLUMN owner INTEGER;"},
    /* DENG-1261: a public item's new version waits in review while the approved one stays
     * listed (0 = none pending); an audit row names the version it acted on (NULL = none). */
    {8, "ALTER TABLE content_item ADD COLUMN pending_version INTEGER NOT NULL DEFAULT 0;"
        "ALTER TABLE moderation_audit ADD COLUMN version INTEGER;"},
    /* DENG-1260: a notice records the item's state and version when it was written (NULL = no
     * item, or the notice predates the columns). */
    {9, "ALTER TABLE content_notice ADD COLUMN item_state INTEGER;"
        "ALTER TABLE content_notice ADD COLUMN item_version INTEGER;"},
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

/* `limit` and `cursor` (DBE-R28.AC1). A one-key list (newest id first) still takes the older
 * `before=<id>`; with no cursor its key is INT64_MAX. Answers 400 on a bad limit or cursor. */
static bool list_page(de_backend_request *req, de_backend_response *resp, u32 keys,
                      de_backend_page *pg) {
    if (de_backend_page_read(req, resp, LIST_DEFAULT, LIST_MAX, keys, pg) != DE_OK)
        return false;
    if (keys == 1 && !pg->has_cursor) {
        i64 n = 0;
        pg->keys[0] =
            parse_id(de_backend_request_query(req, "before"), &n) ? n : INT64_MAX;
    }
    return true;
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

/* 422 unknown_field {"field"} (DENG-1394): a body route names the first top-level field it does
 * not read, so a client never believes an ignored field was applied. A non-object body passes;
 * the handler's own check answers it. */
static bool known_fields(de_backend_content *c, const de_backend_json *body,
                         de_backend_response *resp, const char *const *names, u32 n) {
    if (!is_object(body))
        return true;
    for (u32 i = 0; i < de_backend_json_count(body); ++i) {
        const de_str k = de_backend_json_key_at(body, i);
        bool known = false;
        for (u32 j = 0; j < n && !known; ++j)
            known = de_str_eq(k, de_str_from_cstr(names[j]));
        if (known)
            continue;
        de_backend_jw *jw = NULL;
        de_str text = {NULL, 0};
        if (de_backend_jw_create(c->alloc, &jw) == DE_OK) {
            de_backend_jw_object_begin(jw);
            de_backend_jw_key(jw, DE_STR("field"));
            de_backend_jw_string(jw, k);
            de_backend_jw_object_end(jw);
            if (de_backend_jw_text(jw, &text) != DE_OK)
                text = (de_str){NULL, 0};
        }
        de_backend_respond_error(resp, 422, "unknown_field", "the body has a field this route does not take",
                                 text);
        de_backend_jw_destroy(jw);
        de_error_clear();
        return false;
    }
    return true;
}

#define KNOWN_FIELDS(c, body, resp, ...)                                                          \
    known_fields((c), (body), (resp), (const char *const[]){__VA_ARGS__},                          \
                 (u32)(sizeof((const char *const[]){__VA_ARGS__}) / sizeof(const char *)))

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

/* Writes a moderation_audit row and the same event to the hash-chained audit log. `owner` > 0
 * names the owner of an item target (DENG-1245); `version` > 0 the content version the action
 * was about (DENG-1261). 0 leaves that column NULL. */
static de_result mod_audit_v(de_backend_content *c, de_str tenant, i64 actor, const char *action,
                             const char *target_kind, i64 target, i64 owner, i64 version,
                             de_str reason) {
    const arg args[] = {AI(now_s(c)),
                        AI(actor),
                        AC(action),
                        AC(target_kind),
                        AI(target),
                        AS(reason),
                        owner > 0 ? AI(owner) : ANULL,
                        version > 0 ? AI(version) : ANULL};
    DE_TRY(tq(c->db,
              "INSERT INTO moderation_audit(tenant, at, actor, action, target_kind, target, reason,"
              " owner, version) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)",
              tenant, args, 8, NULL, NULL));
    /* The hash-chained audit log (DBE-R37) keeps the same event. */
    char tgt[64], act[64], det[64] = "";
    (void)snprintf(tgt, sizeof tgt, "%s:%lld", target_kind, (long long)target);
    if (owner > 0 && version > 0)
        (void)snprintf(det, sizeof det, "owner:%lld version:%lld", (long long)owner,
                       (long long)version);
    else if (owner > 0)
        (void)snprintf(det, sizeof det, "owner:%lld", (long long)owner);
    else if (version > 0)
        (void)snprintf(det, sizeof det, "version:%lld", (long long)version);
    (void)snprintf(act, sizeof act, "moderation:%s", action);
    de_str why = reason;
    if (why.len > 2048) { /* the audit log's field cap; cut on a UTF-8 boundary */
        why.len = 2048;
        while (why.len && ((u8)why.ptr[why.len] & 0xC0) == 0x80)
            why.len--;
    }
    de_backend_auditlog_entry e = {0};
    e.actor = actor;
    e.tenant = tenant;
    e.target = de_str_from_cstr(tgt);
    e.action = de_str_from_cstr(act);
    e.reason = why;
    e.detail = de_str_from_cstr(det);
    e.at = now_s(c);
    return de_backend_auditlog_append(c->db, &e);
}

static de_result mod_audit_owner(de_backend_content *c, de_str tenant, i64 actor,
                                 const char *action, const char *target_kind, i64 target,
                                 i64 owner, de_str reason) {
    return mod_audit_v(c, tenant, actor, action, target_kind, target, owner, 0, reason);
}

static de_result mod_audit(de_backend_content *c, de_str tenant, i64 actor, const char *action,
                           const char *target_kind, i64 target, de_str reason) {
    return mod_audit_v(c, tenant, actor, action, target_kind, target, 0, 0, reason);
}

static de_result notice(de_backend_content *c, de_str tenant, i64 account, i64 item,
                        const char *kind, de_str reason) {
    const arg args[] = {AI(account), AI(item), AC(kind), AS(reason), AI(now_s(c))};
    /* The item's state and shown version now (call after the state change); a deleted or absent
     * item leaves both NULL (DENG-1260). */
    return tq(c->db,
              "INSERT INTO content_notice(tenant, account_id, item_id, kind, reason, at,"
              " item_state, item_version)"
              " SELECT ?1, ?2, ?3, ?4, ?5, ?6, NULL, NULL WHERE NOT EXISTS"
              " (SELECT 1 FROM content_item WHERE tenant = ?1 AND id = ?3)"
              " UNION ALL"
              " SELECT ?1, ?2, ?3, ?4, ?5, ?6, state,"
              " CASE WHEN listed_version > 0 THEN listed_version ELSE latest END"
              " FROM content_item WHERE tenant = ?1 AND id = ?3",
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
    p->max_item = (i64)(t->d.max_item_bytes ? t->d.max_item_bytes : DEFAULT_ITEM);
    p->max_account = (i64)(t->d.max_account_bytes ? t->d.max_account_bytes : DEFAULT_ACCOUNT);
    p->rating = t->d.rating_hook ? RATE_HOOK : RATE_ANY;
    de_backend_stmt *st = NULL;
    const arg args[] = {AC(t->id)};
    DE_TRY(tstmt(c->db,
                 "SELECT states, review, max_bytes, rating, max_item_bytes, max_account_bytes"
                 " FROM content_type_config WHERE tenant = ?1 AND type = ?2",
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
        if (!de_backend_stmt_column_is_null(st, 4))
            p->max_item = de_backend_stmt_column_i64(st, 4);
        if (!de_backend_stmt_column_is_null(st, 5))
            p->max_account = de_backend_stmt_column_i64(st, 5);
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

/* "deleted_user_content": what a player's deletion does to their shared items (DBE-R43). */
static bool keep_from(const de_backend_json *v, bool *keep) {
    if (!v || de_backend_json_type_of(v) != DE_BACKEND_JSON_STRING)
        return false;
    const de_str s = de_backend_json_string(v);
    if (de_str_eq(s, DE_STR("remove")))
        *keep = false;
    else if (de_str_eq(s, DE_STR("keep")))
        *keep = true;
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
        const de_str key = de_backend_json_key_at(value, i);
        bool keep = false;
        if (de_str_eq(key, DE_STR("deleted_user_content"))) {
            if (!keep_from(de_backend_json_at(value, i), &keep))
                cfg_error(errs, none, "deleted_user_content", "must be \"remove\" or \"keep\"");
        } else if (!de_str_eq(key, DE_STR("types"))) {
            cfg_error(errs, none, NULL, "unknown key (only \"types\" and \"deleted_user_content\")");
        }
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
            } else if (de_str_eq(key, DE_STR("max_item_bytes"))) {
                if (!de_backend_json_i64(v, &n) || n < 1 || n > (i64)DE_BACKEND_CONTENT_ITEM_MAX)
                    cfg_error(errs, id, "max_item_bytes", "must be 1..1073741824");
            } else if (de_str_eq(key, DE_STR("max_account_bytes"))) {
                if (!de_backend_json_i64(v, &n) || n < 1 ||
                    n > (i64)DE_BACKEND_CONTENT_ACCOUNT_MAX)
                    cfg_error(errs, id, "max_account_bytes", "must be 1..17179869184");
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
    DE_TRY(tq(c->db, "DELETE FROM content_privacy_config WHERE tenant = ?1", t, NULL, 0, NULL,
              NULL));
    bool keep = false;
    if (value && keep_from(de_backend_json_get(value, "deleted_user_content"), &keep)) {
        const arg k[] = {AI(keep ? 1 : 0)};
        DE_TRY(tq(c->db,
                  "INSERT INTO content_privacy_config(tenant, keep_published) VALUES(?1,?2)", t,
                  k, 1, NULL, NULL));
    }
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
        i64 max_item = 0, max_account = 0;
        const bool has_item = de_backend_json_i64(de_backend_json_get(tv, "max_item_bytes"),
                                                  &max_item);
        const bool has_account =
            de_backend_json_i64(de_backend_json_get(tv, "max_account_bytes"), &max_account);
        const arg args[] = {AS(de_backend_json_key_at(types, i)),
                            has_states ? AI(states) : ANULL,
                            has_review ? AI(review) : ANULL,
                            has_max ? AI(max) : ANULL,
                            has_rating ? AI(rm) : ANULL,
                            has_item ? AI(max_item) : ANULL,
                            has_account ? AI(max_account) : ANULL};
        DE_TRY(tq(c->db,
                  "INSERT INTO content_type_config(tenant, type, states, review, max_bytes, rating,"
                  " max_item_bytes, max_account_bytes) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
                  t, args, 7, NULL, NULL));
    }
    return DE_OK;
}

static void section_remove(const char *tenant, void *user) {
    de_backend_content *c = user;
    if (tq(c->db, "DELETE FROM content_type_config WHERE tenant = ?1", de_str_from_cstr(tenant),
           NULL, 0, NULL, NULL) != DE_OK)
        de_error_clear();
    if (tq(c->db, "DELETE FROM content_privacy_config WHERE tenant = ?1",
           de_str_from_cstr(tenant), NULL, 0, NULL, NULL) != DE_OK)
        de_error_clear();
}

/* ---------- Tenant config section "hooks" (DBE-R25) ---------- */

static bool publish_default_from(const de_backend_json *v, de_backend_hook_result *out) {
    if (!v || de_backend_json_type_of(v) != DE_BACKEND_JSON_STRING)
        return false;
    const de_str s = de_backend_json_string(v);
    if (de_str_eq(s, DE_STR("allow")))
        *out = DE_BACKEND_HOOK_ALLOW;
    else if (de_str_eq(s, DE_STR("review")))
        *out = DE_BACKEND_HOOK_REVIEW;
    else if (de_str_eq(s, DE_STR("deny")))
        *out = DE_BACKEND_HOOK_DENY;
    else
        return false;
    return true;
}

static bool hook_name_ok(const de_backend_json *v) {
    const de_str s = de_backend_json_string(v);
    return de_backend_json_type_of(v) == DE_BACKEND_JSON_STRING && s.len >= 1 &&
           s.len <= HOOK_NAME_MAX && text_ok(s, HOOK_NAME_MAX, false);
}

static void hooks_validate(const char *tenant, const de_backend_json *value,
                           de_backend_config_errors *errs, void *user) {
    (void)tenant;
    (void)user;
    if (!value)
        return;
    if (!is_object(value)) {
        de_backend_config_error(errs, "hooks", "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        const de_str key = de_backend_json_key_at(value, i);
        const de_backend_json *v = de_backend_json_at(value, i);
        i64 n = 0;
        de_backend_hook_result pd;
        if (de_str_eq(key, DE_STR("timeout_ms"))) {
            if (!de_backend_json_i64(v, &n) || n < 1 || n > (i64)HOOK_TIMEOUT_MAX_MS)
                de_backend_config_error(errs, "hooks.timeout_ms", "must be 1..60000");
        } else if (de_str_eq(key, DE_STR("cpu_ms"))) {
            if (!de_backend_json_i64(v, &n) || n < 1 || n > (i64)HOOK_TIMEOUT_MAX_MS)
                de_backend_config_error(errs, "hooks.cpu_ms", "must be 1..60000");
        } else if (de_str_eq(key, DE_STR("memory_bytes"))) {
            if (!de_backend_json_i64(v, &n) || n < (i64)HOOK_MEMORY_MIN ||
                n > (i64)HOOK_MEMORY_MAX)
                de_backend_config_error(errs, "hooks.memory_bytes", "must be 65536..1073741824");
        } else if (de_str_eq(key, DE_STR("publish_default"))) {
            if (!publish_default_from(v, &pd))
                de_backend_config_error(errs, "hooks.publish_default",
                                        "must be \"allow\", \"review\" or \"deny\"");
        } else if (de_str_eq(key, DE_STR("module"))) {
            if (!hook_name_ok(v))
                de_backend_config_error(errs, "hooks.module", "must be 1..64 bytes of text");
        } else if (de_str_eq(key, DE_STR("session_plugin"))) {
            if (!hook_name_ok(v))
                de_backend_config_error(errs, "hooks.session_plugin",
                                        "must be 1..64 bytes of text");
        } else {
            de_backend_config_error(errs, "hooks", "unknown key");
        }
    }
}

static de_result hooks_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_content *c = user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(c->db, "DELETE FROM content_hook_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    if (!value)
        return DE_OK;
    i64 timeout = 0, memory = 0, cpu = 0;
    de_backend_hook_result pd = DE_BACKEND_HOOK_ALLOW;
    const bool has_t = de_backend_json_i64(de_backend_json_get(value, "timeout_ms"), &timeout);
    const bool has_m = de_backend_json_i64(de_backend_json_get(value, "memory_bytes"), &memory);
    const bool has_c = de_backend_json_i64(de_backend_json_get(value, "cpu_ms"), &cpu);
    const bool has_p = publish_default_from(de_backend_json_get(value, "publish_default"), &pd);
    const de_backend_json *mod = de_backend_json_get(value, "module");
    const de_backend_json *plug = de_backend_json_get(value, "session_plugin");
    const arg args[] = {has_t ? AI(timeout) : ANULL, has_m ? AI(memory) : ANULL,
                        has_p ? AI(pd) : ANULL, mod ? AS(de_backend_json_string(mod)) : ANULL,
                        plug ? AS(de_backend_json_string(plug)) : ANULL,
                        has_c ? AI(cpu) : ANULL};
    return tq(c->db,
              "INSERT INTO content_hook_config(tenant, timeout_ms, memory_bytes, publish_default,"
              " module, session_plugin, cpu_ms) VALUES(?1,?2,?3,?4,?5,?6,?7)",
              t, args, 6, NULL, NULL);
}

static void hooks_remove(const char *tenant, void *user) {
    de_backend_content *c = user;
    if (tq(c->db, "DELETE FROM content_hook_config WHERE tenant = ?1", de_str_from_cstr(tenant),
           NULL, 0, NULL, NULL) != DE_OK)
        de_error_clear();
}

static de_result hook_limits_of(de_backend_content *c, de_str tenant, hook_limits *l) {
    l->timeout_ms = HOOK_TIMEOUT_DEFAULT_MS;
    l->cpu_ms = 0;
    l->memory_bytes = HOOK_MEMORY_DEFAULT;
    l->publish_default = DE_BACKEND_HOOK_ALLOW;
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(c->db,
                 "SELECT timeout_ms, memory_bytes, publish_default, cpu_ms FROM content_hook_config"
                 " WHERE tenant = ?1",
                 tenant, NULL, 0, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        if (!de_backend_stmt_column_is_null(st, 0))
            l->timeout_ms = (u32)de_backend_stmt_column_i64(st, 0);
        if (!de_backend_stmt_column_is_null(st, 1))
            l->memory_bytes = (u64)de_backend_stmt_column_i64(st, 1);
        if (!de_backend_stmt_column_is_null(st, 2))
            l->publish_default = (de_backend_hook_result)de_backend_stmt_column_i64(st, 2);
        if (!de_backend_stmt_column_is_null(st, 3))
            l->cpu_ms = (u32)de_backend_stmt_column_i64(st, 3);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Metadata schema (DBE-R24) ---------- */

const char *de__meta_kind_name(de__mkind k) {
    switch (k) {
    case MK_BOOL: return "boolean";
    case MK_INT: return "integer";
    case MK_NUMBER: return "number";
    default: return "string";
    }
}

#define mkind_name de__meta_kind_name

static const mfield *meta_field(const ctype *t, de_str name) {
    for (u32 i = 0; i < t->meta_count; ++i) {
        if (de_str_eq(name, de_str_from_cstr(t->meta[i].name)))
            return &t->meta[i];
    }
    return NULL;
}

de_result de__meta_derive(const struct de_type_registry *registry, const char *type_name,
                          const char *who, de__meta_field *out, u32 cap, u32 *count,
                          u32 *version) {
    *count = 0;
    const de_type_id id = de_type_find(registry, type_name);
    const de_type_desc *td = de_type_get(registry, id);
    if (!td)
        return DE_FAIL(DE_ERR_NOT_FOUND, "%s: no reflected type '%s'", who, type_name);
    u32 n = 0;
    const de_field_info *f = de_type_fields(registry, id, &n);
    for (u32 i = 0; i < n; ++i) {
        if (!(f[i].flags & DE_FIELD_SERIALIZE))
            continue;
        if (*count >= cap || strlen(f[i].name) > META_NAME_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "%s: '%s' has too many fields or a name over 47 bytes", who,
                           type_name);
        mfield *m = &out[*count];
        memset(m, 0, sizeof *m);
        snprintf(m->name, sizeof m->name, "%s", f[i].name);
        m->flags = f[i].flags;
        switch (f[i].kind) {
        case DE_FK_BOOL: m->kind = MK_BOOL; break;
        case DE_FK_I8: m->kind = MK_INT, m->ranged = true, m->min = -128.0, m->max = 127.0; break;
        case DE_FK_I16:
            m->kind = MK_INT, m->ranged = true, m->min = -32768.0, m->max = 32767.0;
            break;
        case DE_FK_I32:
            m->kind = MK_INT, m->ranged = true, m->min = -2147483648.0, m->max = 2147483647.0;
            break;
        case DE_FK_U8: m->kind = MK_INT, m->ranged = true, m->min = 0.0, m->max = 255.0; break;
        case DE_FK_U16: m->kind = MK_INT, m->ranged = true, m->min = 0.0, m->max = 65535.0; break;
        case DE_FK_U32:
            m->kind = MK_INT, m->ranged = true, m->min = 0.0, m->max = 4294967295.0;
            break;
        case DE_FK_U64: m->kind = MK_INT, m->ranged = true, m->min = 0.0, m->max = 9.2e18; break;
        case DE_FK_I64:
        case DE_FK_ENUM:
        case DE_FK_FLAGS: m->kind = MK_INT; break;
        case DE_FK_F32:
        case DE_FK_F64: m->kind = MK_NUMBER; break;
        case DE_FK_STRING:
            m->kind = MK_STRING;
            m->max_len = f[i].size ? f[i].size - 1u : 0u;
            break;
        default:
            return DE_FAIL(DE_ERR_UNSUPPORTED,
                           "%s: field '%s.%s' is not a bool, number or char[N]", who, type_name,
                           f[i].name);
        }
        if (f[i].attrs.min < f[i].attrs.max && (m->kind == MK_INT || m->kind == MK_NUMBER)) {
            m->ranged = true;
            m->min = f[i].attrs.min;
            m->max = f[i].attrs.max;
        }
        (*count)++;
    }
    *version = td->version ? td->version : 1u;
    return DE_OK;
}

/* Derives the metadata fields of `t` from its reflected struct. */
static de_result derive_schema(ctype *t, const de_backend_content_type_desc *d) {
    if (!d->registry && !d->schema_type)
        return DE_OK;
    if (!d->registry || !d->schema_type)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_content_register_type: registry and schema_type go together");
    DE_TRY(de__meta_derive(d->registry, d->schema_type, "de_backend_content_register_type",
                           t->meta, META_FIELDS_MAX, &t->meta_count, &t->schema_version));
    t->has_schema = true;
    return DE_OK;
}

/* "name:kind;" for every field: what a schema change is compared by. */
static void schema_sig(const ctype *t, char *out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    for (u32 i = 0; i < t->meta_count && n < cap; ++i) {
        const int w = snprintf(out + n, cap - n, "%s:%s;", t->meta[i].name,
                               mkind_name(t->meta[i].kind));
        if (w < 0)
            break;
        n += (size_t)w;
    }
}

/* Every "name:kind;" entry of `old` is in `now`: only fields were added. */
static bool sig_compatible(de_str old, const char *now) {
    size_t at = 0;
    while (at < old.len) {
        size_t end = at;
        while (end < old.len && old.ptr[end] != ';')
            ++end;
        if (end >= old.len)
            return false;
        char entry[META_NAME_MAX + 16];
        const size_t len = end - at + 1;
        if (len >= sizeof entry)
            return false;
        memcpy(entry, old.ptr + at, len);
        entry[len] = '\0';
        /* Match a whole entry: at the start or after a ';'. */
        bool found = false;
        for (const char *p = strstr(now, entry); p; p = strstr(p + 1, entry)) {
            if (p == now || p[-1] == ';') {
                found = true;
                break;
            }
        }
        if (!found)
            return false;
        at = end + 1;
    }
    return true;
}

/* Checks `m` against the schema. On failure names the field and the expected type. */
bool de__meta_valid(const de__meta_field *fields, u32 count, const de_backend_json *m,
                    de_str *field, const char **expected) {
    *field = (de_str){NULL, 0};
    if (!is_object(m)) {
        *expected = "object";
        return false;
    }
    for (u32 i = 0; i < de_backend_json_count(m); ++i) {
        const de_str key = de_backend_json_key_at(m, i);
        const de_backend_json *v = de_backend_json_at(m, i);
        const mfield *f = NULL;
        for (u32 j = 0; j < count && !f; ++j) {
            if (de_str_eq(key, de_str_from_cstr(fields[j].name)))
                f = &fields[j];
        }
        *field = key;
        if (!f) {
            *expected = "no such field";
            return false;
        }
        *expected = mkind_name(f->kind);
        const de_backend_json_type ty = de_backend_json_type_of(v);
        i64 n = 0;
        switch (f->kind) {
        case MK_BOOL:
            if (ty != DE_BACKEND_JSON_TRUE && ty != DE_BACKEND_JSON_FALSE)
                return false;
            break;
        case MK_INT:
            if (!de_backend_json_i64(v, &n) ||
                (f->ranged && ((f64)n < f->min || (f64)n > f->max)))
                return false;
            break;
        case MK_NUMBER: {
            if (ty != DE_BACKEND_JSON_NUMBER)
                return false;
            const f64 x = de_backend_json_number(v);
            if (!isfinite(x) || (f->ranged && (x < f->min || x > f->max)))
                return false;
            break;
        }
        default: {
            const de_str sv = de_backend_json_string(v);
            if (ty != DE_BACKEND_JSON_STRING || sv.len > f->max_len ||
                !text_ok(sv, f->max_len, true))
                return false;
            break;
        }
        }
    }
    *field = (de_str){NULL, 0};
    return true;
}

static bool meta_valid(const ctype *t, const de_backend_json *m, de_str *field,
                       const char **expected) {
    return de__meta_valid(t->meta, t->meta_count, m, field, expected);
}

/* 422 invalid_metadata {"field","expected"} (DBE-R24.AC1). */
static void fail_metadata(de_backend_content *c, de_backend_response *resp, de_str field,
                          const char *expected) {
    de_backend_jw *jw = NULL;
    de_str text = {NULL, 0};
    if (de_backend_jw_create(c->alloc, &jw) == DE_OK) {
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("field"));
        de_backend_jw_string(jw, field);
        de_backend_jw_key(jw, DE_STR("expected"));
        de_backend_jw_cstr(jw, expected);
        de_backend_jw_object_end(jw);
        if (de_backend_jw_text(jw, &text) != DE_OK)
            text = (de_str){NULL, 0};
    }
    de_backend_respond_error(resp, 422, "invalid_metadata",
                             "the metadata does not match the content type's schema", text);
    de_backend_jw_destroy(jw);
    de_error_clear();
}

/* Reads the body's optional "metadata": checks it and writes it as JSON text into `jw`.
 * 0: absent; 1: present and valid (`*text` set, owned by `jw`); -1: answered. */
static int read_metadata(de_backend_content *c, const ctype *t, const de_backend_json *body,
                         de_backend_response *resp, de_backend_jw **jw, de_str *text) {
    const de_backend_json *m = de_backend_json_get(body, "metadata");
    *jw = NULL;
    *text = (de_str){NULL, 0};
    if (!m)
        return 0;
    if (!t || !t->has_schema) {
        fail_metadata(c, resp, (de_str){NULL, 0}, "no metadata (the type has no schema)");
        return -1;
    }
    de_str field;
    const char *expected = NULL;
    if (!meta_valid(t, m, &field, &expected)) {
        fail_metadata(c, resp, field, expected);
        return -1;
    }
    if (de_backend_jw_create(c->alloc, jw) != DE_OK) {
        fail(resp, 503, "out_of_memory", "out of memory");
        return -1;
    }
    de_backend_jw_value(*jw, m);
    if (de_backend_jw_text(*jw, text) != DE_OK || text->len > META_TEXT_MAX) {
        de_backend_jw_destroy(*jw);
        *jw = NULL;
        de_error_clear();
        fail_metadata(c, resp, (de_str){NULL, 0}, "at most 4096 bytes of JSON");
        return -1;
    }
    return 1;
}

static void write_schema(const ctype *t, const policy *pol, de_backend_jw *jw) {
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("type"));
    de_backend_jw_cstr(jw, t->id);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, t->has_schema ? (i64)t->schema_version : 0);
    de_backend_jw_key(jw, DE_STR("schema"));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("$schema"));
    de_backend_jw_cstr(jw, "https://json-schema.org/draft/2020-12/schema");
    de_backend_jw_key(jw, DE_STR("type"));
    de_backend_jw_cstr(jw, "object");
    de_backend_jw_key(jw, DE_STR("additionalProperties"));
    de_backend_jw_bool(jw, false);
    de_backend_jw_key(jw, DE_STR("properties"));
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < t->meta_count; ++i) {
        const mfield *f = &t->meta[i];
        de_backend_jw_key(jw, de_str_from_cstr(f->name));
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("type"));
        de_backend_jw_cstr(jw, mkind_name(f->kind));
        if (f->ranged) {
            de_backend_jw_key(jw, DE_STR("minimum"));
            de_backend_jw_f64(jw, f->min);
            de_backend_jw_key(jw, DE_STR("maximum"));
            de_backend_jw_f64(jw, f->max);
        }
        if (f->kind == MK_STRING) {
            de_backend_jw_key(jw, DE_STR("maxLength"));
            de_backend_jw_i64(jw, f->max_len);
        }
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_object_end(jw);
    de_backend_jw_object_end(jw);
    de_backend_jw_key(jw, DE_STR("filters"));
    de_backend_jw_array_begin(jw);
    for (u32 i = 0; i < t->meta_count; ++i) {
        const mfield *f = &t->meta[i];
        if (!(f->flags & (DE_FIELD_SEARCHABLE | DE_FIELD_FILTER)))
            continue;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("field"));
        de_backend_jw_cstr(jw, f->name);
        de_backend_jw_key(jw, DE_STR("param"));
        char param[META_NAME_MAX + 8];
        snprintf(param, sizeof param, "meta.%s", f->name);
        de_backend_jw_cstr(jw, param);
        de_backend_jw_key(jw, DE_STR("match"));
        de_backend_jw_cstr(jw, (f->flags & DE_FIELD_SEARCHABLE) && f->kind == MK_STRING
                                   ? "search"
                                   : "exact");
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    if (pol) {
        de_backend_jw_key(jw, DE_STR("limits"));
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("max_version_bytes"));
        de_backend_jw_i64(jw, pol->max_bytes);
        de_backend_jw_key(jw, DE_STR("max_item_bytes"));
        de_backend_jw_i64(jw, pol->max_item);
        de_backend_jw_key(jw, DE_STR("max_account_bytes"));
        de_backend_jw_i64(jw, pol->max_account);
        de_backend_jw_key(jw, DE_STR("chunk_bytes_max"));
        de_backend_jw_i64(jw, CHUNK_MAX);
        de_backend_jw_key(jw, DE_STR("states"));
        de_backend_jw_array_begin(jw);
        for (u32 st = 0; st < (u32)DE_BACKEND_LISTING_COUNT_; ++st) {
            if (pol->allowed & (1u << st))
                de_backend_jw_cstr(jw, de_backend_listing_name((de_backend_listing)st));
        }
        de_backend_jw_array_end(jw);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_object_end(jw);
}

/* Rewrites every item's metadata of `t` with the type's migrate_metadata hook. */
static de_result migrate_items(de_backend_content *c, const ctype *t, u32 from_version) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(c->db,
                                 "SELECT id, metadata FROM content_item WHERE type = ?1"
                                 " AND (?2 = '' OR tenant = ?2)",
                                 &st));
    const arg sel[] = {AC(t->id), AC(t->tenant)};
    de_result r = bind_args(st, 1, sel, 2);
    while (r == DE_OK) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        const i64 id = de_backend_stmt_column_i64(st, 0);
        de_backend_jw *jw = NULL;
        r = de_backend_jw_create(c->alloc, &jw);
        if (r != DE_OK)
            break;
        r = t->d.migrate_metadata(from_version, de_backend_stmt_column_text(st, 1), jw,
                                  t->d.user);
        de_str text = {NULL, 0};
        if (r == DE_OK)
            r = de_backend_jw_text(jw, &text);
        de_backend_json_doc *doc = NULL;
        if (r == DE_OK)
            r = de_backend_json_parse(c->alloc, text, 4, &doc, NULL);
        de_str field;
        const char *expected = NULL;
        if (r == DE_OK && (text.len > META_TEXT_MAX ||
                           !meta_valid(t, de_backend_json_doc_root(doc), &field, &expected)))
            r = DE_FAIL(DE_ERR_VERSION_MISMATCH,
                        "de_backend_content_register_type: migrate_metadata wrote metadata that "
                        "does not match '%s'",
                        t->id);
        if (r == DE_OK) {
            const arg upd[] = {AS(text), AI(id)};
            r = q(c->db, "UPDATE content_item SET metadata = ?1 WHERE id = ?2", upd, 2);
        }
        de_backend_json_doc_destroy(doc);
        de_backend_jw_destroy(jw);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* Compares the schema with the one stored for this type (DBE-R24): the first registration
 * stores it; adding fields is compatible; any other change needs migrate_metadata and a
 * higher reflected version, else DE_ERR_VERSION_MISMATCH. */
static de_result schema_sync(de_backend_content *c, const ctype *t) {
    char sig[META_SIG_MAX];
    schema_sig(t, sig, sizeof sig);
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(c->db,
                                 "SELECT version, fields FROM content_schema WHERE tenant = ?1"
                                 " AND type = ?2",
                                 &st));
    const arg key[] = {AC(t->tenant), AC(t->id)};
    de_result r = bind_args(st, 1, key, 2);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    u32 old_version = 0;
    bool same = false, compatible = false;
    if (r == DE_OK && row) {
        old_version = (u32)de_backend_stmt_column_i64(st, 0);
        const de_str old = de_backend_stmt_column_text(st, 1);
        same = de_str_eq(old, de_str_from_cstr(sig));
        compatible = sig_compatible(old, sig);
    }
    de_backend_stmt_finalize(st);
    DE_TRY(r);
    if (row && same)
        return DE_OK;
    if (row && !compatible) {
        if (!t->d.migrate_metadata || t->schema_version <= old_version)
            return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                           "de_backend_content_register_type: '%s' changed its metadata schema "
                           "in a way that needs migrate_metadata and a higher version",
                           t->id);
        DE_TRY(de_backend_db_begin(c->db));
        r = migrate_items(c, t, old_version);
        if (r != DE_OK) {
            de_backend_db_rollback(c->db);
            return r;
        }
    } else {
        DE_TRY(de_backend_db_begin(c->db));
    }
    const arg ins[] = {AC(t->tenant), AC(t->id), AI(t->schema_version), AC(sig)};
    r = q(c->db,
          "INSERT INTO content_schema(tenant, type, version, fields) VALUES(?1,?2,?3,?4)"
          " ON CONFLICT(tenant, type) DO UPDATE SET version = excluded.version,"
          " fields = excluded.fields",
          ins, 4);
    if (r != DE_OK) {
        de_backend_db_rollback(c->db);
        return r;
    }
    return de_backend_db_commit(c->db);
}

/* ---------- Tenant data: export and purge (DBE-R41) ---------- */

typedef struct table_dump {
    const char *key;
    const char *sql;
    const char *cols; /* comma-separated names */
    const char *types; /* one per column: i integer, t text, b blob (base64url), f real */
} table_dump;

/* `args` bind at ?2... (the account, for a player's own export). */
static de_result dump_table(de_backend_content *c, de_backend_db *db, de_str tenant,
                            const arg *args, u32 nargs, de_backend_jw *jw, const table_dump *t) {
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(db, t->sql, tenant, args, nargs, &st));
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
         " listed_version, created_at, updated_at, metadata, pending_version FROM content_item"
         " WHERE tenant = ?1 ORDER BY id",
         "id,type,owner,title,description,tags,state,prev_state,latest,listed_version,created_at,"
         "updated_at,metadata,pending_version",
         "ititttiiiiiiti"},
        {"versions",
         "SELECT item_id, version, hash, size, changelog, published, created_at, collected_at,"
         " CASE WHEN blob = 1 THEN (SELECT b.data FROM content_blob b WHERE b.tenant ="
         " content_version.tenant AND b.hash = content_version.hash) ELSE data END"
         " FROM content_version WHERE tenant = ?1 ORDER BY item_id, version",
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
         "SELECT account_id, reason, banned_by, at, expires_at FROM tenant_ban WHERE tenant = ?1"
         " ORDER BY account_id",
         "account_id,reason,banned_by,at,expires_at", "itiii"},
        {"moderation_audit",
         "SELECT id, at, actor, action, target_kind, target, reason, owner, version"
         " FROM moderation_audit WHERE tenant = ?1 ORDER BY id",
         "id,at,actor,action,target_kind,target,reason,owner,version", "iiittitii"},
        {"warnings",
         "SELECT id, account_id, reason, warned_by, at FROM moderation_warning WHERE tenant = ?1"
         " ORDER BY id",
         "id,account_id,reason,warned_by,at", "iitii"},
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
        DE_TRY(dump_table(c, db, t, NULL, 0, jw, &tables[i]));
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
    DE_TRY(tq(db, "DELETE FROM moderation_warning WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_notice WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_version WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_blob WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_upload_chunk WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_upload WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_item WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_hook_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    DE_TRY(
        tq(db, "DELETE FROM content_privacy_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM content_type_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* ---------- One player's data: export and deletion (DBE-R43, DBE-R44) ---------- */

static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_content *c = user;
    static const table_dump tables[] = {
        {"items",
         "SELECT id, type, title, description, tags, state, latest, listed_version, created_at,"
         " updated_at, metadata, pending_version FROM content_item WHERE tenant = ?1"
         " AND owner = ?2 ORDER BY id",
         "id,type,title,description,tags,state,latest,listed_version,created_at,updated_at,"
         "metadata,pending_version",
         "ittttiiiiiti"},
        {"versions",
         "SELECT v.item_id, v.version, v.hash, v.size, v.changelog, v.published, v.created_at,"
         " CASE WHEN v.blob = 1 THEN (SELECT b.data FROM content_blob b WHERE b.tenant = v.tenant"
         " AND b.hash = v.hash) ELSE v.data END"
         " FROM content_version v JOIN content_item i ON i.id = v.item_id"
         " WHERE v.tenant = ?1 AND i.tenant = ?1 AND i.owner = ?2 ORDER BY v.item_id, v.version",
         "item_id,version,hash,size,changelog,published,created_at,data", "iititiib"},
        {"ratings",
         "SELECT item_id, stars, review, at FROM content_rating WHERE tenant = ?1"
         " AND account_id = ?2 ORDER BY item_id",
         "item_id,stars,review,at", "iiti"},
        {"reports",
         "SELECT id, item_id, version, reason, note, status, created_at FROM moderation_queue"
         " WHERE tenant = ?1 AND reporter = ?2 ORDER BY id",
         "id,item_id,version,reason,note,status,created_at", "iiittti"},
        {"notices",
         "SELECT id, item_id, kind, reason, at FROM content_notice WHERE tenant = ?1"
         " AND account_id = ?2 ORDER BY id",
         "id,item_id,kind,reason,at", "iitti"},
        {"ban",
         "SELECT reason, at, expires_at FROM tenant_ban WHERE tenant = ?1 AND account_id = ?2",
         "reason,at,expires_at", "tii"},
        {"warnings",
         "SELECT id, reason, at FROM moderation_warning WHERE tenant = ?1 AND account_id = ?2"
         " ORDER BY id",
         "id,reason,at", "iti"},
    };
    const arg args[] = {AI(account)};
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(dump_table(c, db, t, args, 1, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

/*
 * Deletes a player's content in one tenant. Their link-shared and public items stay when the
 * tenant's "deleted_user_content" is "keep", with owner 0 ("deleted user"); every other item of
 * theirs goes with its versions, pins, ratings, reports and notices. Their ratings, reviews and
 * notices go; reports they filed stay for the moderators without the reporter or note. A tenant
 * ban and the account's warnings stay on a per-tenant deletion (deleting is no way out of a ban)
 * and go with the whole account. Moderation audit rows (ids only) stay.
 */
static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(account)};
    i64 keep = 0;
    bool found = false;
    DE_TRY(tq(db, "SELECT keep_published FROM content_privacy_config WHERE tenant = ?1", t, NULL,
              0, &keep, &found));
    if (found && keep == 1) {
        const arg k[] = {AI(account), AI(DE_BACKEND_LISTING_LINK_SHARED),
                         AI(DE_BACKEND_LISTING_PUBLIC)};
        DE_TRY(tq(db,
                  "UPDATE content_item SET owner = 0 WHERE tenant = ?1 AND owner = ?2"
                  " AND state IN (?3, ?4)",
                  t, k, 3, NULL, NULL));
    }
    DE_TRY(tq(db,
              "DELETE FROM content_pin WHERE tenant = ?1 AND item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2)",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM content_rating WHERE tenant = ?1 AND (account_id = ?2 OR item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2))",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM moderation_queue WHERE tenant = ?1 AND item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2)",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "UPDATE moderation_queue SET reporter = NULL, note = '' WHERE tenant = ?1"
              " AND reporter = ?2",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM content_notice WHERE tenant = ?1 AND (account_id = ?2 OR item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2))",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM content_upload_chunk WHERE tenant = ?1 AND upload_id IN"
              " (SELECT id FROM content_upload WHERE tenant = ?1 AND (account_id = ?2 OR item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2)))",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM content_upload WHERE tenant = ?1 AND (account_id = ?2 OR item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2))",
              t, a, 1, NULL, NULL));
    DE_TRY(tq(db,
              "DELETE FROM content_version WHERE tenant = ?1 AND item_id IN"
              " (SELECT id FROM content_item WHERE tenant = ?1 AND owner = ?2)",
              t, a, 1, NULL, NULL));
    /* A blob goes with the last version that names it. */
    DE_TRY(tq(db,
              "DELETE FROM content_blob WHERE tenant = ?1 AND NOT EXISTS (SELECT 1 FROM"
              " content_version v WHERE v.tenant = ?1 AND v.hash = content_blob.hash"
              " AND v.blob = 1)",
              t, NULL, 0, NULL, NULL));
    DE_TRY(tq(db, "DELETE FROM content_item WHERE tenant = ?1 AND owner = ?2", t, a, 1, NULL,
              NULL));
    if (whole) {
        DE_TRY(tq(db, "DELETE FROM tenant_ban WHERE tenant = ?1 AND account_id = ?2", t, a, 1,
                  NULL, NULL));
        DE_TRY(tq(db, "DELETE FROM moderation_warning WHERE tenant = ?1 AND account_id = ?2", t,
                  a, 1, NULL, NULL));
    }
    return DE_OK;
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    DE_TRY(tq(db, "UPDATE content_item SET owner = ?3 WHERE tenant = ?1 AND owner = ?2", t, a, 2,
              NULL, NULL));
    DE_TRY(tq(
        db,
        "UPDATE OR IGNORE content_rating SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
        t, a, 2, NULL, NULL));
    DE_TRY(tq(db, "UPDATE moderation_queue SET reporter = ?3 WHERE tenant = ?1 AND reporter = ?2",
              t, a, 2, NULL, NULL));
    DE_TRY(tq(db, "UPDATE content_notice SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              t, a, 2, NULL, NULL));
    DE_TRY(tq(db, "UPDATE content_upload SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              t, a, 2, NULL, NULL));
    DE_TRY(tq(db,
              "UPDATE moderation_warning SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              t, a, 2, NULL, NULL));
    return DE_OK;
}

/* ---------- Bans ---------- */

/* A tenant ban in force now: one without an expiry, or whose expiry is still ahead (DBE-R45.AC5).
 * An expired row stays as the record; it no longer blocks. */
static de_result ban_check(i64 account_id, de_str tenant, de__ban *out, void *user) {
    de_backend_content *c = user;
    const arg args[] = {AI(account_id), AI(now_s(c))};
    i64 exp = 0;
    out->banned = false;
    out->expires_at = 0;
    DE_TRY(tq(c->db,
              "SELECT coalesce(expires_at, 0) FROM tenant_ban WHERE tenant = ?1"
              " AND account_id = ?2 AND (expires_at IS NULL OR expires_at > ?3)",
              tenant, args, 2, &exp, &out->banned));
    if (out->banned)
        out->expires_at = exp;
    return DE_OK;
}

de_result de_backend_content_is_banned(de_backend_content *c, const char *tenant, i64 account_id,
                                       bool *out) {
    if (!c || !tenant || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_is_banned: NULL argument");
    de__ban b = {0};
    DE_TRY(ban_check(account_id, de_str_from_cstr(tenant), &b, c));
    *out = b.banned;
    return DE_OK;
}

/* ---------- Hooks ---------- */

/* ---------- Item lookups for hooks (DENG-1249) ----------
 * The hook worker has no database. A hook's lookups read this snapshot; a ref it does not hold is
 * noted in `misses` (in the worker's copy) and comes back in the call's outcome. run_hook() then
 * answers the misses from the database, in the call's tenant, and runs the hook again. */

_Static_assert(DE__HOOK_LOOKUP_TYPE_MAX == TYPE_ID_MAX, "a lookup key holds any type id");

/* struct de_backend_content_lookups is in backend_internal.h (hook_wire.c carries it). */
typedef struct de_backend_content_lookups lookups;

static bool lookup_key_eq(const de__hook_lookup_key *k, const char *type, i64 id, i64 version) {
    return k->item_id == id && k->version == version && strcmp(k->type, type) == 0;
}

de_backend_item_found de_backend_content_lookup(const de_backend_content_ctx *ctx, const char *type,
                                                i64 item_id, i64 version,
                                                de_backend_item_info *out) {
    de_backend_item_info none;
    if (!out)
        out = &none;
    memset(out, 0, sizeof *out);
    if (!ctx || !ctx->lookups) {
        out->found = DE_BACKEND_ITEM_UNAVAILABLE;
        return out->found;
    }
    /* Keys that no item can have are NOT_FOUND at once: no round trip, no slot. */
    if (!type || item_id <= 0 || version < 0 || strlen(type) > TYPE_ID_MAX)
        return out->found;
    /* The snapshot is the worker's own copy (or this call's, in-process): noting a miss in it
     * changes nothing the server keeps. */
    lookups *l = (lookups *)ctx->lookups;
    for (u32 i = 0; i < l->count; ++i) {
        if (lookup_key_eq(&l->keys[i], type, item_id, version)) {
            *out = l->info[i];
            return out->found;
        }
    }
    if (l->final || l->count >= DE_BACKEND_CONTENT_LOOKUP_MAX) {
        out->found = DE_BACKEND_ITEM_UNAVAILABLE;
        return out->found;
    }
    for (u32 i = 0; i < l->miss_count; ++i) {
        if (lookup_key_eq(&l->misses[i], type, item_id, version)) {
            out->found = DE_BACKEND_ITEM_PENDING;
            return out->found;
        }
    }
    if (l->count + l->miss_count >= DE_BACKEND_CONTENT_LOOKUP_MAX) {
        out->found = DE_BACKEND_ITEM_UNAVAILABLE;
        return out->found;
    }
    de__hook_lookup_key *k = &l->misses[l->miss_count++];
    memset(k, 0, sizeof *k);
    snprintf(k->type, sizeof k->type, "%s", type);
    k->item_id = item_id;
    k->version = version;
    out->found = DE_BACKEND_ITEM_PENDING;
    return out->found;
}

/* One hook call's answer: its result and reasons, or the fault that stopped it (DENG-1043). */
typedef de__hook_outcome hook_run;

/* The allocator a hook gets in ctx->alloc: refuses past the tenant's memory_bytes. */
typedef struct hook_mem {
    de_allocator a;
    const de_allocator *parent;
    u64 used, cap;
    bool refused;
} hook_mem;

static void *hook_mem_alloc(void *user, size_t size, size_t align, u32 tag) {
    hook_mem *m = user;
    if (size > m->cap - m->used) {
        m->refused = true;
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "content hook: over its memory_bytes limit");
        return NULL;
    }
    void *p = DE_ALLOC(m->parent, size, align, tag);
    if (p)
        m->used += size;
    return p;
}

static void *hook_mem_realloc(void *user, void *ptr, size_t old_size, size_t new_size,
                              size_t align, u32 tag) {
    hook_mem *m = user;
    if (new_size > old_size && new_size - old_size > m->cap - m->used) {
        m->refused = true;
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "content hook: over its memory_bytes limit");
        return NULL;
    }
    void *p = DE_REALLOC(m->parent, ptr, old_size, new_size, align, tag);
    if (p) {
        m->used -= ptr ? old_size : 0;
        m->used += new_size;
    }
    return p;
}

static void hook_mem_free(void *user, void *ptr, size_t size) {
    hook_mem *m = user;
    if (!ptr)
        return;
    DE_FREE(m->parent, ptr, size);
    m->used -= size <= m->used ? size : m->used;
}

static de_result hook_limits_of(de_backend_content *c, de_str tenant, hook_limits *l);

/* One call's inputs, as the body sees them: in the worker after fork() (DENG-1043), or here. */
typedef struct hook_call {
    de_backend_content *c;
    de_backend_content_hook_fn fn;
    const de_backend_content_ctx *ctx;
    void *user;
    hook_limits lim;
    /* The body runs in a worker child forked by a lane thread: allocate from the fork-safe heap,
     * not c->alloc, whose lock the poll thread may have held at the fork (DENG-1030). */
    bool in_worker;
} hook_call;

/* Runs the hook with ctx->alloc capped at memory_bytes, and times it with `clock`. In-process,
 * in a forked worker (hook_body) and in a Windows worker (hook_worker.c, DENG-1157). */
void de__hook_exec(const de__hook_spec *spec, u32 timeout_ms, u64 memory_bytes,
                   const de_allocator *parent, de_backend_mono_clock_fn clock, void *clock_user,
                   de__hook_outcome *out) {
    hook_mem mem = {{hook_mem_alloc, hook_mem_realloc, hook_mem_free, NULL}, parent, 0,
                    memory_bytes, false};
    mem.a.user = &mem;
    de_backend_content_ctx x = *spec->ctx;
    lookups *lk = (lookups *)x.lookups;
    if (lk)
        lk->miss_count = 0;
    x.alloc = &mem.a;
    x.timeout_ms = timeout_ms;
    x.memory_bytes = memory_bytes;
    out->reasons.count = 0;
    out->fault = DE__HOOK_FAULT_NONE;
    out->miss_count = 0;
    const u64 t0 = clock ? clock(clock_user) : de_time_now_ns();
    out->result = spec->fn(&x, &out->reasons, spec->user);
    const u64 t1 = clock ? clock(clock_user) : de_time_now_ns();
    if ((u32)out->result > (u32)DE_BACKEND_HOOK_ERROR)
        out->result = DE_BACKEND_HOOK_ERROR;
    if (t1 - t0 > (u64)timeout_ms * 1000000u) {
        out->fault = DE__HOOK_FAULT_TIMEOUT;
        out->result = DE_BACKEND_HOOK_ERROR;
    } else if (mem.refused) {
        out->fault = DE__HOOK_FAULT_MEMORY;
        out->result = DE_BACKEND_HOOK_ERROR;
    }
    if (lk && out->fault == DE__HOOK_FAULT_NONE) {
        out->miss_count = lk->miss_count;
        memcpy(out->misses, lk->misses, sizeof out->misses[0] * lk->miss_count);
    }
}

static void hook_body(void *user, de__hook_outcome *out) {
    const hook_call *k = user;
    de_backend_content *c = k->c;
    const de_allocator *parent = k->in_worker ? de__hook_worker_heap() : NULL;
    const de__hook_spec spec = {k->fn, k->user, k->ctx};
    de__hook_exec(&spec, k->lim.timeout_ms, k->lim.memory_bytes,
                  parent != NULL ? parent : c->alloc, c->hook_clock, c->hook_clock_user, out);
}

static const char *hook_fault_name(de__hook_fault f) {
    switch (f) {
    case DE__HOOK_FAULT_TIMEOUT: return "wall-time limit";
    case DE__HOOK_FAULT_MEMORY: return "memory limit";
    case DE__HOOK_FAULT_CPU: return "CPU-time limit";
    case DE__HOOK_FAULT_CRASH: return "crash";
    case DE__HOOK_FAULT_SANDBOX: return "sandbox setup failure";
    case DE__HOOK_FAULT_BUSY: return "busy hook lane";
    default: return "fault";
    }
}

/* ---------- Hook calls on the tenant's lane (DENG-1030, DBE-R12.AC1) ----------
 * In PROCESS isolation a call is queued on its tenant's lane (hook_lane.c) and the request is
 * parked (de__backend_request_defer). When the call ends, the server runs the handler again
 * from the top; run_hook() then finds the outcome in the resumed wait by the call's fingerprint
 * (a SHA-256 of the hook and every input) and returns it. The handlers write nothing before their
 * hooks, so the rerun is safe; a rerun whose inputs changed (another request moved the item on)
 * has a new fingerprint and simply calls the hook again. A wait keeps the outcomes of the
 * request's earlier calls, so a handler with two hooks (validate, then publish) runs each once. */

#define HOOK_WAIT_MAGIC    0x44454e4731303330ull /* "DENG1030": tells our wait from others */
/* Each hook of a handler (at most two) can take DE_BACKEND_CONTENT_LOOKUP_ROUNDS runs. */
#define HOOK_WAIT_DONE_MAX (2u * DE_BACKEND_CONTENT_LOOKUP_ROUNDS)

typedef struct hook_done {
    u8 fp[32];
    hook_run out;
} hook_done;

typedef struct hook_wait {
    u64 magic;
    de_backend_content *c;
    de__hook_task *task;
    u8 fp[32];
    char tenant[TENANT_ID_MAX + 1];
    char type[TYPE_ID_MAX + 1];
    u32 done_count;
    hook_done done[HOOK_WAIT_DONE_MAX];
} hook_wait;

/* The inputs of one queued call, copied into one block (the request's buffers are gone by the
 * time the lane runs it): the call, its ctx, then the strings and bytes the ctx points at. */
typedef struct hook_owned {
    hook_call k;
    de__hook_spec spec; /* the call as data, for a Windows worker (DENG-1157) */
    de_backend_content_ctx ctx;
    lookups lk; /* the snapshot the call's ctx points at (DENG-1249) */
    size_t size;
} hook_owned;

static void hook_log_fault(de_backend_content *c, const char *tenant, const char *type,
                           const hook_run *out) {
    if (out->fault >= DE__HOOK_FAULT_CPU)
        DE_WARN(c->log_cat, "content hook of tenant %s, type %s: stopped by its %s (signal %d)",
                tenant, type && type[0] ? type : "?", hook_fault_name(out->fault), out->signal);
}

static void hook_wait_add(hook_wait *w, const u8 fp[32], const hook_run *out) {
    if (w->done_count == HOOK_WAIT_DONE_MAX) { /* keep the newest */
        memmove(&w->done[0], &w->done[1], sizeof w->done[0] * (HOOK_WAIT_DONE_MAX - 1));
        w->done_count--;
    }
    memcpy(w->done[w->done_count].fp, fp, 32);
    w->done[w->done_count].out = *out;
    w->done_count++;
}

static bool hook_wait_ready(void *wait, u64 now_ns) {
    (void)now_ns;
    hook_wait *w = wait;
    if (w->task == NULL)
        return true;
    hook_run out;
    if (!de__hook_task_poll(w->task, &out))
        return false;
    de__hook_task_release(w->task);
    w->task = NULL;
    hook_log_fault(w->c, w->tenant, w->type, &out);
    hook_wait_add(w, w->fp, &out);
    return true;
}

static void hook_wait_release(void *wait) {
    hook_wait *w = wait;
    de__hook_task_release(w->task); /* kills the worker of a call nobody waits for */
    DE_FREE(w->c->alloc, w, sizeof *w);
}

static const de__backend_wait_ops k_hook_wait_ops = {hook_wait_ready, hook_wait_release};

static void fp_bytes(de__sha256_ctx *s, const void *p, size_t n) {
    const u64 len = (u64)n;
    de__sha256_update(s, &len, sizeof len);
    if (n)
        de__sha256_update(s, p, n);
}

static void fp_cstr(de__sha256_ctx *s, const char *p) {
    fp_bytes(s, p ? p : "", p ? strlen(p) : 0);
}

static void hook_fingerprint(de_backend_content_hook_fn fn, void *user, bool publish,
                             const de_backend_content_ctx *x, u8 out[32]) {
    de__sha256_ctx s;
    de__sha256_init(&s);
    fp_bytes(&s, &fn, sizeof fn);
    fp_bytes(&s, &user, sizeof user);
    const u8 pb = publish ? 1u : 0u;
    fp_bytes(&s, &pb, 1);
    fp_cstr(&s, x->tenant);
    fp_cstr(&s, x->type);
    const i64 nums[4] = {x->item_id, x->account_id, x->version, (i64)x->target};
    fp_bytes(&s, nums, sizeof nums);
    fp_bytes(&s, x->data.ptr, x->data.len);
    fp_bytes(&s, x->changelog.ptr, x->changelog.len);
    fp_bytes(&s, x->text.ptr, x->text.len);
    fp_bytes(&s, x->metadata.ptr, x->metadata.len);
    fp_bytes(&s, x->title.ptr, x->title.len);
    fp_bytes(&s, x->description.ptr, x->description.len);
    /* The snapshot's answers are inputs too: each run of a lookup round is its own call. */
    const lookups *l = x->lookups;
    const u32 head[2] = {l ? l->count : 0u, l && l->final ? 1u : 0u};
    fp_bytes(&s, head, sizeof head);
    for (u32 i = 0; l && i < l->count; ++i) {
        const de_backend_item_info *n = &l->info[i];
        fp_cstr(&s, l->keys[i].type);
        const i64 v[8] = {l->keys[i].item_id, l->keys[i].version,   (i64)n->found,
                          (i64)n->state,      n->owned ? 1 : 0,     n->owner,
                          n->listed_version,  n->version_ok ? 1 : 0};
        fp_bytes(&s, v, sizeof v);
    }
    de__sha256_final(&s, out);
}

static void hook_owned_free(void *user, void *free_user) {
    de_backend_content *c = free_user;
    hook_owned *o = user;
    DE_FREE(c->alloc, o, o->size);
}

static char *own_bytes(char **at, const void *p, size_t n, bool nul) {
    char *dst = *at;
    if (n)
        memcpy(dst, p, n);
    if (nul)
        dst[n] = '\0';
    *at += n + (nul ? 1 : 0);
    return dst;
}

/* Copies the call into one block. NULL when out of memory. */
static hook_owned *hook_own(de_backend_content *c, const hook_call *k,
                            const de_backend_content_ctx *x) {
    const char *tenant = x->tenant ? x->tenant : "";
    const char *type = x->type ? x->type : "";
    const size_t tl = strlen(tenant), yl = strlen(type);
    const size_t size = sizeof(hook_owned) + tl + 1 + yl + 1 + x->data.len + x->changelog.len +
                        x->text.len + x->metadata.len + x->title.len + x->description.len;
    hook_owned *o = DE_ALLOC(c->alloc, size, DE_ALIGNOF(hook_owned), c->tag);
    if (!o)
        return NULL;
    memset(o, 0, sizeof *o);
    o->size = size;
    o->k = *k;
    o->k.ctx = &o->ctx;
    o->k.in_worker = true;
    o->ctx = *x;
    char *at = (char *)(o + 1);
    o->ctx.tenant = own_bytes(&at, tenant, tl, true);
    o->ctx.type = own_bytes(&at, type, yl, true);
    o->ctx.data.ptr = own_bytes(&at, x->data.ptr, x->data.len, false);
    o->ctx.changelog.ptr = own_bytes(&at, x->changelog.ptr, x->changelog.len, false);
    o->ctx.text.ptr = own_bytes(&at, x->text.ptr, x->text.len, false);
    o->ctx.metadata.ptr = own_bytes(&at, x->metadata.ptr, x->metadata.len, false);
    o->ctx.title.ptr = own_bytes(&at, x->title.ptr, x->title.len, false);
    o->ctx.description.ptr = own_bytes(&at, x->description.ptr, x->description.len, false);
    if (x->lookups) {
        o->lk = *x->lookups;
        o->ctx.lookups = &o->lk;
    }
    o->spec = (de__hook_spec){k->fn, k->user, &o->ctx};
    return o;
}

static void hook_busy(hook_run *out) {
    memset(out, 0, sizeof *out);
    out->result = DE_BACKEND_HOOK_ERROR;
    out->fault = DE__HOOK_FAULT_BUSY;
}

static bool run_hook_once(de_backend_content *c, de_backend_request *req, hook_call *kp,
                          bool publish, hook_run *out);

/* Answers one ref from the database for the caller `x->account_id`, in `x->tenant` only
 * (DENG-1249). Another tenant's item, or an item of another type, is NOT_FOUND. For an item that
 * is neither the caller's nor public, only `found` and `state` are set. False on a database
 * failure. */
static bool lookup_answer(de_backend_content *c, const de_backend_content_ctx *x,
                          const de__hook_lookup_key *key, de_backend_item_info *info) {
    memset(info, 0, sizeof *info);
    const de_str tenant = de_str_from_cstr(x->tenant ? x->tenant : "");
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(key->item_id), AC(key->type)};
    if (tstmt(c->db,
              "SELECT owner, state, listed_version, latest FROM content_item"
              " WHERE tenant = ?1 AND id = ?2 AND type = ?3",
              tenant, args, 2, &st) != DE_OK)
        return false;
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    i64 owner = 0, listed = 0, latest = 0;
    de_backend_listing state = DE_BACKEND_LISTING_DRAFT;
    if (r == DE_OK && row) {
        owner = de_backend_stmt_column_i64(st, 0);
        state = (de_backend_listing)de_backend_stmt_column_i64(st, 1);
        listed = de_backend_stmt_column_i64(st, 2);
        latest = de_backend_stmt_column_i64(st, 3);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK)
        return false;
    if (!row)
        return true; /* NOT_FOUND: unknown id, another tenant's, or another type's */
    info->found = DE_BACKEND_ITEM_FOUND;
    info->state = state;
    info->owned = owner != 0 && owner == x->account_id;
    const bool shared = !info->owned && state == DE_BACKEND_LISTING_LINK_SHARED;
    const bool shown = info->owned || state == DE_BACKEND_LISTING_PUBLIC;
    if (!shown && !shared)
        return true; /* someone else's unlisted item: that it exists and its state, no more */
    if (shown) {
        info->owner = owner;
        info->listed_version = listed;
    }
    if (!info->owned && !shared) {
        /* Other players see only the listed version (DBE-R6). */
        info->version_ok = listed > 0 && (key->version == 0 || key->version == listed);
        info->version_exists = info->version_ok;
        return true;
    }
    /* Owned, or link-shared (DENG-1258): whether the version is stored with its bytes kept. A
     * link-shared item of someone else answers only this flag, nothing else about its versions. */
    bool stored = false;
    if (key->version == 0) {
        stored = latest > 0;
    } else {
        const arg vargs[] = {AI(key->item_id), AI(key->version)};
        if (tstmt(c->db,
                  "SELECT 1 FROM content_version WHERE tenant = ?1 AND item_id = ?2 AND version = ?3"
                  " AND collected_at IS NULL",
                  tenant, vargs, 2, &st) != DE_OK)
            return false;
        const de_result vr = de_backend_stmt_step(st, &stored);
        de_backend_stmt_finalize(st);
        if (vr != DE_OK)
            return false;
    }
    info->version_exists = stored;
    info->version_ok = info->owned && stored;
    return true;
}

/* Adds the answers of a run's misses to the snapshot. False on a database failure. */
static bool lookups_resolve(de_backend_content *c, const de_backend_content_ctx *x, lookups *l,
                            const hook_run *run) {
    const u32 n = run->miss_count < DE_BACKEND_CONTENT_LOOKUP_MAX ? run->miss_count
                                                                  : DE_BACKEND_CONTENT_LOOKUP_MAX;
    for (u32 i = 0; i < n && l->count < DE_BACKEND_CONTENT_LOOKUP_MAX; ++i) {
        de__hook_lookup_key key = run->misses[i];
        key.type[sizeof key.type - 1] = '\0';
        bool known = false;
        for (u32 j = 0; j < l->count && !known; ++j)
            known = lookup_key_eq(&l->keys[j], key.type, key.item_id, key.version);
        if (known || key.item_id <= 0 || key.version < 0)
            continue;
        if (!lookup_answer(c, x, &key, &l->info[l->count])) {
            de_error_clear();
            return false;
        }
        l->keys[l->count++] = key;
    }
    return true;
}

/* Runs one hook under the tenant's limits (DBE-R25). With no hook, the answer is ALLOW, or
 * the tenant's publish_default when `publish` is set (DBE-R25.AC3). A run past timeout_ms is
 * refused (hook_timeout); so is one that asked for more than memory_bytes. In PROCESS isolation
 * (DENG-1043, DBE-R25.AC2) the hook runs in a sandboxed worker that is killed at the limits, on
 * the tenant's own lane (DENG-1030, DBE-R12.AC1).
 * Returns true with `out` filled. Returns false when the call went to the lane and `req` is
 * parked: the handler frees what it holds and returns; the server runs it again when the call
 * ends, and this call then returns its outcome. With `req` NULL the call runs here, blocking. */
static bool run_hook(de_backend_content *c, de_backend_request *req,
                     de_backend_content_hook_fn fn, const de_backend_content_ctx *ctx, void *user,
                     bool publish, hook_run *out) {
    memset(out, 0, sizeof *out);
    out->result = DE_BACKEND_HOOK_ALLOW;
    if (!fn && !publish)
        return true;
    hook_call k = {c, fn, ctx, user, {0}, false};
    if (hook_limits_of(c, de_str_from_cstr(ctx->tenant), &k.lim) != DE_OK) {
        de_error_clear();
        out->result = DE_BACKEND_HOOK_ERROR;
        return true;
    }
    if (!fn) {
        out->result = k.lim.publish_default;
        return true;
    }
    /* Lookup rounds (DENG-1249): a run that noted refs its snapshot did not answer gets them
     * answered from the database and runs again; its own result is never used. */
    lookups *l = DE_ALLOC(c->alloc, sizeof *l, DE_ALIGNOF(lookups), c->tag);
    if (!l) {
        hook_busy(out);
        return true;
    }
    memset(l, 0, sizeof *l);
    de_backend_content_ctx x = *ctx;
    x.lookups = l;
    k.ctx = &x;
    bool answered = true;
    for (u32 round = 0;; ++round) {
        l->final = round + 1 >= DE_BACKEND_CONTENT_LOOKUP_ROUNDS;
        l->miss_count = 0;
        if (!run_hook_once(c, req, &k, publish, out)) {
            answered = false; /* parked: the handler runs again and replays the rounds */
            break;
        }
        if (out->fault != DE__HOOK_FAULT_NONE || out->miss_count == 0)
            break;
        const u32 before = l->count;
        if (!lookups_resolve(c, &x, l, out) || l->count == before) {
            memset(out, 0, sizeof *out); /* a database failure: refuse, retryable (503) */
            out->result = DE_BACKEND_HOOK_ERROR;
            break;
        }
    }
    if (out->fault == DE__HOOK_FAULT_NONE && out->miss_count != 0) {
        /* Cannot happen (the last run notes nothing); never let a PENDING run's result count. */
        out->result = DE_BACKEND_HOOK_ERROR;
    }
    DE_FREE(c->alloc, l, sizeof *l);
    return answered;
}

/* One run of a hook call `k` (its ctx carries the snapshot), as run_hook() describes. */
static bool run_hook_once(de_backend_content *c, de_backend_request *req, hook_call *kp,
                          bool publish, hook_run *out) {
    hook_call k = *kp;
    const de_backend_content_ctx *ctx = k.ctx;
    de_backend_content_hook_fn fn = k.fn;
    void *user = k.user;
    if (!c->hook_process) {
        hook_body(&k, out);
        return true;
    }
    const u32 cpu_ms = k.lim.cpu_ms ? k.lim.cpu_ms : k.lim.timeout_ms;
    if (!req) {
        const de__hook_spec spec = {fn, user, ctx};
        const de__hook_job job = {ctx->tenant, k.lim.timeout_ms, cpu_ms, k.lim.memory_bytes,
                                  hook_body, &k, NULL, NULL, &spec};
        de__hook_worker_run(&job, out);
        hook_log_fault(c, ctx->tenant, ctx->type, out);
        return true;
    }
    u8 fp[32];
    hook_fingerprint(fn, user, publish, ctx, fp);
    hook_wait *prev = de__backend_request_wait(req);
    if (prev && prev->magic != HOOK_WAIT_MAGIC)
        prev = NULL;
    if (prev) {
        for (u32 i = 0; i < prev->done_count; ++i) {
            if (memcmp(prev->done[i].fp, fp, 32) == 0) {
                *out = prev->done[i].out;
                return true;
            }
        }
    }
    if (!c->lanes && de__hook_lanes_create(c->alloc, c->tag, &c->lanes) != DE_OK) {
        de_error_clear();
        hook_busy(out);
        return true;
    }
    hook_owned *o = hook_own(c, &k, ctx);
    if (!o) {
        hook_busy(out);
        return true;
    }
    const de__hook_job job = {o->ctx.tenant, k.lim.timeout_ms, cpu_ms, k.lim.memory_bytes,
                              hook_body, &o->k, NULL, NULL, &o->spec};
    de__hook_task *task = de__hook_lanes_submit(c->lanes, &job, hook_owned_free, c);
    if (!task) {
        hook_owned_free(o, c);
        hook_busy(out);
        return true;
    }
    hook_wait *w = DE_ALLOC(c->alloc, sizeof *w, DE_ALIGNOF(hook_wait), c->tag);
    if (!w) {
        de__hook_task_release(task);
        hook_busy(out);
        return true;
    }
    memset(w, 0, sizeof *w);
    w->magic = HOOK_WAIT_MAGIC;
    w->c = c;
    w->task = task;
    memcpy(w->fp, fp, sizeof fp);
    snprintf(w->tenant, sizeof w->tenant, "%s", ctx->tenant ? ctx->tenant : "");
    snprintf(w->type, sizeof w->type, "%s", ctx->type ? ctx->type : "");
    if (prev) {
        w->done_count = prev->done_count;
        memcpy(w->done, prev->done, sizeof w->done);
    }
    de__backend_request_defer(req, &k_hook_wait_ops, w, c);
    return false;
}

/* Answers a refused hook: 503 for an error, else `status` `code` with {"reasons":[...]}. */
static void fail_hook(de_backend_content *c, de_backend_response *resp, const hook_run *h,
                      u16 status, const char *code, const char *msg) {
    if (h->fault == DE__HOOK_FAULT_TIMEOUT) {
        fail(resp, 503, "hook_timeout", "the game's content hook ran past its time limit");
        return;
    }
    if (h->fault == DE__HOOK_FAULT_CPU) {
        fail(resp, 503, "hook_timeout", "the game's content hook ran past its CPU time limit");
        return;
    }
    if (h->fault == DE__HOOK_FAULT_MEMORY) {
        fail(resp, 503, "hook_memory_limit", "the game's content hook ran past its memory limit");
        return;
    }
    if (h->fault == DE__HOOK_FAULT_CRASH) {
        fail(resp, 503, "hook_failed", "the game's content hook crashed");
        return;
    }
    if (h->fault == DE__HOOK_FAULT_BUSY) {
        /* The tenant's own hook calls fill its lane (DENG-1030): try again soon. */
        fail(resp, 503, "hook_busy", "the game's content hooks are busy; try again");
        de_backend_response_header(resp, "Retry-After", "1");
        return;
    }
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

/* ---------- Shared with profiles (DENG-950, DBE-R3) ---------- */

bool de__content_filter_text(de_backend_content *c, de_backend_request *req,
                             de_backend_content_hook_fn fn, void *user, const char *tenant,
                             i64 account, de_str text, de_backend_response *resp, const char *code,
                             const char *msg, bool *deferred) {
    *deferred = false;
    if (!fn)
        return true;
    de_backend_content_ctx x;
    memset(&x, 0, sizeof x);
    x.tenant = tenant;
    x.type = "";
    x.account_id = account;
    x.text = text;
    x.metadata = DE_STR("{}");
    hook_run h;
    if (!run_hook(c, req, fn, &x, user, false, &h)) {
        *deferred = true;
        return false;
    }
    if (h.result == DE_BACKEND_HOOK_ALLOW)
        return true;
    fail_hook(c, resp, &h, 422, code, msg);
    return false;
}

de_result de__content_item_brief(de_backend_content *c, de_str tenant, i64 id, bool *found,
                                 i64 *owner, char type[33], de_backend_listing *state) {
    *found = false;
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id)};
    DE_TRY(tstmt(c->db, "SELECT owner, type, state FROM content_item WHERE tenant = ?1 AND id = ?2",
                 tenant, args, 1, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        *found = true;
        *owner = de_backend_stmt_column_i64(st, 0);
        const de_str t = de_backend_stmt_column_text(st, 1);
        if (!to_cstr(t, type, 33))
            type[0] = '\0';
        *state = (de_backend_listing)de_backend_stmt_column_i64(st, 2);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Items ---------- */

typedef struct reqctx {
    de_backend_content *c;
    de_str tenant;
    char tenant_c[TENANT_ID_MAX + 1];
    i64 caller;
} reqctx;

typedef struct item {
    i64 id, owner, latest, listed, pending; /* pending: a version in review, 0 = none */
    de_backend_listing state, prev_state;
    char type[TYPE_ID_MAX + 1];
    char share[32];
    char metadata[META_TEXT_MAX + 1];
    char title[TITLE_MAX + 1]; /* for the hook ctx (DENG-1250) */
    char description[DESCRIPTION_MAX + 1];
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
              "SELECT id, owner, latest, listed_version, state, prev_state, type, share_code,"
              " metadata, title, description, pending_version FROM content_item"
              " WHERE tenant = ?1 AND id = ?2",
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
        if (!to_cstr(de_backend_stmt_column_text(st, 8), it->metadata, sizeof it->metadata))
            snprintf(it->metadata, sizeof it->metadata, "{}");
        (void)to_cstr(de_backend_stmt_column_text(st, 9), it->title, sizeof it->title);
        (void)to_cstr(de_backend_stmt_column_text(st, 10), it->description, sizeof it->description);
        it->pending = de_backend_stmt_column_i64(st, 11);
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

#define ITEM_COLUMNS                                                                               \
    "SELECT i.id, i.type, i.owner, i.title, i.description, i.tags, i.state, i.latest,"           \
    " i.listed_version, i.share_code, i.created_at, i.updated_at,"                               \
    " coalesce((SELECT avg(r.stars) FROM content_rating r WHERE r.item_id = i.id), 0),"          \
    " (SELECT count(*) FROM content_rating r WHERE r.item_id = i.id), i.metadata,"               \
    " i.pending_version"
#define ITEM_SELECT ITEM_COLUMNS " FROM content_item i"
/* sort=top orders by an integer score (the average in millionths), then the rating count, then
 * the id, all descending; the cursor holds those three keys (DBE-R28.AC1). */
#define RATING_SCORE                                                                               \
    "(SELECT coalesce(sum(r.stars) * 1000000 / count(*), 0) FROM content_rating r"                \
    " WHERE r.item_id = i.id)"
#define RATING_COUNT "(SELECT count(*) FROM content_rating r WHERE r.item_id = i.id)"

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
static void write_item(de_backend_jw *jw, de_backend_stmt *st, i64 caller,
                       const de_allocator *alloc) {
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
        /* The version waiting in review while "version" stays listed; 0 = none (DENG-1261). */
        de_backend_jw_key(jw, DE_STR("pending_version"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 15));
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
    /* The metadata was written canonical by read_metadata (DBE-R24). */
    de_backend_json_doc *doc = NULL;
    de_backend_jw_key(jw, DE_STR("metadata"));
    if (de_backend_json_parse(alloc, de_backend_stmt_column_text(st, 14), 4, &doc, NULL) == DE_OK)
        de_backend_jw_value(jw, de_backend_json_doc_root(doc));
    else {
        de_error_clear();
        de_backend_jw_object_begin(jw);
        de_backend_jw_object_end(jw);
    }
    de_backend_json_doc_destroy(doc);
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
    write_item(de_backend_respond_writer(resp, status), st, rc->caller, rc->c->alloc);
    de_backend_stmt_finalize(st);
}

/* Writes up to `limit` rows of `st` (ITEM_SELECT, with LIMIT limit + 1) as {"items": [...],
 * "next_cursor"}. `top`: column 16 is RATING_SCORE and the cursor has three keys. */
static void respond_items(reqctx *rc, de_backend_response *resp, de_backend_stmt *st, u32 limit,
                          bool top) {
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("items"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last[3] = {0, 0, 0};
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc->c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == limit) {
            more = true;
            break;
        }
        ++n;
        if (top) {
            last[0] = de_backend_stmt_column_i64(st, 16);
            last[1] = de_backend_stmt_column_i64(st, 13);
            last[2] = de_backend_stmt_column_i64(st, 0);
        } else {
            last[0] = de_backend_stmt_column_i64(st, 0);
        }
        write_item(jw, st, rc->caller, rc->c->alloc);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, last, top ? 3 : 1);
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
    if (!KNOWN_FIELDS(rc.c, body, resp, "type", "title", "description", "tags", "metadata"))
        return;
    de_str type;
    bool has_type = false;
    if (!is_object(body) || !get_str(body, "type", &type, &has_type) || !has_type ||
        !valid_type_id(type)) {
        fail(resp, 400, "invalid_type", "type must name a content type");
        return;
    }
    const ctype *t = find_type(rc.c, rc.tenant, type);
    if (!t) {
        fail(resp, 422, "unknown_type", "this game has no such content type");
        return;
    }
    item_fields f;
    if (!read_fields(body, true, resp, &f))
        return;
    de_backend_jw *mjw = NULL;
    de_str meta = {NULL, 0};
    if (read_metadata(rc.c, t, body, resp, &mjw, &meta) < 0)
        return;
    if (!meta.len)
        meta = DE_STR("{}");
    u8 raw[SHARE_BYTES];
    char share[32];
    if (de__backend_random(raw, sizeof raw) != DE_OK) {
        de_backend_jw_destroy(mjw);
        fail_db(rc.c, resp, false);
        return;
    }
    share[de__b64url_encode(raw, sizeof raw, share)] = '\0';
    const i64 now = now_s(rc.c);
    const arg args[] = {AS(type),          AI(rc.caller), AS(f.title), AS(f.description),
                        AC(f.tags),        AI(DE_BACKEND_LISTING_DRAFT), AC(share), AI(now),
                        AS(meta)};
    const de_result ins =
        tq(rc.c->db,
           "INSERT INTO content_item(tenant, type, owner, title, description, tags, state,"
           " share_code, created_at, updated_at, metadata)"
           " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?9,?10)",
           rc.tenant, args, 9, NULL, NULL);
    de_backend_jw_destroy(mjw);
    if (ins != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_item(&rc, resp, 201, de_backend_db_last_insert_id(rc.c->db));
}

/* One meta.<field> filter of browse: mode 0 unused, 1 text equal, 2 text contains (case
 * folded), 3 number equal. */
typedef struct browse_filter {
    char path[META_NAME_MAX + 3];
    de_str value;
    i64 mode;
} browse_filter;

#define BROWSE_FILTERS                                                                             \
                " AND (?8 = 0 OR (?8 = 1 AND CAST(json_extract(i.metadata, ?6) AS TEXT) = ?7)"\
                " OR (?8 = 2 AND instr(lower(CAST(json_extract(i.metadata, ?6) AS TEXT)),"\
                " lower(?7)) > 0) OR (?8 = 3 AND json_extract(i.metadata, ?6) = CAST(?7 AS REAL)))"\
                " AND (?11 = 0 OR (?11 = 1 AND CAST(json_extract(i.metadata, ?9) AS TEXT) = ?10)"\
                " OR (?11 = 2 AND instr(lower(CAST(json_extract(i.metadata, ?9) AS TEXT)),"\
                " lower(?10)) > 0) OR (?11 = 3 AND json_extract(i.metadata, ?9) = CAST(?10 AS REAL)))"\
                " AND (?14 = 0 OR (?14 = 1 AND CAST(json_extract(i.metadata, ?12) AS TEXT) = ?13)"\
                " OR (?14 = 2 AND instr(lower(CAST(json_extract(i.metadata, ?12) AS TEXT)),"\
                " lower(?13)) > 0) OR (?14 = 3 AND json_extract(i.metadata, ?12) = CAST(?13 AS REAL)))"\
                " AND (?17 = 0 OR (?17 = 1 AND CAST(json_extract(i.metadata, ?15) AS TEXT) = ?16)"\
                " OR (?17 = 2 AND instr(lower(CAST(json_extract(i.metadata, ?15) AS TEXT)),"\
                " lower(?16)) > 0) OR (?17 = 3 AND json_extract(i.metadata, ?15) = CAST(?16 AS REAL)))"

/* Text search of browse (DENG-1255): ?21 is a title substring (case folded), ?22..?25 are up to
 * four tokens of `q`; each token must occur in the title, description or tags. An empty value
 * disables its clause. Every value is a bound parameter. */
#define SEARCH_HAY "lower(i.title || ' ' || i.description || ' ' || replace(i.tags, ',', ' '))"
#define BROWSE_SEARCH                                                                              \
    " AND (?21 = '' OR instr(lower(i.title), lower(?21)) > 0)"                                     \
    " AND (?22 = '' OR instr(" SEARCH_HAY ", lower(?22)) > 0)"                                     \
    " AND (?23 = '' OR instr(" SEARCH_HAY ", lower(?23)) > 0)"                                     \
    " AND (?24 = '' OR instr(" SEARCH_HAY ", lower(?24)) > 0)"                                     \
    " AND (?25 = '' OR instr(" SEARCH_HAY ", lower(?25)) > 0)"

#define SEARCH_TOKENS 4u

/* Reads `title` and `q`. Answers 400 invalid_filter for a value over 256 bytes or a q with more
 * than four words. */
static bool read_search(de_backend_request *req, de_backend_response *resp, de_str *title,
                        de_str *tok) {
    *title = de_backend_request_query(req, "title");
    const de_str q = de_backend_request_query(req, "q");
    for (u32 k = 0; k < SEARCH_TOKENS; ++k)
        tok[k] = DE_STR("");
    if (title->len > FILTER_VALUE_MAX || q.len > FILTER_VALUE_MAX) {
        fail(resp, 400, "invalid_filter", "title and q are at most 256 bytes");
        return false;
    }
    u32 n = 0;
    size_t i = 0;
    while (i < q.len) {
        while (i < q.len && (q.ptr[i] == ' ' || q.ptr[i] == '\t'))
            ++i;
        const size_t b = i;
        while (i < q.len && q.ptr[i] != ' ' && q.ptr[i] != '\t')
            ++i;
        if (i > b) {
            if (n >= SEARCH_TOKENS) {
                fail(resp, 400, "invalid_filter", "q has at most 4 words");
                return false;
            }
            tok[n++] = (de_str){q.ptr + b, i - b};
        }
    }
    return true;
}

static bool read_filters(reqctx *rc, de_backend_request *req, de_backend_response *resp,
                         de_str type, browse_filter *flt) {
    memset(flt, 0, sizeof *flt * FILTERS_MAX);
    for (u32 k = 0; k < FILTERS_MAX; ++k) {
        flt[k].value = DE_STR("");
        snprintf(flt[k].path, sizeof flt[k].path, "$"); /* unused slots still parse */
    }
    const ctype *t = NULL;
    u32 used = 0;
    de_str name, value;
    for (u32 i = 0; de_backend_request_query_at(req, i, &name, &value); ++i) {
        if (name.len < 5 || memcmp(name.ptr, "meta.", 5) != 0)
            continue;
        if (!type.len) {
            fail(resp, 400, "invalid_filter", "a meta. filter needs type");
            return false;
        }
        if (!t)
            t = find_type(rc->c, rc->tenant, type);
        const mfield *f =
            t ? meta_field(t, (de_str){name.ptr + 5, name.len - 5}) : NULL;
        if (!f || !(f->flags & (DE_FIELD_SEARCHABLE | DE_FIELD_FILTER))) {
            fail(resp, 400, "invalid_filter", "the type has no such searchable field");
            return false;
        }
        if (used >= FILTERS_MAX || value.len > FILTER_VALUE_MAX) {
            fail(resp, 400, "invalid_filter", "at most 4 filters of at most 256 bytes");
            return false;
        }
        browse_filter *b = &flt[used++];
        snprintf(b->path, sizeof b->path, "$.%s", f->name);
        b->value = value;
        if (f->kind == MK_STRING) {
            b->mode = (f->flags & DE_FIELD_SEARCHABLE) ? 2 : 1;
        } else if (f->kind == MK_BOOL) {
            if (!de_str_eq(value, DE_STR("true")) && !de_str_eq(value, DE_STR("false"))) {
                fail(resp, 400, "invalid_filter", "a boolean filter is true or false");
                return false;
            }
            b->value = de_str_eq(value, DE_STR("true")) ? DE_STR("1") : DE_STR("0");
            b->mode = 3;
        } else {
            char num[64];
            char *end = NULL;
            if (!value.len || value.len >= sizeof num) {
                fail(resp, 400, "invalid_filter", "a number filter needs a number");
                return false;
            }
            memcpy(num, value.ptr, value.len);
            num[value.len] = '\0';
            const f64 x = strtod(num, &end);
            if (*end != '\0' || !isfinite(x)) {
                fail(resp, 400, "invalid_filter", "a number filter needs a number");
                return false;
            }
            b->mode = 3;
        }
    }
    return true;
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
    /* meta.<field> filters, for the type's searchable and filter fields (DBE-R24.AC2). */
    browse_filter flt[FILTERS_MAX];
    if (!read_filters(&rc, req, resp, type, flt))
        return;
    de_str title, tok[SEARCH_TOKENS];
    if (!read_search(req, resp, &title, tok))
        return;
    de_backend_page pg;
    if (!list_page(req, resp, top ? 3 : 1, &pg))
        return;
    /* Public items only: a link-shared item never appears here (DBE-R6.AC1). */
    const arg args[] = {AS(type),
                        AI(DE_BACKEND_LISTING_PUBLIC),
                        AI(top ? pg.keys[2] : pg.keys[0]),
                        AI((i64)pg.limit + 1),
                        AC(flt[0].path),
                        AS(flt[0].value),
                        AI(flt[0].mode),
                        AC(flt[1].path),
                        AS(flt[1].value),
                        AI(flt[1].mode),
                        AC(flt[2].path),
                        AS(flt[2].value),
                        AI(flt[2].mode),
                        AC(flt[3].path),
                        AS(flt[3].value),
                        AI(flt[3].mode),
                        AI(pg.has_cursor ? 1 : 0),
                        AI(pg.keys[0]),
                        AI(pg.keys[1]),
                        AS(title),
                        AS(tok[0]),
                        AS(tok[1]),
                        AS(tok[2]),
                        AS(tok[3])};
    de_backend_stmt *st = NULL;
    const de_result r =
        top ? tstmt(rc.c->db,
                    ITEM_COLUMNS ", " RATING_SCORE " FROM content_item i"
                    " WHERE i.tenant = ?1 AND (?2 = '' OR i.type = ?2) AND i.state = ?3"
                    " AND i.listed_version > 0" BROWSE_FILTERS BROWSE_SEARCH
                    " AND (?18 = 0 OR (" RATING_SCORE ", " RATING_COUNT ", i.id) < (?19, ?20, ?4))"
                    " ORDER BY 16 DESC, 14 DESC, i.id DESC LIMIT ?5",
                    rc.tenant, args, 24, &st)
            : tstmt(rc.c->db,
                    ITEM_SELECT " WHERE i.tenant = ?1 AND (?2 = '' OR i.type = ?2)"
                                " AND i.state = ?3 AND i.listed_version > 0 AND i.id < ?4"
                                BROWSE_FILTERS BROWSE_SEARCH " ORDER BY i.id DESC LIMIT ?5",
                    rc.tenant, args, 24, &st); /* ?18..?20 are for top only */
    if (r != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_items(&rc, resp, st, pg.limit, top);
}

static void h_mine(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    de_backend_page pg;
    if (!list_page(req, resp, 1, &pg))
        return;
    const arg args[] = {AI(rc.caller), AI(pg.keys[0]), AI((i64)pg.limit + 1)};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              ITEM_SELECT " WHERE i.tenant = ?1 AND i.owner = ?2 AND i.id < ?3"
                          " ORDER BY i.id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    respond_items(&rc, resp, st, pg.limit, false);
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
    if (!KNOWN_FIELDS(rc.c, body, resp, "title", "description", "tags", "metadata"))
        return;
    item_fields f;
    if (!is_object(body)) {
        fail(resp, 400, "invalid_body", "the body must be an object");
        return;
    }
    if (!read_fields(body, false, resp, &f))
        return;
    de_backend_jw *mjw = NULL;
    de_str meta = {NULL, 0};
    const int has_meta =
        read_metadata(rc.c, find_type(rc.c, rc.tenant, de_str_from_cstr(it.type)), body, resp,
                      &mjw, &meta);
    if (has_meta < 0)
        return;
    const arg args[] = {AI(it.id),
                        AI(f.has_title),
                        AS(f.title),
                        AI(f.has_description),
                        AS(f.description),
                        AI(f.has_tags),
                        AC(f.tags),
                        AI(now_s(rc.c)),
                        AI(has_meta > 0),
                        AS(meta)};
    const de_result upd =
        tq(rc.c->db,
           "UPDATE content_item SET title = CASE WHEN ?3 THEN ?4 ELSE title END,"
           " description = CASE WHEN ?5 THEN ?6 ELSE description END,"
           " tags = CASE WHEN ?7 THEN ?8 ELSE tags END, updated_at = ?9,"
           " metadata = CASE WHEN ?10 THEN ?11 ELSE metadata END"
           " WHERE tenant = ?1 AND id = ?2",
           rc.tenant, args, 10, NULL, NULL);
    de_backend_jw_destroy(mjw);
    if (upd != DE_OK) {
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
    x->metadata = de_str_from_cstr(it->metadata);
    x->title = de_str_from_cstr(it->title);
    x->description = de_str_from_cstr(it->description);
}

static void sha256_hex(const void *data, size_t size, char hex[65]) {
    static const char k_hex[] = "0123456789abcdef";
    u8 digest[32];
    de__sha256(data, size, digest);
    for (u32 i = 0; i < 32; ++i) {
        hex[2 * i] = k_hex[digest[i] >> 4];
        hex[2 * i + 1] = k_hex[digest[i] & 15];
    }
    hex[64] = '\0';
}

static void fail_limit(de_backend_content *c, de_backend_response *resp, const char *code,
                       const char *msg, i64 limit, i64 used, i64 size) {
    char details[160];
    const int n = snprintf(details, sizeof details, "{\"limit\":%lld,\"used\":%lld,\"size\":%lld}",
                           (long long)limit, (long long)used, (long long)size);
    (void)c;
    de_backend_respond_error(resp, 413, code, msg,
                             (de_str){details, n > 0 ? (size_t)n : 0});
}

/* Checks the limits of `pol` for `size` more bytes on item `it` (DBE-R4): the blob, the item's
 * kept versions and open uploads, and the owner's kept versions and open uploads of the type.
 * Upload `except` (0: none) is the one being completed and is not counted. False: answered 413
 * (or 500). Nothing is stored before this passes (DBE-R4.AC2). */
static bool check_limits(reqctx *rc, de_backend_response *resp, const item *it,
                         const policy *pol, i64 size, i64 except) {
    if (size > (i64)pol->max_bytes) {
        fail_limit(rc->c, resp, "version_too_large", "the version is larger than this type allows",
                   pol->max_bytes, 0, size);
        return false;
    }
    const i64 now = now_s(rc->c);
    i64 kept = 0, open = 0;
    const arg a_item[] = {AI(it->id)};
    const arg a_open[] = {AI(it->id), AI(now), AI(except)};
    if (tq(rc->c->db,
           "SELECT coalesce(sum(size), 0) FROM content_version WHERE tenant = ?1 AND item_id = ?2"
           " AND (data IS NOT NULL OR blob = 1)",
           rc->tenant, a_item, 1, &kept, NULL) != DE_OK ||
        tq(rc->c->db,
           "SELECT coalesce(sum(size), 0) FROM content_upload WHERE tenant = ?1 AND item_id = ?2"
           " AND expires_at > ?3 AND id <> ?4",
           rc->tenant, a_open, 3, &open, NULL) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    if (kept + open + size > pol->max_item) {
        fail_limit(rc->c, resp, "item_limit_exceeded",
                   "the item would hold more bytes than this type allows", pol->max_item,
                   kept + open, size);
        return false;
    }
    const arg a_acct[] = {AI(it->owner), AC(it->type)};
    const arg a_aopen[] = {AI(it->owner), AC(it->type), AI(now), AI(except)};
    if (tq(rc->c->db,
           "SELECT coalesce(sum(v.size), 0) FROM content_version v JOIN content_item i"
           " ON i.id = v.item_id WHERE v.tenant = ?1 AND i.tenant = ?1 AND i.owner = ?2"
           " AND i.type = ?3 AND (v.data IS NOT NULL OR v.blob = 1)",
           rc->tenant, a_acct, 2, &kept, NULL) != DE_OK ||
        tq(rc->c->db,
           "SELECT coalesce(sum(size), 0) FROM content_upload WHERE tenant = ?1"
           " AND account_id = ?2 AND type = ?3 AND expires_at > ?4 AND id <> ?5",
           rc->tenant, a_aopen, 4, &open, NULL) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    if (kept + open + size > pol->max_account) {
        fail_limit(rc->c, resp, "account_limit_exceeded",
                   "the account would hold more bytes of this type than allowed",
                   pol->max_account, kept + open, size);
        return false;
    }
    return true;
}

/* Stores an accepted version: its bytes once per tenant under their SHA-256, the version row,
 * the item's latest version and metadata, and deletes upload `upload` (0: none), all in one
 * transaction. False: answered 500. */
static bool store_version(reqctx *rc, de_backend_response *resp, const item *it, de_str data,
                          de_str changelog, const char *hex, i64 upload, i64 *version) {
    char key[160], rel[96];
    snprintf(rel, sizeof rel, "content/sha256/%s", hex);
    if (de_backend_tenant_blob_path(rc->tenant, de_str_from_cstr(rel), key, sizeof key) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    const i64 now = now_s(rc->c);
    if (de_backend_db_begin(rc->c->db) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    /* The next number comes from the stored rows inside the transaction, so it never repeats. */
    i64 next = 0;
    const arg a_next[] = {AI(it->id)};
    bool ok = tq(rc->c->db,
                 "SELECT coalesce(max(version), 0) + 1 FROM content_version"
                 " WHERE tenant = ?1 AND item_id = ?2",
                 rc->tenant, a_next, 1, &next, NULL) == DE_OK;
    const arg a_blob[] = {AC(hex), AC(key), AI((i64)data.len), AB(data.ptr, data.len), AI(now)};
    ok = ok && tq(rc->c->db,
                  "INSERT OR IGNORE INTO content_blob(tenant, hash, key, size, data, created_at)"
                  " VALUES(?1,?2,?3,?4,?5,?6)",
                  rc->tenant, a_blob, 5, NULL, NULL) == DE_OK;
    const arg a_ins[] = {AI(it->id), AI(next), AC(hex), AI((i64)data.len), AS(changelog),
                         AI(now)};
    ok = ok && tq(rc->c->db,
                  "INSERT INTO content_version(tenant, item_id, version, hash, size, changelog,"
                  " data, blob, created_at) VALUES(?1,?2,?3,?4,?5,?6,NULL,1,?7)",
                  rc->tenant, a_ins, 6, NULL, NULL) == DE_OK;
    const arg a_upd[] = {AI(it->id), AI(next), AI(now), AC(it->metadata)};
    ok = ok && tq(rc->c->db,
                  "UPDATE content_item SET latest = ?3, updated_at = ?4, metadata = ?5"
                  " WHERE tenant = ?1 AND id = ?2",
                  rc->tenant, a_upd, 4, NULL, NULL) == DE_OK;
    const arg a_up[] = {AI(upload)};
    ok = ok && tq(rc->c->db, "DELETE FROM content_upload_chunk WHERE tenant = ?1 AND upload_id = ?2",
                  rc->tenant, a_up, 1, NULL, NULL) == DE_OK;
    ok = ok && tq(rc->c->db, "DELETE FROM content_upload WHERE tenant = ?1 AND id = ?2", rc->tenant,
                  a_up, 1, NULL, NULL) == DE_OK;
    ok = ok && de_backend_db_commit(rc->c->db) == DE_OK;
    if (!ok) {
        fail_db(rc->c, resp, true);
        return false;
    }
    *version = next;
    return true;
}

static void respond_version(de_backend_response *resp, i64 version, const char *hex, size_t size) {
    de_backend_jw *jw = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, version);
    de_backend_jw_key(jw, DE_STR("hash"));
    de_backend_jw_cstr(jw, hex);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, (i64)size);
    de_backend_jw_object_end(jw);
}

/* The owner's item, not taken down, with its registered type and the tenant's policy. */
static bool version_target(de_backend_request *req, de_backend_response *resp, void *user,
                           reqctx *rc, item *it, const ctype **t, policy *pol) {
    if (!start(user, req, resp, rc) || !load_item(rc, req, resp, it))
        return false;
    if (!is_owner(rc, it)) {
        fail(resp, 403, "not_owner", "only the item's owner can add versions");
        return false;
    }
    if (it->state == DE_BACKEND_LISTING_TAKEN_DOWN) {
        fail(resp, 409, "taken_down", "the item was taken down by a moderator");
        return false;
    }
    *t = find_type(rc->c, rc->tenant, de_str_from_cstr(it->type));
    if (!*t) {
        fail(resp, 409, "unknown_type", "the item's content type is no longer registered");
        return false;
    }
    if (policy_of(rc->c, rc->tenant, *t, pol) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    return true;
}

static void h_add_version(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    const ctype *t = NULL;
    policy pol;
    if (!version_target(req, resp, user, &rc, &it, &t, &pol))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!KNOWN_FIELDS(rc.c, body, resp, "changelog", "data", "metadata"))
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
    /* New metadata is checked before the validator sees it (DBE-R24.AC1). */
    de_backend_jw *mjw = NULL;
    de_str meta = {NULL, 0};
    const int has_meta = read_metadata(rc.c, t, body, resp, &mjw, &meta);
    if (has_meta < 0)
        return;
    if (has_meta > 0)
        (void)to_cstr(meta, it.metadata, sizeof it.metadata);
    de_backend_jw_destroy(mjw);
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
    /* The blob, item and account limits, before anything is stored (DBE-R4.AC2). */
    if (!check_limits(&rc, resp, &it, &pol, (i64)size, 0)) {
        DE_FREE(rc.c->alloc, data, cap);
        return;
    }
    de_backend_content_ctx x;
    ctx_init(&x, &rc, &it);
    x.version = it.latest + 1;
    x.data = (de_str){(const char *)data, size};
    x.changelog = changelog;
    hook_run h;
    if (!run_hook(rc.c, req, t->d.validate, &x, t->d.user, false, &h)) {
        DE_FREE(rc.c->alloc, data, cap); /* parked: the handler runs again (DENG-1030) */
        return;
    }
    if (h.result != DE_BACKEND_HOOK_ALLOW) {
        DE_FREE(rc.c->alloc, data, cap);
        fail_hook(rc.c, resp, &h, 422, "invalid_content",
                  "the content type's validator refused it");
        return;
    }
    char hex[65];
    sha256_hex(data, size, hex);
    i64 next = 0;
    const bool ok = store_version(&rc, resp, &it, (de_str){(const char *)data, size}, changelog,
                                  hex, 0, &next);
    DE_FREE(rc.c->alloc, data, cap);
    if (ok)
        respond_version(resp, next, hex, size);
}

/* ---------- Resumable uploads (DBE-R4) ---------- */

typedef struct upload {
    i64 id, size, chunk_size, chunks, received, expires_at;
    char hash[65];
    char changelog[CHANGELOG_MAX + 1];
    bool has_meta;
    char metadata[META_TEXT_MAX + 1];
} upload;

static void write_upload(de_backend_jw *jw, const upload *up) {
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("upload"));
    de_backend_jw_i64(jw, up->id);
    de_backend_jw_key(jw, DE_STR("size"));
    de_backend_jw_i64(jw, up->size);
    de_backend_jw_key(jw, DE_STR("sha256"));
    de_backend_jw_cstr(jw, up->hash);
    de_backend_jw_key(jw, DE_STR("chunk_size"));
    de_backend_jw_i64(jw, up->chunk_size);
    de_backend_jw_key(jw, DE_STR("chunks"));
    de_backend_jw_i64(jw, up->chunks);
    de_backend_jw_key(jw, DE_STR("received"));
    de_backend_jw_i64(jw, up->received);
    de_backend_jw_key(jw, DE_STR("expires_at"));
    de_backend_jw_i64(jw, up->expires_at);
    de_backend_jw_object_end(jw);
}

static bool drop_upload(reqctx *rc, i64 id) {
    const arg a[] = {AI(id)};
    return tq(rc->c->db, "DELETE FROM content_upload_chunk WHERE tenant = ?1 AND upload_id = ?2",
              rc->tenant, a, 1, NULL, NULL) == DE_OK &&
           tq(rc->c->db, "DELETE FROM content_upload WHERE tenant = ?1 AND id = ?2", rc->tenant, a,
              1, NULL, NULL) == DE_OK;
}

/* The caller's upload named by {upload} on the item named by {id}. A past-expiry upload is
 * deleted and answers 410. False: answered. */
static bool load_upload(de_backend_request *req, de_backend_response *resp, void *user,
                        reqctx *rc, item *it, upload *up) {
    if (!start(user, req, resp, rc) || !load_item(rc, req, resp, it))
        return false;
    if (!is_owner(rc, it)) {
        fail(resp, 403, "not_owner", "only the item's owner can add versions");
        return false;
    }
    i64 id = 0;
    if (!parse_id(de_backend_request_param(req, "upload"), &id)) {
        fail(resp, 404, "upload_not_found", "no such upload");
        return false;
    }
    de_backend_stmt *st = NULL;
    const arg args[] = {AI(id), AI(it->id), AI(rc->caller)};
    if (tstmt(rc->c->db,
              "SELECT id, size, chunk_size, chunks, received, expires_at, hash, changelog, metadata"
              " FROM content_upload WHERE tenant = ?1 AND id = ?2 AND item_id = ?3"
              " AND account_id = ?4",
              rc->tenant, args, 3, &st) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        up->id = de_backend_stmt_column_i64(st, 0);
        up->size = de_backend_stmt_column_i64(st, 1);
        up->chunk_size = de_backend_stmt_column_i64(st, 2);
        up->chunks = de_backend_stmt_column_i64(st, 3);
        up->received = de_backend_stmt_column_i64(st, 4);
        up->expires_at = de_backend_stmt_column_i64(st, 5);
        (void)to_cstr(de_backend_stmt_column_text(st, 6), up->hash, sizeof up->hash);
        (void)to_cstr(de_backend_stmt_column_text(st, 7), up->changelog, sizeof up->changelog);
        up->has_meta = !de_backend_stmt_column_is_null(st, 8) &&
                       to_cstr(de_backend_stmt_column_text(st, 8), up->metadata,
                               sizeof up->metadata);
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    if (!row) {
        fail(resp, 404, "upload_not_found", "no such upload");
        return false;
    }
    if (up->expires_at <= now_s(rc->c)) {
        if (!drop_upload(rc, up->id))
            de_error_clear();
        fail(resp, 410, "upload_expired", "the upload expired; start a new one");
        return false;
    }
    return true;
}

static bool is_hex64(de_str s) {
    if (s.len != 64)
        return false;
    for (size_t i = 0; i < 64; ++i) {
        const char ch = s.ptr[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            return false;
    }
    return true;
}

static void h_upload_start(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    const ctype *t = NULL;
    policy pol;
    if (!version_target(req, resp, user, &rc, &it, &t, &pol))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!KNOWN_FIELDS(rc.c, body, resp, "changelog", "size", "sha256", "chunk_size", "metadata"))
        return;
    de_str changelog = {NULL, 0}, hash = {NULL, 0};
    bool has_cl = false, has_hash = false;
    if (!is_object(body) || !get_str(body, "changelog", &changelog, &has_cl) ||
        !text_ok(changelog, CHANGELOG_MAX, true)) {
        fail(resp, 400, "invalid_changelog", "changelog must be at most 2000 bytes of text");
        return;
    }
    i64 size = 0, chunk = CHUNK_DEFAULT;
    if (!de_backend_json_i64(de_backend_json_get(body, "size"), &size) || size < 1) {
        fail(resp, 400, "invalid_upload", "size must be a positive integer");
        return;
    }
    if (!get_str(body, "sha256", &hash, &has_hash) || !has_hash || !is_hex64(hash)) {
        fail(resp, 400, "invalid_upload", "sha256 must be 64 lowercase hex digits");
        return;
    }
    const de_backend_json *cs = de_backend_json_get(body, "chunk_size");
    if (cs && (!de_backend_json_i64(cs, &chunk) || chunk < 1 || chunk > CHUNK_MAX)) {
        fail(resp, 400, "invalid_upload", "chunk_size must be 1..1048576");
        return;
    }
    de_backend_jw *mjw = NULL;
    de_str meta = {NULL, 0};
    const int has_meta = read_metadata(rc.c, t, body, resp, &mjw, &meta);
    if (has_meta < 0)
        return;
    /* Every limit is checked here, before any chunk is stored (DBE-R4.AC2). */
    if (!check_limits(&rc, resp, &it, &pol, size, 0)) {
        de_backend_jw_destroy(mjw);
        return;
    }
    const i64 now = now_s(rc.c);
    i64 open = 0;
    const arg a_open[] = {AI(rc.caller), AI(now)};
    if (tq(rc.c->db,
           "SELECT count(*) FROM content_upload WHERE tenant = ?1 AND account_id = ?2"
           " AND expires_at > ?3",
           rc.tenant, a_open, 2, &open, NULL) != DE_OK) {
        de_backend_jw_destroy(mjw);
        fail_db(rc.c, resp, false);
        return;
    }
    if (open >= UPLOADS_OPEN_MAX) {
        de_backend_jw_destroy(mjw);
        fail(resp, 409, "too_many_uploads", "finish or cancel an open upload first");
        return;
    }
    upload up;
    memset(&up, 0, sizeof up);
    up.size = size;
    up.chunk_size = chunk;
    up.chunks = (size + chunk - 1) / chunk;
    up.expires_at = now + UPLOAD_TTL_S;
    (void)to_cstr(hash, up.hash, sizeof up.hash);
    const arg args[] = {AI(it.id),
                        AI(rc.caller),
                        AC(it.type),
                        AI(size),
                        AS(hash),
                        AI(chunk),
                        AI(up.chunks),
                        AS(changelog),
                        has_meta > 0 ? AS(meta) : ANULL,
                        AI(now),
                        AI(up.expires_at)};
    const de_result r =
        tq(rc.c->db,
           "INSERT INTO content_upload(tenant, item_id, account_id, type, size, hash, chunk_size,"
           " chunks, changelog, metadata, created_at, expires_at)"
           " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)",
           rc.tenant, args, 11, NULL, NULL);
    de_backend_jw_destroy(mjw);
    if (r != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    up.id = de_backend_db_last_insert_id(rc.c->db);
    write_upload(de_backend_respond_writer(resp, 201), &up);
}

static void h_upload_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    upload up;
    if (load_upload(req, resp, user, &rc, &it, &up))
        write_upload(de_backend_respond_writer(resp, 200), &up);
}

static void h_upload_cancel(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    upload up;
    if (!load_upload(req, resp, user, &rc, &it, &up))
        return;
    if (!drop_upload(&rc, up.id)) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* One chunk, raw. Chunks come in order: "received" is the next one the server wants, so an
 * interrupted upload resumes there (DBE-R4.AC1). A chunk sent again is answered 200 and not
 * stored twice. */
static void h_upload_chunk(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    upload up;
    if (!load_upload(req, resp, user, &rc, &it, &up))
        return;
    const de_str ct = de_backend_request_header(req, "Content-Type");
    const de_str want = DE_STR("application/octet-stream");
    if (ct.len < want.len || memcmp(ct.ptr, want.ptr, want.len) != 0) {
        fail(resp, 415, "unsupported_media_type", "a chunk is application/octet-stream");
        return;
    }
    const de_str ns = de_backend_request_param(req, "n");
    i64 n = -1;
    if (de_str_eq(ns, DE_STR("0")))
        n = 0;
    else if (!parse_id(ns, &n))
        n = -1;
    if (n < 0 || n >= up.chunks) {
        fail(resp, 400, "invalid_chunk", "no such chunk number in this upload");
        return;
    }
    if (n < up.received) {
        write_upload(de_backend_respond_writer(resp, 200), &up);
        return;
    }
    if (n > up.received) {
        char details[64];
        const int len = snprintf(details, sizeof details, "{\"received\":%lld}",
                                 (long long)up.received);
        de_backend_respond_error(resp, 409, "chunk_out_of_order",
                                 "send the chunk named by \"received\"",
                                 (de_str){details, len > 0 ? (size_t)len : 0});
        return;
    }
    const de_str body = de_backend_request_body(req);
    const i64 want_len = n + 1 < up.chunks ? up.chunk_size : up.size - n * up.chunk_size;
    if ((i64)body.len != want_len) {
        fail(resp, 400, "invalid_chunk", "the chunk is not the size this upload expects");
        return;
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    const arg a_chunk[] = {AI(up.id), AI(n), AB(body.ptr, body.len)};
    const arg a_recv[] = {AI(up.id), AI(n + 1)};
    bool ok = tq(rc.c->db,
                 "INSERT INTO content_upload_chunk(tenant, upload_id, n, data) VALUES(?1,?2,?3,?4)",
                 rc.tenant, a_chunk, 3, NULL, NULL) == DE_OK;
    ok = ok && tq(rc.c->db, "UPDATE content_upload SET received = ?3 WHERE tenant = ?1 AND id = ?2",
                  rc.tenant, a_recv, 2, NULL, NULL) == DE_OK;
    ok = ok && de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    up.received = n + 1;
    write_upload(de_backend_respond_writer(resp, 200), &up);
}

/* Reads the chunks of `up` in order into `out` (`up->size` bytes). */
static bool assemble(reqctx *rc, const upload *up, u8 *out) {
    de_backend_stmt *st = NULL;
    const arg a[] = {AI(up->id)};
    if (tstmt(rc->c->db,
              "SELECT n, data FROM content_upload_chunk WHERE tenant = ?1 AND upload_id = ?2"
              " ORDER BY n",
              rc->tenant, a, 1, &st) != DE_OK)
        return false;
    i64 at = 0, expect = 0;
    bool ok = true;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            ok = false;
            break;
        }
        if (!row)
            break;
        const de_str b = de_backend_stmt_column_blob(st, 1);
        if (de_backend_stmt_column_i64(st, 0) != expect++ || at + (i64)b.len > up->size) {
            ok = false;
            break;
        }
        if (b.len)
            memcpy(out + at, b.ptr, b.len);
        at += (i64)b.len;
    }
    de_backend_stmt_finalize(st);
    return ok && at == up->size;
}

/* Completes an upload: checks size and hash, the limits again, then the validator hook. Only an
 * allow stores the version (DBE-R4.AC3); a deny deletes the upload, a hook error or timeout
 * keeps it unaccepted so complete can be sent again. */
static void h_upload_complete(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    upload up;
    if (!load_upload(req, resp, user, &rc, &it, &up))
        return;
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
    if (up.received < up.chunks) {
        char details[64];
        const int len = snprintf(details, sizeof details, "{\"received\":%lld}",
                                 (long long)up.received);
        de_backend_respond_error(resp, 409, "upload_incomplete", "chunks are missing",
                                 (de_str){details, len > 0 ? (size_t)len : 0});
        return;
    }
    /* The tenant config may have changed since the upload started. */
    if (!check_limits(&rc, resp, &it, &pol, up.size, up.id))
        return;
    const size_t cap = (size_t)up.size;
    u8 *data = (u8 *)DE_ALLOC(rc.c->alloc, cap, 1, rc.c->tag);
    if (!data) {
        fail(resp, 503, "out_of_memory", "out of memory");
        return;
    }
    if (!assemble(&rc, &up, data)) {
        DE_FREE(rc.c->alloc, data, cap);
        fail_db(rc.c, resp, false);
        return;
    }
    char hex[65];
    sha256_hex(data, cap, hex);
    if (strcmp(hex, up.hash) != 0) {
        DE_FREE(rc.c->alloc, data, cap);
        if (!drop_upload(&rc, up.id))
            de_error_clear();
        fail(resp, 422, "hash_mismatch", "the chunks do not match the upload's sha256");
        return;
    }
    if (up.has_meta)
        snprintf(it.metadata, sizeof it.metadata, "%s", up.metadata);
    const de_str changelog = de_str_from_cstr(up.changelog);
    de_backend_content_ctx x;
    ctx_init(&x, &rc, &it);
    x.version = it.latest + 1;
    x.data = (de_str){(const char *)data, cap};
    x.changelog = changelog;
    hook_run h;
    if (!run_hook(rc.c, req, t->d.validate, &x, t->d.user, false, &h)) {
        DE_FREE(rc.c->alloc, data, cap); /* parked: the handler runs again (DENG-1030) */
        return;
    }
    if (h.result != DE_BACKEND_HOOK_ALLOW) {
        DE_FREE(rc.c->alloc, data, cap);
        if (h.result == DE_BACKEND_HOOK_DENY && h.fault == DE__HOOK_FAULT_NONE &&
            !drop_upload(&rc, up.id))
            de_error_clear();
        fail_hook(rc.c, resp, &h, 422, "invalid_content",
                  "the content type's validator refused it");
        return;
    }
    i64 next = 0;
    const bool ok = store_version(&rc, resp, &it, (de_str){(const char *)data, cap}, changelog,
                                  hex, up.id, &next);
    DE_FREE(rc.c->alloc, data, cap);
    if (ok)
        respond_version(resp, next, hex, cap);
}

static void h_versions(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it) ||
        !visible(&rc, req, resp, &it))
        return;
    de_backend_page pg;
    if (!list_page(req, resp, 1, &pg))
        return;
    /* Others see only versions that were published (listed at some time). Newest first; the
     * cursor holds the last version sent (DBE-R28.AC1). */
    const arg args[] = {AI(it.id), AI(is_owner(&rc, &it) ? 0 : 1), AI((i64)pg.limit + 1),
                        AI(pg.keys[0])};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT version, hash, size, changelog, created_at, data IS NULL AND blob = 0"
              " FROM content_version"
              " WHERE tenant = ?1 AND item_id = ?2 AND published >= ?3 AND version < ?5"
              " ORDER BY version DESC LIMIT ?4",
              rc.tenant, args, 4, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("versions"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("version"));
        de_backend_jw_i64(jw, last);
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
    de_backend_page_write_next(jw, more, &last, 1);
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
              "SELECT version, hash, size, changelog, created_at, CASE WHEN blob = 1 THEN"
              " (SELECT b.data FROM content_blob b WHERE b.tenant = content_version.tenant"
              " AND b.hash = content_version.hash) ELSE data END FROM content_version"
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

/* 202 for a new version of a public item held in review (DENG-1261): the item's state (still
 * public), the submitted version, the queue entry, and the listed and pending versions. */
static void respond_pending(de_backend_response *resp, de_backend_listing state, i64 version,
                            i64 entry, i64 listed) {
    de_backend_jw *jw = de_backend_respond_writer(resp, 202);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, de_backend_listing_name(state));
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, version);
    de_backend_jw_key(jw, DE_STR("queue_entry"));
    de_backend_jw_i64(jw, entry);
    de_backend_jw_key(jw, DE_STR("listed_version"));
    de_backend_jw_i64(jw, listed);
    de_backend_jw_key(jw, DE_STR("pending_version"));
    de_backend_jw_i64(jw, version);
    de_backend_jw_object_end(jw);
}

static void fail_version_pending(de_backend_response *resp) {
    fail(resp, 409, "version_pending",
         "a new version is already in review; withdraw it or wait for the moderator");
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
    /* One pending version at a time; every publish waits until it is decided or withdrawn
     * (DENG-1261), so the queue entry always names the version the moderator will list. */
    if (it.pending > 0) {
        fail_version_pending(resp);
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!KNOWN_FIELDS(rc.c, body, resp, "state", "version"))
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
              "SELECT CASE WHEN blob = 1 THEN (SELECT b.data FROM content_blob b"
              " WHERE b.tenant = content_version.tenant AND b.hash = content_version.hash)"
              " ELSE data END, changelog FROM content_version"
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
        if (!run_hook(rc.c, req, t->d.validate, &x, t->d.user, false, &h)) {
            de_backend_stmt_finalize(st); /* parked: the handler runs again (DENG-1030) */
            return;
        }
        if (h.result != DE_BACKEND_HOOK_ALLOW) {
            de_backend_stmt_finalize(st);
            fail_hook(rc.c, resp, &h, 422, "invalid_content",
                      "the content type's validator refused it");
            return;
        }
        if (!run_hook(rc.c, req, t->d.publish, &x, t->d.user, true, &h)) {
            de_backend_stmt_finalize(st);
            return;
        }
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
    /* A public item with a listed version, published to public again, stays public while the
     * new version waits (DENG-1261); a first publish, or a move to another state, still holds
     * the whole item in pending_review. */
    const bool keep_listed = review && target == DE_BACKEND_LISTING_PUBLIC &&
                             it.state == DE_BACKEND_LISTING_PUBLIC && it.listed > 0;
    if (keep_listed) {
        /* Guarded: a concurrent publish, takedown or unlist since load_item wins with 409. */
        const arg a_item[] = {AI(it.id), AI(v), AI(now), AI(DE_BACKEND_LISTING_PUBLIC)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET pending_version = ?3, updated_at = ?4"
                " WHERE tenant = ?1 AND id = ?2 AND state = ?5 AND pending_version = 0",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
        if (ok && de_backend_db_changes(rc.c->db) != 1) {
            (void)de_backend_db_rollback(rc.c->db);
            fail_version_pending(resp);
            return;
        }
        const arg a_q[] = {AI(it.id), AI(v), AI(target), AI(rc.caller), AI(now)};
        ok = ok && tq(rc.c->db,
                      "INSERT INTO moderation_queue(tenant, kind, item_id, version, target_state,"
                      " reporter, reason, note, created_at)"
                      " VALUES(?1,'listing',?2,?3,?4,?5,'version_review','',?6)",
                      rc.tenant, a_q, 5, NULL, NULL) == DE_OK;
        entry = de_backend_db_last_insert_id(rc.c->db);
    } else if (review) {
        /* Pending review, never public, until a moderator approves (DBE-R6.AC2). */
        const arg a_item[] = {AI(it.id), AI(DE_BACKEND_LISTING_PENDING_REVIEW), AI(it.state),
                              AI(now)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET state = ?3, prev_state = ?4, updated_at = ?5"
                " WHERE tenant = ?1 AND id = ?2 AND pending_version = 0",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
        if (ok && de_backend_db_changes(rc.c->db) != 1) {
            (void)de_backend_db_rollback(rc.c->db);
            fail_version_pending(resp);
            return;
        }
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
                " updated_at = ?5 WHERE tenant = ?1 AND id = ?2 AND pending_version = 0",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
        if (ok && de_backend_db_changes(rc.c->db) != 1) {
            (void)de_backend_db_rollback(rc.c->db);
            fail_version_pending(resp);
            return;
        }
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
    if (keep_listed)
        respond_pending(resp, it.state, v, entry, it.listed);
    else if (review)
        respond_state(resp, 202, DE_BACKEND_LISTING_PENDING_REVIEW, v, entry);
    else
        respond_state(resp, 200, target, v, 0);
}

/* POST items/{id}/withdraw (DENG-1253): the owner, or an admin of the tenant, pulls an item out
 * of pending_review. It becomes private, its open listing review entry is resolved "withdrawn"
 * and the action is audited with the owner; an admin's withdraw also notifies the owner. Open
 * player reports stay open: a withdraw must not clear reports against the owner's own item.
 * Moderators without admin are refused, as is every other player. 200 the item; 409
 * not_pending_review in any other state (so a repeated withdraw is 409, not a no-op).
 *
 * DENG-1261: on a public item with a pending version, withdraw drops only that version: the item
 * stays public with its listed version, and the entry is resolved "withdrawn". Both audit rows
 * name the version withdrawn. */
static void h_withdraw(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    const bool owner = is_owner(&rc, &it);
    if (!owner) {
        bool admin = false;
        if (de_backend_tenancy_has_role(rc.c->tc, rc.tenant_c, rc.caller, DE_BACKEND_ROLE_ADMIN,
                                        &admin) != DE_OK) {
            fail_db(rc.c, resp, false);
            return;
        }
        if (!admin) {
            fail(resp, 403, "not_owner", "only the item's owner can withdraw it");
            return;
        }
    }
    const bool held = it.state == DE_BACKEND_LISTING_PENDING_REVIEW;
    if (!held && it.pending <= 0) {
        fail(resp, 409, "not_pending_review", "only an item in review can be withdrawn");
        return;
    }
    const de_str reason =
        owner ? DE_STR("withdrawn by the owner") : DE_STR("withdrawn by an admin");
    const i64 now = now_s(rc.c);
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    /* The version the open listing entry names, for the audit row. */
    i64 version = it.pending;
    if (held) {
        de_backend_stmt *st = NULL;
        const arg a_e[] = {AI(it.id)};
        if (tstmt(rc.c->db,
                  "SELECT version FROM moderation_queue WHERE tenant = ?1 AND item_id = ?2"
                  " AND kind = 'listing' AND status = 'open' ORDER BY id DESC LIMIT 1",
                  rc.tenant, a_e, 1, &st) != DE_OK) {
            fail_db(rc.c, resp, true);
            return;
        }
        bool row = false;
        const de_result r = de_backend_stmt_step(st, &row);
        version = r == DE_OK && row ? de_backend_stmt_column_i64(st, 0) : 0;
        de_backend_stmt_finalize(st);
        if (r != DE_OK) {
            fail_db(rc.c, resp, true);
            return;
        }
    }
    /* The state and version guards make a concurrent approve, reject or takedown win cleanly:
     * no row, 409. */
    bool ok;
    if (held) {
        const arg a_item[] = {AI(it.id), AI(DE_BACKEND_LISTING_PRIVATE), AI(now),
                              AI(DE_BACKEND_LISTING_PENDING_REVIEW)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET state = ?3, prev_state = 0, updated_at = ?4"
                " WHERE tenant = ?1 AND id = ?2 AND state = ?5",
                rc.tenant, a_item, 4, NULL, NULL) == DE_OK;
    } else {
        const arg a_item[] = {AI(it.id), AI(now), AI(it.pending)};
        ok = tq(rc.c->db,
                "UPDATE content_item SET pending_version = 0, updated_at = ?3"
                " WHERE tenant = ?1 AND id = ?2 AND pending_version = ?4",
                rc.tenant, a_item, 3, NULL, NULL) == DE_OK;
    }
    if (ok && de_backend_db_changes(rc.c->db) != 1) {
        (void)de_backend_db_rollback(rc.c->db);
        fail(resp, 409, "not_pending_review", "only an item in review can be withdrawn");
        return;
    }
    const arg a_q[] = {AI(it.id), AI(rc.caller), AI(now)};
    ok = ok && tq(rc.c->db,
                  "UPDATE moderation_queue SET status = 'resolved', resolution = 'withdrawn',"
                  " resolved_by = ?3, resolved_at = ?4"
                  " WHERE tenant = ?1 AND item_id = ?2 AND kind = 'listing' AND status = 'open'",
                  rc.tenant, a_q, 3, NULL, NULL) == DE_OK;
    ok = ok && (owner || notice(rc.c, rc.tenant, it.owner, it.id, "withdrawn", reason) == DE_OK);
    ok = ok && mod_audit_v(rc.c, rc.tenant, rc.caller, "withdraw", "item", it.id, it.owner,
                           version, reason) == DE_OK;
    ok = ok && de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    respond_item(&rc, resp, 200, it.id);
}

/* POST items/{id}/share-code/rotate (DENG-1254): the owner replaces the item's share code with a
 * new random one (SHARE_BYTES from the CSPRNG, base64url). The old code stops resolving at once;
 * the state does not change. Owner only, and only while the item is link_shared (DENG-1259: 409
 * not_link_shared in any other state); audited
 * with the owner, never with either code. 200 the item, which carries the new "share_code". */
static void h_share_rotate(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !load_item(&rc, req, resp, &it))
        return;
    if (!is_owner(&rc, &it)) {
        fail(resp, 403, "not_owner", "only the item's owner can change its share code");
        return;
    }
    if (it.state != DE_BACKEND_LISTING_LINK_SHARED) {
        fail(resp, 409, "not_link_shared", "only a link_shared item has a share code to rotate");
        return;
    }
    u8 raw[SHARE_BYTES];
    char share[32];
    do {
        if (de__backend_random(raw, sizeof raw) != DE_OK) {
            fail_db(rc.c, resp, false);
            return;
        }
        share[de__b64url_encode(raw, sizeof raw, share)] = '\0';
    } while (strcmp(share, it.share) == 0);
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    const arg args[] = {AI(it.id), AC(share), AI(now_s(rc.c))};
    const bool ok =
        tq(rc.c->db,
           "UPDATE content_item SET share_code = ?3, updated_at = ?4 WHERE tenant = ?1 AND id = ?2",
           rc.tenant, args, 3, NULL, NULL) == DE_OK &&
        mod_audit_owner(rc.c, rc.tenant, rc.caller, "rotate_share_code", "item", it.id, it.owner,
                        DE_STR("share code rotated by the owner")) == DE_OK &&
        de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    respond_item(&rc, resp, 200, it.id);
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
    if (!KNOWN_FIELDS(rc.c, body, resp, "stars", "review"))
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
        if (!run_hook(rc.c, req, t->d.rate_eligible, &x, t->d.user, false, &h))
            return; /* parked: the handler runs again (DENG-1030) */
        if (h.result != DE_BACKEND_HOOK_ALLOW && h.result != DE_BACKEND_HOOK_REVIEW) {
            fail_hook(rc.c, resp, &h, 403, "not_eligible", "you cannot rate this item yet");
            return;
        }
    }
    if (review.len) {
        x.text = review;
        if (!run_hook(rc.c, req, t->d.text_filter, &x, t->d.user, false, &h))
            return;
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
    de_backend_page pg;
    if (!list_page(req, resp, 2, &pg))
        return;
    /* The average and count cover every rating, so an empty page (a cursor past the last
     * rating, or an item nobody rated) still reports them. */
    f64 avg = 0;
    i64 count = 0;
    {
        const arg item_arg[] = {AI(it.id)};
        de_backend_stmt *ag = NULL;
        bool arow = false;
        if (tstmt(rc.c->db,
                  "SELECT coalesce(avg(stars), 0), count(*) FROM content_rating"
                  " WHERE tenant = ?1 AND item_id = ?2",
                  rc.tenant, item_arg, 1, &ag) != DE_OK ||
            de_backend_stmt_step(ag, &arow) != DE_OK || !arow) {
            de_backend_stmt_finalize(ag);
            fail_db(rc.c, resp, false);
            return;
        }
        avg = de_backend_stmt_column_f64(ag, 0);
        count = de_backend_stmt_column_i64(ag, 1);
        de_backend_stmt_finalize(ag);
    }
    const arg args[] = {AI(it.id), AI((i64)pg.limit + 1), AI(pg.has_cursor ? 1 : 0),
                        AI(pg.keys[0]), AI(pg.keys[1])};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT account_id, stars, review, at FROM content_rating"
              " WHERE tenant = ?1 AND item_id = ?2"
              " AND (?4 = 0 OR (at, account_id) < (?5, ?6))"
              " ORDER BY at DESC, account_id DESC LIMIT ?3",
              rc.tenant, args, 5, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("ratings"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last[2] = {0, 0};
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last[0] = de_backend_stmt_column_i64(st, 3);
        last[1] = de_backend_stmt_column_i64(st, 0);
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
    de_backend_page_write_next(jw, more, last, 2);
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
    if (!KNOWN_FIELDS(rc.c, body, resp, "reason", "note"))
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
    de_backend_page pg;
    if (!list_page(req, resp, 1, &pg))
        return;
    const arg args[] = {AI(rc.caller), AI(pg.keys[0]), AI((i64)pg.limit + 1)};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT n.id, n.item_id, n.kind, n.reason, n.at, n.item_state, n.item_version,"
              " i.state, CASE WHEN i.listed_version > 0 THEN i.listed_version ELSE i.latest END"
              " FROM content_notice n LEFT JOIN content_item i"
              " ON i.tenant = n.tenant AND i.id = n.item_id AND i.owner = n.account_id"
              " WHERE n.tenant = ?1 AND n.account_id = ?2 AND n.id < ?3"
              " ORDER BY n.id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("notices"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("item"));
        if (de_backend_stmt_column_i64(st, 1) > 0)
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        else
            de_backend_jw_null(jw); /* an account warning names no item (DENG-1244) */
        de_backend_jw_key(jw, DE_STR("kind"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 2));
        de_backend_jw_key(jw, DE_STR("reason"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 3));
        de_backend_jw_key(jw, DE_STR("at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
        /* DENG-1260: the item at notice time and now; "stale" says it has since changed state
         * or version, or is gone or no longer the caller's, so the client hides the notice. */
        const bool has_item = de_backend_stmt_column_i64(st, 1) > 0;
        const bool had = has_item && !de_backend_stmt_column_is_null(st, 5);
        const bool exists = !de_backend_stmt_column_is_null(st, 7);
        bool stale = false;
        if (has_item) {
            stale = !exists || (had && (de_backend_stmt_column_i64(st, 5) !=
                                            de_backend_stmt_column_i64(st, 7) ||
                                        de_backend_stmt_column_i64(st, 6) !=
                                            de_backend_stmt_column_i64(st, 8)));
        }
        de_backend_jw_key(jw, DE_STR("item_state"));
        if (had)
            de_backend_jw_string(jw, de_str_from_cstr(
                                         de_backend_listing_name((de_backend_listing)
                                                                     de_backend_stmt_column_i64(st, 5))));
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("item_version"));
        if (had)
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 6));
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("current_state"));
        if (exists)
            de_backend_jw_string(jw, de_str_from_cstr(
                                         de_backend_listing_name((de_backend_listing)
                                                                     de_backend_stmt_column_i64(st, 7))));
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("current_version"));
        if (exists)
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 8));
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("stale"));
        de_backend_jw_bool(jw, stale);
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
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
    /* The reported item's owner, so a moderator can warn or ban the creator from the entry
     * (DENG-1246); null once the owner deleted their account and the item was kept. */
    de_backend_jw_key(jw, DE_STR("owner"));
    const i64 owner = de_backend_stmt_column_i64(st, 14);
    if (owner > 0)
        de_backend_jw_i64(jw, owner);
    else
        de_backend_jw_null(jw);
    /* DENG-1261: the version players see now, so a moderator can compare it with the entry's
     * version (the one in review); 0 when nothing is listed yet. */
    de_backend_jw_key(jw, DE_STR("listed_version"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 15));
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
    de_backend_page pg;
    if (!list_page(req, resp, 1, &pg))
        return;
    const arg args[] = {AS(status.len ? status : DE_STR("open")), AI(pg.keys[0]),
                        AI((i64)pg.limit + 1)};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT q.id, q.kind, q.item_id, q.version, q.target_state, q.reporter, q.reason,"
              " q.note, q.status, q.resolution, q.created_at, i.title, i.type, i.state,"
              " i.owner, i.listed_version FROM moderation_queue q"
              " JOIN content_item i ON i.id = q.item_id"
              " WHERE q.tenant = ?1 AND q.status = ?2 AND q.id < ?3 ORDER BY q.id DESC LIMIT ?4",
              rc.tenant, args, 3, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("entries"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
        write_queue_row(jw, st);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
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
              "UPDATE content_item SET state = ?3, prev_state = ?4, pending_version = 0,"
              " updated_at = ?5 WHERE tenant = ?1 AND id = ?2",
              rc->tenant, a_item, 4, NULL, NULL) == DE_OK &&
           tq(rc->c->db,
              "UPDATE moderation_queue SET status = 'resolved', resolution = 'takedown',"
              " resolved_by = ?3, resolved_at = ?4"
              " WHERE tenant = ?1 AND item_id = ?2 AND status = 'open'",
              rc->tenant, a_q, 3, NULL, NULL) == DE_OK &&
           notice(rc->c, rc->tenant, it->owner, it->id, "takedown", reason) == DE_OK &&
           mod_audit_owner(rc->c, rc->tenant, rc->caller, "takedown", "item", it->id, it->owner,
                           reason) == DE_OK;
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
           mod_audit_owner(rc->c, rc->tenant, rc->caller, "restore", "item", it->id, it->owner,
                           reason) == DE_OK;
}

/* Unlists a public item inside the caller's transaction (DENG-1245): it leaves public listings
 * and becomes private, its versions are kept, open queue entries for it are resolved as
 * "unlisted", the creator is notified and the action is audited with the owner. The owner may
 * publish it again; that goes through the type's review policy like any publish. */
static bool unlist(reqctx *rc, const item *it, de_str reason) {
    const i64 now = now_s(rc->c);
    const arg a_item[] = {AI(it->id), AI(DE_BACKEND_LISTING_PRIVATE), AI(now)};
    const arg a_q[] = {AI(it->id), AI(rc->caller), AI(now)};
    return tq(rc->c->db,
              "UPDATE content_item SET state = ?3, prev_state = 0, pending_version = 0,"
              " updated_at = ?4 WHERE tenant = ?1 AND id = ?2",
              rc->tenant, a_item, 3, NULL, NULL) == DE_OK &&
           tq(rc->c->db,
              "UPDATE moderation_queue SET status = 'resolved', resolution = 'unlisted',"
              " resolved_by = ?3, resolved_at = ?4"
              " WHERE tenant = ?1 AND item_id = ?2 AND status = 'open'",
              rc->tenant, a_q, 3, NULL, NULL) == DE_OK &&
           notice(rc->c, rc->tenant, it->owner, it->id, "unlisted", reason) == DE_OK &&
           mod_audit_owner(rc->c, rc->tenant, rc->caller, "unlist", "item", it->id, it->owner,
                           reason) == DE_OK;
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
        /* DENG-1261: a new version of a public item. Approve makes it the listed version;
         * reject drops it. Either way the item stays public. The version guard makes a
         * concurrent withdraw win cleanly. */
        const bool pending = listing && it.pending > 0 && it.pending == version &&
                             it.state != DE_BACKEND_LISTING_TAKEN_DOWN;
        if (pending && approve) {
            const arg a_i[] = {AI(it.id), AI(version), AI(now)};
            const arg a_v[] = {AI(it.id), AI(version)};
            ok = tq(rc.c->db,
                    "UPDATE content_item SET listed_version = ?3, pending_version = 0,"
                    " updated_at = ?4 WHERE tenant = ?1 AND id = ?2 AND pending_version = ?3",
                    rc.tenant, a_i, 3, NULL, NULL) == DE_OK &&
                 de_backend_db_changes(rc.c->db) == 1 &&
                 tq(rc.c->db,
                    "UPDATE content_version SET published = 1"
                    " WHERE tenant = ?1 AND item_id = ?2 AND version = ?3",
                    rc.tenant, a_v, 2, NULL, NULL) == DE_OK &&
                 notice(rc.c, rc.tenant, it.owner, it.id, "version_approved", reason) == DE_OK;
        } else if (pending && reject) {
            const arg a_i[] = {AI(it.id), AI(version), AI(now)};
            ok = tq(rc.c->db,
                    "UPDATE content_item SET pending_version = 0, updated_at = ?4"
                    " WHERE tenant = ?1 AND id = ?2 AND pending_version = ?3",
                    rc.tenant, a_i, 3, NULL, NULL) == DE_OK &&
                 de_backend_db_changes(rc.c->db) == 1 &&
                 notice(rc.c, rc.tenant, it.owner, it.id, "version_rejected", reason) == DE_OK;
        } else if (approve && it.state == DE_BACKEND_LISTING_PENDING_REVIEW) {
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
             mod_audit_v(rc.c, rc.tenant, rc.caller,
                         approve ? "approve" : reject ? "reject" : "dismiss", "queue_entry",
                         entry, 0, version, reason) == DE_OK;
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

/* GET moderation/items/{id} (DENG-1247): the item in any state (held, private, taken down), for a
 * moderator of this tenant only. The lookup is tenant-scoped, so another tenant's id is 404. */
static void h_mod_item(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    item it;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, NULL) ||
        !load_item(&rc, req, resp, &it))
        return;
    respond_item(&rc, resp, 200, it.id);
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
    const bool unlisting = de_str_eq(action, DE_STR("unlist"));
    if (!takedown && !unlisting && !de_str_eq(action, DE_STR("restore"))) {
        fail(resp, 404, "unknown_action", "the action is takedown, restore or unlist");
        return;
    }
    const bool down = it.state == DE_BACKEND_LISTING_TAKEN_DOWN;
    if (unlisting) {
        if (down) {
            fail(resp, 409, "taken_down", "the item was taken down by a moderator");
            return;
        }
        if (it.state != DE_BACKEND_LISTING_PUBLIC) {
            fail(resp, 409, "not_public", "only a public item can be unlisted");
            return;
        }
    } else if (takedown == down) {
        fail(resp, 409, down ? "already_taken_down" : "not_taken_down",
             down ? "the item is already taken down" : "the item is not taken down");
        return;
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    const bool ok = (unlisting  ? unlist(&rc, &it, reason)
                     : takedown ? take_down(&rc, &it, reason)
                                : restore(&rc, &it, reason)) &&
                    de_backend_db_commit(rc.c->db) == DE_OK;
    if (!ok) {
        fail_db(rc.c, resp, true);
        return;
    }
    respond_item(&rc, resp, 200, it.id);
}

/* The {account_id} route parameter as an account of this tenant; 404 account_not_found for a bad
 * id or an account that never signed in to this tenant. */
static bool load_account(reqctx *rc, de_backend_request *req, de_backend_response *resp,
                         i64 *account) {
    bool in = false;
    if (!parse_id(de_backend_request_param(req, "account_id"), account)) {
        fail(resp, 404, "account_not_found", "no such account in this game");
        return false;
    }
    if (de__auth_account_in_tenant(rc->c->auth, *account, rc->tenant_c, &in) != DE_OK) {
        fail_db(rc->c, resp, false);
        return false;
    }
    if (!in) {
        fail(resp, 404, "account_not_found", "no such account in this game");
        return false;
    }
    return true;
}

/* GET moderation/accounts/{account_id} (DENG-1257): the account's moderation state in this
 * tenant, so a moderator need not scan audit rows. "banned" is a ban in force now (an expired
 * ban reads false); "banned_since", "ban_expires_at" and "ban_reason" are null when not banned.
 * "warnings" counts the account's warnings here; "last_warning_at" is null when there are none. */
static void h_mod_account(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    i64 account = 0;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, NULL) ||
        !load_account(&rc, req, resp, &account))
        return;
    const arg a_ban[] = {AI(account), AI(now_s(rc.c))};
    const arg a_acc[] = {AI(account)};
    de_backend_stmt *ban = NULL, *warn = NULL;
    bool ban_row = false, warn_row = false;
    if (tstmt(rc.c->db,
              "SELECT at, expires_at, reason FROM tenant_ban WHERE tenant = ?1"
              " AND account_id = ?2 AND (expires_at IS NULL OR expires_at > ?3)",
              rc.tenant, a_ban, 2, &ban) != DE_OK ||
        de_backend_stmt_step(ban, &ban_row) != DE_OK ||
        tstmt(rc.c->db,
              "SELECT count(*), max(at) FROM moderation_warning WHERE tenant = ?1"
              " AND account_id = ?2",
              rc.tenant, a_acc, 1, &warn) != DE_OK ||
        de_backend_stmt_step(warn, &warn_row) != DE_OK) {
        de_backend_stmt_finalize(ban);
        de_backend_stmt_finalize(warn);
        fail_db(rc.c, resp, false);
        return;
    }
    const i64 warnings = warn_row ? de_backend_stmt_column_i64(warn, 0) : 0;
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("banned"));
    de_backend_jw_bool(jw, ban_row);
    de_backend_jw_key(jw, DE_STR("banned_since"));
    if (ban_row)
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(ban, 0));
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("ban_expires_at"));
    if (ban_row && !de_backend_stmt_column_is_null(ban, 1))
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(ban, 1));
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("ban_reason"));
    if (ban_row)
        de_backend_jw_string(jw, de_backend_stmt_column_text(ban, 2));
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("warnings"));
    de_backend_jw_i64(jw, warnings);
    de_backend_jw_key(jw, DE_STR("last_warning_at"));
    if (warnings > 0)
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(warn, 1));
    else
        de_backend_jw_null(jw);
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(ban);
    de_backend_stmt_finalize(warn);
}

/* Records a warning on a tenant account (DENG-1244): a moderation_warning row, a "warning"
 * notice the player reads from GET notices, and an audit entry, in one transaction. Answers
 * 200 {"account_id","warning","reason","at","warnings"}, the last being the account's count. */
static void warn_account(reqctx *rc, de_backend_response *resp, i64 account, de_str reason) {
    const i64 now = now_s(rc->c);
    if (de_backend_db_begin(rc->c->db) != DE_OK) {
        fail_db(rc->c, resp, false);
        return;
    }
    const arg a_w[] = {AI(account), AS(reason), AI(rc->caller), AI(now)};
    const arg a_n[] = {AI(account)};
    i64 id = 0, count = 0;
    bool found = false;
    bool ok = tq(rc->c->db,
                 "INSERT INTO moderation_warning(tenant, account_id, reason, warned_by, at)"
                 " VALUES(?1,?2,?3,?4,?5)",
                 rc->tenant, a_w, 4, NULL, NULL) == DE_OK &&
              tq(rc->c->db,
                 "SELECT max(id) FROM moderation_warning WHERE tenant = ?1 AND account_id = ?2",
                 rc->tenant, a_n, 1, &id, &found) == DE_OK &&
              tq(rc->c->db,
                 "SELECT count(*) FROM moderation_warning WHERE tenant = ?1 AND account_id = ?2",
                 rc->tenant, a_n, 1, &count, &found) == DE_OK &&
              notice(rc->c, rc->tenant, account, 0, "warning", reason) == DE_OK &&
              mod_audit(rc->c, rc->tenant, rc->caller, "warn", "account", account, reason) ==
                  DE_OK &&
              de_backend_db_commit(rc->c->db) == DE_OK;
    if (!ok) {
        fail_db(rc->c, resp, true);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("warning"));
    de_backend_jw_i64(jw, id);
    de_backend_jw_key(jw, DE_STR("reason"));
    de_backend_jw_string(jw, reason);
    de_backend_jw_key(jw, DE_STR("at"));
    de_backend_jw_i64(jw, now);
    de_backend_jw_key(jw, DE_STR("warnings"));
    de_backend_jw_i64(jw, count);
    de_backend_jw_object_end(jw);
}

/* 200 {"account_id","banned"} for an unban; a ban adds "scope": "tenant", "expires_at" (null for
 * none) and "already_banned" (DENG-1256: true when the account was already banned and nothing
 * changed). */
static void respond_ban(de_backend_response *resp, i64 account, bool ban, i64 expires_at,
                        bool already) {
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("banned"));
    de_backend_jw_bool(jw, ban);
    if (ban) {
        de_backend_jw_key(jw, DE_STR("scope"));
        de_backend_jw_cstr(jw, "tenant");
        de_backend_jw_key(jw, DE_STR("expires_at"));
        if (expires_at > 0)
            de_backend_jw_i64(jw, expires_at);
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("already_banned"));
        de_backend_jw_bool(jw, already);
    }
    de_backend_jw_object_end(jw);
}

static void h_account_action(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    de_str reason;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, &reason))
        return;
    const de_str action = de_backend_request_param(req, "action");
    const bool ban = de_str_eq(action, DE_STR("ban"));
    const bool warn = de_str_eq(action, DE_STR("warn"));
    if (!ban && !warn && !de_str_eq(action, DE_STR("unban"))) {
        fail(resp, 404, "unknown_action", "the action is warn, ban or unban");
        return;
    }
    i64 account = 0;
    if (!load_account(&rc, req, resp, &account))
        return;
    if (account == rc.caller) {
        fail(resp, 409, "own_account",
             warn ? "you cannot warn yourself" : "you cannot ban yourself");
        return;
    }
    if (warn) {
        warn_account(&rc, resp, account, reason);
        return;
    }
    /* "scope": "tenant" (the default) only. A deployment ban is the operator's, through the admin
     * scope; a tenant moderator or admin asking for one gets 403 (DBE-R45.AC3). "expires_at":
     * Unix seconds in the future, or absent / null for no expiry (AC5). */
    const de_backend_json *body = NULL;
    i64 expires_at = 0;
    if (ban) {
        if (de_backend_request_json(req, resp, &body) != DE_OK)
            return;
        de_str scope = {NULL, 0};
        bool has_scope = false;
        if (!get_str(body, "scope", &scope, &has_scope)) {
            fail(resp, 400, "invalid_scope", "scope is \"tenant\" or \"deployment\"");
            return;
        }
        if (has_scope && de_str_eq(scope, DE_STR("deployment"))) {
            fail(resp, 403, "operator_required",
                 "a deployment ban needs the deployment operator role");
            return;
        }
        if (has_scope && !de_str_eq(scope, DE_STR("tenant"))) {
            fail(resp, 400, "invalid_scope", "scope is \"tenant\" or \"deployment\"");
            return;
        }
        const de_backend_json *ev = de_backend_json_get(body, "expires_at");
        if (ev && de_backend_json_type_of(ev) != DE_BACKEND_JSON_NULL &&
            (!de_backend_json_i64(ev, &expires_at) || expires_at <= now_s(rc.c))) {
            fail(resp, 400, "invalid_expiry", "expires_at must be a future Unix time in seconds");
            return;
        }
    }
    if (de_backend_db_begin(rc.c->db) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    bool ok;
    if (ban) {
        /* DENG-1256: a ban on an account already banned here (a ban in force now) is idempotent.
         * It answers 200 "already_banned": true with the ban in force, and changes nothing: no
         * new ban row values and no audit row. An expired ban counts as not banned. The check
         * runs inside the BEGIN IMMEDIATE transaction, so two concurrent bans write one row. */
        de__ban cur = {0};
        if (ban_check(account, rc.tenant, &cur, rc.c) != DE_OK) {
            fail_db(rc.c, resp, true);
            return;
        }
        if (cur.banned) {
            (void)de_backend_db_rollback(rc.c->db);
            respond_ban(resp, account, true, cur.expires_at, true);
            return;
        }
        /* A tenant ban: only this tenant's routes refuse it (DBE-R9.AC4, DBE-R45.AC1). */
        const arg args[] = {AI(account), AS(reason), AI(rc.caller), AI(now_s(rc.c)),
                            expires_at > 0 ? AI(expires_at) : ANULL};
        ok = tq(rc.c->db,
                "INSERT INTO tenant_ban(tenant, account_id, reason, banned_by, at, expires_at)"
                " VALUES(?1,?2,?3,?4,?5,?6) ON CONFLICT(tenant, account_id) DO UPDATE SET"
                " reason = excluded.reason, banned_by = excluded.banned_by, at = excluded.at,"
                " expires_at = excluded.expires_at",
                rc.tenant, args, 5, NULL, NULL) == DE_OK;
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
    respond_ban(resp, account, ban, expires_at, false);
}

static void h_audit(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc) || !moderator(&rc, req, resp, NULL))
        return;
    de_backend_page pg;
    if (!list_page(req, resp, 1, &pg))
        return;
    /* DENG-1248: "item" keeps the rows that target that item; "account" the rows it acted in,
     * targeted, or (for an item action) owns the item of. 0 = no filter. */
    i64 f_item = 0, f_account = 0;
    const de_str q_item = de_backend_request_query(req, "item");
    const de_str q_account = de_backend_request_query(req, "account");
    if ((q_item.len && !parse_id(q_item, &f_item)) ||
        (q_account.len && !parse_id(q_account, &f_account))) {
        fail(resp, 400, "invalid_filter", "item and account are positive ids");
        return;
    }
    const arg args[] = {AI(pg.keys[0]), AI(f_item), AI(f_account), AI((i64)pg.limit + 1)};
    de_backend_stmt *st = NULL;
    if (tstmt(rc.c->db,
              "SELECT id, at, actor, action, target_kind, target, reason, owner, version"
              " FROM moderation_audit WHERE tenant = ?1 AND id < ?2"
              " AND (?3 = 0 OR (target_kind = 'item' AND target = ?3))"
              " AND (?4 = 0 OR actor = ?4 OR (target_kind = 'account' AND target = ?4)"
              "      OR (target_kind = 'item' AND owner = ?4))"
              " ORDER BY id DESC LIMIT ?5",
              rc.tenant, args, 4, &st) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("audit"));
    de_backend_jw_array_begin(jw);
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    for (;;) {
        bool row = false;
        if (de_backend_stmt_step(st, &row) != DE_OK) {
            de_backend_stmt_finalize(st);
            fail_db(rc.c, resp, false);
            return;
        }
        if (!row)
            break;
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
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
        de_backend_jw_key(jw, DE_STR("owner")); /* an item target's owner, else null */
        if (de_backend_stmt_column_is_null(st, 7))
            de_backend_jw_null(jw);
        else
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 7));
        /* DENG-1261: the version a listing action concerned, else null. */
        de_backend_jw_key(jw, DE_STR("version"));
        if (de_backend_stmt_column_is_null(st, 8))
            de_backend_jw_null(jw);
        else
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 8));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
    de_backend_jw_object_end(jw);
}

/* GET content-types/{type}: the type's metadata schema, filters and limits (DBE-R24.AC2). */
static void h_type_schema(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_str type = de_backend_request_param(req, "type");
    const ctype *t = valid_type_id(type) ? find_type(rc.c, rc.tenant, type) : NULL;
    if (!t) {
        fail(resp, 404, "unknown_type", "this game has no such content type");
        return;
    }
    policy pol;
    if (policy_of(rc.c, rc.tenant, t, &pol) != DE_OK) {
        fail_db(rc.c, resp, false);
        return;
    }
    write_schema(t, &pol, de_backend_respond_writer(resp, 200));
}

/* ---------- Public API ---------- */

de_result de_backend_content_register_type(de_backend_content *c,
                                           const de_backend_content_type_desc *d) {
    if (!c || !d || !d->id || !valid_type_id(de_str_from_cstr(d->id)))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_register_type: bad type id");
    if (d->tenant && (!d->tenant[0] || strlen(d->tenant) > TENANT_ID_MAX))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_register_type: bad tenant");
    if (d->max_version_bytes > DE_BACKEND_CONTENT_VERSION_MAX ||
        d->max_item_bytes > DE_BACKEND_CONTENT_ITEM_MAX ||
        d->max_account_bytes > DE_BACKEND_CONTENT_ACCOUNT_MAX ||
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
    memset(t, 0, sizeof *t);
    snprintf(t->id, sizeof t->id, "%s", d->id);
    snprintf(t->tenant, sizeof t->tenant, "%s", tenant);
    t->d = *d;
    t->d.id = t->id;
    t->d.tenant = d->tenant ? t->tenant : NULL;
    /* The metadata schema comes from the reflected struct (DBE-R24). */
    de_result r = derive_schema(t, d);
    if (r == DE_OK && t->has_schema)
        r = schema_sync(c, t);
    if (r != DE_OK)
        c->type_count--;
    return r;
}

de_result de_backend_content_write_schema(const de_backend_content *c, const char *tenant,
                                          const char *type, de_backend_jw *jw) {
    if (!c || !tenant || !type || !jw)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_write_schema: NULL argument");
    const ctype *t = find_type(c, de_str_from_cstr(tenant), de_str_from_cstr(type));
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_content_write_schema: no type '%s'", type);
    policy pol;
    DE_TRY(policy_of((de_backend_content *)c, de_str_from_cstr(tenant), t, &pol));
    write_schema(t, &pol, jw);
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
              " AND (data IS NOT NULL OR blob = 1)",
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
             "UPDATE content_version SET data = NULL, blob = 0, collected_at = ?1"
             " WHERE (data IS NOT NULL OR blob = 1)"
             " AND EXISTS (SELECT 1 FROM content_item i WHERE i.id = content_version.item_id"
             " AND i.latest <> content_version.version"
             " AND i.listed_version <> content_version.version"
             " AND i.pending_version <> content_version.version AND i.state <> ?2)"
             " AND NOT EXISTS (SELECT 1 FROM content_pin p WHERE p.item_id ="
             " content_version.item_id AND p.version = content_version.version)"
             " AND NOT EXISTS (SELECT 1 FROM moderation_queue m WHERE m.item_id ="
             " content_version.item_id AND m.version = content_version.version"
             " AND m.status = 'open')",
             args, 2));
    if (removed)
        *removed = (u32)de_backend_db_changes(c->db);
    /* Blobs no kept version names, and uploads past their expiry (DBE-R4). */
    DE_TRY(q(c->db,
             "DELETE FROM content_blob WHERE NOT EXISTS (SELECT 1 FROM content_version v"
             " WHERE v.tenant = content_blob.tenant AND v.hash = content_blob.hash AND v.blob = 1)",
             NULL, 0));
    const arg a_now[] = {AI(now_s(c))};
    DE_TRY(q(c->db,
             "DELETE FROM content_upload_chunk WHERE upload_id IN (SELECT id FROM content_upload"
             " WHERE expires_at <= ?1)",
             a_now, 1));
    DE_TRY(q(c->db, "DELETE FROM content_upload WHERE expires_at <= ?1", a_now, 1));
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
    c->hook_clock = desc->hook_clock;
    c->hook_clock_user = desc->hook_clock_user;
    if ((u32)desc->hook_isolation > (u32)DE_BACKEND_HOOK_ISOLATION_IN_PROCESS) {
        DE_FREE(alloc, c, sizeof *c);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_content_create: bad hook_isolation");
    }
    if (desc->hook_isolation == DE_BACKEND_HOOK_ISOLATION_PROCESS && !de__hook_worker_available()) {
        DE_FREE(alloc, c, sizeof *c);
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "de_backend_content_create: hook worker processes are not available "
                       "here (Windows: call de_backend_hook_worker_main() first in main())");
    }
    c->hook_process = desc->hook_isolation != DE_BACKEND_HOOK_ISOLATION_IN_PROCESS &&
                      de__hook_worker_available();
    c->log_cat = de_log_register_category("content_hooks", DE_LOG_INFO);
    de_result r = de_backend_db_migrate(
        c->db, "content", k_content_migrations,
        (u32)(sizeof k_content_migrations / sizeof k_content_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"content", section_validate, section_apply,
                                                    section_remove, c};
        r = de_backend_tenancy_add_section(c->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_section_desc hooks = {"hooks", hooks_validate, hooks_apply,
                                                      hooks_remove, c};
        r = de_backend_tenancy_add_section(c->tc, &hooks);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "content",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = c,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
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
        {DE_BACKEND_POST, "items/{id}/uploads", h_upload_start, SMALL_BODY,
         DE_BACKEND_CLASS_UPLOAD},
        {DE_BACKEND_GET, "items/{id}/uploads/{upload}", h_upload_get, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_DELETE, "items/{id}/uploads/{upload}", h_upload_cancel, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_PUT, "items/{id}/uploads/{upload}/chunks/{n}", h_upload_chunk, CHUNK_MAX,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/uploads/{upload}/complete", h_upload_complete, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}/versions", h_versions, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}/versions/{v}", h_version, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/publish", h_publish, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/withdraw", h_withdraw, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/share-code/rotate", h_share_rotate, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_PUT, "items/{id}/rating", h_rate_put, SMALL_BODY, DE_BACKEND_CLASS_API},
        {DE_BACKEND_DELETE, "items/{id}/rating", h_rate_delete, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "items/{id}/ratings", h_ratings, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "items/{id}/reports", h_report, 0, DE_BACKEND_CLASS_REPORTS},
        {DE_BACKEND_GET, "notices", h_notices, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/queue", h_queue, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/queue/{entry}/{action}", h_queue_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/items/{id}", h_mod_item, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/items/{id}/{action}", h_item_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/accounts/{account_id}", h_mod_account, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, "moderation/accounts/{account_id}/{action}", h_account_action, 0,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "moderation/audit", h_audit, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "content-types/{type}", h_type_schema, 0, DE_BACKEND_CLASS_API},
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
    /* Requests parked on a hook call answer now; then the lanes kill their workers and end. */
    de__backend_server_cancel_waits(c->srv, c, "hook_failed", "the content service stopped");
    de__hook_lanes_destroy(c->lanes);
    DE_FREE(c->alloc, c, sizeof *c);
}
