/* de_backend secrets, privacy, data export and deletion over a loopback socket (DENG-956, Disegno
 * DBE-R31, DBE-R43, DBE-R44). Sign-ins use the device provider; the clock is fixed.
 *
 * DBE-R31.AC1 logs_hold_no_secrets             DBE-R31.AC2 secret_file_*
 * DBE-R43.AC1 tenant_export_holds_only_own_records
 * DBE-R43.AC2..AC4 tenant_delete_*             DBE-R44.AC1 account_export_*
 * DBE-R44.AC2, AC3 account_delete_*
 * DBE-R30.AC1 json_deeper_than_32_is_refused
 * DBE-R40.AC2 second_tenant_uses_the_same_account
 * DBE-R42.AC2 merge_needs_confirmation_*        DBE-R42.AC3 merge_moves_data_*
 * DBE-R42.AC4 merge_moves_data_* (audit rows), merge_is_refused_*
 * also: an operator cannot delete itself, the "deleted_user_content" content rule. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* mode_t under -std=c11 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#include <dengine/de_reflect.h>

#define T0 1700000100

static i64 g_now;

static i64 fake_clock(void *user) {
    (void)user;
    return g_now;
}

static de_result no_fetch(const char *url, char *body, size_t cap, size_t *len, u16 *status,
                          void *user) {
    (void)url, (void)body, (void)cap, (void)len, (void)status, (void)user;
    return DE_FAIL(DE_ERR_NETWORK, "no network in this test");
}

static const u8 k_secret[32] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3,
                                2, 3, 8, 4, 6, 2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5};

/* ---------- captured logs (DBE-R31.AC1) ---------- */

typedef struct log_capture {
    char text[1 << 18];
    size_t len;
} log_capture;

static void cap_append(log_capture *c, const char *s, size_t n) {
    if (c->len + n + 2 > sizeof c->text)
        n = sizeof c->text - c->len - 2;
    memcpy(c->text + c->len, s, n);
    c->len += n;
    c->text[c->len++] = '\n';
    c->text[c->len] = '\0';
}

static void log_sink(const de_log_record *rec, void *user) {
    cap_append(user, rec->message.ptr, rec->message.len);
}

static void line_sink(const de_backend_log_line *line, void *user) {
    char buf[512];
    const int n = snprintf(buf, sizeof buf, "%s %.*s %.*s %.*s %s %u %s", line->request_id,
                           (int)line->method.len, line->method.ptr ? line->method.ptr : "",
                           (int)line->path.len, line->path.ptr ? line->path.ptr : "",
                           (int)line->tenant.len, line->tenant.ptr ? line->tenant.ptr : "",
                           line->route, (unsigned)line->status,
                           line->error_code ? line->error_code : "");
    cap_append(user, buf, n > 0 ? (size_t)n : 0);
}

/* ---------- environment ---------- */

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    de_backend_profiles *pf;
    de_backend_saves *sv;
    de_type_registry *reg;
    bt_resp r;
    device dev[2];
    char tok[2][512];
    char refresh[2][256];
    i64 acc[2];
} env;

typedef struct PlayerCard {
    char motto[24];
    i32 level;
} PlayerCard;

static const de_field_info k_card[] = {
    DE_FIELD(PlayerCard, motto, DE_FK_STRING, DE_FIELD_SERIALIZE),
    DE_FIELD(PlayerCard, level, DE_FK_I32, DE_FIELD_SERIALIZE),
};

static void device_make(device *d, u8 seed_byte) {
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
}

static int sign_in(env *e, const char *tenant, const device *d, char access[512],
                   char refresh[256], i64 *account) {
    char path[96], ch[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    if (e->r.status != 200)
        return e->r.status;
    at_str(e->r.body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, d->sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96], body[512];
    de__b64url_encode(d->pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(body, sizeof body, "{\"public_key\":\"%s\",\"challenge\":\"%s\",\"signature\":\"%s\"}",
             pk64, ch, sig64);
    snprintf(path, sizeof path, "/v1/%s/auth/device", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    if (access)
        at_str(e->r.body, "access_token", access, 512);
    if (refresh)
        at_str(e->r.body, "refresh_token", refresh, 256);
    if (account)
        *account = at_int(e->r.body, "account_id");
    return e->r.status;
}

static de_result apply_config(env *e, const char *id, const char *extra) {
    char cfg[1024];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
             "\"saves\":{\"max_bytes\":16,\"max_slots\":2}%s}",
             id, extra ? extra : "");
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, jw);
    de_str text = {NULL, 0};
    if (r != DE_OK && de_backend_jw_text(jw, &text) == DE_OK)
        fprintf(stderr, "config %s refused: %.*s\n", id, (int)text.len, text.ptr);
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static const char k_alpha_cfg[] = ",\"profiles\":{\"display_name_max\":12}";

static void env_open_ex(env *e, const char *alpha_extra, de_backend_log_fn log, void *log_user) {
    memset(e, 0, sizeof *e);
    g_now = T0;
    de_backend_server_desc d = {0};
    d.log = log;
    d.log_user = log_user;
    ASSERT_EQ(de_backend_server_create(&d, &e->srv), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c)
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            rd.defaults.rules[c][s].per_minute = 100000;
            rd.defaults.rules[c][s].burst = 100000;
        }
    ASSERT_EQ(de_backend_ratelimit_create(e->srv, &rd, &e->rl), DE_OK);
    const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    ad.clock = fake_clock;
    ad.fetch = no_fetch;
    ASSERT_EQ(de_backend_auth_create(e->srv, &ad, &e->auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = e->auth;
    td.ratelimit = e->rl;
    td.clock = fake_clock;
    ASSERT_EQ(de_backend_tenancy_create(e->srv, &td, &e->tc), DE_OK);
    de_backend_content_desc cd = {0};
    cd.auth = e->auth;
    cd.tenancy = e->tc;
    cd.clock = fake_clock;
    ASSERT_EQ(de_backend_content_create(e->srv, &cd, &e->ct), DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "pv.level";
    ASSERT_EQ(de_backend_content_register_type(e->ct, &level), DE_OK);
    de_backend_profiles_desc pd = {0};
    pd.auth = e->auth;
    pd.tenancy = e->tc;
    pd.content = e->ct;
    pd.clock = fake_clock;
    ASSERT_EQ(de_backend_profiles_create(e->srv, &pd, &e->pf), DE_OK);
    ASSERT_EQ(de_type_registry_create(NULL, &e->reg), DE_OK);
    de_type_desc td2 = DE_TYPE_DESC(PlayerCard, 1, k_card);
    ASSERT_TRUE(de_type_register(e->reg, &td2).id != 0);
    de_backend_profile_schema_desc sd = {0};
    sd.tenant = "alpha";
    sd.registry = e->reg;
    sd.schema_type = "PlayerCard";
    sd.public_fields = "motto,level";
    ASSERT_EQ(de_backend_profiles_register(e->pf, &sd), DE_OK);
    de_backend_saves_desc svd = {0};
    svd.tenancy = e->tc;
    svd.clock = fake_clock;
    ASSERT_EQ(de_backend_saves_create(e->srv, &svd, &e->sv), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    char alpha[512];
    snprintf(alpha, sizeof alpha, "%s%s", k_alpha_cfg, alpha_extra ? alpha_extra : "");
    ASSERT_EQ(apply_config(e, "alpha", alpha), DE_OK);
    ASSERT_EQ(apply_config(e, "beta", NULL), DE_OK);
    for (u32 i = 0; i < 2; ++i) {
        device_make(&e->dev[i], (u8)(90 + i));
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], e->refresh[i], &e->acc[i]), 200);
    }
}

static void env_open(env *e) {
    env_open_ex(e, NULL, NULL, NULL);
}

static void env_close(env *e) {
    de_backend_saves_destroy(e->sv);
    de_backend_profiles_destroy(e->pf);
    de_backend_content_destroy(e->ct);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
    de_type_registry_destroy(e->reg);
}

static int treq(env *e, const char *tenant, const char *token, const char *method,
                const char *path, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/%s/%s", tenant, path);
    ASSERT_TRUE(at_request(e->srv, method, full, token, json, &e->r));
    return e->r.status;
}

static int req(env *e, int who, const char *method, const char *path, const char *json) {
    return treq(e, "alpha", e->tok[who], method, path, json);
}

/* `who` writes a profile motto, a save and an item called `title` (published as `state`). */
static i64 make_data(env *e, const char *tenant, const char *token, const char *title,
                     const char *state) {
    char body[160], path[64];
    if (strcmp(tenant, "alpha") == 0) {
        snprintf(body, sizeof body, "{\"fields\":{\"motto\":\"%s\"}}", title);
        ASSERT_EQ(treq(e, tenant, token, "PATCH", "me/profile", body), 200);
    }
    snprintf(body, sizeof body,
             "{\"schema\":\"%s.save\",\"base_version\":0,\"data\":\"YWFh\"}", title);
    ASSERT_EQ(treq(e, tenant, token, "PUT", "saves/main", body), 200);
    snprintf(body, sizeof body, "{\"type\":\"pv.level\",\"title\":\"%s\"}", title);
    ASSERT_EQ(treq(e, tenant, token, "POST", "items", body), 201);
    const i64 id = at_int(e->r.body, "id");
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    ASSERT_EQ(treq(e, tenant, token, "POST", path, "{\"data\":\"YWFh\",\"changelog\":\"v1\"}"),
              201);
    if (state) {
        snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
        snprintf(body, sizeof body, "{\"state\":\"%s\"}", state);
        ASSERT_EQ(treq(e, tenant, token, "POST", path, body), 200);
    }
    return id;
}

static i64 count_rows(env *e, const char *sql, i64 a, const char *b) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv), sql, &st), DE_OK);
    if (a)
        ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, a), DE_OK);
    if (b)
        ASSERT_EQ(de_backend_stmt_bind_text(st, 2, de_str_from_cstr(b)), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = row ? de_backend_stmt_column_i64(st, 0) : -1;
    de_backend_stmt_finalize(st);
    return n;
}

static const char *code_of(const bt_resp *r, char *buf) {
    return at_str(r->body, "code", buf, 64);
}

/* ---------- DBE-R43: one tenant ---------- */

TEST(backend_privacy, tenant_export_holds_only_own_records) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, NULL, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    make_data(&e, "alpha", e.tok[1], "okapi", "public");
    make_data(&e, "beta", beta_tok, "lemur", NULL);
    ASSERT_EQ(req(&e, 0, "GET", "me/export", NULL), 200);
    const char *b = e.r.body;
    EXPECT_TRUE(strstr(b, "\"tenant\":\"alpha\"") != NULL);
    EXPECT_EQ(at_int(b, "account_id"), e.acc[0]);
    EXPECT_TRUE(strstr(b, "zebra") != NULL);
    EXPECT_TRUE(strstr(b, "\"profiles\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"saves\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"content\"") != NULL);
    EXPECT_TRUE(strstr(b, "okapi") == NULL); /* another player's records */
    EXPECT_TRUE(strstr(b, "lemur") == NULL); /* another tenant's records */
    EXPECT_TRUE(strstr(b, e.tok[0]) == NULL);
    EXPECT_TRUE(strstr(b, e.refresh[0]) == NULL);
    EXPECT_EQ(count_rows(&e,
                         "SELECT count(*) FROM tenancy_audit WHERE actor = ?1 AND tenant = ?2 "
                         "AND event = 'account_export'",
                         e.acc[0], "alpha"),
              1);
    EXPECT_EQ(treq(&e, "alpha", NULL, "GET", "me/export", NULL), 401);
    env_close(&e);
}

TEST(backend_privacy, tenant_delete_removes_only_this_tenant) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, NULL, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    make_data(&e, "alpha", e.tok[1], "okapi", "public");
    make_data(&e, "beta", beta_tok, "lemur", NULL);
    ASSERT_EQ(req(&e, 0, "DELETE", "me", NULL), 204);
    /* AC2: tenant A answers nothing for the old session; tenant B and other players are intact. */
    EXPECT_EQ(req(&e, 0, "GET", "me/profile", NULL), 401);
    EXPECT_EQ(treq(&e, "beta", beta_tok, "GET", "saves/main", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "lemur") != NULL);
    EXPECT_EQ(req(&e, 1, "GET", "saves/main", NULL), 200);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1", e.acc[0],
                         NULL),
              1); /* the beta item */
    /* AC3: signing in again gives a fresh profile with no data. */
    char again[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &e.dev[0], again, NULL, &acc), 200);
    EXPECT_EQ(acc, e.acc[0]);
    EXPECT_EQ(treq(&e, "alpha", again, "GET", "me/profile", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "zebra") == NULL);
    EXPECT_EQ(treq(&e, "alpha", again, "GET", "saves/main", NULL), 404);
    EXPECT_EQ(treq(&e, "alpha", again, "GET", "me/export", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "zebra") == NULL);
    /* AC4: the request and the completion are audited. */
    EXPECT_EQ(count_rows(&e,
                         "SELECT count(*) FROM tenancy_audit WHERE actor = ?1 AND tenant = ?2 "
                         "AND event IN ('account_delete_requested', 'account_deleted')",
                         e.acc[0], "alpha"),
              2);
    env_close(&e);
}

TEST(backend_privacy, tenant_delete_content_rule) {
    /* "remove" (the default) deletes shared items; "keep" leaves them with no owner. */
    for (int keep = 0; keep < 2; ++keep) {
        env e;
        env_open_ex(&e, keep ? ",\"content\":{\"deleted_user_content\":\"keep\"}" : NULL, NULL,
                    NULL);
        const i64 pub = make_data(&e, "alpha", e.tok[0], "zebra", "public");
        char body[96];
        snprintf(body, sizeof body, "{\"type\":\"pv.level\",\"title\":\"hidden\"}");
        ASSERT_EQ(req(&e, 0, "POST", "items", body), 201);
        const i64 priv = at_int(e.r.body, "id");
        char path[64];
        snprintf(path, sizeof path, "items/%lld/rating", (long long)pub);
        ASSERT_EQ(req(&e, 1, "PUT", path, "{\"stars\":2,\"review\":\"fine\"}"), 200);
        ASSERT_EQ(req(&e, 0, "DELETE", "me", NULL), 204);
        EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE id = ?1", priv, NULL),
                  0);
        EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE id = ?1", pub, NULL),
                  keep ? 1 : 0);
        EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1", e.acc[0],
                             NULL),
                  0);
        env_close(&e);
    }
    /* An unknown value is a config error. */
    env e;
    env_open(&e);
    EXPECT_NE(apply_config(&e, "beta", ",\"content\":{\"deleted_user_content\":\"hide\"}"), DE_OK);
    env_close(&e);
}

/* ---------- DBE-R44: the whole account ---------- */

TEST(backend_privacy, account_export_covers_every_tenant_without_secrets) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, NULL, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    make_data(&e, "alpha", e.tok[1], "okapi", "public");
    make_data(&e, "beta", beta_tok, "lemur", NULL);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", beta_tok, NULL, &e.r));
    ASSERT_EQ(e.r.status, 200);
    const char *b = e.r.body;
    EXPECT_TRUE(strstr(b, "\"account\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"credentials\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"device\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"alpha\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"beta\"") != NULL);
    EXPECT_TRUE(strstr(b, "zebra") != NULL);
    EXPECT_TRUE(strstr(b, "lemur") != NULL);
    EXPECT_TRUE(strstr(b, "okapi") == NULL);
    EXPECT_TRUE(strstr(b, e.tok[0]) == NULL);
    EXPECT_TRUE(strstr(b, beta_tok) == NULL);
    EXPECT_TRUE(strstr(b, e.refresh[0]) == NULL);
    EXPECT_TRUE(strstr(b, "refresh") == NULL);
    EXPECT_TRUE(strstr(b, "token") == NULL);
    env_close(&e);
}

TEST(backend_privacy, account_delete_revokes_and_starts_fresh) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, NULL, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    make_data(&e, "alpha", e.tok[1], "okapi", "public");
    make_data(&e, "beta", beta_tok, "lemur", NULL);
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account", e.tok[0], NULL, &e.r));
    ASSERT_EQ(e.r.status, 204);
    /* AC2: every token is refused at once, in every tenant, refresh included. */
    EXPECT_EQ(req(&e, 0, "GET", "me/profile", NULL), 401);
    EXPECT_EQ(treq(&e, "beta", beta_tok, "GET", "saves/main", NULL), 401);
    char body[320];
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", e.refresh[0]);
    EXPECT_EQ(treq(&e, "alpha", NULL, "POST", "auth/refresh", body), 401);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    /* AC3: no data remains; the same credential creates a new, empty account. */
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1", e.acc[0],
                         NULL),
              0);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account_credential WHERE account_id = ?1",
                         e.acc[0], NULL),
              0);
    char again[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], again, NULL, &acc), 200);
    EXPECT_TRUE(acc > 0 && acc != e.acc[0]);
    EXPECT_EQ(treq(&e, "beta", again, "GET", "saves/main", NULL), 404);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", again, NULL, &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "zebra") == NULL);
    EXPECT_TRUE(strstr(e.r.body, "lemur") == NULL);
    /* The other player is intact, and both steps are audited. */
    EXPECT_EQ(req(&e, 1, "GET", "saves/main", NULL), 200);
    EXPECT_EQ(count_rows(&e,
                         "SELECT count(*) FROM tenancy_audit WHERE actor = ?1 AND tenant IS NULL "
                         "AND event IN ('account_delete_requested', 'account_deleted')",
                         e.acc[0], NULL),
              2);
    env_close(&e);
}

TEST(backend_privacy, operator_cannot_delete_own_account) {
    env e;
    env_open(&e);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.acc[0]), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account", e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 409);
    char code[64];
    EXPECT_STREQ(code_of(&e.r, code), "operator_account");
    EXPECT_EQ(req(&e, 0, "GET", "me/profile", NULL), 200);
    env_close(&e);
}

/* ---------- DBE-R40, DBE-R42: one account, linked credentials, merges ---------- */

/* Body that links `d` to the caller's account (challenge from `tenant`), with "merge" if set. */
static void device_link_body(env *e, const char *tenant, const device *d, bool merge, char *out,
                             size_t cap) {
    char path[96], ch[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    ASSERT_EQ(e->r.status, 200);
    at_str(e->r.body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, d->sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96];
    de__b64url_encode(d->pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(out, cap,
             "{\"provider\":\"device\",\"public_key\":\"%s\",\"challenge\":\"%s\","
             "\"signature\":\"%s\"%s}",
             pk64, ch, sig64, merge ? ",\"merge\":true" : "");
}

static int link_dev1(env *e, bool merge) {
    char body[600];
    device_link_body(e, "alpha", &e->dev[1], merge, body, sizeof body);
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/account/credentials", e->tok[0], body, &e->r));
    return e->r.status;
}

TEST(backend_privacy, second_tenant_uses_the_same_account) {
    env e;
    env_open(&e);
    const i64 accounts = count_rows(&e, "SELECT count(*) FROM account", 0, NULL);
    char beta_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, NULL, &acc), 200);
    /* DBE-R40.AC2: no second account; the account gains a link to the second tenant. */
    EXPECT_EQ(acc, e.acc[0]);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":false") != NULL);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account", 0, NULL), accounts);
    EXPECT_EQ(
        count_rows(&e, "SELECT count(*) FROM account_tenant WHERE account_id = ?1", e.acc[0], NULL),
        2);
    env_close(&e);
}

TEST(backend_privacy, merge_needs_confirmation_and_names_conflicts) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[1], beta_tok, NULL, NULL), 200);
    /* DBE-R42.AC2: the device of account 1, linked from account 0 without "merge". */
    ASSERT_EQ(link_dev1(&e, false), 409);
    char code[64];
    EXPECT_STREQ(code_of(&e.r, code), "credential_in_use");
    EXPECT_TRUE(strstr(e.r.body, "\"merge_possible\":true") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"conflicts\":[\"alpha\"]") != NULL);
    /* Nothing changed: both accounts keep their credential and their sessions. */
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account_credential WHERE account_id = ?1",
                         e.acc[1], NULL),
              1);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account WHERE merged_into IS NOT NULL", 0, NULL),
              0);
    EXPECT_EQ(req(&e, 1, "GET", "me/profile", NULL), 200);
    EXPECT_EQ(treq(&e, "beta", beta_tok, "GET", "me/profile", NULL), 200);
    env_close(&e);
}

TEST(backend_privacy, merge_moves_data_and_keeps_conflicts_exportable) {
    env e;
    env_open(&e);
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[1], beta_tok, NULL, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    make_data(&e, "alpha", e.tok[1], "okapi", "public");
    make_data(&e, "beta", beta_tok, "lemur", NULL);

    ASSERT_EQ(link_dev1(&e, true), 200);
    char want[96];
    snprintf(want, sizeof want, "\"merged\":{\"account_id\":%lld,\"moved\":[\"beta\"]",
             (long long)e.acc[1]);
    EXPECT_TRUE(strstr(e.r.body, want) != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"conflicts\":[\"alpha\"]") != NULL);

    /* DBE-R42.AC3: the device now signs in to account 0, in beta with the moved data. */
    char tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[1], tok, NULL, &acc), 200);
    EXPECT_EQ(acc, e.acc[0]);
    ASSERT_EQ(treq(&e, "beta", tok, "GET", "saves/main", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "lemur.save") != NULL);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1 AND tenant = ?2",
                         e.acc[0], "beta"),
              1);
    /* Account 1's sessions end. */
    EXPECT_EQ(treq(&e, "beta", beta_tok, "GET", "me/profile", NULL), 401);
    char body[320];
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", e.refresh[1]);
    EXPECT_EQ(treq(&e, "alpha", NULL, "POST", "auth/refresh", body), 401);
    /* The conflicting alpha data stays on account 1 and is in account 0's export. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", e.tok[0], NULL, &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"merged_accounts\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "okapi") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "zebra") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "lemur") != NULL);

    /* DBE-R42.AC4: both accounts have an auth record, and the audit log has the merge. */
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM auth_audit WHERE account_id = ?1 AND event = ?2",
                         e.acc[0], "merge"),
              1);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM auth_audit WHERE account_id = ?1 AND event = ?2",
                         e.acc[1], "merged_into"),
              1);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM audit_log WHERE actor = ?1 AND action = ?2",
                         e.acc[0], "auth:merge"),
              1);

    /* Deleting account 0 also deletes the account merged into it. */
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account", e.tok[0], NULL, &e.r));
    ASSERT_EQ(e.r.status, 204);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1", e.acc[1], NULL),
              0);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_item WHERE owner = ?1", e.acc[0], NULL),
              0);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account_credential WHERE account_id = ?1",
                         e.acc[0], NULL),
              0);
    env_close(&e);
}

TEST(backend_privacy, merge_is_refused_for_operators_bans_and_long_chains) {
    env e;
    env_open(&e);
    char code[64], sql[256];
    de_backend_db *db = de_backend_server_db(e.srv);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(db, e.acc[1]), DE_OK);
    EXPECT_EQ(link_dev1(&e, true), 409);
    EXPECT_STREQ(code_of(&e.r, code), "operator_account");
    env_close(&e);

    env_open(&e);
    db = de_backend_server_db(e.srv);
    snprintf(sql, sizeof sql,
             "INSERT INTO tenant_ban(tenant, account_id, reason, banned_by, at)"
             " VALUES('beta', %lld, 'cheat', 1, 1)",
             (long long)e.acc[1]);
    ASSERT_EQ(de_backend_db_exec(db, sql), DE_OK);
    EXPECT_EQ(link_dev1(&e, true), 403);
    EXPECT_STREQ(code_of(&e.r, code), "account_banned");
    env_close(&e);

    env_open(&e);
    db = de_backend_server_db(e.srv);
    for (int i = 0; i < 16; ++i) {
        snprintf(sql, sizeof sql, "INSERT INTO account(created_at, merged_into) VALUES(1, %lld)",
                 (long long)e.acc[1]);
        ASSERT_EQ(de_backend_db_exec(db, sql), DE_OK);
    }
    EXPECT_EQ(link_dev1(&e, true), 409);
    EXPECT_STREQ(code_of(&e.r, code), "merge_limit");
    /* No refusal changes anything. */
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM account_credential WHERE account_id = ?1",
                         e.acc[1], NULL),
              1);
    EXPECT_EQ(req(&e, 1, "GET", "me/profile", NULL), 200);
    env_close(&e);
}

/* ---------- DBE-R31: secrets ---------- */

static void hex_of(const u8 *p, size_t n, char *out) {
    static const char k[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = k[p[i] >> 4];
        out[2 * i + 1] = k[p[i] & 15];
    }
    out[2 * n] = '\0';
}

static void expect_absent(const char *text, const char *secret, const char *what) {
    if (secret[0] && strstr(text, secret)) {
        fprintf(stderr, "log holds the %s\n", what);
        EXPECT_TRUE(false);
    }
}

TEST(backend_privacy, logs_hold_no_secrets) {
    static log_capture logs, lines;
    logs.len = lines.len = 0;
    logs.text[0] = lines.text[0] = '\0';
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    de_log_add_sink(log_sink, &logs);
    env e;
    env_open_ex(&e, NULL, line_sink, &lines);
    char beta_tok[512], beta_refresh[256];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, beta_refresh, NULL), 200);
    make_data(&e, "alpha", e.tok[0], "zebra", "public");
    char body[320], path[700];
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", e.refresh[1]);
    ASSERT_EQ(treq(&e, "alpha", NULL, "POST", "auth/refresh", body), 200);
    char new_refresh[256];
    at_str(e.r.body, "refresh_token", new_refresh, sizeof new_refresh);
    EXPECT_EQ(treq(&e, "alpha", NULL, "POST", "auth/refresh", body), 401); /* reuse */
    /* A client that puts a token in the query string must not get it logged either. */
    snprintf(path, sizeof path, "me/profile?access_token=%s", e.tok[0]);
    treq(&e, "alpha", NULL, "GET", path, NULL);
    EXPECT_EQ(treq(&e, "alpha", "not.a.token", "GET", "me/profile", NULL), 401);
    EXPECT_EQ(req(&e, 0, "GET", "me/export", NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_EQ(req(&e, 0, "DELETE", "me", NULL), 204);
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    env_close(&e);
    de_log_flush();
    de_log_remove_sink(log_sink, &logs);
    de_log_shutdown();

    EXPECT_TRUE(strstr(logs.text, "request id=") != NULL); /* the scan saw the access log */
    EXPECT_TRUE(lines.len > 0);
    char key_hex[65], key_b64[64], sk_hex[129];
    hex_of(k_secret, sizeof k_secret, key_hex);
    de__b64url_encode(k_secret, sizeof k_secret, key_b64);
    hex_of(e.dev[0].sk, 32, sk_hex);
    const char *log_texts[2] = {logs.text, lines.text};
    for (u32 i = 0; i < 2; ++i) {
        const char *t = log_texts[i];
        expect_absent(t, e.tok[0], "access token");
        expect_absent(t, e.tok[1], "access token");
        expect_absent(t, beta_tok, "access token");
        expect_absent(t, e.refresh[0], "refresh token");
        expect_absent(t, e.refresh[1], "refresh token");
        expect_absent(t, beta_refresh, "refresh token");
        expect_absent(t, new_refresh, "refresh token");
        expect_absent(t, key_hex, "signing key (hex)");
        expect_absent(t, key_b64, "signing key (base64url)");
        expect_absent(t, sk_hex, "device key");
        /* A token body is everything after the first dot of a token. */
        const char *dot = strchr(e.tok[0], '.');
        if (dot)
            expect_absent(t, dot + 1, "token body");
    }
}

#if defined(_WIN32)

/* The Windows ACL check (DENG-1074) is tested in test_secrets.c. */
TEST(backend_privacy, secret_file_missing_is_not_found) {
    u8 buf[64];
    u32 len = 7;
    EXPECT_EQ(de_backend_secret_file_read("C:\\de_backend_no_such_dir\\nope.key", buf, sizeof buf,
                                          &len),
              DE_ERR_NOT_FOUND);
    EXPECT_EQ(len, 0u);
    de_error_clear();
}

#else

static void secret_path(char *out, size_t cap, const char *name) {
    const char *dir = getenv("TMPDIR");
    snprintf(out, cap, "%s/de_secret_%ld_%s", dir && dir[0] ? dir : "/tmp", (long)getpid(),
             name);
}

static void write_file(const char *path, const char *text, mode_t mode) {
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    fputs(text, f);
    fclose(f);
    ASSERT_EQ(chmod(path, mode), 0);
}

TEST(backend_privacy, secret_file_owner_only_is_read) {
    char path[512];
    secret_path(path, sizeof path, "ok.key");
    write_file(path, "s3cr3t-signing-key\n", 0600);
    u8 buf[64];
    u32 len = 0;
    EXPECT_EQ(de_backend_secret_file_read(path, buf, sizeof buf, &len), DE_OK);
    EXPECT_EQ(len, 18u);
    EXPECT_TRUE(memcmp(buf, "s3cr3t-signing-key", 18) == 0);
    EXPECT_EQ(de_backend_secret_file_read(path, buf, 8, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(len, 0u);
    de_error_clear();
    remove(path);
}

TEST(backend_privacy, secret_file_readable_by_others_is_refused) {
    const mode_t modes[] = {0644, 0640, 0604, 0660, 0602};
    char path[512];
    secret_path(path, sizeof path, "leaky.key");
    for (u32 i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        write_file(path, "s3cr3t-signing-key", modes[i]);
        u8 buf[64];
        u32 len = 5;
        EXPECT_EQ(de_backend_secret_file_read(path, buf, sizeof buf, &len),
                  DE_ERR_INVALID_ARGUMENT);
        EXPECT_EQ(len, 0u);
        const de_error *err = de_error_last();
        ASSERT_TRUE(err != NULL);
        EXPECT_TRUE(strstr(err->message, "other accounts") != NULL);
        EXPECT_TRUE(strstr(err->message, "s3cr3t") == NULL);
        de_error_clear();
    }
    remove(path);
    u8 buf[8];
    u32 len = 0;
    EXPECT_EQ(de_backend_secret_file_read(path, buf, sizeof buf, &len), DE_ERR_NOT_FOUND);
    de_error_clear();
    const char *tmp = getenv("TMPDIR");
    EXPECT_NE(de_backend_secret_file_read(tmp && tmp[0] ? tmp : "/tmp", buf, sizeof buf, &len),
              DE_OK); /* a directory */
    de_error_clear();
}

#endif

/* ---------- DBE-R30: input limits ---------- */

static void nested(char *out, u32 depth) {
    u32 n = 0;
    out[n++] = '{';
    memcpy(out + n, "\"fields\":", 9);
    n += 9;
    for (u32 i = 1; i < depth; ++i)
        out[n++] = '[';
    for (u32 i = 1; i < depth; ++i)
        out[n++] = ']';
    out[n++] = '}';
    out[n] = '\0';
}

TEST(backend_privacy, json_deeper_than_32_is_refused) {
    env e;
    env_open(&e);
    char body[160], code[64];
    nested(body, DE_BACKEND_JSON_DEPTH_DEFAULT + 1);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", body), 400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_json");
    nested(body, DE_BACKEND_JSON_DEPTH_DEFAULT);
    EXPECT_NE(req(&e, 0, "PATCH", "me/profile", body), 400); /* parsed; refused by the schema */
    env_close(&e);
}
