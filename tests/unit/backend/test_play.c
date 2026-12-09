/* de_backend lobbies, matchmaking, join tickets, leaderboards and cloud saves over a loopback
 * socket (DENG-952, Disegno DBE-R13, DBE-R14, DBE-R15). Sign-ins use the device provider; the clock
 * is fixed.
 *
 * DBE-R13.AC1 lobby_never_overfills           DBE-R13.AC2 queue_matches_equal_keys_only
 * DBE-R13.AC3 join_code_expires               DBE-R14.AC1 client_score_is_forbidden
 * DBE-R14.AC2 weekly_reset_keeps_past_period  DBE-R15.AC1 stale_save_is_a_conflict
 * DBE-R15.AC2 oversized_save_is_413
 * also: route audit, tickets once only, tenant isolation, config, export and purge. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

/* Tuesday 2023-11-14 22:15 UTC. The weekly period from Monday 00:00 starts at 1699833600. */
#define T0         1700000100
#define WEEK_START 1699833600
#define WEEK       (7 * 86400)
#define PLAYERS    4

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

static const u8 k_secret[32] = {2, 7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9, 0, 4, 5,
                                2, 3, 5, 3, 6, 0, 2, 8, 7, 4, 7, 1, 3, 5, 2, 6};

static i64 g_op; /* the account that is a deployment operator */

static de_result is_operator(i64 account, bool *op, void *user) {
    (void)user;
    *op = account == g_op;
    return DE_OK;
}

static i64 g_pick; /* the session host the hook picks; 0 = none */

static i64 pick_host(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count,
                     void *user) {
    (void)tenant, (void)lobby_id, (void)accounts, (void)count, (void)user;
    return g_pick;
}

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_lobbies *lob;
    de_backend_leaderboards *lb;
    de_backend_saves *sv;
    de_backend_session_host_api *shapi;
    bt_resp r;
    device dev[PLAYERS];
    char tok[PLAYERS][512];
    i64 acc[PLAYERS];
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

/* Applies the config of `id`; `extra` is more sections (",\"lobbies\":{...}") or NULL. */
static de_result apply_config(env *e, const char *id, const char *extra, char *errors,
                              size_t cap) {
    char cfg[2048];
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
    ",\"lobbies\":{\"min_seats\":2,\"max_seats\":4,\"queue_fields\":[\"mode\",\"size\"],"
    "\"size_field\":\"size\",\"join_code_ttl_s\":600}"
    ",\"leaderboards\":{\"boards\":{\"weekly\":{\"order\":\"desc\",\"reset\":\"weekly\","
    "\"reset_weekday\":1,\"reset_hour\":0},\"speed\":{\"order\":\"asc\",\"reset\":\"none\","
    "\"per_content\":true}}}"
    ",\"saves\":{\"max_bytes\":16,\"max_slots\":2}";

/* DENG-1356: the saves ceilings env_open passes (zeroed = the defaults). */
static de_backend_saves_limits g_limits;
static const de_allocator *g_srv_alloc; /* the server's allocator (DENG-1359); NULL = the heap */

static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    g_now = T0;
    g_pick = 0;
    de_backend_server_desc d = {0};
    d.allocator = g_srv_alloc;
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
    de_backend_lobbies_desc ld = {0};
    ld.auth = e->auth;
    ld.tenancy = e->tc;
    ld.assign_host = pick_host;
    ld.clock = fake_clock;
    ASSERT_EQ(de_backend_lobbies_create(e->srv, &ld, &e->lob), DE_OK);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = e->tc;
    bd.clock = fake_clock;
    ASSERT_EQ(de_backend_leaderboards_create(e->srv, &bd, &e->lb), DE_OK);
    de_backend_saves_desc sd = {0};
    sd.tenancy = e->tc;
    sd.clock = fake_clock;
    sd.limits = g_limits;
    ASSERT_EQ(de_backend_saves_create(e->srv, &sd, &e->sv), DE_OK);
    const de_backend_session_host_api_desc shd = {e->auth, e->lob, e->lb};
    ASSERT_EQ(de_backend_session_host_api_create(e->srv, &shd, &e->shapi), DE_OK);
    g_op = 0;
    de__auth_set_operator_check(e->auth, is_operator, NULL);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, "alpha", k_alpha_cfg, NULL, 0), DE_OK);
    ASSERT_EQ(apply_config(e, "beta", NULL, NULL, 0), DE_OK);
    for (u32 i = 0; i < PLAYERS; ++i) {
        device_make(&e->dev[i], (u8)(40 + i));
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], &e->acc[i]), 200);
    }
    g_op = e->acc[0]; /* player 0 is the deployment operator */
}

static void env_close(env *e) {
    de_backend_session_host_api_destroy(e->shapi);
    de_backend_saves_destroy(e->sv);
    de_backend_leaderboards_destroy(e->lb);
    de_backend_lobbies_destroy(e->lob);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
}

/* Sends `method /v1/alpha/<path>` as player `who`; returns the status. */
static int req(env *e, int who, const char *method, const char *path, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/alpha/%s", path);
    ASSERT_TRUE(at_request(e->srv, method, full, e->tok[who], json, &e->r));
    return e->r.status;
}

static int reqf(env *e, int who, const char *method, const char *json, const char *fmt, i64 a) {
    char path[192];
    snprintf(path, sizeof path, fmt, (long long)a);
    return req(e, who, method, path, json);
}

/* Moves the clock and signs every player in again (access tokens are short-lived). */
static void advance_to(env *e, i64 t) {
    g_now = t;
    for (u32 i = 0; i < PLAYERS; ++i)
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], NULL), 200);
}

/* A lobby of player 0's; returns its id and its join code in `code`. */
static i64 make_lobby(env *e, const char *body, char code[16]) {
    ASSERT_EQ(req(e, 0, "POST", "lobbies", body), 201);
    if (code)
        at_str(e->r.body, "join_code", code, 16);
    return at_int(e->r.body, "id");
}

static int join_code(env *e, int who, const char *code) {
    char body[64];
    snprintf(body, sizeof body, "{\"code\":\"%s\"}", code);
    return req(e, who, "POST", "lobbies/join", body);
}

/* ---------- general ---------- */

TEST(backend_play, route_audit_clean) {
    env e;
    env_open(&e);
    EXPECT_EQ(de_backend_server_audit_routes(e.srv, NULL, NULL), 0u);
    env_close(&e);
}

TEST(backend_play, routes_need_a_token) {
    env e;
    env_open(&e);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/alpha/lobbies", NULL, "{}", &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/saves", NULL, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/leaderboards/weekly", NULL, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    env_close(&e);
}

/* ---------- lobbies (DBE-R13) ---------- */

TEST(backend_play, lobby_never_overfills) {
    env e;
    env_open(&e);
    char code[64], jc[16];
    /* The tenant's max_seats is 4: a lobby may not ask for more. */
    EXPECT_EQ(req(&e, 0, "POST", "lobbies", "{\"max_seats\":5}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "too_many_seats");
    EXPECT_EQ(req(&e, 0, "POST", "lobbies", "{\"min_seats\":1}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_seats");
    const i64 id = make_lobby(&e, "{\"max_seats\":2,\"settings\":{\"map\":\"cave\",\"n\":[1,2]}}",
                              jc);
    EXPECT_TRUE(strstr(e.r.body, "\"settings\":{\"map\":\"cave\",\"n\":[1,2]}") != NULL);
    EXPECT_EQ(strlen(jc), 6u);
    EXPECT_EQ(join_code(&e, 1, jc), 200);
    EXPECT_EQ(join_code(&e, 1, jc), 200); /* already seated: no second seat */
    EXPECT_EQ(join_code(&e, 2, jc), 409);
    EXPECT_STREQ(code_of(&e.r, code), "lobby_full");
    /* An invite does not get past a full lobby either. */
    char body[64];
    snprintf(body, sizeof body, "{\"account_id\":%lld}", (long long)e.acc[3]);
    EXPECT_EQ(reqf(&e, 0, "POST", body, "lobbies/%lld/invites", id), 201);
    EXPECT_EQ(reqf(&e, 3, "GET", NULL, "lobbies/%lld", id), 200);
    EXPECT_EQ(reqf(&e, 3, "POST", "{}", "lobbies/%lld/join", id), 409);
    EXPECT_STREQ(code_of(&e.r, code), "lobby_full");
    /* PATCH cannot raise max_seats above the tenant's or drop it below the seated count. */
    EXPECT_EQ(reqf(&e, 0, "PATCH", "{\"max_seats\":9}", "lobbies/%lld", id), 422);
    EXPECT_EQ(reqf(&e, 1, "PATCH", "{\"max_seats\":3}", "lobbies/%lld", id), 403);
    EXPECT_EQ(reqf(&e, 0, "PATCH", "{\"max_seats\":3}", "lobbies/%lld", id), 200);
    EXPECT_EQ(reqf(&e, 3, "POST", "{}", "lobbies/%lld/join", id), 200);
    EXPECT_EQ(at_int(e.r.body, "max_seats"), 3);
    EXPECT_TRUE(strstr(e.r.body, "\"invites\":[]") != NULL);
    EXPECT_EQ(join_code(&e, 2, jc), 409);
    /* Outsiders do not see the lobby. */
    EXPECT_EQ(reqf(&e, 2, "GET", NULL, "lobbies/%lld", id), 404);
    env_close(&e);
}

TEST(backend_play, join_code_expires) {
    env e;
    env_open(&e);
    char code[64], jc[16], jc2[16];
    EXPECT_EQ(join_code(&e, 1, "ZZZZZZ"), 404);
    EXPECT_STREQ(code_of(&e.r, code), "join_code_unknown");
    make_lobby(&e, "{}", jc);
    /* alpha's join_code_ttl_s is 600. */
    g_now = T0 + 599;
    EXPECT_EQ(join_code(&e, 1, jc), 200);
    g_now = T0 + 600;
    EXPECT_EQ(join_code(&e, 2, jc), 410);
    EXPECT_STREQ(code_of(&e.r, code), "join_code_expired");
    EXPECT_TRUE(strstr(e.r.body, "\"join_code\":null") == NULL);
    /* Starting a lobby ends its code at once. */
    advance_to(&e, T0 + 1000);
    const i64 id = make_lobby(&e, "{}", jc2);
    EXPECT_EQ(join_code(&e, 1, jc2), 200);
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/start", id), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"join_code\":null") != NULL);
    EXPECT_EQ(join_code(&e, 2, jc2), 410);
    /* Lower case is accepted. */
    char lower[16];
    const i64 id3 = make_lobby(&e, "{}", lower);
    for (char *p = lower; *p; ++p)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    EXPECT_EQ(join_code(&e, 2, lower), 200);
    EXPECT_EQ(at_int(e.r.body, "id"), id3);
    env_close(&e);
}

TEST(backend_play, start_rules_and_host_handover) {
    env e;
    env_open(&e);
    char code[64], jc[16];
    const i64 id = make_lobby(&e, "{}", jc);
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/start", id), 409);
    EXPECT_STREQ(code_of(&e.r, code), "not_enough_players");
    EXPECT_EQ(join_code(&e, 1, jc), 200);
    EXPECT_EQ(join_code(&e, 2, jc), 200);
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/start", id), 403);
    EXPECT_STREQ(code_of(&e.r, code), "not_host");
    /* The host leaves: the next seat (player 1) hosts. */
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/leave", id), 204);
    EXPECT_EQ(reqf(&e, 1, "GET", NULL, "lobbies/%lld", id), 200);
    EXPECT_EQ(at_int(e.r.body, "host"), e.acc[1]);
    g_pick = e.acc[2];
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/start", id), 200);
    EXPECT_EQ(at_int(e.r.body, "session_host"), e.acc[2]);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"started\"") != NULL);
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/start", id), 409);
    EXPECT_STREQ(code_of(&e.r, code), "lobby_not_open");
    /* A pick outside the lobby falls back to the host. */
    g_pick = 999999;
    const i64 id2 = make_lobby(&e, "{}", jc);
    EXPECT_EQ(join_code(&e, 3, jc), 200);
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/start", id2), 200);
    EXPECT_EQ(at_int(e.r.body, "session_host"), e.acc[0]);
    /* The last player out closes the lobby. */
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/leave", id2), 204);
    EXPECT_EQ(reqf(&e, 3, "POST", "{}", "lobbies/%lld/leave", id2), 204);
    EXPECT_EQ(req(&e, 3, "GET", "lobbies/mine", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"lobbies\":[]") != NULL);
    env_close(&e);
}

TEST(backend_play, join_ticket_is_single_use_and_short_lived) {
    env e;
    env_open(&e);
    char code[64], jc[16], ticket[128], ticket2[128];
    const i64 id = make_lobby(&e, "{}", jc);
    EXPECT_EQ(join_code(&e, 1, jc), 200);
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/ticket", id), 409);
    EXPECT_STREQ(code_of(&e.r, code), "lobby_not_started");
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/start", id), 200);
    EXPECT_EQ(reqf(&e, 2, "POST", "{}", "lobbies/%lld/ticket", id), 404);
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/ticket", id), 201);
    at_str(e.r.body, "ticket", ticket, sizeof ticket);
    EXPECT_EQ(at_int(e.r.body, "expires_in"), 60);
    EXPECT_EQ(strlen(ticket), 43u);
    de_backend_join_ticket jt;
    EXPECT_EQ(de_backend_lobbies_redeem_ticket(e.lob, "beta", ticket, &jt), DE_ERR_NOT_FOUND);
    de_error_clear();
    ASSERT_EQ(de_backend_lobbies_redeem_ticket(e.lob, "alpha", ticket, &jt), DE_OK);
    EXPECT_EQ(jt.lobby_id, id);
    EXPECT_EQ(jt.account_id, e.acc[1]);
    EXPECT_EQ(jt.seat, 2);
    EXPECT_EQ(de_backend_lobbies_redeem_ticket(e.lob, "alpha", ticket, &jt), DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/ticket", id), 201);
    at_str(e.r.body, "ticket", ticket2, sizeof ticket2);
    g_now = T0 + 60;
    EXPECT_EQ(de_backend_lobbies_redeem_ticket(e.lob, "alpha", ticket2, &jt), DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(de_backend_lobbies_redeem_ticket(e.lob, "alpha", "nope", &jt), DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(de_backend_lobbies_close(e.lob, "alpha", id), DE_OK);
    EXPECT_EQ(reqf(&e, 0, "GET", NULL, "lobbies/%lld", id), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"closed\"") != NULL);
    EXPECT_EQ(de_backend_lobbies_close(e.lob, "beta", id), DE_ERR_NOT_FOUND);
    de_error_clear();
    env_close(&e);
}

/* ---------- matchmaking (DBE-R13.AC2) ---------- */

TEST(backend_play, queue_matches_equal_keys_only) {
    env e;
    env_open(&e);
    char code[64];
    EXPECT_EQ(req(&e, 0, "POST", "matchmaking/queue", "{\"key\":{\"mode\":\"duel\"}}"), 422);
    EXPECT_STREQ(code_of(&e.r, code), "invalid_key");
    EXPECT_EQ(req(&e, 0, "POST", "matchmaking/queue",
                  "{\"key\":{\"mode\":\"duel\",\"size\":9}}"),
              422);
    EXPECT_EQ(req(&e, 0, "POST", "matchmaking/queue",
                  "{\"key\":{\"mode\":\"du el\",\"size\":2}}"),
              422);
    EXPECT_EQ(req(&e, 0, "POST", "matchmaking/queue",
                  "{\"key\":{\"size\":2,\"mode\":\"duel\"}}"),
              202);
    EXPECT_TRUE(strstr(e.r.body, "\"status\":\"queued\"") != NULL);
    /* A different mode or size never meets player 0. */
    EXPECT_EQ(req(&e, 1, "POST", "matchmaking/queue",
                  "{\"key\":{\"mode\":\"race\",\"size\":2}}"),
              202);
    EXPECT_EQ(req(&e, 2, "POST", "matchmaking/queue",
                  "{\"key\":{\"mode\":\"duel\",\"size\":3}}"),
              202);
    EXPECT_EQ(req(&e, 0, "GET", "matchmaking/queue", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"status\":\"queued\"") != NULL);
    /* An equal key (any field order) matches; the oldest entry hosts. */
    EXPECT_EQ(req(&e, 3, "POST", "matchmaking/queue",
                  "{\"key\":{\"mode\":\"duel\",\"size\":2}}"),
              200);
    EXPECT_TRUE(strstr(e.r.body, "\"status\":\"matched\"") != NULL);
    const i64 id = at_int(e.r.body, "lobby_id");
    EXPECT_TRUE(id > 0);
    EXPECT_EQ(req(&e, 0, "GET", "matchmaking/queue", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "lobby_id"), id);
    EXPECT_EQ(reqf(&e, 3, "GET", NULL, "lobbies/%lld", id), 200);
    EXPECT_EQ(at_int(e.r.body, "host"), e.acc[0]);
    EXPECT_TRUE(strstr(e.r.body, "\"match_key\":\"mode=s:duel;size=i:2;\"") != NULL);
    EXPECT_EQ(reqf(&e, 1, "GET", NULL, "lobbies/%lld", id), 404);
    EXPECT_EQ(reqf(&e, 2, "GET", NULL, "lobbies/%lld", id), 404);
    EXPECT_EQ(req(&e, 1, "GET", "matchmaking/queue", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"status\":\"queued\"") != NULL);
    EXPECT_EQ(req(&e, 1, "DELETE", "matchmaking/queue", NULL), 204);
    EXPECT_EQ(req(&e, 1, "GET", "matchmaking/queue", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"status\":\"none\"") != NULL);
    env_close(&e);
}

/* ---------- leaderboards (DBE-R14) ---------- */

TEST(backend_play, client_score_is_forbidden) {
    env e;
    env_open(&e);
    char code[64];
    EXPECT_EQ(req(&e, 0, "POST", "leaderboards/weekly/scores", "{\"score\":100}"), 403);
    EXPECT_STREQ(code_of(&e.r, code), "score_forbidden");
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"entries\":[]") != NULL);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/nope", NULL), 404);
    EXPECT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "nope", 0, e.acc[0], 1),
              DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(de_backend_leaderboards_submit(e.lb, "beta", "weekly", 0, e.acc[0], 1),
              DE_ERR_NOT_FOUND);
    de_error_clear();
    env_close(&e);
}

TEST(backend_play, weekly_reset_keeps_past_period) {
    env e;
    env_open(&e);
    i64 start = 0, end = 0;
    ASSERT_EQ(de_backend_leaderboards_period(e.lb, "alpha", "weekly", T0, &start, &end), DE_OK);
    EXPECT_EQ(start, WEEK_START);
    EXPECT_EQ(end, WEEK_START + WEEK);
    for (int i = 0; i < PLAYERS; ++i)
        ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[i],
                                                 100 * (i + 1)),
                  DE_OK);
    /* best of a desc board: a lower score does not replace a higher one. */
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[3], 5), DE_OK);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly?limit=2", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "period_start"), WEEK_START);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[3]);
    EXPECT_EQ(at_int(e.r.body, "score"), 400);
    char next[96];
    ASSERT_TRUE(at_str(e.r.body, "next_cursor", next, sizeof next) != NULL);
    EXPECT_EQ(strncmp(next, "c1.", 3), 0); /* a keyset cursor (DBE-R28.AC1) */
    EXPECT_TRUE(strstr(e.r.body, "\"me\":{\"rank\":4,\"score\":100}") != NULL);
    char page2[160];
    snprintf(page2, sizeof page2, "leaderboards/weekly?limit=2&cursor=%s", next);
    EXPECT_EQ(req(&e, 0, "GET", page2, NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"rank\":3") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"next_cursor\":null") != NULL);
    /* A plain rank number still works as a cursor. */
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly?limit=2&cursor=2", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"rank\":3") != NULL);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly?range=around&limit=1", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "rank"), 4);
    char path[128];
    snprintf(path, sizeof path, "leaderboards/weekly?range=friends&accounts=%lld",
             (long long)e.acc[2]);
    EXPECT_EQ(req(&e, 0, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[2]);
    EXPECT_TRUE(strstr(e.r.body, "\"rank\":2") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"rank\":3") == NULL);
    /* Monday 00:00 next week: a new period; the old one stays readable. */
    advance_to(&e, WEEK_START + WEEK);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[1], 7), DE_OK);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "period_start"), WEEK_START + WEEK);
    EXPECT_EQ(at_int(e.r.body, "score"), 7);
    EXPECT_TRUE(strstr(e.r.body, "\"me\":null") != NULL);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly?period=previous", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "period_start"), WEEK_START);
    EXPECT_EQ(at_int(e.r.body, "score"), 400);
    snprintf(path, sizeof path, "leaderboards/weekly?period=%lld", (long long)WEEK_START);
    EXPECT_EQ(req(&e, 0, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "score"), 400);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly?period=12345", NULL), 422);
    env_close(&e);
}

TEST(backend_play, per_content_ascending_board) {
    env e;
    env_open(&e);
    EXPECT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "speed", 0, e.acc[0], 50),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "speed", 7, e.acc[0], 50), DE_OK);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "speed", 7, e.acc[1], 40), DE_OK);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "speed", 8, e.acc[2], 10), DE_OK);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "speed", 7, e.acc[0], 30), DE_OK);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/speed", NULL), 422);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/speed?content=7", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[0]);
    EXPECT_EQ(at_int(e.r.body, "score"), 30);
    EXPECT_TRUE(strstr(e.r.body, "\"period_end\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"score\":10") == NULL);
    env_close(&e);
}

/* ---------- saves (DBE-R15) ---------- */

TEST(backend_play, stale_save_is_a_conflict) {
    env e;
    env_open(&e);
    char code[64];
    EXPECT_EQ(req(&e, 0, "GET", "saves/main", NULL), 404);
    EXPECT_STREQ(code_of(&e.r, code), "save_not_found");
    /* "YWFh" = "aaa", "YmJi" = "bbb". */
    EXPECT_EQ(req(&e, 0, "PUT", "saves/main",
                  "{\"schema\":\"pf.save.1\",\"base_version\":0,\"data\":\"YWFh\"}"),
              200);
    EXPECT_EQ(at_int(e.r.body, "version"), 1);
    EXPECT_EQ(at_int(e.r.body, "size"), 3);
    char hash[80];
    at_str(e.r.body, "hash", hash, sizeof hash);
    EXPECT_STREQ(hash, "9834876dcfb05cb167a5c24953eba58c4ac89b1adf57f28f2f9d09af107ee8f0");
    EXPECT_EQ(req(&e, 0, "PUT", "saves/main",
                  "{\"schema\":\"pf.save.1\",\"base_version\":1,\"data\":\"YmJi\"}"),
              200);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* A second device still at version 1: 409 with both versions and the current save. */
    EXPECT_EQ(req(&e, 0, "PUT", "saves/main",
                  "{\"schema\":\"pf.save.1\",\"base_version\":1,\"data\":\"YWFh\"}"),
              409);
    EXPECT_STREQ(code_of(&e.r, code), "version_conflict");
    EXPECT_EQ(at_int(e.r.body, "base_version"), 1);
    EXPECT_EQ(at_int(e.r.body, "current_version"), 2);
    EXPECT_TRUE(strstr(e.r.body, "\"data\":\"YmJi\"") != NULL);
    EXPECT_EQ(req(&e, 0, "GET", "saves/main", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    EXPECT_TRUE(strstr(e.r.body, "\"data\":\"YmJi\"") != NULL);
    /* Another player has no such slot. */
    EXPECT_EQ(req(&e, 1, "GET", "saves/main", NULL), 404);
    /* Delete needs the current version. */
    EXPECT_EQ(req(&e, 0, "DELETE", "saves/main?version=1", NULL), 409);
    EXPECT_EQ(req(&e, 0, "DELETE", "saves/main?version=2", NULL), 204);
    EXPECT_EQ(req(&e, 0, "GET", "saves", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"slots\":[]") != NULL);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/Bad",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"YWFh\"}"),
              422);
    env_close(&e);
}

/* PUT of a save of `n` zero bytes to slot `slot`; returns the status. */
static int put_zeros(env *e, const char *slot, size_t n, int base) {
    const size_t text = (n * 4 + 2) / 3;
    char *body = (char *)malloc(text + 128);
    ASSERT_TRUE(body != NULL);
    int off = snprintf(body, 100, "{\"schema\":\"s\",\"base_version\":%d,\"data\":\"", base);
    memset(body + off, 'A', text);
    memcpy(body + off + text, "\"}", 3);
    char path[96];
    snprintf(path, sizeof path, "/v1/alpha/saves/%s", slot);
    /* at_request caps a request at 64 KiB; a large save needs the raw sender. */
    const bool ok = at_request_raw(e->srv, "PUT", path, e->tok[0], "application/json", body,
                                   (size_t)off + text + 2, &e->r);
    free(body);
    ASSERT_TRUE(ok);
    return e->r.status;
}

static de_result apply_saves(env *e, const char *id, const char *saves, char *errors) {
    char extra[128];
    snprintf(extra, sizeof extra, ",\"saves\":%s", saves);
    return apply_config(e, id, extra, errors, 256);
}

TEST(backend_play, limit_is_in_the_error_body) {
    env e;
    g_limits = (de_backend_saves_limits){0};
    env_open(&e);
    EXPECT_EQ(put_zeros(&e, "big", 17, 0), 413);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":16") != NULL);
    EXPECT_EQ(put_zeros(&e, "a", 3, 0), 200);
    EXPECT_EQ(put_zeros(&e, "b", 3, 0), 200);
    EXPECT_EQ(put_zeros(&e, "c", 3, 0), 422);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":2") != NULL);
    env_close(&e);
}

TEST(backend_play, tenant_raises_limits_within_the_ceiling) {
    env e;
    char errs[256];
    g_limits = (de_backend_saves_limits){0};
    env_open(&e);
    /* The default ceiling is 4 MiB and 256 slots: a tenant may not go past it. */
    EXPECT_NE(apply_saves(&e, "gamma", "{\"max_bytes\":4194305}", errs), DE_OK);
    EXPECT_TRUE(strstr(errs, "saves.max_bytes") != NULL);
    EXPECT_NE(apply_saves(&e, "gamma", "{\"max_slots\":257}", errs), DE_OK);
    EXPECT_EQ(apply_saves(&e, "gamma", "{\"max_bytes\":4194304,\"max_slots\":256}", errs), DE_OK);
    env_close(&e);
}

TEST(backend_play, large_save_when_tenant_allows) {
    env e;
    char errs[256];
    g_limits = (de_backend_saves_limits){0};
    env_open(&e);
    /* alpha keeps max_bytes 16. Switch it to 3 MiB and 3 slots (a config at the next version). */
    ASSERT_EQ(apply_saves(&e, "alpha", "{\"max_bytes\":3145728,\"max_slots\":3}", errs), DE_OK);
    /* 2 MiB is over today's 1 MiB default and under the tenant's 3 MiB. */
    EXPECT_EQ(put_zeros(&e, "pkg", 2097152, 0), 200);
    EXPECT_EQ(at_int(e.r.body, "size"), 2097152);
    /* Compare-and-set still conflicts on a stale base (the 409 body holds the current save, so
     * this one is small enough for the test client's response buffer). */
    EXPECT_EQ(put_zeros(&e, "cas", 12000, 0), 200);
    EXPECT_EQ(put_zeros(&e, "cas", 12000, 0), 409);
    EXPECT_STREQ(code_of(&e.r, errs), "version_conflict");
    EXPECT_EQ(put_zeros(&e, "cas", 12000, 1), 200);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* Over the tenant's limit is refused, with the limit. */
    EXPECT_EQ(put_zeros(&e, "huge", 3145729, 0), 413);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":3145728") != NULL);
    /* A slot beyond max_slots 3 (pkg, cas, s3) is refused. */
    EXPECT_EQ(put_zeros(&e, "s3", 1, 0), 200);
    EXPECT_EQ(put_zeros(&e, "s4", 1, 0), 422);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":3") != NULL);
    env_close(&e);
}

TEST(backend_play, server_ceilings_are_configurable) {
    env e;
    char errs[256];
    g_limits = (de_backend_saves_limits){.max_bytes_ceiling = 2097152, .max_slots_ceiling = 8};
    env_open(&e);
    EXPECT_NE(apply_saves(&e, "gamma", "{\"max_bytes\":2097153}", errs), DE_OK);
    EXPECT_TRUE(strstr(errs, "1..2097152") != NULL);
    EXPECT_NE(apply_saves(&e, "gamma", "{\"max_slots\":9}", errs), DE_OK);
    EXPECT_EQ(apply_saves(&e, "gamma", "{\"max_bytes\":2097152,\"max_slots\":8}", errs), DE_OK);
    env_close(&e);
    /* A raised ceiling lets a tenant go past the old 4 MiB / 256. */
    g_limits = (de_backend_saves_limits){.max_bytes_ceiling = 6291456, .max_slots_ceiling = 1000};
    env_open(&e);
    EXPECT_EQ(apply_saves(&e, "gamma", "{\"max_bytes\":6291456,\"max_slots\":1000}", errs), DE_OK);
    env_close(&e);
    g_limits = (de_backend_saves_limits){0};
}

TEST(backend_play, oversized_save_is_413) {
    env e;
    env_open(&e);
    char code[64];
    /* alpha's max_bytes is 16. */
    char data[64], body[160];
    memset(data, 'Q', 23);
    data[23] = '\0'; /* 23 base64url characters = 17 bytes */
    snprintf(body, sizeof body, "{\"schema\":\"s\",\"base_version\":0,\"data\":\"%s\"}", data);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/big", body), 413);
    EXPECT_STREQ(code_of(&e.r, code), "save_too_large");
    data[22] = '\0'; /* 22 characters = 16 bytes */
    data[21] = 'A';
    snprintf(body, sizeof body, "{\"schema\":\"s\",\"base_version\":0,\"data\":\"%s\"}", data);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/big", body), 200);
    EXPECT_EQ(at_int(e.r.body, "size"), 16);
    /* max_slots is 2. */
    EXPECT_EQ(req(&e, 0, "PUT", "saves/two",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"YWFh\"}"),
              200);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/three",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"YWFh\"}"),
              422);
    EXPECT_STREQ(code_of(&e.r, code), "too_many_slots");
    EXPECT_EQ(req(&e, 0, "PUT", "saves/two",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"!!\"}"),
              422);
    env_close(&e);
}

/* ---------- tenants ---------- */

TEST(backend_play, other_tenant_sees_nothing) {
    env e;
    env_open(&e);
    char jc[16], tok[512];
    const i64 id = make_lobby(&e, "{}", jc);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/main",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"YWFh\"}"),
              200);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[0], 9), DE_OK);
    ASSERT_EQ(sign_in(&e, "beta", &e.dev[0], tok, NULL), 200);
    char path[96];
    snprintf(path, sizeof path, "/v1/beta/lobbies/%lld", (long long)id);
    ASSERT_TRUE(at_request(e.srv, "GET", path, tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/saves/main", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/leaderboards/weekly", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    char body[48];
    snprintf(body, sizeof body, "{\"code\":\"%s\"}", jc);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/beta/lobbies/join", tok, body, &e.r));
    EXPECT_EQ(e.r.status, 404);
    /* A token of alpha's is not good in beta. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/saves", e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    /* beta uses the defaults: 8 seats. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/beta/lobbies", tok, "{\"max_seats\":8}", &e.r));
    EXPECT_EQ(e.r.status, 201);
    env_close(&e);
}

TEST(backend_play, config_is_validated) {
    env e;
    env_open(&e);
    char errors[2048];
    EXPECT_NE(apply_config(&e, "alpha",
                           ",\"lobbies\":{\"min_seats\":5,\"max_seats\":65,\"colour\":1,"
                           "\"queue_fields\":[\"Mode\"],\"size_field\":\"size\","
                           "\"join_code_ttl_s\":3600}"
                           ",\"leaderboards\":{\"boards\":{\"x\":{\"order\":\"up\","
                           "\"reset\":\"yearly\",\"reset_weekday\":8}}}"
                           ",\"saves\":{\"max_bytes\":4194305,\"max_slots\":0}",
                           errors, sizeof errors),
              DE_OK);
    EXPECT_TRUE(strstr(errors, "lobbies.max_seats") != NULL);
    EXPECT_TRUE(strstr(errors, "lobbies.queue_fields") != NULL);
    EXPECT_TRUE(strstr(errors, "lobbies.join_code_ttl_s") != NULL);
    EXPECT_TRUE(strstr(errors, "leaderboards.boards.x") != NULL);
    EXPECT_TRUE(strstr(errors, "saves.max_bytes") != NULL);
    EXPECT_TRUE(strstr(errors, "saves.max_slots") != NULL);
    /* The refused config left the old one in place. */
    EXPECT_EQ(req(&e, 0, "POST", "lobbies", "{\"max_seats\":5}"), 422);
    /* Dropping the sections restores the defaults. */
    ASSERT_EQ(apply_config(&e, "alpha", NULL, NULL, 0), DE_OK);
    EXPECT_EQ(req(&e, 0, "POST", "lobbies", "{\"max_seats\":8}"), 201);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly", NULL), 404);
    env_close(&e);
}

TEST(backend_play, export_and_purge) {
    env e;
    env_open(&e);
    char jc[16];
    make_lobby(&e, "{\"settings\":{\"m\":1}}", jc);
    EXPECT_EQ(req(&e, 0, "PUT", "saves/main",
                  "{\"schema\":\"s\",\"base_version\":0,\"data\":\"YWFh\"}"),
              200);
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[0], 9), DE_OK);
    EXPECT_EQ(req(&e, 1, "POST", "matchmaking/queue", "{\"key\":{\"mode\":\"a\",\"size\":2}}"),
              202);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.acc[0]), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/alpha/export", e.tok[0], "{}",
                           &e.r));
    ASSERT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"lobbies\":{\"lobbies\":[{") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"queue\":[{") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"data\":\"YWFh\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"score\":9") != NULL);
    char rc[64], path[128];
    at_str(e.r.body, "removal_code", rc, sizeof rc);
    snprintf(path, sizeof path, "/v1/_admin/tenants/alpha?confirm=%s", rc);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    de_backend_db *db = de_backend_server_db(e.srv);
    static const char *const k_tables[] = {"lobby",       "lobby_seat",   "lobby_queue",
                                           "lobby_config", "lb_score",     "lb_board",
                                           "save_slot",   "save_config", "save_chunk", "save_upload", "save_upload_part"};
    for (u32 i = 0; i < sizeof k_tables / sizeof k_tables[0]; ++i) {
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

/* ---------- chunked saves (DENG-1359) ---------- */

#define CHUNK 16384u /* the test server's chunk_bytes (the test client's reply buffer is 32 KiB) */

/* An allocator that counts live and peak bytes of the server. */
static size_t g_live, g_peak;
static const de_allocator *g_base;

static void *ta_alloc(void *user, size_t size, size_t align, u32 tag) {
    (void)user;
    void *p = DE_ALLOC(g_base, size, align, tag);
    if (p && (g_live += size) > g_peak)
        g_peak = g_live;
    return p;
}

static void *ta_realloc(void *user, void *ptr, size_t old_size, size_t new_size, size_t align,
                        u32 tag) {
    (void)user;
    void *p = DE_REALLOC(g_base, ptr, old_size, new_size, align, tag);
    if (p) {
        g_live = g_live - old_size + new_size;
        if (g_live > g_peak)
            g_peak = g_live;
    }
    return p;
}

static void ta_free(void *user, void *ptr, size_t size) {
    (void)user;
    if (ptr)
        g_live -= size;
    DE_FREE(g_base, ptr, size);
}

static de_allocator g_ta = {ta_alloc, ta_realloc, ta_free, NULL};

static void chunked_open(env *e, u32 ttl, const char *saves) {
    g_base = de_heap_allocator();
    g_live = g_peak = 0;
    g_srv_alloc = &g_ta;
    g_limits = (de_backend_saves_limits){.max_bytes_ceiling = 33554432,
                                         .max_slots_ceiling = 16,
                                         .chunk_bytes = CHUNK,
                                         .upload_ttl_s = ttl};
    env_open(e);
    char errs[256];
    ASSERT_EQ(apply_saves(e, "alpha", saves, errs), DE_OK);
}

static void chunked_close(env *e) {
    env_close(e);
    g_srv_alloc = NULL;
    g_limits = (de_backend_saves_limits){0};
}

static u8 pat(size_t i) {
    return (u8)((i * 31u + 7u) ^ (i >> 8));
}

static int up_start(env *e, const char *slot, int base, size_t size, char uid[40]) {
    char path[96], body[128];
    snprintf(path, sizeof path, "/v1/alpha/saves/%s/uploads", slot);
    snprintf(body, sizeof body, "{\"schema\":\"s\",\"base_version\":%d,\"size\":%zu}", base, size);
    ASSERT_TRUE(at_request(e->srv, "POST", path, e->tok[0], body, &e->r));
    if (e->r.status == 201 && uid)
        at_str(e->r.body, "upload_id", uid, 40);
    return e->r.status;
}

/* Sends bytes pat(off..off+n) as part `idx`; `n` may be wrong on purpose. */
static int up_part(env *e, const char *slot, const char *uid, int idx, size_t off, size_t n) {
    u8 *raw = (u8 *)malloc(n + 1);
    char *body = (char *)malloc(de__b64url_encoded_len(n) + 64);
    ASSERT_TRUE(raw && body);
    for (size_t i = 0; i < n; ++i)
        raw[i] = pat(off + i);
    int w = snprintf(body, 16, "{\"data\":\"");
    w += (int)de__b64url_encode(raw, n, body + w);
    memcpy(body + w, "\"}", 3);
    char path[160];
    snprintf(path, sizeof path, "/v1/alpha/saves/%s/uploads/%s/parts/%d", slot, uid, idx);
    const bool ok = at_request_raw(e->srv, "PUT", path, e->tok[0], "application/json", body,
                                   (size_t)w + 2, &e->r);
    free(raw);
    free(body);
    ASSERT_TRUE(ok);
    return e->r.status;
}

static int up_call(env *e, const char *method, const char *slot, const char *uid,
                   const char *tail, int who) {
    char path[160];
    snprintf(path, sizeof path, "/v1/alpha/saves/%s/uploads/%s%s", slot, uid, tail);
    ASSERT_TRUE(at_request(e->srv, method, path, e->tok[who], "{}", &e->r));
    return e->r.status;
}

/* Sends all `total` bytes of pat() as parts, in order. */
static void up_all(env *e, const char *slot, const char *uid, size_t total) {
    int idx = 0;
    for (size_t off = 0; off < total; off += CHUNK, ++idx) {
        const size_t n = total - off < CHUNK ? total - off : CHUNK;
        ASSERT_EQ(up_part(e, slot, uid, idx, off, n), 200);
    }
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

TEST(backend_play, chunked_save_16mib_is_bounded_and_round_trips) {
    env e;
    chunked_open(&e, 0, "{\"max_bytes\":20971520,\"max_slots\":3}");
    const size_t total = 16u * 1024u * 1024u + 5u; /* 16 MiB and a short last part */
    char uid[40];
    g_peak = g_live; /* the baseline of the server; the save must not add its size to it */
    const size_t base_live = g_live;
    ASSERT_EQ(up_start(&e, "big", 0, total, uid), 201);
    EXPECT_EQ(at_int(e.r.body, "chunk_bytes"), CHUNK);
    EXPECT_EQ(at_int(e.r.body, "chunks"), (i64)((total + CHUNK - 1) / CHUNK));
    up_all(&e, "big", uid, total);
    ASSERT_EQ(up_call(&e, "POST", "big", uid, "/commit", 0), 200);
    EXPECT_EQ(at_int(e.r.body, "version"), 1);
    EXPECT_EQ(at_int(e.r.body, "size"), (i64)total);
    char hash[80];
    at_str(e.r.body, "hash", hash, sizeof hash);
    /* The server never held the save: its peak is near one chunk, far under 16 MiB. */
    EXPECT_LT(g_peak - base_live, (size_t)(2u * 1024u * 1024u));

    /* The hash is the SHA-256 of the whole save. */
    u8 *all = (u8 *)malloc(total);
    ASSERT_TRUE(all != NULL);
    for (size_t i = 0; i < total; ++i)
        all[i] = pat(i);
    u8 h[32];
    char hex[65];
    de__sha256(all, total, h);
    for (u32 i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
    EXPECT_STREQ(hash, hex);

    /* Download part by part and compare. */
    g_peak = g_live;
    const size_t base2 = g_live;
    const int chunks = (int)((total + CHUNK - 1) / CHUNK);
    for (int i = 0; i < chunks; ++i) {
        char path[96];
        snprintf(path, sizeof path, "/v1/alpha/saves/big/chunks/%d?version=1", i);
        ASSERT_TRUE(at_request(e.srv, "GET", path, e.tok[0], NULL, &e.r));
        ASSERT_EQ(e.r.status, 200);
        const char *d = strstr(e.r.body, "\"data\":\"");
        ASSERT_TRUE(d != NULL);
        d += 8;
        const char *end = strchr(d, '"');
        const size_t off = (size_t)i * CHUNK;
        const size_t want = total - off < CHUNK ? total - off : CHUNK;
        u8 out[CHUNK + 4];
        size_t got = 0;
        ASSERT_TRUE(de__b64url_decode((de_str){d, (size_t)(end - d)}, out, sizeof out, &got));
        ASSERT_EQ(got, want);
        ASSERT_TRUE(memcmp(out, all + off, want) == 0);
    }
    EXPECT_LT(g_peak - base2, (size_t)(2u * 1024u * 1024u));
    free(all);

    /* GET of the slot is the metadata: no inline data. */
    ASSERT_EQ(req(&e, 0, "GET", "saves/big", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"data\":null") != NULL);
    EXPECT_EQ(at_int(e.r.body, "chunk_bytes"), CHUNK);
    EXPECT_EQ(req(&e, 0, "GET", "saves/big/chunks/0?version=9", NULL), 409);
    /* The session is gone and its parts with it. */
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 0);
    chunked_close(&e);
}

TEST(backend_play, chunked_commit_is_compare_and_set) {
    env e;
    char uid[40], code[64];
    chunked_open(&e, 0, "{\"max_bytes\":65536,\"max_slots\":3}");
    /* Another writer saves version 1 while this upload is in flight. */
    ASSERT_EQ(up_start(&e, "cas", 0, 20000, uid), 201);
    up_all(&e, "cas", uid, 20000);
    EXPECT_EQ(put_zeros(&e, "cas", 3, 0), 200);
    ASSERT_EQ(up_call(&e, "POST", "cas", uid, "/commit", 0), 409);
    EXPECT_STREQ(code_of(&e.r, code), "version_conflict");
    EXPECT_EQ(at_int(e.r.body, "current_version"), 1);
    /* The stored save did not change and the session is gone. */
    ASSERT_EQ(req(&e, 0, "GET", "saves/cas", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "size"), 3);
    EXPECT_EQ(up_call(&e, "GET", "cas", uid, "", 0), 404);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 0);
    /* A stale base is refused at the start, before any part is sent. */
    EXPECT_EQ(up_start(&e, "cas", 0, 20000, uid), 409);
    /* The same upload on the current version commits and replaces the inline save. */
    ASSERT_EQ(up_start(&e, "cas", 1, 20000, uid), 201);
    up_all(&e, "cas", uid, 20000);
    ASSERT_EQ(up_call(&e, "POST", "cas", uid, "/commit", 0), 200);
    EXPECT_EQ(at_int(e.r.body, "version"), 2);
    /* A single-body write over a chunked save removes its chunks. */
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_chunk"), 2);
    EXPECT_EQ(put_zeros(&e, "cas", 3, 2), 200);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_chunk"), 0);
    EXPECT_EQ(req(&e, 0, "GET", "saves/cas/chunks/0", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "chunks"), 1);
    chunked_close(&e);
}

TEST(backend_play, chunked_upload_abort_and_expiry_clean_up) {
    env e;
    char uid[40], uid2[40];
    chunked_open(&e, 60, "{\"max_bytes\":65536,\"max_slots\":2}");
    ASSERT_EQ(up_start(&e, "a", 0, 40000, uid), 201);
    ASSERT_EQ(up_part(&e, "a", uid, 0, 0, CHUNK), 200);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 1);
    ASSERT_EQ(up_call(&e, "GET", "a", uid, "", 0), 200);
    EXPECT_EQ(at_int(e.r.body, "received"), 1);
    EXPECT_EQ(at_int(e.r.body, "next_missing"), 1);
    /* Another player cannot use or abort it. */
    EXPECT_EQ(up_call(&e, "DELETE", "a", uid, "", 1), 404);
    /* Abort removes the session and its parts. */
    EXPECT_EQ(up_call(&e, "DELETE", "a", uid, "", 0), 204);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload"), 0);
    EXPECT_EQ(up_call(&e, "DELETE", "a", uid, "", 0), 404);

    /* An abandoned upload expires; its parts are removed when the tenant next opens an upload. */
    ASSERT_EQ(up_start(&e, "a", 0, 40000, uid), 201);
    ASSERT_EQ(up_part(&e, "a", uid, 0, 0, CHUNK), 200);
    /* A pending upload does not use a slot (max_slots 2): two other slots still save. */
    EXPECT_EQ(put_zeros(&e, "b", 3, 0), 200);
    EXPECT_EQ(put_zeros(&e, "c", 3, 0), 200);
    EXPECT_EQ(put_zeros(&e, "d", 3, 0), 422); /* the limit still applies to saved slots */
    advance_to(&e, g_now + 30);
    ASSERT_EQ(up_part(&e, "a", uid, 1, CHUNK, CHUNK), 200); /* activity extends the session */
    advance_to(&e, g_now + 61);
    ASSERT_EQ(up_call(&e, "GET", "a", uid, "", 0), 404);
    EXPECT_EQ(up_part(&e, "a", uid, 2, 2 * CHUNK, 40000 - 2 * CHUNK), 404);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload"), 0);
    ASSERT_EQ(up_start(&e, "b", 1, 40000, uid), 201);
    ASSERT_EQ(up_part(&e, "b", uid, 0, 0, CHUNK), 200);
    advance_to(&e, g_now + 61);
    /* Opening the next upload sweeps the expired one, parts included. */
    ASSERT_EQ(up_start(&e, "c", 1, 100, uid2), 201);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 0);
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload"), 1);
    chunked_close(&e);
}

TEST(backend_play, chunked_limit_is_enforced_at_the_start_and_mid_stream) {
    env e;
    char uid[40], errs[256];
    chunked_open(&e, 0, "{\"max_bytes\":20000,\"max_slots\":3}");
    /* Declared size over max_bytes: refused at the start, with the limit. */
    EXPECT_EQ(up_start(&e, "x", 0, 20001, uid), 413);
    EXPECT_TRUE(strstr(e.r.body, "save_too_large") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":20000") != NULL);
    /* Actual size over the limit mid-stream: the last part is longer than declared. */
    ASSERT_EQ(up_start(&e, "x", 0, 20000, uid), 201);
    ASSERT_EQ(up_part(&e, "x", uid, 0, 0, CHUNK), 200);
    EXPECT_EQ(up_part(&e, "x", uid, 1, CHUNK, 4000), 413); /* 16384 + 4000 > 20000 */
    EXPECT_TRUE(strstr(e.r.body, "save_too_large") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":20000") != NULL);
    EXPECT_EQ(up_call(&e, "GET", "x", uid, "", 0), 404); /* the session is dropped */
    EXPECT_EQ(count_rows(&e, "SELECT COUNT(*) FROM save_upload_part"), 0);
    /* A part of the wrong length that stays under the limit is 422. */
    ASSERT_EQ(up_start(&e, "x", 0, 20000, uid), 201);
    EXPECT_EQ(up_part(&e, "x", uid, 0, 0, 100), 422);
    EXPECT_TRUE(strstr(e.r.body, "\"expected\":16384") != NULL);
    /* The tenant lowers max_bytes during the upload: the next part is refused. */
    ASSERT_EQ(up_part(&e, "x", uid, 0, 0, CHUNK), 200);
    ASSERT_EQ(apply_saves(&e, "alpha", "{\"max_bytes\":16384,\"max_slots\":3}", errs), DE_OK);
    EXPECT_EQ(up_part(&e, "x", uid, 1, CHUNK, 3616), 413);
    EXPECT_TRUE(strstr(e.r.body, "\"limit\":16384") != NULL);
    EXPECT_EQ(up_call(&e, "POST", "x", uid, "/commit", 0), 404);
    chunked_close(&e);
}

TEST(backend_play, chunked_commit_needs_every_part) {
    env e;
    char uid[40];
    chunked_open(&e, 0, "{\"max_bytes\":65536,\"max_slots\":3}");
    ASSERT_EQ(up_start(&e, "p", 0, 20000, uid), 201);
    ASSERT_EQ(up_part(&e, "p", uid, 1, CHUNK, 20000 - CHUNK), 200);
    EXPECT_EQ(up_call(&e, "POST", "p", uid, "/commit", 0), 409);
    EXPECT_TRUE(strstr(e.r.body, "upload_incomplete") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"missing\":0") != NULL);
    EXPECT_EQ(req(&e, 0, "GET", "saves/p", NULL), 404);
    EXPECT_EQ(up_part(&e, "p", uid, 2, 0, 1), 400); /* index out of range */
    ASSERT_EQ(up_part(&e, "p", uid, 0, 0, CHUNK), 200);
    ASSERT_EQ(up_part(&e, "p", uid, 0, 0, CHUNK), 200); /* a part may be sent again */
    ASSERT_EQ(up_call(&e, "POST", "p", uid, "/commit", 0), 200);
    EXPECT_EQ(at_int(e.r.body, "chunks"), 2);
    /* A save of the single-body API is readable in parts, too. */
    EXPECT_EQ(put_zeros(&e, "small", 100, 0), 200);
    EXPECT_EQ(req(&e, 0, "GET", "saves/small/chunks/0", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "size"), 100);
    EXPECT_EQ(req(&e, 0, "GET", "saves/small/chunks/1", NULL), 400);
    chunked_close(&e);
}

/* ---------- session-host service routes (DENG-1035) ---------- */

static int sreq(env *e, const char *tenant, const char *path, const char *tok, const char *json) {
    char full[160];
    snprintf(full, sizeof full, "/v1/%s/session-host/%s", tenant, path);
    ASSERT_TRUE(at_request(e->srv, "POST", full, tok, json, &e->r));
    return e->r.status;
}

/* Operator mints a token over the admin route; returns the status. */
static int mint(env *e, int who, const char *body, char tok[600]) {
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/_admin/service-tokens", e->tok[who], body, &e->r));
    if (tok)
        at_str(e->r.body, "service_token", tok, 600);
    return e->r.status;
}

static const char *ecode(env *e, char buf[64]) {
    return code_of(&e->r, buf);
}

TEST(backend_play, service_token_mint_is_operator_only) {
    env e;
    env_open(&e);
    char tok[600], code[64];
    const char *body = "{\"service\":\"session-host\",\"tenant\":\"alpha\"}";
    EXPECT_EQ(mint(&e, 1, body, tok), 403); /* a player is not an operator */
    EXPECT_STREQ(ecode(&e, code), "operator_required");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/service-tokens", NULL, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_EQ(mint(&e, 0, body, tok), 201);
    EXPECT_EQ(strncmp(tok, "des1.k1.", 8), 0);
    EXPECT_EQ(at_int(e.r.body, "expires_in"), 30 * 86400);
    /* A service token is not an operator credential. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/service-tokens", tok, body, &e.r));
    EXPECT_EQ(e.r.status, 401);
    EXPECT_EQ(mint(&e, 0, "{\"service\":\"session-host\",\"tenant\":\"nope\"}", NULL), 404);
    EXPECT_EQ(mint(&e, 0, "{\"service\":\"Bad Id\",\"tenant\":\"alpha\"}", NULL), 422);
    EXPECT_EQ(mint(&e, 0, "{\"service\":\"session-host\",\"tenant\":\"alpha\",\"ttl_s\":-1}",
                   NULL),
              422);
    EXPECT_EQ(mint(&e, 0,
                   "{\"service\":\"session-host\",\"tenant\":\"alpha\",\"ttl_s\":99999999999}",
                   NULL),
              422);
    EXPECT_EQ(mint(&e, 0, "{\"service\":\"session-host\",\"tenant\":\"alpha\",\"ttl_s\":60}", tok),
              201);
    EXPECT_EQ(at_int(e.r.body, "expires_in"), 60);
    env_close(&e);
}

TEST(backend_play, service_routes_submit_and_redeem) {
    env e;
    env_open(&e);
    char tok[600], code[64], jc[16], ticket[128];
    ASSERT_EQ(mint(&e, 0, "{\"service\":\"session-host\",\"tenant\":\"alpha\"}", tok), 201);
    char body[160];
    snprintf(body, sizeof body, "{\"board\":\"weekly\",\"account_id\":%lld,\"score\":250}",
             (long long)e.acc[1]);
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, body), 204);
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly", NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[1]);
    EXPECT_EQ(at_int(e.r.body, "score"), 250);
    /* A per-content board needs a content item; a plain board refuses one. */
    snprintf(body, sizeof body,
             "{\"board\":\"speed\",\"content_item\":7,\"account_id\":%lld,\"score\":9}",
             (long long)e.acc[1]);
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, body), 204);
    snprintf(body, sizeof body, "{\"board\":\"speed\",\"account_id\":%lld,\"score\":9}",
             (long long)e.acc[1]);
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, body), 422);
    snprintf(body, sizeof body, "{\"board\":\"nope\",\"account_id\":%lld,\"score\":9}",
             (long long)e.acc[1]);
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, body), 404);
    EXPECT_STREQ(ecode(&e, code), "board_not_found");
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, "{\"board\":\"weekly\",\"account_id\":999999,\"score\":1}"),
              422);
    EXPECT_STREQ(ecode(&e, code), "unknown_account");
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, "{\"board\":\"weekly\",\"score\":1}"), 422);
    EXPECT_EQ(sreq(&e, "alpha", "scores", tok, "{\"board\":\"weekly\",\"account_id\":1,\"score\":1,\"x\":1}"),
              422);
    /* Redeem: a started lobby's ticket, once only. */
    const i64 id = make_lobby(&e, "{}", jc);
    EXPECT_EQ(join_code(&e, 1, jc), 200);
    EXPECT_EQ(reqf(&e, 0, "POST", "{}", "lobbies/%lld/start", id), 200);
    EXPECT_EQ(reqf(&e, 1, "POST", "{}", "lobbies/%lld/ticket", id), 201);
    at_str(e.r.body, "ticket", ticket, sizeof ticket);
    snprintf(body, sizeof body, "{\"ticket\":\"%s\"}", ticket);
    EXPECT_EQ(sreq(&e, "alpha", "tickets/redeem", tok, body), 200);
    EXPECT_EQ(at_int(e.r.body, "lobby_id"), id);
    EXPECT_EQ(at_int(e.r.body, "account_id"), e.acc[1]);
    EXPECT_EQ(at_int(e.r.body, "seat"), 2);
    EXPECT_EQ(sreq(&e, "alpha", "tickets/redeem", tok, body), 404);
    EXPECT_STREQ(ecode(&e, code), "ticket_not_found");
    EXPECT_EQ(sreq(&e, "alpha", "tickets/redeem", tok, "{\"ticket\":\"nope\"}"), 404);
    EXPECT_EQ(sreq(&e, "alpha", "tickets/redeem", tok, "{}"), 422);
    /* The in-process C calls still work next to the routes. */
    ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, e.acc[2], 300), DE_OK);
    EXPECT_EQ(de_backend_server_audit_routes(e.srv, NULL, NULL), 0u);
    env_close(&e);
}

TEST(backend_play, service_routes_deny_other_credentials) {
    env e;
    env_open(&e);
    char tok[600], other[600], beta[600], code[64];
    ASSERT_EQ(mint(&e, 0, "{\"service\":\"session-host\",\"tenant\":\"alpha\"}", tok), 201);
    char body[160];
    snprintf(body, sizeof body, "{\"board\":\"weekly\",\"account_id\":%lld,\"score\":1}",
             (long long)e.acc[1]);
    const char *paths[2] = {"scores", "tickets/redeem"};
    const char *bodies[2] = {body, "{\"ticket\":\"x\"}"};
    for (int i = 0; i < 2; ++i) {
        /* No credential. */
        EXPECT_EQ(sreq(&e, "alpha", paths[i], NULL, bodies[i]), 401);
        EXPECT_STREQ(ecode(&e, code), "unauthenticated");
        /* A player token and an operator token. */
        EXPECT_EQ(sreq(&e, "alpha", paths[i], e.tok[1], bodies[i]), 401);
        EXPECT_STREQ(ecode(&e, code), "invalid_service_token");
        EXPECT_EQ(sreq(&e, "alpha", paths[i], e.tok[0], bodies[i]), 401);
        EXPECT_STREQ(ecode(&e, code), "invalid_service_token");
        /* A refresh-like or random string. */
        EXPECT_EQ(sreq(&e, "alpha", paths[i], "der1_abc", bodies[i]), 401);
    }
    /* A service token for another service. */
    ASSERT_EQ(de_backend_auth_mint_service_token(e.auth, "other-host", "alpha", 0, other,
                                                 sizeof other),
              DE_OK);
    /* A service token for another tenant, used on alpha and on its own tenant. */
    ASSERT_EQ(de_backend_auth_mint_service_token(e.auth, "session-host", "beta", 0, beta,
                                                 sizeof beta),
              DE_OK);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(sreq(&e, "alpha", paths[i], other, bodies[i]), 403);
        EXPECT_STREQ(ecode(&e, code), "service_mismatch");
        EXPECT_EQ(sreq(&e, "alpha", paths[i], beta, bodies[i]), 403);
        EXPECT_STREQ(ecode(&e, code), "tenant_mismatch");
        EXPECT_EQ(sreq(&e, "beta", paths[i], tok, bodies[i]), 403);
        EXPECT_STREQ(ecode(&e, code), "tenant_mismatch");
    }
    /* A tampered signature (last character) and a tampered payload. */
    char bad[600];
    snprintf(bad, sizeof bad, "%s", tok);
    bad[strlen(bad) - 1] = bad[strlen(bad) - 1] == 'A' ? 'B' : 'A';
    EXPECT_EQ(sreq(&e, "alpha", "scores", bad, body), 401);
    EXPECT_STREQ(ecode(&e, code), "invalid_service_token");
    snprintf(bad, sizeof bad, "%s", tok);
    bad[12] = bad[12] == 'A' ? 'B' : 'A';
    EXPECT_EQ(sreq(&e, "alpha", "scores", bad, body), 401);
    /* A dea1 prefix on a service token body, and an unknown key id. */
    snprintf(bad, sizeof bad, "dea1.%s", tok + 5);
    EXPECT_EQ(sreq(&e, "alpha", "scores", bad, body), 401);
    snprintf(bad, sizeof bad, "des1.zz.%s", strchr(tok + 5, '.') + 1);
    EXPECT_EQ(sreq(&e, "alpha", "scores", bad, body), 401);
    /* An oversized token: a long forged tail never reaches the parser. */
    char big[1200];
    memcpy(big, "des1.k1.", 8);
    memset(big + 8, 'A', sizeof big - 9);
    big[sizeof big - 1] = '\0';
    EXPECT_EQ(sreq(&e, "alpha", "scores", big, body), 401);
    EXPECT_STREQ(ecode(&e, code), "invalid_service_token");
    /* A service token is not a player token anywhere else. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/lobbies/mine", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/auth/session", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    /* Nothing was scored by any denied call. */
    EXPECT_EQ(req(&e, 0, "GET", "leaderboards/weekly", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"entries\":[]") != NULL);
    /* Expired: a short-lived token stops at its expiry. */
    ASSERT_EQ(de_backend_auth_mint_service_token(e.auth, "session-host", "alpha", 60, other,
                                                 sizeof other),
              DE_OK);
    EXPECT_EQ(sreq(&e, "alpha", "scores", other, body), 204);
    g_now += 61;
    EXPECT_EQ(sreq(&e, "alpha", "scores", other, body), 401);
    EXPECT_STREQ(ecode(&e, code), "token_expired");
    env_close(&e);
}

TEST(backend_play, service_routes_are_in_the_api_spec) {
    env e;
    env_open(&e);
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_server_api_spec(e.srv, jw), DE_OK);
    de_str t = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &t), DE_OK);
    char *spec = (char *)malloc(t.len + 1);
    ASSERT_TRUE(spec != NULL);
    memcpy(spec, t.ptr, t.len);
    spec[t.len] = '\0';
    EXPECT_TRUE(strstr(spec, "/v1/{tenant}/session-host/scores") != NULL);
    EXPECT_TRUE(strstr(spec, "/v1/{tenant}/session-host/tickets/redeem") != NULL);
    EXPECT_TRUE(strstr(spec, "\"x-route-name\":\"session_host_submit_score\"") != NULL);
    EXPECT_TRUE(strstr(spec, "\"x-route-name\":\"session_host_redeem_ticket\"") != NULL);
    EXPECT_TRUE(strstr(spec, "\"x-service-token\":\"session-host\"") != NULL);
    EXPECT_TRUE(strstr(spec, "/v1/_admin/service-tokens") != NULL);
    free(spec);
    de_backend_jw_destroy(jw);
    env_close(&e);
}
