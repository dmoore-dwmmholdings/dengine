/* tenancy.c: de_backend multi-tenancy (DENG-949, Disegno DBE-R10, DBE-R11, DBE-R12, DBE-R41).
 *
 * Tenant configs: a config is checked as a whole (every error is listed, with its path) before
 * anything changes; a valid one is applied to the server, the auth module, the rate limits and
 * the registered sections, then stored, so the next start loads it again. Operators drive it
 * through the admin routes (and the de-backend-admin CLI) while the service runs.
 *
 * Roles: per tenant (player, creator, moderator, admin) in tenant_role, and the deployment
 * operator in deployment_operator. Only the auth hook's operator check opens the admin scope.
 *
 * Removal: an export first (it hands out a single-use removal code, valid 10 minutes), then
 * DELETE with that code purges every registered data source in one transaction. Accounts and
 * credentials are deployment-wide (DBE-R40) and stay. */
#include "backend_internal.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SECTIONS_MAX        32u
#define DATA_MAX            16u
#define SECTION_KEY_MAX     32u
#define ERRORS_MAX          64u
#define CONFIG_BODY_MAX     262144u
#define REMOVAL_TTL_S       600
#define REMOVAL_CODE_BYTES  16u
#define BLOB_KEY_MAX        400u
#define TENANT_ID_MAX       32u
#define MAX_BODY_LIMIT      67108864u
#define AUDIENCES_MAX       16u

typedef struct section {
    char key[SECTION_KEY_MAX + 1];
    de_backend_tenant_section_desc d;
} section;

typedef struct data_src {
    char name[SECTION_KEY_MAX + 1];
    de_backend_tenant_data_desc d;
} data_src;

struct de_backend_tenancy {
    const de_allocator *alloc;
    u32 tag;
    de_backend_server *srv;
    de_backend_db *db;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_clock_fn clock;
    void *clock_user;
    section sections[SECTIONS_MAX];
    u32 section_count;
    data_src data[DATA_MAX];
    u32 data_count;
};

struct de_backend_config_errors {
    de_backend_jw *jw; /* NULL: only counted */
    u32 count;
};

static const de_backend_migration k_tenancy_migrations[] = {
    {1, "CREATE TABLE tenant_config(tenant TEXT PRIMARY KEY, config TEXT,"
        " state TEXT NOT NULL DEFAULT 'active', updated_at INTEGER NOT NULL) STRICT;"
        "CREATE TABLE tenant_role(tenant TEXT NOT NULL, account_id INTEGER NOT NULL,"
        " role TEXT NOT NULL, granted_at INTEGER NOT NULL, granted_by INTEGER,"
        " PRIMARY KEY(tenant, account_id, role)) STRICT;"
        "CREATE TABLE deployment_operator(account_id INTEGER PRIMARY KEY,"
        " granted_at INTEGER NOT NULL) STRICT;"
        "CREATE TABLE tenant_removal(tenant TEXT PRIMARY KEY, code_hash BLOB NOT NULL,"
        " expires_at INTEGER NOT NULL) STRICT;"
        "CREATE TABLE tenancy_audit(id INTEGER PRIMARY KEY, at INTEGER NOT NULL, actor INTEGER,"
        " tenant TEXT, event TEXT NOT NULL, detail TEXT) STRICT;"},
    /* DENG-994: deployment bans, issued by an operator, block every tenant (DBE-R45). */
    {2, "CREATE TABLE deployment_ban(account_id INTEGER PRIMARY KEY, reason TEXT NOT NULL,"
        " banned_by INTEGER NOT NULL, at INTEGER NOT NULL, expires_at INTEGER) STRICT;"},
};

static const char *const k_role_names[] = {"player", "creator", "moderator", "admin"};

const char *de_backend_role_name(de_backend_role role) {
    return (u32)role < (u32)DE_BACKEND_ROLE_COUNT_ ? k_role_names[role] : "";
}

static bool role_from(de_str s, de_backend_role *out) {
    for (u32 i = 0; i < (u32)DE_BACKEND_ROLE_COUNT_; ++i) {
        if (de_str_eq(s, de_str_from_cstr(k_role_names[i]))) {
            *out = (de_backend_role)i;
            return true;
        }
    }
    return false;
}

/* ---------- Small helpers ---------- */

static i64 now_s(const de_backend_tenancy *tc) {
    return tc->clock ? tc->clock(tc->clock_user) : (i64)time(NULL);
}

static void fail(de_backend_response *resp, u16 status, const char *code, const char *msg) {
    de_backend_respond_error(resp, status, code, msg, (de_str){NULL, 0});
}

static void fail_db(de_backend_tenancy *tc, de_backend_response *resp, bool in_tx) {
    if (in_tx)
        (void)de_backend_db_rollback(tc->db);
    de_error_clear();
    fail(resp, 500, "internal_error", "storage error");
}

static bool valid_tenant_id(de_str id) {
    if (id.len < 2 || id.len > TENANT_ID_MAX || !(id.ptr[0] >= 'a' && id.ptr[0] <= 'z'))
        return false;
    for (size_t i = 1; i < id.len; ++i) {
        const char c = id.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return !de_str_eq(id, DE_STR("account"));
}

static bool valid_key(const char *k) {
    const size_t n = strlen(k);
    if (n < 1 || n > SECTION_KEY_MAX || !(k[0] >= 'a' && k[0] <= 'z'))
        return false;
    for (size_t i = 1; i < n; ++i) {
        const char c = k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

/* Copies `s` into a NUL-terminated buffer; false when it does not fit. */
static bool to_cstr(de_str s, char *out, size_t cap) {
    if (s.len + 1 > cap)
        return false;
    if (s.len)
        memcpy(out, s.ptr, s.len);
    out[s.len] = '\0';
    return true;
}

/* A decimal account id of 1..18 digits. */
static bool parse_account(de_str s, i64 *out) {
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

/* ---------- Tiny query runner (literal SQL only; see check_backend_sql) ---------- */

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

static de_result bind_args(de_backend_stmt *st, const arg *args, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        de_result r = DE_OK;
        switch (args[i].t) {
        case A_I64: r = de_backend_stmt_bind_i64(st, i + 1, args[i].i); break;
        case A_TEXT: r = de_backend_stmt_bind_text(st, i + 1, args[i].s); break;
        case A_BLOB:
            r = de_backend_stmt_bind_blob(st, i + 1, args[i].s.ptr, args[i].s.len);
            break;
        case A_NULL: r = de_backend_stmt_bind_null(st, i + 1); break;
        }
        if (r != DE_OK)
            return r;
    }
    return DE_OK;
}

static de_result q(de_backend_db *db, const char *sql, const arg *args, u32 n, i64 *out,
                   bool *found) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, sql, &st));
    de_result r = bind_args(st, args, n);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row && out)
        *out = de_backend_stmt_column_is_null(st, 0) ? INT64_MIN : de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    if (found)
        *found = row;
    return r;
}

/* Records a tenancy event in tenancy_audit and in the hash-chained audit log (DBE-R37). The
 * audit-log target is `account` ("account:<n>") when it is > 0, else the tenant, else the
 * deployment. The reason comes from the admin request's ?reason= (auditlog.c). */
static de_result audit_t(de_backend_db *db, i64 at, i64 actor, const char *tenant,
                         const char *event, const char *detail, i64 account) {
    const arg args[] = {AI(at), actor > 0 ? AI(actor) : ANULL, tenant ? AC(tenant) : ANULL,
                        AC(event), detail ? AC(detail) : ANULL};
    DE_TRY(q(db,
             "INSERT INTO tenancy_audit(at, actor, tenant, event, detail) VALUES(?1,?2,?3,?4,?5)",
             args, 5, NULL, NULL));
    char target[48];
    if (account > 0)
        (void)snprintf(target, sizeof target, "account:%lld", (long long)account);
    else if (tenant)
        (void)snprintf(target, sizeof target, "tenant:%.32s", tenant);
    else
        (void)snprintf(target, sizeof target, "deployment");
    char action[64];
    (void)snprintf(action, sizeof action, "tenancy:%s", event);
    de_backend_auditlog_entry e = {0};
    e.actor = actor > 0 ? actor : 0;
    e.tenant = tenant ? de_str_from_cstr(tenant) : (de_str){NULL, 0};
    e.target = de_str_from_cstr(target);
    e.action = de_str_from_cstr(action);
    e.detail = detail ? de_str_from_cstr(detail) : (de_str){NULL, 0};
    e.at = at;
    return de_backend_auditlog_append(db, &e);
}

static de_result audit(de_backend_tenancy *tc, i64 actor, const char *tenant, const char *event,
                       const char *detail) {
    return audit_t(tc->db, now_s(tc), actor, tenant, event, detail, 0);
}

/* ---------- JSON helpers ---------- */

/* Writes a parsed value back out (canonical form: no whitespace, keys in their order). */
static void write_value(de_backend_jw *jw, const de_backend_json *v) {
    switch (de_backend_json_type_of(v)) {
    case DE_BACKEND_JSON_NULL: de_backend_jw_null(jw); break;
    case DE_BACKEND_JSON_FALSE: de_backend_jw_bool(jw, false); break;
    case DE_BACKEND_JSON_TRUE: de_backend_jw_bool(jw, true); break;
    case DE_BACKEND_JSON_NUMBER: {
        i64 i = 0;
        if (de_backend_json_i64(v, &i))
            de_backend_jw_i64(jw, i);
        else
            de_backend_jw_f64(jw, de_backend_json_number(v));
        break;
    }
    case DE_BACKEND_JSON_STRING: de_backend_jw_string(jw, de_backend_json_string(v)); break;
    case DE_BACKEND_JSON_ARRAY: {
        de_backend_jw_array_begin(jw);
        const u32 n = de_backend_json_count(v);
        for (u32 i = 0; i < n; ++i)
            write_value(jw, de_backend_json_at(v, i));
        de_backend_jw_array_end(jw);
        break;
    }
    default: {
        de_backend_jw_object_begin(jw);
        const u32 n = de_backend_json_count(v);
        for (u32 i = 0; i < n; ++i) {
            de_backend_jw_key(jw, de_backend_json_key_at(v, i));
            write_value(jw, de_backend_json_at(v, i));
        }
        de_backend_jw_object_end(jw);
        break;
    }
    }
}

/* Writes the stored config text as a value (null when there is none or it no longer parses). */
static void write_stored(de_backend_tenancy *tc, de_backend_jw *jw, de_str text) {
    de_backend_json_doc *doc = NULL;
    if (text.len == 0 ||
        de_backend_json_parse(tc->alloc, text, 0, &doc, NULL) != DE_OK) {
        de_error_clear();
        de_backend_jw_null(jw);
        return;
    }
    write_value(jw, de_backend_json_doc_root(doc));
    de_backend_json_doc_destroy(doc);
}

/* ---------- Config errors ---------- */

void de_backend_config_error(de_backend_config_errors *errs, const char *path,
                             const char *message) {
    if (!errs)
        return;
    if (errs->jw && errs->count < ERRORS_MAX) {
        de_backend_jw_object_begin(errs->jw);
        de_backend_jw_key(errs->jw, DE_STR("path"));
        de_backend_jw_cstr(errs->jw, path ? path : "");
        de_backend_jw_key(errs->jw, DE_STR("message"));
        de_backend_jw_cstr(errs->jw, message ? message : "invalid");
        de_backend_jw_object_end(errs->jw);
    }
    errs->count++;
}

/* ---------- Validation ---------- */

static bool is_int(const de_backend_json *v, i64 lo, i64 hi, i64 *out) {
    i64 i = 0;
    if (!v || de_backend_json_type_of(v) != DE_BACKEND_JSON_NUMBER || !de_backend_json_i64(v, &i))
        return false;
    if (i < lo || i > hi)
        return false;
    if (out)
        *out = i;
    return true;
}

static bool is_type(const de_backend_json *v, de_backend_json_type t) {
    return v && de_backend_json_type_of(v) == t;
}

static bool is_object(const de_backend_json *v) {
    if (!v)
        return false;
    const de_backend_json_type t = de_backend_json_type_of(v);
    return t != DE_BACKEND_JSON_NULL && t != DE_BACKEND_JSON_FALSE && t != DE_BACKEND_JSON_TRUE &&
           t != DE_BACKEND_JSON_NUMBER && t != DE_BACKEND_JSON_STRING &&
           t != DE_BACKEND_JSON_ARRAY;
}

static bool printable(de_str s, size_t max) {
    if (s.len < 1 || s.len > max)
        return false;
    for (size_t i = 0; i < s.len; ++i) {
        if ((unsigned char)s.ptr[i] < 0x20 || s.ptr[i] == 0x7f)
            return false;
    }
    return true;
}

static u32 provider_bit(de_str s) {
    if (de_str_eq(s, DE_STR("apple")))
        return DE_BACKEND_AUTH_APPLE;
    if (de_str_eq(s, DE_STR("steam")))
        return DE_BACKEND_AUTH_STEAM;
    if (de_str_eq(s, DE_STR("device")))
        return DE_BACKEND_AUTH_DEVICE;
    if (de_str_eq(s, DE_STR("dev")))
        return DE_BACKEND_AUTH_DEV;
    return 0;
}

/* "json_limits" (DENG-1149, DBE-R30): the tenant's downward-only JSON caps. Each key is optional;
 * a value above the server's limit is accepted and clamped per request, so it never raises one. */
typedef struct json_cap_key {
    const char *key;
    i64 hi;
    size_t off;
} json_cap_key;

static const json_cap_key k_json_caps[] = {
    {"max_depth", DE_BACKEND_JSON_DEPTH_MAX, offsetof(de_backend_json_caps, max_depth)},
    {"max_string_bytes", 0xffffffffll, offsetof(de_backend_json_caps, max_string_bytes)},
    {"max_array_len", 0xffffffffll, offsetof(de_backend_json_caps, max_array_len)},
    {"max_members", 0xffffffffll, offsetof(de_backend_json_caps, max_members)},
    {"max_values", 0xffffffffll, offsetof(de_backend_json_caps, max_values)},
};
#define JSON_CAP_KEYS (sizeof k_json_caps / sizeof k_json_caps[0])

static void validate_json_limits(const de_backend_json *jl, de_backend_config_errors *errs) {
    if (!is_object(jl)) {
        de_backend_config_error(errs, "json_limits", "must be an object");
        return;
    }
    const u32 n = de_backend_json_count(jl);
    for (u32 i = 0; i < n; ++i) {
        const de_str k = de_backend_json_key_at(jl, i);
        const json_cap_key *ck = NULL;
        for (size_t c = 0; c < JSON_CAP_KEYS; ++c) {
            if (de_str_eq(k, de_str_from_cstr(k_json_caps[c].key)))
                ck = &k_json_caps[c];
        }
        char path[64];
        (void)snprintf(path, sizeof path, "json_limits.%.*s", (int)(k.len < 40 ? k.len : 40),
                       k.ptr ? k.ptr : "");
        if (!ck) {
            de_backend_config_error(errs, path, "unknown key");
        } else if (!is_int(de_backend_json_at(jl, i), 1, ck->hi, NULL)) {
            de_backend_config_error(errs, path,
                                    ck->hi == DE_BACKEND_JSON_DEPTH_MAX
                                        ? "must be an integer of 1 to 256"
                                        : "must be an integer of 1 to 4294967295");
        }
    }
}

/* Reads a validated "json_limits" (NULL = none: every field 0, the server's limits). */
static de_backend_json_caps read_json_limits(const de_backend_json *jl) {
    de_backend_json_caps c;
    memset(&c, 0, sizeof c);
    for (size_t i = 0; jl && i < JSON_CAP_KEYS; ++i) {
        i64 v = 0;
        if (is_int(de_backend_json_get(jl, k_json_caps[i].key), 1, k_json_caps[i].hi, &v))
            *(u32 *)(void *)((char *)&c + k_json_caps[i].off) = (u32)v;
    }
    return c;
}

static void validate_auth(const de_backend_json *a, bool dev_env, de_backend_config_errors *errs) {
    if (!is_object(a)) {
        de_backend_config_error(errs, "auth", "must be an object");
        return;
    }
    char path[64];
    u32 bits = 0;
    const u32 n = de_backend_json_count(a);
    for (u32 i = 0; i < n; ++i) {
        const de_str k = de_backend_json_key_at(a, i);
        if (de_str_eq(k, DE_STR("providers")) || de_str_eq(k, DE_STR("apple_audiences")) ||
            de_str_eq(k, DE_STR("steam_app_id")) || de_str_eq(k, DE_STR("steam_identity")))
            continue;
        char kb[40];
        snprintf(path, sizeof path, "auth.%s", to_cstr(k, kb, sizeof kb) ? kb : "?");
        de_backend_config_error(errs, path, "unknown key");
    }
    const de_backend_json *p = de_backend_json_get(a, "providers");
    if (!is_type(p, DE_BACKEND_JSON_ARRAY)) {
        de_backend_config_error(errs, "auth.providers", "must be an array of provider names");
    } else {
        for (u32 i = 0; i < de_backend_json_count(p); ++i) {
            const de_backend_json *e = de_backend_json_at(p, i);
            snprintf(path, sizeof path, "auth.providers[%u]", i);
            const u32 bit =
                is_type(e, DE_BACKEND_JSON_STRING) ? provider_bit(de_backend_json_string(e)) : 0;
            if (!bit)
                de_backend_config_error(errs, path,
                                        "must be \"apple\", \"steam\", \"device\" or \"dev\"");
            else if (bit == DE_BACKEND_AUTH_DEV && !dev_env)
                /* DBE-R26.AC3: the dev provider never reaches a production tenant. */
                de_backend_config_error(errs, path,
                                        "\"dev\" needs environment \"dev\" (dev mode only)");
            else if (bits & bit)
                de_backend_config_error(errs, path, "is listed twice");
            bits |= bit;
        }
    }
    const de_backend_json *aud = de_backend_json_get(a, "apple_audiences");
    if (aud) {
        if (!is_type(aud, DE_BACKEND_JSON_ARRAY) || de_backend_json_count(aud) > AUDIENCES_MAX) {
            de_backend_config_error(errs, "auth.apple_audiences",
                                    "must be an array of at most 16 strings");
        } else {
            for (u32 i = 0; i < de_backend_json_count(aud); ++i) {
                const de_backend_json *e = de_backend_json_at(aud, i);
                if (!is_type(e, DE_BACKEND_JSON_STRING) ||
                    !printable(de_backend_json_string(e), 255)) {
                    snprintf(path, sizeof path, "auth.apple_audiences[%u]", i);
                    de_backend_config_error(errs, path, "must be a string of 1 to 255 characters");
                }
            }
        }
    }
    if ((bits & DE_BACKEND_AUTH_APPLE) && (!is_type(aud, DE_BACKEND_JSON_ARRAY) ||
                                           de_backend_json_count(aud) == 0))
        de_backend_config_error(errs, "auth.apple_audiences", "\"apple\" needs an audience");
    const de_backend_json *app = de_backend_json_get(a, "steam_app_id");
    if (app && !is_int(app, 1, 0xffffffffll, NULL))
        de_backend_config_error(errs, "auth.steam_app_id", "must be an integer of 1 to 4294967295");
    if ((bits & DE_BACKEND_AUTH_STEAM) && !app)
        de_backend_config_error(errs, "auth.steam_app_id", "\"steam\" needs an app id");
    const de_backend_json *ident = de_backend_json_get(a, "steam_identity");
    if (ident &&
        (!is_type(ident, DE_BACKEND_JSON_STRING) || !printable(de_backend_json_string(ident), 64)))
        de_backend_config_error(errs, "auth.steam_identity",
                                "must be a string of 1 to 64 characters");
}

static const section *find_section(const de_backend_tenancy *tc, de_str key) {
    for (u32 i = 0; i < tc->section_count; ++i) {
        if (de_str_eq(key, de_str_from_cstr(tc->sections[i].key)))
            return &tc->sections[i];
    }
    return NULL;
}

/* Renders `v` as text with an allocator-owned writer (freed by the caller). */
static de_result value_text(de_backend_tenancy *tc, const de_backend_json *v, de_backend_jw **jw,
                            de_str *out) {
    DE_TRY(de_backend_jw_create(tc->alloc, jw));
    write_value(*jw, v);
    return de_backend_jw_text(*jw, out);
}

/* Checks the whole config. `url_id` (may be NULL) is the id the request named. `id_out` gets the
 * config's id when it is valid. */
static void validate(de_backend_tenancy *tc, const de_backend_json *root, const char *url_id,
                     char id_out[TENANT_ID_MAX + 1], de_backend_config_errors *errs) {
    id_out[0] = '\0';
    if (!is_object(root)) {
        de_backend_config_error(errs, "", "the config must be a JSON object");
        return;
    }
    const de_backend_json *id = de_backend_json_get(root, "id");
    if (!is_type(id, DE_BACKEND_JSON_STRING) || !valid_tenant_id(de_backend_json_string(id))) {
        de_backend_config_error(errs, "id",
                                "must be a tenant id: ^[a-z][a-z0-9_-]{1,31}$, not \"account\"");
    } else {
        (void)to_cstr(de_backend_json_string(id), id_out, TENANT_ID_MAX + 1);
        if (url_id && strcmp(url_id, id_out) != 0) {
            de_backend_config_error(errs, "id", "does not match the tenant in the request path");
            id_out[0] = '\0';
        }
    }
    if (!is_int(de_backend_json_get(root, "version"), 1, 1, NULL))
        de_backend_config_error(errs, "version", "must be 1");
    const de_backend_json *mb = de_backend_json_get(root, "max_body_bytes");
    if (mb && !is_int(mb, 1, MAX_BODY_LIMIT, NULL))
        de_backend_config_error(errs, "max_body_bytes", "must be an integer of 1 to 67108864");
    const de_backend_json *env = de_backend_json_get(root, "environment");
    bool dev_env = false;
    if (env) {
        const de_str e = is_type(env, DE_BACKEND_JSON_STRING) ? de_backend_json_string(env)
                                                              : (de_str){NULL, 0};
        dev_env = de_str_eq(e, DE_STR("dev"));
        if (!dev_env && !de_str_eq(e, DE_STR("production")))
            de_backend_config_error(errs, "environment", "must be \"production\" or \"dev\"");
    }
    const de_backend_json *auth = de_backend_json_get(root, "auth");
    if (auth)
        validate_auth(auth, dev_env, errs);
    const de_backend_json *jl = de_backend_json_get(root, "json_limits");
    if (jl)
        validate_json_limits(jl, errs);
    const de_backend_json *rl = de_backend_json_get(root, "rate_limits");
    if (rl) {
        if (!tc->rl) {
            de_backend_config_error(errs, "rate_limits", "rate limits are not set up here");
        } else if (!is_object(rl)) {
            de_backend_config_error(errs, "rate_limits", "must be an object");
        } else {
            de_backend_jw *jw = NULL;
            de_str text = {NULL, 0};
            const char *reason = NULL;
            if (value_text(tc, rl, &jw, &text) != DE_OK) {
                de_error_clear();
                de_backend_config_error(errs, "rate_limits", "could not be read");
            } else if (de__rl_validate_tenant_json(tc->rl, text, &reason) != DE_OK) {
                de_error_clear();
                de_backend_config_error(errs, "rate_limits", reason ? reason : "invalid");
            }
            de_backend_jw_destroy(jw);
        }
    }
    const u32 n = de_backend_json_count(root);
    for (u32 i = 0; i < n; ++i) {
        const de_str k = de_backend_json_key_at(root, i);
        if (de_str_eq(k, DE_STR("id")) || de_str_eq(k, DE_STR("version")) ||
            de_str_eq(k, DE_STR("max_body_bytes")) || de_str_eq(k, DE_STR("auth")) ||
            de_str_eq(k, DE_STR("rate_limits")) || de_str_eq(k, DE_STR("json_limits")) ||
            de_str_eq(k, DE_STR("environment")))
            continue;
        const section *s = find_section(tc, k);
        char kb[40];
        if (!s) {
            de_backend_config_error(errs, to_cstr(k, kb, sizeof kb) ? kb : "?", "unknown key");
            continue;
        }
        if (s->d.validate)
            s->d.validate(id_out, de_backend_json_at(root, i), errs, s->d.user);
    }
}

/* ---------- Apply ---------- */

static bool server_tenant(const de_backend_tenancy *tc, const char *id,
                          de_backend_tenant_info *out) {
    const u32 n = de_backend_server_tenant_count(tc->srv);
    for (u32 i = 0; i < n; ++i) {
        de_backend_tenant_info info;
        if (de_backend_server_tenant_info(tc->srv, i, &info) == DE_OK && strcmp(info.id, id) == 0) {
            if (out)
                *out = info;
            return true;
        }
    }
    return false;
}

static de_result apply_auth(de_backend_tenancy *tc, const char *id, const de_backend_json *a) {
    if (!a)
        return de_backend_auth_remove_tenant(tc->auth, id);
    de_backend_auth_tenant_desc d;
    memset(&d, 0, sizeof d);
    d.tenant = id;
    const de_backend_json *p = de_backend_json_get(a, "providers");
    for (u32 i = 0; i < de_backend_json_count(p); ++i)
        d.providers |= provider_bit(de_backend_json_string(de_backend_json_at(p, i)));
    char aud_buf[AUDIENCES_MAX][256];
    const char *aud[AUDIENCES_MAX];
    const de_backend_json *av = de_backend_json_get(a, "apple_audiences");
    const u32 an = av ? de_backend_json_count(av) : 0;
    for (u32 i = 0; i < an && i < AUDIENCES_MAX; ++i) {
        (void)to_cstr(de_backend_json_string(de_backend_json_at(av, i)), aud_buf[i], 256);
        aud[i] = aud_buf[i];
    }
    d.apple_audiences = an ? aud : NULL;
    d.apple_audience_count = an;
    i64 app = 0;
    if (is_int(de_backend_json_get(a, "steam_app_id"), 1, 0xffffffffll, &app))
        d.steam_app_id = (u32)app;
    char ident[65];
    const de_backend_json *iv = de_backend_json_get(a, "steam_identity");
    if (iv && to_cstr(de_backend_json_string(iv), ident, sizeof ident))
        d.steam_identity = ident;
    return de_backend_auth_set_tenant(tc->auth, &d);
}

/* Applies a validated config; `store` writes it to tenant_config. */
static de_result apply_valid(de_backend_tenancy *tc, const de_backend_json *root, const char *id,
                             bool store, i64 actor, bool *created) {
    i64 mb = 0;
    (void)is_int(de_backend_json_get(root, "max_body_bytes"), 1, MAX_BODY_LIMIT, &mb);
    de_backend_tenant_info info;
    const bool exists = server_tenant(tc, id, &info);
    de_backend_tenant_desc td = {id, (u32)mb, exists ? info.user : NULL,
                                 read_json_limits(de_backend_json_get(root, "json_limits"))};
    DE_TRY(exists ? de_backend_server_update_tenant(tc->srv, &td)
                  : de_backend_server_add_tenant(tc->srv, &td));
    if (created)
        *created = !exists;
    DE_TRY(apply_auth(tc, id, de_backend_json_get(root, "auth")));
    if (tc->rl) {
        const de_backend_json *rl = de_backend_json_get(root, "rate_limits");
        if (rl) {
            de_backend_jw *jw = NULL;
            de_str text = {NULL, 0};
            de_result r = value_text(tc, rl, &jw, &text);
            if (r == DE_OK)
                r = de_backend_ratelimit_set_tenant_json(tc->rl, id, text);
            de_backend_jw_destroy(jw);
            DE_TRY(r);
        } else {
            DE_TRY(de_backend_ratelimit_set_tenant(tc->rl, id, NULL));
        }
    }
    for (u32 i = 0; i < tc->section_count; ++i) {
        const section *s = &tc->sections[i];
        if (s->d.apply)
            DE_TRY(s->d.apply(id, de_backend_json_get(root, s->key), s->d.user));
    }
    if (!store)
        return DE_OK;
    de_backend_jw *jw = NULL;
    de_str text = {NULL, 0};
    de_result r = value_text(tc, root, &jw, &text);
    if (r == DE_OK) {
        const arg args[] = {AC(id), AS(text), AI(now_s(tc))};
        r = q(tc->db,
              "INSERT INTO tenant_config(tenant, config, state, updated_at) VALUES(?1,?2,'active',?3)"
              " ON CONFLICT(tenant) DO UPDATE SET config = excluded.config,"
              " updated_at = excluded.updated_at",
              args, 3, NULL, NULL);
    }
    de_backend_jw_destroy(jw);
    DE_TRY(r);
    return audit(tc, actor, id, exists ? "config_updated" : "tenant_added", NULL);
}

/* Parses, checks and (unless dry_run) applies. Writes one array of errors when `errors_jw`. */
static de_result apply_text(de_backend_tenancy *tc, de_str config, const char *url_id,
                            bool dry_run, i64 actor, de_backend_jw *errors_jw, bool *created,
                            char id_out[TENANT_ID_MAX + 1]) {
    de_backend_config_errors errs = {errors_jw, 0};
    if (errors_jw)
        de_backend_jw_array_begin(errors_jw);
    de_backend_json_doc *doc = NULL;
    de_backend_json_error perr = {0, NULL};
    id_out[0] = '\0';
    de_result r = de_backend_json_parse(tc->alloc, config, 0, &doc, &perr);
    if (r != DE_OK) {
        de_error_clear();
        char msg[96];
        snprintf(msg, sizeof msg, "not valid JSON (%s at byte %llu)",
                 perr.reason ? perr.reason : "error", (unsigned long long)perr.offset);
        de_backend_config_error(&errs, "", msg);
    } else {
        validate(tc, de_backend_json_doc_root(doc), url_id, id_out, &errs);
    }
    if (errors_jw)
        de_backend_jw_array_end(errors_jw);
    if (errs.count) {
        de_backend_json_doc_destroy(doc);
        return DE_FAIL(DE_ERR_PARSE, "tenant config: %u error(s)", errs.count);
    }
    r = dry_run ? DE_OK
                : apply_valid(tc, de_backend_json_doc_root(doc), id_out, true, actor, created);
    de_backend_json_doc_destroy(doc);
    return r;
}

de_result de_backend_tenancy_apply(de_backend_tenancy *tc, de_str config, bool dry_run,
                                   de_backend_jw *errors) {
    if (!tc)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_apply: NULL tenancy");
    char id[TENANT_ID_MAX + 1];
    return apply_text(tc, config, NULL, dry_run, 0, errors, NULL, id);
}

de_result de_backend_tenancy_load(de_backend_tenancy *tc) {
    if (!tc)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_load: NULL tenancy");
    de_result first = DE_OK;
    for (i64 off = 0;; ++off) {
        de_backend_stmt *st = NULL;
        DE_TRY(de_backend_db_prepare(tc->db,
                                     "SELECT tenant, config, state FROM tenant_config"
                                     " ORDER BY tenant LIMIT 1 OFFSET ?1",
                                     &st));
        bool row = false;
        de_result r = de_backend_stmt_bind_i64(st, 1, off);
        if (r == DE_OK)
            r = de_backend_stmt_step(st, &row);
        char id[TENANT_ID_MAX + 1] = {0};
        bool suspended = false;
        bool has_config = false;
        de_backend_json_doc *doc = NULL;
        if (r == DE_OK && row) {
            (void)to_cstr(de_backend_stmt_column_text(st, 0), id, sizeof id);
            suspended = de_str_eq(de_backend_stmt_column_text(st, 2), DE_STR("suspended"));
            has_config = !de_backend_stmt_column_is_null(st, 1);
            if (has_config &&
                de_backend_json_parse(tc->alloc, de_backend_stmt_column_text(st, 1), 0, &doc,
                                      NULL) != DE_OK)
                doc = NULL;
        }
        de_backend_stmt_finalize(st);
        DE_TRY(r);
        if (!row)
            break;
        if (has_config) {
            de_backend_config_errors errs = {NULL, 0};
            char vid[TENANT_ID_MAX + 1];
            if (doc)
                validate(tc, de_backend_json_doc_root(doc), id, vid, &errs);
            if (!doc || errs.count) {
                de_error_clear();
                if (first == DE_OK)
                    first = DE_FAIL(DE_ERR_PARSE,
                                    "de_backend_tenancy_load: the stored config of '%s' is not "
                                    "valid any more",
                                    id);
            } else {
                r = apply_valid(tc, de_backend_json_doc_root(doc), id, false, 0, NULL);
                if (r != DE_OK && first == DE_OK)
                    first = r;
            }
            de_backend_json_doc_destroy(doc);
        }
        if (suspended && server_tenant(tc, id, NULL))
            (void)de_backend_server_set_tenant_state(tc->srv, id, DE_BACKEND_TENANT_SUSPENDED);
    }
    return first;
}

/* ---------- Roles ---------- */

de_result de_backend_tenancy_has_role(de_backend_tenancy *tc, const char *tenant, i64 account_id,
                                      de_backend_role role, bool *out) {
    if (!tc || !tenant || !out || (u32)role >= (u32)DE_BACKEND_ROLE_COUNT_)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_has_role: bad argument");
    *out = false;
    if (role == DE_BACKEND_ROLE_PLAYER)
        return de__auth_account_in_tenant(tc->auth, account_id, tenant, out);
    const arg args[] = {AC(tenant), AI(account_id), AC(k_role_names[role])};
    return q(tc->db,
             "SELECT 1 FROM tenant_role WHERE tenant = ?1 AND account_id = ?2"
             " AND role IN (?3, 'admin')",
             args, 3, NULL, out);
}

bool de_backend_tenancy_require_role(de_backend_tenancy *tc, de_backend_request *req,
                                     de_backend_response *resp, de_backend_role role) {
    de_backend_principal p;
    if (!tc || !de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "sign in first");
        return false;
    }
    char tenant[TENANT_ID_MAX + 1];
    if (!to_cstr(de_backend_request_tenant(req), tenant, sizeof tenant) || !tenant[0]) {
        fail(resp, 403, "role_required", "this route has no tenant");
        return false;
    }
    bool ok = false;
    if (de_backend_tenancy_has_role(tc, tenant, p.account_id, role, &ok) != DE_OK) {
        fail_db(tc, resp, false);
        return false;
    }
    if (!ok) {
        char details[48];
        snprintf(details, sizeof details, "{\"role\":\"%s\"}", de_backend_role_name(role));
        de_backend_respond_error(resp, 403, "role_required", "your role does not allow this",
                                 de_str_from_cstr(details));
    }
    return ok;
}

static de_result grant_role(de_backend_tenancy *tc, const char *tenant, i64 account,
                            de_backend_role role, i64 actor) {
    if (role == DE_BACKEND_ROLE_PLAYER || (u32)role >= (u32)DE_BACKEND_ROLE_COUNT_)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "grant_role: only creator, moderator or admin");
    bool in = false;
    DE_TRY(de__auth_account_in_tenant(tc->auth, account, tenant, &in));
    if (!in)
        return DE_FAIL(DE_ERR_NOT_FOUND, "grant_role: the account has not signed in to '%s'",
                       tenant);
    const arg args[] = {AC(tenant), AI(account), AC(k_role_names[role]), AI(now_s(tc)),
                        actor > 0 ? AI(actor) : ANULL};
    DE_TRY(q(tc->db,
             "INSERT OR IGNORE INTO tenant_role(tenant, account_id, role, granted_at, granted_by)"
             " VALUES(?1,?2,?3,?4,?5)",
             args, 5, NULL, NULL));
    return audit_t(tc->db, now_s(tc), actor, tenant, "role_granted", k_role_names[role], account);
}

static de_result revoke_role(de_backend_tenancy *tc, const char *tenant, i64 account,
                             de_backend_role role, i64 actor) {
    if (role == DE_BACKEND_ROLE_PLAYER || (u32)role >= (u32)DE_BACKEND_ROLE_COUNT_)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "revoke_role: only creator, moderator or admin");
    const arg args[] = {AC(tenant), AI(account), AC(k_role_names[role])};
    DE_TRY(q(tc->db,
             "DELETE FROM tenant_role WHERE tenant = ?1 AND account_id = ?2 AND role = ?3", args,
             3, NULL, NULL));
    return audit_t(tc->db, now_s(tc), actor, tenant, "role_revoked", k_role_names[role], account);
}

de_result de_backend_tenancy_grant_role(de_backend_tenancy *tc, const char *tenant,
                                        i64 account_id, de_backend_role role) {
    if (!tc || !tenant)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_grant_role: NULL argument");
    return grant_role(tc, tenant, account_id, role, 0);
}

de_result de_backend_tenancy_revoke_role(de_backend_tenancy *tc, const char *tenant,
                                         i64 account_id, de_backend_role role) {
    if (!tc || !tenant)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_revoke_role: NULL argument");
    return revoke_role(tc, tenant, account_id, role, 0);
}

de_result de_backend_tenancy_is_operator(de_backend_tenancy *tc, i64 account_id, bool *out) {
    if (!tc || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_is_operator: NULL argument");
    const arg args[] = {AI(account_id)};
    return q(tc->db, "SELECT 1 FROM deployment_operator WHERE account_id = ?1", args, 1, NULL,
             out);
}

static de_result operator_check(i64 account_id, bool *is_operator, void *user) {
    return de_backend_tenancy_is_operator((de_backend_tenancy *)user, account_id, is_operator);
}

/* A deployment ban in force now: one without an expiry, or whose expiry is ahead (DBE-R45). */
static de_result deployment_ban_check(i64 account_id, de__ban *out, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    const arg args[] = {AI(account_id), AI(now_s(tc))};
    i64 exp = 0;
    out->banned = false;
    out->expires_at = 0;
    DE_TRY(q(tc->db,
             "SELECT coalesce(expires_at, 0) FROM deployment_ban WHERE account_id = ?1"
             " AND (expires_at IS NULL OR expires_at > ?2)",
             args, 2, &exp, &out->banned));
    if (out->banned)
        out->expires_at = exp;
    return DE_OK;
}

de_result de_backend_tenancy_is_deployment_banned(de_backend_tenancy *tc, i64 account_id,
                                                  bool *out) {
    if (!tc || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_tenancy_is_deployment_banned: NULL argument");
    de__ban b = {0};
    DE_TRY(deployment_ban_check(account_id, &b, tc));
    *out = b.banned;
    return DE_OK;
}

de_result de_backend_tenancy_grant_operator_db(de_backend_db *db, i64 account_id) {
    if (!db || account_id <= 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_grant_operator_db: bad argument");
    DE_TRY(de_backend_db_migrate(db, "tenancy", k_tenancy_migrations,
                                 (u32)(sizeof k_tenancy_migrations / sizeof k_tenancy_migrations[0])));
    const arg args[] = {AI(account_id), AI((i64)time(NULL))};
    DE_TRY(q(db, "INSERT OR IGNORE INTO deployment_operator(account_id, granted_at) VALUES(?1,?2)",
             args, 2, NULL, NULL));
    DE_TRY(de_backend_auditlog_migrate(db));
    char detail[32];
    (void)snprintf(detail, sizeof detail, "%lld", (long long)account_id);
    return audit_t(db, (i64)time(NULL), 0, NULL, "operator_granted_offline", detail, account_id);
}

/* ---------- Data-access layer (DBE-R10, DBE-R41) ---------- */

#define TENANT_SCOPED_TAG 1u

/* The tenant-scope scan runs once per cached SQL text (DENG-1427); the tenant id every call. */
static de_result tenant_sql_check(const char *sql, bool known_ok, void *user) {
    const bool scoped = known_ok || strstr(sql, "tenant = ?1") != NULL ||
                        (strstr(sql, "(tenant") != NULL && strstr(sql, "VALUES(?1") != NULL);
    if (!scoped)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_tenant_prepare: the statement is not scoped to tenant ?1");
    if (!valid_tenant_id(*(const de_str *)user))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenant_prepare: no tenant");
    return DE_OK;
}

de_result de_backend_tenant_prepare(de_backend_db *db, const char *sql, de_str tenant,
                                    de_backend_stmt **out) {
    if (!db || !sql || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenant_prepare: NULL argument");
    de_backend_stmt *st = NULL;
    DE_TRY(de__backend_db_prepare_checked(db, sql, TENANT_SCOPED_TAG, tenant_sql_check, &tenant,
                                          &st));
    const de_result r = de_backend_stmt_bind_text(st, 1, tenant);
    if (r != DE_OK) {
        de_backend_stmt_finalize(st);
        return r;
    }
    *out = st;
    return DE_OK;
}

de_result de_backend_request_prepare(de_backend_request *req, const char *sql,
                                     de_backend_stmt **out) {
    if (!req)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_request_prepare: NULL request");
    return de_backend_tenant_prepare(de_backend_server_db(de_backend_request_server(req)), sql,
                                     de_backend_request_tenant(req), out);
}

de_result de_backend_tenant_blob_path(de_str tenant, de_str key, char *out, size_t cap) {
    if (!out || !valid_tenant_id(tenant) || key.len < 1 || key.len > BLOB_KEY_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenant_blob_path: bad tenant or key");
    size_t seg = 0; /* length of the current segment */
    size_t seg_start = 0;
    for (size_t i = 0; i <= key.len; ++i) {
        const char c = i < key.len ? key.ptr[i] : '/';
        if (c == '/') {
            const de_str s = {key.ptr + seg_start, seg};
            if (seg == 0 || de_str_eq(s, DE_STR(".")) || de_str_eq(s, DE_STR("..")))
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "de_backend_tenant_blob_path: empty, . or .. segment");
            seg = 0;
            seg_start = i + 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenant_blob_path: bad character");
        seg++;
    }
    const size_t need = 2 + tenant.len + 1 + key.len + 1;
    if (cap < need)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenant_blob_path: buffer too small");
    memcpy(out, "t/", 2);
    memcpy(out + 2, tenant.ptr, tenant.len);
    out[2 + tenant.len] = '/';
    memcpy(out + 3 + tenant.len, key.ptr, key.len);
    out[need - 1] = '\0';
    return DE_OK;
}

/* ---------- Sections and data sources ---------- */

de_result de_backend_tenancy_add_section(de_backend_tenancy *tc,
                                         const de_backend_tenant_section_desc *d) {
    if (!tc || !d || !d->key || !valid_key(d->key) || !d->validate)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_add_section: bad section");
    const de_str k = de_str_from_cstr(d->key);
    if (de_str_eq(k, DE_STR("id")) || de_str_eq(k, DE_STR("version")) ||
        de_str_eq(k, DE_STR("max_body_bytes")) || de_str_eq(k, DE_STR("auth")) ||
        de_str_eq(k, DE_STR("rate_limits")) || de_str_eq(k, DE_STR("json_limits")) ||
            de_str_eq(k, DE_STR("environment")))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_add_section: '%s' is built in",
                       d->key);
    if (find_section(tc, k))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_backend_tenancy_add_section: '%s' exists",
                       d->key);
    if (tc->section_count >= SECTIONS_MAX)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_tenancy_add_section: too many sections");
    section *s = &tc->sections[tc->section_count++];
    snprintf(s->key, sizeof s->key, "%s", d->key);
    s->d = *d;
    s->d.key = s->key;
    return DE_OK;
}

de_result de_backend_tenancy_add_data(de_backend_tenancy *tc,
                                      const de_backend_tenant_data_desc *d) {
    if (!tc || !d || !d->name || !valid_key(d->name) || !d->export_fn || !d->purge_fn ||
        !d->account_export_fn || !d->account_purge_fn)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_add_data: bad data source");
    for (u32 i = 0; i < tc->data_count; ++i) {
        if (strcmp(tc->data[i].name, d->name) == 0)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_backend_tenancy_add_data: '%s' exists",
                           d->name);
    }
    if (tc->data_count >= DATA_MAX)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_tenancy_add_data: too many sources");
    data_src *s = &tc->data[tc->data_count++];
    snprintf(s->name, sizeof s->name, "%s", d->name);
    s->d = *d;
    s->d.name = s->name;
    return DE_OK;
}

/* ---------- Handlers ---------- */

static i64 actor_of(const de_backend_request *req) {
    de_backend_principal p;
    return de_backend_auth_principal(req, &p) ? p.account_id : 0;
}

/* The {id} parameter of an admin route, when it names a registered tenant; else answers 404. */
static bool admin_tenant(de_backend_tenancy *tc, de_backend_request *req,
                         de_backend_response *resp, char id[TENANT_ID_MAX + 1],
                         de_backend_tenant_info *info) {
    const de_str s = de_backend_request_param(req, "id");
    if (!valid_tenant_id(s) || !to_cstr(s, id, TENANT_ID_MAX + 1) || !server_tenant(tc, id, info)) {
        fail(resp, 404, "tenant_not_found", "no such tenant");
        return false;
    }
    return true;
}

static const char *state_name(de_backend_tenant_state s) {
    return s == DE_BACKEND_TENANT_SUSPENDED ? "suspended" : "active";
}

static void h_list(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    /* In the order tenants were added; the cursor holds the `order` of the last tenant sent, so a
     * tenant added or removed between pages moves nothing (DBE-R28.AC1). */
    de_backend_page pg;
    if (de_backend_page_read(req, resp, 50, 100, 1, &pg) != DE_OK) {
        de_error_clear();
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("tenants"));
    de_backend_jw_array_begin(jw);
    const u32 n = de_backend_server_tenant_count(tc->srv);
    u32 sent = 0;
    bool more = false;
    i64 last = 0;
    for (u32 i = 0; i < n; ++i) {
        de_backend_tenant_info info;
        if (de_backend_server_tenant_info(tc->srv, i, &info) != DE_OK)
            continue;
        if (pg.has_cursor && (i64)info.order <= pg.keys[0])
            continue;
        if (sent == pg.limit) {
            more = true;
            break;
        }
        ++sent;
        last = (i64)info.order;
        bool managed = false;
        const arg args[] = {AC(info.id)};
        if (q(tc->db, "SELECT 1 FROM tenant_config WHERE tenant = ?1 AND config IS NOT NULL",
              args, 1, NULL, &managed) != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("id"));
        de_backend_jw_cstr(jw, info.id);
        de_backend_jw_key(jw, DE_STR("state"));
        de_backend_jw_cstr(jw, state_name(info.state));
        de_backend_jw_key(jw, DE_STR("managed"));
        de_backend_jw_bool(jw, managed);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_page_write_next(jw, more, &last, 1);
    de_backend_jw_object_end(jw);
}

/* Writes the stored config of `id` (null when none) as the current value of `jw`. */
static de_result write_config(de_backend_tenancy *tc, de_backend_jw *jw, const char *id) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(tc->db, "SELECT config FROM tenant_config WHERE tenant = ?1",
                                 &st));
    bool row = false;
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(id));
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK) {
        if (row && !de_backend_stmt_column_is_null(st, 0))
            write_stored(tc, jw, de_backend_stmt_column_text(st, 0));
        else
            de_backend_jw_null(jw);
    }
    de_backend_stmt_finalize(st);
    return r;
}

static void h_show(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    char id[TENANT_ID_MAX + 1];
    de_backend_tenant_info info;
    if (!admin_tenant(tc, req, resp, id, &info))
        return;
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_cstr(jw, id);
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, state_name(info.state));
    de_backend_jw_key(jw, DE_STR("config"));
    if (write_config(tc, jw, id) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw_object_end(jw);
}

static void h_put(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    const de_str s = de_backend_request_param(req, "id");
    char url_id[TENANT_ID_MAX + 1];
    if (!valid_tenant_id(s) || !to_cstr(s, url_id, sizeof url_id)) {
        fail(resp, 400, "invalid_tenant_id", "the tenant id must be ^[a-z][a-z0-9_-]{1,31}$");
        return;
    }
    const bool dry_run = de_str_eq(de_backend_request_query(req, "dry_run"), DE_STR("true"));
    de_backend_jw *errors = NULL;
    if (de_backend_jw_create(tc->alloc, &errors) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw_object_begin(errors);
    de_backend_jw_key(errors, DE_STR("errors"));
    bool created = false;
    char id[TENANT_ID_MAX + 1];
    const de_result r = apply_text(tc, de_backend_request_body(req), url_id, dry_run,
                                   actor_of(req), errors, &created, id);
    de_backend_jw_object_end(errors);
    if (r == DE_ERR_PARSE) {
        de_error_clear();
        de_str text = {NULL, 0};
        if (de_backend_jw_text(errors, &text) != DE_OK)
            text = (de_str){NULL, 0};
        de_backend_respond_error(resp, 422, "invalid_config",
                                 "the config has errors; nothing was changed", text);
    } else if (r != DE_OK) {
        fail_db(tc, resp, false);
    } else {
        de_backend_jw *jw = de_backend_respond_writer(resp, 200);
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("id"));
        de_backend_jw_cstr(jw, url_id);
        de_backend_jw_key(jw, DE_STR("created"));
        de_backend_jw_bool(jw, created);
        de_backend_jw_key(jw, DE_STR("applied"));
        de_backend_jw_bool(jw, !dry_run);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_destroy(errors);
}

static void set_state(de_backend_tenancy *tc, de_backend_request *req, de_backend_response *resp,
                      de_backend_tenant_state state) {
    char id[TENANT_ID_MAX + 1];
    de_backend_tenant_info info;
    if (!admin_tenant(tc, req, resp, id, &info))
        return;
    const arg args[] = {AC(id), AC(state_name(state)), AI(now_s(tc))};
    if (q(tc->db,
          "INSERT INTO tenant_config(tenant, config, state, updated_at) VALUES(?1, NULL, ?2, ?3)"
          " ON CONFLICT(tenant) DO UPDATE SET state = excluded.state,"
          " updated_at = excluded.updated_at",
          args, 3, NULL, NULL) != DE_OK ||
        de_backend_server_set_tenant_state(tc->srv, id, state) != DE_OK ||
        audit(tc, actor_of(req), id, state == DE_BACKEND_TENANT_SUSPENDED ? "suspended" : "resumed",
              NULL) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_cstr(jw, id);
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, state_name(state));
    de_backend_jw_object_end(jw);
}

static void h_suspend(de_backend_request *req, de_backend_response *resp, void *user) {
    set_state((de_backend_tenancy *)user, req, resp, DE_BACKEND_TENANT_SUSPENDED);
}

static void h_resume(de_backend_request *req, de_backend_response *resp, void *user) {
    set_state((de_backend_tenancy *)user, req, resp, DE_BACKEND_TENANT_ACTIVE);
}

static de_result write_roles(de_backend_tenancy *tc, de_backend_jw *jw, const char *id) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(tc->db,
                                     "SELECT account_id, role, granted_at FROM tenant_role"
                                     " WHERE tenant = ?1 ORDER BY account_id, role",
                                     de_str_from_cstr(id), &st));
    de_backend_jw_array_begin(jw);
    de_result r = DE_OK;
    for (;;) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("role"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
        de_backend_jw_key(jw, DE_STR("granted_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

static void h_export(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    char id[TENANT_ID_MAX + 1];
    de_backend_tenant_info info;
    if (!admin_tenant(tc, req, resp, id, &info))
        return;
    u8 code[REMOVAL_CODE_BYTES];
    char code_text[32];
    u8 hash[32];
    if (de__backend_random(code, sizeof code) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    const size_t clen = de__b64url_encode(code, sizeof code, code_text);
    code_text[clen] = '\0';
    de__sha256(code_text, clen, hash);
    const i64 now = now_s(tc);
    const arg args[] = {AC(id), AB(hash, 32), AI(now + REMOVAL_TTL_S)};
    if (q(tc->db,
          "INSERT INTO tenant_removal(tenant, code_hash, expires_at) VALUES(?1,?2,?3)"
          " ON CONFLICT(tenant) DO UPDATE SET code_hash = excluded.code_hash,"
          " expires_at = excluded.expires_at",
          args, 3, NULL, NULL) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("tenant"));
    de_backend_jw_cstr(jw, id);
    de_backend_jw_key(jw, DE_STR("exported_at"));
    de_backend_jw_i64(jw, now);
    de_backend_jw_key(jw, DE_STR("state"));
    de_backend_jw_cstr(jw, state_name(info.state));
    de_backend_jw_key(jw, DE_STR("config"));
    de_result r = write_config(tc, jw, id);
    if (r == DE_OK) {
        de_backend_jw_key(jw, DE_STR("roles"));
        r = write_roles(tc, jw, id);
    }
    if (r == DE_OK) {
        de_backend_jw_key(jw, DE_STR("data"));
        de_backend_jw_object_begin(jw);
        for (u32 i = 0; r == DE_OK && i < tc->data_count; ++i) {
            de_backend_jw_key(jw, de_str_from_cstr(tc->data[i].name));
            r = tc->data[i].d.export_fn(tc->db, id, jw, tc->data[i].d.user);
        }
        de_backend_jw_object_end(jw);
    }
    if (r != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw_key(jw, DE_STR("removal_code"));
    de_backend_jw_cstr(jw, code_text);
    de_backend_jw_key(jw, DE_STR("removal_expires_in"));
    de_backend_jw_i64(jw, REMOVAL_TTL_S);
    de_backend_jw_object_end(jw);
    (void)audit(tc, actor_of(req), id, "exported", NULL);
}

static void h_delete(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    char id[TENANT_ID_MAX + 1];
    de_backend_tenant_info info;
    if (!admin_tenant(tc, req, resp, id, &info))
        return;
    const de_str code = de_backend_request_query(req, "confirm");
    bool ok = false;
    if (code.len > 0 && code.len < 64) {
        de_backend_stmt *st = NULL;
        if (de_backend_db_prepare(tc->db,
                                  "SELECT code_hash, expires_at FROM tenant_removal"
                                  " WHERE tenant = ?1",
                                  &st) != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
        bool row = false;
        de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(id));
        if (r == DE_OK)
            r = de_backend_stmt_step(st, &row);
        if (r == DE_OK && row) {
            u8 want[32];
            de__sha256(code.ptr, code.len, want);
            const de_str h = de_backend_stmt_column_blob(st, 0);
            ok = h.len == 32 && de__ct_equal(h.ptr, want, 32) &&
                 de_backend_stmt_column_i64(st, 1) > now_s(tc);
        }
        de_backend_stmt_finalize(st);
        if (r != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
    }
    if (!ok) {
        fail(resp, 409, "confirmation_required",
             "export the tenant first and pass its removal_code as ?confirm=");
        return;
    }
    const arg args[] = {AC(id)};
    if (de_backend_db_begin(tc->db) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_result r = DE_OK;
    for (u32 i = 0; r == DE_OK && i < tc->data_count; ++i)
        r = tc->data[i].d.purge_fn(tc->db, id, tc->data[i].d.user);
    if (r == DE_OK)
        r = q(tc->db, "DELETE FROM tenant_role WHERE tenant = ?1", args, 1, NULL, NULL);
    if (r == DE_OK)
        r = q(tc->db, "DELETE FROM tenant_config WHERE tenant = ?1", args, 1, NULL, NULL);
    if (r == DE_OK)
        r = q(tc->db, "DELETE FROM tenant_removal WHERE tenant = ?1", args, 1, NULL, NULL);
    if (r == DE_OK)
        r = audit(tc, actor_of(req), id, "tenant_removed", NULL);
    if (r == DE_OK)
        r = de_backend_db_commit(tc->db);
    if (r != DE_OK) {
        fail_db(tc, resp, true);
        return;
    }
    for (u32 i = 0; i < tc->section_count; ++i) {
        if (tc->sections[i].d.remove)
            tc->sections[i].d.remove(id, tc->sections[i].d.user);
    }
    (void)de_backend_auth_remove_tenant(tc->auth, id);
    if (tc->rl)
        (void)de_backend_ratelimit_set_tenant(tc->rl, id, NULL);
    if (de_backend_server_remove_tenant(tc->srv, id) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* ---------- A player's own data: export and deletion (DBE-R43, DBE-R44) ---------- */

/* The account's roles in `tenant`, as an array of {role, granted_at}. */
static de_result write_own_roles(de_backend_tenancy *tc, de_backend_jw *jw, const char *tenant,
                                 i64 account) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(tc->db,
                                     "SELECT role, granted_at FROM tenant_role"
                                     " WHERE tenant = ?1 AND account_id = ?2 ORDER BY role",
                                     de_str_from_cstr(tenant), &st));
    de_result r = de_backend_stmt_bind_i64(st, 2, account);
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        if (r == DE_OK)
            r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("role"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 0));
        de_backend_jw_key(jw, DE_STR("granted_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

/* {"roles": [...], "data": {source: ...}} of the account in one tenant, into the open object. */
static de_result write_own_tenant(de_backend_tenancy *tc, de_backend_jw *jw, const char *tenant,
                                  i64 account) {
    de_backend_jw_key(jw, DE_STR("roles"));
    DE_TRY(write_own_roles(tc, jw, tenant, account));
    de_backend_jw_key(jw, DE_STR("data"));
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < tc->data_count; ++i) {
        de_backend_jw_key(jw, de_str_from_cstr(tc->data[i].name));
        DE_TRY(tc->data[i].d.account_export_fn(tc->db, tenant, account, jw, tc->data[i].d.user));
    }
    de_backend_jw_object_end(jw);
    return DE_OK;
}

/* Deletes the account's data in one tenant: every source's purge, its roles there and its
 * cached Idempotency-Key replies. Runs inside the caller's transaction. */
static de_result purge_own_tenant(de_backend_tenancy *tc, const char *tenant, i64 account,
                                  bool whole) {
    for (u32 i = 0; i < tc->data_count; ++i)
        DE_TRY(tc->data[i].d.account_purge_fn(tc->db, tenant, account, whole,
                                              tc->data[i].d.user));
    const arg args[] = {AC(tenant), AI(account)};
    DE_TRY(q(tc->db, "DELETE FROM tenant_role WHERE tenant = ?1 AND account_id = ?2", args, 2,
             NULL, NULL));
    return q(tc->db, "DELETE FROM de_idempotency WHERE tenant = ?1 AND account_id = ?2", args, 2,
             NULL, NULL);
}

/* The merge hook (DENG-993, DBE-R42): gives `from`'s records in `tenant` to `to`. Sources
 * without an account_merge_fn keep theirs on `from`. Roles move unless `to` holds them already;
 * `from`'s cached Idempotency-Key replies are dropped. */
static de_result merge_tenant(de_backend_db *db, const char *tenant, i64 from, i64 to, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    for (u32 i = 0; i < tc->data_count; ++i) {
        if (tc->data[i].d.account_merge_fn)
            DE_TRY(tc->data[i].d.account_merge_fn(db, tenant, from, to, tc->data[i].d.user));
    }
    const arg args[] = {AC(tenant), AI(from), AI(to)};
    DE_TRY(q(db,
             "INSERT OR IGNORE INTO tenant_role(tenant, account_id, role, granted_at, granted_by)"
             " SELECT tenant, ?3, role, granted_at, granted_by FROM tenant_role"
             " WHERE tenant = ?1 AND account_id = ?2",
             args, 3, NULL, NULL));
    DE_TRY(q(db, "DELETE FROM tenant_role WHERE tenant = ?1 AND account_id = ?2", args, 2, NULL,
             NULL));
    return q(db, "DELETE FROM de_idempotency WHERE tenant = ?1 AND account_id = ?2", args, 2, NULL,
             NULL);
}

/* The accounts merged into `account` (DBE-R42): their records in tenants both accounts used are
 * part of `account`'s export and deletion. */
static de_result merged_of(de_backend_tenancy *tc, i64 account, i64 *ids, u32 *n) {
    *n = 0;
    return de__auth_merged_accounts(tc->db, account, ids, DE__AUTH_MERGED_MAX, n);
}

/* "merged_accounts": [{"account_id", "data": {...}}] of the accounts merged into `account` that
 * have records in `tenant` (written only when there are any). */
static de_result write_merged_tenant(de_backend_tenancy *tc, de_backend_jw *jw, const char *tenant,
                                     const i64 *ids, u32 n) {
    bool open = false;
    for (u32 m = 0; m < n; ++m) {
        bool linked = false;
        DE_TRY(de__auth_account_in_tenant(tc->auth, ids[m], tenant, &linked));
        if (!linked)
            continue;
        if (!open) {
            de_backend_jw_key(jw, DE_STR("merged_accounts"));
            de_backend_jw_array_begin(jw);
            open = true;
        }
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, ids[m]);
        DE_TRY(write_own_tenant(tc, jw, tenant, ids[m]));
        de_backend_jw_object_end(jw);
    }
    if (open)
        de_backend_jw_array_end(jw);
    return DE_OK;
}

static bool own_principal(de_backend_request *req, de_backend_response *resp,
                          de_backend_principal *p) {
    if (de_backend_auth_principal(req, p))
        return true;
    fail(resp, 401, "unauthenticated", "sign in first");
    return false;
}

/* GET /v1/{tenant}/me/export: everything the player has in this tenant (DBE-R43.AC1). */
static void h_me_export(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    de_backend_principal p;
    if (!own_principal(req, resp, &p))
        return;
    char id[TENANT_ID_MAX + 1];
    (void)to_cstr(de_backend_request_tenant(req), id, sizeof id);
    if (audit(tc, p.account_id, id, "account_export", NULL) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("tenant"));
    de_backend_jw_cstr(jw, id);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, p.account_id);
    de_backend_jw_key(jw, DE_STR("exported_at"));
    de_backend_jw_i64(jw, now_s(tc));
    i64 merged[DE__AUTH_MERGED_MAX];
    u32 merged_n = 0;
    if (write_own_tenant(tc, jw, id, p.account_id) != DE_OK ||
        merged_of(tc, p.account_id, merged, &merged_n) != DE_OK ||
        write_merged_tenant(tc, jw, id, merged, merged_n) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_jw_object_end(jw);
}

/* DELETE /v1/{tenant}/me: deletes the player's data in this tenant at once. The deployment
 * account and other tenants stay; the next sign-in here starts a fresh profile (DBE-R43). The
 * request is audited before the work, the completion inside it (DBE-R43.AC4). */
static void h_me_delete(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    de_backend_principal p;
    if (!own_principal(req, resp, &p))
        return;
    char id[TENANT_ID_MAX + 1];
    (void)to_cstr(de_backend_request_tenant(req), id, sizeof id);
    if (audit(tc, p.account_id, id, "account_delete_requested", NULL) != DE_OK ||
        de_backend_db_begin(tc->db) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    i64 merged[DE__AUTH_MERGED_MAX];
    u32 merged_n = 0;
    de_result r = merged_of(tc, p.account_id, merged, &merged_n);
    for (u32 m = 0; r == DE_OK && m < merged_n; ++m)
        r = purge_own_tenant(tc, id, merged[m], false);
    if (r != DE_OK || purge_own_tenant(tc, id, p.account_id, false) != DE_OK ||
        audit(tc, p.account_id, id, "account_deleted", NULL) != DE_OK ||
        de_backend_db_commit(tc->db) != DE_OK) {
        fail_db(tc, resp, true);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* GET /v1/account/export: the account, its linked providers (no secrets) and its data in every
 * tenant it signed in to or holds a role in (DBE-R44.AC1). */
/* "deployment_ban": the account's deployment ban record ({"reason","at","expires_at"}), or null
 * (DBE-R45). Kept after expiry as the record. */
static de_result write_deployment_ban(de_backend_tenancy *tc, de_backend_jw *jw, i64 account) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(tc->db,
                                 "SELECT reason, at, expires_at FROM deployment_ban"
                                 " WHERE account_id = ?1",
                                 &st));
    de_result r = de_backend_stmt_bind_i64(st, 1, account);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK) {
        de_backend_jw_key(jw, DE_STR("deployment_ban"));
        if (!row) {
            de_backend_jw_null(jw);
        } else {
            de_backend_jw_object_begin(jw);
            de_backend_jw_key(jw, DE_STR("reason"));
            de_backend_jw_string(jw, de_backend_stmt_column_text(st, 0));
            de_backend_jw_key(jw, DE_STR("at"));
            de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
            de_backend_jw_key(jw, DE_STR("expires_at"));
            if (de_backend_stmt_column_is_null(st, 2))
                de_backend_jw_null(jw);
            else
                de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 2));
            de_backend_jw_object_end(jw);
        }
    }
    de_backend_stmt_finalize(st);
    return r;
}

static void h_account_export(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    de_backend_principal p;
    if (!own_principal(req, resp, &p))
        return;
    if (audit(tc, p.account_id, NULL, "account_export", NULL) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    bool op = false;
    de_result r = operator_check(p.account_id, &op, tc);
    i64 merged[DE__AUTH_MERGED_MAX];
    u32 merged_n = 0;
    if (r == DE_OK)
        r = merged_of(tc, p.account_id, merged, &merged_n);
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("exported_at"));
    de_backend_jw_i64(jw, now_s(tc));
    if (r == DE_OK)
        r = de__auth_account_export(tc->db, p.account_id, jw);
    if (r == DE_OK && merged_n) {
        de_backend_jw_key(jw, DE_STR("merged_accounts"));
        de_backend_jw_array_begin(jw);
        for (u32 m = 0; m < merged_n; ++m)
            de_backend_jw_i64(jw, merged[m]);
        de_backend_jw_array_end(jw);
    }
    de_backend_jw_key(jw, DE_STR("operator"));
    de_backend_jw_bool(jw, op);
    if (r == DE_OK)
        r = write_deployment_ban(tc, jw, p.account_id);
    de_backend_jw_key(jw, DE_STR("tenants"));
    de_backend_jw_object_begin(jw);
    const u32 n = de_backend_server_tenant_count(tc->srv);
    for (u32 i = 0; r == DE_OK && i < n; ++i) {
        de_backend_tenant_info info;
        if (de_backend_server_tenant_info(tc->srv, i, &info) != DE_OK) {
            de_error_clear();
            continue;
        }
        bool linked = false, role = false;
        const arg args[] = {AI(p.account_id), AC(info.id)};
        r = de__auth_account_in_tenant(tc->auth, p.account_id, info.id, &linked);
        if (r == DE_OK && !linked)
            r = q(tc->db, "SELECT 1 FROM tenant_role WHERE account_id = ?1 AND tenant = ?2", args,
                  2, NULL, &role);
        if (r != DE_OK || (!linked && !role))
            continue;
        de_backend_jw_key(jw, de_str_from_cstr(info.id));
        de_backend_jw_object_begin(jw);
        r = write_own_tenant(tc, jw, info.id, p.account_id);
        if (r == DE_OK)
            r = write_merged_tenant(tc, jw, info.id, merged, merged_n);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_object_end(jw);
    de_backend_jw_object_end(jw);
    if (r != DE_OK)
        fail_db(tc, resp, false);
}

/* DELETE /v1/account: deletes the account deployment-wide. Every token is refused on its next
 * use, every credential is unlinked and the account's data goes in every tenant (DBE-R44). A
 * deployment operator is refused: another operator removes the grant first, so a deployment
 * never loses its last operator this way. */
static void h_account_delete(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    de_backend_principal p;
    if (!own_principal(req, resp, &p))
        return;
    bool op = false;
    if (operator_check(p.account_id, &op, tc) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    if (op) {
        fail(resp, 409, "operator_account",
             "a deployment operator cannot delete its account; remove the operator grant first");
        return;
    }
    if (audit(tc, p.account_id, NULL, "account_delete_requested", NULL) != DE_OK ||
        de_backend_db_begin(tc->db) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    /* The accounts merged into this one go with it (DBE-R42, DBE-R44); the account itself is
     * the last of the list. */
    i64 accounts[DE__AUTH_MERGED_MAX + 1];
    u32 count = 0;
    de_result r = merged_of(tc, p.account_id, accounts, &count);
    accounts[count++] = p.account_id;
    const u32 n = de_backend_server_tenant_count(tc->srv);
    for (u32 k = 0; r == DE_OK && k < count; ++k) {
        for (u32 i = 0; r == DE_OK && i < n; ++i) {
            de_backend_tenant_info info;
            if (de_backend_server_tenant_info(tc->srv, i, &info) != DE_OK) {
                de_error_clear();
                continue;
            }
            r = purge_own_tenant(tc, info.id, accounts[k], true);
        }
        const arg one[] = {AI(accounts[k])};
        /* Rows of tenants no longer registered, and account-scope replies (tenant ""). */
        if (r == DE_OK)
            r = q(tc->db, "DELETE FROM tenant_role WHERE account_id = ?1", one, 1, NULL, NULL);
        if (r == DE_OK)
            r = q(tc->db, "DELETE FROM de_idempotency WHERE account_id = ?1", one, 1, NULL, NULL);
        if (r == DE_OK)
            r = de__auth_account_delete(tc->db, accounts[k], now_s(tc));
    }
    if (r == DE_OK)
        r = audit(tc, p.account_id, NULL, "account_deleted", NULL);
    if (r == DE_OK)
        r = de_backend_db_commit(tc->db);
    if (r != DE_OK) {
        fail_db(tc, resp, true);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

/* Reads {account_id} and {role}; answers 400 on a bad value. */
static bool role_params(de_backend_request *req, de_backend_response *resp, i64 *account,
                        de_backend_role *role) {
    if (!parse_account(de_backend_request_param(req, "account_id"), account)) {
        fail(resp, 400, "invalid_account_id", "the account id must be a positive integer");
        return false;
    }
    if (!role_from(de_backend_request_param(req, "role"), role) ||
        *role == DE_BACKEND_ROLE_PLAYER) {
        fail(resp, 400, "invalid_role", "the role must be creator, moderator or admin");
        return false;
    }
    return true;
}

static void change_role(de_backend_tenancy *tc, de_backend_request *req,
                        de_backend_response *resp, const char *tenant, bool grant) {
    i64 account = 0;
    de_backend_role role = DE_BACKEND_ROLE_PLAYER;
    if (!role_params(req, resp, &account, &role))
        return;
    /* Only this tenant's own sign-ins count, so the answer says nothing about other tenants
     * (DBE-R10.AC3). */
    bool in = false;
    if (de__auth_account_in_tenant(tc->auth, account, tenant, &in) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    if (!in) {
        fail(resp, 404, "account_not_found", "no such account in this tenant");
        return;
    }
    const de_result r = grant ? grant_role(tc, tenant, account, role, actor_of(req))
                              : revoke_role(tc, tenant, account, role, actor_of(req));
    if (r != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

static void h_admin_role(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    char id[TENANT_ID_MAX + 1];
    de_backend_tenant_info info;
    if (!admin_tenant(tc, req, resp, id, &info))
        return;
    change_role(tc, req, resp, id, de_backend_request_method(req) == DE_BACKEND_PUT);
}

static void h_tenant_role(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    if (!de_backend_tenancy_require_role(tc, req, resp, DE_BACKEND_ROLE_ADMIN))
        return;
    char id[TENANT_ID_MAX + 1];
    (void)to_cstr(de_backend_request_tenant(req), id, sizeof id);
    change_role(tc, req, resp, id, de_backend_request_method(req) == DE_BACKEND_PUT);
}

static void h_roles_me(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "sign in first");
        return;
    }
    char id[TENANT_ID_MAX + 1];
    (void)to_cstr(de_backend_request_tenant(req), id, sizeof id);
    bool held[DE_BACKEND_ROLE_COUNT_];
    for (u32 i = 0; i < (u32)DE_BACKEND_ROLE_COUNT_; ++i) {
        if (de_backend_tenancy_has_role(tc, id, p.account_id, (de_backend_role)i, &held[i]) !=
            DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, p.account_id);
    de_backend_jw_key(jw, DE_STR("roles"));
    de_backend_jw_array_begin(jw);
    for (u32 i = 0; i < (u32)DE_BACKEND_ROLE_COUNT_; ++i) {
        if (held[i])
            de_backend_jw_cstr(jw, k_role_names[i]);
    }
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

static void h_operator(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    i64 account = 0;
    if (!parse_account(de_backend_request_param(req, "account_id"), &account)) {
        fail(resp, 400, "invalid_account_id", "the account id must be a positive integer");
        return;
    }
    const arg one[] = {AI(account)};
    bool exists = false;
    if (q(tc->db, "SELECT 1 FROM account WHERE id = ?1 AND deleted_at IS NULL", one, 1, NULL,
          &exists) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    if (!exists) {
        fail(resp, 404, "account_not_found", "no such account");
        return;
    }
    const i64 actor = actor_of(req);
    if (de_backend_request_method(req) == DE_BACKEND_PUT) {
        const arg args[] = {AI(account), AI(now_s(tc))};
        if (q(tc->db,
              "INSERT OR IGNORE INTO deployment_operator(account_id, granted_at) VALUES(?1,?2)",
              args, 2, NULL, NULL) != DE_OK ||
            audit_t(tc->db, now_s(tc), actor, NULL, "operator_granted", NULL, account) != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
    } else {
        i64 others = 0;
        if (q(tc->db, "SELECT COUNT(*) FROM deployment_operator WHERE account_id <> ?1", one, 1,
              &others, NULL) != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
        if (others <= 0) {
            fail(resp, 409, "last_operator", "the deployment needs at least one operator");
            return;
        }
        if (q(tc->db, "DELETE FROM deployment_operator WHERE account_id = ?1", one, 1, NULL,
              NULL) != DE_OK ||
            audit_t(tc->db, now_s(tc), actor, NULL, "operator_revoked", NULL, account) != DE_OK) {
            fail_db(tc, resp, false);
            return;
        }
    }
    de_backend_respond_empty(resp, 204);
}

/* PUT|DELETE /v1/_admin/bans/{account_id}: a deployment ban (DBE-R45). Only operators reach the
 * admin scope, so a tenant moderator or admin gets 403 operator_required (AC3). The ban reason is
 * the admin request's ?reason=; the body may hold "expires_at" (future Unix seconds, or null). */
static void h_deployment_ban(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_tenancy *tc = (de_backend_tenancy *)user;
    i64 account = 0;
    if (!parse_account(de_backend_request_param(req, "account_id"), &account)) {
        fail(resp, 400, "invalid_account_id", "the account id must be a positive integer");
        return;
    }
    const bool ban = de_backend_request_method(req) == DE_BACKEND_PUT;
    const de_str reason = de_backend_request_query(req, "reason");
    if (reason.len < 1 || reason.len > 500) {
        fail(resp, 400, "reason_required", "a ban change needs ?reason= (1..500 bytes)");
        return;
    }
    const i64 now = now_s(tc);
    i64 expires_at = 0;
    if (ban && de_backend_request_body(req).len) {
        const de_backend_json *body = NULL;
        if (de_backend_request_json(req, resp, &body) != DE_OK) {
            de_error_clear();
            return;
        }
        const de_backend_json *ev = de_backend_json_get(body, "expires_at");
        if (de_backend_json_type_of(body) != DE_BACKEND_JSON_OBJECT ||
            (ev && de_backend_json_type_of(ev) != DE_BACKEND_JSON_NULL &&
             (!de_backend_json_i64(ev, &expires_at) || expires_at <= now))) {
            fail(resp, 400, "invalid_expiry", "expires_at must be a future Unix time in seconds");
            return;
        }
    }
    const arg one[] = {AI(account)};
    bool exists = false, op = false;
    if (q(tc->db, "SELECT 1 FROM account WHERE id = ?1 AND deleted_at IS NULL", one, 1, NULL,
          &exists) != DE_OK ||
        (ban && exists && operator_check(account, &op, tc) != DE_OK)) {
        fail_db(tc, resp, false);
        return;
    }
    if (!exists) {
        fail(resp, 404, "account_not_found", "no such account");
        return;
    }
    if (op) {
        fail(resp, 409, "operator_account", "revoke the operator role before banning the account");
        return;
    }
    const i64 actor = actor_of(req);
    char detail[64];
    if (expires_at > 0)
        (void)snprintf(detail, sizeof detail, "expires_at=%lld", (long long)expires_at);
    else
        (void)snprintf(detail, sizeof detail, "expires_at=none");
    if (de_backend_db_begin(tc->db) != DE_OK) {
        fail_db(tc, resp, false);
        return;
    }
    de_result r;
    if (ban) {
        const arg args[] = {AI(account), AS(reason), AI(actor), AI(now),
                            expires_at > 0 ? AI(expires_at) : ANULL};
        r = q(tc->db,
              "INSERT INTO deployment_ban(account_id, reason, banned_by, at, expires_at)"
              " VALUES(?1,?2,?3,?4,?5) ON CONFLICT(account_id) DO UPDATE SET"
              " reason = excluded.reason, banned_by = excluded.banned_by, at = excluded.at,"
              " expires_at = excluded.expires_at",
              args, 5, NULL, NULL);
    } else {
        r = q(tc->db, "DELETE FROM deployment_ban WHERE account_id = ?1", one, 1, NULL, NULL);
    }
    if (r != DE_OK ||
        audit_t(tc->db, now, actor, NULL, ban ? "deployment_ban" : "deployment_unban",
                ban ? detail : NULL, account) != DE_OK ||
        de_backend_db_commit(tc->db) != DE_OK) {
        fail_db(tc, resp, true);
        return;
    }
    if (!ban) {
        de_backend_respond_empty(resp, 204);
        return;
    }
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("banned"));
    de_backend_jw_bool(jw, true);
    de_backend_jw_key(jw, DE_STR("scope"));
    de_backend_jw_cstr(jw, "deployment");
    de_backend_jw_key(jw, DE_STR("expires_at"));
    if (expires_at > 0)
        de_backend_jw_i64(jw, expires_at);
    else
        de_backend_jw_null(jw);
    de_backend_jw_object_end(jw);
}

/* ---------- Create and destroy ---------- */

de_result de_backend_tenancy_create(de_backend_server *srv, const de_backend_tenancy_desc *desc,
                                    de_backend_tenancy **out) {
    if (!srv || !desc || !desc->auth || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_tenancy_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_tenancy *tc =
        (de_backend_tenancy *)DE_ALLOC(alloc, sizeof *tc, DE_ALIGNOF(de_backend_tenancy), tag);
    if (!tc)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_tenancy_create: no memory");
    memset(tc, 0, sizeof *tc);
    tc->alloc = alloc;
    tc->tag = tag;
    tc->srv = srv;
    tc->db = de_backend_server_db(srv);
    tc->auth = desc->auth;
    tc->rl = desc->ratelimit;
    tc->clock = desc->clock;
    tc->clock_user = desc->clock_user;
    de_result r = de_backend_db_migrate(
        tc->db, "tenancy", k_tenancy_migrations,
        (u32)(sizeof k_tenancy_migrations / sizeof k_tenancy_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_data_desc auth_data = {
            .name = "auth",
            .export_fn = de__auth_tenant_export,
            .purge_fn = de__auth_tenant_purge,
            .account_export_fn = de__auth_account_tenant_export,
            .account_purge_fn = de__auth_account_tenant_purge,
            /* account_tenant rows move in auth.c itself (DBE-R42) */
        };
        r = de_backend_tenancy_add_data(tc, &auth_data);
    }
    const struct {
        de_backend_method m;
        de_backend_scope s;
        const char *pattern;
        de_backend_handler_fn fn;
        u32 body;
    } routes[] = {
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "tenants", h_list, 0},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}", h_show, 0},
        {DE_BACKEND_PUT, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}", h_put, CONFIG_BODY_MAX},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}", h_delete, 0},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}/suspend", h_suspend, 0},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}/resume", h_resume, 0},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}/export", h_export, 0},
        {DE_BACKEND_PUT, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}/roles/{account_id}/{role}",
         h_admin_role, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ADMIN, "tenants/{id}/roles/{account_id}/{role}",
         h_admin_role, 0},
        {DE_BACKEND_PUT, DE_BACKEND_SCOPE_ADMIN, "operators/{account_id}", h_operator, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ADMIN, "operators/{account_id}", h_operator, 0},
        {DE_BACKEND_PUT, DE_BACKEND_SCOPE_ADMIN, "bans/{account_id}", h_deployment_ban, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ADMIN, "bans/{account_id}", h_deployment_ban, 0},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "roles/me", h_roles_me, 0},
        {DE_BACKEND_PUT, DE_BACKEND_SCOPE_TENANT, "roles/{account_id}/{role}", h_tenant_role, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_TENANT, "roles/{account_id}/{role}", h_tenant_role,
         0},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "me/export", h_me_export, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_TENANT, "me", h_me_delete, 0},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_ACCOUNT, "export", h_account_export, 0},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ACCOUNT, "", h_account_delete, 0},
    };
    for (u32 i = 0; r == DE_OK && i < sizeof routes / sizeof routes[0]; ++i) {
        de_backend_route_desc rd = {0};
        rd.method = routes[i].m;
        rd.scope = routes[i].s;
        rd.pattern = routes[i].pattern;
        /* DELETE /v1/account has an empty pattern, which would give it an empty route name. */
        rd.name = routes[i].pattern[0] ? NULL : "account";
        rd.handler = routes[i].fn;
        rd.user = tc;
        rd.max_body_bytes = routes[i].body ? routes[i].body : 4096u;
        rd.route_class = DE_BACKEND_CLASS_API;
        /* A banned account keeps its own export and deletion (DBE-R45.AC4). */
        rd.allow_banned = routes[i].fn == h_me_export || routes[i].fn == h_me_delete ||
                          routes[i].fn == h_account_export || routes[i].fn == h_account_delete;
        r = de_backend_server_add_route(srv, &rd);
    }
    if (r != DE_OK) {
        DE_FREE(alloc, tc, sizeof *tc);
        return r;
    }
    de__auth_set_operator_check(tc->auth, operator_check, tc);
    de__auth_set_deployment_ban_check(tc->auth, deployment_ban_check, tc);
    de__auth_set_merge_hook(tc->auth, merge_tenant, tc);
    *out = tc;
    return DE_OK;
}

void de_backend_tenancy_destroy(de_backend_tenancy *tc) {
    if (!tc)
        return;
    de__auth_set_operator_check(tc->auth, NULL, NULL);
    de__auth_set_deployment_ban_check(tc->auth, NULL, NULL);
    de__auth_set_merge_hook(tc->auth, NULL, NULL);
    DE_FREE(tc->alloc, tc, sizeof *tc);
}
