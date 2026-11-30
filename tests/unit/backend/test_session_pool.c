/* de_session_pool: online session hosts as a per-tenant pool behind de_backend (DENG-1087, Disegno
 * DBE-R16). Lobbies, tickets and leaderboards run over a loopback socket as in test_play.c; game
 * clients reach the pool through the in-process session loopback. The game is count21
 * (tests/unit/session/count21_plugin.c, linked statically), or count21 with a crash on one action
 * (tests/conformance/backend/crashing_plugin.c). Workers are child processes (the POSIX default)
 * unless a test asks for in-process workers.
 *
 * DBE-R16.AC1 bad_or_used_ticket_is_disconnected_silently
 * DBE-R17.AC3 crashing_worker_aborts_only_its_sessions_and_restarts (DENG-1099)
 * also: backend ticket admits to the lobby seat, finished game feeds the leaderboard and closes
 * the lobby, per-tenant pool size and full pool, join timeout, fallback hook, destroy reports,
 * in-process workers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#define T0      1700000100
#define PLAYERS 3

const de_session_plugin_api *count21_plugin_entry(void);
const de_session_plugin_api *crashing_plugin_entry(void);

/* The game and the worker isolation of the next env_open(). */
static de_session_plugin_entry_fn g_entry = count21_plugin_entry;
static de_session_pool_isolation g_isolation = DE_SESSION_POOL_ISOLATION_DEFAULT;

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

/* ---------- results and the fallback hook ---------- */

typedef struct seen {
    u32 count;
    char tenant[32];
    i64 lobby_id;
    u32 worker;
    de_session_end_reason reason;
    u32 seats;
    i64 accounts[4];
    i32 scores[4];
    u32 submitted;
    bool crashed;
} seen;

static seen g_seen;

static void on_result(void *user, const de_session_pool_result *r) {
    (void)user;
    ++g_seen.count;
    snprintf(g_seen.tenant, sizeof g_seen.tenant, "%s", r->tenant);
    g_seen.lobby_id = r->lobby_id;
    g_seen.worker = r->worker;
    g_seen.reason = r->report->reason;
    g_seen.seats = r->report->seats;
    for (u32 i = 0; i < r->report->seats && i < 4; ++i) {
        g_seen.accounts[i] = r->accounts[i];
        g_seen.scores[i] = r->report->scores ? r->report->scores[i] : 0;
    }
    g_seen.submitted = r->scores_submitted;
    g_seen.crashed = r->worker_crashed;
}

static u32 g_fallback_calls;

static i64 fallback(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count, void *user) {
    (void)tenant, (void)lobby_id, (void)count, (void)user;
    ++g_fallback_calls;
    return accounts[0];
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
    de_backend_lobbies *lob;
    de_backend_leaderboards *lb;
    de_session_loopback *loop;
    de_session_plugin *plugin;
    de_session_pool *pool;
    bt_resp r;
    device dev[PLAYERS];
    char tok[PLAYERS][512];
    i64 acc[PLAYERS];
} env;

static int sign_in(env *e, const device *d, char access[512], i64 *account) {
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/alpha/auth/device/challenge", NULL, "{}", &e->r));
    if (e->r.status != 200)
        return e->r.status;
    char ch[64];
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
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/alpha/auth/device", NULL, body, &e->r));
    at_str(e->r.body, "access_token", access, 512);
    *account = at_int(e->r.body, "account_id");
    return e->r.status;
}

static de_result apply_config(env *e, const char *cfg) {
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, jw);
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static const char k_alpha_cfg[] =
    "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}"
    ",\"lobbies\":{\"min_seats\":2,\"max_seats\":4}"
    ",\"leaderboards\":{\"boards\":{\"wins\":{\"order\":\"desc\",\"reset\":\"none\"}}}}";

/* Opens the backend and a pool with tenant alpha (`pool_size` workers, `per_worker` sessions each,
 * `join_timeout_ms`). */
static void env_open(env *e, u32 pool_size, u32 per_worker, u32 join_timeout_ms) {
    memset(e, 0, sizeof *e);
    memset(&g_seen, 0, sizeof g_seen);
    g_fallback_calls = 0;
    g_now = T0;
    de_session_transport tr = {0};
    ASSERT_EQ(de_session_loopback_create(NULL, &e->loop, &tr), DE_OK);
    de_session_pool_desc pd = {0};
    pd.transport = tr;
    pd.on_result = on_result;
    pd.assign_host = fallback;
    pd.join_timeout_ms = join_timeout_ms;
    pd.isolation = g_isolation;
    ASSERT_EQ(de_session_pool_create(&pd, &e->pool), DE_OK);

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
    de_backend_lobbies_desc ld = {0};
    ld.auth = e->auth;
    ld.tenancy = e->tc;
    ld.assign_host = de_session_pool_assign_host;
    ld.assign_host_user = e->pool;
    ld.clock = fake_clock;
    ASSERT_EQ(de_backend_lobbies_create(e->srv, &ld, &e->lob), DE_OK);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = e->tc;
    bd.clock = fake_clock;
    ASSERT_EQ(de_backend_leaderboards_create(e->srv, &bd, &e->lb), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, k_alpha_cfg), DE_OK);
    de_session_pool_set_backend(e->pool, e->lob, e->lb);

    ASSERT_EQ(de_session_plugin_from_entry(g_entry, NULL, &e->plugin), DE_OK);
    de_session_pool_tenant_desc tdsc = {0};
    tdsc.tenant = "alpha";
    tdsc.plugin = e->plugin;
    tdsc.content_version = "v1";
    tdsc.pool_size = pool_size;
    tdsc.sessions_per_worker = per_worker;
    tdsc.leaderboard = "wins";
    ASSERT_EQ(de_session_pool_add_tenant(e->pool, &tdsc), DE_OK);
    de_session_endpoint ep;
    ASSERT_EQ(de_session_pool_endpoint(e->pool, "alpha", &ep), DE_OK);
    de_session_loopback_bind_endpoint(e->loop, &ep);

    for (u32 i = 0; i < PLAYERS; ++i) {
        u8 seed[32];
        memset(seed, (int)(60 + i), sizeof seed);
        crypto_eddsa_key_pair(e->dev[i].sk, e->dev[i].pk, seed);
        ASSERT_EQ(sign_in(e, &e->dev[i], e->tok[i], &e->acc[i]), 200);
    }
}

static void env_close(env *e) {
    de_session_pool_destroy(e->pool);
    de_session_loopback_destroy(e->loop);
    de_session_plugin_unload(e->plugin);
    de_backend_leaderboards_destroy(e->lb);
    de_backend_lobbies_destroy(e->lob);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
}

static int req(env *e, int who, const char *method, const char *path, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/alpha/%s", path);
    ASSERT_TRUE(at_request(e->srv, method, full, e->tok[who], json, &e->r));
    return e->r.status;
}

static int reqf(env *e, int who, const char *method, const char *fmt, i64 a) {
    char path[192];
    snprintf(path, sizeof path, fmt, (long long)a);
    return req(e, who, method, path, "{}");
}

/* A started lobby of players 0 and 1 (lobby seats 1 and 2). */
static i64 started_lobby(env *e) {
    ASSERT_EQ(req(e, 0, "POST", "lobbies", "{}"), 201);
    const i64 id = at_int(e->r.body, "id");
    char code[16], body[64];
    at_str(e->r.body, "join_code", code, sizeof code);
    snprintf(body, sizeof body, "{\"code\":\"%s\"}", code);
    ASSERT_EQ(req(e, 1, "POST", "lobbies/join", body), 200);
    ASSERT_EQ(reqf(e, 0, "POST", "lobbies/%lld/start", id), 200);
    return id;
}

/* A fresh backend join ticket of player `who` for lobby `id`. */
static void ticket_of(env *e, int who, i64 id, char out[64]) {
    ASSERT_EQ(reqf(e, who, "POST", "lobbies/%lld/ticket", id), 201);
    at_str(e->r.body, "ticket", out, 64);
}

static u64 join(env *e, const char *ticket) {
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(e->loop, &c), DE_OK);
    u8 m[2 + 64];
    const u32 n = (u32)strlen(ticket);
    m[0] = 1;
    m[1] = (u8)n;
    memcpy(m + 2, ticket, n);
    (void)de_session_loopback_send(e->loop, c, m, 2 + n);
    return c;
}

/* Pops every queued message of `c`; returns the type of the last one (0 = none). `seat` gets the
 * seat of a WELCOME. */
static u8 drain(env *e, u64 c, u32 *seat) {
    u8 buf[256];
    u8 last = 0;
    u32 n;
    while ((n = de_session_loopback_recv(e->loop, c, buf, sizeof buf)) != 0) {
        ASSERT_TRUE(n <= sizeof buf);
        last = buf[0];
        if (buf[0] == 0x81 && seat)
            *seat = (u32)buf[2] | ((u32)buf[3] << 8);
    }
    return last;
}

static void act(env *e, u64 c, u32 seq, u8 amount) {
    const u8 m[6] = {2, (u8)seq, (u8)(seq >> 8), (u8)(seq >> 16), (u8)(seq >> 24), amount};
    ASSERT_EQ(de_session_loopback_send(e->loop, c, m, sizeof m), DE_OK);
}

/* ---------- tests ---------- */

TEST(session_pool, backend_ticket_admits_and_result_reaches_backend) {
    env e;
    env_open(&e, 2, 0, 0);
    const i64 id = started_lobby(&e);
    u32 worker = 99, sid = 0;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", id, &worker, &sid), DE_OK);
    EXPECT_TRUE(worker < 2);
    EXPECT_TRUE(sid != 0);
    /* Player 1 joins first: the seat comes from the ticket's account, not the join order. */
    char t0[64], t1[64];
    ticket_of(&e, 1, id, t1);
    ticket_of(&e, 0, id, t0);
    const u64 c1 = join(&e, t1);
    const u64 c0 = join(&e, t0);
    u32 seat0 = 99, seat1 = 99;
    EXPECT_EQ(drain(&e, c0, &seat0), 0x82);
    EXPECT_EQ(drain(&e, c1, &seat1), 0x82);
    EXPECT_EQ(seat0, 0u);
    EXPECT_EQ(seat1, 1u);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.workers, 2u);
    EXPECT_EQ(st.sessions, 1u);
    EXPECT_EQ(st.connections, 2u);
    /* 3 a turn: seat 0 brings the counter to 21 with the 7th action and loses. */
    for (u32 i = 0; i < 7; ++i)
        act(&e, i % 2 ? c1 : c0, i, 3);
    EXPECT_EQ(drain(&e, c0, NULL), 0x84);
    EXPECT_EQ(drain(&e, c1, NULL), 0x84);
    ASSERT_EQ(g_seen.count, 1u);
    EXPECT_STREQ(g_seen.tenant, "alpha");
    EXPECT_EQ(g_seen.lobby_id, id);
    EXPECT_EQ(g_seen.worker, worker);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_FINISHED);
    EXPECT_EQ(g_seen.seats, 2u);
    EXPECT_EQ(g_seen.accounts[0], e.acc[0]);
    EXPECT_EQ(g_seen.accounts[1], e.acc[1]);
    EXPECT_EQ(g_seen.scores[0], -1);
    EXPECT_EQ(g_seen.scores[1], 1);
    EXPECT_EQ(g_seen.submitted, 2u);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", id, NULL, NULL), DE_ERR_NOT_FOUND);
    de_error_clear();
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.sessions, 0u);
    EXPECT_EQ(st.results, 1u);
    /* The scores are on the board and the lobby is closed. */
    EXPECT_EQ(req(&e, 2, "GET", "leaderboards/wins", NULL), 200);
    char acc1[64];
    snprintf(acc1, sizeof acc1, "\"account_id\":%lld,\"score\":1", (long long)e.acc[1]);
    EXPECT_TRUE(strstr(e.r.body, acc1) != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"score\":-1") != NULL);
    EXPECT_EQ(reqf(&e, 0, "GET", "lobbies/%lld", id), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"closed\"") != NULL);
    EXPECT_EQ(reqf(&e, 0, "POST", "lobbies/%lld/ticket", id), 409);
    env_close(&e);
}

TEST(session_pool, bad_or_used_ticket_is_disconnected_silently) {
    env e;
    env_open(&e, 1, 0, 0);
    const i64 id = started_lobby(&e);
    char t1[64];
    ticket_of(&e, 1, id, t1);
    /* Not a ticket, a short ticket, a ticket with a NUL, and an action before joining. */
    const u64 bad = join(&e, "nope");
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, bad));
    EXPECT_EQ(de_session_loopback_bytes_sent(e.loop, bad), 0u);
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(e.loop, &c), DE_OK);
    const u8 nul[6] = {1, 4, 'a', 0, 'b', 'c'};
    (void)de_session_loopback_send(e.loop, c, nul, sizeof nul);
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, c));
    EXPECT_EQ(de_session_loopback_bytes_sent(e.loop, c), 0u);
    ASSERT_EQ(de_session_loopback_connect(e.loop, &c), DE_OK);
    const u8 early[6] = {2, 0, 0, 0, 0, 1};
    (void)de_session_loopback_send(e.loop, c, early, sizeof early);
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, c));
    EXPECT_EQ(de_session_loopback_bytes_sent(e.loop, c), 0u);
    /* A good ticket works once. */
    const u64 good = join(&e, t1);
    EXPECT_TRUE(de_session_loopback_is_open(e.loop, good));
    EXPECT_TRUE(de_session_loopback_bytes_sent(e.loop, good) > 0u);
    const u64 again = join(&e, t1);
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, again));
    EXPECT_EQ(de_session_loopback_bytes_sent(e.loop, again), 0u);
    /* An expired ticket (60 s) is refused. */
    char t0[64];
    ticket_of(&e, 0, id, t0);
    g_now = T0 + 61;
    const u64 late = join(&e, t0);
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, late));
    EXPECT_EQ(de_session_loopback_bytes_sent(e.loop, late), 0u);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.connections, 1u);
    env_close(&e);
}

TEST(session_pool, reconnect_with_a_new_ticket_resumes_the_seat) {
    env e;
    env_open(&e, 1, 0, 0);
    const i64 id = started_lobby(&e);
    char t[64];
    ticket_of(&e, 1, id, t);
    const u64 a = join(&e, t);
    u32 seat = 99;
    drain(&e, a, &seat);
    EXPECT_EQ(seat, 1u);
    de_session_loopback_close(e.loop, a);
    ticket_of(&e, 1, id, t);
    const u64 b = join(&e, t);
    seat = 99;
    EXPECT_EQ(drain(&e, b, &seat), 0x82);
    EXPECT_EQ(seat, 1u);
    env_close(&e);
}

TEST(session_pool, pool_size_spreads_sessions_and_a_full_pool_refuses) {
    env e;
    env_open(&e, 2, 1, 0);
    const i64 accounts[2] = {e.acc[0], e.acc[1]};
    EXPECT_EQ(de_session_pool_assign_host("alpha", 1001, accounts, 2, e.pool), 0);
    EXPECT_EQ(de_session_pool_assign_host("alpha", 1002, accounts, 2, e.pool), 0);
    u32 w1 = 99, w2 = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 1001, &w1, NULL), DE_OK);
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 1002, &w2, NULL), DE_OK);
    EXPECT_TRUE(w1 != w2);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.sessions, 2u);
    EXPECT_EQ(st.busiest, 1u);
    EXPECT_EQ(st.idlest, 1u);
    /* Both workers are full: the lobby still starts, but has no session. */
    EXPECT_EQ(de_session_pool_assign_host("alpha", 1003, accounts, 2, e.pool), 0);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", 1003, NULL, NULL), DE_ERR_NOT_FOUND);
    /* A seat count the plug-in refuses (count21: 2..8). */
    EXPECT_EQ(de_session_pool_assign_host("alpha", 1004, accounts, 1, e.pool), 0);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", 1004, NULL, NULL), DE_ERR_NOT_FOUND);
    de_error_clear();
    /* Settings errors. */
    de_session_pool_tenant_desc td = {0};
    td.tenant = "alpha";
    td.plugin = e.plugin;
    EXPECT_EQ(de_session_pool_add_tenant(e.pool, &td), DE_ERR_ALREADY_EXISTS);
    td.tenant = "gamma";
    td.pool_size = DE_SESSION_POOL_WORKERS_MAX + 1;
    EXPECT_EQ(de_session_pool_add_tenant(e.pool, &td), DE_ERR_INVALID_ARGUMENT);
    de_session_endpoint ep;
    EXPECT_EQ(de_session_pool_endpoint(e.pool, "gamma", &ep), DE_ERR_NOT_FOUND);
    de_error_clear();
    /* Destroy closes the running sessions as aborted and reports them. */
    de_session_pool_destroy(e.pool);
    e.pool = NULL;
    EXPECT_EQ(g_seen.count, 2u);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_ABORTED);
    EXPECT_EQ(g_seen.submitted, 0u);
    env_close(&e);
}

TEST(session_pool, session_nobody_joins_times_out) {
    env e;
    env_open(&e, 1, 0, 1000);
    const i64 id = started_lobby(&e);
    de_session_pool_update(e.pool, 1000);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", id, NULL, NULL), DE_OK);
    EXPECT_EQ(g_seen.count, 0u);
    de_session_pool_update(e.pool, 1);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", id, NULL, NULL), DE_ERR_NOT_FOUND);
    de_error_clear();
    ASSERT_EQ(g_seen.count, 1u);
    EXPECT_EQ(g_seen.lobby_id, id);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_ABORTED);
    EXPECT_EQ(reqf(&e, 0, "GET", "lobbies/%lld", id), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"closed\"") != NULL);
    /* A session somebody joined is not timed out. */
    const i64 id2 = started_lobby(&e);
    char t[64];
    ticket_of(&e, 0, id2, t);
    const u64 c = join(&e, t);
    EXPECT_TRUE(de_session_loopback_is_open(e.loop, c));
    de_session_pool_update(e.pool, 5000);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", id2, NULL, NULL), DE_OK);
    env_close(&e);
}

TEST(session_pool, other_tenants_use_the_fallback_hook) {
    env e;
    env_open(&e, 1, 0, 0);
    const i64 accounts[2] = {41, 42};
    EXPECT_EQ(de_session_pool_assign_host("beta", 7, accounts, 2, e.pool), 41);
    EXPECT_EQ(g_fallback_calls, 1u);
    EXPECT_EQ(de_session_pool_find(e.pool, "beta", 7, NULL, NULL), DE_ERR_NOT_FOUND);
    de_error_clear();
    EXPECT_EQ(de_session_pool_assign_host("beta", 7, accounts, 2, NULL), 0);
    env_close(&e);
}

TEST(session_pool, in_process_workers_play_a_game) {
    g_isolation = DE_SESSION_POOL_ISOLATION_IN_PROCESS;
    env e;
    env_open(&e, 1, 0, 0);
    g_isolation = DE_SESSION_POOL_ISOLATION_DEFAULT;
    const i64 id = started_lobby(&e);
    char t0[64], t1[64];
    ticket_of(&e, 0, id, t0);
    ticket_of(&e, 1, id, t1);
    const u64 c0 = join(&e, t0);
    const u64 c1 = join(&e, t1);
    EXPECT_EQ(drain(&e, c0, NULL), 0x82);
    EXPECT_EQ(drain(&e, c1, NULL), 0x82);
    for (u32 i = 0; i < 7; ++i)
        act(&e, i % 2 ? c1 : c0, i, 3);
    EXPECT_EQ(drain(&e, c0, NULL), 0x84);
    ASSERT_EQ(g_seen.count, 1u);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_FINISHED);
    EXPECT_FALSE(g_seen.crashed);
    env_close(&e);
}

#if !defined(_WIN32)
/* DBE-R17.AC3 (DENG-1099): a plug-in crash kills only its worker process. The pool reports that
 * worker's session as aborted (worker_crashed), closes its lobby, disconnects its clients and
 * starts the worker again; the session on the other worker keeps running, and the restarted
 * worker plays a new game to the end. */
TEST(session_pool, crashing_worker_aborts_only_its_sessions_and_restarts) {
    g_entry = crashing_plugin_entry;
    env e;
    env_open(&e, 2, 1, 0);
    g_entry = count21_plugin_entry;
    const i64 id = started_lobby(&e);
    u32 crashed_worker = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", id, &crashed_worker, NULL), DE_OK);
    const i64 accounts[2] = {e.acc[0], e.acc[1]};
    EXPECT_EQ(de_session_pool_assign_host("alpha", 1002, accounts, 2, e.pool), 0);
    u32 other_worker = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 1002, &other_worker, NULL), DE_OK);
    EXPECT_TRUE(other_worker != crashed_worker);
    char t0[64], t1[64];
    ticket_of(&e, 0, id, t0);
    ticket_of(&e, 1, id, t1);
    const u64 c0 = join(&e, t0);
    const u64 c1 = join(&e, t1);
    EXPECT_EQ(drain(&e, c0, NULL), 0x82);
    EXPECT_EQ(drain(&e, c1, NULL), 0x82);
    act(&e, c0, 0, 3);
    act(&e, c1, 1, 3);
    EXPECT_EQ(g_seen.count, 0u);
    act(&e, c0, 2, 0xFF); /* CRASHING_PLUGIN_TRIGGER */
    ASSERT_EQ(g_seen.count, 1u);
    EXPECT_EQ(g_seen.lobby_id, id);
    EXPECT_EQ(g_seen.worker, crashed_worker);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_ABORTED);
    EXPECT_TRUE(g_seen.crashed);
    EXPECT_EQ(g_seen.submitted, 0u);
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, c0));
    EXPECT_FALSE(de_session_loopback_is_open(e.loop, c1));
    EXPECT_EQ(reqf(&e, 0, "GET", "lobbies/%lld", id), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"closed\"") != NULL);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.crashes, 1u);
    EXPECT_EQ(st.restarts, 1u);
    EXPECT_EQ(st.sessions, 1u);
    EXPECT_EQ(st.connections, 0u);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", 1002, NULL, NULL), DE_OK);
    /* The restarted worker (the other one is full) plays a new game to the end. */
    const i64 id2 = started_lobby(&e);
    u32 w2 = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", id2, &w2, NULL), DE_OK);
    EXPECT_EQ(w2, crashed_worker);
    ticket_of(&e, 0, id2, t0);
    ticket_of(&e, 1, id2, t1);
    const u64 d0 = join(&e, t0);
    const u64 d1 = join(&e, t1);
    EXPECT_EQ(drain(&e, d0, NULL), 0x82);
    EXPECT_EQ(drain(&e, d1, NULL), 0x82);
    for (u32 i = 0; i < 7; ++i)
        act(&e, i % 2 ? d1 : d0, i, 3);
    EXPECT_EQ(drain(&e, d0, NULL), 0x84);
    ASSERT_EQ(g_seen.count, 2u);
    EXPECT_EQ(g_seen.lobby_id, id2);
    EXPECT_EQ((int)g_seen.reason, (int)DE_SESSION_END_FINISHED);
    EXPECT_FALSE(g_seen.crashed);
    EXPECT_EQ(g_seen.submitted, 2u);
    /* Destroy closes the other worker's session normally. */
    de_session_pool_destroy(e.pool);
    e.pool = NULL;
    EXPECT_EQ(g_seen.count, 3u);
    EXPECT_EQ(g_seen.lobby_id, 1002);
    EXPECT_FALSE(g_seen.crashed);
    env_close(&e);
}
#endif
