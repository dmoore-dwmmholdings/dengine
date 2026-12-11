/* de_backend content, publishing and moderation over a loopback socket (DENG-951, Disegno DBE-R5,
 * DBE-R6, DBE-R8, DBE-R9). Sign-ins use the device provider; the clock is fixed.
 *
 * DBE-R5.AC1 versions_are_immutable           DBE-R5.AC2 pinned_version_is_not_collected
 * DBE-R6.AC1 link_shared_never_listed         DBE-R6.AC2 review_result_is_pending_not_public
 * DBE-R6.AC3 deny_returns_reasons             DBE-R8.AC1 one_rating_per_account
 * DBE-R8.AC2 report_creates_queue_entry       DBE-R9.AC1 takedown_answers_451_at_once
 * DBE-R9.AC2 queue_needs_moderator_of_tenant  DBE-R9.AC3 every_action_is_audited
 * DBE-R9.AC4 tenant_ban_is_scoped             also: route audit, tenant isolation, config.
 * DBE-R45.AC1 ban_details_name_tenant_scope   DBE-R45.AC2 deployment_ban_closes_every_tenant
 * DBE-R45.AC3 deployment_ban_needs_operator   DBE-R45.AC4 banned_account_exports_and_deletes
 * DBE-R45.AC5 ban_stops_at_expiry (DENG-994).
 * DBE-R4.AC1 upload_resumes_after_interrupt   DBE-R4.AC2 limits_reject_before_storage
 * DBE-R4.AC3 validator_gates_upload           DBE-R4 blobs_are_content_addressed (DENG-991). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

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

/* ---------- hooks ---------- */

static de_backend_hook_result g_publish = DE_BACKEND_HOOK_ALLOW;
static de_backend_hook_result g_validate = DE_BACKEND_HOOK_ALLOW;
static de_backend_hook_result g_eligible = DE_BACKEND_HOOK_ALLOW;
static i64 g_publish_calls;

static de_backend_hook_result h_validate(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)user;
    if (x->data.len >= 3 && memcmp(x->data.ptr, "bad", 3) == 0) {
        de_backend_hook_reason(r, "the level has no exit");
        return DE_BACKEND_HOOK_DENY;
    }
    return g_validate;
}

static de_backend_hook_result h_publish(const de_backend_content_ctx *x,
                                        de_backend_hook_reasons *r, void *user) {
    (void)x, (void)user;
    ++g_publish_calls;
    if (g_publish == DE_BACKEND_HOOK_DENY) {
        de_backend_hook_reason(r, "name_reserved");
        de_backend_hook_reason(r, "needs \"two\" players");
    }
    return g_publish;
}

static de_backend_hook_result h_filter(const de_backend_content_ctx *x,
                                       de_backend_hook_reasons *r, void *user) {
    (void)user;
    if (strstr(x->text.ptr ? x->text.ptr : "", "rude")) {
        de_backend_hook_reason(r, "language");
        return DE_BACKEND_HOOK_DENY;
    }
    return DE_BACKEND_HOOK_ALLOW;
}

static de_backend_hook_result h_eligible(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)x, (void)user;
    if (g_eligible == DE_BACKEND_HOOK_DENY)
        de_backend_hook_reason(r, "play it first");
    return g_eligible;
}

/* ---------- the environment ---------- */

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
    bt_resp r;
    device owner_dev, player_dev, mod_dev;
    char owner[512], player[512], mod[512];
    i64 owner_acc, player_acc, mod_acc;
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

/* `revision` only labels failures: the config schema version is always 1. */
static de_result apply_config(env *e, const char *id, int revision, const char *content,
                              char *errors, size_t cap) {
    char cfg[1024];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}%s%s}", id,
             content ? ",\"content\":" : "", content ? content : "");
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
        fprintf(stderr, "config %s #%d refused: %.*s\n", id, revision, (int)text.len, text.ptr);
    }
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    g_now = T0;
    g_publish = DE_BACKEND_HOOK_ALLOW;
    g_validate = DE_BACKEND_HOOK_ALLOW;
    g_eligible = DE_BACKEND_HOOK_ALLOW;
    g_publish_calls = 0;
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
    ASSERT_EQ(de_backend_content_create(e->srv, &cd, &e->ct), DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "pf.level";
    level.validate = h_validate;
    level.publish = h_publish;
    level.text_filter = h_filter;
    level.rate_eligible = h_eligible;
    level.max_version_bytes = 64;
    ASSERT_EQ(de_backend_content_register_type(e->ct, &level), DE_OK);
    EXPECT_EQ(de_backend_content_register_type(e->ct, &level), DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    de_backend_content_type_desc skin = {0};
    skin.id = "pf.skin";
    skin.tenant = "beta";
    ASSERT_EQ(de_backend_content_register_type(e->ct, &skin), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, "alpha", 1, NULL, NULL, 0), DE_OK);
    ASSERT_EQ(apply_config(e, "beta", 1, NULL, NULL, 0), DE_OK);
    device_make(&e->owner_dev, 11);
    device_make(&e->player_dev, 22);
    device_make(&e->mod_dev, 33);
    ASSERT_EQ(sign_in(e, "alpha", &e->owner_dev, e->owner, &e->owner_acc), 200);
    ASSERT_EQ(sign_in(e, "alpha", &e->player_dev, e->player, &e->player_acc), 200);
    ASSERT_EQ(sign_in(e, "alpha", &e->mod_dev, e->mod, &e->mod_acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e->tc, "alpha", e->mod_acc, DE_BACKEND_ROLE_MODERATOR),
              DE_OK);
}

static void env_close(env *e) {
    de_backend_content_destroy(e->ct);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
}

/* Sends `method /v1/alpha/<path>`; returns the status. */
static int req(env *e, const char *method, const char *path, const char *token, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/alpha/%s", path);
    ASSERT_TRUE(at_request(e->srv, method, full, token, json, &e->r));
    return e->r.status;
}

static int reqf(env *e, const char *method, const char *token, const char *json, const char *fmt,
                i64 a, i64 b) {
    char path[192];
    snprintf(path, sizeof path, fmt, (long long)a, (long long)b);
    return req(e, method, path, token, json);
}

/* A new item of the owner's with one version per `data` (base64url) entry. */
static i64 make_item(env *e, const char *const *data, u32 n) {
    ASSERT_EQ(req(e, "POST", "items", e->owner,
                  "{\"type\":\"pf.level\",\"title\":\"Cave\",\"tags\":[\"hard\",\"co-op\"]}"),
              201);
    const i64 id = at_int(e->r.body, "id");
    for (u32 i = 0; i < n; ++i) {
        char body[256];
        snprintf(body, sizeof body, "{\"data\":\"%s\",\"changelog\":\"v%u\"}", data[i], i + 1);
        ASSERT_EQ(reqf(e, "POST", e->owner, body, "items/%lld/versions", id, 0), 201);
        EXPECT_EQ(at_int(e->r.body, "version"), (i64)i + 1);
    }
    return id;
}

static int publish(env *e, i64 id, const char *state) {
    char body[64];
    snprintf(body, sizeof body, "{\"state\":\"%s\"}", state);
    return reqf(e, "POST", e->owner, body, "items/%lld/publish", id, 0);
}

static bool listed(env *e, i64 id) {
    ASSERT_EQ(req(e, "GET", "items?limit=100", e->player, NULL), 200);
    char needle[48];
    snprintf(needle, sizeof needle, "\"id\":%lld,", (long long)id);
    return strstr(e->r.body, needle) != NULL;
}

/* "YWFh" = "aaa", "YmJi" = "bbb", "Y2Nj" = "ccc", "YmFk" = "bad". */
static const char *const k_three[] = {"YWFh", "YmJi", "Y2Nj"};

/* ---------- general ---------- */

TEST(backend_content, route_audit_clean) {
    env e;
    env_open(&e);
    EXPECT_EQ(de_backend_server_audit_routes(e.srv, NULL, NULL), 0u);
    env_close(&e);
}

TEST(backend_content, listing_names) {
    EXPECT_STREQ(de_backend_listing_name(DE_BACKEND_LISTING_PUBLIC), "public");
    EXPECT_STREQ(de_backend_listing_name(DE_BACKEND_LISTING_TAKEN_DOWN), "taken_down");
    EXPECT_STREQ(de_backend_listing_name(DE_BACKEND_LISTING_COUNT_), "");
}

TEST(backend_content, other_tenant_cannot_see_item) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    char tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &e.player_dev, tok, NULL), 200);
    char path[96];
    snprintf(path, sizeof path, "/v1/beta/items/%lld", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "GET", path, tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    /* A type registered for beta only is unknown in alpha. */
    EXPECT_EQ(req(&e, "POST", "items", e.owner, "{\"type\":\"pf.skin\",\"title\":\"x\"}"), 422);
    env_close(&e);
}

TEST(backend_content, owner_only_changes_and_size_limit) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    char code[64];
    EXPECT_EQ(reqf(&e, "PATCH", e.player, "{\"title\":\"Mine\"}", "items/%lld", id, 0), 403);
    EXPECT_EQ(reqf(&e, "PATCH", e.owner, "{\"title\":\"Deep cave\"}", "items/%lld", id, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "Deep cave") != NULL);
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"data\":\"YWFh\"}", "items/%lld/versions", id, 0), 403);
    /* 65 bytes: over the type's 64-byte limit. */
    char qs[88], big[256];
    memset(qs, 'Q', 87);
    qs[87] = '\0';
    snprintf(big, sizeof big, "{\"data\":\"%s\"}", qs);
    EXPECT_EQ(reqf(&e, "POST", e.owner, big, "items/%lld/versions", id, 0), 413);
    EXPECT_STREQ(code_of(&e.r, code), "version_too_large");
    /* The validator's refusal carries its reasons. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YmFk\"}", "items/%lld/versions", id, 0), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_content");
    EXPECT_TRUE(strstr(e.r.body, "the level has no exit") != NULL);
    g_validate = DE_BACKEND_HOOK_ERROR;
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWFh\"}", "items/%lld/versions", id, 0), 503);
    EXPECT_STREQ(code_of(&e.r, code), "hook_failed");
    env_close(&e);
}

/* ---------- DBE-R5 ---------- */

TEST(backend_content, versions_are_immutable) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    char hash1[80], data[64];
    ASSERT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/1", id, 0), 200);
    at_str(e.r.body, "hash", hash1, sizeof hash1);
    EXPECT_EQ(strlen(hash1), 64u);
    /* Publishing new versions never changes the bytes of the earlier one. */
    ASSERT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YmJi\"}", "items/%lld/versions", id, 0), 201);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"Y2Nj\"}", "items/%lld/versions", id, 0), 201);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/1", id, 0), 200);
    char hash1b[80];
    EXPECT_STREQ(at_str(e.r.body, "hash", hash1b, sizeof hash1b), hash1);
    EXPECT_STREQ(at_str(e.r.body, "data", data, sizeof data), "YWFh");
    /* Others get the listed version (2) for "latest"; the owner gets the newest (3). */
    ASSERT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/latest", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "data", data, sizeof data), "YmJi");
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/latest", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "data", data, sizeof data), "Y2Nj");
    /* Version 3 was never published: others cannot read it. */
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/3", id, 0), 404);
    env_close(&e);
}

TEST(backend_content, pinned_version_is_not_collected) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 3); /* private: no listed version */
    ASSERT_EQ(de_backend_content_pin(e.ct, "alpha", id, 1, "session:77"), DE_OK);
    EXPECT_NE(de_backend_content_pin(e.ct, "beta", id, 1, "session:77"), DE_OK);
    de_error_clear();
    u32 removed = 99;
    ASSERT_EQ(de_backend_content_collect(e.ct, &removed), DE_OK);
    EXPECT_EQ(removed, 1u); /* version 2 only */
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/1", id, 0), 200);
    char code[64];
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/2", id, 0), 410);
    EXPECT_STREQ(code_of(&e.r, code), "version_collected");
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/3", id, 0), 200);
    ASSERT_EQ(de_backend_content_unpin(e.ct, "alpha", id, 1, "session:77"), DE_OK);
    ASSERT_EQ(de_backend_content_collect(e.ct, &removed), DE_OK);
    EXPECT_EQ(removed, 1u);
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/1", id, 0), 410);
    /* A collected version cannot be pinned or published. */
    EXPECT_NE(de_backend_content_pin(e.ct, "alpha", id, 1, "s"), DE_OK);
    de_error_clear();
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"state\":\"public\",\"version\":1}",
                   "items/%lld/publish", id, 0),
              410);
    env_close(&e);
}

/* ---------- DBE-R6 ---------- */

TEST(backend_content, link_shared_never_listed) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "link_shared"), 200);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    char share[48];
    at_str(e.r.body, "share_code", share, sizeof share);
    EXPECT_TRUE(strlen(share) > 10);
    EXPECT_FALSE(listed(&e, id));
    ASSERT_EQ(req(&e, "GET", "items?type=pf.level&sort=top", e.player, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "Cave") == NULL);
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", id, 0), 404);
    char path[160];
    snprintf(path, sizeof path, "items/%lld?share=%s", (long long)id, share);
    EXPECT_EQ(req(&e, "GET", path, e.player, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "share_code") == NULL); /* only the owner sees the code */
    snprintf(path, sizeof path, "items/%lld/versions/latest?share=%s", (long long)id, share);
    EXPECT_EQ(req(&e, "GET", path, e.player, NULL), 200);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    EXPECT_TRUE(listed(&e, id));
    env_close(&e);
}

TEST(backend_content, review_result_is_pending_not_public) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    char state[32], code[64];
    ASSERT_EQ(publish(&e, id, "public"), 202);
    EXPECT_STREQ(at_str(e.r.body, "state", state, sizeof state), "pending_review");
    const i64 entry = at_int(e.r.body, "queue_entry");
    EXPECT_TRUE(entry > 0);
    EXPECT_FALSE(listed(&e, id));
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", id, 0), 404);
    EXPECT_EQ(publish(&e, id, "public"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "pending_review");
    /* A report action does not fit a listing entry. */
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"ok\"}", "moderation/queue/%lld/dismiss", entry,
                   0),
              409);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"looks fine\"}",
                   "moderation/queue/%lld/approve", entry, 0),
              200);
    EXPECT_TRUE(listed(&e, id));
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"again\"}", "moderation/queue/%lld/approve",
                   entry, 0),
              409);
    EXPECT_STREQ(code_of(&e.r, code), "already_resolved");
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "listing_approved") != NULL);
    /* A tenant config can force review of public listings; a reject goes back. */
    g_publish = DE_BACKEND_HOOK_ALLOW;
    ASSERT_EQ(apply_config(&e, "alpha", 2, "{\"types\":{\"pf.level\":{\"review\":[\"public\"]}}}",
                           NULL, 0),
              DE_OK);
    const i64 id2 = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id2, "public"), 202);
    const i64 entry2 = at_int(e.r.body, "queue_entry");
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"spam\"}", "moderation/queue/%lld/reject",
                   entry2, 0),
              200);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id2, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", state, sizeof state), "draft");
    EXPECT_FALSE(listed(&e, id2));
    env_close(&e);
}

TEST(backend_content, deny_returns_reasons) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    g_publish = DE_BACKEND_HOOK_DENY;
    char code[64];
    EXPECT_EQ(publish(&e, id, "public"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "publish_denied");
    EXPECT_TRUE(strstr(e.r.body, "\"reasons\":[\"name_reserved\",\"needs \\\"two\\\" players\"]") !=
                NULL);
    g_publish = DE_BACKEND_HOOK_ERROR;
    EXPECT_EQ(publish(&e, id, "public"), 503);
    EXPECT_STREQ(code_of(&e.r, code), "hook_failed");
    /* Going private runs no hook. */
    g_publish_calls = 0;
    EXPECT_EQ(publish(&e, id, "private"), 200);
    EXPECT_EQ(g_publish_calls, 0);
    EXPECT_FALSE(listed(&e, id));
    /* No version yet. */
    ASSERT_EQ(req(&e, "POST", "items", e.owner, "{\"type\":\"pf.level\",\"title\":\"Empty\"}"),
              201);
    EXPECT_EQ(publish(&e, at_int(e.r.body, "id"), "public"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "no_version");
    env_close(&e);
}

/* ---------- DBE-R8 ---------- */

TEST(backend_content, one_rating_per_account) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    char code[64];
    EXPECT_EQ(reqf(&e, "PUT", e.owner, "{\"stars\":5}", "items/%lld/rating", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "own_item");
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":6}", "items/%lld/rating", id, 0), 400);
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":2,\"review\":\"so rude\"}", "items/%lld/rating",
                   id, 0),
              422);
    EXPECT_STREQ(code_of(&e.r, code), "review_rejected");
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":2,\"review\":\"meh\"}", "items/%lld/rating", id,
                   0),
              200);
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":4,\"review\":\"better\"}", "items/%lld/rating",
                   id, 0),
              200);
    EXPECT_EQ(reqf(&e, "PUT", e.mod, "{\"stars\":2}", "items/%lld/rating", id, 0), 200);
    ASSERT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/ratings", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "count"), 2);
    EXPECT_TRUE(strstr(e.r.body, "\"average\":3") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "better") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "meh") == NULL);
    EXPECT_EQ(reqf(&e, "DELETE", e.mod, NULL, "items/%lld/rating", id, 0), 204);
    EXPECT_EQ(reqf(&e, "DELETE", e.mod, NULL, "items/%lld/rating", id, 0), 404);
    /* Eligibility from the hook, and ratings switched off, by tenant config. */
    ASSERT_EQ(apply_config(&e, "alpha", 2, "{\"types\":{\"pf.level\":{\"rating\":\"hook\"}}}", NULL,
                           0),
              DE_OK);
    g_eligible = DE_BACKEND_HOOK_DENY;
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":1}", "items/%lld/rating", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_eligible");
    EXPECT_TRUE(strstr(e.r.body, "play it first") != NULL);
    ASSERT_EQ(apply_config(&e, "alpha", 3, "{\"types\":{\"pf.level\":{\"rating\":\"off\"}}}", NULL,
                           0),
              DE_OK);
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":1}", "items/%lld/rating", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "rating_disabled");
    env_close(&e);
}

TEST(backend_content, report_creates_queue_entry) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 2);
    ASSERT_EQ(publish(&e, id, "public"), 200); /* lists version 2 */
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"Bad Reason\"}", "items/%lld/reports", id,
                   0),
              400);
    ASSERT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"offensive\",\"note\":\"see the sign\"}",
                   "items/%lld/reports", id, 0),
              201);
    const i64 entry = at_int(e.r.body, "id");
    EXPECT_EQ(req(&e, "GET", "moderation/queue", e.player, NULL), 403);
    ASSERT_EQ(req(&e, "GET", "moderation/queue", e.mod, NULL), 200);
    char buf[64];
    EXPECT_EQ(at_int(e.r.body, "id"), entry);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "report");
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    EXPECT_EQ(at_int(e.r.body, "reporter"), e.player_acc);
    EXPECT_EQ(at_int(e.r.body, "owner"), e.owner_acc); /* DENG-1246 */
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "offensive");
    EXPECT_STREQ(at_str(e.r.body, "note", buf, sizeof buf), "see the sign");
    /* A reason is required; a report is dismissed, not approved. */
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{}", "moderation/queue/%lld/dismiss", entry, 0), 400);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/queue/%lld/approve", entry,
                   0),
              409);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"no issue\"}", "moderation/queue/%lld/dismiss",
                   entry, 0),
              200);
    ASSERT_EQ(req(&e, "GET", "moderation/queue", e.mod, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"entries\":[]") != NULL);
    ASSERT_EQ(req(&e, "GET", "moderation/queue?status=resolved", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "resolution", buf, sizeof buf), "dismissed");
    env_close(&e);
}

/* ---------- DBE-R9 ---------- */

TEST(backend_content, takedown_answers_451_at_once) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"stolen_art\"}", "items/%lld/reports", id,
                   0),
              201);
    const i64 entry = at_int(e.r.body, "id");
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"copyright claim\"}",
                   "moderation/queue/%lld/takedown", entry, 0),
              200);
    /* The same clock second: no cache delay. */
    char code[64];
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/1", id, 0), 451);
    EXPECT_STREQ(code_of(&e.r, code), "taken_down");
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/latest", id, 0), 451);
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", id, 0), 451);
    EXPECT_FALSE(listed(&e, id));
    EXPECT_EQ(publish(&e, id, "public"), 409);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWFh\"}", "items/%lld/versions", id, 0), 409);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "copyright claim") != NULL);
    /* Kept for appeal: collect does not drop a taken-down item's bytes. */
    u32 removed = 9;
    ASSERT_EQ(de_backend_content_collect(e.ct, &removed), DE_OK);
    EXPECT_EQ(removed, 0u);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"twice\"}", "moderation/items/%lld/takedown",
                   id, 0),
              409);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"appeal upheld\"}",
                   "moderation/items/%lld/restore", id, 0),
              200);
    EXPECT_TRUE(listed(&e, id));
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/1", id, 0), 200);
    env_close(&e);
}

TEST(backend_content, queue_needs_moderator_of_tenant) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    /* A moderator of beta only, signed in to alpha as a player. */
    device other;
    device_make(&other, 44);
    char alpha_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR), DE_OK);
    ASSERT_EQ(sign_in(&e, "alpha", &other, alpha_tok, NULL), 200);
    EXPECT_EQ(req(&e, "GET", "moderation/queue", alpha_tok, NULL), 403);
    EXPECT_EQ(reqf(&e, "POST", alpha_tok, "{\"reason\":\"x\"}", "moderation/items/%lld/takedown",
                   id, 0),
              403);
    EXPECT_EQ(req(&e, "GET", "moderation/audit", alpha_tok, NULL), 403);
    EXPECT_EQ(req(&e, "GET", "moderation/queue", NULL, NULL), 401);
    /* An admin of alpha holds the moderator role. */
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    EXPECT_EQ(req(&e, "GET", "moderation/queue", alpha_tok, NULL), 200);
    /* An item id of alpha is not found through beta's moderation routes. */
    char beta_tok[512];
    ASSERT_EQ(sign_in(&e, "beta", &other, beta_tok, NULL), 200);
    char path[128];
    snprintf(path, sizeof path, "/v1/beta/moderation/items/%lld/takedown", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "POST", path, beta_tok, "{\"reason\":\"x\"}", &e.r));
    EXPECT_EQ(e.r.status, 404);
    env_close(&e);
}

TEST(backend_content, every_action_is_audited) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    g_now = T0 + 50;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"rule 4\"}", "moderation/items/%lld/takedown",
                   id, 0),
              200);
    g_now = T0 + 60;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"spam ring\"}",
                   "moderation/accounts/%lld/ban", e.player_acc, 0),
              200);
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    /* Newest first: the ban, then the takedown. */
    char buf[64];
    EXPECT_EQ(at_int(e.r.body, "at"), T0 + 60);
    EXPECT_EQ(at_int(e.r.body, "actor"), e.mod_acc);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "ban");
    EXPECT_STREQ(at_str(e.r.body, "target_kind", buf, sizeof buf), "account");
    EXPECT_EQ(at_int(e.r.body, "target"), e.player_acc);
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "spam ring");
    const char *second = strstr(e.r.body, "},{");
    ASSERT_TRUE(second != NULL);
    EXPECT_EQ(at_int(second, "at"), T0 + 50);
    EXPECT_STREQ(at_str(second, "action", buf, sizeof buf), "takedown");
    EXPECT_EQ(at_int(second, "target"), id);
    EXPECT_STREQ(at_str(second, "reason", buf, sizeof buf), "rule 4");
    env_close(&e);
}

/* ---------- DENG-1244, DENG-1245: warn and unlist ---------- */

TEST(backend_content, warn_needs_moderator_and_reason) {
    env e;
    env_open(&e);
    char code[64], buf[64];
    /* Players, the item owner and anonymous callers cannot warn; nothing is recorded. */
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.owner_acc, 0),
              403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "POST", NULL, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              401);
    /* A moderator of another tenant only is not a moderator here. */
    device other;
    device_make(&other, 45);
    char alpha_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR), DE_OK);
    ASSERT_EQ(sign_in(&e, "alpha", &other, alpha_tok, NULL), 200);
    EXPECT_EQ(reqf(&e, "POST", alpha_tok, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              403);
    /* A reason is required (1..500). */
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{}", "moderation/accounts/%lld/warn", e.player_acc, 0),
              400);
    EXPECT_STREQ(code_of(&e.r, code), "reason_required");
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              400);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   999999, 0),
              404);
    EXPECT_STREQ(code_of(&e.r, code), "account_not_found");
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.mod_acc, 0),
              409);
    EXPECT_STREQ(code_of(&e.r, code), "own_account");
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"warn\"") == NULL);
    /* The moderator warns: recorded, counted, notified and audited. */
    g_now = T0 + 70;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"toxic chat\"}",
                   "moderation/accounts/%lld/warn", e.player_acc, 0),
              200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.player_acc);
    EXPECT_TRUE(at_int(e.r.body, "warning") > 0);
    EXPECT_EQ(at_int(e.r.body, "at"), T0 + 70);
    EXPECT_EQ(at_int(e.r.body, "warnings"), 1);
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "toxic chat");
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"again\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              200);
    EXPECT_EQ(at_int(e.r.body, "warnings"), 2);
    /* A warning is not a ban. */
    bool banned = true;
    ASSERT_EQ(de_backend_content_is_banned(e.ct, "alpha", e.player_acc, &banned), DE_OK);
    EXPECT_FALSE(banned);
    ASSERT_EQ(req(&e, "GET", "notices", e.player, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"item\":null,\"kind\":\"warning\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "toxic chat") != NULL);
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "actor"), e.mod_acc);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "warn");
    EXPECT_STREQ(at_str(e.r.body, "target_kind", buf, sizeof buf), "account");
    EXPECT_EQ(at_int(e.r.body, "target"), e.player_acc);
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "again");
    EXPECT_TRUE(strstr(e.r.body, "\"owner\":null") != NULL);
    env_close(&e);
}

TEST(backend_content, unlist_needs_moderator_and_keeps_item) {
    env e;
    env_open(&e);
    char code[64], buf[64];
    const i64 id = make_item(&e, k_three, 2);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"offensive\"}", "items/%lld/reports", id,
                   0),
              201);
    const i64 entry = at_int(e.r.body, "id");
    /* Non-moderators are refused, the owner too; the item stays listed. */
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", id,
                   0),
              403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", id,
                   0),
              403);
    EXPECT_EQ(reqf(&e, "POST", NULL, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", id, 0),
              401);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{}", "moderation/items/%lld/unlist", id, 0), 400);
    EXPECT_STREQ(code_of(&e.r, code), "reason_required");
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist",
                   999999, 0),
              404);
    EXPECT_TRUE(listed(&e, id));
    /* The moderator unlists: private, versions kept, entry resolved, owner told, audited. */
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"misleading title\"}",
                   "moderation/items/%lld/unlist", id, 0),
              200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "private");
    EXPECT_FALSE(listed(&e, id));
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/2", id, 0), 200);
    ASSERT_EQ(req(&e, "GET", "moderation/queue?status=resolved", e.mod, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "id"), entry);
    EXPECT_STREQ(at_str(e.r.body, "resolution", buf, sizeof buf), "unlisted");
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "unlisted");
    EXPECT_TRUE(strstr(e.r.body, "misleading title") != NULL);
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "actor"), e.mod_acc);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "unlist");
    EXPECT_STREQ(at_str(e.r.body, "target_kind", buf, sizeof buf), "item");
    EXPECT_EQ(at_int(e.r.body, "target"), id);
    EXPECT_EQ(at_int(e.r.body, "owner"), e.owner_acc);
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "misleading title");
    /* Only a public item can be unlisted; a taken-down one says so. */
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", id, 0),
              409);
    EXPECT_STREQ(code_of(&e.r, code), "not_public");
    ASSERT_EQ(publish(&e, id, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"rule 4\"}", "moderation/items/%lld/takedown",
                   id, 0),
              200);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", id, 0),
              409);
    EXPECT_STREQ(code_of(&e.r, code), "taken_down");
    env_close(&e);
}

/* ---------- DENG-1247, DENG-1248: moderator item read, audit filters ---------- */

static u32 count_of(const char *body, const char *needle) {
    u32 n = 0;
    for (const char *p = body; (p = strstr(p, needle)) != NULL; p += strlen(needle))
        ++n;
    return n;
}

TEST(backend_content, moderator_reads_held_private_and_taken_down_items) {
    env e;
    env_open(&e);
    char code[64], buf[64];
    const i64 priv = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, priv, "private"), 200);
    const i64 held = make_item(&e, k_three, 1);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, held, "public"), 202);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    const i64 down = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, down, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"rule 4\"}", "moderation/items/%lld/takedown",
                   down, 0),
              200);
    /* The ordinary read hides the held and private items from a player. */
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", priv, 0), 404);
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", held, 0), 404);
    /* The moderator reads each, with its state. */
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/items/%lld", priv, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "id"), priv);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "private");
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/items/%lld", held, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "pending_review");
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/items/%lld", down, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "taken_down");
    EXPECT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/items/%lld", 999999, 0), 404);
    EXPECT_STREQ(code_of(&e.r, code), "item_not_found");
    EXPECT_EQ(req(&e, "GET", "moderation/items/abc", e.mod, NULL), 404);
    /* Players, the owner of another item, the item's own owner and anonymous callers are refused.
     */
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "moderation/items/%lld", priv, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "moderation/items/%lld", priv, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "GET", NULL, NULL, "moderation/items/%lld", priv, 0), 401);
    /* A moderator of beta only: refused in alpha, and alpha's item id is 404 through beta. */
    device other;
    device_make(&other, 46);
    char alpha_tok[512], beta_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR), DE_OK);
    ASSERT_EQ(sign_in(&e, "alpha", &other, alpha_tok, NULL), 200);
    EXPECT_EQ(reqf(&e, "GET", alpha_tok, NULL, "moderation/items/%lld", priv, 0), 403);
    ASSERT_EQ(sign_in(&e, "beta", &other, beta_tok, NULL), 200);
    char path[128];
    snprintf(path, sizeof path, "/v1/beta/moderation/items/%lld", (long long)priv);
    ASSERT_TRUE(at_request(e.srv, "GET", path, beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    env_close(&e);
}

TEST(backend_content, audit_filters_by_item_and_account) {
    env e;
    env_open(&e);
    char code[64];
    const i64 a = make_item(&e, k_three, 1);
    const i64 b = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, a, "public"), 200);
    ASSERT_EQ(publish(&e, b, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/items/%lld/takedown", a, 0),
              200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/items/%lld/unlist", b, 0),
              200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              200);
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 3u);
    char path[128];
    /* item: the rows that target the item. */
    snprintf(path, sizeof path, "moderation/audit?item=%lld", (long long)a);
    ASSERT_EQ(req(&e, "GET", path, e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 1u);
    EXPECT_TRUE(strstr(e.r.body, "\"takedown\"") != NULL);
    /* account: actor, account target, or the owner of an item target. */
    snprintf(path, sizeof path, "moderation/audit?account=%lld", (long long)e.player_acc);
    ASSERT_EQ(req(&e, "GET", path, e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 1u);
    EXPECT_TRUE(strstr(e.r.body, "\"warn\"") != NULL);
    snprintf(path, sizeof path, "moderation/audit?account=%lld", (long long)e.owner_acc);
    ASSERT_EQ(req(&e, "GET", path, e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 2u);
    snprintf(path, sizeof path, "moderation/audit?account=%lld", (long long)e.mod_acc);
    ASSERT_EQ(req(&e, "GET", path, e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 3u);
    /* Both filters must match; an unknown id matches nothing. */
    snprintf(path, sizeof path, "moderation/audit?item=%lld&account=%lld", (long long)a,
             (long long)e.player_acc);
    ASSERT_EQ(req(&e, "GET", path, e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 0u);
    ASSERT_EQ(req(&e, "GET", "moderation/audit?item=999999", e.mod, NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 0u);
    /* A bad filter is refused. */
    EXPECT_EQ(req(&e, "GET", "moderation/audit?item=abc", e.mod, NULL), 400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_filter");
    EXPECT_EQ(req(&e, "GET", "moderation/audit?account=-1", e.mod, NULL), 400);
    /* Players, the owner and anonymous callers are refused with the filters too. */
    snprintf(path, sizeof path, "moderation/audit?item=%lld", (long long)a);
    EXPECT_EQ(req(&e, "GET", path, e.player, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(req(&e, "GET", path, e.owner, NULL), 403);
    EXPECT_EQ(req(&e, "GET", path, NULL, NULL), 401);
    /* A moderator of beta sees none of alpha's rows, and cannot read them in alpha. */
    device other;
    device_make(&other, 47);
    char alpha_tok[512], beta_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR), DE_OK);
    ASSERT_EQ(sign_in(&e, "alpha", &other, alpha_tok, NULL), 200);
    EXPECT_EQ(req(&e, "GET", path, alpha_tok, NULL), 403);
    ASSERT_EQ(sign_in(&e, "beta", &other, beta_tok, NULL), 200);
    snprintf(path, sizeof path, "/v1/beta/moderation/audit?item=%lld", (long long)a);
    ASSERT_TRUE(at_request(e.srv, "GET", path, beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_EQ(count_of(e.r.body, "\"action\""), 0u);
    env_close(&e);
}

TEST(backend_content, tenant_ban_is_scoped) {
    env e;
    env_open(&e);
    char beta_tok[512], code[64];
    ASSERT_EQ(sign_in(&e, "beta", &e.player_dev, beta_tok, NULL), 200);
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/accounts/%lld/ban", 999999,
                   0),
              404);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"cheating\"}", "moderation/accounts/%lld/ban",
                   e.player_acc, 0),
              200);
    bool banned = false;
    ASSERT_EQ(de_backend_content_is_banned(e.ct, "alpha", e.player_acc, &banned), DE_OK);
    EXPECT_TRUE(banned);
    ASSERT_EQ(de_backend_content_is_banned(e.ct, "beta", e.player_acc, &banned), DE_OK);
    EXPECT_FALSE(banned);
    /* The old alpha token stops working. A new alpha sign-in succeeds and says so, but its token
     * reaches only the account's own export and deletion (DBE-R45.AC4). */
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, code), "account_banned");
    char banned_tok[512];
    EXPECT_EQ(sign_in(&e, "alpha", &e.player_dev, banned_tok, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":{\"scope\":\"tenant\"") != NULL);
    EXPECT_EQ(req(&e, "GET", "items", banned_tok, NULL), 403);
    /* Beta is untouched. */
    EXPECT_EQ(sign_in(&e, "beta", &e.player_dev, beta_tok, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/items", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"appeal\"}", "moderation/accounts/%lld/unban",
                   e.player_acc, 0),
              200);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 200);
    env_close(&e);
}

/* ---------- DBE-R45: tenant and deployment bans (DENG-994) ---------- */

static int admin_ban(env *e, const char *method, const char *token, i64 account,
                     const char *reason, const char *json) {
    char path[192];
    if (reason)
        snprintf(path, sizeof path, "/v1/_admin/bans/%lld?reason=%s", (long long)account, reason);
    else
        snprintf(path, sizeof path, "/v1/_admin/bans/%lld", (long long)account);
    ASSERT_TRUE(at_request(e->srv, method, path, token, json, &e->r));
    return e->r.status;
}

static i64 audit_count(env *e, const char *event) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv),
                                    "SELECT count(*) FROM tenancy_audit WHERE event = ?1", &st),
              DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_text(st, 1, de_str_from_cstr(event)), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = row ? de_backend_stmt_column_i64(st, 0) : -1;
    de_backend_stmt_finalize(st);
    return n;
}

TEST(backend_content, ban_details_name_tenant_scope) {
    env e;
    env_open(&e);
    char beta_tok[512], code[64];
    ASSERT_EQ(sign_in(&e, "beta", &e.player_dev, beta_tok, NULL), 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"cheating\",\"scope\":\"tenant\"}",
                   "moderation/accounts/%lld/ban", e.player_acc, 0),
              200);
    EXPECT_TRUE(strstr(e.r.body, "\"scope\":\"tenant\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"expires_at\":null") != NULL);
    /* AC1: tenant A refuses with account_banned, scope tenant; tenant B keeps working. */
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, code), "account_banned");
    EXPECT_STREQ(at_str(e.r.body, "scope", code, sizeof code), "tenant");
    EXPECT_TRUE(strstr(e.r.body, "\"expires_at\":null") != NULL);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/items", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    /* A tenant ban leaves the deployment-wide account routes open. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/credentials", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    env_close(&e);
}

TEST(backend_content, deployment_ban_closes_every_tenant) {
    env e;
    env_open(&e);
    char beta_tok[512], code[64];
    ASSERT_EQ(sign_in(&e, "beta", &e.player_dev, beta_tok, NULL), 200);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.owner_acc),
              DE_OK);
    EXPECT_EQ(admin_ban(&e, "PUT", e.owner, e.player_acc, NULL, NULL), 400);
    EXPECT_STREQ(code_of(&e.r, code), "reason_required");
    EXPECT_EQ(admin_ban(&e, "PUT", e.owner, 999999, "fraud", NULL), 404);
    EXPECT_EQ(admin_ban(&e, "PUT", e.owner, e.owner_acc, "fraud", NULL), 409);
    EXPECT_STREQ(code_of(&e.r, code), "operator_account");
    ASSERT_EQ(admin_ban(&e, "PUT", e.owner, e.player_acc, "fraud", NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "scope", code, sizeof code), "deployment");
    bool banned = false;
    ASSERT_EQ(de_backend_tenancy_is_deployment_banned(e.tc, e.player_acc, &banned), DE_OK);
    EXPECT_TRUE(banned);
    /* AC2: the ban holds on the next request in every tenant and on the account routes. */
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_STREQ(code_of(&e.r, code), "account_banned");
    EXPECT_STREQ(at_str(e.r.body, "scope", code, sizeof code), "deployment");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/items", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(at_str(e.r.body, "scope", code, sizeof code), "deployment");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/credentials", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    /* A new sign-in anywhere reports the deployment ban. */
    EXPECT_EQ(sign_in(&e, "beta", &e.player_dev, NULL, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":{\"scope\":\"deployment\"") != NULL);
    /* Other accounts are untouched. */
    EXPECT_EQ(req(&e, "GET", "items", e.mod, NULL), 200);
    /* Every change has an audit record. */
    EXPECT_EQ(audit_count(&e, "deployment_ban"), 1);
    EXPECT_EQ(admin_ban(&e, "DELETE", e.owner, e.player_acc, "appeal", NULL), 204);
    EXPECT_EQ(audit_count(&e, "deployment_unban"), 1);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/items", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    env_close(&e);
}

TEST(backend_content, deployment_ban_needs_operator) {
    env e;
    env_open(&e);
    char code[64];
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", e.mod_acc, DE_BACKEND_ROLE_ADMIN),
              DE_OK);
    /* AC3: a tenant moderator or admin gets 403 on the deployment ban route... */
    EXPECT_EQ(admin_ban(&e, "PUT", e.mod, e.player_acc, "fraud", NULL), 403);
    EXPECT_STREQ(code_of(&e.r, code), "operator_required");
    EXPECT_EQ(admin_ban(&e, "DELETE", e.mod, e.player_acc, "fraud", NULL), 403);
    /* ...and when it asks the tenant moderation route for a deployment scope. */
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\",\"scope\":\"deployment\"}",
                   "moderation/accounts/%lld/ban", e.player_acc, 0),
              403);
    EXPECT_STREQ(code_of(&e.r, code), "operator_required");
    EXPECT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\",\"scope\":\"galaxy\"}",
                   "moderation/accounts/%lld/ban", e.player_acc, 0),
              400);
    bool banned = true;
    ASSERT_EQ(de_backend_tenancy_is_deployment_banned(e.tc, e.player_acc, &banned), DE_OK);
    EXPECT_FALSE(banned);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 200);
    env_close(&e);
}

TEST(backend_content, banned_account_exports_and_deletes) {
    env e;
    env_open(&e);
    char tok[512];
    /* AC4, tenant scope: the banned account exports and deletes its data in that tenant. */
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"cheating\"}", "moderation/accounts/%lld/ban",
                   e.player_acc, 0),
              200);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_EQ(req(&e, "GET", "me/export", e.player, NULL), 200);
    EXPECT_EQ(req(&e, "DELETE", "me", e.player, NULL), 204);
    /* AC4, deployment scope: a fresh account, banned everywhere, exports and deletes itself. */
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.owner_acc),
              DE_OK);
    device d;
    device_make(&d, 44);
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &d, tok, &acc), 200);
    ASSERT_EQ(admin_ban(&e, "PUT", e.owner, acc, "fraud", NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/items", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/me/export", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/account/export", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"deployment_ban\":{\"reason\":\"fraud\"") != NULL);
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/account", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    env_close(&e);
}

TEST(backend_content, ban_stops_at_expiry) {
    env e;
    env_open(&e);
    char body[128], code[64];
    snprintf(body, sizeof body, "{\"reason\":\"spam\",\"expires_at\":%lld}", (long long)T0);
    EXPECT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_expiry");
    snprintf(body, sizeof body, "{\"reason\":\"spam\",\"expires_at\":%lld}", (long long)T0 + 100);
    ASSERT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 200);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_EQ(at_int(e.r.body, "expires_at"), (i64)T0 + 100);
    /* AC5: at the expiry the tenant ban stops blocking. */
    g_now = T0 + 100;
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 200);
    bool banned = true;
    ASSERT_EQ(de_backend_content_is_banned(e.ct, "alpha", e.player_acc, &banned), DE_OK);
    EXPECT_FALSE(banned);
    /* The same holds for a deployment ban. */
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.owner_acc),
              DE_OK);
    snprintf(body, sizeof body, "{\"expires_at\":%lld}", (long long)T0 + 50);
    EXPECT_EQ(admin_ban(&e, "PUT", e.owner, e.player_acc, "spam", body), 400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_expiry");
    snprintf(body, sizeof body, "{\"expires_at\":%lld}", (long long)T0 + 200);
    ASSERT_EQ(admin_ban(&e, "PUT", e.owner, e.player_acc, "spam", body), 200);
    EXPECT_EQ(at_int(e.r.body, "expires_at"), (i64)T0 + 200);
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 403);
    EXPECT_EQ(at_int(e.r.body, "expires_at"), (i64)T0 + 200);
    g_now = T0 + 200;
    EXPECT_EQ(req(&e, "GET", "items", e.player, NULL), 200);
    ASSERT_EQ(de_backend_tenancy_is_deployment_banned(e.tc, e.player_acc, &banned), DE_OK);
    EXPECT_FALSE(banned);
    env_close(&e);
}

/* ---------- tenant config ---------- */

TEST(backend_content, config_is_validated_and_applied) {
    env e;
    env_open(&e);
    char errors[2048];
    EXPECT_NE(apply_config(&e, "alpha", 2,
                           "{\"types\":{\"pf.skin\":{},\"pf.level\":{\"states\":[\"draft\"],"
                           "\"max_version_bytes\":0,\"rating\":\"stars\",\"colour\":1}},"
                           "\"extra\":1}",
                           errors, sizeof errors),
              DE_OK);
    EXPECT_TRUE(strstr(errors, "content.types.pf.skin") != NULL);
    EXPECT_TRUE(strstr(errors, "content.types.pf.level.states") != NULL);
    EXPECT_TRUE(strstr(errors, "content.types.pf.level.max_version_bytes") != NULL);
    EXPECT_TRUE(strstr(errors, "content.types.pf.level.rating") != NULL);
    EXPECT_TRUE(strstr(errors, "\"content\"") != NULL || strstr(errors, "content\"") != NULL);
    /* pf.skin is registered for beta. */
    EXPECT_EQ(apply_config(&e, "beta", 2, "{\"types\":{\"pf.skin\":{\"states\":[\"private\"]}}}",
                           errors, sizeof errors),
              DE_OK);
    /* alpha allows private only. */
    ASSERT_EQ(apply_config(&e, "alpha", 2,
                           "{\"types\":{\"pf.level\":{\"states\":[\"private\"],"
                           "\"max_version_bytes\":3}}}",
                           NULL, 0),
              DE_OK);
    const i64 id = make_item(&e, k_three, 1);
    char code[64];
    EXPECT_EQ(publish(&e, id, "public"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "state_not_allowed");
    EXPECT_EQ(publish(&e, id, "private"), 200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWFhYQ\"}", "items/%lld/versions", id, 0),
              413);
    /* Dropping the section restores the defaults. */
    ASSERT_EQ(apply_config(&e, "alpha", 3, NULL, NULL, 0), DE_OK);
    EXPECT_EQ(publish(&e, id, "public"), 200);
    env_close(&e);
}

/* ---------- DBE-R4: uploads, storage and limits ---------- */

static void hex_of(const char *data, size_t len, char hex[65]) {
    u8 d[32];
    de__sha256(data, len, d);
    for (u32 i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", d[i]);
}

/* Starts an upload of `data` in `chunk`-byte chunks; returns the status. */
static int up_start(env *e, i64 id, const char *data, i64 chunk) {
    char hex[65], body[256];
    hex_of(data, strlen(data), hex);
    snprintf(body, sizeof body, "{\"size\":%zu,\"sha256\":\"%s\",\"chunk_size\":%lld}",
             strlen(data), hex, (long long)chunk);
    return reqf(e, "POST", e->owner, body, "items/%lld/uploads", id, 0);
}

static int up_chunk(env *e, i64 id, i64 up, i64 n, const char *data, size_t len) {
    char path[160];
    snprintf(path, sizeof path, "/v1/alpha/items/%lld/uploads/%lld/chunks/%lld", (long long)id,
             (long long)up, (long long)n);
    ASSERT_TRUE(at_request_raw(e->srv, "PUT", path, e->owner, "application/octet-stream", data,
                               len, &e->r));
    return e->r.status;
}

static int up_complete(env *e, i64 id, i64 up) {
    return reqf(e, "POST", e->owner, "{}", "items/%lld/uploads/%lld/complete", id, up);
}

/* Sends every chunk of `data` and completes; returns complete's status. */
static int up_all(env *e, i64 id, i64 up, const char *data, i64 chunk) {
    const size_t len = strlen(data);
    for (i64 n = 0; (size_t)(n * chunk) < len; ++n) {
        const size_t at = (size_t)(n * chunk);
        const size_t part = len - at < (size_t)chunk ? len - at : (size_t)chunk;
        ASSERT_EQ(up_chunk(e, id, up, n, data + at, part), 200);
    }
    return up_complete(e, id, up);
}

static i64 count_rows(env *e, const char *sql) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv), sql, &st), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = row ? de_backend_stmt_column_i64(st, 0) : -1;
    de_backend_stmt_finalize(st);
    return n;
}

/* DBE-R4.AC1: an interrupted upload resumes from the last chunk the server stored. */
TEST(backend_content, upload_resumes_after_interrupt) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, NULL, 0);
    char code[64];
    ASSERT_EQ(up_start(&e, id, "abcdefghij", 4), 201);
    const i64 up = at_int(e.r.body, "upload");
    EXPECT_EQ(at_int(e.r.body, "chunks"), 3);
    EXPECT_EQ(at_int(e.r.body, "received"), 0);
    EXPECT_EQ(at_int(e.r.body, "expires_at"), T0 + 86400);
    /* Chunk 0 arrives, then the connection drops. */
    EXPECT_EQ(up_chunk(&e, id, up, 0, "abcd", 4), 200);
    EXPECT_EQ(at_int(e.r.body, "received"), 1);
    /* The client asks where to resume. */
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/uploads/%lld", id, up), 200);
    EXPECT_EQ(at_int(e.r.body, "received"), 1);
    /* A chunk sent again is not stored twice; a chunk ahead of "received" is refused. */
    EXPECT_EQ(up_chunk(&e, id, up, 0, "abcd", 4), 200);
    EXPECT_EQ(at_int(e.r.body, "received"), 1);
    EXPECT_EQ(up_chunk(&e, id, up, 2, "ij", 2), 409);
    EXPECT_STREQ(code_of(&e.r, code), "chunk_out_of_order");
    EXPECT_EQ(at_int(e.r.body, "received"), 1);
    EXPECT_EQ(up_complete(&e, id, up), 409);
    EXPECT_STREQ(code_of(&e.r, code), "upload_incomplete");
    /* Wrong size, wrong number, wrong media type, someone else's upload. */
    EXPECT_EQ(up_chunk(&e, id, up, 1, "efg", 3), 400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_chunk");
    EXPECT_EQ(up_chunk(&e, id, up, 3, "x", 1), 400);
    EXPECT_EQ(reqf(&e, "PUT", e.owner, "{}", "items/%lld/uploads/%lld/chunks/1", id, up), 415);
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/uploads/%lld", id, up), 403);
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/uploads/%lld", id, up + 99), 404);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_upload_chunk"), 1);
    /* The rest goes from chunk 1. */
    EXPECT_EQ(up_chunk(&e, id, up, 1, "efgh", 4), 200);
    EXPECT_EQ(up_chunk(&e, id, up, 2, "ij", 2), 200);
    EXPECT_EQ(at_int(e.r.body, "received"), 3);
    ASSERT_EQ(up_complete(&e, id, up), 201);
    EXPECT_EQ(at_int(e.r.body, "version"), 1);
    EXPECT_EQ(at_int(e.r.body, "size"), 10);
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/1", id, 0), 200);
    char data[64];
    EXPECT_STREQ(at_str(e.r.body, "data", data, sizeof data), "YWJjZGVmZ2hpag");
    /* The upload and its chunks are gone once accepted. */
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/uploads/%lld", id, up), 404);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_upload_chunk"), 0);
    /* An upload past 24 h answers 410 and is deleted. */
    ASSERT_EQ(up_start(&e, id, "abc", 4), 201);
    const i64 old = at_int(e.r.body, "upload");
    g_now = T0 + 86400 + 1;
    ASSERT_EQ(sign_in(&e, "alpha", &e.owner_dev, e.owner, NULL), 200);
    EXPECT_EQ(up_chunk(&e, id, old, 0, "abc", 3), 410);
    EXPECT_STREQ(code_of(&e.r, code), "upload_expired");
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_upload"), 0);
    env_close(&e);
}

/* DBE-R4.AC2: an item over its type's blob, item or account limit is refused before storage. */
TEST(backend_content, limits_reject_before_storage) {
    env e;
    env_open(&e);
    ASSERT_EQ(apply_config(&e, "alpha", 2,
                           "{\"types\":{\"pf.level\":{\"max_item_bytes\":12,"
                           "\"max_account_bytes\":20}}}",
                           NULL, 0),
              DE_OK);
    const i64 a = make_item(&e, NULL, 0);
    char code[64], big[80];
    memset(big, 'x', 65);
    big[65] = '\0';
    EXPECT_EQ(up_start(&e, a, big, 16), 413);
    EXPECT_STREQ(code_of(&e.r, code), "version_too_large");
    ASSERT_EQ(up_start(&e, a, "abcdefghij", 4), 201);
    const i64 up = at_int(e.r.body, "upload");
    /* The open upload counts: 10 + 10 > 12. */
    EXPECT_EQ(up_start(&e, a, "0123456789", 4), 413);
    EXPECT_STREQ(code_of(&e.r, code), "item_limit_exceeded");
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":12") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"used\":10") != NULL);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_upload"), 1);
    /* Inline versions have the same limit. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWJj\"}", "items/%lld/versions", a, 0), 413);
    EXPECT_STREQ(code_of(&e.r, code), "item_limit_exceeded");
    ASSERT_EQ(up_all(&e, a, up, "abcdefghij", 4), 201);
    /* Account: 10 kept on item a; item b takes 8 more, then 3 more is over 20. */
    const i64 b = make_item(&e, NULL, 0);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWJjZGVmZ2g\"}", "items/%lld/versions", b, 0),
              201);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWJj\"}", "items/%lld/versions", b, 0), 413);
    EXPECT_STREQ(code_of(&e.r, code), "account_limit_exceeded");
    EXPECT_TRUE(strstr(e.r.body, "\"used\":18") != NULL);
    EXPECT_EQ(up_start(&e, b, "abc", 4), 413);
    EXPECT_STREQ(code_of(&e.r, code), "account_limit_exceeded");
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_version"), 2);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_upload"), 0);
    /* The limits are in the schema and the config is checked. */
    EXPECT_EQ(req(&e, "GET", "content-types/pf.level", e.owner, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"max_item_bytes\":12") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"max_account_bytes\":20") != NULL);
    char errors[1024];
    EXPECT_NE(apply_config(&e, "alpha", 3,
                           "{\"types\":{\"pf.level\":{\"max_item_bytes\":0,"
                           "\"max_account_bytes\":17179869185}}}",
                           errors, sizeof errors),
              DE_OK);
    EXPECT_TRUE(strstr(errors, "max_item_bytes") != NULL);
    EXPECT_TRUE(strstr(errors, "max_account_bytes") != NULL);
    env_close(&e);
}

/* DBE-R4.AC3: an upload is stored only after the validator returned ok. */
TEST(backend_content, validator_gates_upload) {
    env e;
    env_open(&e);
    const i64 id = make_item(&e, NULL, 0);
    char code[64];
    /* Deny: 422 with the reasons; the upload is deleted. */
    ASSERT_EQ(up_start(&e, id, "bad level", 4), 201);
    i64 up = at_int(e.r.body, "upload");
    EXPECT_EQ(up_all(&e, id, up, "bad level", 4), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_content");
    EXPECT_TRUE(strstr(e.r.body, "the level has no exit") != NULL);
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/uploads/%lld", id, up), 404);
    /* Hook error: 503 and nothing accepted; the upload stays for a retry. */
    ASSERT_EQ(up_start(&e, id, "good level", 4), 201);
    up = at_int(e.r.body, "upload");
    g_validate = DE_BACKEND_HOOK_ERROR;
    EXPECT_EQ(up_all(&e, id, up, "good level", 4), 503);
    EXPECT_STREQ(code_of(&e.r, code), "hook_failed");
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_version"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_blob"), 0);
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/uploads/%lld", id, up), 200);
    g_validate = DE_BACKEND_HOOK_ALLOW;
    EXPECT_EQ(up_complete(&e, id, up), 201);
    /* Chunks that do not match the declared hash are refused. */
    char body[160];
    snprintf(body, sizeof body, "{\"size\":3,\"sha256\":\"%064d\"}", 0);
    ASSERT_EQ(reqf(&e, "POST", e.owner, body, "items/%lld/uploads", id, 0), 201);
    up = at_int(e.r.body, "upload");
    EXPECT_EQ(up_all(&e, id, up, "abc", 3), 422);
    EXPECT_STREQ(code_of(&e.r, code), "hash_mismatch");
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_version"), 1);
    /* Bad start bodies. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"size\":0,\"sha256\":\"\"}", "items/%lld/uploads", id,
                   0),
              400);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_upload");
    env_close(&e);
}

/* DBE-R4: bytes are stored once per tenant under their SHA-256 and collected when unused. */
TEST(backend_content, blobs_are_content_addressed) {
    env e;
    env_open(&e);
    const i64 a = make_item(&e, k_three, 2);
    const i64 b = make_item(&e, k_three, 1);
    (void)a, (void)b;
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_version"), 3);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_blob"), 2);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM content_version WHERE data IS NOT NULL"), 0);
    char hex[65], want[256];
    hex_of("aaa", 3, hex);
    snprintf(want, sizeof want,
             "SELECT count(*) FROM content_blob WHERE key = 't/alpha/content/sha256/%s'", hex);
    EXPECT_EQ(count_rows(&e, want), 1);
    /* Too many open uploads. */
    for (int i = 0; i < 8; ++i)
        ASSERT_EQ(up_start(&e, b, "abc", 4), 201);
    char code[64];
    EXPECT_EQ(up_start(&e, b, "abc", 4), 409);
    EXPECT_STREQ(code_of(&e.r, code), "too_many_uploads");
    EXPECT_EQ(reqf(&e, "DELETE", e.owner, NULL, "items/%lld/uploads/%lld", b, 1), 204);
    EXPECT_EQ(up_start(&e, b, "abc", 4), 201);
    env_close(&e);
}

/* ---------- DENG-1253, DENG-1254: owner withdraw and share-code rotation ---------- */

/* An item that was public (with an open player report), then published to link_shared into
 * review: the whole item is held (a public-to-public republish keeps the item public instead,
 * DENG-1261). Sets *report and *listing to the two open queue entries. */
static i64 held_item(env *e, i64 *report, i64 *listing) {
    const i64 id = make_item(e, k_three, 2);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    ASSERT_EQ(publish(e, id, "public"), 200);
    ASSERT_EQ(reqf(e, "POST", e->player, "{\"reason\":\"offensive\"}", "items/%lld/reports", id, 0),
              201);
    *report = at_int(e->r.body, "id");
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(e, id, "link_shared"), 202);
    *listing = at_int(e->r.body, "queue_entry");
    g_publish = DE_BACKEND_HOOK_ALLOW;
    return id;
}

static bool has_id(const char *body, i64 id) {
    char needle[48];
    snprintf(needle, sizeof needle, "\"id\":%lld,", (long long)id);
    return strstr(body, needle) != NULL;
}

TEST(backend_content, withdraw_is_owner_or_admin_only) {
    env e;
    env_open(&e);
    char code[64], buf[64];
    i64 report = 0, listing = 0;
    const i64 id = held_item(&e, &report, &listing);
    /* Other players, a moderator without admin, no token, another tenant and a bad id fail. */
    EXPECT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/withdraw", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", e.mod, NULL, "items/%lld/withdraw", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", NULL, NULL, "items/%lld/withdraw", id, 0), 401);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", 999999, 0), 404);
    char tok[512], path[128];
    ASSERT_EQ(sign_in(&e, "beta", &e.owner_dev, tok, NULL), 200);
    snprintf(path, sizeof path, "/v1/beta/items/%lld/withdraw", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "POST", path, tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "pending_review");
    /* The owner withdraws: private, not listed, the listing entry resolved "withdrawn". */
    ASSERT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "private");
    EXPECT_FALSE(listed(&e, id));
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld", id, 0), 404);
    ASSERT_EQ(req(&e, "GET", "moderation/queue?status=resolved", e.mod, NULL), 200);
    EXPECT_TRUE(has_id(e.r.body, listing));
    EXPECT_TRUE(strstr(e.r.body, "\"withdrawn\"") != NULL);
    /* The player's report stays open: a withdraw cannot clear reports. */
    ASSERT_EQ(req(&e, "GET", "moderation/queue", e.mod, NULL), 200);
    EXPECT_TRUE(has_id(e.r.body, report));
    EXPECT_FALSE(has_id(e.r.body, listing));
    EXPECT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"ok\"}", "moderation/queue/%lld/approve", listing, 0),
        409);
    EXPECT_STREQ(code_of(&e.r, code), "already_resolved");
    EXPECT_FALSE(listed(&e, id));
    /* Audited with actor and owner. */
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "withdraw");
    EXPECT_EQ(at_int(e.r.body, "actor"), e.owner_acc);
    EXPECT_STREQ(at_str(e.r.body, "target_kind", buf, sizeof buf), "item");
    EXPECT_EQ(at_int(e.r.body, "target"), id);
    EXPECT_EQ(at_int(e.r.body, "owner"), e.owner_acc);
    /* Not idempotent: a second withdraw, a draft, a public and a taken-down item are 409. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_pending_review");
    const i64 draft = make_item(&e, k_three, 0);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", draft, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_pending_review");
    ASSERT_EQ(publish(&e, id, "public"), 200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_pending_review");
    ASSERT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"rule 4\"}", "moderation/items/%lld/takedown", id, 0),
        200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_pending_review");
    env_close(&e);
}

TEST(backend_content, admin_withdraw_notifies_owner) {
    env e;
    env_open(&e);
    char buf[64];
    i64 report = 0, listing = 0;
    const i64 id = held_item(&e, &report, &listing);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", e.player_acc, DE_BACKEND_ROLE_ADMIN),
              DE_OK);
    ASSERT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/withdraw", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "private");
    EXPECT_TRUE(strstr(e.r.body, "share_code") == NULL); /* an admin is not the owner */
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "withdrawn");
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "withdraw");
    EXPECT_EQ(at_int(e.r.body, "actor"), e.player_acc);
    EXPECT_EQ(at_int(e.r.body, "owner"), e.owner_acc);
    env_close(&e);
}

/* ---------- DENG-1261: a pending version keeps the approved version public ---------- */

/* An item public at version 1, with version 2 published to public into review. Sets *entry to
 * the listing entry of version 2. */
static i64 pending_item(env *e, i64 *entry) {
    const i64 id = make_item(e, k_three, 1);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    ASSERT_EQ(publish(e, id, "public"), 200);
    ASSERT_EQ(reqf(e, "POST", e->owner, "{\"data\":\"YmJi\",\"changelog\":\"v2\"}",
                   "items/%lld/versions", id, 0),
              201);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(e, id, "public"), 202);
    *entry = at_int(e->r.body, "queue_entry");
    g_publish = DE_BACKEND_HOOK_ALLOW;
    return id;
}

/* What a player is served: the item's listed version, and the data of versions/latest. */
static void expect_player_sees(env *e, i64 id, i64 version, const char *data) {
    char buf[64];
    EXPECT_TRUE(listed(e, id));
    ASSERT_EQ(reqf(e, "GET", e->player, NULL, "items/%lld", id, 0), 200);
    EXPECT_STREQ(at_str(e->r.body, "state", buf, sizeof buf), "public");
    EXPECT_EQ(at_int(e->r.body, "version"), version);
    EXPECT_TRUE(strstr(e->r.body, "pending_version") == NULL); /* owner only */
    ASSERT_EQ(reqf(e, "GET", e->player, NULL, "items/%lld/versions/latest", id, 0), 200);
    EXPECT_EQ(at_int(e->r.body, "version"), version);
    EXPECT_STREQ(at_str(e->r.body, "data", buf, sizeof buf), data);
}

TEST(backend_content, pending_version_keeps_listed_version_public) {
    env e;
    env_open(&e);
    char buf[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    /* The 202 names both versions; the item stays public. */
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "public");
    EXPECT_TRUE(entry > 0);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "public");
    EXPECT_EQ(at_int(e.r.body, "version"), 1);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 2);
    /* Players keep version 1: browse, GET, latest, and the versions list. Version 2 is 404. */
    expect_player_sees(&e, id, 1, "YWFh");
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/%lld", id, 2), 404);
    ASSERT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions", id, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"version\":2") == NULL);
    /* The owner reads the pending version. */
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld/versions/%lld", id, 2), 200);
    EXPECT_STREQ(at_str(e.r.body, "data", buf, sizeof buf), "YmJi");
    /* The queue row names the version in review and the version players see. */
    ASSERT_EQ(req(&e, "GET", "moderation/queue", e.mod, NULL), 200);
    EXPECT_TRUE(has_id(e.r.body, entry));
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    EXPECT_EQ(at_int(e.r.body, "listed_version"), 1);
    EXPECT_STREQ(at_str(e.r.body, "item_state", buf, sizeof buf), "public");
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "version_review");
    env_close(&e);
}

TEST(backend_content, pending_version_approve_lists_it) {
    env e;
    env_open(&e);
    char buf[64], code[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    /* Only a moderator of the tenant approves. */
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"ok\"}", "moderation/queue/%lld/approve",
                   entry, 0),
              403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"reason\":\"ok\"}", "moderation/queue/%lld/approve",
                   entry, 0),
              403);
    expect_player_sees(&e, id, 1, "YWFh");
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"looks fine\"}",
                   "moderation/queue/%lld/approve", entry, 0),
              200);
    expect_player_sees(&e, id, 2, "YmJi");
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "version_approved");
    /* The audit row records the version. */
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "approve");
    EXPECT_EQ(at_int(e.r.body, "target"), entry);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* With nothing pending, the next publish runs again. */
    ASSERT_EQ(publish(&e, id, "public"), 200);
    env_close(&e);
}

TEST(backend_content, pending_version_reject_keeps_old_version) {
    env e;
    env_open(&e);
    char buf[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"broken level\"}",
                   "moderation/queue/%lld/reject", entry, 0),
              200);
    expect_player_sees(&e, id, 1, "YWFh");
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "items/%lld/versions/%lld", id, 2), 404);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "public");
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "version_rejected");
    EXPECT_STREQ(at_str(e.r.body, "reason", buf, sizeof buf), "broken level");
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "reject");
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* The owner may submit it again. */
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, id, "public"), 202);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 2);
    env_close(&e);
}

/* The choice for a second publish while a version is pending: 409 version_pending, for every
 * target state. The owner withdraws the pending version first (or waits). */
TEST(backend_content, second_publish_while_pending_is_409) {
    env e;
    env_open(&e);
    char code[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    ASSERT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"Y2Nj\",\"changelog\":\"v3\"}",
                   "items/%lld/versions", id, 0),
              201);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    EXPECT_EQ(publish(&e, id, "public"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "version_pending");
    g_publish = DE_BACKEND_HOOK_ALLOW;
    EXPECT_EQ(publish(&e, id, "public"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "version_pending");
    EXPECT_EQ(publish(&e, id, "private"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "version_pending");
    EXPECT_EQ(publish(&e, id, "link_shared"), 409);
    EXPECT_STREQ(code_of(&e.r, code), "version_pending");
    /* Nothing changed: still version 1 for players, version 2 pending, one open entry. */
    expect_player_sees(&e, id, 1, "YWFh");
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 2);
    EXPECT_EQ(count_rows(&e, "SELECT count(*) FROM moderation_queue WHERE status = 'open'"), 1);
    env_close(&e);
}

TEST(backend_content, withdraw_pending_version_keeps_item_public) {
    env e;
    env_open(&e);
    char buf[64], code[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    /* Denials: another player, a moderator alone, no token, another tenant, a bad id. */
    EXPECT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/withdraw", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", e.mod, NULL, "items/%lld/withdraw", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", NULL, NULL, "items/%lld/withdraw", id, 0), 401);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", 999999, 0), 404);
    char tok[512], path[128];
    ASSERT_EQ(sign_in(&e, "beta", &e.owner_dev, tok, NULL), 200);
    snprintf(path, sizeof path, "/v1/beta/items/%lld/withdraw", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "POST", path, tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 2);
    /* The owner withdraws: version 2 is dropped, the item stays public at version 1. */
    ASSERT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "public");
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    expect_player_sees(&e, id, 1, "YWFh");
    ASSERT_EQ(req(&e, "GET", "moderation/queue?status=resolved", e.mod, NULL), 200);
    EXPECT_TRUE(has_id(e.r.body, entry));
    EXPECT_STREQ(at_str(e.r.body, "resolution", buf, sizeof buf), "withdrawn");
    EXPECT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"ok\"}", "moderation/queue/%lld/approve", entry, 0),
        409);
    EXPECT_STREQ(code_of(&e.r, code), "already_resolved");
    expect_player_sees(&e, id, 1, "YWFh");
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "withdraw");
    EXPECT_EQ(at_int(e.r.body, "actor"), e.owner_acc);
    EXPECT_EQ(at_int(e.r.body, "target"), id);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* Nothing pending now: a second withdraw is 409. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/withdraw", id, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_pending_review");
    /* An admin's withdraw sends the owner a notice. */
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, id, "public"), 202);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", e.player_acc, DE_BACKEND_ROLE_ADMIN),
              DE_OK);
    ASSERT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/withdraw", id, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "public");
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "withdrawn");
    env_close(&e);
}

TEST(backend_content, takedown_and_unlist_drop_pending_version) {
    env e;
    env_open(&e);
    char code[64];
    i64 entry = 0;
    const i64 id = pending_item(&e, &entry);
    ASSERT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"rule 4\"}", "moderation/items/%lld/takedown", id, 0),
        200);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    EXPECT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"ok\"}", "moderation/queue/%lld/approve", entry, 0),
        409);
    EXPECT_STREQ(code_of(&e.r, code), "already_resolved");
    ASSERT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"appeal\"}", "moderation/items/%lld/restore", id, 0),
        200);
    expect_player_sees(&e, id, 1, "YWFh");
    /* Unlist drops a pending version too. */
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, id, "public"), 202);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    ASSERT_EQ(
        reqf(&e, "POST", e.mod, "{\"reason\":\"stale\"}", "moderation/items/%lld/unlist", id, 0),
        200);
    EXPECT_FALSE(listed(&e, id));
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    env_close(&e);
}

/* DENG-1260: a notice carries the item's state and version, and reads stale once they change. */
TEST(backend_content, unlisted_notice_goes_stale_when_owner_changes_state) {
    env e;
    env_open(&e);
    char buf[64];
    const i64 id = make_item(&e, k_three, 2);
    ASSERT_EQ(publish(&e, id, "public"), 200);
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"misleading\"}",
                   "moderation/items/%lld/unlist", id, 0),
              200);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "kind", buf, sizeof buf), "unlisted");
    EXPECT_EQ(at_int(e.r.body, "item"), id);
    EXPECT_STREQ(at_str(e.r.body, "item_state", buf, sizeof buf), "private");
    EXPECT_STREQ(at_str(e.r.body, "current_state", buf, sizeof buf), "private");
    EXPECT_TRUE(strstr(e.r.body, "\"stale\":false") != NULL);
    /* The owner sets it to link_shared by hand: the notice is stale, the state shows both. */
    ASSERT_EQ(publish(&e, id, "link_shared"), 200);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "item_state", buf, sizeof buf), "private");
    EXPECT_STREQ(at_str(e.r.body, "current_state", buf, sizeof buf), "link_shared");
    EXPECT_TRUE(strstr(e.r.body, "\"stale\":true") != NULL);
    /* Back to private: the state matches again, and it is not stale. */
    ASSERT_EQ(publish(&e, id, "private"), 200);
    ASSERT_EQ(req(&e, "GET", "notices", e.owner, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "current_state", buf, sizeof buf), "private");
    EXPECT_TRUE(strstr(e.r.body, "\"stale\":false") != NULL);
    /* Another account never sees the notice or the item's state. */
    ASSERT_EQ(req(&e, "GET", "notices", e.player, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "unlisted") == NULL);
    env_close(&e);
}

/* A first publish, and a move from public to link_shared, still hold the whole item. */
TEST(backend_content, first_publish_still_holds_item) {
    env e;
    env_open(&e);
    char buf[64];
    const i64 id = make_item(&e, k_three, 1);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, id, "public"), 202);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "pending_review");
    EXPECT_TRUE(strstr(e.r.body, "pending_version") == NULL);
    EXPECT_FALSE(listed(&e, id));
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "pending_version"), 0);
    g_publish = DE_BACKEND_HOOK_ALLOW;
    const i64 id2 = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id2, "public"), 200);
    g_publish = DE_BACKEND_HOOK_REVIEW;
    ASSERT_EQ(publish(&e, id2, "link_shared"), 202);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "pending_review");
    EXPECT_FALSE(listed(&e, id2));
    env_close(&e);
}

static int get_shared(env *e, const char *what, i64 id, const char *share) {
    char path[192];
    snprintf(path, sizeof path, "items/%lld%s?share=%s", (long long)id, what, share);
    return req(e, "GET", path, e->player, NULL);
}

TEST(backend_content, share_code_rotation_is_owner_only_and_revokes) {
    env e;
    env_open(&e);
    char code[64], buf[64], old_code[48], new_code[48];
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "link_shared"), 200);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    at_str(e.r.body, "share_code", old_code, sizeof old_code);
    ASSERT_EQ(get_shared(&e, "", id, old_code), 200);
    /* Another player, a moderator, an admin who is not the owner, no token, another tenant and a
     * bad id are refused; the old code still works after each. */
    EXPECT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/share-code/rotate", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", e.mod, NULL, "items/%lld/share-code/rotate", id, 0), 403);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", e.mod_acc, DE_BACKEND_ROLE_ADMIN),
              DE_OK);
    EXPECT_EQ(reqf(&e, "POST", e.mod, NULL, "items/%lld/share-code/rotate", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    EXPECT_EQ(reqf(&e, "POST", NULL, NULL, "items/%lld/share-code/rotate", id, 0), 401);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", 999999, 0), 404);
    char tok[512], path[128];
    ASSERT_EQ(sign_in(&e, "beta", &e.owner_dev, tok, NULL), 200);
    snprintf(path, sizeof path, "/v1/beta/items/%lld/share-code/rotate", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "POST", path, tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_EQ(get_shared(&e, "", id, old_code), 200);
    /* The owner rotates: a new code, the old one stops resolving at once, state unchanged. */
    ASSERT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 200);
    at_str(e.r.body, "share_code", new_code, sizeof new_code);
    EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), "link_shared");
    EXPECT_EQ(strlen(new_code), 22u);
    EXPECT_TRUE(strcmp(new_code, old_code) != 0);
    EXPECT_EQ(get_shared(&e, "", id, old_code), 404);
    EXPECT_STREQ(code_of(&e.r, code), "item_not_found");
    EXPECT_EQ(get_shared(&e, "/versions/latest", id, old_code), 404);
    EXPECT_EQ(get_shared(&e, "", id, new_code), 200);
    EXPECT_EQ(get_shared(&e, "/versions/latest", id, new_code), 200);
    /* Audited with the owner, and neither code is written to the audit. */
    ASSERT_EQ(req(&e, "GET", "moderation/audit", e.mod, NULL), 200);
    EXPECT_STREQ(at_str(e.r.body, "action", buf, sizeof buf), "rotate_share_code");
    EXPECT_EQ(at_int(e.r.body, "actor"), e.owner_acc);
    EXPECT_EQ(at_int(e.r.body, "target"), id);
    EXPECT_EQ(at_int(e.r.body, "owner"), e.owner_acc);
    EXPECT_TRUE(strstr(e.r.body, old_code) == NULL);
    EXPECT_TRUE(strstr(e.r.body, new_code) == NULL);
    env_close(&e);
}

/* DENG-1259: rotating is for link_shared items only; every other owner state is 409. */
TEST(backend_content, share_code_rotation_needs_link_shared) {
    env e;
    env_open(&e);
    char code[64], buf[64], before[48], after[48];
    const i64 id = make_item(&e, k_three, 1);
    /* Draft. */
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_link_shared");
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    at_str(e.r.body, "share_code", before, sizeof before);
    /* Private and public. */
    const char *const states[] = {"private", "public"};
    for (u32 i = 0; i < 2; ++i) {
        ASSERT_EQ(publish(&e, id, states[i]), 200);
        EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 409);
        EXPECT_STREQ(code_of(&e.r, code), "not_link_shared");
        ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
        EXPECT_STREQ(at_str(e.r.body, "state", buf, sizeof buf), states[i]);
        at_str(e.r.body, "share_code", after, sizeof after);
        EXPECT_STREQ(after, before); /* nothing rotated */
    }
    /* A non-owner still gets 403 before the state check; link_shared works. */
    EXPECT_EQ(reqf(&e, "POST", e.player, NULL, "items/%lld/share-code/rotate", id, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_owner");
    ASSERT_EQ(publish(&e, id, "link_shared"), 200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 200);
    env_close(&e);
}

TEST(backend_content, rotated_share_codes_are_random_and_unique) {
    env e;
    env_open(&e);
    enum { N = 32 };
    static char codes[N + 1][48];
    const i64 id = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, id, "link_shared"), 200);
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", id, 0), 200);
    at_str(e.r.body, "share_code", codes[0], sizeof codes[0]);
    for (u32 i = 1; i <= N; ++i) {
        ASSERT_EQ(reqf(&e, "POST", e.owner, NULL, "items/%lld/share-code/rotate", id, 0), 200);
        at_str(e.r.body, "share_code", codes[i], sizeof codes[i]);
        ASSERT_EQ(strlen(codes[i]), 22u); /* 128 random bits, base64url */
        for (const char *p = codes[i]; *p; ++p)
            EXPECT_TRUE((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_');
        for (u32 j = 0; j < i; ++j)
            EXPECT_TRUE(strcmp(codes[i], codes[j]) != 0);
    }
    /* Another item's code is unrelated to this one's. */
    const i64 other = make_item(&e, k_three, 1);
    ASSERT_EQ(publish(&e, other, "link_shared"), 200);
    char other_code[48];
    ASSERT_EQ(reqf(&e, "GET", e.owner, NULL, "items/%lld", other, 0), 200);
    at_str(e.r.body, "share_code", other_code, sizeof other_code);
    for (u32 j = 0; j <= N; ++j)
        EXPECT_TRUE(strcmp(other_code, codes[j]) != 0);
    env_close(&e);
}

/* ---------- DENG-1256, DENG-1257: idempotent ban and moderator account state ---------- */

static i64 mod_audit_rows(env *e, const char *action, i64 account) {
    char sql[256];
    snprintf(sql, sizeof sql,
             "SELECT count(*) FROM moderation_audit WHERE tenant = 'alpha' AND action = '%s'"
             " AND target_kind = 'account' AND target = %lld",
             action, (long long)account);
    return count_rows(e, sql);
}

/* Rows of the hash-chained audit log (DBE-R37) with this action. */
static i64 chain_rows(env *e, const char *action) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT count(*) FROM audit_log WHERE action = '%s'", action);
    return count_rows(e, sql);
}

TEST(backend_content, repeat_ban_is_idempotent) {
    env e;
    env_open(&e);
    char buf[64];
    /* The first ban is unchanged: banned, a ban row and one audit row. */
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"cheating\"}", "moderation/accounts/%lld/ban",
                   e.player_acc, 0),
              200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":true") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"expires_at\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"already_banned\":false") != NULL);
    EXPECT_EQ(mod_audit_rows(&e, "ban", e.player_acc), 1);
    EXPECT_EQ(chain_rows(&e, "moderation:ban"), 1);
    /* A repeat ban, even with another reason and an expiry: 200 already_banned, the ban in force
     * unchanged, and no new audit row in either log. */
    char body[128];
    snprintf(body, sizeof body, "{\"reason\":\"again\",\"expires_at\":%lld}",
             (long long)(g_now + 50));
    ASSERT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":true") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"expires_at\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"already_banned\":true") != NULL);
    EXPECT_EQ(mod_audit_rows(&e, "ban", e.player_acc), 1);
    EXPECT_EQ(chain_rows(&e, "moderation:ban"), 1);
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_STREQ(at_str(e.r.body, "ban_reason", buf, sizeof buf), "cheating");
    EXPECT_TRUE(strstr(e.r.body, "\"ban_expires_at\":null") != NULL);
    /* Unban, then ban: a new ban and a new audit row. */
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"appeal\"}", "moderation/accounts/%lld/unban",
                   e.player_acc, 0),
              200);
    EXPECT_EQ(mod_audit_rows(&e, "unban", e.player_acc), 1);
    ASSERT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"already_banned\":false") != NULL);
    EXPECT_EQ(at_int(e.r.body, "expires_at"), g_now + 50);
    EXPECT_EQ(mod_audit_rows(&e, "ban", e.player_acc), 2);
    EXPECT_EQ(chain_rows(&e, "moderation:ban"), 2);
    /* An expired ban is no ban: banning again writes a new ban and audit row. */
    g_now += 60;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"third\"}", "moderation/accounts/%lld/ban",
                   e.player_acc, 0),
              200);
    EXPECT_TRUE(strstr(e.r.body, "\"already_banned\":false") != NULL);
    EXPECT_EQ(mod_audit_rows(&e, "ban", e.player_acc), 3);
    bool banned = false;
    ASSERT_EQ(de_backend_content_is_banned(e.ct, "alpha", e.player_acc, &banned), DE_OK);
    EXPECT_TRUE(banned);
    env_close(&e);
}

TEST(backend_content, account_state_needs_moderator) {
    env e;
    env_open(&e);
    char code[64];
    /* A plain player, the owner of another account's item, and anonymous callers cannot read. */
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "moderation/accounts/%lld", e.owner_acc, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "GET", e.owner, NULL, "moderation/accounts/%lld", e.player_acc, 0), 403);
    EXPECT_STREQ(code_of(&e.r, code), "role_required");
    EXPECT_EQ(reqf(&e, "GET", e.player, NULL, "moderation/accounts/%lld", e.player_acc, 0), 403);
    EXPECT_EQ(reqf(&e, "GET", NULL, NULL, "moderation/accounts/%lld", e.player_acc, 0), 401);
    EXPECT_TRUE(strstr(e.r.body, "\"warnings\"") == NULL);
    /* A moderator of another tenant only is not a moderator here. */
    device other;
    device_make(&other, 46);
    char alpha_tok[512];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR), DE_OK);
    ASSERT_EQ(sign_in(&e, "alpha", &other, alpha_tok, NULL), 200);
    EXPECT_EQ(reqf(&e, "GET", alpha_tok, NULL, "moderation/accounts/%lld", e.player_acc, 0), 403);
    /* A tenant admin holds the moderator role. */
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    EXPECT_EQ(reqf(&e, "GET", alpha_tok, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.player_acc);
    /* Unknown, malformed, and another tenant's only account: 404 account_not_found. */
    EXPECT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", 999999, 0), 404);
    EXPECT_STREQ(code_of(&e.r, code), "account_not_found");
    EXPECT_EQ(req(&e, "GET", "moderation/accounts/abc", e.mod, NULL), 404);
    EXPECT_STREQ(code_of(&e.r, code), "account_not_found");
    device beta_only;
    device_make(&beta_only, 47);
    i64 beta_acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &beta_only, NULL, &beta_acc), 200);
    EXPECT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", beta_acc, 0), 404);
    env_close(&e);
}

TEST(backend_content, account_state_counts_warn_ban_unban) {
    env e;
    env_open(&e);
    char buf[64];
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body,
                       "\"banned\":false,\"banned_since\":null,\"ban_expires_at\":null,"
                       "\"ban_reason\":null,\"warnings\":0,\"last_warning_at\":null") != NULL);
    /* Two warnings: counted, with the last one's time. */
    const i64 t_warn = g_now;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"spam\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              200);
    g_now += 10;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"spam\"}", "moderation/accounts/%lld/warn",
                   e.player_acc, 0),
              200);
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "warnings"), 2);
    EXPECT_EQ(at_int(e.r.body, "last_warning_at"), t_warn + 10);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":false") != NULL);
    /* A ban: banned since now, with its reason and expiry. */
    g_now += 10;
    const i64 t_ban = g_now;
    char body[128];
    snprintf(body, sizeof body, "{\"reason\":\"cheating\",\"expires_at\":%lld}",
             (long long)(t_ban + 500));
    ASSERT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 200);
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":true") != NULL);
    EXPECT_EQ(at_int(e.r.body, "banned_since"), t_ban);
    EXPECT_EQ(at_int(e.r.body, "ban_expires_at"), t_ban + 500);
    EXPECT_STREQ(at_str(e.r.body, "ban_reason", buf, sizeof buf), "cheating");
    EXPECT_EQ(at_int(e.r.body, "warnings"), 2);
    /* A repeat ban later keeps the original "since". */
    g_now += 10;
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"x\"}", "moderation/accounts/%lld/ban",
                   e.player_acc, 0),
              200);
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "banned_since"), t_ban);
    /* Unban: not banned, the warnings stay. */
    ASSERT_EQ(reqf(&e, "POST", e.mod, "{\"reason\":\"appeal\"}", "moderation/accounts/%lld/unban",
                   e.player_acc, 0),
              200);
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":false,\"banned_since\":null") != NULL);
    EXPECT_EQ(at_int(e.r.body, "warnings"), 2);
    /* An expired ban reads as not banned. */
    snprintf(body, sizeof body, "{\"reason\":\"short\",\"expires_at\":%lld}",
             (long long)(g_now + 5));
    ASSERT_EQ(reqf(&e, "POST", e.mod, body, "moderation/accounts/%lld/ban", e.player_acc, 0), 200);
    g_now += 6;
    ASSERT_EQ(reqf(&e, "GET", e.mod, NULL, "moderation/accounts/%lld", e.player_acc, 0), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"banned\":false") != NULL);
    env_close(&e);
}

/* ---------- DENG-1394: unknown top-level body fields ---------- */

static void expect_unknown(env *e, int status, const char *field) {
    char buf[64];
    EXPECT_EQ(status, 422);
    EXPECT_STREQ(at_str(e->r.body, "code", buf, sizeof buf), "unknown_field");
    EXPECT_STREQ(at_str(e->r.body, "field", buf, sizeof buf), field);
}

TEST(backend_content, unknown_body_field_is_refused) {
    env e;
    env_open(&e);
    /* items: create and patch */
    expect_unknown(&e,
                   req(&e, "POST", "items", e.owner,
                       "{\"type\":\"pf.game\",\"title\":\"T\",\"price\":499}"),
                   "price");
    expect_unknown(&e,
                   req(&e, "POST", "items", e.owner,
                       "{\"type\":\"pf.level\",\"title\":\"T\",\"price\":499}"),
                   "price");
    const i64 id = make_item(&e, k_three, 1);
    expect_unknown(&e, reqf(&e, "PATCH", e.owner, "{\"price\":499}", "items/%lld", id, 0), "price");
    expect_unknown(&e,
                   reqf(&e, "PATCH", e.owner, "{\"title\":\"X\",\"cost\":1}", "items/%lld", id, 0),
                   "cost");
    /* versions */
    expect_unknown(&e,
                   reqf(&e, "POST", e.owner, "{\"data\":\"YWFh\",\"price\":1}",
                        "items/%lld/versions", id, 0),
                   "price");
    /* uploads */
    char hex[65], body[256];
    hex_of("aaa", 3, hex);
    snprintf(body, sizeof body, "{\"size\":3,\"sha256\":\"%s\",\"price\":1}", hex);
    expect_unknown(&e, reqf(&e, "POST", e.owner, body, "items/%lld/uploads", id, 0), "price");
    /* publish */
    expect_unknown(&e,
                   reqf(&e, "POST", e.owner, "{\"state\":\"public\",\"price\":1}",
                        "items/%lld/publish", id, 0),
                   "price");
    EXPECT_EQ(publish(&e, id, "public"), 200);
    /* rating */
    expect_unknown(&e,
                   reqf(&e, "PUT", e.player, "{\"stars\":3,\"price\":1}", "items/%lld/rating", id,
                        0),
                   "price");
    /* reports */
    expect_unknown(&e,
                   reqf(&e, "POST", e.player, "{\"reason\":\"spam\",\"price\":1}",
                        "items/%lld/reports", id, 0),
                   "price");
    env_close(&e);
}

TEST(backend_content, known_body_fields_still_pass) {
    env e;
    env_open(&e);
    ASSERT_EQ(req(&e, "POST", "items", e.owner,
                  "{\"type\":\"pf.level\",\"title\":\"T\",\"description\":\"d\",\"tags\":[\"a\"]}"),
              201);
    const i64 id = at_int(e.r.body, "id");
    EXPECT_EQ(reqf(&e, "PATCH", e.owner, "{\"title\":\"U\",\"description\":\"e\",\"tags\":[]}",
                   "items/%lld", id, 0),
              200);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"data\":\"YWFh\",\"changelog\":\"c\"}",
                   "items/%lld/versions", id, 0),
              201);
    char hex[65], body[256];
    hex_of("bbb", 3, hex);
    snprintf(body, sizeof body,
             "{\"size\":3,\"sha256\":\"%s\",\"chunk_size\":3,\"changelog\":\"c\"}", hex);
    EXPECT_EQ(reqf(&e, "POST", e.owner, body, "items/%lld/uploads", id, 0), 201);
    EXPECT_EQ(reqf(&e, "POST", e.owner, "{\"state\":\"public\",\"version\":1}",
                   "items/%lld/publish", id, 0),
              200);
    EXPECT_EQ(reqf(&e, "PUT", e.player, "{\"stars\":4,\"review\":\"fine\"}", "items/%lld/rating",
                   id, 0),
              200);
    EXPECT_EQ(reqf(&e, "POST", e.player, "{\"reason\":\"spam\",\"note\":\"n\"}",
                   "items/%lld/reports", id, 0),
              201);
    env_close(&e);
}
