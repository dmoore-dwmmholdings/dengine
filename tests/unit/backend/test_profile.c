/* de_backend player profiles over a loopback socket (DENG-950, Disegno DBE-R3). Sign-ins use the
 * device provider; the clock is fixed.
 *
 * DBE-R3.AC1 undeclared_field_is_rejected      DBE-R3.AC2 other_tenant_cannot_read
 * DBE-R3.AC3 two_tenants_two_profiles
 * also: route audit, created at first sign-in, public fields only, display name rules and text
 * filter, avatar rules, config, export and purge. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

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

/* ---------- the extra-field schema ---------- */

typedef struct PlayerCard {
    char motto[24];
    i32 level;
    bool hardcore;
} PlayerCard;

static const de_field_info k_card[] = {
    DE_FIELD(PlayerCard, motto, DE_FK_STRING, DE_FIELD_SERIALIZE),
    DE_FIELD_EX(PlayerCard, level, DE_FK_I32, DE_FIELD_SERIALIZE, {1, 99, 0, 0, 0, 0}),
    DE_FIELD(PlayerCard, hardcore, DE_FK_BOOL, DE_FIELD_SERIALIZE),
};

static u32 g_filter_calls;

static de_backend_hook_result h_filter(const de_backend_content_ctx *x,
                                       de_backend_hook_reasons *r, void *user) {
    (void)user;
    ++g_filter_calls;
    if (x->text.len >= 3 && memcmp(x->text.ptr, "bad", 3) == 0) {
        de_backend_hook_reason(r, "name_not_allowed");
        return DE_BACKEND_HOOK_DENY;
    }
    return DE_BACKEND_HOOK_ALLOW;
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
    de_type_registry *reg;
    bt_resp r;
    device dev[2];
    char tok[2][512];
    i64 acc[2];
} env;

static void device_make(device *d, u8 seed_byte) {
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
}

static int sign_in(env *e, const char *tenant, const device *d, char access[512], i64 *account) {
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
    if (account)
        *account = at_int(e->r.body, "account_id");
    return e->r.status;
}

static const char *code_of(const bt_resp *r, char *buf) {
    return at_str(r->body, "code", buf, 64);
}

static de_result apply_config(env *e, const char *id, const char *extra, char *errors,
                              size_t cap) {
    char cfg[1024];
    snprintf(cfg, sizeof cfg, "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}%s}",
             id, extra ? extra : "");
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, jw);
    de_str text = {NULL, 0};
    const bool have = de_backend_jw_text(jw, &text) == DE_OK;
    if (errors) {
        errors[0] = '\0';
        if (have)
            snprintf(errors, cap, "%.*s", (int)text.len, text.ptr);
    } else if (r != DE_OK && have) {
        fprintf(stderr, "config %s refused: %.*s\n", id, (int)text.len, text.ptr);
    }
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static const char k_alpha_cfg[] =
    ",\"profiles\":{\"avatar_type\":\"pf.avatar\",\"display_name_max\":12}";

static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    g_now = T0;
    g_filter_calls = 0;
    de_backend_server_desc d = {0};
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
    /* The tests count text filter calls, which a worker process (DENG-1043) would not show. */
    cd.hook_isolation = DE_BACKEND_HOOK_ISOLATION_IN_PROCESS;
    ASSERT_EQ(de_backend_content_create(e->srv, &cd, &e->ct), DE_OK);
    de_backend_content_type_desc avatar = {0};
    avatar.id = "pf.avatar";
    ASSERT_EQ(de_backend_content_register_type(e->ct, &avatar), DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "pf.level";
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
    /* alpha declares extra fields; every other tenant has none. */
    de_backend_profile_schema_desc sd = {0};
    sd.tenant = "alpha";
    sd.registry = e->reg;
    sd.schema_type = "PlayerCard";
    sd.public_fields = "motto,level";
    sd.text_filter = h_filter;
    ASSERT_EQ(de_backend_profiles_register(e->pf, &sd), DE_OK);
    EXPECT_EQ(de_backend_profiles_register(e->pf, &sd), DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    de_backend_profile_schema_desc bad = sd;
    bad.tenant = "gamma";
    bad.public_fields = "motto,nope";
    EXPECT_EQ(de_backend_profiles_register(e->pf, &bad), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_profile_schema_desc any = {0};
    any.text_filter = h_filter;
    ASSERT_EQ(de_backend_profiles_register(e->pf, &any), DE_OK);

    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, "alpha", k_alpha_cfg, NULL, 0), DE_OK);
    ASSERT_EQ(apply_config(e, "beta", NULL, NULL, 0), DE_OK);
    for (u32 i = 0; i < 2; ++i) {
        device_make(&e->dev[i], (u8)(70 + i));
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], &e->acc[i]), 200);
    }
}

static void env_close(env *e) {
    de_backend_profiles_destroy(e->pf);
    de_backend_content_destroy(e->ct);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
    de_type_registry_destroy(e->reg);
}

/* Sends `method /v1/<tenant>/<path>` with `token`; returns the status. */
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

static int get_profile(env *e, int who, i64 account) {
    char path[64];
    snprintf(path, sizeof path, "profiles/%lld", (long long)account);
    return req(e, who, "GET", path, NULL);
}

/* A new item of player `who`'s of `type`, with one version, published as `state`. */
static i64 make_item(env *e, int who, const char *type, const char *state) {
    char body[128];
    snprintf(body, sizeof body, "{\"type\":\"%s\",\"title\":\"Me\"}", type);
    ASSERT_EQ(req(e, who, "POST", "items", body), 201);
    const i64 id = at_int(e->r.body, "id");
    char path[64];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    ASSERT_EQ(req(e, who, "POST", path, "{\"data\":\"YWFh\",\"changelog\":\"v1\"}"), 201);
    if (state) {
        snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
        snprintf(body, sizeof body, "{\"state\":\"%s\"}", state);
        ASSERT_EQ(req(e, who, "POST", path, body), 200);
    }
    return id;
}

/* ---------- general ---------- */

TEST(backend_profile, route_audit_clean) {
    env e;
    env_open(&e);
    EXPECT_EQ(de_backend_server_audit_routes(e.srv, NULL, NULL), 0u);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/me/profile", NULL, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    env_close(&e);
}

TEST(backend_profile, created_at_first_sign_in) {
    env e;
    env_open(&e);
    /* Player 1 never asked for its own profile; another player can already read it. */
    EXPECT_EQ(get_profile(&e, 0, e.acc[1]), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[1]);
    EXPECT_TRUE(strstr(e.r.body, "\"display_name\":\"\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"avatar_item\":null") != NULL);
    EXPECT_EQ(req(&e, 1, "GET", "me/profile", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "created_at"), T0);
    /* No such account in this tenant. */
    char code[64];
    EXPECT_EQ(get_profile(&e, 0, e.acc[1] + 1000), 404);
    EXPECT_STREQ(code_of(&e.r, code), "profile_not_found");
    EXPECT_EQ(req(&e, 0, "GET", "profiles/abc", NULL), 422);
    env_close(&e);
}

/* ---------- DBE-R3.AC1 ---------- */

TEST(backend_profile, undeclared_field_is_rejected) {
    env e;
    env_open(&e);
    char code[64], field[32], expected[32];
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"fields\":{\"motto\":\"go\",\"clan\":\"x\"}}"),
              422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_profile");
    EXPECT_STREQ(at_str(e.r.body, "field", field, sizeof field), "clan");
    EXPECT_STREQ(at_str(e.r.body, "expected", expected, sizeof expected), "no such field");
    /* A declared field of the wrong type or out of range. */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"fields\":{\"level\":\"high\"}}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_profile");
    EXPECT_STREQ(at_str(e.r.body, "field", field, sizeof field), "level");
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"fields\":{\"level\":100}}"), 422);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile",
                  "{\"fields\":{\"motto\":\"this motto is far too long for it\"}}"),
              422);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"fields\":[]}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_profile");
    /* Nothing was stored. */
    EXPECT_EQ(req(&e, 0, "GET", "me/profile", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"fields\":{}") != NULL);
    /* Declared fields pass. */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile",
                  "{\"fields\":{\"motto\":\"go\",\"level\":7,\"hardcore\":true}}"),
              200);
    EXPECT_EQ(at_int(e.r.body, "level"), 7);
    /* beta declares no fields: any field is undeclared. */
    char tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], tok, NULL), 200);
    EXPECT_EQ(treq(&e, "beta", tok, "PATCH", "me/profile", "{\"fields\":{\"motto\":\"go\"}}"),
              422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_profile");
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"nick\":\"x\"}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_body");
    env_close(&e);
}

/* ---------- DBE-R3.AC2 ---------- */

TEST(backend_profile, other_tenant_cannot_read) {
    env e;
    env_open(&e);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"Ada\"}"), 200);
    /* Player 1 signs in to beta only from here; player 0 never did. */
    char tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[1], tok, NULL), 200);
    char path[64], code[64];
    snprintf(path, sizeof path, "profiles/%lld", (long long)e.acc[0]);
    EXPECT_EQ(treq(&e, "beta", tok, "GET", path, NULL), 404);
    EXPECT_STREQ(code_of(&e.r, code), "profile_not_found");
    EXPECT_TRUE(strstr(e.r.body, "Ada") == NULL);
    /* An alpha token is not good in beta. */
    EXPECT_EQ(treq(&e, "beta", e.tok[1], "GET", path, NULL), 403);
    env_close(&e);
}

/* ---------- DBE-R3.AC3 ---------- */

TEST(backend_profile, two_tenants_two_profiles) {
    env e;
    env_open(&e);
    char beta[512], name[32];
    i64 beta_acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta, &beta_acc), 200);
    EXPECT_EQ(beta_acc, e.acc[0]); /* one deployment account */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"Alpha Ada\"}"), 200);
    EXPECT_EQ(treq(&e, "beta", beta, "PATCH", "me/profile", "{\"display_name\":\"Beta Bo\"}"),
              200);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"Ada 2\"}"), 200);
    EXPECT_EQ(treq(&e, "beta", beta, "GET", "me/profile", NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "display_name", name, sizeof name), "Beta Bo");
    EXPECT_EQ(req(&e, 1, "GET", "me/profile", NULL), 200);
    EXPECT_EQ(get_profile(&e, 1, e.acc[0]), 200);
    EXPECT_STREQ(at_str(e.r.body, "display_name", name, sizeof name), "Ada 2");
    env_close(&e);
}

/* ---------- visibility, names and avatars ---------- */

TEST(backend_profile, others_see_public_fields_only) {
    env e;
    env_open(&e);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile",
                  "{\"fields\":{\"motto\":\"go\",\"level\":7,\"hardcore\":true}}"),
              200);
    EXPECT_EQ(get_profile(&e, 1, e.acc[0]), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"motto\":\"go\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"level\":7") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "hardcore") == NULL);
    EXPECT_TRUE(strstr(e.r.body, "created_at") == NULL);
    /* The owner sees everything, also by id. */
    EXPECT_EQ(get_profile(&e, 0, e.acc[0]), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"hardcore\":true") != NULL);
    /* "fields" replaces every extra field. */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"fields\":{\"level\":8}}"), 200);
    EXPECT_TRUE(strstr(e.r.body, "motto") == NULL);
    env_close(&e);
}

TEST(backend_profile, display_name_rules_and_filter) {
    env e;
    env_open(&e);
    char code[64], reason[64];
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"\"}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_display_name");
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\" Ada\"}"), 422);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"A\\nda\"}"), 422);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":7}"), 422);
    /* display_name_max is 12 code points: 12 two-byte characters pass, 13 letters do not. */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile",
                  "{\"display_name\":\"\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
                  "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\"}"),
              200);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"abcdefghijklm\"}"), 422);
    EXPECT_EQ(g_filter_calls, 1u);
    /* The tenant's text filter refuses. */
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"badname\"}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "display_name_rejected");
    EXPECT_TRUE(strstr(e.r.body, "name_not_allowed") != NULL);
    (void)reason;
    EXPECT_EQ(req(&e, 0, "GET", "me/profile", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "badname") == NULL);
    /* The schema for every other tenant has the filter too. */
    char tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], tok, NULL), 200);
    EXPECT_EQ(treq(&e, "beta", tok, "PATCH", "me/profile", "{\"display_name\":\"badname\"}"),
              422);
    EXPECT_STREQ(code_of(&e.r, code), "display_name_rejected");
    env_close(&e);
}

TEST(backend_profile, avatar_rules) {
    env e;
    env_open(&e);
    char code[64], body[64];
    const i64 mine = make_item(&e, 0, "pf.avatar", "link_shared");
    const i64 draft = make_item(&e, 0, "pf.avatar", NULL);
    const i64 level = make_item(&e, 0, "pf.level", "public");
    const i64 theirs = make_item(&e, 1, "pf.avatar", "public");
    const i64 refused[] = {draft, level, theirs, 999999};
    for (u32 i = 0; i < sizeof refused / sizeof refused[0]; ++i) {
        snprintf(body, sizeof body, "{\"avatar_item\":%lld}", (long long)refused[i]);
        EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", body), 422);
        EXPECT_STREQ(code_of(&e.r, code), "invalid_avatar");
    }
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"avatar_item\":\"x\"}"), 422);
    snprintf(body, sizeof body, "{\"avatar_item\":%lld}", (long long)mine);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", body), 200);
    EXPECT_EQ(at_int(e.r.body, "avatar_item"), mine);
    EXPECT_EQ(get_profile(&e, 1, e.acc[0]), 200);
    EXPECT_EQ(at_int(e.r.body, "avatar_item"), mine);
    /* Made private later: reads as null. */
    char path[64];
    snprintf(path, sizeof path, "items/%lld/publish", (long long)mine);
    ASSERT_EQ(req(&e, 0, "POST", path, "{\"state\":\"private\"}"), 200);
    EXPECT_EQ(get_profile(&e, 1, e.acc[0]), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"avatar_item\":null") != NULL);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"avatar_item\":null}"), 200);
    /* beta has no avatar type. */
    char tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], tok, NULL), 200);
    EXPECT_EQ(treq(&e, "beta", tok, "PATCH", "me/profile", "{\"avatar_item\":1}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_avatar");
    env_close(&e);
}

/* ---------- config, export and purge ---------- */

TEST(backend_profile, config_is_validated) {
    env e;
    env_open(&e);
    char errors[1024];
    EXPECT_NE(apply_config(&e, "alpha",
                           ",\"profiles\":{\"avatar_type\":\"Bad Type\",\"display_name_max\":65,"
                           "\"colour\":1}",
                           errors, sizeof errors),
              DE_OK);
    EXPECT_TRUE(strstr(errors, "profiles.avatar_type") != NULL);
    EXPECT_TRUE(strstr(errors, "profiles.display_name_max") != NULL);
    EXPECT_TRUE(strstr(errors, "unknown key") != NULL);
    /* Dropping the section restores the default of 32 and no avatars. */
    ASSERT_EQ(apply_config(&e, "alpha", NULL, NULL, 0), DE_OK);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"abcdefghijklm\"}"), 200);
    env_close(&e);
}

TEST(backend_profile, export_and_purge) {
    env e;
    env_open(&e);
    EXPECT_EQ(req(&e, 0, "PATCH", "me/profile", "{\"display_name\":\"Ada\"}"), 200);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.acc[0]), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/alpha/export", e.tok[0], "{}",
                           &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"display_name\":\"Ada\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"avatar_type\":\"pf.avatar\"") != NULL);
    char rc[64], path[128];
    at_str(e.r.body, "removal_code", rc, sizeof rc);
    snprintf(path, sizeof path, "/v1/_admin/tenants/alpha?confirm=%s", rc);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    de_backend_db *db = de_backend_server_db(e.srv);
    static const char *const k_tables[] = {"profile", "profile_config"};
    for (u32 i = 0; i < 2; ++i) {
        char sql[96];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM %s WHERE tenant = 'alpha'", k_tables[i]);
        de_backend_stmt *st = NULL;
        ASSERT_EQ(de_backend_db_prepare(db, sql, &st), DE_OK);
        bool row = false;
        ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
        EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 0);
        de_backend_stmt_finalize(st);
    }
    env_close(&e);
}
