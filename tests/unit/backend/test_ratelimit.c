/* de_backend rate limits over a loopback socket (DENG-940, Disegno DBE-R35). The test client
 * connects from 127.0.0.1, a trusted proxy by default, so X-Forwarded-For picks the client IP.
 * Most tests drive the limiter's clock by hand.
 *
 * DBE-R35.AC1 auth_limit_*            DBE-R35.AC2 tenant_config_*
 * DBE-R35.AC3 tenant_at_limit_does_not_slow_another_tenant */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "de_test.h"

#include <dengine/de_platform.h>

/* ---------- fixture ---------- */

static u64 g_now;
static u64 fake_mono(void *user) {
    (void)user;
    return g_now;
}

typedef struct counting {
    u32 calls;
} counting;

static counting g_hook;

/* Accepts "Authorization: Bearer good" and counts every call (the token check). */
static bool counting_auth(de_backend_request *req, de_backend_response *resp, de_backend_scope s,
                          void *user) {
    (void)resp;
    (void)s;
    (void)user;
    g_hook.calls++;
    const de_str h = de_backend_request_header(req, "Authorization");
    return h.len == 11 && memcmp(h.ptr, "Bearer good", 11) == 0;
}

static void ok_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    (void)user;
    de_backend_respond_empty(resp, 204);
}

typedef struct env {
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    bt_resp r;
} env;

static void add_route(de_backend_server *srv, de_backend_method m, de_backend_scope s,
                      const char *pattern, bool open, de_backend_route_class cls) {
    de_backend_route_desc rd = {0};
    rd.method = m;
    rd.scope = s;
    rd.pattern = pattern;
    rd.handler = ok_handler;
    rd.skip_auth = open;
    rd.route_class = cls;
    ASSERT_EQ(de_backend_server_add_route(srv, &rd), DE_OK);
}

/* Server with tenants "cards" and "racer", the counting auth hook and routes:
 *   GET  /v1/{t}/items     api,    needs auth
 *   GET  /v1/{t}/open      api,    open
 *   POST /v1/{t}/login     auth,   open
 *   GET  /v1/{t}/search    search, open
 *   GET  /v1/account/me    api,    needs auth */
static void env_open(env *e, const de_backend_ratelimit_desc *rd) {
    memset(e, 0, sizeof *e);
    g_now = 1000000000ull;
    g_hook.calls = 0;
    de_backend_server_desc d = {0};
    d.auth = counting_auth;
    ASSERT_EQ(de_backend_server_create(&d, &e->srv), DE_OK);
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    t.id = "racer";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    add_route(e->srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "items", false,
              DE_BACKEND_CLASS_API);
    add_route(e->srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "open", true, DE_BACKEND_CLASS_API);
    add_route(e->srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "login", true,
              DE_BACKEND_CLASS_AUTH);
    add_route(e->srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "search", true,
              DE_BACKEND_CLASS_SEARCH);
    add_route(e->srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ACCOUNT, "me", false, DE_BACKEND_CLASS_API);
    de_backend_ratelimit_desc def = {0};
    def.clock = fake_mono;
    ASSERT_EQ(de_backend_ratelimit_create(e->srv, rd ? rd : &def, &e->rl), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
}

static void env_close(env *e) {
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
    e->rl = NULL;
    e->srv = NULL;
}

/* One request; `ip` NULL sends no X-Forwarded-For. Returns the status. */
static int send_req(env *e, const char *method, const char *path, const char *ip,
                    const char *bearer) {
    char req[1024];
    char fwd[128] = "", auth[128] = "";
    if (ip)
        snprintf(fwd, sizeof fwd, "X-Forwarded-For: %s\r\n", ip);
    if (bearer)
        snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", bearer);
    const bool post = strcmp(method, "POST") == 0;
    snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\n%s%s%s\r\n%s", method, path, fwd,
             auth, post ? "Content-Type: application/json\r\nContent-Length: 2\r\n" : "",
             post ? "{}" : "");
    memset(&e->r, 0, sizeof e->r);
    if (!bt_roundtrip(e->srv, req, &e->r))
        return 0;
    return e->r.status;
}

static const char *code_of(const bt_resp *r, char *buf) {
    return at_str(r->body, "code", buf, 64);
}

/* ---------- basics ---------- */

TEST(backend_ratelimit, defaults_and_names) {
    de_backend_rate_config c;
    de_backend_ratelimit_builtin_defaults(&c);
    for (u32 k = 0; k < DE_BACKEND_CLASS_COUNT_; ++k) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            EXPECT_GT(c.rules[k][s].per_minute, 0u);
            EXPECT_GT(c.rules[k][s].burst, 0u);
            EXPECT_LE(c.rules[k][s].burst, c.rules[k][s].per_minute);
        }
        EXPECT_GT(strlen(de_backend_route_class_name((de_backend_route_class)k)), (size_t)0);
    }
    EXPECT_STREQ(de_backend_route_class_name(DE_BACKEND_CLASS_AUTH), "auth");
    EXPECT_STREQ(de_backend_route_class_name(DE_BACKEND_CLASS_SAVES), "saves");
    EXPECT_STREQ(de_backend_route_class_name(DE_BACKEND_CLASS_COUNT_), "");
}

TEST(backend_ratelimit, create_validates) {
    de_backend_server_desc d = {0};
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    de_backend_ratelimit *rl = NULL;
    de_backend_ratelimit_desc rd = {0};
    EXPECT_EQ(de_backend_ratelimit_create(NULL, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    rd.max_entries = 10;
    EXPECT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    rd.max_entries = 0;
    rd.defaults.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = DE_BACKEND_RATE_MAX + 1;
    EXPECT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    memset(&rd, 0, sizeof rd);
    rd.defaults.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 50;
    rd.ceiling.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 20; /* below default */
    EXPECT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    memset(&rd, 0, sizeof rd);
    const char *bad[] = {"10.0.0.1", "not-an-ip"};
    rd.trusted_proxies = bad;
    rd.trusted_proxy_count = 2;
    EXPECT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(rl == NULL);
    /* (desc){0} and NULL are valid; a second one is refused. */
    ASSERT_EQ(de_backend_ratelimit_create(srv, NULL, &rl), DE_OK);
    de_backend_ratelimit *rl2 = NULL;
    EXPECT_EQ(de_backend_ratelimit_create(srv, NULL, &rl2), DE_ERR_ALREADY_EXISTS);
    de_backend_ratelimit_destroy(rl);
    /* After destroy the server takes a new one. */
    memset(&rd, 0, sizeof rd);
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    de_backend_ratelimit_destroy(rl);
    de_backend_server_destroy(srv);
    de_error_clear();
}

/* ---------- AC1: auth limit before token verification ---------- */

TEST(backend_ratelimit, auth_limit_refuses_before_token_check) {
    env e;
    env_open(&e, NULL);
    char buf[64], v[32];
    /* Wrong tokens on a route that needs auth: each costs one auth token (burst 10). */
    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(send_req(&e, "GET", "/v1/cards/items", "203.0.113.7", "guess"), 401);
    EXPECT_EQ(g_hook.calls, 10u);
    /* The 11th is refused before the auth hook runs, even with a good token. */
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/items", "203.0.113.7", "good"), 429);
    EXPECT_STREQ(code_of(&e.r, buf), "rate_limited");
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":\"ip\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"class\":\"auth\"") != NULL);
    ASSERT_TRUE(bt_header(&e.r, "Retry-After", v, sizeof v) != NULL);
    /* 30 a minute: one token is back after 2 s. */
    EXPECT_STREQ(v, "2");
    EXPECT_EQ(at_int(e.r.body, "retry_after"), 2);
    EXPECT_EQ(g_hook.calls, 10u);
    /* Another IP is not affected, and neither are open routes of the same IP. */
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/items", "203.0.113.8", "good"), 204);
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/open", "203.0.113.7", NULL), 204);
    EXPECT_EQ(g_hook.calls, 11u);
    /* The sign-in route of the same tenant shares the bucket: refused. */
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "203.0.113.7", NULL), 429);
    /* After 2 s one try is back. */
    g_now += 2000000000ull;
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/items", "203.0.113.7", "good"), 204);
    EXPECT_EQ(g_hook.calls, 12u);
    de_backend_ratelimit_stats st;
    de_backend_ratelimit_get_stats(e.rl, &st);
    EXPECT_EQ(st.auth_failures_charged, 10u);
    EXPECT_EQ(st.limited[DE_BACKEND_RATE_IP], 2u);
    env_close(&e);
}

TEST(backend_ratelimit, auth_limit_on_sign_in_route) {
    env e;
    env_open(&e, NULL);
    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "198.51.100.1", NULL), 204);
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "198.51.100.1", NULL), 429);
    /* The other tenant's buckets are separate. */
    EXPECT_EQ(send_req(&e, "POST", "/v1/racer/login", "198.51.100.1", NULL), 204);
    env_close(&e);
}

/* The real auth module: refresh with guessed tokens is held to the auth limit. */
static const u8 k_secret[32] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6,
                                7, 8, 9, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2};

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

static int device_sign_in(de_backend_server *srv, const device *d, bt_resp *r, char *access) {
    char ch[64];
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/device/challenge", NULL, "{}", r));
    if (r->status != 200)
        return r->status;
    at_str(r->body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, d->sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96], body[512];
    de__b64url_encode(d->pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(body, sizeof body, "{\"public_key\":\"%s\",\"challenge\":\"%s\",\"signature\":\"%s\"}",
             pk64, ch, sig64);
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/device", NULL, body, r));
    if (access)
        at_str(r->body, "access_token", access, 512);
    return r->status;
}

typedef struct auth_env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    bt_resp r;
} auth_env;

static void auth_env_open(auth_env *e) {
    memset(e, 0, sizeof *e);
    g_now = 5000000000ull;
    de_backend_server_desc d = {0};
    ASSERT_EQ(de_backend_server_create(&d, &e->srv), DE_OK);
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    ASSERT_EQ(de_backend_auth_create(e->srv, &ad, &e->auth), DE_OK);
    de_backend_auth_tenant_desc td = {0};
    td.tenant = "cards";
    td.providers = DE_BACKEND_AUTH_DEVICE;
    ASSERT_EQ(de_backend_auth_set_tenant(e->auth, &td), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    rd.clock = fake_mono;
    ASSERT_EQ(de_backend_ratelimit_create(e->srv, &rd, &e->rl), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
}

static void auth_env_close(auth_env *e) {
    de_backend_ratelimit_destroy(e->rl);
    de_backend_auth_destroy(e->auth);
    de_backend_server_destroy(e->srv);
}

TEST(backend_ratelimit, auth_limit_with_auth_module) {
    auth_env e;
    auth_env_open(&e);
    char buf[64];
    /* Guessed refresh tokens: 10 reach the handler, then 429 before it runs. */
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL,
                               "{\"refresh_token\":\"der1_guess\"}", &e.r));
        EXPECT_EQ(e.r.status, 401);
    }
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL,
                           "{\"refresh_token\":\"der1_guess\"}", &e.r));
    EXPECT_EQ(e.r.status, 429);
    EXPECT_STREQ(code_of(&e.r, buf), "rate_limited");
    /* Guessed access tokens on an authenticated route: 429 instead of a token error. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", "eyJ.guess.x", NULL, &e.r));
    EXPECT_EQ(e.r.status, 429);
    auth_env_close(&e);
}

TEST(backend_ratelimit, account_bucket_after_auth) {
    auth_env e;
    auth_env_open(&e);
    /* Tighten the account bucket of the api class for this tenant. */
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", de_str_from_cstr("{\"api\":{\"account\":{\"burst\":3}}}")),
              DE_OK);
    device dv;
    u8 seed[32];
    memset(seed, 77, sizeof seed);
    crypto_eddsa_key_pair(dv.sk, dv.pk, seed);
    char access[512];
    ASSERT_EQ(device_sign_in(e.srv, &dv, &e.r, access), 200);
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
        EXPECT_EQ(e.r.status, 200);
    }
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 429);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":\"account\"") != NULL);
    de_backend_ratelimit_stats st;
    de_backend_ratelimit_get_stats(e.rl, &st);
    EXPECT_EQ(st.limited[DE_BACKEND_RATE_ACCOUNT], 1u);
    auth_env_close(&e);
}

/* ---------- AC2: per-tenant config at run time ---------- */

TEST(backend_ratelimit, tenant_config_json_at_runtime) {
    env e;
    env_open(&e, NULL);
    de_backend_rate_config c;
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "cards", &c), DE_OK);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SEARCH][DE_BACKEND_RATE_IP].burst, 30u);
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards",
                  de_str_from_cstr("{\"search\":{\"ip\":{\"per_minute\":6,\"burst\":2}}}")),
              DE_OK);
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "cards", &c), DE_OK);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SEARCH][DE_BACKEND_RATE_IP].burst, 2u);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SEARCH][DE_BACKEND_RATE_IP].per_minute, 6u);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SEARCH][DE_BACKEND_RATE_TENANT].burst, 1000u);
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/search", "192.0.2.1", NULL), 204);
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/search", "192.0.2.1", NULL), 204);
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/search", "192.0.2.1", NULL), 429);
    char v[32];
    ASSERT_TRUE(bt_header(&e.r, "Retry-After", v, sizeof v) != NULL);
    EXPECT_STREQ(v, "10"); /* 6 a minute */
    /* The other tenant keeps the defaults. */
    for (int i = 0; i < 5; ++i)
        EXPECT_EQ(send_req(&e, "GET", "/v1/racer/search", "192.0.2.1", NULL), 204);
    /* Back to the defaults: the bucket keeps its tokens, the larger burst refills. */
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(e.rl, "cards", DE_STR("{}")), DE_OK);
    g_now += 10000000000ull; /* 10 s at 120 a minute: 20 tokens */
    for (int i = 0; i < 20; ++i)
        EXPECT_EQ(send_req(&e, "GET", "/v1/cards/search", "192.0.2.1", NULL), 204);
    env_close(&e);
}

TEST(backend_ratelimit, tenant_config_refusals_change_nothing) {
    env e;
    env_open(&e, NULL);
    const char *parse_errors[] = {
        "",
        "[]",
        "{\"auth\":1}",
        "{\"nope\":{}}",
        "{\"auth\":{\"global\":{}}}",
        "{\"auth\":{\"ip\":{\"rate\":5}}}",
        "{\"auth\":{\"ip\":{\"burst\":\"5\"}}}",
        "{\"auth\":{\"ip\":{\"burst\":2.5}}}",
        "{\"auth\":{\"ip\":{\"burst\":5}}",
    };
    for (size_t i = 0; i < sizeof parse_errors / sizeof parse_errors[0]; ++i)
        EXPECT_EQ(de_backend_ratelimit_set_tenant_json(e.rl, "cards",
                                                       de_str_from_cstr(parse_errors[i])),
                  DE_ERR_PARSE);
    /* Out of range, and above the ceiling (= the defaults): tenants may only go down. */
    EXPECT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", DE_STR("{\"auth\":{\"ip\":{\"burst\":0}}}")),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", DE_STR("{\"auth\":{\"ip\":{\"burst\":11}}}")),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_ratelimit_set_tenant_json(e.rl, NULL, DE_STR("{}")),
              DE_ERR_INVALID_ARGUMENT);
    de_backend_rate_config c, def;
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "cards", &c), DE_OK);
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, NULL, &def), DE_OK);
    EXPECT_MEMEQ(&c, &def, sizeof c);
    /* The struct form: NULL resets. */
    de_backend_rate_config own;
    memset(&own, 0, sizeof own);
    own.rules[DE_BACKEND_CLASS_API][DE_BACKEND_RATE_TENANT].burst = 5;
    ASSERT_EQ(de_backend_ratelimit_set_tenant(e.rl, "racer", &own), DE_OK);
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "racer", &c), DE_OK);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_API][DE_BACKEND_RATE_TENANT].burst, 5u);
    ASSERT_EQ(de_backend_ratelimit_set_tenant(e.rl, "racer", NULL), DE_OK);
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "racer", &c), DE_OK);
    EXPECT_MEMEQ(&c, &def, sizeof c);
    de_error_clear();
    env_close(&e);
}

TEST(backend_ratelimit, raised_ceiling_allows_higher_tenant_limits) {
    env e;
    de_backend_ratelimit_desc rd = {0};
    rd.clock = fake_mono;
    rd.ceiling.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 100;
    env_open(&e, &rd);
    EXPECT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", DE_STR("{\"auth\":{\"ip\":{\"burst\":50}}}")),
              DE_OK);
    for (int i = 0; i < 50; ++i)
        EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "192.0.2.9", NULL), 204);
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "192.0.2.9", NULL), 429);
    env_close(&e);
}

/* ---------- tenant buckets ---------- */

TEST(backend_ratelimit, tenant_bucket_is_per_tenant) {
    env e;
    env_open(&e, NULL);
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", DE_STR("{\"api\":{\"tenant\":{\"burst\":4,\"per_minute\":60}}}")),
              DE_OK);
    char ip[32];
    for (int i = 0; i < 4; ++i) {
        snprintf(ip, sizeof ip, "192.0.2.%d", 10 + i); /* many clients */
        EXPECT_EQ(send_req(&e, "GET", "/v1/cards/open", ip, NULL), 204);
    }
    EXPECT_EQ(send_req(&e, "GET", "/v1/cards/open", "192.0.2.99", NULL), 429);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":\"tenant\"") != NULL);
    EXPECT_EQ(send_req(&e, "GET", "/v1/racer/open", "192.0.2.99", NULL), 204);
    /* Account scope (not a tenant) has its own deployment-wide buckets. */
    EXPECT_EQ(send_req(&e, "GET", "/v1/account/me", "192.0.2.99", "good"), 204);
    env_close(&e);
}

TEST(backend_ratelimit, refused_post_body_is_not_read) {
    env e;
    env_open(&e, NULL);
    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "192.0.2.50", NULL), 204);
    /* Head only, with a body announced: the 429 comes back without the body being sent. */
    bt_conn *c = malloc(sizeof *c);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(bt_open(e.srv, c));
    ASSERT_TRUE(bt_send_cstr(e.srv, c,
                             "POST /v1/cards/login HTTP/1.1\r\nHost: x\r\n"
                             "X-Forwarded-For: 192.0.2.50\r\nContent-Type: application/json\r\n"
                             "Content-Length: 5000\r\n\r\n"));
    ASSERT_TRUE(bt_read(e.srv, c, &e.r, 3000));
    EXPECT_EQ(e.r.status, 429);
    EXPECT_TRUE(bt_wait_closed(e.srv, c, 3000));
    bt_close(c);
    free(c);
    env_close(&e);
}

/* ---------- AC3: a tenant at its limit does not slow another ---------- */

TEST(backend_ratelimit, tenant_at_limit_does_not_slow_another_tenant) {
    env e;
    de_backend_ratelimit_desc rd = {0}; /* the real clock */
    env_open(&e, &rd);
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards",
                  DE_STR("{\"api\":{\"tenant\":{\"burst\":20,\"per_minute\":60}}}")),
              DE_OK);
    /* 2 s at 100 req/s per tenant: "cards" floods past its limit, "racer" is measured. */
    enum { N = 200 };
    u64 *lat = malloc(sizeof(u64) * N);
    ASSERT_TRUE(lat != NULL);
    u32 cards_429 = 0, racer_ok = 0;
    char ip[32];
    const u64 start = de_time_now_ns();
    for (u32 i = 0; i < N; ++i) {
        snprintf(ip, sizeof ip, "10.1.%u.%u", (unsigned)(i / 200), (unsigned)(i % 200 + 1));
        if (send_req(&e, "GET", "/v1/cards/open", ip, NULL) == 429)
            cards_429++;
        const u64 t0 = de_time_now_ns();
        if (send_req(&e, "GET", "/v1/racer/open", ip, NULL) == 204)
            racer_ok++;
        lat[i] = de_time_now_ns() - t0;
        /* Pace to 100 req/s per tenant. */
        const u64 due = start + (u64)(i + 1) * 10000000ull;
        while (de_time_now_ns() < due)
            (void)de_backend_server_poll(e.srv, 1);
    }
    EXPECT_GT(cards_429, (u32)(N / 2));
    EXPECT_EQ(racer_ok, (u32)N);
    /* p95 of the other tenant's latency */
    for (u32 i = 1; i < N; ++i) {
        const u64 x = lat[i];
        u32 j = i;
        for (; j > 0 && lat[j - 1] > x; --j)
            lat[j] = lat[j - 1];
        lat[j] = x;
    }
    const u64 p95 = lat[(N * 95) / 100];
    printf("racer p95 %.2f ms while cards was limited (%u of %u refused)\n", (double)p95 / 1e6,
           (unsigned)cards_429, (unsigned)N);
    EXPECT_LT(p95, 150000000ull);
    free(lat);
    env_close(&e);
}

/* ---------- client IP ---------- */

static void ip_of(const char *text, u8 out[16]) {
    ASSERT_TRUE(de__bs_parse_ip(de_str_from_cstr(text), out));
}

static void net_of(const char *text, de__bs_net *out) {
    ASSERT_TRUE(de__bs_parse_net(de_str_from_cstr(text), true, out));
}

TEST(backend_ratelimit, client_ip_from_trusted_proxies) {
    u8 peer[16], out[16], want[16];
    de__bs_net proxy[2];
    net_of("10.0.0.1", &proxy[0]);
    net_of("10.0.0.2", &proxy[1]);
    /* An untrusted peer: the header is ignored. */
    ip_of("198.51.100.5", peer);
    de__rl_client_ip(peer, DE_STR("1.2.3.4"), proxy, 2, false, out);
    EXPECT_MEMEQ(out, peer, 16);
    /* A trusted peer: the rightmost untrusted entry. */
    ip_of("10.0.0.1", peer);
    de__rl_client_ip(peer, DE_STR("6.6.6.6, 1.2.3.4 , 10.0.0.2"), proxy, 2, false,
                     out);
    ip_of("1.2.3.4", want);
    EXPECT_MEMEQ(out, want, 16);
    /* A forged entry left of the real client is never reached. */
    de__rl_client_ip(peer, DE_STR("10.0.0.2, 1.2.3.4"), proxy, 2, false, out);
    EXPECT_MEMEQ(out, want, 16);
    /* Garbage stops the walk at the last good hop. */
    de__rl_client_ip(peer, DE_STR("1.2.3.4, junk"), proxy, 2, false, out);
    EXPECT_MEMEQ(out, peer, 16);
    /* No header: the peer. Loopback trust only when asked. */
    ip_of("127.0.0.1", peer);
    de__rl_client_ip(peer, (de_str){NULL, 0}, NULL, 0, true, out);
    EXPECT_MEMEQ(out, peer, 16);
    de__rl_client_ip(peer, DE_STR("1.2.3.4"), NULL, 0, false, out);
    EXPECT_MEMEQ(out, peer, 16);
    de__rl_client_ip(peer, DE_STR("1.2.3.4"), NULL, 0, true, out);
    EXPECT_MEMEQ(out, want, 16);
    /* IPv6 is counted per /64. */
    de__rl_client_ip(peer, DE_STR("2001:db8:1:2:aaaa:bbbb:cccc:dddd"), NULL, 0, true, out);
    ip_of("2001:db8:1:2::", want);
    EXPECT_MEMEQ(out, want, 16);
    /* IPv4 and its v4-mapped IPv6 form are the same client. */
    de__rl_client_ip(peer, DE_STR("::ffff:1.2.3.4"), NULL, 0, true, out);
    ip_of("1.2.3.4", want);
    EXPECT_MEMEQ(out, want, 16);
}

/* ---------- CIDR trusted proxies (DENG-1021, DBE-R35) ---------- */

TEST(backend_ratelimit, cidr_parse_ipv4_and_ipv6) {
    de__bs_net n;
    u8 ip[16];
    /* IPv4: the prefix counts over the mapped form. */
    ASSERT_TRUE(de__bs_parse_net(DE_STR("10.0.0.0/8"), true, &n));
    EXPECT_EQ(n.bits, 104u);
    ip_of("10.255.1.2", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ip_of("11.0.0.1", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    ip_of("::ffff:10.1.2.3", ip); /* the same client in IPv6 notation */
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("172.16.0.0/12"), true, &n));
    ip_of("172.31.255.255", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ip_of("172.32.0.0", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    /* /0 trusts every IPv4 address and no IPv6 one; /32 and no prefix are one address. */
    ASSERT_TRUE(de__bs_parse_net(DE_STR("0.0.0.0/0"), true, &n));
    ip_of("203.0.113.9", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ip_of("2001:db8::1", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("192.0.2.7/32"), true, &n));
    EXPECT_EQ(n.bits, 128u);
    ASSERT_TRUE(de__bs_parse_net(DE_STR("192.0.2.7"), true, &n));
    EXPECT_EQ(n.bits, 128u);
    ip_of("192.0.2.8", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    /* IPv6, including a prefix that ends inside a byte. */
    ASSERT_TRUE(de__bs_parse_net(DE_STR("2001:db8::/32"), true, &n));
    ip_of("2001:db8:ffff::1", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ip_of("2001:db9::1", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("fc00::/7"), true, &n));
    ip_of("fdff::1", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ip_of("fe00::1", ip);
    EXPECT_FALSE(de__bs_net_contains(&n, ip));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("::/0"), true, &n));
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("::1/128"), true, &n));
    ASSERT_TRUE(de__bs_parse_net(DE_STR("::ffff:10.0.0.0/104"), true, &n));
    ip_of("10.9.9.9", ip);
    EXPECT_TRUE(de__bs_net_contains(&n, ip));
    /* Refused: bad prefixes, host bits when strict, junk. */
    const char *bad[] = {"10.0.0.0/33", "2001:db8::/129", "10.0.0.0/", "10.0.0.0/-1",
                         "10.0.0.0/+8", "10.0.0.0/08", "10.0.0.0/8/8", "10.0.0.0/ 8",
                         "10.0.0.0 /8", "/8", "10.0.0/8", "10.0.0.1/8", "2001:db8::1/32",
                         "fd00::/7", "[::1]/128", "fe80::1%en0/64", "10.0.0.0/1000", "", "host/8"};
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        EXPECT_FALSE(de__bs_parse_net(de_str_from_cstr(bad[i]), true, &n));
    EXPECT_FALSE(de__bs_parse_net((de_str){"10.0.0.0/8\0", 11}, true, &n));
    EXPECT_FALSE(de__bs_parse_net((de_str){NULL, 0}, true, &n));
    /* Lenient (the admin allow-list): host bits are cleared, not refused. */
    ASSERT_TRUE(de__bs_parse_net(DE_STR("10.1.2.3/8"), false, &n));
    ip_of("10.0.0.0", ip);
    EXPECT_MEMEQ(n.addr, ip, 16);
    ASSERT_TRUE(de__bs_parse_net(DE_STR("2001:db8::1/32"), false, &n));
    ip_of("2001:db8::", ip);
    EXPECT_MEMEQ(n.addr, ip, 16);
}

TEST(backend_ratelimit, client_ip_through_a_cidr_proxy_pool) {
    u8 peer[16], out[16], want[16];
    de__bs_net pool[2];
    net_of("10.0.0.0/8", &pool[0]);
    net_of("fd00::/8", &pool[1]);
    /* Every hop in the pool is skipped; the first address outside it is the client. */
    ip_of("10.3.4.5", peer);
    de__rl_client_ip(peer, DE_STR("1.2.3.4, 10.200.0.1, 10.0.0.9"), pool, 2, false, out);
    ip_of("1.2.3.4", want);
    EXPECT_MEMEQ(out, want, 16);
    ip_of("fd12::5", peer);
    de__rl_client_ip(peer, DE_STR("1.2.3.4, fd99::1"), pool, 2, false, out);
    EXPECT_MEMEQ(out, want, 16);
    /* A peer just outside the range is not a proxy: the header is ignored. */
    ip_of("11.0.0.1", peer);
    de__rl_client_ip(peer, DE_STR("1.2.3.4"), pool, 2, false, out);
    EXPECT_MEMEQ(out, peer, 16);
    ip_of("fe00::1", peer);
    de__rl_client_ip(peer, DE_STR("1.2.3.4"), pool, 2, false, out);
    ip_of("fe00::", want); /* the peer, bucketed per /64 */
    EXPECT_MEMEQ(out, want, 16);
}

TEST(backend_ratelimit, create_accepts_cidr_trusted_proxies) {
    de_backend_server *srv = NULL;
    de_backend_server_desc sd = {0};
    ASSERT_EQ(de_backend_server_create(&sd, &srv), DE_OK);
    de_backend_ratelimit *rl = NULL;
    de_backend_ratelimit_desc rd = {0};
    const char *good[] = {"10.0.0.0/8", "192.0.2.7", "fd00::/8", "2001:db8::7/128"};
    rd.trusted_proxies = good;
    rd.trusted_proxy_count = 4;
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    de_backend_ratelimit_destroy(rl);
    rl = NULL;
    const char *host_bits[] = {"10.0.0.0/8", "10.0.0.1/8"};
    rd.trusted_proxies = host_bits;
    rd.trusted_proxy_count = 2;
    EXPECT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(rl == NULL);
    de_backend_server_destroy(srv);
    de_error_clear();
}

TEST(backend_ratelimit, ipv6_clients_share_a_slash_64) {
    env e;
    env_open(&e, NULL);
    char ip[64];
    for (int i = 0; i < 10; ++i) {
        snprintf(ip, sizeof ip, "2001:db8:5:6::%x", i + 1);
        EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", ip, NULL), 204);
    }
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "2001:db8:5:6::ffff", NULL), 429);
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "2001:db8:5:7::1", NULL), 204);
    env_close(&e);
}

/* ---------- memory bound ---------- */

TEST(backend_ratelimit, table_is_bounded_and_keeps_active_clients) {
    env e;
    de_backend_ratelimit_desc rd = {0};
    rd.clock = fake_mono;
    rd.max_entries = 64;
    env_open(&e, &rd);
    ASSERT_EQ(de_backend_ratelimit_set_tenant_json(
                  e.rl, "cards", DE_STR("{\"auth\":{\"ip\":{\"per_minute\":1}}}")),
              DE_OK);
    /* An attacker spends the auth bucket of one IP. */
    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "192.0.2.200", NULL), 204);
    /* Then many other clients, one request each, fill the table several times. Their buckets
     * refill soon after; the attacker's (1 a minute) does not. */
    char ip[32];
    for (int i = 0; i < 300; ++i) {
        snprintf(ip, sizeof ip, "10.9.%d.%d", i / 250, i % 250 + 1);
        EXPECT_EQ(send_req(&e, "GET", "/v1/cards/search", ip, NULL), 204);
        g_now += 20000000ull; /* 20 ms: a search bucket refills in 500 ms */
    }
    de_backend_ratelimit_stats st;
    de_backend_ratelimit_get_stats(e.rl, &st);
    EXPECT_LE(st.entries, 64u);
    EXPECT_GT(st.evictions, 0u);
    /* The empty bucket was kept: it is not refilled, and refilled ones go first. */
    EXPECT_EQ(send_req(&e, "POST", "/v1/cards/login", "192.0.2.200", NULL), 429);
    env_close(&e);
}

/* ---------- config parser ---------- */

TEST(backend_ratelimit, config_parser) {
    de_backend_rate_config c;
    const char *reason = NULL;
    ASSERT_EQ(de__rl_parse_config(de_heap_allocator(),
                                  DE_STR("{\"saves\":{\"account\":{\"per_minute\":7},"
                                         "\"tenant\":{\"burst\":9}},\"auth\":{}}"),
                                  &c, &reason),
              DE_OK);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SAVES][DE_BACKEND_RATE_ACCOUNT].per_minute, 7u);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SAVES][DE_BACKEND_RATE_ACCOUNT].burst, 0u);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_SAVES][DE_BACKEND_RATE_TENANT].burst, 9u);
    EXPECT_EQ(c.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst, 0u);
    EXPECT_EQ(de__rl_parse_config(de_heap_allocator(),
                                  DE_STR("{\"auth\":{\"ip\":{\"burst\":1000001}}}"), &c, &reason),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_GT(strlen(reason), (size_t)0);
    EXPECT_EQ(de__rl_parse_config(de_heap_allocator(),
                                  DE_STR("{\"a\":{\"b\":{\"c\":{\"d\":{}}}}}"), &c, &reason),
              DE_ERR_PARSE);
}
