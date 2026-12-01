/* bench_session_pool.c: throughput of the session pool with worker PROCESSES (DENG-1102).
 *
 * bench_session measures one in-process host. This benchmark measures the pool of DENG-1087 and
 * DENG-1099: `--workers W` sandboxed worker processes of one tenant, N four-seat count21
 * sessions spread over them, clients on the loopback transport. Every round, each session takes
 * one scripted action from the seat to move (one pool-to-worker message), the pool is updated
 * once (one update per worker), then every seat reads its replies. A finished game is replaced
 * at once (a new lobby: one create and four admits), so N stays constant.
 *
 *   bench_session_pool                          200 sessions, 4 workers, 10 s
 *   bench_session_pool --sessions N --workers W --seats S --ms T
 *   bench_session_pool --pipeline               pipelined worker calls (de_session_pool_desc)
 *   bench_session_pool --quick                  20 sessions, 2 workers, 0.3 s (CTest)
 *
 * Last line: `RESULT mode=... sessions=... workers=... actions_per_s=... sessions_per_s=...`.
 * sessions_per_s counts games played to the end. Exit code 1 when a session is lost, an action
 * is rejected or a worker crashes; timings never fail. POSIX only (worker processes). */
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include "backend/backend_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const de_session_plugin_api *count21_plugin_entry(void);

#define SEATS_MAX 8u

typedef struct slot {
    i64 lobby;
    u64 conn[SEATS_MAX];
    u32 seq[SEATS_MAX];
    u32 counter, turn;
    bool done;
} slot;

static de_session_pool *g_pool;
static de_session_loopback *g_lb;
static u32 g_seats = 4;
static i64 g_next_lobby = 1;
static u64 g_finished, g_aborted, g_replies, g_rejects;

static void on_result(void *user, const de_session_pool_result *r) {
    (void)user;
    if (r->report->reason == DE_SESSION_END_FINISHED)
        g_finished++;
    else
        g_aborted++;
}

/* Tickets are "<lobby>.<account>"; accounts are lobby * 16 + seat. */
static de_result redeem(void *user, const char *tenant, const char *ticket, i64 *lobby,
                        i64 *account) {
    (void)user;
    (void)tenant;
    char *end = NULL;
    *lobby = (i64)strtoll(ticket, &end, 10);
    if (!end || *end != '.')
        return DE_ERR_NOT_FOUND;
    *account = (i64)strtoll(end + 1, NULL, 10);
    return DE_OK;
}

static void drain(u64 c) {
    u8 buf[256];
    while (de_session_loopback_recv(g_lb, c, buf, sizeof buf) != 0) {
        g_replies++;
        if (buf[0] == 0x83)
            g_rejects++;
    }
}

static bool open_slot(slot *s) {
    memset(s, 0, sizeof *s);
    s->lobby = g_next_lobby++;
    i64 accounts[SEATS_MAX];
    for (u32 seat = 0; seat < g_seats; ++seat)
        accounts[seat] = s->lobby * 16 + seat;
    (void)de_session_pool_assign_host("bench", s->lobby, accounts, g_seats, g_pool);
    if (de_session_pool_find(g_pool, "bench", s->lobby, NULL, NULL) != DE_OK)
        return false;
    for (u32 seat = 0; seat < g_seats; ++seat) {
        char text[48];
        const int n = snprintf(text, sizeof text, "%lld.%lld", (long long)s->lobby,
                               (long long)accounts[seat]);
        u8 msg[2 + 48];
        msg[0] = 1;
        msg[1] = (u8)n;
        memcpy(msg + 2, text, (size_t)n);
        if (de_session_loopback_connect(g_lb, &s->conn[seat]) != DE_OK ||
            de_session_loopback_send(g_lb, s->conn[seat], msg, 2u + (u32)n) != DE_OK)
            return false;
        s->seq[seat] = 1;
    }
    return true;
}

static void close_slot(slot *s) {
    for (u32 seat = 0; seat < g_seats; ++seat)
        if (s->conn[seat])
            de_session_loopback_close(g_lb, s->conn[seat]);
}

/* Sends one scripted action from the seat to move. */
static bool act(slot *s, u64 *actions) {
    const u32 amount = 1u + (s->counter + s->turn) % 3u;
    const u32 seat = s->turn;
    u8 msg[6];
    msg[0] = 2;
    memcpy(msg + 1, &s->seq[seat], 4); /* little-endian hosts only: x64 and arm64 */
    msg[5] = (u8)amount;
    if (de_session_loopback_send(g_lb, s->conn[seat], msg, sizeof msg) != DE_OK)
        return false;
    s->seq[seat]++;
    ++*actions;
    s->counter += amount;
    s->turn = (s->turn + 1u) % g_seats;
    s->done = s->counter >= 21u;
    return true;
}

static bool arg_u32(int argc, char **argv, int *i, const char *name, u32 *out) {
    if (strcmp(argv[*i], name) != 0 || *i + 1 >= argc)
        return false;
    *out = (u32)strtoul(argv[++*i], NULL, 10);
    return true;
}

int main(int argc, char **argv) {
    u32 sessions = 200, seats = 4, ms = 10000, workers = 4;
    bool pipeline = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0) {
            sessions = 20;
            workers = 2;
            ms = 300;
        } else if (strcmp(argv[i], "--pipeline") == 0) {
            pipeline = true;
        } else if (!arg_u32(argc, argv, &i, "--sessions", &sessions) &&
                   !arg_u32(argc, argv, &i, "--seats", &seats) &&
                   !arg_u32(argc, argv, &i, "--workers", &workers) &&
                   !arg_u32(argc, argv, &i, "--ms", &ms)) {
            fputs("usage: bench_session_pool [--quick] [--pipeline] [--sessions N] "
                  "[--workers W] [--seats 2..8] [--ms T]\n",
                  stderr);
            return 2;
        }
    }
    if (sessions < 1 || seats < 2 || seats > SEATS_MAX || ms < 1 || workers < 1 ||
        workers > DE_SESSION_POOL_WORKERS_MAX) {
        fputs("bench_session_pool: bad arguments\n", stderr);
        return 2;
    }
    g_seats = seats;

    de_session_transport tr;
    de_session_plugin *plugin = NULL;
    if (de_session_loopback_create(NULL, &g_lb, &tr) != DE_OK ||
        de_session_plugin_from_entry(count21_plugin_entry, NULL, &plugin) != DE_OK)
        return 1;
    de_session_pool_desc pd = {0};
    pd.transport = tr;
    pd.on_result = on_result;
    pd.isolation = DE_SESSION_POOL_ISOLATION_PROCESS;
    pd.pipeline = pipeline;
    if (de_session_pool_create(&pd, &g_pool) != DE_OK) {
        fputs("bench_session_pool: no worker processes on this platform\n", stderr);
        return 1;
    }
    de__session_pool_set_test_hooks(g_pool, redeem, NULL, NULL);
    de_session_pool_tenant_desc td = {0};
    td.tenant = "bench";
    td.plugin = plugin;
    td.pool_size = workers;
    td.sessions_per_worker = sessions / workers + 8u;
    td.max_seats = seats;
    td.grace_ms = 5000;
    de_session_endpoint ep;
    if (de_session_pool_add_tenant(g_pool, &td) != DE_OK ||
        de_session_pool_endpoint(g_pool, "bench", &ep) != DE_OK)
        return 1;
    de_session_loopback_bind_endpoint(g_lb, &ep);

    slot *slots = (slot *)calloc(sessions, sizeof *slots);
    if (!slots)
        return 1;
    const u64 t_open0 = de_time_now_ns();
    for (u32 i = 0; i < sessions; ++i)
        if (!open_slot(&slots[i])) {
            fputs("bench_session_pool: cannot open a session\n", stderr);
            return 1;
        }
    de_session_pool_update(g_pool, 0); /* every admit answered */
    for (u32 i = 0; i < sessions; ++i)
        for (u32 seat = 0; seat < seats; ++seat)
            drain(slots[i].conn[seat]);
    const double open_s = (double)(de_time_now_ns() - t_open0) / 1e9;

    /* Timed loop: one action per session, one pool update, then every seat reads. */
    u64 actions = 0, rounds = 0;
    const u64 t0 = de_time_now_ns(), limit = (u64)ms * 1000000ull;
    u64 now = t0;
    const u64 finished0 = g_finished;
    bool ok = true;
    while (ok && now - t0 < limit) {
        for (u32 i = 0; i < sessions && ok; ++i)
            ok = act(&slots[i], &actions);
        de_session_pool_update(g_pool, 20);
        for (u32 i = 0; i < sessions && ok; ++i) {
            for (u32 seat = 0; seat < seats; ++seat)
                drain(slots[i].conn[seat]);
            if (slots[i].done) { /* the worker ended it: open the next game */
                close_slot(&slots[i]);
                ok = open_slot(&slots[i]);
            }
        }
        ++rounds;
        now = de_time_now_ns();
    }
    const double secs = (double)(now - t0) / 1e9;
    const u64 games = g_finished - finished0;
    de_session_pool_stats st = {0};
    (void)de_session_pool_get_stats(g_pool, "bench", &st);
    ok = ok && st.sessions == sessions && g_rejects == 0 && g_aborted == 0 && st.crashes == 0;

    for (u32 i = 0; i < sessions; ++i)
        close_slot(&slots[i]);
    free(slots);
    de_session_pool_destroy(g_pool);
    de_session_loopback_destroy(g_lb);
    de_session_plugin_unload(plugin);

    printf("opened %u x %u-seat sessions on %u workers in %.3f s; %llu rounds, %llu replies, "
           "%llu rejects, %u crashes\n",
           sessions, seats, workers, open_s, (unsigned long long)rounds,
           (unsigned long long)g_replies, (unsigned long long)g_rejects, st.crashes);
    printf("RESULT mode=%s sessions=%u workers=%u seats=%u seconds=%.3f actions=%llu "
           "actions_per_s=%.0f games=%llu sessions_per_s=%.0f rounds_per_s=%.1f\n",
           pipeline ? "pipeline" : "sync", sessions, workers, seats, secs,
           (unsigned long long)actions, (double)actions / secs, (unsigned long long)games,
           (double)games / secs, (double)rounds / secs);
    if (!ok)
        fputs("bench_session_pool: FAILED (lost session, rejected action or crash)\n", stderr);
    return ok ? 0 : 1;
}
