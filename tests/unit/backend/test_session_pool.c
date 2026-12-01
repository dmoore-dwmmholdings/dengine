/* de_session_pool: online session hosts as a per-tenant pool behind de_backend (DENG-1087, Disegno
 * DBE-R16). Lobbies, tickets and leaderboards run over a loopback socket as in test_play.c; game
 * clients reach the pool through the in-process session loopback. The game is count21
 * (tests/unit/session/count21_plugin.c, linked statically), or count21 with a crash on one action
 * (tests/conformance/backend/crashing_plugin.c). Workers are child processes (the default: fork()
 * on POSIX; on Windows this executable started again, DENG-1101, which needs the
 * de_session_pool_worker_main() hook below) unless a test asks for in-process workers.
 *
 * DBE-R16.AC1 bad_or_used_ticket_is_disconnected_silently,
 *             udp_join_refuses_foreign_forged_or_missing_tokens (DENG-1097)
 * DENG-1097 udp_lobby_assign_then_join_with_connect_token: a lobby assign, then a UDP join on
 *           127.0.0.1 with the connect token from the ticket route
 * DBE-R17.AC3 crashing_worker_aborts_only_its_sessions_and_restarts (DENG-1099)
 * DENG-1103 worker_log_records_reach_the_parent_sinks, oversized_worker_log_record_is_truncated,
 *           worker_log_flood_is_bounded_and_counted: log records of worker processes
 * also: backend ticket admits to the lobby seat, finished game feeds the leaderboard and closes
 * the lobby, per-tenant pool size and full pool, join timeout, fallback hook, destroy reports,
 * in-process workers. DENG-1094 (DBE-R48.AC1, AC6): the result carries the lobby's content, and
 * on_result stores the match history (lobby_content_with_a_plain_board_and_no_content_fall_back). */
#include <stdio.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <monocypher.h>

#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_net.h>
#include <dengine/de_session_pool.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#if defined(_WIN32)
/* DENG-1101: a Windows worker process is this test executable started again. The hook runs the
 * worker before de_test's main() (it never returns there), and in this process it lets the pools
 * start workers. */
DE__CONSTRUCTOR(de__test_session_pool_worker_hook) {
    int code = 0;
    if (de_session_pool_worker_main(&code))
        exit(code);
}
#endif

#define T0      1700000100
#define PLAYERS 3

const de_session_plugin_api *count21_plugin_entry(void);
const de_session_plugin_api *crashing_plugin_entry(void);
const de_session_plugin_api *logging_plugin_entry(void);

/* The game and the worker isolation of the next env_open(). */
static de_session_plugin_entry_fn g_entry = count21_plugin_entry;
static de_session_pool_isolation g_isolation = DE_SESSION_POOL_ISOLATION_DEFAULT;
/* The next env_open() serves game clients over UDP on 127.0.0.1 with connect tokens, and the
 * clocks run on real time (the transport checks token expiry against the real clock). */
static bool g_udp;
/* Optional overrides of the next env_open()'s lobby assign_host and session address callback. */
static de_backend_assign_host_fn g_test_assign;
static de_backend_session_address_fn g_test_addr_fn;

/* Test-only server key for connect tokens. Never a real key. */
static const u8 k_test_only_connect_key[32] = {
    0x54, 0x45, 0x53, 0x54, 0x2d, 0x4f, 0x4e, 0x4c, 0x59, 0x2d, 0x4b, 0x45, 0x59, 0x01, 0x02, 0x03,
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13};

/* DENG-1095: the next env_open() hands lobby content to the pool (assign_host_ex) and maps it with
 * a content callback; its tenant board is g_board and its logs go to g_log_dir (NULL = none). */
static bool g_use_ex;
static const char *g_board = "wins";
static const char *g_log_dir;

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
    i64 content_item;
    i64 content_version;
    i64 match_id; /* the match history row (DENG-1094) */
} seen;

static seen g_seen;

static void on_result(void *user, const de_session_pool_result *r) {
    de_backend_matches *const *matches = (de_backend_matches *const *)user;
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
    g_seen.content_item = r->content_item;
    g_seen.content_version = r->content_version;
    g_seen.match_id = 0;
    /* Match history, as the session service wires it (DENG-1094, DBE-R48.AC1). */
    if (matches && *matches) {
        const de_backend_match_record rec = {.lobby_id = r->lobby_id,
                                             .reason = (u32)r->report->reason,
                                             .seats = r->report->seats,
                                             .accounts = r->accounts,
                                             .scores = r->report->scores,
                                             .actions = r->report->actions,
                                             .seed = r->report->seed,
                                             .commitment = r->report->commitment,
                                             .final_state_hash = r->report->final_state_hash,
                                             .content_item = r->content_item,
                                             .content_version = r->content_version,
                                             .worker_crashed = r->worker_crashed};
        EXPECT_EQ(de_backend_matches_record(*matches, r->tenant, &rec, &g_seen.match_id), DE_OK);
    }
}

static u32 g_fallback_calls;

static i64 fallback(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count, void *user) {
    (void)tenant, (void)lobby_id, (void)count, (void)user;
    ++g_fallback_calls;
    return accounts[0];
}

/* ---------- environment ---------- */

/* The UDP transport's route: the pool picks the tenant from the connect token. `user` points at
 * env.pool, which is made after the transport. */
static bool route_to_pool(void *user, const de_session_udp_peer *peer, de_session_endpoint *out) {
    return de_session_pool_route(*(de_session_pool **)user, peer, out);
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
    de_backend_matches *matches;
    de_session_loopback *loop;
    de_session_udp *udp;
    char address[32];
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
    ",\"leaderboards\":{\"boards\":{\"wins\":{\"order\":\"desc\",\"reset\":\"none\"}"
    ",\"levels\":{\"order\":\"desc\",\"reset\":\"none\",\"per_content\":true}}}}";

#if !defined(_WIN32)
/* The content callback: item 11 has a clock config and version "cv-11"; item 22 keeps the tenant's
 * config with version "cv-22"; any other item has no settings. */
static u32 g_content_calls;
static bool test_content(const char *tenant, i64 item, i64 version, void *user,
                         de_session_pool_content *out) {
    static const u8 k_clock_cfg[1] = {1};
    (void)user;
    ++g_content_calls;
    if (strcmp(tenant, "alpha") != 0 || version != item * 10)
        return false;
    if (item == 11) {
        out->config = k_clock_cfg;
        out->config_size = sizeof k_clock_cfg;
        out->content_version = "cv-11";
        return true;
    }
    if (item == 22) {
        out->content_version = "cv-22";
        return true;
    }
    return false;
}

#endif

/* Opens the backend and a pool with tenant alpha (`pool_size` workers, `per_worker` sessions each,
 * `join_timeout_ms`). */
static void env_open(env *e, u32 pool_size, u32 per_worker, u32 join_timeout_ms) {
    memset(e, 0, sizeof *e);
    memset(&g_seen, 0, sizeof g_seen);
    g_fallback_calls = 0;
#if !defined(_WIN32)
    g_content_calls = 0;
#endif
    g_now = g_udp ? (i64)time(NULL) : T0;
    de_session_transport tr = {0};
    if (g_udp) {
        de_session_udp_desc ud = {0};
        memcpy(ud.server_key, k_test_only_connect_key, sizeof ud.server_key);
        ud.require_connect_token = true;
        ud.route = route_to_pool;
        ud.route_user = &e->pool;
        ASSERT_EQ(de_session_udp_create(&ud, &e->udp, &tr), DE_OK);
        snprintf(e->address, sizeof e->address, "127.0.0.1:%u", (unsigned)de_session_udp_port(e->udp));
    } else {
        ASSERT_EQ(de_session_loopback_create(NULL, &e->loop, &tr), DE_OK);
    }
    de_session_pool_desc pd = {0};
    pd.transport = tr;
    pd.on_result = on_result;
    pd.on_result_user = &e->matches; /* made after the server */
    pd.assign_host = fallback;
    pd.join_timeout_ms = join_timeout_ms;
    pd.isolation = g_isolation;
    pd.log_dir = g_log_dir;
    pd.log_prefix = "pool";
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
    if (g_test_assign) {
        ld.assign_host = g_test_assign;
        ld.assign_host_user = NULL;
    }
    if (g_use_ex) {
        ld.assign_host = NULL;
        ld.assign_host_ex = de_session_pool_assign_host_ex;
        ld.assign_host_ex_user = e->pool;
    }
    ld.session_address_fn = g_test_addr_fn;
    ld.clock = fake_clock;
    if (g_udp) {
        ld.connect_key = k_test_only_connect_key;
        ld.session_address = e->address;
    }
    ASSERT_EQ(de_backend_lobbies_create(e->srv, &ld, &e->lob), DE_OK);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = e->tc;
    bd.clock = fake_clock;
    ASSERT_EQ(de_backend_leaderboards_create(e->srv, &bd, &e->lb), DE_OK);
    de_backend_matches_desc md = {0};
    md.tenancy = e->tc;
    md.clock = fake_clock;
    ASSERT_EQ(de_backend_matches_create(e->srv, &md, &e->matches), DE_OK);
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
    tdsc.leaderboard = g_board;
#if !defined(_WIN32)
    if (g_use_ex)
        tdsc.content = test_content;
#endif
    ASSERT_EQ(de_session_pool_add_tenant(e->pool, &tdsc), DE_OK);
    de_session_endpoint ep;
    ASSERT_EQ(de_session_pool_endpoint(e->pool, "alpha", &ep), DE_OK);
    if (e->loop)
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
    if (e->udp)
        de_session_udp_destroy(e->udp);
    if (e->loop)
        de_session_loopback_destroy(e->loop);
    de_session_plugin_unload(e->plugin);
    de_backend_matches_destroy(e->matches);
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

/* ---------- log records of worker processes (DENG-1103) ---------- */

#define LOG_HELLO 0xF1u
#define LOG_BIG   0xF2u
#define LOG_FLOOD 0xF3u

typedef struct log_cap {
    u32 hello, big, flood, drop_notes;
    char hello_line[256];
    size_t big_len; /* the message after "[general] " */
    bool big_ends_cut;
} log_cap;

static void cap_sink(const de_log_record *rec, void *user) {
    log_cap *c = (log_cap *)user;
    char line[DE_LOG_MESSAGE_MAX + 1];
    const size_t n = rec->message.len < DE_LOG_MESSAGE_MAX ? rec->message.len : DE_LOG_MESSAGE_MAX;
    memcpy(line, rec->message.ptr, n);
    line[n] = '\0';
    if (strstr(line, "hello from the worker child")) {
        ++c->hello;
        snprintf(c->hello_line, sizeof c->hello_line, "%s", line);
    } else if (strstr(line, "[general] big:")) {
        ++c->big;
        c->big_len = strlen(strstr(line, "[general] ") + 10);
        c->big_ends_cut = n >= 3 && memcmp(line + n - 3, "...", 3) == 0;
    } else if (strstr(line, "[general] flood ")) {
        ++c->flood;
    } else if (strstr(line, "log records dropped")) {
        ++c->drop_notes;
    }
}

/* A pool with a logging worker and a started game: two joined clients. */
static void log_game(env *e, log_cap *cap, u64 *c0, u32 *worker) {
    memset(cap, 0, sizeof *cap);
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    de_log_add_sink(cap_sink, cap);
    g_entry = logging_plugin_entry;
    env_open(e, 1, 1, 0);
    g_entry = count21_plugin_entry;
    const i64 id = started_lobby(e);
    *worker = 99;
    ASSERT_EQ(de_session_pool_find(e->pool, "alpha", id, worker, NULL), DE_OK);
    char t0[64], t1[64];
    ticket_of(e, 0, id, t0);
    ticket_of(e, 1, id, t1);
    *c0 = join(e, t0);
    const u64 c1 = join(e, t1);
    EXPECT_EQ(drain(e, *c0, NULL), 0x82);
    EXPECT_EQ(drain(e, c1, NULL), 0x82);
}

/* DENG-1103: a DE_LOG line of the child process reaches the parent's sinks, tagged with the
 * tenant and the worker index. The log thread of the parent runs, as it does in a real service. */
TEST(session_pool, worker_log_records_reach_the_parent_sinks) {
    env e;
    log_cap cap;
    u64 c0 = 0;
    u32 worker = 99;
    log_game(&e, &cap, &c0, &worker);
    act(&e, c0, 0, LOG_HELLO);
    de_log_flush();
    EXPECT_EQ(cap.hello, 1u);
    char want[64];
    snprintf(want, sizeof want, "tenant alpha worker %u: [general] ", (unsigned)worker);
    EXPECT_TRUE(strstr(cap.hello_line, want) != NULL);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_TRUE(st.log_records >= 1u);
    EXPECT_EQ(st.log_dropped, 0u);
    env_close(&e);
    de_log_shutdown();
}

/* DENG-1103: a record over 512 bytes arrives cut, with "..." at the end. */
TEST(session_pool, oversized_worker_log_record_is_truncated) {
    env e;
    log_cap cap;
    u64 c0 = 0;
    u32 worker = 99;
    log_game(&e, &cap, &c0, &worker);
    act(&e, c0, 0, LOG_BIG);
    de_log_flush();
    EXPECT_EQ(cap.big, 1u);
    EXPECT_EQ(cap.big_len, 512u);
    EXPECT_TRUE(cap.big_ends_cut);
    env_close(&e);
    de_log_shutdown();
}

/* DENG-1103: 5000 records in a tight loop: only a bounded number cross, the rest are counted, and
 * the supervisor is not held up. */
TEST(session_pool, worker_log_flood_is_bounded_and_counted) {
    env e;
    log_cap cap;
    u64 c0 = 0;
    u32 worker = 99;
    log_game(&e, &cap, &c0, &worker);
    const i64 t0 = (i64)time(NULL);
    act(&e, c0, 0, LOG_FLOOD);
    EXPECT_TRUE((i64)time(NULL) - t0 < 5);
    de_log_flush();
    EXPECT_TRUE(cap.flood >= 1u);
    EXPECT_TRUE(cap.flood < 500u);
    EXPECT_TRUE(cap.drop_notes >= 1u);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_TRUE(st.log_dropped >= 4500u);
    EXPECT_TRUE(st.log_records + st.log_dropped >= 5000u);
    env_close(&e);
    de_log_shutdown();
}

/* ---------- UDP: lobby assign, then a UDP join with a connect token (DENG-1097) ---------- */

#if DE_HAS_NET

#include <dengine/de_net.h>

#define UDP_WAIT_MS 5000u

typedef struct udp_player {
    de_session_udp_client *c;
    char ticket[64];
    u8 token[DE_SESSION_UDP_TOKEN_BYTES];
} udp_player;

static void udp_step(env *e, udp_player *p, u32 n) {
    for (u32 i = 0; i < n; ++i)
        if (p[i].c)
            de_session_udp_client_poll(p[i].c);
    de_session_udp_poll(e->udp);
    de_session_pool_update(e->pool, 1);
    for (u32 i = 0; i < n; ++i)
        if (p[i].c)
            de_session_udp_client_poll(p[i].c);
    de_sleep_ns(200000ull);
}

/* Player `who` asks for a ticket of lobby `id`; returns the connect token and the address. */
static void udp_ticket(env *e, int who, i64 id, udp_player *p) {
    ASSERT_EQ(reqf(e, who, "POST", "lobbies/%lld/ticket", id), 201);
    at_str(e->r.body, "ticket", p->ticket, sizeof p->ticket);
    char tok64[256], addr[80];
    ASSERT_TRUE(at_str(e->r.body, "connect_token", tok64, sizeof tok64) != NULL);
    ASSERT_TRUE(at_str(e->r.body, "session_address", addr, sizeof addr) != NULL);
    EXPECT_STREQ(addr, e->address);
    EXPECT_EQ(at_int(e->r.body, "connect_expires_in"), (i64)DE_BACKEND_CONNECT_TOKEN_TTL);
    size_t n = 0;
    ASSERT_TRUE(de__b64url_decode(de_str_from_cstr(tok64), p->token, sizeof p->token, &n));
    EXPECT_EQ(n, (size_t)DE_SESSION_UDP_TOKEN_BYTES);
    crypto_wipe(tok64, sizeof tok64);
}

static de_session_udp_client_state udp_connect(env *e, udp_player *p, u32 n, u32 i) {
    de_session_udp_client_desc d = {.server_address = e->address};
    memcpy(d.connect_token, p[i].token, sizeof d.connect_token);
    ASSERT_EQ(de_session_udp_client_create(&d, &p[i].c), DE_OK);
    const u64 end = de_time_now_ns() + (u64)UDP_WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(p[i].c) == DE_SESSION_UDP_CLIENT_CONNECTING &&
           de_time_now_ns() < end)
        udp_step(e, p, n);
    return de_session_udp_client_get_state(p[i].c);
}

static void udp_join(udp_player *p, const char *ticket) {
    u8 m[2 + 64];
    const u32 len = (u32)strlen(ticket);
    m[0] = 1;
    m[1] = (u8)len;
    memcpy(m + 2, ticket, len);
    ASSERT_EQ(de_session_udp_client_send(p->c, m, 2 + len), DE_OK);
}

/* Waits for the next message of player `i` after a WELCOME (0x81, whose seat goes to `seat`);
 * returns its type (0 = none before the deadline or the close). */
static u8 udp_wait(env *e, udp_player *p, u32 n, u32 i, u32 *seat) {
    u8 buf[256];
    const u64 end = de_time_now_ns() + (u64)UDP_WAIT_MS * 1000000ull;
    for (;;) {
        const u32 len = de_session_udp_client_recv(p[i].c, buf, sizeof buf);
        if (len) {
            if (buf[0] == 0x81 && seat)
                *seat = (u32)buf[2] | ((u32)buf[3] << 8);
            if (buf[0] == 0x81)
                continue;
            return buf[0];
        }
        if (de_time_now_ns() >= end ||
            de_session_udp_client_get_state(p[i].c) == DE_SESSION_UDP_CLIENT_CLOSED)
            return 0;
        udp_step(e, p, n);
    }
}

/* Waits until player `i` is closed; true when it is, false at the deadline. */
static bool udp_wait_closed(env *e, udp_player *p, u32 n, u32 i) {
    const u64 end = de_time_now_ns() + (u64)UDP_WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(p[i].c) != DE_SESSION_UDP_CLIENT_CLOSED &&
           de_time_now_ns() < end)
        udp_step(e, p, n);
    return de_session_udp_client_get_state(p[i].c) == DE_SESSION_UDP_CLIENT_CLOSED;
}

static void udp_close(udp_player *p, u32 n) {
    for (u32 i = 0; i < n; ++i)
        if (p[i].c)
            de_session_udp_client_destroy(p[i].c);
    crypto_wipe(p, sizeof *p * n);
}

TEST(session_pool, udp_lobby_assign_then_join_with_connect_token) {
    g_udp = true;
    env e;
    env_open(&e, 1, 0, 0);
    const i64 id = started_lobby(&e);
    udp_player p[2] = {0};
    udp_ticket(&e, 0, id, &p[0]);
    udp_ticket(&e, 1, id, &p[1]);
    ASSERT_EQ(udp_connect(&e, p, 2, 0), DE_SESSION_UDP_CLIENT_CONNECTED);
    ASSERT_EQ(udp_connect(&e, p, 2, 1), DE_SESSION_UDP_CLIENT_CONNECTED);
    udp_join(&p[1], p[1].ticket);
    udp_join(&p[0], p[0].ticket);
    u32 seat0 = 99, seat1 = 99;
    EXPECT_EQ(udp_wait(&e, p, 2, 0, &seat0), 0x82);
    EXPECT_EQ(udp_wait(&e, p, 2, 1, &seat1), 0x82);
    EXPECT_EQ(seat0, 0u);
    EXPECT_EQ(seat1, 1u);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.sessions, 1u);
    EXPECT_EQ(st.connections, 2u);
    udp_close(p, 2);
    env_close(&e);
    g_udp = false;
}

/* DBE-R16.AC1: a token bound to another player, a token for a tenant without a pool, a changed
 * token and no token are all disconnected before any session byte. */
TEST(session_pool, udp_join_refuses_foreign_forged_or_missing_tokens) {
    g_udp = true;
    env e;
    env_open(&e, 1, 0, 0);
    const i64 id = started_lobby(&e);
    udp_player p[5] = {0};
    udp_ticket(&e, 0, id, &p[0]);
    udp_ticket(&e, 1, id, &p[1]);
    /* Player 1's token with player 0's ticket: the seat binding kicks it, the ticket is spent. */
    ASSERT_EQ(udp_connect(&e, p, 5, 1), DE_SESSION_UDP_CLIENT_CONNECTED);
    udp_join(&p[1], p[0].ticket);
    EXPECT_TRUE(udp_wait_closed(&e, p, 5, 1));
    EXPECT_EQ(de_session_udp_client_recv(p[1].c, (u8[8]){0}, 8), 0u);
    /* A valid token for a tenant this pool does not serve. */
    ASSERT_EQ(de_net_connect_token_generate(k_test_only_connect_key, (u64)e.acc[0],
                                            (u64)(g_now + 60), de_backend_tenant_token_user("beta"),
                                            p[2].token),
              DE_OK);
    EXPECT_NE(udp_connect(&e, p, 5, 2), DE_SESSION_UDP_CLIENT_CONNECTED);
    /* Player 0's token with one byte changed. */
    memcpy(p[3].token, p[0].token, sizeof p[3].token);
    p[3].token[20] ^= 1;
    EXPECT_NE(udp_connect(&e, p, 5, 3), DE_SESSION_UDP_CLIENT_CONNECTED);
    /* No token at all. */
    EXPECT_NE(udp_connect(&e, p, 5, 4), DE_SESSION_UDP_CLIENT_CONNECTED);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.connections, 0u);
    /* Player 0 still gets in with a fresh ticket and its own token. */
    udp_ticket(&e, 0, id, &p[0]);
    ASSERT_EQ(udp_connect(&e, p, 5, 0), DE_SESSION_UDP_CLIENT_CONNECTED);
    udp_join(&p[0], p[0].ticket);
    EXPECT_EQ(udp_wait(&e, p, 5, 0, NULL), 0x82);
    udp_close(p, 5);
    env_close(&e);
    g_udp = false;
}

TEST(session_pool, connect_token_settings_are_checked_and_off_by_default) {
    env e;
    env_open(&e, 1, 0, 0);
    /* Without a connect key the ticket response has no connect fields. */
    const i64 id = started_lobby(&e);
    ASSERT_EQ(reqf(&e, 0, "POST", "lobbies/%lld/ticket", id), 201);
    EXPECT_TRUE(strstr(e.r.body, "connect_token") == NULL);
    EXPECT_TRUE(strstr(e.r.body, "session_address") == NULL);
    static const u8 zero[32] = {0};
    const char *bad_addr[] = {NULL, "", "127.0.0.1", "host name:1", "a\"b:1"};
    de_backend_lobbies *l = NULL;
    de_backend_lobbies_desc ld = {0};
    ld.auth = e.auth;
    ld.tenancy = e.tc;
    ld.connect_key = zero;
    ld.session_address = "127.0.0.1:7777";
    EXPECT_EQ(de_backend_lobbies_create(e.srv, &ld, &l), DE_ERR_INVALID_ARGUMENT);
    ld.connect_key = k_test_only_connect_key;
    ld.connect_token_ttl_s = DE_BACKEND_CONNECT_TOKEN_TTL_MAX + 1;
    EXPECT_EQ(de_backend_lobbies_create(e.srv, &ld, &l), DE_ERR_INVALID_ARGUMENT);
    ld.connect_token_ttl_s = 0;
    for (u32 i = 0; i < sizeof bad_addr / sizeof bad_addr[0]; ++i) {
        ld.session_address = bad_addr[i];
        EXPECT_EQ(de_backend_lobbies_create(e.srv, &ld, &l), DE_ERR_INVALID_ARGUMENT);
    }
    EXPECT_TRUE(l == NULL);
    de_error_clear();
    /* The tenant value is stable, never 0, and differs per tenant. */
    EXPECT_EQ(de_backend_tenant_token_user("alpha"), de_backend_tenant_token_user("alpha"));
    EXPECT_NE(de_backend_tenant_token_user("alpha"), de_backend_tenant_token_user("beta"));
    EXPECT_NE(de_backend_tenant_token_user(""), 0ull);
    env_close(&e);
}

/* DENG-1104: the ticket carries the address of the lobby's own session host. */
static const char k_addr_a[] = "127.0.0.1:41001";
static const char k_addr_b[] = "[::1]:41002";
static i64 g_pick_calls;
static bool g_addr_none;
static env *g_addr_env;

/* The first lobby picks seat 0 as its session host, the second picks seat 1, and so on. */
static i64 pick_alternating(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count,
                            void *user) {
    (void)tenant, (void)lobby_id, (void)user;
    return accounts[(u32)(g_pick_calls++) % count];
}

static size_t addr_of_host(const char *tenant, i64 lobby_id, i64 host, char *out, size_t cap,
                           void *user) {
    (void)tenant, (void)lobby_id, (void)user;
    if (g_addr_none)
        return 0;
    const char *a = host == g_addr_env->acc[0]   ? k_addr_a
                    : host == g_addr_env->acc[1] ? k_addr_b
                                                 : NULL;
    if (!a || strlen(a) + 1 > cap)
        return 0;
    memcpy(out, a, strlen(a) + 1);
    return strlen(a);
}

TEST(session_pool, ticket_address_follows_the_lobbys_session_host) {
    g_udp = true;
    g_pick_calls = 0;
    g_addr_none = false;
    env e;
    g_addr_env = &e;
    g_test_assign = pick_alternating;
    g_test_addr_fn = addr_of_host;
    env_open(&e, 1, 0, 0);
    char addr[80];
    /* Lobby 1: session host = account 0 -> address A. */
    const i64 l1 = started_lobby(&e);
    ASSERT_EQ(reqf(&e, 0, "POST", "lobbies/%lld/ticket", l1), 201);
    ASSERT_TRUE(at_str(e.r.body, "session_address", addr, sizeof addr) != NULL);
    EXPECT_STREQ(addr, k_addr_a);
    EXPECT_EQ(at_int(e.r.body, "session_host"), e.acc[0]);
    EXPECT_EQ(de_backend_lobbies_close(e.lob, "alpha", l1), DE_OK);
    /* Lobby 2: session host = account 1 -> address B, for either seated player. */
    const i64 l2 = started_lobby(&e);
    ASSERT_EQ(reqf(&e, 0, "POST", "lobbies/%lld/ticket", l2), 201);
    ASSERT_TRUE(at_str(e.r.body, "session_address", addr, sizeof addr) != NULL);
    EXPECT_STREQ(addr, k_addr_b);
    ASSERT_EQ(reqf(&e, 1, "POST", "lobbies/%lld/ticket", l2), 201);
    ASSERT_TRUE(at_str(e.r.body, "session_address", addr, sizeof addr) != NULL);
    EXPECT_STREQ(addr, k_addr_b);
    EXPECT_EQ(de_backend_lobbies_close(e.lob, "alpha", l2), DE_OK);
    /* A host the callback has no address for uses the single session_address. */
    g_addr_none = true;
    const i64 l3 = started_lobby(&e);
    ASSERT_EQ(reqf(&e, 0, "POST", "lobbies/%lld/ticket", l3), 201);
    ASSERT_TRUE(at_str(e.r.body, "session_address", addr, sizeof addr) != NULL);
    EXPECT_STREQ(addr, e.address);
    env_close(&e);
    g_test_assign = NULL;
    g_test_addr_fn = NULL;
    g_addr_none = false;
    g_udp = false;
}

#endif

/* ---------- DENG-1095: the lobby's content reaches the session ---------- */

#if !defined(_WIN32)

/* Plays lobby `id` of players 0 and 1 to the end (7 actions of 3) and returns the worker and
 * session id it ran as. */
static void play_lobby(env *e, i64 id, u32 *worker, u32 *sid) {
    ASSERT_EQ(de_session_pool_find(e->pool, "alpha", id, worker, sid), DE_OK);
    char t0[64], t1[64];
    ticket_of(e, 0, id, t0);
    ticket_of(e, 1, id, t1);
    const u64 c0 = join(e, t0);
    const u64 c1 = join(e, t1);
    EXPECT_EQ(drain(e, c0, NULL), 0x82);
    EXPECT_EQ(drain(e, c1, NULL), 0x82);
    for (u32 i = 0; i < 7; ++i)
        act(e, i % 2 ? c1 : c0, i, 3);
    (void)drain(e, c0, NULL);
    (void)drain(e, c1, NULL);
}

/* A started lobby of players 0 and 1 with a content item and version (0 = none). */
static i64 content_lobby(env *e, i64 item, i64 version) {
    char body[96];
    if (item)
        snprintf(body, sizeof body, "{\"content\":{\"item\":%lld,\"version\":%lld}}",
                 (long long)item, (long long)version);
    else
        snprintf(body, sizeof body, "{}");
    ASSERT_EQ(req(e, 0, "POST", "lobbies", body), 201);
    const i64 id = at_int(e->r.body, "id");
    char code[16], jb[64];
    at_str(e->r.body, "join_code", code, sizeof code);
    snprintf(jb, sizeof jb, "{\"code\":\"%s\"}", code);
    ASSERT_EQ(req(e, 1, "POST", "lobbies/join", jb), 200);
    ASSERT_EQ(reqf(e, 0, "POST", "lobbies/%lld/start", id), 200);
    return id;
}

/* Reads the HEADER record of a session log (DBE-R20): the content version and the config bytes. */
static bool read_header(const char *dir, u32 worker, u32 sid, char cv[256], u8 cfg[16],
                        u32 *cfg_size) {
    char path[512];
    snprintf(path, sizeof path, "%s/pool-alpha-w%u-%u.delog", dir, (unsigned)worker,
             (unsigned)sid);
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    u8 buf[512];
    const size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    /* u32 size, kind, log_version, u32 session_id, u16 seats, commitment[32], i64 start_ms */
    size_t at = 4u + 1u + 1u + 4u + 2u + 32u + 8u;
    for (int k = 0; k < 2 && at < n; ++k) /* plug-in name and version */
        at += 1u + buf[at];
    if (at >= n)
        return false;
    const u32 cl = buf[at++];
    if (at + cl + 4u > n)
        return false;
    memcpy(cv, buf + at, cl);
    cv[cl] = '\0';
    at += cl;
    u32 cs = (u32)buf[at] | ((u32)buf[at + 1] << 8) | ((u32)buf[at + 2] << 16) |
             ((u32)buf[at + 3] << 24);
    at += 4u;
    if (cs > 16u || at + cs > n)
        return false;
    memcpy(cfg, buf + at, cs);
    *cfg_size = cs;
    return true;
}

/* Two lobbies with different content items get their own session config and log header version,
 * and their scores go to the per content board under their own item (DBE-R16, DBE-R14). */
TEST(session_pool, lobby_content_picks_session_config_header_and_board_item) {
    char dir[] = "de-sp-1095-logs"; /* in the test working directory */
    (void)!system("rm -rf de-sp-1095-logs");
    ASSERT_EQ(mkdir(dir, 0700), 0);
    g_use_ex = true;
    g_board = "levels";
    g_log_dir = dir;
    env e;
    env_open(&e, 1, 0, 0);
    g_use_ex = false;
    g_board = "wins";
    g_log_dir = NULL;
    u32 w[3], sid[3];
    const i64 a = content_lobby(&e, 11, 110);
    play_lobby(&e, a, &w[0], &sid[0]);
    EXPECT_EQ(g_seen.submitted, 2u);
    const i64 b = content_lobby(&e, 22, 220);
    play_lobby(&e, b, &w[1], &sid[1]);
    EXPECT_EQ(g_seen.submitted, 2u);
    /* A lobby without content falls back to the tenant's config and version; the per content
     * board refuses a score without an item, as before. */
    const i64 c = content_lobby(&e, 0, 0);
    play_lobby(&e, c, &w[2], &sid[2]);
    EXPECT_EQ(g_seen.submitted, 0u);
    EXPECT_EQ(g_content_calls, 2u);
    char cv[256];
    u8 cfg[16];
    u32 cs = 99;
    ASSERT_TRUE(read_header(dir, w[0], sid[0], cv, cfg, &cs));
    EXPECT_STREQ(cv, "cv-11");
    ASSERT_EQ(cs, 1u);
    EXPECT_EQ((int)cfg[0], 1);
    ASSERT_TRUE(read_header(dir, w[1], sid[1], cv, cfg, &cs));
    EXPECT_STREQ(cv, "cv-22");
    EXPECT_EQ(cs, 0u);
    ASSERT_TRUE(read_header(dir, w[2], sid[2], cv, cfg, &cs));
    EXPECT_STREQ(cv, "v1");
    EXPECT_EQ(cs, 0u);
    /* Each item has its own board. */
    EXPECT_EQ(req(&e, 2, "GET", "leaderboards/levels?content=11", NULL), 200);
    char acc1[64];
    snprintf(acc1, sizeof acc1, "\"account_id\":%lld,\"score\":1", (long long)e.acc[1]);
    EXPECT_TRUE(strstr(e.r.body, acc1) != NULL);
    EXPECT_EQ(req(&e, 2, "GET", "leaderboards/levels?content=22", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, acc1) != NULL);
    EXPECT_EQ(req(&e, 2, "GET", "leaderboards/levels?content=33", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, acc1) == NULL);
    env_close(&e);
    (void)!system("rm -rf de-sp-1095-logs");
}

/* A board that is not per content item takes the score with item 0 even for a lobby with content,
 * and a lobby without content keeps today's behaviour with the new hook (DENG-1095). */
TEST(session_pool, lobby_content_with_a_plain_board_and_no_content_fall_back) {
    g_use_ex = true;
    g_isolation = DE_SESSION_POOL_ISOLATION_IN_PROCESS;
    env e;
    env_open(&e, 1, 0, 0);
    g_use_ex = false;
    g_isolation = DE_SESSION_POOL_ISOLATION_DEFAULT;
    u32 w, sid;
    const i64 a = content_lobby(&e, 22, 220);
    play_lobby(&e, a, &w, &sid);
    EXPECT_EQ(g_seen.submitted, 2u);
    /* The result and the match history carry the lobby's content (DENG-1094, DBE-R48.AC6). */
    EXPECT_EQ(g_seen.content_item, 22);
    EXPECT_EQ(g_seen.content_version, 220);
    EXPECT_TRUE(g_seen.match_id > 0);
    const i64 b = content_lobby(&e, 0, 0);
    play_lobby(&e, b, &w, &sid);
    EXPECT_EQ(g_seen.submitted, 2u);
    EXPECT_EQ(g_seen.content_item, 0);
    EXPECT_EQ(g_seen.content_version, 0);
    EXPECT_EQ(g_content_calls, 1u);
    EXPECT_EQ(req(&e, 2, "GET", "leaderboards/wins", NULL), 200);
    ASSERT_EQ(req(&e, 1, "GET", "me/matches", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"content_item\":22,\"content_version\":220") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"content_item\":null,\"content_version\":null") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"reason\":\"finished\"") != NULL);
    EXPECT_EQ(req(&e, 2, "GET", "me/matches", NULL), 200);
    EXPECT_TRUE(strstr(e.r.body, "\"matches\":[]") != NULL);
    env_close(&e);
}
#endif
