/* de_backend authentication over a loopback socket (DENG-939, Disegno DBE-R2, DBE-R29, DBE-R40,
 * DBE-R42). Apple tokens are signed at run time with a test RSA key (auth_test_key.h); the Apple
 * JWKS and the Steam Web API are a fake fetch function; the clock is fixed.
 *
 * DBE-R2.AC1 apple_rejects_*        DBE-R2.AC2 steam_*            DBE-R2.AC4
 * device_linked_to_apple_* DBE-R2.AC5 provider_disabled_*    DBE-R2.AC6
 * same_credential_two_tenants_* DBE-R29.AC1 refresh_*             DBE-R40.AC3
 * token_of_another_deployment_* DBE-R40.AC1, DBE-R42.AC1 steam_linked_to_apple_*   DBE-R40.AC4
 * provider_not_accepted_* DBE-R42.AC2, AC4 refused_link_changes_nothing_*     DBE-R42.AC3
 * unlink_keeps_the_last_* (merges with tenant data: test_privacy.c)
 * DENG-1006 (DBE-R2, server-issued Apple nonce): apple_nonce_* */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "de_test.h"

#include <dengine/de_platform.h>

#define T0 1700000100

/* ---------- fakes ---------- */

typedef struct fake_net {
    i64 now;
    u32 calls;
    char last_url[8192];
    u16 status;
    char body[8192];
    bool fail;
} fake_net;

static fake_net g_net;

static i64 fake_clock(void *user) {
    (void)user;
    return g_net.now;
}

static de_result fake_fetch(const char *url, char *body, size_t cap, size_t *len, u16 *status,
                            void *user) {
    (void)user;
    g_net.calls++;
    snprintf(g_net.last_url, sizeof g_net.last_url, "%s", url);
    if (g_net.fail)
        return DE_FAIL(DE_ERR_NETWORK, "fake fetch: down");
    const size_t n = strlen(g_net.body);
    if (n > cap)
        return DE_FAIL(DE_ERR_NETWORK, "fake fetch: too big");
    memcpy(body, g_net.body, n);
    *len = n;
    *status = g_net.status;
    return DE_OK;
}

static const u8 k_secret[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
static const char *const k_aud[] = {"com.example.game", "com.example.game.web"};

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    bt_resp r;
} env;

/* `fetch` NULL = fake_fetch. */
static void env_open_with(env *e, bool steam_key, de_backend_fetch_fn fetch, void *fetch_user,
                          u32 fetch_timeout_ms) {
    memset(&g_net, 0, sizeof g_net);
    g_net.now = T0;
    g_net.status = 200;
    de_backend_server_desc d = {0};
    d.enable_health = true;
    ASSERT_EQ(de_backend_server_create(&d, &e->srv), DE_OK);
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    t.id = "racer";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    t.id = "quiet";
    ASSERT_EQ(de_backend_server_add_tenant(e->srv, &t), DE_OK);
    const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    ad.clock = fake_clock;
    ad.fetch = fetch ? fetch : fake_fetch;
    ad.fetch_user = fetch_user;
    ad.fetch_timeout_ms = fetch_timeout_ms;
    ad.steam_web_api_key = steam_key ? "SECRET KEY/1" : NULL;
    ad.steam_api_base = "https://steam.test";
    ad.apple_jwks_url = "https://apple.test/auth/keys";
    ASSERT_EQ(de_backend_auth_create(e->srv, &ad, &e->auth), DE_OK);
    const u32 all = DE_BACKEND_AUTH_APPLE | DE_BACKEND_AUTH_STEAM | DE_BACKEND_AUTH_DEVICE;
    de_backend_auth_tenant_desc td = {0};
    td.tenant = "cards";
    td.providers = all;
    td.apple_audiences = k_aud;
    td.apple_audience_count = 2;
    td.steam_app_id = 480;
    td.steam_identity = "cards-backend";
    ASSERT_EQ(de_backend_auth_set_tenant(e->auth, &td), DE_OK);
    td.tenant = "racer";
    td.apple_audience_count = 1;
    td.steam_app_id = 0;
    td.steam_identity = NULL;
    ASSERT_EQ(de_backend_auth_set_tenant(e->auth, &td), DE_OK);
    td.tenant = "quiet"; /* device only */
    td.providers = DE_BACKEND_AUTH_DEVICE;
    td.apple_audience_count = 0;
    td.apple_audiences = NULL;
    ASSERT_EQ(de_backend_auth_set_tenant(e->auth, &td), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
}

static void env_open(env *e, bool steam_key) {
    env_open_with(e, steam_key, NULL, NULL, 0);
}

static void env_close(env *e) {
    de_backend_auth_destroy(e->auth);
    de_backend_server_destroy(e->srv);
    e->auth = NULL;
    e->srv = NULL;
}

static void set_keys(env *e, const char *kid) {
    char jwks[2048];
    at_jwks(kid, jwks, sizeof jwks);
    ASSERT_EQ(de_backend_auth_set_apple_keys(e->auth, de_str_from_cstr(jwks)), DE_OK);
}

/* An Apple identity token; `nonce_claim` NULL leaves the nonce claim out. */
static void apple_token_n(const char *kid, const char *alg, const char *aud, i64 exp,
                          const char *sub, const char *nonce_claim, char *out, size_t cap) {
    char hdr[128], pl[640], nc[96] = "";
    snprintf(hdr, sizeof hdr, "{\"alg\":\"%s\",\"kid\":\"%s\"}", alg, kid);
    if (nonce_claim)
        snprintf(nc, sizeof nc, ",\"nonce\":\"%s\"", nonce_claim);
    snprintf(pl, sizeof pl,
             "{\"iss\":\"https://appleid.apple.com\",\"aud\":\"%s\",\"exp\":%lld,\"iat\":%lld,"
             "\"sub\":\"%s\",\"email_verified\":true%s}",
             aud, (long long)exp, (long long)(T0 - 10), sub, nc);
    ASSERT_TRUE(at_make_jwt(hdr, pl, out, cap));
}

static void apple_token(const char *kid, const char *alg, const char *aud, i64 exp,
                        const char *sub, char *out, size_t cap) {
    apple_token_n(kid, alg, aud, exp, sub, NULL, out, cap);
}

/* Asks `tenant` for a server nonce (DENG-1006). */
static void apple_nonce(env *e, const char *tenant, char out[64]) {
    char path[64];
    snprintf(path, sizeof path, "/v1/%s/auth/apple/nonce", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    ASSERT_EQ(e->r.status, 200);
    at_str(e->r.body, "nonce", out, 64);
    ASSERT_GT(strlen(out), (size_t)0);
    EXPECT_EQ(at_int(e->r.body, "expires_in"), (i64)120);
}

/* The lowercase hex SHA-256 of `nonce`: what the app hands to Apple as the request nonce. */
static void nonce_hash(const char *nonce, char hex[65]) {
    u8 h[32];
    de__sha256(nonce, strlen(nonce), h);
    for (u32 i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
}

/* `"identity_token":"...","nonce":"..."` for a fresh nonce of `tenant` (no braces). */
static void apple_fields(env *e, const char *tenant, const char *kid, const char *aud, i64 exp,
                         const char *sub, char *out, size_t cap) {
    char nonce[64], hex[65], tok[2048];
    apple_nonce(e, tenant, nonce);
    nonce_hash(nonce, hex);
    apple_token_n(kid, "RS256", aud, exp, sub, hex, tok, sizeof tok);
    snprintf(out, cap, "\"identity_token\":\"%s\",\"nonce\":\"%s\"", tok, nonce);
}

/* A sign-in body for `tenant` with a fresh nonce. */
static void apple_fresh_body(env *e, const char *tenant, const char *kid, const char *aud,
                             i64 exp, const char *sub, char *out, size_t cap) {
    char f[2400];
    apple_fields(e, tenant, kid, aud, exp, sub, f, sizeof f);
    snprintf(out, cap, "{%s}", f);
}

/* A credential-link body for an Apple subject, with a fresh nonce of `tenant`. */
static void apple_link_body(env *e, const char *tenant, const char *sub, const char *extra,
                            char *out, size_t cap) {
    char f[2400];
    apple_fields(e, tenant, "TESTKID1", "com.example.game", T0 + 600, sub, f, sizeof f);
    snprintf(out, cap, "{\"provider\":\"apple\",%s%s}", f, extra ? extra : "");
}

static void apple_body(const char *token, char *out, size_t cap) {
    snprintf(out, cap, "{\"identity_token\":\"%s\"}", token);
}

/* Signs in with Apple; returns the status, the tokens in `access` / `refresh` (when given). */
static int apple_sign_in(env *e, const char *tenant, const char *sub, char *access,
                         char *refresh) {
    char body[2600], path[64];
    if (strcmp(tenant, "quiet") == 0) { /* Apple is off there: no nonce to ask for */
        char tok[2048];
        apple_token("TESTKID1", "RS256", "com.example.game", T0 + 600, sub, tok, sizeof tok);
        apple_body(tok, body, sizeof body);
    } else {
        apple_fresh_body(e, tenant, "TESTKID1", "com.example.game", T0 + 600, sub, body,
                         sizeof body);
    }
    snprintf(path, sizeof path, "/v1/%s/auth/apple", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    if (access)
        at_str(e->r.body, "access_token", access, 512);
    if (refresh)
        at_str(e->r.body, "refresh_token", refresh, 128);
    return e->r.status;
}

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

static void device_make(device *d, u8 seed_byte) {
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
}

/* Challenge + signed device sign-in body (optionally with a bad signature). */
static void device_body(env *e, const char *tenant, const device *d, bool corrupt, char *out,
                        size_t cap, char challenge[64]) {
    char path[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    ASSERT_EQ(e->r.status, 200);
    at_str(e->r.body, "challenge", challenge, 64);
    ASSERT_GT(strlen(challenge), (size_t)0);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, challenge);
    u8 sig[64];
    crypto_eddsa_sign(sig, d->sk, (const u8 *)msg, strlen(msg));
    if (corrupt)
        sig[5] ^= 1;
    char pk64[64], sig64[96];
    de__b64url_encode(d->pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(out, cap, "{\"public_key\":\"%s\",\"challenge\":\"%s\",\"signature\":\"%s\"}", pk64,
             challenge, sig64);
}

static int device_sign_in(env *e, const char *tenant, const device *d, char *access,
                          char *refresh) {
    char body[512], ch[64], path[64];
    device_body(e, tenant, d, false, body, sizeof body, ch);
    snprintf(path, sizeof path, "/v1/%s/auth/device", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    if (access)
        at_str(e->r.body, "access_token", access, 512);
    if (refresh)
        at_str(e->r.body, "refresh_token", refresh, 128);
    return e->r.status;
}

static const char *code_of(const bt_resp *r, char *buf) {
    return at_str(r->body, "code", buf, 64);
}

/* ---------- Apple (DBE-R2.AC1) ---------- */

TEST(backend_auth, apple_sign_in_and_session) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    /* The openssl-signed token from auth_test_key.h (an independent signer) verifies, but it
     * carries no nonce claim, so it cannot answer a server nonce (DENG-1006). */
    char body[2600], nonce[64];
    apple_nonce(&e, "cards", nonce);
    snprintf(body, sizeof body, "{\"identity_token\":\"%s\",\"nonce\":\"%s\"}",
             BT_OPENSSL_JWT, nonce);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_TRUE(strstr(e.r.body, "nonce_mismatch") != NULL);
    /* Without a nonce at all: 400. */
    apple_body(BT_OPENSSL_JWT, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 400);

    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "001234.abc", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    ASSERT_EQ(e.r.status, 200);
    const i64 acc = at_int(e.r.body, "account_id");
    EXPECT_GT(acc, (i64)0);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":true") != NULL);
    EXPECT_EQ(at_int(e.r.body, "expires_in"), (i64)900);
    EXPECT_EQ(at_int(e.r.body, "refresh_expires_in"), (i64)2592000);
    char access[512], buf[64];
    at_str(e.r.body, "access_token", access, sizeof access);
    EXPECT_EQ(strncmp(access, "dea1.k1.", 8), 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    EXPECT_STREQ(at_str(e.r.body, "tenant", buf, sizeof buf), "cards");
    /* Same Apple subject again (a new nonce): same account, not created. */
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "001234.abc", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":false") != NULL);
    EXPECT_EQ(g_net.calls, 0u);
    env_close(&e);
}

static void expect_apple_refused(env *e, const char *token, const char *reason) {
    char body[4096], buf[64];
    apple_body(token, body, sizeof body);
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/cards/auth/apple", NULL, body, &e->r));
    EXPECT_EQ(e->r.status, 401);
    EXPECT_STREQ(code_of(&e->r, buf), "invalid_credential");
    EXPECT_TRUE(strstr(e->r.body, reason) != NULL);
    EXPECT_TRUE(strstr(e->r.body, "access_token") == NULL);
}

TEST(backend_auth, apple_rejects_expired_wrong_audience_and_tampered) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char tok[2048];
    apple_token("TESTKID1", "RS256", "com.example.game", T0, "sub.1", tok, sizeof tok);
    expect_apple_refused(&e, tok, "expired");
    apple_token("TESTKID1", "RS256", "com.other.app", T0 + 600, "sub.1", tok, sizeof tok);
    expect_apple_refused(&e, tok, "wrong_audience");

    /* A second audience of the tenant is accepted. */
    apple_token("TESTKID1", "RS256", "com.example.game.web", T0 + 600, "sub.1", tok, sizeof tok);
    char body[2600];
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game.web", T0 + 600, "sub.1", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    /* ...but not in racer, which lists only the first. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);

    /* Tampered payload: swap in another subject and keep the signature. */
    char other[2048];
    apple_token("TESTKID1", "RS256", "com.example.game", T0 + 600, "sub.2", other, sizeof other);
    char *d1 = strchr(tok, '.'), *d2 = strrchr(tok, '.');
    char *o1 = strchr(other, '.'), *o2 = strrchr(other, '.');
    char mixed[4096];
    snprintf(mixed, sizeof mixed, "%.*s%.*s%s", (int)(d1 - tok), tok, (int)(o2 - o1), o1, d2);
    expect_apple_refused(&e, mixed, "bad_signature");

    /* Tampered signature. */
    char *sig = strrchr(tok, '.') + 10;
    *sig = *sig == 'A' ? 'B' : 'A';
    expect_apple_refused(&e, tok, "bad_signature");

    /* alg none and HS256 are refused before any key use. */
    apple_token("TESTKID1", "none", "com.example.game", T0 + 600, "sub.1", tok, sizeof tok);
    expect_apple_refused(&e, tok, "bad_algorithm");
    apple_token("TESTKID1", "HS256", "com.example.game", T0 + 600, "sub.1", tok, sizeof tok);
    expect_apple_refused(&e, tok, "bad_algorithm");
    expect_apple_refused(&e, "abc.def", "malformed");
    expect_apple_refused(&e, "a.b.c.d", "malformed");

    /* Wrong issuer. */
    char hdr[] = "{\"alg\":\"RS256\",\"kid\":\"TESTKID1\"}";
    char pl[256];
    snprintf(pl, sizeof pl,
             "{\"iss\":\"https://evil.test\",\"aud\":\"com.example.game\",\"exp\":%lld,"
             "\"sub\":\"x\"}",
             (long long)(T0 + 600));
    ASSERT_TRUE(at_make_jwt(hdr, pl, tok, sizeof tok));
    expect_apple_refused(&e, tok, "wrong_issuer");
    /* aud as an array works. */
    char nonce[64], hex[65];
    apple_nonce(&e, "cards", nonce);
    nonce_hash(nonce, hex);
    snprintf(pl, sizeof pl,
             "{\"iss\":\"https://appleid.apple.com\",\"aud\":[\"x\",\"com.example.game\"],"
             "\"exp\":%lld,\"sub\":\"arr\",\"nonce\":\"%s\"}",
             (long long)(T0 + 600), hex);
    ASSERT_TRUE(at_make_jwt(hdr, pl, tok, sizeof tok));
    snprintf(body, sizeof body, "{\"identity_token\":\"%s\",\"nonce\":\"%s\"}", tok, nonce);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    env_close(&e);
}

/* ---------- Server-issued Apple nonce (DENG-1006, DBE-R2) ---------- */

/* Posts an Apple sign-in to `tenant` whose token's nonce claim is `claim` and whose body sends
 * `nonce`; returns the status. */
static int apple_post(env *e, const char *tenant, const char *sub, const char *claim,
                      const char *nonce) {
    char tok[2048], body[2600], path[64];
    apple_token_n("TESTKID1", "RS256", "com.example.game", T0 + 600, sub, claim, tok, sizeof tok);
    snprintf(body, sizeof body, "{\"identity_token\":\"%s\",\"nonce\":\"%s\"}", tok, nonce);
    snprintf(path, sizeof path, "/v1/%s/auth/apple", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    return e->r.status;
}

TEST(backend_auth, apple_nonce_happy_path_hashed_or_raw) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char nonce[64], hex[65], other[64];
    apple_nonce(&e, "cards", nonce);
    apple_nonce(&e, "cards", other);
    EXPECT_NE(strcmp(nonce, other), 0); /* random per issue */
    nonce_hash(nonce, hex);
    EXPECT_EQ(apple_post(&e, "cards", "n.hash", hex, nonce), 200);
    EXPECT_TRUE(strstr(e.r.body, "access_token") != NULL);
    /* The claim may also be the nonce itself. */
    EXPECT_EQ(apple_post(&e, "cards", "n.raw", other, other), 200);
    env_close(&e);
}

TEST(backend_auth, apple_nonce_replay_is_rejected) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char nonce[64], hex[65], buf[64];
    apple_nonce(&e, "cards", nonce);
    nonce_hash(nonce, hex);
    ASSERT_EQ(apple_post(&e, "cards", "n.replay", hex, nonce), 200);
    /* The same token and nonce again: the nonce was consumed. */
    EXPECT_EQ(apple_post(&e, "cards", "n.replay", hex, nonce), 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");
    EXPECT_TRUE(strstr(e.r.body, "access_token") == NULL);
    /* A nonce the server never issued. */
    nonce_hash("made-up", hex);
    EXPECT_EQ(apple_post(&e, "cards", "n.replay", hex, "made-up"), 401);
    /* A token that does not answer the nonce does not consume it. */
    apple_nonce(&e, "cards", nonce);
    nonce_hash("something else", hex);
    EXPECT_EQ(apple_post(&e, "cards", "n.replay", hex, nonce), 401);
    EXPECT_TRUE(strstr(e.r.body, "nonce_mismatch") != NULL);
    nonce_hash(nonce, hex);
    EXPECT_EQ(apple_post(&e, "cards", "n.replay", hex, nonce), 200);
    /* No nonce field: 400; a token without a nonce claim: 401. */
    char tok[2048], body[2600];
    apple_token("TESTKID1", "RS256", "com.example.game", T0 + 600, "n.replay", tok, sizeof tok);
    apple_body(tok, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 400);
    apple_nonce(&e, "cards", nonce);
    snprintf(body, sizeof body, "{\"identity_token\":\"%s\",\"nonce\":\"%s\"}", tok, nonce);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    env_close(&e);
}

TEST(backend_auth, apple_nonce_of_another_tenant_is_rejected) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char nonce[64], hex[65], buf[64];
    apple_nonce(&e, "racer", nonce);
    nonce_hash(nonce, hex);
    EXPECT_EQ(apple_post(&e, "cards", "n.cross", hex, nonce), 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");
    /* Refused in cards, the nonce is still good in racer, where it was issued. */
    EXPECT_EQ(apple_post(&e, "racer", "n.cross", hex, nonce), 200);
    /* A tenant without Apple issues no nonce. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/quiet/auth/apple/nonce", NULL, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_disabled");
    /* Linking takes a nonce of the access token's tenant, too. */
    device d;
    device_make(&d, 41);
    char access[512], body[2800];
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, NULL), 200);
    apple_link_body(&e, "racer", "n.link", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    apple_link_body(&e, "cards", "n.link", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access, body, &e.r));
    EXPECT_EQ(e.r.status, 201);
    env_close(&e);
}

TEST(backend_auth, apple_nonce_expired_is_rejected) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char nonce[64], hex[65], buf[64];
    apple_nonce(&e, "cards", nonce);
    nonce_hash(nonce, hex);
    g_net.now += 120; /* the nonce lives 120 s */
    EXPECT_EQ(apple_post(&e, "cards", "n.old", hex, nonce), 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");
    EXPECT_TRUE(strstr(e.r.body, "expired nonce") != NULL);
    /* One second before expiry it still works. */
    apple_nonce(&e, "cards", nonce);
    nonce_hash(nonce, hex);
    g_net.now += 119;
    EXPECT_EQ(apple_post(&e, "cards", "n.old", hex, nonce), 200);
    env_close(&e);
}

TEST(backend_auth, apple_fetches_keys_and_refetches_unknown_kid) {
    env e = {0};
    env_open(&e, true);
    /* No keys yet and the fetch is down: 503. */
    g_net.fail = true;
    char tok[2048], body[2600], buf[64];
    apple_token("TESTKID1", "RS256", "com.example.game", T0 + 600, "s", tok, sizeof tok);
    apple_body(tok, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_unavailable");
    EXPECT_EQ(g_net.calls, 1u);

    /* A minute later the fetch works and returns the key. */
    g_net.fail = false;
    g_net.now += 61;
    at_jwks("TESTKID1", g_net.body, sizeof g_net.body);
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", g_net.now + 600, "s", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_EQ(g_net.calls, 2u);
    EXPECT_STREQ(g_net.last_url, "https://apple.test/auth/keys");

    /* Apple rotates: a token with a new kid triggers one refetch, then succeeds. */
    g_net.now += 61;
    at_jwks("ROTATED2", g_net.body, sizeof g_net.body);
    apple_fresh_body(&e, "cards", "ROTATED2", "com.example.game", g_net.now + 600, "s", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_EQ(g_net.calls, 3u);

    /* An unknown kid right after is not refetched again (throttled) and is refused. */
    apple_token("NOPE", "RS256", "com.example.game", g_net.now + 600, "s", tok, sizeof tok);
    apple_body(tok, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_TRUE(strstr(e.r.body, "unknown_key") != NULL);
    EXPECT_EQ(g_net.calls, 3u);
    env_close(&e);
}

/* ---------- Steam (DBE-R2.AC2) ---------- */

TEST(backend_auth, steam_ticket_is_verified_before_a_token) {
    env e = {0};
    env_open(&e, true);
    snprintf(g_net.body, sizeof g_net.body,
             "{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":\"76561197960287930\","
             "\"ownersteamid\":\"76561197960287930\",\"vacbanned\":false,"
             "\"publisherbanned\":false}}}");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL,
                           "{\"ticket\":\"14000000ABCDEF\"}", &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_EQ(g_net.calls, 1u);
    EXPECT_STREQ(g_net.last_url,
                 "https://steam.test/ISteamUserAuth/AuthenticateUserTicket/v1/"
                 "?key=SECRET%20KEY%2F1&appid=480&ticket=14000000ABCDEF&identity=cards-backend");
    const i64 acc = at_int(e.r.body, "account_id");
    EXPECT_GT(acc, (i64)0);
    /* The Web API key is never in a response. */
    EXPECT_TRUE(strstr(e.r.body, "SECRET") == NULL);
    env_close(&e);
}

TEST(backend_auth, steam_refusals) {
    env e = {0};
    env_open(&e, true);
    char buf[64];
    const char *req = "{\"ticket\":\"00ff\"}";
    snprintf(g_net.body, sizeof g_net.body,
             "{\"response\":{\"error\":{\"errorcode\":101,\"errordesc\":\"Invalid ticket\"}}}");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, req, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");

    snprintf(g_net.body, sizeof g_net.body,
             "{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":\"1\","
             "\"publisherbanned\":true}}}");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, req, &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_banned");

    g_net.status = 500;
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, req, &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_unavailable");
    g_net.status = 200;
    g_net.fail = true;
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, req, &e.r));
    EXPECT_EQ(e.r.status, 503);
    g_net.fail = false;

    /* Bad tickets never reach the network. */
    const u32 calls = g_net.calls;
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, "{\"ticket\":\"abc\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 400);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL,
                           "{\"ticket\":\"zz&key=x\"}", &e.r));
    EXPECT_EQ(e.r.status, 400);
    EXPECT_EQ(g_net.calls, calls);

    /* racer has Steam on but no app id: not configured. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/steam", NULL, req, &e.r));
    EXPECT_EQ(e.r.status, 503);
    env_close(&e);
}

TEST(backend_auth, steam_without_web_api_key_is_unavailable) {
    env e = {0};
    env_open(&e, false);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, "{\"ticket\":\"00ff\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_EQ(g_net.calls, 0u);
    env_close(&e);
}

/* ---------- Device ---------- */

TEST(backend_auth, device_challenge_is_single_use) {
    env e = {0};
    env_open(&e, true);
    device d;
    device_make(&d, 7);
    char body[512], ch[64], buf[64];
    device_body(&e, "cards", &d, true, body, sizeof body, ch);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");

    device_body(&e, "cards", &d, false, body, sizeof body, ch);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401); /* replay */

    /* An expired challenge is refused. */
    device_body(&e, "cards", &d, false, body, sizeof body, ch);
    g_net.now += 121;
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, "{\"public_key\":1}",
                           &e.r));
    EXPECT_EQ(e.r.status, 400);
    env_close(&e);
}

/* DENG-1148, DBE-R2: a device challenge is good only in the tenant that issued it, like the
 * Apple nonce (DENG-1006). A tenant purge drops the tenant's outstanding challenges. */
TEST(backend_auth, device_challenge_of_another_tenant_is_rejected) {
    env e = {0};
    env_open(&e, true);
    device d;
    device_make(&d, 9);
    char body[512], ch[64], buf[64];
    device_body(&e, "racer", &d, false, body, sizeof body, ch);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_credential");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/quiet/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    /* Refused elsewhere, the challenge is still good in racer, where it was issued. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401); /* and single use */

    /* The tenant purge deletes the tenant's challenges and leaves the others. */
    char other[512], ch2[64];
    device_body(&e, "racer", &d, false, body, sizeof body, ch);
    device_body(&e, "cards", &d, false, other, sizeof other, ch2);
    ASSERT_EQ(de__auth_tenant_purge(de_backend_server_db(e.srv), "racer", NULL), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/device", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device", NULL, other, &e.r));
    EXPECT_EQ(e.r.status, 200);
    env_close(&e);
}

/* ---------- Tenants and accounts (DBE-R2.AC5, AC6, AC4; DBE-R40; DBE-R42) ---------- */

TEST(backend_auth, provider_disabled_in_tenant_is_typed_error) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char buf[64];
    EXPECT_EQ(apple_sign_in(&e, "quiet", "q", NULL, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_disabled");
    EXPECT_TRUE(strstr(e.r.body, "\"details\":{\"provider\":\"apple\"}") != NULL);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/quiet/auth/steam", NULL, "{\"ticket\":\"00\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_TRUE(strstr(e.r.body, "\"provider\":\"steam\"") != NULL);
    EXPECT_EQ(g_net.calls, 0u);
    /* Turning a provider off later takes effect at once. */
    de_backend_auth_tenant_desc td = {0};
    td.tenant = "cards";
    td.providers = DE_BACKEND_AUTH_STEAM;
    ASSERT_EQ(de_backend_auth_set_tenant(e.auth, &td), DE_OK);
    device d;
    device_make(&d, 3);
    char ch[64];
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/device/challenge", NULL, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    (void)ch;
    env_close(&e);
}

TEST(backend_auth, same_credential_two_tenants_same_account) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    device d;
    device_make(&d, 9);
    ASSERT_EQ(device_sign_in(&e, "cards", &d, NULL, NULL), 200);
    const i64 a1 = at_int(e.r.body, "account_id");
    ASSERT_EQ(device_sign_in(&e, "quiet", &d, NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), a1);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":false") != NULL);
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.1", NULL, NULL), 200);
    const i64 a2 = at_int(e.r.body, "account_id");
    ASSERT_EQ(apple_sign_in(&e, "racer", "apple.1", NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), a2);
    EXPECT_NE(a1, a2);

    /* The account is recorded in both tenants. */
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e.srv),
                                    "SELECT COUNT(*) FROM account_tenant WHERE account_id = ?",
                                    &st),
              DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, a2), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), (i64)2);
    de_backend_stmt_finalize(st);
    env_close(&e);
}

TEST(backend_auth, device_linked_to_apple_keeps_account_everywhere) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    device d;
    device_make(&d, 11);
    char access[512], buf[64];
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, NULL), 200);
    const i64 acc = at_int(e.r.body, "account_id");

    /* Link Apple to the device account (account scope; cards' Apple config applies). */
    char body[2800];
    apple_link_body(&e, "cards", "apple.link", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access, body, &e.r));
    EXPECT_EQ(e.r.status, 201);
    apple_link_body(&e, "cards", "apple.link", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access, body, &e.r));
    EXPECT_EQ(e.r.status, 200); /* already linked */

    /* Apple sign-in in another tenant reaches the same account: its profile and history, which
     * hang off the account id, follow it. */
    ASSERT_EQ(apple_sign_in(&e, "racer", "apple.link", NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":false") != NULL);
    ASSERT_EQ(device_sign_in(&e, "quiet", &d, NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);

    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/credentials", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"provider\":\"device\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"provider\":\"apple\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "apple.link") == NULL); /* subjects are not listed */

    /* Another account cannot take the Apple credential without "merge" (DBE-R42.AC2). */
    device other;
    device_make(&other, 12);
    char access2[512];
    ASSERT_EQ(device_sign_in(&e, "cards", &other, access2, NULL), 200);
    apple_link_body(&e, "cards", "apple.link", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access2, body, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_STREQ(code_of(&e.r, buf), "credential_in_use");
    env_close(&e);
}

TEST(backend_auth, unlink_keeps_the_last_credential) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    device d;
    device_make(&d, 21);
    char access[512], buf[64], path[64];
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/credentials", access, NULL, &e.r));
    const i64 dev_id = at_int(e.r.body, "id");
    snprintf(path, sizeof path, "/v1/account/credentials/%lld", (long long)dev_id);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_STREQ(code_of(&e.r, buf), "last_credential");

    char body[2800];
    apple_link_body(&e, "cards", "apple.u", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access, body, &e.r));
    ASSERT_EQ(e.r.status, 201);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account/credentials/abc", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    /* The device key now makes a new account. */
    ASSERT_EQ(device_sign_in(&e, "cards", &d, NULL, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":true") != NULL);
    env_close(&e);
}

static i64 db_count(env *e, const char *sql, i64 a) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv), sql, &st), DE_OK);
    if (a)
        ASSERT_EQ(de_backend_stmt_bind_i64(st, 1, a), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = row ? de_backend_stmt_column_i64(st, 0) : -1;
    de_backend_stmt_finalize(st);
    return n;
}

static void steam_reply(const char *steamid) {
    snprintf(g_net.body, sizeof g_net.body,
             "{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":\"%s\","
             "\"ownersteamid\":\"%s\",\"vacbanned\":false,\"publisherbanned\":false}}}",
             steamid, steamid);
}

TEST(backend_auth, steam_linked_to_apple_is_one_account_in_every_tenant) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char access[512], racer[512], buf[64];
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.s", access, NULL), 200);
    const i64 acc = at_int(e.r.body, "account_id");
    /* DBE-R42.AC1: link Steam, then either credential signs in to the same account. */
    steam_reply("76561197960287931");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", access,
                           "{\"provider\":\"steam\",\"ticket\":\"14000000ABCDEF\"}", &e.r));
    ASSERT_EQ(e.r.status, 201);
    EXPECT_STREQ(at_str(e.r.body, "provider", buf, sizeof buf), "steam");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL,
                           "{\"ticket\":\"14000000ABCDEF\"}", &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.s", NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    /* DBE-R40.AC1: the same Apple ID in tenant B gives the same account in the token claims. */
    ASSERT_EQ(apple_sign_in(&e, "racer", "apple.s", racer, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/racer/auth/session", racer, NULL, &e.r));
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc);
    EXPECT_STREQ(at_str(e.r.body, "tenant", buf, sizeof buf), "racer");
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM account", 0), (i64)1);
    env_close(&e);
}

TEST(backend_auth, provider_not_accepted_refuses_an_existing_account) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char buf[64];
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.q", NULL, NULL), 200);
    const i64 acc = at_int(e.r.body, "account_id");
    /* DBE-R40.AC4: "quiet" takes device credentials only. */
    EXPECT_EQ(apple_sign_in(&e, "quiet", "apple.q", NULL, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_disabled");
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM account", 0), (i64)1);
    EXPECT_EQ(db_count(&e,
                       "SELECT COUNT(*) FROM account_tenant WHERE account_id = ?1"
                       " AND tenant = 'quiet'",
                       acc),
              (i64)0);
    env_close(&e);
}

TEST(backend_auth, refused_link_changes_nothing_and_every_change_is_audited) {
    env e = {0};
    env_open(&e, true);
    set_keys(&e, "TESTKID1");
    char a1[512], a2[512], buf[64], path[64];
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.owner", a1, NULL), 200);
    const i64 acc1 = at_int(e.r.body, "account_id");
    device d;
    device_make(&d, 31);
    ASSERT_EQ(device_sign_in(&e, "racer", &d, a2, NULL), 200);
    const i64 acc2 = at_int(e.r.body, "account_id");
    ASSERT_NE(acc1, acc2);
    const i64 audits = db_count(&e, "SELECT COUNT(*) FROM auth_audit", 0);
    const i64 logs = db_count(&e, "SELECT COUNT(*) FROM audit_log", 0);

    /* DBE-R42.AC2: the Apple credential of account 1, linked from account 2 without "merge". */
    char body[2800];
    apple_link_body(&e, "racer", "apple.owner", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", a2, body, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_STREQ(code_of(&e.r, buf), "credential_in_use");
    EXPECT_TRUE(strstr(e.r.body, "\"merge_possible\":true") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"conflicts\":[]") != NULL); /* cards vs racer */
    apple_link_body(&e, "racer", "apple.owner", ",\"merge\":false", body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", a2, body, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM account_credential WHERE account_id = ?1", acc1),
              (i64)1);
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM account_credential WHERE account_id = ?1", acc2),
              (i64)1);
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM account WHERE merged_into IS NOT NULL", 0),
              (i64)0);
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM auth_audit", 0), audits);
    EXPECT_EQ(db_count(&e, "SELECT COUNT(*) FROM audit_log", 0), logs);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", a1, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_EQ(apple_sign_in(&e, "cards", "apple.owner", NULL, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), acc1);

    /* DBE-R42.AC4: a link and an unlink each write an auth record and an audit-log record. */
    apple_link_body(&e, "racer", "apple.two", NULL, body, sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/account/credentials", a2, body, &e.r));
    ASSERT_EQ(e.r.status, 201);
    snprintf(path, sizeof path, "/v1/account/credentials/%lld", (long long)at_int(e.r.body, "id"));
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, a2, NULL, &e.r));
    ASSERT_EQ(e.r.status, 204);
    EXPECT_EQ(db_count(&e,
                       "SELECT COUNT(*) FROM auth_audit WHERE account_id = ?1"
                       " AND event IN ('link', 'unlink') AND provider = 'apple'",
                       acc2),
              (i64)2);
    EXPECT_EQ(db_count(&e,
                       "SELECT COUNT(*) FROM audit_log WHERE actor = ?1"
                       " AND action IN ('auth:link', 'auth:unlink')",
                       acc2),
              (i64)2);
    env_close(&e);
}

/* ---------- Tokens (DBE-R29, DBE §8) ---------- */

TEST(backend_auth, refresh_rotates_and_reuse_revokes_family) {
    env e = {0};
    env_open(&e, true);
    device d;
    device_make(&d, 31);
    char access[512], refresh[128], body[256], buf[64];
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, refresh), 200);
    EXPECT_EQ(strncmp(refresh, "der1_", 5), 0);

    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", refresh);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL, body, &e.r));
    ASSERT_EQ(e.r.status, 200);
    char access2[512], refresh2[128];
    at_str(e.r.body, "access_token", access2, sizeof access2);
    at_str(e.r.body, "refresh_token", refresh2, sizeof refresh2);
    EXPECT_FALSE(strcmp(refresh, refresh2) == 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access2, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);

    /* The old refresh token again: reuse, the family is revoked. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "refresh_token_reused");
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", refresh2);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "token_revoked");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access2, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "token_revoked");

    /* A fresh sign-in still works (a new family). */
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, refresh), 200);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL,
                           "{\"refresh_token\":\"der1_unknown\"}", &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_refresh_token");
    /* A refresh token is bound to its tenant. */
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", refresh);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/racer/auth/refresh", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 403 /* DBE-R10.AC2 */);
    EXPECT_STREQ(code_of(&e.r, buf), "tenant_mismatch");
    /* After 30 days it is expired. */
    g_net.now += 2592000;
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/refresh", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_refresh_token");
    env_close(&e);
}

TEST(backend_auth, access_token_scope_expiry_and_logout) {
    env e = {0};
    env_open(&e, true);
    device d;
    device_make(&d, 41);
    char access[512], buf[64];
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, NULL), 200);

    /* One tenant per access token; account routes accept any tenant's token. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/racer/auth/session", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403 /* DBE-R10.AC2 */);
    EXPECT_STREQ(code_of(&e.r, buf), "tenant_mismatch");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/credentials", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);

    /* Missing, malformed and tampered tokens. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", NULL, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "unauthenticated");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", "dea1.k1.x.y", NULL, &e.r));
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_access_token");
    char bad[512];
    snprintf(bad, sizeof bad, "%s", access);
    char *p = strchr(bad + 8, '.') - 3;
    *p = *p == 'A' ? 'B' : 'A';
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", bad, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_access_token");

    /* Admin routes stay closed. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/anything", access, NULL, &e.r));
    EXPECT_NE(e.r.status, 200);

    /* Expiry after 15 minutes. */
    g_net.now += 900;
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
    EXPECT_STREQ(code_of(&e.r, buf), "token_expired");

    /* Logout revokes the family. */
    ASSERT_EQ(device_sign_in(&e, "cards", &d, access, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/logout", access, "{}", &e.r));
    EXPECT_EQ(e.r.status, 204);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/cards/auth/session", access, NULL, &e.r));
    EXPECT_STREQ(code_of(&e.r, buf), "token_revoked");
    env_close(&e);
}

TEST(backend_auth, token_of_another_deployment_is_refused) {
    env a = {0}, b = {0};
    env_open(&a, true);
    device d;
    device_make(&d, 51);
    char access[512], buf[64];
    ASSERT_EQ(device_sign_in(&a, "cards", &d, access, NULL), 200);
    const char *dep_a = de_backend_auth_deployment_id(a.auth);
    EXPECT_EQ(strlen(dep_a), (size_t)32);
    /* Same signing key, different deployment database. */
    de_backend_server *srv_a = a.srv;
    de_backend_auth *auth_a = a.auth;
    env_open(&b, true);
    EXPECT_FALSE(strcmp(dep_a, de_backend_auth_deployment_id(b.auth)) == 0);
    ASSERT_TRUE(at_request(b.srv, "GET", "/v1/cards/auth/session", access, NULL, &b.r));
    EXPECT_EQ(b.r.status, 401);
    EXPECT_STREQ(code_of(&b.r, buf), "invalid_access_token");
    env_close(&b);
    a.srv = srv_a;
    a.auth = auth_a;
    env_close(&a);
}

TEST(backend_auth, deployment_id_survives_restart) {
    /* In the working directory (the build tree under CTest); removed at both ends. */
    const char *path = "de_backend_auth_restart_test.db";
    remove(path);
    char first[40] = {0};
    for (int round = 0; round < 2; ++round) {
        de_backend_server_desc d = {0};
        d.db_path = path;
        de_backend_server *srv = NULL;
        ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
        const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
        de_backend_auth_desc ad = {0};
        ad.keys = &key;
        ad.key_count = 1;
        de_backend_auth *auth = NULL;
        ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
        if (round == 0)
            snprintf(first, sizeof first, "%s", de_backend_auth_deployment_id(auth));
        else
            EXPECT_STREQ(de_backend_auth_deployment_id(auth), first);
        de_backend_auth_destroy(auth);
        de_backend_server_destroy(srv);
    }
    remove(path);
}

TEST(backend_auth, create_validates) {
    de_backend_server_desc d = {0};
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    de_backend_auth *auth = NULL;
    de_backend_auth_desc ad = {0};
    EXPECT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    const u8 short_secret[16] = {0};
    de_backend_signing_key key = {"k1", short_secret, sizeof short_secret};
    ad.keys = &key;
    ad.key_count = 1;
    EXPECT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    key.secret = k_secret;
    key.secret_len = sizeof k_secret;
    key.kid = "bad kid";
    EXPECT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    key.kid = "k1";
    ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
    de_backend_auth *second = NULL;
    EXPECT_NE(de_backend_auth_create(srv, &ad, &second), DE_OK); /* one hook per server */
    de_error_clear();
    EXPECT_EQ(de_backend_auth_set_apple_keys(auth, DE_STR("{\"keys\":[]}")), DE_ERR_PARSE);
    de_error_clear();
    de_backend_auth_tenant_desc td = {0};
    td.tenant = "cards";
    td.providers = 1u << 7;
    EXPECT_EQ(de_backend_auth_set_tenant(auth, &td), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_auth_destroy(auth);
    de_backend_server_destroy(srv);
}

/* ---------- Parsers ---------- */

TEST(backend_auth, jwks_parser_keeps_only_rs256_signing_keys) {
    de__barena ar;
    de__barena_init(&ar, de_heap_allocator(), 1u << 20, de__backend_tag());
    static de__apple_key keys[DE__APPLE_KEYS_MAX];
    char jwks[4096];
    snprintf(jwks, sizeof jwks,
             "{\"keys\":[{\"kty\":\"EC\",\"kid\":\"e\",\"crv\":\"P-256\"},"
             "{\"kty\":\"RSA\",\"kid\":\"enc\",\"use\":\"enc\",\"n\":\"%s\",\"e\":\"AQAB\"},"
             "{\"kty\":\"RSA\",\"kid\":\"small\",\"n\":\"AQAB\",\"e\":\"AQAB\"},"
             "{\"kty\":\"RSA\",\"kid\":\"ps\",\"alg\":\"PS256\",\"n\":\"%s\",\"e\":\"AQAB\"},"
             "{\"kty\":\"RSA\",\"kid\":\"good\",\"n\":\"%s\",\"e\":\"AQAB\"}]}",
             BT_RSA_N_B64, BT_RSA_N_B64, BT_RSA_N_B64);
    u32 count = 0;
    ASSERT_EQ(de__auth_parse_jwks(&ar, de_str_from_cstr(jwks), keys, DE__APPLE_KEYS_MAX, &count),
              DE_OK);
    ASSERT_EQ(count, 1u);
    EXPECT_STREQ(keys[0].kid, "good");
    EXPECT_EQ(keys[0].n_len, 256u);
    EXPECT_MEMEQ(keys[0].n, at_rsa_key()->n, 256);
    EXPECT_EQ(de__auth_parse_jwks(&ar, DE_STR("[]"), keys, 4, &count), DE_ERR_PARSE);
    EXPECT_EQ(de__auth_parse_jwks(&ar, DE_STR("{\"keys\":1"), keys, 4, &count), DE_ERR_PARSE);
    de__barena_reset(&ar);
}

TEST(backend_auth, steam_reply_parser) {
    de__barena ar;
    de__barena_init(&ar, de_heap_allocator(), 1u << 20, de__backend_tag());
    char id[24];
    bool banned = true;
    EXPECT_TRUE(de__auth_parse_steam_reply(
                    &ar,
                    DE_STR("{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":"
                           "\"76561197960287930\",\"publisherbanned\":false}}}"),
                    id, &banned) == NULL);
    EXPECT_STREQ(id, "76561197960287930");
    EXPECT_FALSE(banned);
    EXPECT_TRUE(de__auth_parse_steam_reply(
                    &ar, DE_STR("{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":\"7a\"}}}"),
                    id, &banned) != NULL);
    EXPECT_TRUE(de__auth_parse_steam_reply(
                    &ar, DE_STR("{\"response\":{\"params\":{\"result\":\"NO\",\"steamid\":\"7\"}}}"),
                    id, &banned) != NULL);
    EXPECT_TRUE(de__auth_parse_steam_reply(&ar, DE_STR("nope"), id, &banned) != NULL);
    /* A SteamID64 is a u64: the largest value passes, one above it is refused (DENG-941). */
    EXPECT_TRUE(de__auth_parse_steam_reply(
                    &ar,
                    DE_STR("{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":"
                           "\"18446744073709551615\"}}}"),
                    id, &banned) == NULL);
    EXPECT_STREQ(id, "18446744073709551615");
    EXPECT_TRUE(de__auth_parse_steam_reply(
                    &ar,
                    DE_STR("{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":"
                           "\"18446744073709551616\"}}}"),
                    id, &banned) != NULL);
    de__barena_reset(&ar);
}

/* ---------- Async provider fetches (DENG-1005, DBE-R2) ----------
 * A gated fake: each call counts itself, then blocks until the test opens the gate. It runs on
 * an auth worker thread, so it reads and writes only the gate, under the gate's mutex. */

typedef struct gate {
    de_mutex m;
    de_cond c;
    bool open;
    u32 calls;
    u16 status;
    bool fail;
    char body[8192];
} gate;

static de_result gated_fetch(const char *url, char *body, size_t cap, size_t *len, u16 *status,
                             void *user) {
    (void)url;
    gate *g = (gate *)user;
    de_mutex_lock(&g->m);
    g->calls++;
    de_cond_broadcast(&g->c);
    while (!g->open)
        de_cond_wait(&g->c, &g->m);
    const bool fail = g->fail;
    const size_t n = strlen(g->body);
    if (!fail && n <= cap) {
        memcpy(body, g->body, n);
        *len = n;
        *status = g->status;
    }
    de_mutex_unlock(&g->m);
    if (fail || n > cap)
        return DE_FAIL(DE_ERR_NETWORK, "gated fetch: down");
    return DE_OK;
}

static void gate_init(gate *g) {
    memset(g, 0, sizeof *g);
    de_mutex_init(&g->m);
    de_cond_init(&g->c);
    g->status = 200;
}

static void gate_destroy(gate *g) {
    de_cond_destroy(&g->c);
    de_mutex_destroy(&g->m);
}

static u32 gate_calls(gate *g) {
    de_mutex_lock(&g->m);
    const u32 n = g->calls;
    de_mutex_unlock(&g->m);
    return n;
}

/* Waits (up to 3 s) until the fake has been called `n` times. */
static bool gate_wait_calls(gate *g, u32 n) {
    bool ok;
    de_mutex_lock(&g->m);
    for (u32 i = 0; g->calls < n && i < 300; ++i)
        (void)de_cond_wait_timeout(&g->c, &g->m, 10u * 1000000u);
    ok = g->calls >= n;
    de_mutex_unlock(&g->m);
    return ok;
}

static void gate_open(gate *g, const char *body, u16 status, bool fail) {
    de_mutex_lock(&g->m);
    if (body)
        snprintf(g->body, sizeof g->body, "%s", body);
    g->status = status;
    g->fail = fail;
    g->open = true;
    de_cond_broadcast(&g->c);
    de_mutex_unlock(&g->m);
}

/* Sends a POST on an open connection (the response is read later). */
static bool send_post(env *e, bt_conn *c, const char *path, const char *json) {
    char req[4096];
    snprintf(req, sizeof req,
             "POST %s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
             "Content-Length: %zu\r\n\r\n%s",
             path, strlen(json), json);
    return bt_send_cstr(e->srv, c, req);
}

static const char *k_steam_ok = "{\"response\":{\"params\":{\"result\":\"OK\",\"steamid\":"
                                "\"76561197960287930\",\"publisherbanned\":false}}}";

TEST(backend_auth, apple_fetch_does_not_block_other_requests) {
    gate g;
    gate_init(&g);
    env e = {0};
    env_open_with(&e, true, gated_fetch, &g, 0);
    char body[2600];
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "s", body,
                     sizeof body);
    bt_conn a;
    ASSERT_TRUE(bt_open(e.srv, &a));
    ASSERT_TRUE(send_post(&e, &a, "/v1/cards/auth/apple", body));
    bt_resp r;
    EXPECT_FALSE(bt_read(e.srv, &a, &r, 40)); /* parked on the JWKS fetch */
    ASSERT_TRUE(gate_wait_calls(&g, 1));
    /* The fetch is blocked in the fake: the poll thread still answers other requests. */
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_health", NULL, "", &e.r));
        EXPECT_EQ(e.r.status, 200);
    }
    char nonce[64];
    apple_nonce(&e, "cards", nonce); /* another auth route also answers */
    EXPECT_TRUE(nonce[0] != 0);
    char jwks[2048];
    at_jwks("TESTKID1", jwks, sizeof jwks);
    gate_open(&g, jwks, 200, false);
    ASSERT_TRUE(bt_read(e.srv, &a, &r, 3000));
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(gate_calls(&g), 1u);
    bt_close(&a);
    env_close(&e);
    gate_destroy(&g);
}

TEST(backend_auth, concurrent_requests_share_one_fetch) {
    gate g;
    gate_init(&g);
    env e = {0};
    env_open_with(&e, true, gated_fetch, &g, 0);
    char b1[2600], b2[2600];
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "s1", b1, sizeof b1);
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "s2", b2, sizeof b2);
    bt_conn c1, c2, c3, c4;
    bt_resp r;
    ASSERT_TRUE(bt_open(e.srv, &c1) && bt_open(e.srv, &c2));
    ASSERT_TRUE(send_post(&e, &c1, "/v1/cards/auth/apple", b1));
    EXPECT_FALSE(bt_read(e.srv, &c1, &r, 30));
    ASSERT_TRUE(send_post(&e, &c2, "/v1/cards/auth/apple", b2));
    EXPECT_FALSE(bt_read(e.srv, &c2, &r, 30));
    /* The same Steam ticket twice: one Web API call. */
    ASSERT_TRUE(bt_open(e.srv, &c3) && bt_open(e.srv, &c4));
    ASSERT_TRUE(send_post(&e, &c3, "/v1/cards/auth/steam", "{\"ticket\":\"00ff\"}"));
    EXPECT_FALSE(bt_read(e.srv, &c3, &r, 30));
    ASSERT_TRUE(send_post(&e, &c4, "/v1/cards/auth/steam", "{\"ticket\":\"00ff\"}"));
    EXPECT_FALSE(bt_read(e.srv, &c4, &r, 30));
    ASSERT_TRUE(gate_wait_calls(&g, 2));
    /* One body serves both providers: the JWKS parser and the Steam parser each read theirs. */
    char both[4096], jwks[2048];
    at_jwks("TESTKID1", jwks, sizeof jwks);
    snprintf(both, sizeof both, "%s", jwks);
    gate_open(&g, both, 200, false);
    ASSERT_TRUE(bt_read(e.srv, &c1, &r, 3000));
    EXPECT_EQ(r.status, 200);
    ASSERT_TRUE(bt_read(e.srv, &c2, &r, 3000));
    EXPECT_EQ(r.status, 200);
    ASSERT_TRUE(bt_read(e.srv, &c3, &r, 3000));
    EXPECT_EQ(r.status, 401); /* a JWKS is not a Steam reply; both waiters get the same answer */
    ASSERT_TRUE(bt_read(e.srv, &c4, &r, 3000));
    EXPECT_EQ(r.status, 401);
    EXPECT_EQ(gate_calls(&g), 2u); /* one JWKS fetch and one Steam call */
    bt_close(&c1);
    bt_close(&c2);
    bt_close(&c3);
    bt_close(&c4);
    env_close(&e);
    gate_destroy(&g);
}

TEST(backend_auth, fetch_failure_and_timeout_are_typed_errors) {
    gate g;
    gate_init(&g);
    env e = {0};
    env_open_with(&e, true, gated_fetch, &g, 150);
    char body[2600], buf[64];
    /* Failure: the fetch returns an error. */
    gate_open(&g, "", 200, true);
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "s", body,
                     sizeof body);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_unavailable");
    EXPECT_TRUE(strstr(e.r.body, "not available") != NULL);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, "{\"ticket\":\"00ff\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_TRUE(strstr(e.r.body, "did not answer") != NULL);
    gate_open(&g, k_steam_ok, 500, false);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, "{\"ticket\":\"00ff\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_unavailable");
    EXPECT_EQ(gate_calls(&g), 3u);

    /* Timeout: the fetch hangs past fetch_timeout_ms (150 ms). */
    de_mutex_lock(&g.m);
    g.open = false;
    de_mutex_unlock(&g.m);
    g_net.now += 61; /* past the JWKS retry throttle */
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", g_net.now + 600, "s", body,
                     sizeof body);
    const u64 t0 = de_time_now_ns();
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "provider_unavailable");
    EXPECT_TRUE(strstr(e.r.body, "did not arrive in time") != NULL);
    EXPECT_GE(de_time_now_ns() - t0, (u64)140 * 1000000u);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, "{\"ticket\":\"00ee\"}",
                           &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_TRUE(strstr(e.r.body, "did not answer in time") != NULL);

    /* The late JWKS still fills the cache: the next sign-in needs no fetch. */
    char jwks[2048];
    at_jwks("TESTKID1", jwks, sizeof jwks);
    gate_open(&g, jwks, 200, false);
    const u32 calls = gate_calls(&g);
    bool ok = false;
    for (int i = 0; i < 100 && !ok; ++i) {
        apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", g_net.now + 600, "s", body,
                         sizeof body);
        ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/apple", NULL, body, &e.r));
        ok = e.r.status == 200;
        if (!ok)
            de_sleep_ns(10u * 1000000u);
    }
    EXPECT_TRUE(ok);
    EXPECT_EQ(gate_calls(&g), calls);
    env_close(&e);
    gate_destroy(&g);
}

static i32 open_gate_later(void *user) {
    de_sleep_ns(100u * 1000000u);
    gate_open((gate *)user, "", 200, true);
    return 0;
}

TEST(backend_auth, destroy_with_fetches_in_progress_is_clean) {
    gate g;
    gate_init(&g);
    env e = {0};
    env_open_with(&e, true, gated_fetch, &g, 0);
    char body[2600], buf[64];
    apple_fresh_body(&e, "cards", "TESTKID1", "com.example.game", T0 + 600, "s", body,
                     sizeof body);
    bt_conn a, b, c;
    bt_resp r;
    ASSERT_TRUE(bt_open(e.srv, &a) && bt_open(e.srv, &b) && bt_open(e.srv, &c));
    ASSERT_TRUE(send_post(&e, &a, "/v1/cards/auth/apple", body));
    EXPECT_FALSE(bt_read(e.srv, &a, &r, 30));
    ASSERT_TRUE(send_post(&e, &b, "/v1/cards/auth/steam", "{\"ticket\":\"00ff\"}"));
    EXPECT_FALSE(bt_read(e.srv, &b, &r, 30));
    ASSERT_TRUE(send_post(&e, &c, "/v1/cards/auth/steam", "{\"ticket\":\"0a0b\"}"));
    EXPECT_FALSE(bt_read(e.srv, &c, &r, 30));
    ASSERT_TRUE(gate_wait_calls(&g, 3)); /* three fetches blocked in the fake */
    /* Destroy waits for the fetches in progress; a helper thread lets them return. */
    de_thread *t = NULL;
    ASSERT_EQ(de_thread_create(open_gate_later, &g, "gate", DE_THREAD_NORMAL, 0, &t), DE_OK);
    de_backend_auth_destroy(e.auth);
    e.auth = NULL;
    (void)de_thread_join(t);
    /* Every parked request was answered before the auth module went away. */
    bt_conn *cs[3] = {&a, &b, &c};
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(bt_read(e.srv, cs[i], &r, 3000));
        EXPECT_EQ(r.status, 503);
        EXPECT_STREQ(code_of(&r, buf), "provider_unavailable");
        bt_close(cs[i]);
    }
    de_backend_server_destroy(e.srv);
    gate_destroy(&g);
}

TEST(backend_auth, destroy_with_a_fetch_queued_and_no_waiter_is_clean) {
    gate g;
    gate_init(&g);
    env e = {0};
    env_open_with(&e, true, gated_fetch, &g, 50);
    /* Five Steam calls (more than the 4 workers), each timed out: the jobs outlive their
     * requests, one stays queued, and destroy frees them all. */
    char req[64];
    for (int i = 0; i < 5; ++i) {
        snprintf(req, sizeof req, "{\"ticket\":\"%02x\"}", i);
        ASSERT_TRUE(at_request(e.srv, "POST", "/v1/cards/auth/steam", NULL, req, &e.r));
        EXPECT_EQ(e.r.status, 503);
    }
    ASSERT_TRUE(gate_wait_calls(&g, 4));
    de_thread *t = NULL;
    ASSERT_EQ(de_thread_create(open_gate_later, &g, "gate", DE_THREAD_NORMAL, 0, &t), DE_OK);
    env_close(&e);
    (void)de_thread_join(t);
    EXPECT_LE(gate_calls(&g), 5u);
    gate_destroy(&g);
}
