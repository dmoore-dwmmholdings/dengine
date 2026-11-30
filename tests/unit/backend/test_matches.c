/* de_backend match history (DENG-1094, Disegno DBE-R48) over a loopback socket. Matches are
 * recorded with de_backend_matches_record() as the session pool's on_result does; the pool path
 * itself is in test_session_pool.c. Sign-ins use the device provider; the clock is fixed.
 *
 * DBE-R48.AC1 record_and_list_own_matches       DBE-R48.AC2 other_player_and_tenant_are_refused
 * DBE-R48.AC3 paging_returns_every_match_once   DBE-R48.AC4 retention_by_age_and_count,
 *                                                           config_is_validated
 * DBE-R48.AC5 tenant_export_and_purge, account_export_and_delete
 * DBE-R48.AC6 record_and_list_own_matches (content item and version)
 * also: a match without an account seat is not stored; a record nests in a transaction. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#define T0      1700000100
#define DAY     86400
#define PLAYERS 3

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

static const u8 k_secret[32] = {1, 4, 1, 4, 2, 1, 3, 5, 6, 2, 3, 7, 3, 0, 9, 5,
                                0, 4, 8, 8, 0, 1, 6, 8, 8, 7, 2, 4, 2, 0, 9, 6};

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_matches *mh;
    bt_resp r;
    device dev[PLAYERS];
    char tok[PLAYERS][512];
    i64 acc[PLAYERS];
} env;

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

static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    g_now = T0;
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
    de_backend_matches_desc md = {0};
    md.tenancy = e->tc;
    md.clock = fake_clock;
    ASSERT_EQ(de_backend_matches_create(e->srv, &md, &e->mh), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, "alpha", NULL, NULL, 0), DE_OK);
    ASSERT_EQ(apply_config(e, "beta", NULL, NULL, 0), DE_OK);
    for (u32 i = 0; i < PLAYERS; ++i) {
        u8 seed[32];
        memset(seed, (int)(70 + i), sizeof seed);
        crypto_eddsa_key_pair(e->dev[i].sk, e->dev[i].pk, seed);
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], &e->acc[i]), 200);
    }
}

static void env_close(env *e) {
    de_backend_matches_destroy(e->mh);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
}

static int req(env *e, int who, const char *method, const char *path, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/alpha/%s", path);
    ASSERT_TRUE(at_request(e->srv, method, full, who < 0 ? NULL : e->tok[who], json, &e->r));
    return e->r.status;
}

static const u8 k_seed[32] = {0xab, 1, 2, 3};
static const u8 k_hash[32] = {0xcd, 9, 8, 7};

/* Records a finished match of `tenant` between two accounts (scores 5 and 3). */
static i64 record2(env *e, const char *tenant, i64 a, i64 b, i64 item, i64 version) {
    const i64 accounts[2] = {a, b};
    const i32 scores[2] = {5, 3};
    const de_backend_match_record rec = {.lobby_id = 900 + g_now % 100,
                                         .reason = 1,
                                         .seats = 2,
                                         .accounts = accounts,
                                         .scores = scores,
                                         .actions = 12,
                                         .seed = k_seed,
                                         .commitment = k_hash,
                                         .final_state_hash = k_hash,
                                         .content_item = item,
                                         .content_version = version};
    i64 id = 0;
    ASSERT_EQ(de_backend_matches_record(e->mh, tenant, &rec, &id), DE_OK);
    return id;
}

static i64 count_rows(env *e, const char *sql) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv), sql, &st), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    return n;
}

static u32 count_of(const char *body, const char *needle) {
    u32 n = 0;
    for (const char *p = strstr(body, needle); p; p = strstr(p + 1, needle))
        ++n;
    return n;
}

TEST(backend_matches, record_and_list_own_matches) {
    env e;
    env_open(&e);
    const i64 id = record2(&e, "alpha", e.acc[0], e.acc[1], 7, 3);
    ASSERT_TRUE(id > 0);
    ASSERT_EQ(req(&e, 1, "GET", "me/matches", NULL), 200);
    const char *b = e.r.body;
    EXPECT_EQ(at_int(b, "match_id"), id);
    EXPECT_TRUE(strstr(b, "\"reason\":\"finished\"") != NULL);
    EXPECT_TRUE(strstr(b, "\"content_item\":7,\"content_version\":3") != NULL);
    EXPECT_TRUE(strstr(b, "\"seat\":1,\"score\":3") != NULL);
    EXPECT_TRUE(strstr(b, "\"actions\":12") != NULL);
    EXPECT_TRUE(strstr(b, "\"seed\":\"ab010203") != NULL);
    EXPECT_TRUE(strstr(b, "\"final_state_hash\":\"cd090807") != NULL);
    EXPECT_TRUE(strstr(b, "\"worker_crashed\":false") != NULL);
    EXPECT_EQ(count_of(b, "\"account_id\":"), 2u);
    EXPECT_TRUE(strstr(b, "\"next_cursor\":null") != NULL);
    /* A crashed worker's match: no scores and no hashes; no content. */
    const i64 accounts[1] = {e.acc[0]};
    const de_backend_match_record crashed = {.lobby_id = 5, .reason = 3, .seats = 1,
                                             .accounts = accounts, .worker_crashed = true};
    i64 id2 = 0;
    ASSERT_EQ(de_backend_matches_record(e.mh, "alpha", &crashed, &id2), DE_OK);
    ASSERT_EQ(req(&e, 0, "GET", "me/matches", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "match_id"), id2); /* newest first */
    EXPECT_TRUE(strstr(e.r.body, "\"reason\":\"aborted\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"content_item\":null,\"content_version\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"seed\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"worker_crashed\":true") != NULL);
    EXPECT_EQ(count_of(e.r.body, "\"match_id\":"), 2u);
    EXPECT_EQ(req(&e, -1, "GET", "me/matches", NULL), 401);
    env_close(&e);
}

TEST(backend_matches, other_player_and_tenant_are_refused) {
    env e;
    env_open(&e);
    record2(&e, "alpha", e.acc[0], e.acc[1], 0, 0);
    /* A player with no seat sees nothing. */
    ASSERT_EQ(req(&e, 2, "GET", "me/matches", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":[]") != NULL);
    /* An alpha token is refused in beta. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/me/matches", e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    /* The same device in beta has its own account and sees none of alpha's matches. */
    char beta_tok[512];
    i64 beta_acc = 0;
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], beta_tok, &beta_acc), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/me/matches", beta_tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":[]") != NULL);
    /* A beta match never shows in alpha, even for an account id that exists there. */
    record2(&e, "beta", beta_acc, e.acc[2], 0, 0);
    ASSERT_EQ(req(&e, 2, "GET", "me/matches", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":[]") != NULL);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/me/matches", beta_tok, NULL, &e.r));
    EXPECT_EQ(count_of(e.r.body, "\"match_id\":"), 1u);
    env_close(&e);
}

TEST(backend_matches, paging_returns_every_match_once) {
    env e;
    env_open(&e);
    i64 ids[5];
    for (u32 i = 0; i < 5; ++i) {
        ids[i] = record2(&e, "alpha", e.acc[0], e.acc[1], 0, 0);
        ++g_now;
    }
    char path[160] = "me/matches?limit=2";
    u32 seen = 0;
    i64 last = INT64_MAX;
    for (u32 page = 0; page < 5; ++page) {
        ASSERT_EQ(req(&e, 0, "GET", path, NULL), 200);
        for (const char *p = strstr(e.r.body, "\"match_id\":"); p;
             p = strstr(p + 1, "\"match_id\":")) {
            const i64 id = strtoll(p + 11, NULL, 10);
            EXPECT_TRUE(id < last); /* newest first, no repeats */
            last = id;
            ++seen;
        }
        char cur[96];
        if (!at_str(e.r.body, "next_cursor", cur, sizeof cur) || !cur[0])
            break;
        snprintf(path, sizeof path, "me/matches?limit=2&cursor=%s", cur);
    }
    EXPECT_EQ(seen, 5u);
    EXPECT_EQ(last, ids[0]);
    EXPECT_EQ(req(&e, 0, "GET", "me/matches?cursor=bogus", NULL), 400);
    env_close(&e);
}

TEST(backend_matches, retention_by_age_and_count) {
    env e;
    env_open(&e);
    ASSERT_EQ(apply_config(&e, "alpha", ",\"match_history\":{\"keep_days\":1,\"max_per_account\":2}",
                           NULL, 0),
              DE_OK);
    for (u32 i = 0; i < 3; ++i)
        record2(&e, "alpha", e.acc[0], 0, 0, 0);
    ASSERT_EQ(req(&e, 0, "GET", "me/matches", NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"match_id\":"), 2u);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history WHERE tenant = 'alpha'"), 2);
    /* Two days later another player's match removes the old ones. */
    g_now += 2 * DAY;
    record2(&e, "alpha", e.acc[1], 0, 0, 0);
    ASSERT_EQ(sign_in(&e, "alpha", &e.dev[0], e.tok[0], NULL), 200); /* the old token expired */
    ASSERT_EQ(req(&e, 0, "GET", "me/matches", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":[]") != NULL);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history WHERE tenant = 'alpha'"), 1);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_seat WHERE tenant = 'alpha'"), 1);
    env_close(&e);
}

TEST(backend_matches, config_is_validated) {
    env e;
    env_open(&e);
    char errors[1024];
    EXPECT_NE(apply_config(&e, "alpha",
                           ",\"match_history\":{\"keep_days\":0,\"max_per_account\":10001,"
                           "\"colour\":1}",
                           errors, sizeof errors),
              DE_OK);
    EXPECT_TRUE(strstr(errors, "match_history.keep_days") != NULL);
    EXPECT_TRUE(strstr(errors, "match_history.max_per_account") != NULL);
    EXPECT_TRUE(strstr(errors, "unknown key") != NULL);
    EXPECT_NE(apply_config(&e, "alpha", ",\"match_history\":[]", errors, sizeof errors), DE_OK);
    env_close(&e);
}

TEST(backend_matches, tenant_export_and_purge) {
    env e;
    env_open(&e);
    record2(&e, "alpha", e.acc[0], e.acc[1], 7, 3);
    record2(&e, "beta", e.acc[0], 0, 0, 0);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.acc[0]), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/alpha/export", e.tok[0], "{}",
                           &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":{\"matches\":[{") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"final_state_hash\":\"cd090807") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"content_item\":7,\"content_version\":3") != NULL);
    EXPECT_EQ(count_of(e.r.body, "\"seat\":"), 2u);
    char rc[64], path[128];
    at_str(e.r.body, "removal_code", rc, sizeof rc);
    snprintf(path, sizeof path, "/v1/_admin/tenants/alpha?confirm=%s", rc);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history WHERE tenant = 'alpha'"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_seat WHERE tenant = 'alpha'"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_config WHERE tenant = 'alpha'"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history WHERE tenant = 'beta'"), 1);
    env_close(&e);
}

TEST(backend_matches, account_export_and_delete) {
    env e;
    env_open(&e);
    record2(&e, "alpha", e.acc[0], e.acc[1], 0, 0); /* shared */
    record2(&e, "alpha", e.acc[0], 0, 0, 0);        /* only player 0 */
    ASSERT_EQ(req(&e, 0, "GET", "me/export", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":{\"matches\":[{") != NULL);
    char other[64];
    snprintf(other, sizeof other, "\"account_id\":%lld", (long long)e.acc[1]);
    EXPECT_TRUE(strstr(e.r.body, other) == NULL); /* the other player's account stays out */
    ASSERT_EQ(req(&e, 0, "DELETE", "me", NULL), 204);
    char sql[160];
    snprintf(sql, sizeof sql,
             "SELECT COUNT(*) FROM match_seat WHERE tenant = 'alpha' AND account_id = %lld",
             (long long)e.acc[0]);
    EXPECT_EQ(count_rows(&e, sql), 0);
    /* The shared match stays for player 1; the solo match is gone. */
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history WHERE tenant = 'alpha'"), 1);
    ASSERT_EQ(req(&e, 1, "GET", "me/matches", NULL), 200);
    EXPECT_EQ(count_of(e.r.body, "\"match_id\":"), 1u);
    EXPECT_EQ(count_of(e.r.body, "\"account_id\":"), 1u);
    env_close(&e);
}

TEST(backend_matches, no_account_seat_is_not_stored_and_record_nests) {
    env e;
    env_open(&e);
    const i64 bots[2] = {0, -1};
    const de_backend_match_record rec = {.lobby_id = 1, .reason = 2, .seats = 2,
                                         .accounts = bots};
    i64 id = 7;
    ASSERT_EQ(de_backend_matches_record(e.mh, "alpha", &rec, &id), DE_OK);
    EXPECT_EQ(id, 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history"), 0);
    /* Inside a caller's transaction the record joins it; a rollback undoes it. */
    de_backend_db *db = de_backend_server_db(e.srv);
    ASSERT_EQ(de_backend_db_begin(db), DE_OK);
    EXPECT_TRUE(record2(&e, "alpha", e.acc[0], 0, 0, 0) > 0);
    ASSERT_EQ(de_backend_db_rollback(db), DE_OK);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM match_history"), 0);
    env_close(&e);
}
