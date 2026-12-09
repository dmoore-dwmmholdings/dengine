/* auth.c: de_backend authentication (DENG-939, Disegno DBE-R2, with DBE-R40, DBE-R42 and the
 * token model of DBE-R29 / DBE §8).
 *
 * Providers: Sign in with Apple (an RS256 identity token checked against Apple's JWKS whose nonce
 * claim answers a single-use, tenant-scoped server nonce; DENG-1006), Steam (a
 * session ticket checked server-side through the Steam Web API AuthenticateUserTicket call) and
 * device keys (a Monocypher EdDSA signature over a single-use server challenge). Each verified
 * credential (provider, subject) belongs to exactly one deployment account; a first sign-in makes
 * the account. The server then issues its own tokens:
 *
 *   access  "dea1.<kid>.<base64url(payload)>.<base64url(HMAC-SHA-256)>"; the payload holds the
 *           deployment id, account, tenant, token family, iat and exp (15 min by default).
 *   refresh "der1_<base64url(32 random bytes)>"; only its SHA-256 is stored. It rotates on every
 *           use; a second use of a rotated token revokes the whole family (DBE-R29.AC1). The
 *           auth hook checks the family on every request, so logout and reuse revocation stop
 *           the family's access tokens at once too.
 *
 * The service has no TLS client: the deployment passes a fetch function for the two outbound
 * HTTPS calls (Apple's JWKS and the Steam Web API). It runs on auth worker threads, never on the
 * poll thread: a request that needs a fetch is parked and answered when the fetch ends or times
 * out (DENG-1005, see "Provider fetches" below). */
#include "backend_internal.h"

#include <dengine/de_platform.h>

#include <monocypher.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

#define KEYS_MAX            8u
#define KID_MAX             32u
#define TENANT_ID_MAX       32u
#define SUBJECT_MAX         255u
#define ACCESS_PREFIX       "dea1."
#define REFRESH_PREFIX      "der1_"
#define CHALLENGE_TTL_S     120
#define CLOCK_SKEW_S        300
#define APPLE_RETRY_S       60
#define STEAM_TICKET_MAX    4096u
#define APPLE_TOKEN_MAX     16384u
#define ACCESS_TOKEN_MAX    2048u
#define SERVICE_PREFIX      "des1." /* service token: "des1.<kid>.<payload>.<mac>" (DENG-1035) */
#define SERVICE_TOKEN_MAX   512u
#define SERVICE_ID_MAX      32u
#define SERVICE_TTL_DEFAULT (30 * 86400)
#define SERVICE_TTL_MAX     (365 * 86400)
#define FETCH_WORKERS_MAX   4u     /* auth worker threads for provider fetches (DENG-1005) */
#define FETCH_JOBS_MAX      64u    /* fetches queued, running or waiting to be read */
#define FETCH_TIMEOUT_MS    10000u /* de_backend_auth_desc.fetch_timeout_ms = 0 */

/* ---------- Types ---------- */

typedef struct auth_key {
    char kid[KID_MAX + 1];
    u8 secret[64];
    u32 len;
} auth_key;

typedef struct auth_tenant {
    char id[TENANT_ID_MAX + 1];
    u32 providers;
    char **aud;
    u32 aud_count;
    u32 steam_app_id;
    char *steam_identity;
} auth_tenant;

struct de_backend_auth {
    de_backend_server *srv;
    de_backend_db *db;
    const de_allocator *alloc;
    u32 tag;
    auth_key keys[KEYS_MAX];
    u32 key_count;
    u32 access_ttl;
    u32 refresh_ttl;
    de_backend_clock_fn clock;
    void *clock_user;
    de_backend_fetch_fn fetch;
    void *fetch_user;
    char *jwks_url;
    u32 apple_ttl;
    char *steam_key;
    char *steam_base;
    char deployment[33];
    de__apple_key apple[DE__APPLE_KEYS_MAX];
    u32 apple_count;
    i64 apple_fetched_at;
    i64 apple_last_try;
    bool apple_tried;
    auth_tenant *tenants;
    u32 tenant_count;
    u32 tenant_cap;
    /* Provider fetches (DENG-1005). `lock` guards the queue, every job's state and result, the
     * worker counts and `stopping`; the job list and everything else stay on the poll thread. */
    de_mutex lock;
    de_cond wake; /* workers wait here for a queued job */
    de_thread *workers[FETCH_WORKERS_MAX];
    u32 worker_count;
    u32 idle_workers;
    u32 queued; /* jobs in the queue */
    bool stopping;
    struct fetch_job *queue_head, *queue_tail;
    struct fetch_job *jobs; /* every live job */
    u32 job_count;
    struct fetch_job *apple_job; /* the JWKS fetch new waiters join */
    u64 fetch_timeout_ns;
    de__auth_operator_fn operator_fn; /* admin scope: is this account an operator? (DENG-949) */
    void *operator_user;
    bool allow_dev; /* the dev provider may be enabled (dev mode only, DBE-R26) */
    de__auth_ban_fn ban_fn; /* tenant bans (DENG-951) */
    void *ban_user;
    de__auth_deployment_ban_fn dban_fn; /* deployment bans (DENG-994) */
    void *dban_user;
    de__auth_join_fn join_fn; /* profiles (DENG-950) */
    void *join_user;
    de__auth_merge_fn merge_fn; /* tenant data of a merge (DENG-993, DBE-R42) */
    void *merge_user;
};

typedef struct principal_box {
    de_backend_principal p;
    char tenant[TENANT_ID_MAX + 1];
} principal_box;

typedef struct verified {
    const char *provider;
    char subject[SUBJECT_MAX + 1];
} verified;

/* ---------- Schema (component "auth") ---------- */

static const de_backend_migration k_auth_migrations[] = {
    {1, "CREATE TABLE auth_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "CREATE TABLE account(id INTEGER PRIMARY KEY, created_at INTEGER NOT NULL,"
        " deleted_at INTEGER);"
        "CREATE TABLE account_credential(id INTEGER PRIMARY KEY,"
        " account_id INTEGER NOT NULL REFERENCES account(id), provider TEXT NOT NULL,"
        " subject TEXT NOT NULL, linked_at INTEGER NOT NULL, UNIQUE(provider, subject));"
        "CREATE INDEX account_credential_by_account ON account_credential(account_id);"
        "CREATE TABLE account_tenant(account_id INTEGER NOT NULL REFERENCES account(id),"
        " tenant TEXT NOT NULL, first_seen INTEGER NOT NULL, PRIMARY KEY(account_id, tenant));"
        "CREATE TABLE auth_family(id INTEGER PRIMARY KEY,"
        " account_id INTEGER NOT NULL REFERENCES account(id), tenant TEXT NOT NULL,"
        " created_at INTEGER NOT NULL, revoked_at INTEGER);"
        "CREATE INDEX auth_family_by_account ON auth_family(account_id);"
        "CREATE TABLE auth_refresh(hash BLOB PRIMARY KEY,"
        " family_id INTEGER NOT NULL REFERENCES auth_family(id), expires_at INTEGER NOT NULL,"
        " used_at INTEGER);"
        "CREATE TABLE auth_challenge(challenge TEXT PRIMARY KEY, expires_at INTEGER NOT NULL);"
        "CREATE TABLE auth_audit(id INTEGER PRIMARY KEY, at INTEGER NOT NULL, account_id INTEGER,"
        " event TEXT NOT NULL, provider TEXT);"},
    /* DENG-993, DBE-R42: the account another account was merged into. */
    {2, "ALTER TABLE account ADD COLUMN merged_into INTEGER;"
        "CREATE INDEX account_by_merged_into ON account(merged_into);"},
    /* DENG-1006, DBE-R2: single-use Sign in with Apple nonces, each for one tenant. */
    {3, "CREATE TABLE auth_apple_nonce(nonce TEXT PRIMARY KEY, tenant TEXT NOT NULL,"
        " expires_at INTEGER NOT NULL);"},
    /* DENG-1148, DBE-R2: device challenges are scoped to the issuing tenant, like the Apple
     * nonces. Challenges outstanding at the upgrade (at most CHALLENGE_TTL_S old) carry no tenant
     * and are dropped; their clients get a 401 and ask for a new one. */
    {4, "DELETE FROM auth_challenge;"
        "ALTER TABLE auth_challenge ADD COLUMN tenant TEXT NOT NULL DEFAULT '';"},
};

/* ---------- Small helpers ---------- */

static i64 now_s(const de_backend_auth *a) {
    return a->clock ? a->clock(a->clock_user) : (i64)time(NULL);
}

static char *dup_cstr(const de_backend_auth *a, const char *s) {
    if (!s)
        return NULL;
    const size_t n = strlen(s) + 1;
    char *p = (char *)DE_ALLOC(a->alloc, n, 1, a->tag);
    if (p)
        memcpy(p, s, n);
    return p;
}

static void free_cstr(const de_backend_auth *a, char *s) {
    if (s) {
        const size_t n = strlen(s) + 1;
        memset(s, 0, n);
        DE_FREE(a->alloc, s, n);
    }
}

static bool str_is(de_str s, const char *lit) {
    const size_t n = strlen(lit);
    return s.ptr && s.len == n && memcmp(s.ptr, lit, n) == 0;
}

static de_str json_str(const de_backend_json *obj, const char *key) {
    return de_backend_json_string(de_backend_json_get(obj, key));
}

static bool valid_kid(const char *k) {
    const size_t n = strlen(k);
    if (n == 0 || n > KID_MAX)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return false;
    }
    return true;
}

static const char *provider_name(u32 p) {
    switch (p) {
    case DE_BACKEND_AUTH_APPLE: return "apple";
    case DE_BACKEND_AUTH_STEAM: return "steam";
    case DE_BACKEND_AUTH_DEVICE: return "device";
    case DE_BACKEND_AUTH_DEV: return "dev";
    default: return "";
    }
}

static u32 provider_from(de_str s) {
    if (str_is(s, "apple"))
        return DE_BACKEND_AUTH_APPLE;
    if (str_is(s, "steam"))
        return DE_BACKEND_AUTH_STEAM;
    if (str_is(s, "device"))
        return DE_BACKEND_AUTH_DEVICE;
    if (str_is(s, "dev"))
        return DE_BACKEND_AUTH_DEV;
    return 0;
}

static void fail(de_backend_response *resp, u16 status, const char *code, const char *msg) {
    de_backend_respond_error(resp, status, code, msg, (de_str){NULL, 0});
}

static void fail_db(de_backend_auth *a, de_backend_response *resp, bool in_tx) {
    if (in_tx)
        (void)de_backend_db_rollback(a->db);
    de_error_clear();
    fail(resp, 500, "internal_error", "storage error");
}

static const auth_tenant *find_tenant(const de_backend_auth *a, de_str id) {
    for (u32 i = 0; i < a->tenant_count; ++i) {
        if (strlen(a->tenants[i].id) == id.len && memcmp(a->tenants[i].id, id.ptr, id.len) == 0)
            return &a->tenants[i];
    }
    return NULL;
}

/* ---------- Tiny query runner ---------- */

typedef enum arg_type { A_I64, A_TEXT, A_BLOB, A_NULL } arg_type;

typedef struct arg {
    arg_type t;
    i64 i;
    de_str s;
} arg;

#define AI(v)  ((arg){A_I64, (i64)(v), {NULL, 0}})
#define AS(v)  ((arg){A_TEXT, 0, (v)})
#define AC(v)  ((arg){A_TEXT, 0, de_str_from_cstr(v)})
#define AB(p, n) ((arg){A_BLOB, 0, (de_str){(const char *)(p), (n)}})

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

/* Runs `sql`; when `out` is given, reads up to `out_n` i64 columns of the first row (a NULL
 * column reads as INT64_MIN). `*found` tells whether a row came back. */
static de_result q(de_backend_db *db, const char *sql, const arg *args, u32 n, i64 *out,
                   u32 out_n, bool *found) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, sql, &st));
    de_result r = bind_args(st, args, n);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row && out) {
        for (u32 c = 0; c < out_n; ++c)
            out[c] = de_backend_stmt_column_is_null(st, c) ? INT64_MIN
                                                           : de_backend_stmt_column_i64(st, c);
    }
    de_backend_stmt_finalize(st);
    if (found)
        *found = row;
    return r;
}

static de_result audit(de_backend_auth *a, i64 account, const char *event, const char *provider) {
    const arg args[] = {AI(now_s(a)), account > 0 ? AI(account) : (arg){A_NULL, 0, {NULL, 0}},
                        AC(event), provider ? AC(provider) : (arg){A_NULL, 0, {NULL, 0}}};
    return q(a->db, "INSERT INTO auth_audit(at, account_id, event, provider) VALUES(?,?,?,?)",
             args, 4, NULL, 0, NULL);
}

/* The same event in the hash-chained audit log (DBE-R37), inside the caller's transaction. */
static de_result audit_log(de_backend_auth *a, i64 account, const char *event, const char *detail) {
    char target[32], action[32];
    (void)snprintf(target, sizeof target, "account:%lld", (long long)account);
    (void)snprintf(action, sizeof action, "auth:%s", event);
    de_backend_auditlog_entry e = {0};
    e.actor = account;
    e.target = de_str_from_cstr(target);
    e.action = de_str_from_cstr(action);
    e.detail = detail ? de_str_from_cstr(detail) : (de_str){NULL, 0};
    e.at = now_s(a);
    return de_backend_auditlog_append(a->db, &e);
}

/* ---------- Parsers (exposed for tests and fuzzing) ---------- */

static bool b64_into_arena(de__barena *arena, de_str in, size_t cap, de_str *out) {
    if (in.len > cap * 2u)
        return false;
    const size_t room = in.len; /* decoded is always shorter */
    u8 *buf = (u8 *)de__barena_push(arena, room + 1u, 1);
    size_t n = 0;
    if (!buf || !de__b64url_decode(in, buf, room, &n) || n > cap)
        return false;
    buf[n] = 0;
    *out = (de_str){(const char *)buf, n};
    return true;
}

de_result de__auth_parse_jwks(de__barena *arena, de_str jwks, de__apple_key *keys, u32 cap,
                              u32 *count) {
    *count = 0;
    de_backend_json *root = NULL;
    de_backend_json_error err;
    if (de__json_parse(arena, jwks, 8, &root, &err) != DE_OK)
        return DE_ERR_PARSE;
    const de_backend_json *list = de_backend_json_get(root, "keys");
    if (de_backend_json_type_of(root) != DE_BACKEND_JSON_OBJECT ||
        de_backend_json_type_of(list) != DE_BACKEND_JSON_ARRAY)
        return DE_ERR_PARSE;
    for (u32 i = 0; i < de_backend_json_count(list) && *count < cap; ++i) {
        const de_backend_json *k = de_backend_json_at(list, i);
        const de_str kty = json_str(k, "kty"), use = json_str(k, "use"), alg = json_str(k, "alg");
        const de_str kid = json_str(k, "kid");
        if (!str_is(kty, "RSA") || (use.ptr && !str_is(use, "sig")) ||
            (alg.ptr && !str_is(alg, "RS256")) || !kid.ptr || kid.len == 0 || kid.len >= 64)
            continue;
        de_str n, e;
        if (!b64_into_arena(arena, json_str(k, "n"), DE__RSA_MAX_BYTES + 1u, &n) ||
            !b64_into_arena(arena, json_str(k, "e"), 8, &e) || e.len == 0)
            continue;
        while (n.len > 0 && n.ptr[0] == 0) {
            n.ptr++;
            n.len--;
        }
        if (n.len < DE__RSA_MIN_BYTES || n.len > DE__RSA_MAX_BYTES || (n.ptr[n.len - 1] & 1) == 0)
            continue;
        de__apple_key *out = &keys[(*count)++];
        memset(out, 0, sizeof *out);
        memcpy(out->kid, kid.ptr, kid.len);
        memcpy(out->n, n.ptr, n.len);
        out->n_len = (u32)n.len;
        memcpy(out->e, e.ptr, e.len);
        out->e_len = (u32)e.len;
    }
    return DE_OK;
}

static bool aud_matches(const de_backend_json *aud, const de__apple_check *chk) {
    for (u32 i = 0; i < chk->audience_count; ++i) {
        if (de_backend_json_type_of(aud) == DE_BACKEND_JSON_STRING) {
            if (str_is(de_backend_json_string(aud), chk->audiences[i]))
                return true;
        } else if (de_backend_json_type_of(aud) == DE_BACKEND_JSON_ARRAY) {
            for (u32 j = 0; j < de_backend_json_count(aud); ++j) {
                if (str_is(de_backend_json_string(de_backend_json_at(aud, j)), chk->audiences[i]))
                    return true;
            }
        }
    }
    return false;
}

const char *de__auth_verify_apple(de__barena *arena, de_str token, const de__apple_check *chk,
                                  de__apple_claims *out) {
    memset(out, 0, sizeof *out);
    if (!token.ptr || token.len == 0 || token.len > APPLE_TOKEN_MAX)
        return "malformed";
    size_t d1 = 0, d2 = 0;
    u32 dots = 0;
    for (size_t i = 0; i < token.len; ++i) {
        if (token.ptr[i] == '.') {
            if (dots == 0)
                d1 = i;
            else
                d2 = i;
            dots++;
        }
    }
    if (dots != 2)
        return "malformed";
    const de_str h = {token.ptr, d1};
    const de_str p = {token.ptr + d1 + 1, d2 - d1 - 1};
    const de_str s = {token.ptr + d2 + 1, token.len - d2 - 1};
    de_str hj, pj, sig;
    de_backend_json *hdr = NULL, *pl = NULL;
    de_backend_json_error err;
    if (!b64_into_arena(arena, h, 2048, &hj) || de__json_parse(arena, hj, 8, &hdr, &err) != DE_OK ||
        de_backend_json_type_of(hdr) != DE_BACKEND_JSON_OBJECT)
        return "malformed";
    if (!str_is(json_str(hdr, "alg"), "RS256"))
        return "bad_algorithm";
    const de_str kid = json_str(hdr, "kid");
    if (!kid.ptr)
        return "malformed";
    const de__apple_key *key = NULL;
    for (u32 i = 0; i < chk->key_count; ++i) {
        if (str_is(kid, chk->keys[i].kid))
            key = &chk->keys[i];
    }
    if (!key) {
        out->unknown_kid = true;
        return "unknown_key";
    }
    if (!b64_into_arena(arena, s, DE__RSA_MAX_BYTES, &sig))
        return "bad_signature";
    u8 hash[32];
    de__sha256(token.ptr, d2, hash);
    if (!de__rsa_pkcs1_sha256_verify(key->n, key->n_len, key->e, key->e_len, (const u8 *)sig.ptr,
                                     sig.len, hash))
        return "bad_signature";
    /* Only a signed payload is read. */
    if (!b64_into_arena(arena, p, 8192, &pj) || de__json_parse(arena, pj, 8, &pl, &err) != DE_OK ||
        de_backend_json_type_of(pl) != DE_BACKEND_JSON_OBJECT)
        return "malformed";
    if (!str_is(json_str(pl, "iss"), "https://appleid.apple.com"))
        return "wrong_issuer";
    if (!aud_matches(de_backend_json_get(pl, "aud"), chk))
        return "wrong_audience";
    i64 exp = 0, iat = 0;
    if (!de_backend_json_i64(de_backend_json_get(pl, "exp"), &exp))
        return "malformed";
    if (exp <= chk->now)
        return "expired";
    if (de_backend_json_get(pl, "iat") && (!de_backend_json_i64(de_backend_json_get(pl, "iat"), &iat) ||
                                           iat > chk->now + CLOCK_SKEW_S))
        return "not_yet_valid";
    const de_str sub = json_str(pl, "sub");
    if (!sub.ptr || sub.len == 0 || sub.len > SUBJECT_MAX || memchr(sub.ptr, 0, sub.len))
        return "malformed";
    if (chk->nonce.ptr) {
        const de_str nonce = json_str(pl, "nonce");
        if (!nonce.ptr || nonce.len != chk->nonce.len ||
            memcmp(nonce.ptr, chk->nonce.ptr, nonce.len) != 0)
            return "nonce_mismatch";
    }
    out->nonce = json_str(pl, "nonce");
    out->sub = sub;
    out->exp = exp;
    return NULL;
}

const char *de__auth_parse_steam_reply(de__barena *arena, de_str body, char steamid[24],
                                       bool *banned) {
    steamid[0] = 0;
    *banned = false;
    de_backend_json *root = NULL;
    de_backend_json_error err;
    if (de__json_parse(arena, body, 8, &root, &err) != DE_OK)
        return "malformed";
    const de_backend_json *resp = de_backend_json_get(root, "response");
    if (de_backend_json_get(resp, "error"))
        return "rejected";
    const de_backend_json *params = de_backend_json_get(resp, "params");
    if (de_backend_json_type_of(params) != DE_BACKEND_JSON_OBJECT)
        return "malformed";
    if (!str_is(json_str(params, "result"), "OK"))
        return "rejected";
    const de_str id = json_str(params, "steamid");
    if (!id.ptr || id.len == 0 || id.len > 20)
        return "malformed";
    u64 v = 0; /* a SteamID64: decimal digits of a u64 (DENG-941 fuzz finding) */
    for (size_t i = 0; i < id.len; ++i) {
        if (id.ptr[i] < '0' || id.ptr[i] > '9')
            return "malformed";
        const u64 d = (u64)(id.ptr[i] - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return "malformed";
        v = v * 10u + d;
    }
    memcpy(steamid, id.ptr, id.len);
    steamid[id.len] = 0;
    *banned = de_backend_json_bool(de_backend_json_get(params, "publisherbanned"));
    return NULL;
}

/* ---------- Server tokens ---------- */

/* "<prefix><kid>.<base64url(payload)>.<base64url(HMAC-SHA-256)>", signed with the first key. The
 * MAC covers the prefix, so a token of one type never verifies as another. */
static de_result seal_token(de_backend_auth *a, const char *prefix, de_str text, char *out,
                            size_t cap) {
    const auth_key *k = &a->keys[0];
    const size_t kl = strlen(k->kid);
    const size_t need = 5 + kl + 1 + de__b64url_encoded_len(text.len) + 1 + 43 + 1;
    if (need > cap)
        return DE_FAIL(DE_ERR_INTERNAL, "auth: token too long");
    size_t o = 0;
    memcpy(out, prefix, 5);
    o = 5;
    memcpy(out + o, k->kid, kl);
    o += kl;
    out[o++] = '.';
    o += de__b64url_encode(text.ptr, text.len, out + o);
    u8 mac[32];
    de__hmac_sha256(k->secret, k->len, out, o, mac);
    out[o++] = '.';
    o += de__b64url_encode(mac, 32, out + o);
    out[o] = '\0';
    return DE_OK;
}

/* Splits a token "<prefix><kid>.<payload>.<mac>" and checks its MAC against the key named by
 * the kid (every key verifies, so rotation works), in constant time. On success `*pay` is the
 * base64url payload. Returns false for any malformed, oversized or forged token. */
static bool verify_token(const de_backend_auth *a, de_str tok, const char *prefix, size_t max,
                         de_str *pay) {
    if (tok.len < 6 || tok.len > max || memcmp(tok.ptr, prefix, 5) != 0)
        return false;
    const char *kid0 = tok.ptr + 5;
    const char *end = tok.ptr + tok.len;
    const char *d1 = memchr(kid0, '.', (size_t)(end - kid0));
    if (!d1)
        return false;
    const char *d2 = memchr(d1 + 1, '.', (size_t)(end - d1 - 1));
    if (!d2 || memchr(d2 + 1, '.', (size_t)(end - d2 - 1)))
        return false;
    const de_str kid = {kid0, (size_t)(d1 - kid0)};
    const auth_key *key = NULL;
    for (u32 i = 0; i < a->key_count; ++i) {
        if (str_is(kid, a->keys[i].kid))
            key = &a->keys[i];
    }
    if (!key)
        return false;
    u8 mac[32], got[33];
    size_t got_len = 0;
    de__hmac_sha256(key->secret, key->len, tok.ptr, (size_t)(d2 - tok.ptr), mac);
    if (!de__b64url_decode((de_str){d2 + 1, (size_t)(end - d2 - 1)}, got, sizeof got, &got_len) ||
        got_len != 32 || !de__ct_equal(mac, got, 32))
        return false;
    *pay = (de_str){d1 + 1, (size_t)(d2 - d1 - 1)};
    return true;
}

static de_result make_access(de_backend_auth *a, i64 account, de_str tenant, i64 family, i64 now,
                             char *out, size_t cap) {
    de_backend_jw *jw = NULL;
    DE_TRY(de_backend_jw_create(a->alloc, &jw));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("dep"));
    de_backend_jw_cstr(jw, a->deployment);
    de_backend_jw_key(jw, DE_STR("acc"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("ten"));
    de_backend_jw_string(jw, tenant);
    de_backend_jw_key(jw, DE_STR("fam"));
    de_backend_jw_i64(jw, family);
    de_backend_jw_key(jw, DE_STR("iat"));
    de_backend_jw_i64(jw, now);
    de_backend_jw_key(jw, DE_STR("exp"));
    de_backend_jw_i64(jw, now + (i64)a->access_ttl);
    de_backend_jw_object_end(jw);
    de_str text;
    de_result r = de_backend_jw_text(jw, &text);
    if (r == DE_OK)
        r = seal_token(a, ACCESS_PREFIX, text, out, cap);
    de_backend_jw_destroy(jw);
    return r;
}

/* Checks an access token. Returns NULL and fills `p` (tenant in `tenant_buf`), or the error code
 * to answer with. */
static const char *check_access(de_backend_auth *a, de__barena *arena, de_str tok,
                                de_backend_principal *p, char tenant_buf[TENANT_ID_MAX + 1]) {
    de_str pay;
    if (!verify_token(a, tok, ACCESS_PREFIX, ACCESS_TOKEN_MAX, &pay))
        return "invalid_access_token";
    de_str pj;
    de_backend_json *pl = NULL;
    de_backend_json_error err;
    if (!b64_into_arena(arena, pay, 1024, &pj) ||
        de__json_parse(arena, pj, 4, &pl, &err) != DE_OK)
        return "invalid_access_token";
    i64 acc = 0, fam = 0, exp = 0;
    const de_str ten = json_str(pl, "ten");
    if (!str_is(json_str(pl, "dep"), a->deployment) ||
        !de_backend_json_i64(de_backend_json_get(pl, "acc"), &acc) ||
        !de_backend_json_i64(de_backend_json_get(pl, "fam"), &fam) ||
        !de_backend_json_i64(de_backend_json_get(pl, "exp"), &exp) || !ten.ptr ||
        ten.len > TENANT_ID_MAX)
        return "invalid_access_token";
    if (exp <= now_s(a))
        return "token_expired";
    memcpy(tenant_buf, ten.ptr, ten.len);
    tenant_buf[ten.len] = 0;
    p->account_id = acc;
    p->family_id = fam;
    p->expires_at = exp;
    p->tenant = (de_str){tenant_buf, ten.len};
    return NULL;
}

/* ---------- Service tokens (DENG-1035) ----------
 * A signed credential for a session host in another process. It uses the access-token signing
 * keys and their rotation but has its own prefix ("des1.") and its own type claim, so the MAC of
 * one kind never verifies as the other. Claims: typ "svc", dep (deployment), svc (service id),
 * tenant, iat, exp. Only routes declared with a `service` accept it; every other route reads a
 * "des1." token as an invalid access token, and a service route reads a "dea1." token (player or
 * operator) as an invalid service token. */

static bool valid_service_id(const char *s) {
    const size_t n = s ? strlen(s) : 0;
    if (n == 0 || n > SERVICE_ID_MAX || !(s[0] >= 'a' && s[0] <= 'z'))
        return false;
    for (size_t i = 1; i < n; ++i) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool valid_tenant_chars(const char *s) {
    const size_t n = s ? strlen(s) : 0;
    if (n == 0 || n > TENANT_ID_MAX)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

de_result de_backend_auth_mint_service_token(de_backend_auth *a, const char *service,
                                             const char *tenant, u32 ttl_s, char *out,
                                             size_t cap) {
    if (!a || !out || cap == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mint_service_token: NULL argument");
    out[0] = '\0';
    if (!valid_service_id(service) || !valid_tenant_chars(tenant) ||
        ttl_s > (u32)SERVICE_TTL_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mint_service_token: bad service, tenant or ttl");
    const i64 now = now_s(a);
    const i64 ttl = ttl_s ? (i64)ttl_s : (i64)SERVICE_TTL_DEFAULT;
    de_backend_jw *jw = NULL;
    DE_TRY(de_backend_jw_create(a->alloc, &jw));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("typ"));
    de_backend_jw_cstr(jw, "svc");
    de_backend_jw_key(jw, DE_STR("dep"));
    de_backend_jw_cstr(jw, a->deployment);
    de_backend_jw_key(jw, DE_STR("svc"));
    de_backend_jw_cstr(jw, service);
    de_backend_jw_key(jw, DE_STR("tenant"));
    de_backend_jw_cstr(jw, tenant);
    de_backend_jw_key(jw, DE_STR("iat"));
    de_backend_jw_i64(jw, now);
    de_backend_jw_key(jw, DE_STR("exp"));
    de_backend_jw_i64(jw, now + ttl);
    de_backend_jw_object_end(jw);
    de_str text;
    de_result r = de_backend_jw_text(jw, &text);
    if (r == DE_OK) {
        char tmp[SERVICE_TOKEN_MAX];
        r = seal_token(a, SERVICE_PREFIX, text, tmp, sizeof tmp);
        if (r == DE_OK) {
            const size_t n = strlen(tmp);
            if (n + 1 > cap)
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mint_service_token: buffer too small");
            else
                memcpy(out, tmp, n + 1);
        }
        crypto_wipe(tmp, sizeof tmp);
    }
    de_backend_jw_destroy(jw);
    return r;
}

/* Checks a service token. Returns NULL and fills `svc` and `tenant`, or the error code. */
static const char *check_service(de_backend_auth *a, de__barena *arena, de_str tok,
                                 char svc[SERVICE_ID_MAX + 1], char tenant[TENANT_ID_MAX + 1],
                                 i64 *exp_out) {
    de_str pay;
    if (!verify_token(a, tok, SERVICE_PREFIX, SERVICE_TOKEN_MAX, &pay))
        return "invalid_service_token";
    de_str pj;
    de_backend_json *pl = NULL;
    de_backend_json_error err;
    if (!b64_into_arena(arena, pay, 512, &pj) || de__json_parse(arena, pj, 4, &pl, &err) != DE_OK)
        return "invalid_service_token";
    i64 exp = 0;
    const de_str sv = json_str(pl, "svc");
    const de_str ten = json_str(pl, "tenant");
    if (!str_is(json_str(pl, "typ"), "svc") || !str_is(json_str(pl, "dep"), a->deployment) ||
        !de_backend_json_i64(de_backend_json_get(pl, "exp"), &exp) || !sv.ptr ||
        sv.len == 0 || sv.len > SERVICE_ID_MAX || !ten.ptr || ten.len == 0 ||
        ten.len > TENANT_ID_MAX)
        return "invalid_service_token";
    if (exp <= now_s(a))
        return "token_expired";
    memcpy(svc, sv.ptr, sv.len);
    svc[sv.len] = 0;
    memcpy(tenant, ten.ptr, ten.len);
    tenant[ten.len] = 0;
    *exp_out = exp;
    return NULL;
}

/* POST /v1/_admin/service-tokens {"service","tenant","ttl_s"?}: an operator mints a token
 * (the admin scope already checked the operator role, network list and audit reason). */
static void h_service_mint(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    const de_str sv = json_str(body, "service");
    const de_str ten = json_str(body, "tenant");
    i64 ttl = 0;
    const de_backend_json *tj = de_backend_json_get(body, "ttl_s");
    if (!body || de_backend_json_type_of(body) != DE_BACKEND_JSON_OBJECT || !sv.ptr ||
        !ten.ptr || sv.len > SERVICE_ID_MAX || ten.len > TENANT_ID_MAX ||
        (tj && (!de_backend_json_i64(tj, &ttl) || ttl < 0 || ttl > SERVICE_TTL_MAX))) {
        fail(resp, 422, "invalid_body",
             "body must be {\"service\",\"tenant\",\"ttl_s\"?} with ttl_s up to 31536000");
        return;
    }
    char svc[SERVICE_ID_MAX + 1], tn[TENANT_ID_MAX + 1];
    memcpy(svc, sv.ptr, sv.len);
    svc[sv.len] = 0;
    memcpy(tn, ten.ptr, ten.len);
    tn[ten.len] = 0;
    bool known = false;
    if (a->srv) {
        const u32 n = de_backend_server_tenant_count(a->srv);
        for (u32 i = 0; i < n && !known; ++i) {
            de_backend_tenant_info ti;
            if (de_backend_server_tenant_info(a->srv, i, &ti) == DE_OK && strcmp(ti.id, tn) == 0)
                known = true;
        }
    }
    if (!valid_service_id(svc) || !valid_tenant_chars(tn)) {
        fail(resp, 422, "invalid_body", "service or tenant is not a valid id");
        return;
    }
    if (!known) {
        fail(resp, 404, "tenant_not_found", "no such tenant");
        return;
    }
    char tok[SERVICE_TOKEN_MAX];
    if (de_backend_auth_mint_service_token(a, svc, tn, (u32)ttl, tok, sizeof tok) != DE_OK) {
        de_error_clear();
        fail(resp, 500, "internal_error", "could not mint the token");
        return;
    }
    const i64 life = ttl ? ttl : (i64)SERVICE_TTL_DEFAULT;
    de_backend_jw *w = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("service_token"));
    de_backend_jw_cstr(w, tok);
    de_backend_jw_key(w, DE_STR("service"));
    de_backend_jw_cstr(w, svc);
    de_backend_jw_key(w, DE_STR("tenant"));
    de_backend_jw_cstr(w, tn);
    de_backend_jw_key(w, DE_STR("expires_in"));
    de_backend_jw_i64(w, life);
    de_backend_jw_object_end(w);
    (void)de_backend_response_header(resp, "Cache-Control", "no-store");
    crypto_wipe(tok, sizeof tok);
}

/* Family still live, of this tenant, and the account not deleted. The tenant is checked too:
 * a removed tenant's family ids can be reused, and its old tokens must stay dead (DBE-R11.AC3). */
static de_result family_live(de_backend_auth *a, i64 family, i64 account, de_str tenant,
                             bool *live) {
    i64 cols[2];
    bool found = false;
    const arg args[] = {AI(family), AI(account), AS(tenant)};
    DE_TRY(q(a->db,
             "SELECT f.revoked_at, a.deleted_at FROM auth_family f JOIN account a"
             " ON a.id = f.account_id WHERE f.id = ? AND f.account_id = ? AND f.tenant = ?",
             args, 3, cols, 2, &found));
    *live = found && cols[0] == INT64_MIN && cols[1] == INT64_MIN;
    return DE_OK;
}

/* A new refresh token in `family`; `out` holds 5 + 43 + 1 bytes. */
static de_result make_refresh(de_backend_auth *a, i64 family, i64 now, char out[64]) {
    u8 raw[32], hash[32];
    DE_TRY(de__backend_random(raw, sizeof raw));
    memcpy(out, REFRESH_PREFIX, 5);
    const size_t n = 5 + de__b64url_encode(raw, sizeof raw, out + 5);
    memset(raw, 0, sizeof raw);
    de__sha256(out, n, hash);
    const arg args[] = {AB(hash, 32), AI(family), AI(now + (i64)a->refresh_ttl)};
    return q(a->db, "INSERT INTO auth_refresh(hash, family_id, expires_at) VALUES(?,?,?)", args, 3,
             NULL, 0, NULL);
}

/* ---------- Bans (DENG-951, DENG-994, DBE-R45) ---------- */

typedef struct ban_state {
    const char *scope; /* "deployment", "tenant" or NULL (not banned) */
    i64 expires_at;    /* 0 = no expiry */
} ban_state;

/* The ban in force on `account`: a deployment ban first, then a ban in `tenant` (none checked for
 * an empty `tenant`). Expired bans do not count. */
static de_result ban_in_force(de_backend_auth *a, i64 account, de_str tenant, ban_state *out) {
    out->scope = NULL;
    out->expires_at = 0;
    de__ban b = {0};
    if (a->dban_fn) {
        DE_TRY(a->dban_fn(account, &b, a->dban_user));
        if (b.banned) {
            out->scope = "deployment";
            out->expires_at = b.expires_at;
            return DE_OK;
        }
    }
    if (a->ban_fn && tenant.len) {
        b = (de__ban){0};
        DE_TRY(a->ban_fn(account, tenant, &b, a->ban_user));
        if (b.banned) {
            out->scope = "tenant";
            out->expires_at = b.expires_at;
        }
    }
    return DE_OK;
}

/* Writes the ban as {"scope","expires_at"} (expires_at null for a ban without expiry). */
static void ban_json(char *buf, size_t size, const ban_state *b) {
    if (b->expires_at > 0)
        (void)snprintf(buf, size, "{\"scope\":\"%s\",\"expires_at\":%lld}", b->scope,
                       (long long)b->expires_at);
    else
        (void)snprintf(buf, size, "{\"scope\":\"%s\",\"expires_at\":null}", b->scope);
}

/* 403 account_banned with details {"scope","expires_at"} (DBE-R45). */
static void fail_banned(de_backend_response *resp, const ban_state *b) {
    char details[96];
    ban_json(details, sizeof details, b);
    de_backend_respond_error(resp, 403, "account_banned",
                             strcmp(b->scope, "deployment") == 0
                                 ? "the account is banned on this deployment"
                                 : "the account is banned in this game",
                             de_str_from_cstr(details));
}

static void respond_tokens(de_backend_auth *a, de_backend_response *resp, i64 account,
                           bool created, const char *access, const char *refresh,
                           const ban_state *ban) {
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("account_id"));
    de_backend_jw_i64(w, account);
    de_backend_jw_key(w, DE_STR("created"));
    de_backend_jw_bool(w, created);
    if (ban && ban->scope) {
        /* The tokens reach only the account's export and deletion routes (DBE-R45.AC4). */
        de_backend_jw_key(w, DE_STR("banned"));
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("scope"));
        de_backend_jw_cstr(w, ban->scope);
        de_backend_jw_key(w, DE_STR("expires_at"));
        if (ban->expires_at > 0)
            de_backend_jw_i64(w, ban->expires_at);
        else
            de_backend_jw_null(w);
        de_backend_jw_object_end(w);
    }
    de_backend_jw_key(w, DE_STR("access_token"));
    de_backend_jw_cstr(w, access);
    de_backend_jw_key(w, DE_STR("token_type"));
    de_backend_jw_cstr(w, "Bearer");
    de_backend_jw_key(w, DE_STR("expires_in"));
    de_backend_jw_i64(w, (i64)a->access_ttl);
    de_backend_jw_key(w, DE_STR("refresh_token"));
    de_backend_jw_cstr(w, refresh);
    de_backend_jw_key(w, DE_STR("refresh_expires_in"));
    de_backend_jw_i64(w, (i64)a->refresh_ttl);
    de_backend_jw_object_end(w);
    (void)de_backend_response_header(resp, "Cache-Control", "no-store");
}

/* ---------- Provider verification ---------- */

/* ---------- Provider fetches (DENG-1005, DBE-R2) ----------
 * The deployment's fetch function blocks for a whole HTTPS round trip, so it runs on a small pool
 * of auth worker threads (de_thread, started on first use, at most FETCH_WORKERS_MAX). A request
 * that needs a fetch parks on its job (de__backend_request_defer) and the poll thread goes on
 * serving other connections. When the job is done or its deadline has passed, the server runs the
 * handler again and the handler reads the job's result.
 *
 * All job memory is allocated and freed on the poll thread; a worker only runs the fetch and
 * stores its result under `lock`. Every request that waits for Apple's keys shares one JWKS fetch,
 * and identical Steam calls (the same URL) share one fetch. A fetch past its deadline answers its
 * waiters 503; a late JWKS still refreshes the key cache when it arrives. */

typedef enum job_state { JOB_QUEUED, JOB_RUNNING, JOB_DONE } job_state;

typedef struct fetch_job {
    struct fetch_job *next;  /* a->jobs */
    struct fetch_job *qnext; /* a->queue_head.. (under lock) */
    de_backend_auth *a;
    bool apple;
    bool applied; /* apple: the result has been offered to the key cache */
    u8 url_hash[32];
    char *url; /* the Steam URL holds the publisher key: wiped on free */
    size_t url_size;
    char *body; /* DE_BACKEND_FETCH_MAX + 1 */
    /* Written by the worker under lock before `state` becomes JOB_DONE. */
    size_t len;
    u16 status;
    bool ok; /* the fetch function returned DE_OK */
    job_state state;
    u64 deadline_ns; /* de_time_now_ns() */
    u32 waiters;     /* parked requests that hold the job */
    i64 started_s;   /* auth clock at the start: the JWKS fetched_at */
} fetch_job;

static i32 fetch_worker(void *user) {
    de_backend_auth *a = (de_backend_auth *)user;
    de_mutex_lock(&a->lock);
    for (;;) {
        while (!a->queue_head && !a->stopping) {
            a->idle_workers++;
            de_cond_wait(&a->wake, &a->lock);
            a->idle_workers--;
        }
        if (a->stopping)
            break; /* queued jobs are freed by destroy */
        fetch_job *j = a->queue_head;
        a->queue_head = j->qnext;
        a->queued--;
        if (!a->queue_head)
            a->queue_tail = NULL;
        j->qnext = NULL;
        j->state = JOB_RUNNING;
        de_mutex_unlock(&a->lock);
        size_t len = 0;
        u16 status = 0;
        const bool ok =
            a->fetch(j->url, j->body, DE_BACKEND_FETCH_MAX, &len, &status, a->fetch_user) == DE_OK;
        if (!ok)
            de_error_clear();
        de_mutex_lock(&a->lock);
        j->len = len;
        j->status = status;
        j->ok = ok;
        j->state = JOB_DONE;
    }
    de_mutex_unlock(&a->lock);
    return 0;
}

static job_state job_state_of(fetch_job *j) {
    de_mutex_lock(&j->a->lock);
    const job_state st = j->state;
    de_mutex_unlock(&j->a->lock);
    return st;
}

/* Joinable: not finished and not past its deadline. */
static bool job_live(fetch_job *j) {
    return job_state_of(j) != JOB_DONE && de_time_now_ns() < j->deadline_ns;
}

static void job_free(de_backend_auth *a, fetch_job *j) {
    if (j->url) {
        crypto_wipe(j->url, j->url_size);
        DE_FREE(a->alloc, j->url, j->url_size);
    }
    if (j->body)
        DE_FREE(a->alloc, j->body, DE_BACKEND_FETCH_MAX + 1u);
    DE_FREE(a->alloc, j, sizeof *j);
}

/* A finished JWKS fetch replaces the cached keys when it holds a usable key; otherwise the cache
 * keeps what it had (the same rule as the synchronous fetch before DENG-1005). */
static void apple_apply(de_backend_auth *a, fetch_job *j) {
    j->applied = true;
    if (!j->ok || j->status != 200 || j->len > DE_BACKEND_FETCH_MAX)
        return;
    de__barena ar;
    de__barena_init(&ar, a->alloc, (size_t)8 * 1024 * 1024, a->tag);
    de__apple_key *tmp = (de__apple_key *)de__barena_push(&ar, sizeof a->apple, 16);
    u32 count = 0;
    const bool ok = tmp &&
                    de__auth_parse_jwks(&ar, (de_str){j->body, j->len}, tmp, DE__APPLE_KEYS_MAX,
                                        &count) == DE_OK &&
                    count > 0;
    if (ok) {
        memcpy(a->apple, tmp, sizeof(de__apple_key) * count);
        a->apple_count = count;
        a->apple_fetched_at = j->started_s;
    } else {
        de_error_clear();
    }
    de__barena_reset(&ar);
}

/* Applies finished JWKS fetches and frees finished jobs nobody waits on. Poll thread. */
static void jobs_reap(de_backend_auth *a) {
    fetch_job **pp = &a->jobs;
    while (*pp) {
        fetch_job *j = *pp;
        if (job_state_of(j) == JOB_DONE) {
            if (j->apple && !j->applied)
                apple_apply(a, j);
            if (j->waiters == 0) {
                if (a->apple_job == j)
                    a->apple_job = NULL;
                *pp = j->next;
                a->job_count--;
                job_free(a, j);
                continue;
            }
        }
        pp = &j->next;
    }
}

static bool job_ready(void *wait, u64 now_ns) {
    fetch_job *j = (fetch_job *)wait;
    return now_ns >= j->deadline_ns || job_state_of(j) == JOB_DONE;
}

static void job_release(void *wait) {
    fetch_job *j = (fetch_job *)wait;
    j->waiters--;
    jobs_reap(j->a);
}

static const de__backend_wait_ops k_job_wait = {job_ready, job_release};

static void job_wait(de_backend_auth *a, de_backend_request *req, fetch_job *j) {
    j->waiters++;
    de__backend_request_defer(req, &k_job_wait, j, a);
}

/* Queues a fetch of `url`; NULL when it cannot (no memory, too many fetches, no thread). */
static fetch_job *job_start(de_backend_auth *a, const char *url, bool apple, i64 now) {
    if (a->job_count >= FETCH_JOBS_MAX)
        return NULL;
    fetch_job *j = DE_NEW(a->alloc, fetch_job, a->tag);
    if (!j)
        return NULL;
    memset(j, 0, sizeof *j);
    j->a = a;
    j->apple = apple;
    j->started_s = now;
    j->url_size = strlen(url) + 1;
    j->url = (char *)DE_ALLOC(a->alloc, j->url_size, 1, a->tag);
    j->body = (char *)DE_ALLOC(a->alloc, DE_BACKEND_FETCH_MAX + 1u, 1, a->tag);
    if (!j->url || !j->body) {
        job_free(a, j);
        return NULL;
    }
    memcpy(j->url, url, j->url_size);
    de__sha256(url, j->url_size - 1, j->url_hash);
    j->deadline_ns = de_time_now_ns() + a->fetch_timeout_ns;
    de_mutex_lock(&a->lock);
    /* One more worker unless an idle one is free for this job too. */
    if (a->queued >= a->idle_workers && a->worker_count < FETCH_WORKERS_MAX) {
        if (de_thread_create(fetch_worker, a, "de_backend auth fetch", DE_THREAD_NORMAL, 0,
                             &a->workers[a->worker_count]) == DE_OK)
            a->worker_count++;
        else
            de_error_clear(); /* the running workers take it */
    }
    if (a->worker_count == 0) {
        de_mutex_unlock(&a->lock);
        job_free(a, j);
        return NULL;
    }
    if (a->queue_tail)
        a->queue_tail->qnext = j;
    else
        a->queue_head = j;
    a->queue_tail = j;
    a->queued++;
    de_cond_signal(&a->wake);
    de_mutex_unlock(&a->lock);
    j->next = a->jobs;
    a->jobs = j;
    a->job_count++;
    return j;
}

/* Parks `req` on a JWKS fetch: the one in flight, or a new one unless the last try was less than
 * APPLE_RETRY_S ago. False when the request is not parked (no fetch, throttled or no room). */
static bool apple_fetch_begin(de_backend_auth *a, de_backend_request *req, i64 now) {
    fetch_job *j = a->apple_job && job_live(a->apple_job) ? a->apple_job : NULL;
    if (!j) {
        if (!a->fetch || (a->apple_tried && now - a->apple_last_try < APPLE_RETRY_S))
            return false;
        a->apple_tried = true;
        a->apple_last_try = now;
        j = job_start(a, a->jwks_url, true, now);
        if (!j)
            return false;
        a->apple_job = j;
    }
    job_wait(a, req, j);
    return true;
}

/* A Steam call in flight with the same URL, or a new one. */
static fetch_job *steam_fetch_begin(de_backend_auth *a, const char *url, i64 now) {
    u8 h[32];
    de__sha256(url, strlen(url), h);
    for (fetch_job *j = a->jobs; j; j = j->next) {
        if (!j->apple && memcmp(j->url_hash, h, sizeof h) == 0 && job_live(j))
            return j;
    }
    return job_start(a, url, false, now);
}

/* Stops the workers (waiting for fetches in progress to return) and frees every job. */
static void jobs_shutdown(de_backend_auth *a) {
    de_mutex_lock(&a->lock);
    a->stopping = true;
    de_cond_broadcast(&a->wake);
    de_mutex_unlock(&a->lock);
    for (u32 i = 0; i < a->worker_count; ++i)
        (void)de_thread_join(a->workers[i]);
    a->worker_count = 0;
    while (a->jobs) {
        fetch_job *j = a->jobs;
        a->jobs = j->next;
        job_free(a, j);
    }
    a->job_count = 0;
    a->apple_job = NULL;
    a->queue_head = a->queue_tail = NULL;
    a->queued = 0;
}

static void pct_append(de_strbuf *b, const char *s, bool *ok) {
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; ++s) {
        const unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            *ok &= de_strbuf_append_char(b, (char)c) == DE_OK;
        } else {
            *ok &= de_strbuf_append_char(b, '%') == DE_OK;
            *ok &= de_strbuf_append_char(b, hex[c >> 4]) == DE_OK;
            *ok &= de_strbuf_append_char(b, hex[c & 15]) == DE_OK;
        }
    }
}

/* The token's nonce claim must answer a nonce this server issued to tenant `t` (DENG-1006): the
 * claim is the nonce itself or the lowercase hex SHA-256 of it (Apple's documented pattern, where
 * the app passes the hash to ASAuthorizationAppleIDRequest). The first good token consumes the
 * nonce, so a replayed token, a nonce of another tenant and an expired nonce are all refused. */
static bool apple_nonce_ok(de_backend_auth *a, de_backend_response *resp, const auth_tenant *t,
                           de_str nonce, de_str claim, i64 now) {
    if (!nonce.ptr || nonce.len == 0 || nonce.len > 64) {
        fail(resp, 400, "invalid_request", "nonce (from auth/apple/nonce) is required");
        return false;
    }
    u8 h[32];
    char hex[65];
    de__sha256(nonce.ptr, nonce.len, h);
    for (u32 i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
    const bool raw = claim.len == nonce.len && memcmp(claim.ptr, nonce.ptr, nonce.len) == 0;
    const bool hashed = claim.len == 64 && memcmp(claim.ptr, hex, 64) == 0;
    if (!claim.ptr || (!raw && !hashed)) {
        fail(resp, 401, "invalid_credential",
             "the Apple identity token was refused (nonce_mismatch)");
        return false;
    }
    const arg args[] = {AS(nonce), AC(t->id), AI(now)};
    if (q(a->db,
          "DELETE FROM auth_apple_nonce WHERE nonce = ? AND tenant = ? AND expires_at > ?", args,
          3, NULL, 0, NULL) != DE_OK) {
        fail_db(a, resp, false);
        return false;
    }
    if (de_backend_db_changes(a->db) != 1) {
        fail(resp, 401, "invalid_credential", "unknown, used or expired nonce");
        return false;
    }
    return true;
}

static bool verify_apple(de_backend_auth *a, de_backend_request *req, de_backend_response *resp,
                         const auth_tenant *t, const de_backend_json *body, verified *v) {
    const de_str token = json_str(body, "identity_token");
    const de_backend_json *nj = de_backend_json_get(body, "nonce");
    if (!token.ptr || (nj && de_backend_json_type_of(nj) != DE_BACKEND_JSON_STRING)) {
        fail(resp, 400, "invalid_request", "identity_token (string) is required");
        return false;
    }
    const de_str nonce = nj ? de_backend_json_string(nj) : (de_str){NULL, 0};
    const i64 now = now_s(a);
    /* A resumed request (DENG-1005) reads the keys its JWKS fetch left; it starts no new fetch. A
     * parked request returns false with no response: the server runs the handler again later. */
    fetch_job *w = (fetch_job *)de__backend_request_wait(req);
    jobs_reap(a);
    if (!w && (a->apple_count == 0 || now - a->apple_fetched_at > (i64)a->apple_ttl) &&
        apple_fetch_begin(a, req, now))
        return false;
    if (a->apple_count == 0) {
        fail(resp, 503, "provider_unavailable",
             w && job_state_of(w) != JOB_DONE ? "Apple's signing keys did not arrive in time"
                                              : "Apple's signing keys are not available");
        return false;
    }
    /* The nonce claim is checked below, against the server's nonce, after the signature. */
    de__apple_check chk = {a->apple,     a->apple_count, (const char *const *)t->aud,
                           t->aud_count, now,            {NULL, 0}};
    de__apple_claims claims;
    de__barena *ar = de__backend_request_arena(req);
    const char *why = de__auth_verify_apple(ar, token, &chk, &claims);
    if (why && claims.unknown_kid && !w && apple_fetch_begin(a, req, now))
        return false; /* verified again with the new keys when the fetch ends */
    if (why) {
        char msg[96];
        snprintf(msg, sizeof msg, "the Apple identity token was refused (%s)", why);
        fail(resp, 401, "invalid_credential", msg);
        return false;
    }
    if (!apple_nonce_ok(a, resp, t, nonce, claims.nonce, now))
        return false;
    v->provider = "apple";
    memcpy(v->subject, claims.sub.ptr, claims.sub.len);
    v->subject[claims.sub.len] = 0;
    return true;
}

/* Reads a finished Steam fetch (poll thread; the job's result is final once JOB_DONE). */
static bool steam_finish(de_backend_request *req, de_backend_response *resp, fetch_job *j,
                         verified *v) {
    if (!j->ok || j->status != 200 || j->len > DE_BACKEND_FETCH_MAX) {
        fail(resp, 503, "provider_unavailable", "the Steam Web API did not answer");
        return false;
    }
    char steamid[24];
    bool banned = false;
    const char *why = de__auth_parse_steam_reply(de__backend_request_arena(req),
                                                 (de_str){j->body, j->len}, steamid, &banned);
    if (why) {
        fail(resp, 401, "invalid_credential", "the Steam ticket was refused");
        return false;
    }
    if (banned) {
        fail(resp, 403, "provider_banned", "the Steam account is banned by the publisher");
        return false;
    }
    v->provider = "steam";
    snprintf(v->subject, sizeof v->subject, "%s", steamid);
    return true;
}

static bool verify_steam(de_backend_auth *a, de_backend_request *req, de_backend_response *resp,
                         const auth_tenant *t, const de_backend_json *body, verified *v) {
    const de_str ticket = json_str(body, "ticket");
    bool hex_ok = ticket.ptr && ticket.len >= 2 && ticket.len <= STEAM_TICKET_MAX &&
                  ticket.len % 2 == 0;
    for (size_t i = 0; hex_ok && i < ticket.len; ++i) {
        const char c = ticket.ptr[i];
        hex_ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }
    if (!hex_ok) {
        fail(resp, 400, "invalid_request", "ticket (hex string) is required");
        return false;
    }
    if (!a->fetch || !a->steam_key || t->steam_app_id == 0) {
        fail(resp, 503, "provider_unavailable", "Steam verification is not configured");
        return false;
    }
    fetch_job *w = (fetch_job *)de__backend_request_wait(req);
    if (w && !w->apple) {
        if (job_state_of(w) != JOB_DONE) {
            fail(resp, 503, "provider_unavailable", "the Steam Web API did not answer in time");
            return false;
        }
        return steam_finish(req, resp, w, v);
    }
    de_strbuf url;
    de_strbuf_init(&url, a->alloc);
    bool ok = de_strbuf_append_cstr(&url, a->steam_base) == DE_OK &&
              de_strbuf_append_cstr(&url, "/ISteamUserAuth/AuthenticateUserTicket/v1/?key=") ==
                  DE_OK;
    pct_append(&url, a->steam_key, &ok);
    ok &= de_strbuf_appendf(&url, "&appid=%u&ticket=", (unsigned)t->steam_app_id) == DE_OK;
    ok &= de_strbuf_append(&url, ticket) == DE_OK;
    if (t->steam_identity) {
        ok &= de_strbuf_append_cstr(&url, "&identity=") == DE_OK;
        pct_append(&url, t->steam_identity, &ok);
    }
    fetch_job *j = ok ? steam_fetch_begin(a, de_strbuf_cstr(&url), now_s(a)) : NULL;
    /* The URL holds the publisher key. */
    if (url.ptr)
        memset(url.ptr, 0, url.len);
    de_strbuf_free(&url);
    if (!j) {
        de_error_clear();
        fail(resp, 503, "provider_unavailable", "the Steam Web API did not answer");
        return false;
    }
    job_wait(a, req, j);
    return false; /* parked: answered from steam_finish when the fetch ends */
}

static bool verify_device(de_backend_auth *a, de_backend_response *resp, const auth_tenant *t,
                          const de_backend_json *body, verified *v) {
    const de_str pk = json_str(body, "public_key"), ch = json_str(body, "challenge"),
                 sg = json_str(body, "signature");
    u8 pkb[33], sgb[65];
    size_t pkn = 0, sgn = 0;
    if (!pk.ptr || !ch.ptr || !sg.ptr || ch.len == 0 || ch.len > 64 ||
        !de__b64url_decode(pk, pkb, sizeof pkb, &pkn) || pkn != 32 ||
        !de__b64url_decode(sg, sgb, sizeof sgb, &sgn) || sgn != 64) {
        fail(resp, 400, "invalid_request",
             "public_key (32 bytes), challenge and signature (64 bytes) are required");
        return false;
    }
    char msg[sizeof DE_BACKEND_DEVICE_SIGN_PREFIX + 64];
    const size_t pl = sizeof DE_BACKEND_DEVICE_SIGN_PREFIX - 1;
    memcpy(msg, DE_BACKEND_DEVICE_SIGN_PREFIX, pl);
    memcpy(msg + pl, ch.ptr, ch.len);
    if (crypto_eddsa_check(sgb, pkb, (const u8 *)msg, pl + ch.len) != 0) {
        fail(resp, 401, "invalid_credential", "the device signature does not verify");
        return false;
    }
    /* Single use: the challenge is consumed by the first good signature, and only in the tenant
     * that issued it (DENG-1148): a challenge of another tenant is refused like an unknown one. */
    const arg args[] = {AS(ch), AC(t->id), AI(now_s(a))};
    if (q(a->db,
          "DELETE FROM auth_challenge WHERE challenge = ? AND tenant = ? AND expires_at > ?",
          args, 3, NULL, 0, NULL) != DE_OK) {
        fail_db(a, resp, false);
        return false;
    }
    if (de_backend_db_changes(a->db) != 1) {
        fail(resp, 401, "invalid_credential", "unknown, used or expired challenge");
        return false;
    }
    v->provider = "device";
    de__b64url_encode(pkb, 32, v->subject);
    return true;
}

/* Dev mode only (DBE-R26): the subject is the "user" name the developer types. There is no proof;
 * the provider can only be enabled when the deployment allows it and the tenant is a dev tenant. */
static bool verify_dev(de_backend_response *resp, const de_backend_json *body, verified *v) {
    const de_str u = json_str(body, "user");
    if (!u.ptr || u.len == 0 || u.len > 64) {
        fail(resp, 400, "invalid_request", "user (1 to 64 characters) is required");
        return false;
    }
    for (size_t i = 0; i < u.len; ++i) {
        const unsigned char ch = (unsigned char)u.ptr[i];
        if (ch < 0x21 || ch > 0x7e) {
            fail(resp, 400, "invalid_request", "user must be printable ASCII without spaces");
            return false;
        }
    }
    v->provider = "dev";
    memcpy(v->subject, u.ptr, u.len);
    v->subject[u.len] = 0;
    return true;
}

/* Verifies the credential in `body` for `provider` under tenant config `t`; writes the error. */
static bool verify_credential(de_backend_auth *a, de_backend_request *req,
                              de_backend_response *resp, const auth_tenant *t, u32 provider,
                              const de_backend_json *body, verified *v) {
    memset(v, 0, sizeof *v);
    if (!t || (t->providers & provider) == 0) {
        char details[64];
        snprintf(details, sizeof details, "{\"provider\":\"%s\"}", provider_name(provider));
        de_backend_respond_error(resp, 403, "provider_disabled",
                                 "this sign-in provider is not enabled for the tenant",
                                 de_str_from_cstr(details));
        return false;
    }
    switch (provider) {
    case DE_BACKEND_AUTH_APPLE: return verify_apple(a, req, resp, t, body, v);
    case DE_BACKEND_AUTH_STEAM: return verify_steam(a, req, resp, t, body, v);
    case DE_BACKEND_AUTH_DEV: return verify_dev(resp, body, v);
    default: return verify_device(a, resp, t, body, v);
    }
}

/* ---------- Handlers ---------- */

static bool read_body(de_backend_request *req, de_backend_response *resp,
                      const de_backend_json **body) {
    if (de_backend_request_json(req, resp, body) != DE_OK) {
        de_error_clear();
        return false;
    }
    if (de_backend_json_type_of(*body) != DE_BACKEND_JSON_OBJECT) {
        fail(resp, 400, "invalid_request", "the body must be a JSON object");
        return false;
    }
    return true;
}

static void sign_in(de_backend_auth *a, de_backend_request *req, de_backend_response *resp,
                    u32 provider) {
    const de_backend_json *body = NULL;
    if (!read_body(req, resp, &body))
        return;
    const de_str tenant = de_backend_request_tenant(req);
    verified v;
    if (!verify_credential(a, req, resp, find_tenant(a, tenant), provider, body, &v))
        return;
    const i64 now = now_s(a);
    if (de_backend_db_begin(a->db) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    i64 account = 0;
    bool found = false, created = false;
    const arg cred[] = {AC(v.provider), AC(v.subject)};
    if (q(a->db, "SELECT account_id FROM account_credential WHERE provider = ? AND subject = ?",
          cred, 2, &account, 1, &found) != DE_OK)
        goto db_error;
    if (!found) {
        const arg acc[] = {AI(now)};
        if (q(a->db, "INSERT INTO account(created_at) VALUES(?)", acc, 1, NULL, 0, NULL) != DE_OK)
            goto db_error;
        account = de_backend_db_last_insert_id(a->db);
        const arg link[] = {AI(account), AC(v.provider), AC(v.subject), AI(now)};
        if (q(a->db,
              "INSERT INTO account_credential(account_id, provider, subject, linked_at)"
              " VALUES(?,?,?,?)",
              link, 4, NULL, 0, NULL) != DE_OK ||
            audit(a, account, "account_created", v.provider) != DE_OK)
            goto db_error;
        created = true;
    }
    /* A banned account still signs in, but its tokens reach only its own export and deletion
     * routes (DBE-R45.AC4); the reply says so, and no tenant profile is made for it. */
    ban_state ban = {0};
    if (found && ban_in_force(a, account, tenant, &ban) != DE_OK)
        goto db_error;
    const arg mem[] = {AI(account), AS(tenant), AI(now)};
    if (q(a->db,
          "INSERT OR IGNORE INTO account_tenant(account_id, tenant, first_seen) VALUES(?,?,?)",
          mem, 3, NULL, 0, NULL) != DE_OK)
        goto db_error;
    if (!ban.scope && a->join_fn && a->join_fn(a->db, account, tenant, now, a->join_user) != DE_OK)
        goto db_error;
    const arg fam[] = {AI(account), AS(tenant), AI(now)};
    /* Family ids are never reused, even after a tenant's families are purged: the next id is
     * above both the live rows and the purge's floor, so a removed tenant's tokens stay dead. */
    if (q(a->db,
          "INSERT INTO auth_family(id, account_id, tenant, created_at) VALUES(1 + max("
          "coalesce((SELECT max(id) FROM auth_family), 0),"
          " coalesce((SELECT CAST(value AS INTEGER) FROM auth_meta WHERE key = 'family_floor'),"
          " 0)), ?, ?, ?)",
          fam, 3, NULL, 0, NULL) != DE_OK)
        goto db_error;
    const i64 family = de_backend_db_last_insert_id(a->db);
    char refresh[64], access[ACCESS_TOKEN_MAX];
    if (make_refresh(a, family, now, refresh) != DE_OK ||
        audit(a, account, "sign_in", v.provider) != DE_OK ||
        make_access(a, account, tenant, family, now, access, sizeof access) != DE_OK ||
        de_backend_db_commit(a->db) != DE_OK)
        goto db_error;
    respond_tokens(a, resp, account, created, access, refresh, &ban);
    memset(refresh, 0, sizeof refresh);
    return;
db_error:
    fail_db(a, resp, true);
}

static void h_apple(de_backend_request *req, de_backend_response *resp, void *user) {
    sign_in(user, req, resp, DE_BACKEND_AUTH_APPLE);
}
static void h_steam(de_backend_request *req, de_backend_response *resp, void *user) {
    sign_in(user, req, resp, DE_BACKEND_AUTH_STEAM);
}
static void h_device(de_backend_request *req, de_backend_response *resp, void *user) {
    sign_in(user, req, resp, DE_BACKEND_AUTH_DEVICE);
}
static void h_dev(de_backend_request *req, de_backend_response *resp, void *user) {
    sign_in(user, req, resp, DE_BACKEND_AUTH_DEV);
}

/* Issues a single-use server challenge for `provider` (device: auth_challenge; Apple: a nonce in
 * auth_apple_nonce), scoped to the request's tenant, and answers {"<key>", "expires_in"}. */
static void issue_challenge(de_backend_auth *a, de_backend_request *req, de_backend_response *resp,
                            u32 provider) {
    const de_str tenant = de_backend_request_tenant(req);
    const auth_tenant *t = find_tenant(a, tenant);
    if (!t || (t->providers & provider) == 0) {
        char details[64];
        snprintf(details, sizeof details, "{\"provider\":\"%s\"}", provider_name(provider));
        de_backend_respond_error(resp, 403, "provider_disabled",
                                 "this sign-in provider is not enabled for the tenant",
                                 de_str_from_cstr(details));
        return;
    }
    const bool apple = provider == DE_BACKEND_AUTH_APPLE;
    u8 raw[32];
    char ch[48];
    if (de__backend_random(raw, sizeof raw) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    de__b64url_encode(raw, sizeof raw, ch);
    const i64 now = now_s(a);
    const arg old[] = {AI(now)};
    const arg ins[] = {AC(ch), AI(now + CHALLENGE_TTL_S), AC(t->id)};
    de_result r;
    if (apple)
        r = q(a->db, "DELETE FROM auth_apple_nonce WHERE expires_at <= ?", old, 1, NULL, 0, NULL);
    else
        r = q(a->db, "DELETE FROM auth_challenge WHERE expires_at <= ?", old, 1, NULL, 0, NULL);
    if (r == DE_OK && apple)
        r = q(a->db, "INSERT INTO auth_apple_nonce(nonce, expires_at, tenant) VALUES(?,?,?)", ins,
              3, NULL, 0, NULL);
    else if (r == DE_OK)
        r = q(a->db, "INSERT INTO auth_challenge(challenge, expires_at, tenant) VALUES(?,?,?)",
              ins, 3, NULL, 0, NULL);
    if (r != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, apple ? DE_STR("nonce") : DE_STR("challenge"));
    de_backend_jw_cstr(w, ch);
    de_backend_jw_key(w, DE_STR("expires_in"));
    de_backend_jw_i64(w, CHALLENGE_TTL_S);
    de_backend_jw_object_end(w);
}

static void h_device_challenge(de_backend_request *req, de_backend_response *resp, void *user) {
    issue_challenge(user, req, resp, DE_BACKEND_AUTH_DEVICE);
}
static void h_apple_nonce(de_backend_request *req, de_backend_response *resp, void *user) {
    issue_challenge(user, req, resp, DE_BACKEND_AUTH_APPLE);
}

static void h_refresh(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    const de_backend_json *body = NULL;
    if (!read_body(req, resp, &body))
        return;
    const de_str tok = json_str(body, "refresh_token");
    if (!tok.ptr || tok.len > 128) {
        fail(resp, 400, "invalid_request", "refresh_token (string) is required");
        return;
    }
    u8 hash[32];
    de__sha256(tok.ptr, tok.len, hash);
    const de_str tenant = de_backend_request_tenant(req);
    const i64 now = now_s(a);
    if (de_backend_db_begin(a->db) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(a->db,
                              "SELECT r.family_id, r.expires_at, r.used_at, f.account_id,"
                              " f.revoked_at, a.deleted_at, f.tenant FROM auth_refresh r"
                              " JOIN auth_family f ON f.id = r.family_id"
                              " JOIN account a ON a.id = f.account_id WHERE r.hash = ?",
                              &st) != DE_OK)
        goto db_error;
    bool row = false;
    if (de_backend_stmt_bind_blob(st, 1, hash, 32) != DE_OK ||
        de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        goto db_error;
    }
    i64 family = 0, expires = 0, account = 0;
    bool used = false, revoked = false, same_tenant = false;
    if (row) {
        family = de_backend_stmt_column_i64(st, 0);
        expires = de_backend_stmt_column_i64(st, 1);
        used = !de_backend_stmt_column_is_null(st, 2);
        account = de_backend_stmt_column_i64(st, 3);
        revoked = !de_backend_stmt_column_is_null(st, 4) || !de_backend_stmt_column_is_null(st, 5);
        const de_str ft = de_backend_stmt_column_text(st, 6);
        same_tenant = ft.len == tenant.len && memcmp(ft.ptr, tenant.ptr, ft.len) == 0;
    }
    de_backend_stmt_finalize(st);
    const char *code = NULL, *msg = NULL;
    if (!row) {
        code = "invalid_refresh_token";
        msg = "unknown refresh token";
    } else if (!same_tenant) {
        code = "tenant_mismatch";
        msg = "the refresh token belongs to another tenant";
    } else if (revoked) {
        code = "token_revoked";
        msg = "the token family was revoked";
    } else if (used) {
        /* Reuse of a rotated token: someone else may hold the family (DBE-R29.AC1). */
        const arg rv[] = {AI(now), AI(family)};
        if (q(a->db, "UPDATE auth_family SET revoked_at = ? WHERE id = ?", rv, 2, NULL, 0,
              NULL) != DE_OK ||
            audit(a, account, "refresh_reuse_revoked", NULL) != DE_OK ||
            de_backend_db_commit(a->db) != DE_OK)
            goto db_error;
        fail(resp, 401, "refresh_token_reused",
             "the refresh token was already used; its token family is revoked");
        return;
    } else if (expires <= now) {
        code = "invalid_refresh_token";
        msg = "the refresh token expired";
    }
    if (code) {
        (void)de_backend_db_rollback(a->db);
        fail(resp, strcmp(code, "tenant_mismatch") == 0 ? 403 : 401, code, msg); /* DBE-R10.AC2 */
        return;
    }
    const arg use[] = {AI(now), AB(hash, 32)};
    if (q(a->db, "UPDATE auth_refresh SET used_at = ? WHERE hash = ? AND used_at IS NULL", use, 2,
          NULL, 0, NULL) != DE_OK)
        goto db_error;
    char refresh[64], access[ACCESS_TOKEN_MAX];
    if (make_refresh(a, family, now, refresh) != DE_OK ||
        make_access(a, account, tenant, family, now, access, sizeof access) != DE_OK ||
        de_backend_db_commit(a->db) != DE_OK)
        goto db_error;
    respond_tokens(a, resp, account, false, access, refresh, NULL);
    memset(refresh, 0, sizeof refresh);
    return;
db_error:
    fail_db(a, resp, true);
}

static void h_logout(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "authentication is required");
        return;
    }
    const arg args[] = {AI(now_s(a)), AI(p.family_id)};
    if (q(a->db, "UPDATE auth_family SET revoked_at = ? WHERE id = ? AND revoked_at IS NULL", args,
          2, NULL, 0, NULL) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    de_backend_respond_empty(resp, 204);
}

static void h_session(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "authentication is required");
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("account_id"));
    de_backend_jw_i64(w, p.account_id);
    de_backend_jw_key(w, DE_STR("tenant"));
    de_backend_jw_string(w, p.tenant);
    de_backend_jw_key(w, DE_STR("expires_at"));
    de_backend_jw_i64(w, p.expires_at);
    de_backend_jw_object_end(w);
}

static void h_cred_list(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "authentication is required");
        return;
    }
    /* Oldest link first; the cursor holds the id of the last credential sent (DBE-R28.AC1). */
    de_backend_page pg;
    if (de_backend_page_read(req, resp, 50, 100, 1, &pg) != DE_OK) {
        de_error_clear();
        return;
    }
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(a->db,
                              "SELECT id, provider, linked_at FROM account_credential"
                              " WHERE account_id = ? AND id > ? ORDER BY id LIMIT ?",
                              &st) != DE_OK ||
        de_backend_stmt_bind_i64(st, 1, p.account_id) != DE_OK ||
        de_backend_stmt_bind_i64(st, 2, pg.has_cursor ? pg.keys[0] : 0) != DE_OK ||
        de_backend_stmt_bind_i64(st, 3, (i64)pg.limit + 1) != DE_OK) {
        de_backend_stmt_finalize(st);
        fail_db(a, resp, false);
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("account_id"));
    de_backend_jw_i64(w, p.account_id);
    de_backend_jw_key(w, DE_STR("credentials"));
    de_backend_jw_array_begin(w);
    bool row = false;
    u32 n = 0;
    bool more = false;
    i64 last = 0;
    while (de_backend_stmt_step(st, &row) == DE_OK && row) {
        if (n == pg.limit) {
            more = true;
            break;
        }
        ++n;
        last = de_backend_stmt_column_i64(st, 0);
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("id"));
        de_backend_jw_i64(w, last);
        de_backend_jw_key(w, DE_STR("provider"));
        de_backend_jw_string(w, de_backend_stmt_column_text(st, 1));
        de_backend_jw_key(w, DE_STR("linked_at"));
        de_backend_jw_i64(w, de_backend_stmt_column_i64(st, 2));
        de_backend_jw_object_end(w);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(w);
    de_backend_page_write_next(w, more, &last, 1);
    de_backend_jw_object_end(w);
}

/* ---------- Account merge (DENG-993, DBE-R42) ---------- */

/* The registered tenants each account of a merge has used, as server-owned ids. */
typedef struct merge_plan {
    const char **moved;     /* only `from` used it: its data moves */
    const char **conflicts; /* both used it: `to` keeps its data, `from` keeps its own */
    const char **other;     /* only `to`, or neither: the merge hook still runs (roles) */
    u32 moved_n, conflict_n, other_n;
} merge_plan;

static de_result plan_merge(de_backend_auth *a, de_backend_request *req, i64 from, i64 to,
                            merge_plan *mp) {
    memset(mp, 0, sizeof *mp);
    const u32 n = a->srv ? de_backend_server_tenant_count(a->srv) : 0;
    if (n == 0)
        return DE_OK;
    const char **ids = (const char **)de_backend_request_alloc(req, 3u * n * sizeof *ids);
    if (!ids)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "plan_merge: out of memory");
    mp->moved = ids;
    mp->conflicts = ids + n;
    mp->other = ids + 2u * n;
    for (u32 i = 0; i < n; ++i) {
        de_backend_tenant_info info;
        if (de_backend_server_tenant_info(a->srv, i, &info) != DE_OK) {
            de_error_clear();
            continue;
        }
        bool from_in = false, to_in = false;
        DE_TRY(de__auth_account_in_tenant(a, from, info.id, &from_in));
        DE_TRY(de__auth_account_in_tenant(a, to, info.id, &to_in));
        if (from_in && to_in)
            mp->conflicts[mp->conflict_n++] = info.id;
        else if (from_in)
            mp->moved[mp->moved_n++] = info.id;
        else if (!to_in)
            mp->other[mp->other_n++] = info.id;
    }
    return DE_OK;
}

static void write_ids(de_backend_jw *w, const char *const *ids, u32 n) {
    de_backend_jw_array_begin(w);
    for (u32 i = 0; i < n; ++i)
        de_backend_jw_cstr(w, ids[i]);
    de_backend_jw_array_end(w);
}

/* 409 credential_in_use with {"merge_possible":true,"conflicts":[...]}. Tenant ids are plain
 * [a-z0-9_-] (server.c), so they go into the JSON as they are. */
static void fail_in_use(de_backend_request *req, de_backend_response *resp, const merge_plan *mp) {
    size_t cap = 48;
    for (u32 i = 0; i < mp->conflict_n; ++i)
        cap += strlen(mp->conflicts[i]) + 3u;
    char *buf = (char *)de_backend_request_alloc(req, cap);
    de_str details = {NULL, 0};
    if (buf) {
        size_t len = (size_t)snprintf(buf, cap, "{\"merge_possible\":true,\"conflicts\":[");
        for (u32 i = 0; i < mp->conflict_n && len < cap; ++i)
            len +=
                (size_t)snprintf(buf + len, cap - len, "%s\"%s\"", i ? "," : "", mp->conflicts[i]);
        if (len < cap)
            len += (size_t)snprintf(buf + len, cap - len, "]}");
        if (len < cap)
            details = (de_str){buf, len};
    }
    de_backend_respond_error(resp, 409, "credential_in_use",
                             "the credential belongs to another account; send \"merge\": true to"
                             " merge that account into this one",
                             details);
}

/* Why `from` may not be merged: NULL when it may, else the error code (status in *status). */
static const char *merge_refusal(de_backend_auth *a, i64 from, i64 to, u16 *status, de_result *r) {
    *r = DE_OK;
    if (a->operator_fn) {
        bool op = false;
        if ((*r = a->operator_fn(from, &op, a->operator_user)) != DE_OK)
            return NULL;
        if (op) {
            *status = 409;
            return "operator_account";
        }
    }
    ban_state dban = {0};
    if ((*r = ban_in_force(a, from, (de_str){NULL, 0}, &dban)) != DE_OK)
        return NULL;
    if (dban.scope) {
        *status = 403;
        return "account_banned";
    }
    if (a->ban_fn && a->srv) {
        const u32 n = de_backend_server_tenant_count(a->srv);
        for (u32 i = 0; i < n; ++i) {
            de_backend_tenant_info info;
            if (de_backend_server_tenant_info(a->srv, i, &info) != DE_OK) {
                de_error_clear();
                continue;
            }
            de__ban b = {0};
            if ((*r = a->ban_fn(from, de_str_from_cstr(info.id), &b, a->ban_user)) != DE_OK)
                return NULL;
            if (b.banned) {
                *status = 403;
                return "account_banned";
            }
        }
    }
    u32 n_from = 0, n_to = 0;
    i64 ids[DE__AUTH_MERGED_MAX];
    if ((*r = de__auth_merged_accounts(a->db, from, ids, DE__AUTH_MERGED_MAX, &n_from)) != DE_OK ||
        (*r = de__auth_merged_accounts(a->db, to, ids, DE__AUTH_MERGED_MAX, &n_to)) != DE_OK)
        return NULL;
    if (n_from + n_to + 1u > DE__AUTH_MERGED_MAX) {
        *status = 409;
        return "merge_limit";
    }
    return NULL;
}

/* Merges `from` into `to` inside the caller's transaction: tenant data and links where only
 * `from` played, every credential, and the record of earlier merges. `from`'s sessions end. */
static de_result do_merge(de_backend_auth *a, i64 from, i64 to, i64 now, const merge_plan *mp) {
    for (u32 i = 0; i < mp->moved_n; ++i) {
        if (a->merge_fn)
            DE_TRY(a->merge_fn(a->db, mp->moved[i], from, to, a->merge_user));
        const arg mv[] = {AI(to), AI(from), AC(mp->moved[i])};
        DE_TRY(q(a->db,
                 "UPDATE account_tenant SET account_id = ?1 WHERE account_id = ?2 AND tenant = ?3",
                 mv, 3, NULL, 0, NULL));
    }
    for (u32 i = 0; a->merge_fn && i < mp->other_n; ++i)
        DE_TRY(a->merge_fn(a->db, mp->other[i], from, to, a->merge_user));
    const arg ft[] = {AI(to), AI(from)};
    DE_TRY(q(a->db, "UPDATE account_credential SET account_id = ?1 WHERE account_id = ?2", ft, 2,
             NULL, 0, NULL));
    DE_TRY(q(a->db, "UPDATE account SET merged_into = ?1 WHERE id = ?2 OR merged_into = ?2", ft, 2,
             NULL, 0, NULL));
    const arg rv[] = {AI(now), AI(from)};
    DE_TRY(q(a->db,
             "UPDATE auth_family SET revoked_at = ?1 WHERE account_id = ?2 AND revoked_at IS NULL",
             rv, 2, NULL, 0, NULL));
    char detail[96];
    (void)snprintf(detail, sizeof detail, "from=%lld to=%lld moved=%u conflicts=%u",
                   (long long)from, (long long)to, mp->moved_n, mp->conflict_n);
    DE_TRY(audit(a, to, "merge", NULL));
    DE_TRY(audit(a, from, "merged_into", NULL));
    DE_TRY(audit_log(a, to, "merge", detail));
    return DE_OK;
}

static void h_cred_link(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "authentication is required");
        return;
    }
    const de_backend_json *body = NULL;
    if (!read_body(req, resp, &body))
        return;
    const u32 provider = provider_from(json_str(body, "provider"));
    if (!provider) {
        fail(resp, 400, "invalid_request", "provider must be apple, steam or device");
        return;
    }
    /* The token's tenant decides which providers and audiences apply. */
    verified v;
    if (!verify_credential(a, req, resp, find_tenant(a, p.tenant), provider, body, &v))
        return;
    const i64 now = now_s(a);
    if (de_backend_db_begin(a->db) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    i64 cols[3];
    bool found = false;
    const arg cred[] = {AC(v.provider), AC(v.subject)};
    if (q(a->db,
          "SELECT account_id, id, linked_at FROM account_credential"
          " WHERE provider = ? AND subject = ?",
          cred, 2, cols, 3, &found) != DE_OK)
        goto db_error;
    merge_plan mp = {0};
    i64 merged = 0;
    if (found && cols[0] != p.account_id) {
        /* The caller's token proves one account and the credential just verified proves the
         * other; "merge": true is the confirmation (DBE-R42). Without it nothing changes. */
        const i64 other = cols[0];
        if (plan_merge(a, req, other, p.account_id, &mp) != DE_OK)
            goto db_error;
        if (!de_backend_json_bool(de_backend_json_get(body, "merge"))) {
            (void)de_backend_db_rollback(a->db);
            fail_in_use(req, resp, &mp);
            return;
        }
        u16 status = 409;
        de_result r = DE_OK;
        const char *refused = merge_refusal(a, other, p.account_id, &status, &r);
        if (r != DE_OK)
            goto db_error;
        if (refused) {
            (void)de_backend_db_rollback(a->db);
            fail(resp, status, refused,
                 status == 403 ? "the other account is banned"
                 : strcmp(refused, "operator_account") == 0
                     ? "the other account is a deployment operator"
                     : "this account has merged too many accounts");
            return;
        }
        if (do_merge(a, other, p.account_id, now, &mp) != DE_OK)
            goto db_error;
        merged = other;
    }
    i64 id = found ? cols[1] : 0, linked_at = found ? cols[2] : now;
    if (!found) {
        const arg link[] = {AI(p.account_id), AC(v.provider), AC(v.subject), AI(now)};
        if (q(a->db,
              "INSERT INTO account_credential(account_id, provider, subject, linked_at)"
              " VALUES(?,?,?,?)",
              link, 4, NULL, 0, NULL) != DE_OK)
            goto db_error;
        id = de_backend_db_last_insert_id(a->db);
        if (audit(a, p.account_id, "link", v.provider) != DE_OK ||
            audit_log(a, p.account_id, "link", v.provider) != DE_OK)
            goto db_error;
    }
    if (de_backend_db_commit(a->db) != DE_OK)
        goto db_error;
    de_backend_jw *w = de_backend_respond_writer(resp, found ? 200 : 201);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("id"));
    de_backend_jw_i64(w, id);
    de_backend_jw_key(w, DE_STR("provider"));
    de_backend_jw_cstr(w, v.provider);
    de_backend_jw_key(w, DE_STR("linked_at"));
    de_backend_jw_i64(w, linked_at);
    if (merged) {
        de_backend_jw_key(w, DE_STR("merged"));
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("account_id"));
        de_backend_jw_i64(w, merged);
        de_backend_jw_key(w, DE_STR("moved"));
        write_ids(w, mp.moved, mp.moved_n);
        de_backend_jw_key(w, DE_STR("conflicts"));
        write_ids(w, mp.conflicts, mp.conflict_n);
        de_backend_jw_object_end(w);
    }
    de_backend_jw_object_end(w);
    return;
db_error:
    fail_db(a, resp, true);
}

static void h_cred_unlink(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_auth *a = user;
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p)) {
        fail(resp, 401, "unauthenticated", "authentication is required");
        return;
    }
    const de_str ids = de_backend_request_param(req, "id");
    i64 id = 0;
    if (!ids.ptr || de_str_to_i64(ids, &id) != DE_OK || id <= 0) {
        de_error_clear();
        fail(resp, 404, "not_found", "no such credential");
        return;
    }
    if (de_backend_db_begin(a->db) != DE_OK) {
        fail_db(a, resp, false);
        return;
    }
    i64 count = 0;
    bool found = false, any = false;
    i64 owner = 0;
    const arg one[] = {AI(id), AI(p.account_id)};
    const arg acc[] = {AI(p.account_id)};
    if (q(a->db, "SELECT account_id FROM account_credential WHERE id = ? AND account_id = ?", one,
          2, &owner, 1, &found) != DE_OK ||
        q(a->db, "SELECT COUNT(*) FROM account_credential WHERE account_id = ?", acc, 1, &count, 1,
          &any) != DE_OK)
        goto db_error;
    if (!found) {
        (void)de_backend_db_rollback(a->db);
        fail(resp, 404, "not_found", "no such credential");
        return;
    }
    if (count <= 1) {
        (void)de_backend_db_rollback(a->db);
        fail(resp, 409, "last_credential", "an account keeps at least one credential");
        return;
    }
    char provider[16] = {0};
    {
        de_backend_stmt *st = NULL;
        bool row = false;
        if (de_backend_db_prepare(a->db, "SELECT provider FROM account_credential WHERE id = ?",
                                  &st) == DE_OK &&
            de_backend_stmt_bind_i64(st, 1, id) == DE_OK &&
            de_backend_stmt_step(st, &row) == DE_OK && row) {
            const de_str pv = de_backend_stmt_column_text(st, 0);
            if (pv.len < sizeof provider)
                memcpy(provider, pv.ptr, pv.len);
        }
        de_backend_stmt_finalize(st);
    }
    if (q(a->db, "DELETE FROM account_credential WHERE id = ?", one, 1, NULL, 0, NULL) != DE_OK ||
        audit(a, p.account_id, "unlink", provider) != DE_OK ||
        audit_log(a, p.account_id, "unlink", provider) != DE_OK ||
        de_backend_db_commit(a->db) != DE_OK)
        goto db_error;
    de_backend_respond_empty(resp, 204);
    return;
db_error:
    fail_db(a, resp, true);
}

/* ---------- Auth hook ---------- */

static bool auth_hook(de_backend_request *req, de_backend_response *resp, de_backend_scope scope,
                      void *user) {
    de_backend_auth *a = user;
    if (scope == DE_BACKEND_SCOPE_ADMIN && !a->operator_fn) {
        fail(resp, 403, "forbidden", "operator roles are not set up");
        return false;
    }
    const de_str h = de_backend_request_header(req, "Authorization");
    if (!h.ptr || h.len < 8 || !(h.ptr[0] == 'B' || h.ptr[0] == 'b') ||
        strncmp(h.ptr + 1, "earer ", 6) != 0) {
        (void)de_backend_response_header(resp, "WWW-Authenticate", "Bearer");
        fail(resp, 401, "unauthenticated", "a Bearer access token is required");
        return false;
    }
    de_str tok = {h.ptr + 7, h.len - 7};
    while (tok.len && tok.ptr[0] == ' ') {
        tok.ptr++;
        tok.len--;
    }
    principal_box *box = (principal_box *)de_backend_request_alloc(req, sizeof *box);
    if (!box) {
        fail(resp, 500, "internal_error", "out of memory");
        return false;
    }
    const char *need_svc = de__backend_request_service(req);
    if (need_svc) {
        /* A service route takes only a service token: a player or operator token is invalid
         * here (DENG-1035). */
        char svc[SERVICE_ID_MAX + 1];
        i64 exp = 0;
        const char *scode =
            check_service(a, de__backend_request_arena(req), tok, svc, box->tenant, &exp);
        if (!scode) {
            const de_str rt = de_backend_request_tenant(req);
            const size_t tl = strlen(box->tenant);
            if (rt.len != tl || memcmp(rt.ptr, box->tenant, tl) != 0)
                scode = "tenant_mismatch";
            else if (strcmp(svc, need_svc) != 0)
                scode = "service_mismatch";
        }
        if (scode && strcmp(scode, "tenant_mismatch") == 0) {
            fail(resp, 403, scode, "the token is for another tenant");
            return false;
        }
        if (scode && strcmp(scode, "service_mismatch") == 0) {
            fail(resp, 403, scode, "the token is for another service");
            return false;
        }
        if (scode) {
            (void)de_backend_response_header(resp, "WWW-Authenticate",
                                             "Bearer error=\"invalid_token\"");
            fail(resp, 401, scode,
                 strcmp(scode, "token_expired") == 0 ? "the service token expired"
                                                      : "the service token is invalid");
            return false;
        }
        box->p = (de_backend_principal){0};
        box->p.tenant = (de_str){box->tenant, strlen(box->tenant)};
        box->p.expires_at = exp;
        de__backend_request_set_auth(req, box);
        return true;
    }
    const char *code =
        check_access(a, de__backend_request_arena(req), tok, &box->p, box->tenant);
    if (!code && scope == DE_BACKEND_SCOPE_TENANT) {
        const de_str rt = de_backend_request_tenant(req);
        if (rt.len != box->p.tenant.len || memcmp(rt.ptr, box->p.tenant.ptr, rt.len) != 0)
            code = "tenant_mismatch";
    }
    if (!code) {
        bool live = false;
        if (family_live(a, box->p.family_id, box->p.account_id, box->p.tenant, &live) != DE_OK) {
            fail_db(a, resp, false);
            return false;
        }
        if (!live)
            code = "token_revoked";
    }
    if (!code && (scope == DE_BACKEND_SCOPE_TENANT || scope == DE_BACKEND_SCOPE_ACCOUNT) &&
        !de__backend_request_allow_banned(req)) {
        /* A tenant ban closes only this tenant; the account works elsewhere (DBE-R9.AC4). A
         * deployment ban closes every tenant and the account routes. Each is checked on every
         * request, so it holds at once (DBE-R45.AC1, AC2); the account's own export and deletion
         * stay open (AC4). */
        ban_state ban;
        if (ban_in_force(a, box->p.account_id,
                         scope == DE_BACKEND_SCOPE_TENANT ? box->p.tenant : (de_str){NULL, 0},
                         &ban) != DE_OK) {
            fail_db(a, resp, false);
            return false;
        }
        if (ban.scope) {
            fail_banned(resp, &ban);
            return false;
        }
    }
    if (code && strcmp(code, "tenant_mismatch") == 0) {
        /* A valid token of another tenant: refused, never 404, never data (DBE-R10.AC2). */
        fail(resp, 403, code, "the token is for another tenant");
        return false;
    }
    if (!code && scope == DE_BACKEND_SCOPE_ADMIN) {
        /* Operators are deployment accounts with their own role; a tenant role is not enough
         * (DBE-R12.AC3). A token of any tenant identifies the account. */
        bool op = false;
        if (a->operator_fn(box->p.account_id, &op, a->operator_user) != DE_OK) {
            fail_db(a, resp, false);
            return false;
        }
        if (!op) {
            fail(resp, 403, "operator_required", "the deployment operator role is required");
            return false;
        }
    }
    if (code) {
        const char *msg = strcmp(code, "token_expired") == 0     ? "the access token expired"
                          : strcmp(code, "token_revoked") == 0   ? "the token was revoked"
                                                                 : "the access token is invalid";
        (void)de_backend_response_header(resp, "WWW-Authenticate", "Bearer error=\"invalid_token\"");
        fail(resp, 401, code, msg);
        return false;
    }
    de__backend_request_set_auth(req, box);
    return true;
}

bool de_backend_auth_principal(const de_backend_request *req, de_backend_principal *out) {
    const principal_box *box = (const principal_box *)de__backend_request_auth(req);
    if (!box)
        return false;
    if (out)
        *out = box->p;
    return true;
}

/* ---------- Lifetime ---------- */

static void free_tenant(de_backend_auth *a, auth_tenant *t) {
    for (u32 i = 0; i < t->aud_count; ++i)
        free_cstr(a, t->aud[i]);
    if (t->aud)
        DE_FREE(a->alloc, t->aud, sizeof(char *) * t->aud_count);
    free_cstr(a, t->steam_identity);
    memset(t, 0, sizeof *t);
}

void de_backend_auth_destroy(de_backend_auth *a) {
    if (!a)
        return;
    /* Requests parked on a fetch are answered 503 first, then the workers are joined: this waits
     * for any fetch function call in progress to return (DENG-1005). */
    if (a->srv)
        de__backend_server_cancel_waits(a->srv, a, "provider_unavailable",
                                        "the server is shutting down");
    jobs_shutdown(a);
    de_cond_destroy(&a->wake);
    de_mutex_destroy(&a->lock);
    if (a->srv)
        (void)de_backend_server_set_auth(a->srv, NULL, NULL);
    for (u32 i = 0; i < a->tenant_count; ++i)
        free_tenant(a, &a->tenants[i]);
    if (a->tenants)
        DE_FREE(a->alloc, a->tenants, sizeof(auth_tenant) * a->tenant_cap);
    free_cstr(a, a->jwks_url);
    free_cstr(a, a->steam_key);
    free_cstr(a, a->steam_base);
    const de_allocator *alloc = a->alloc;
    crypto_wipe(a, sizeof *a);
    DE_FREE(alloc, a, sizeof *a);
}

static de_result load_deployment_id(de_backend_auth *a) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(a->db, "SELECT value FROM auth_meta WHERE key = 'deployment_id'",
                                 &st));
    bool row = false;
    de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        const de_str v = de_backend_stmt_column_text(st, 0);
        if (v.len != 32) {
            r = DE_FAIL(DE_ERR_INTERNAL, "auth: bad stored deployment id");
        } else {
            memcpy(a->deployment, v.ptr, 32);
            a->deployment[32] = 0;
        }
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK || row)
        return r;
    u8 raw[16];
    DE_TRY(de__backend_random(raw, sizeof raw));
    static const char hex[] = "0123456789abcdef";
    for (u32 i = 0; i < 16; ++i) {
        a->deployment[2 * i] = hex[raw[i] >> 4];
        a->deployment[2 * i + 1] = hex[raw[i] & 15];
    }
    a->deployment[32] = 0;
    const arg args[] = {AC(a->deployment)};
    return q(a->db, "INSERT INTO auth_meta(key, value) VALUES('deployment_id', ?)", args, 1, NULL,
             0, NULL);
}

de_result de_backend_auth_create(de_backend_server *srv, const de_backend_auth_desc *desc,
                                 de_backend_auth **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_create: NULL out");
    *out = NULL;
    if (!srv || !desc || desc->key_count == 0 || desc->key_count > KEYS_MAX || !desc->keys)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_auth_create: a server and 1 to 8 signing keys are required");
    for (u32 i = 0; i < desc->key_count; ++i) {
        const de_backend_signing_key *k = &desc->keys[i];
        if (!k->kid || !valid_kid(k->kid) || !k->secret || k->secret_len < 32 ||
            k->secret_len > 64)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_backend_auth_create: signing key %u needs a kid and a 32 to 64 "
                           "byte secret",
                           (unsigned)i);
    }
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_auth *a = DE_NEW(alloc, de_backend_auth, tag);
    if (!a)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_auth_create: no memory");
    memset(a, 0, sizeof *a);
    de_mutex_init(&a->lock);
    de_cond_init(&a->wake);
    a->alloc = alloc;
    a->tag = tag;
    a->db = de_backend_server_db(srv);
    for (u32 i = 0; i < desc->key_count; ++i) {
        snprintf(a->keys[i].kid, sizeof a->keys[i].kid, "%s", desc->keys[i].kid);
        memcpy(a->keys[i].secret, desc->keys[i].secret, desc->keys[i].secret_len);
        a->keys[i].len = desc->keys[i].secret_len;
    }
    a->key_count = desc->key_count;
    a->access_ttl = desc->access_ttl_s ? desc->access_ttl_s : 900u;
    a->refresh_ttl = desc->refresh_ttl_s ? desc->refresh_ttl_s : 2592000u;
    a->clock = desc->clock;
    a->clock_user = desc->clock_user;
    a->fetch = desc->fetch;
    a->fetch_user = desc->fetch_user;
    a->apple_ttl = desc->apple_keys_ttl_s ? desc->apple_keys_ttl_s : 86400u;
    a->jwks_url = dup_cstr(a, desc->apple_jwks_url ? desc->apple_jwks_url
                                                   : "https://appleid.apple.com/auth/keys");
    a->steam_base = dup_cstr(a, desc->steam_api_base ? desc->steam_api_base
                                                     : "https://partner.steam-api.com");
    a->steam_key = desc->steam_web_api_key ? dup_cstr(a, desc->steam_web_api_key) : NULL;
    a->allow_dev = desc->allow_dev_provider;
    a->fetch_timeout_ns =
        (u64)(desc->fetch_timeout_ms ? desc->fetch_timeout_ms : FETCH_TIMEOUT_MS) * 1000000u;
    de_result r = DE_OK;
    if (!a->jwks_url || !a->steam_base || (desc->steam_web_api_key && !a->steam_key))
        r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_auth_create: no memory");
    if (r == DE_OK)
        r = de_backend_db_migrate(a->db, "auth", k_auth_migrations,
                                  (u32)(sizeof k_auth_migrations / sizeof k_auth_migrations[0]));
    if (r == DE_OK)
        r = load_deployment_id(a);
    if (r == DE_OK) {
        r = de_backend_server_set_auth(srv, auth_hook, a);
        if (r == DE_OK)
            a->srv = srv;
    }
    const struct {
        de_backend_method m;
        de_backend_scope s;
        const char *pattern;
        de_backend_handler_fn fn;
        bool open;
        de_backend_route_class cls; /* rate-limit class (DBE-R35) */
    } routes[] = {
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/apple/nonce", h_apple_nonce, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/apple", h_apple, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/steam", h_steam, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/device/challenge", h_device_challenge,
         true, DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/device", h_device, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/dev", h_dev, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/refresh", h_refresh, true,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "auth/logout", h_logout, false,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "auth/session", h_session, false,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_ADMIN, "service-tokens", h_service_mint, false,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_GET, DE_BACKEND_SCOPE_ACCOUNT, "credentials", h_cred_list, false,
         DE_BACKEND_CLASS_API},
        {DE_BACKEND_POST, DE_BACKEND_SCOPE_ACCOUNT, "credentials", h_cred_link, false,
         DE_BACKEND_CLASS_AUTH},
        {DE_BACKEND_DELETE, DE_BACKEND_SCOPE_ACCOUNT, "credentials/{id}", h_cred_unlink, false,
         DE_BACKEND_CLASS_AUTH},
    };
    for (u32 i = 0; r == DE_OK && i < sizeof routes / sizeof routes[0]; ++i) {
        if (routes[i].fn == h_dev && !a->allow_dev)
            continue; /* the dev provider route exists only in dev mode (DBE-R26) */
        de_backend_route_desc rd = {0};
        rd.method = routes[i].m;
        rd.scope = routes[i].s;
        rd.pattern = routes[i].pattern;
        rd.handler = routes[i].fn;
        rd.user = a;
        rd.skip_auth = routes[i].open;
        rd.max_body_bytes = 32768;
        rd.route_class = routes[i].cls;
        rd.allow_banned = routes[i].fn == h_logout; /* a banned account may end its session */
        r = de_backend_server_add_route(srv, &rd);
    }
    if (r != DE_OK) {
        de_backend_auth_destroy(a);
        return r;
    }
    *out = a;
    return DE_OK;
}

de_result de_backend_auth_set_tenant(de_backend_auth *a, const de_backend_auth_tenant_desc *d) {
    if (!a || !d || !d->tenant || strlen(d->tenant) == 0 || strlen(d->tenant) > TENANT_ID_MAX ||
        (d->apple_audience_count && !d->apple_audiences) || d->apple_audience_count > 16 ||
        (d->providers & ~(u32)(DE_BACKEND_AUTH_APPLE | DE_BACKEND_AUTH_STEAM |
                               DE_BACKEND_AUTH_DEVICE | DE_BACKEND_AUTH_DEV)) != 0 ||
        ((d->providers & DE_BACKEND_AUTH_DEV) && !a->allow_dev))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_set_tenant: bad config");
    auth_tenant t;
    memset(&t, 0, sizeof t);
    snprintf(t.id, sizeof t.id, "%s", d->tenant);
    t.providers = d->providers;
    t.steam_app_id = d->steam_app_id;
    bool ok = true;
    if (d->apple_audience_count) {
        t.aud = (char **)DE_ALLOC(a->alloc, sizeof(char *) * d->apple_audience_count,
                                  DE_ALIGNOF(char *), a->tag);
        ok = t.aud != NULL;
        for (u32 i = 0; ok && i < d->apple_audience_count; ++i) {
            t.aud[i] = dup_cstr(a, d->apple_audiences[i] ? d->apple_audiences[i] : "");
            ok = t.aud[i] != NULL;
            t.aud_count = i + 1;
        }
    }
    if (ok && d->steam_identity) {
        t.steam_identity = dup_cstr(a, d->steam_identity);
        ok = t.steam_identity != NULL;
    }
    if (!ok) {
        free_tenant(a, &t);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_auth_set_tenant: no memory");
    }
    for (u32 i = 0; i < a->tenant_count; ++i) {
        if (strcmp(a->tenants[i].id, t.id) == 0) {
            free_tenant(a, &a->tenants[i]);
            a->tenants[i] = t;
            return DE_OK;
        }
    }
    if (a->tenant_count == a->tenant_cap) {
        const u32 nc = a->tenant_cap ? a->tenant_cap * 2 : 4;
        auth_tenant *nt = (auth_tenant *)DE_REALLOC(a->alloc, a->tenants,
                                                    sizeof(auth_tenant) * a->tenant_cap,
                                                    sizeof(auth_tenant) * nc, 16, a->tag);
        if (!nt) {
            free_tenant(a, &t);
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_auth_set_tenant: no memory");
        }
        a->tenants = nt;
        a->tenant_cap = nc;
    }
    a->tenants[a->tenant_count++] = t;
    return DE_OK;
}

de_result de_backend_auth_set_apple_keys(de_backend_auth *a, de_str jwks_json) {
    if (!a || !jwks_json.ptr)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_set_apple_keys: NULL argument");
    de__barena ar;
    de__barena_init(&ar, a->alloc, (size_t)8 * 1024 * 1024, a->tag);
    de__apple_key *tmp = (de__apple_key *)de__barena_push(&ar, sizeof a->apple, 16);
    u32 count = 0;
    de_result r = tmp ? de__auth_parse_jwks(&ar, jwks_json, tmp, DE__APPLE_KEYS_MAX, &count)
                      : DE_ERR_OUT_OF_MEMORY;
    if (r == DE_OK && count == 0)
        r = DE_ERR_PARSE;
    if (r == DE_OK) {
        memcpy(a->apple, tmp, sizeof(de__apple_key) * count);
        a->apple_count = count;
        a->apple_fetched_at = now_s(a);
    }
    de__barena_reset(&ar);
    if (r != DE_OK)
        return DE_FAIL(r, "de_backend_auth_set_apple_keys: no usable RS256 key in the JWKS");
    return DE_OK;
}

const char *de_backend_auth_deployment_id(const de_backend_auth *a) {
    return a ? a->deployment : "";
}

/* ---------- Tenancy hooks (DENG-949, DBE-R10, DBE-R11, DBE-R12) ---------- */

de_result de_backend_auth_remove_tenant(de_backend_auth *a, const char *tenant) {
    if (!a || !tenant)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_remove_tenant: NULL argument");
    auth_tenant *t = (auth_tenant *)find_tenant(a, de_str_from_cstr(tenant));
    if (!t)
        return DE_OK;
    const u32 i = (u32)(t - a->tenants);
    free_tenant(a, t);
    if (i + 1 < a->tenant_count)
        memmove(&a->tenants[i], &a->tenants[i + 1], sizeof(auth_tenant) * (a->tenant_count - i - 1));
    a->tenant_count--;
    return DE_OK;
}

void de__auth_set_operator_check(de_backend_auth *a, de__auth_operator_fn fn, void *user) {
    if (!a)
        return;
    a->operator_fn = fn;
    a->operator_user = fn ? user : NULL;
}

void de__auth_set_ban_check(de_backend_auth *a, de__auth_ban_fn fn, void *user) {
    if (!a)
        return;
    a->ban_fn = fn;
    a->ban_user = fn ? user : NULL;
}

void de__auth_set_deployment_ban_check(de_backend_auth *a, de__auth_deployment_ban_fn fn,
                                       void *user) {
    if (!a)
        return;
    a->dban_fn = fn;
    a->dban_user = fn ? user : NULL;
}

void de__auth_set_join_hook(de_backend_auth *a, de__auth_join_fn fn, void *user) {
    if (!a)
        return;
    a->join_fn = fn;
    a->join_user = fn ? user : NULL;
}

void de__auth_set_merge_hook(de_backend_auth *a, de__auth_merge_fn fn, void *user) {
    if (!a)
        return;
    a->merge_fn = fn;
    a->merge_user = fn ? user : NULL;
}

de_result de__auth_merged_accounts(de_backend_db *db, i64 account, i64 *out, u32 cap, u32 *count) {
    *count = 0;
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db,
                                 "SELECT id FROM account WHERE merged_into = ?1"
                                 " AND deleted_at IS NULL ORDER BY id",
                                 &st));
    de_result r = de_backend_stmt_bind_i64(st, 1, account);
    for (bool row = r == DE_OK; r == DE_OK && row;) {
        r = de_backend_stmt_step(st, &row);
        if (r == DE_OK && row && *count < cap)
            out[(*count)++] = de_backend_stmt_column_i64(st, 0);
    }
    de_backend_stmt_finalize(st);
    return r;
}

de_result de__auth_account_in_tenant(de_backend_auth *a, i64 account, const char *tenant,
                                     bool *found) {
    const arg args[] = {AI(account), AC(tenant)};
    return q(a->db, "SELECT 1 FROM account_tenant WHERE account_id = ?1 AND tenant = ?2", args, 2,
             NULL, 0, found);
}

de_result de__auth_tenant_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                                 void *user) {
    (void)user;
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db,
                                 "SELECT account_id, first_seen FROM account_tenant"
                                 " WHERE tenant = ?1 ORDER BY account_id",
                                 &st));
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(tenant));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("accounts"));
    de_backend_jw_array_begin(jw);
    bool row = r == DE_OK;
    while (r == DE_OK && row) {
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("first_seen"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 1));
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

/* Keeps the highest family id so it is not handed out again (see sign_in). */
static de_result raise_family_floor(de_backend_db *db) {
    return q(db,
             "INSERT INTO auth_meta(key, value) SELECT 'family_floor', CAST(max(id) AS TEXT)"
             " FROM auth_family WHERE true HAVING max(id) IS NOT NULL"
             " ON CONFLICT(key) DO UPDATE SET value = CAST(max(CAST(value AS INTEGER),"
             " CAST(excluded.value AS INTEGER)) AS TEXT)",
             NULL, 0, NULL, 0, NULL);
}

de_result de__auth_tenant_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const arg args[] = {AC(tenant)};
    /* Sessions first (they reference families), then the tenant link. Accounts and credentials
     * are deployment-wide (DBE-R40) and stay: the account still signs in elsewhere. */
    DE_TRY(q(db,
             "DELETE FROM auth_refresh WHERE family_id IN"
             " (SELECT id FROM auth_family WHERE tenant = ?1)",
             args, 1, NULL, 0, NULL));
    DE_TRY(raise_family_floor(db));
    DE_TRY(q(db, "DELETE FROM auth_family WHERE tenant = ?1", args, 1, NULL, 0, NULL));
    DE_TRY(q(db, "DELETE FROM auth_apple_nonce WHERE tenant = ?1", args, 1, NULL, 0, NULL));
    DE_TRY(q(db, "DELETE FROM auth_challenge WHERE tenant = ?1", args, 1, NULL, 0, NULL));
    return q(db, "DELETE FROM account_tenant WHERE tenant = ?1", args, 1, NULL, 0, NULL);
}

/* ---------- One player's data (DBE-R43, DBE-R44) ---------- */

/* Writes the rows of `sql` as an array of objects; `types` holds i or t per column. */
static de_result dump_rows(de_backend_db *db, const char *sql, const arg *args, u32 n,
                           const char *const *cols, const char *types, de_backend_jw *jw) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, sql, &st));
    de_result r = bind_args(st, args, n);
    de_backend_jw_array_begin(jw);
    bool row = r == DE_OK;
    while (r == DE_OK && row) {
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        for (u32 c = 0; types[c]; ++c) {
            de_backend_jw_key(jw, de_str_from_cstr(cols[c]));
            if (de_backend_stmt_column_is_null(st, c))
                de_backend_jw_null(jw);
            else if (types[c] == 'i')
                de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, c));
            else
                de_backend_jw_string(jw, de_backend_stmt_column_text(st, c));
        }
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

de_result de__auth_account_tenant_export(de_backend_db *db, const char *tenant, i64 account,
                                         de_backend_jw *jw, void *user) {
    (void)user;
    const arg args[] = {AI(account), AC(tenant)};
    i64 first_seen = 0;
    bool found = false;
    DE_TRY(q(db, "SELECT first_seen FROM account_tenant WHERE account_id = ?1 AND tenant = ?2",
             args, 2, &first_seen, 1, &found));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("first_seen"));
    if (found)
        de_backend_jw_i64(jw, first_seen);
    else
        de_backend_jw_null(jw);
    /* Sessions by id and dates only: refresh token hashes are secrets (DBE-R44.AC1). */
    de_backend_jw_key(jw, DE_STR("sessions"));
    static const char *const cols[] = {"id", "created_at", "revoked_at"};
    DE_TRY(dump_rows(db,
                     "SELECT id, created_at, revoked_at FROM auth_family WHERE account_id = ?1"
                     " AND tenant = ?2 ORDER BY id",
                     args, 2, cols, "iii", jw));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

/* Signs the account out of one tenant and drops its link there: its refresh tokens and sessions
 * go at once, so its tokens there are refused on the next request. The next sign-in starts
 * fresh (DBE-R43.AC3). */
de_result de__auth_account_tenant_purge(de_backend_db *db, const char *tenant, i64 account,
                                        bool whole, void *user) {
    (void)whole;
    (void)user;
    const arg args[] = {AI(account), AC(tenant)};
    DE_TRY(q(db,
             "DELETE FROM auth_refresh WHERE family_id IN (SELECT id FROM auth_family"
             " WHERE account_id = ?1 AND tenant = ?2)",
             args, 2, NULL, 0, NULL));
    DE_TRY(raise_family_floor(db));
    DE_TRY(q(db, "DELETE FROM auth_family WHERE account_id = ?1 AND tenant = ?2", args, 2, NULL,
             0, NULL));
    return q(db, "DELETE FROM account_tenant WHERE account_id = ?1 AND tenant = ?2", args, 2,
             NULL, 0, NULL);
}

de_result de__auth_account_export(de_backend_db *db, i64 account, de_backend_jw *jw) {
    const arg args[] = {AI(account)};
    i64 created = 0;
    bool found = false;
    DE_TRY(q(db, "SELECT created_at FROM account WHERE id = ?1", args, 1, &created, 1, &found));
    de_backend_jw_key(jw, DE_STR("account"));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_i64(jw, account);
    de_backend_jw_key(jw, DE_STR("created_at"));
    de_backend_jw_i64(jw, found ? created : 0);
    de_backend_jw_object_end(jw);
    /* Provider and link date only: the subject is the provider's id for the player and stays
     * out, like every secret (DBE-R44). */
    de_backend_jw_key(jw, DE_STR("credentials"));
    static const char *const cols[] = {"provider", "linked_at"};
    return dump_rows(db,
                     "SELECT provider, linked_at FROM account_credential WHERE account_id = ?1"
                     " ORDER BY id",
                     args, 1, cols, "ti", jw);
}

/* Deletes the account deployment-wide: every token is refused on its next use, every credential
 * is unlinked (so it signs in as a new, empty account), and the account row keeps only its id
 * and dates, marked deleted (DBE-R44.AC2, AC3). Runs inside the caller's transaction. */
de_result de__auth_account_delete(de_backend_db *db, i64 account, i64 now) {
    const arg args[] = {AI(account)};
    DE_TRY(q(db,
             "DELETE FROM auth_refresh WHERE family_id IN (SELECT id FROM auth_family"
             " WHERE account_id = ?1)",
             args, 1, NULL, 0, NULL));
    DE_TRY(raise_family_floor(db));
    DE_TRY(q(db, "DELETE FROM auth_family WHERE account_id = ?1", args, 1, NULL, 0, NULL));
    DE_TRY(q(db, "DELETE FROM account_credential WHERE account_id = ?1", args, 1, NULL, 0, NULL));
    DE_TRY(q(db, "DELETE FROM account_tenant WHERE account_id = ?1", args, 1, NULL, 0, NULL));
    const arg del[] = {AI(now), AI(account)};
    DE_TRY(q(db, "UPDATE account SET deleted_at = ?1 WHERE id = ?2 AND deleted_at IS NULL", del, 2,
             NULL, 0, NULL));
    const arg ev[] = {AI(now), AI(account), AC("account_deleted")};
    return q(db, "INSERT INTO auth_audit(at, account_id, event) VALUES(?1,?2,?3)", ev, 3, NULL, 0,
             NULL);
}
