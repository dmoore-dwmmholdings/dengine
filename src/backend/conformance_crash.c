/*
 * conformance_crash.c: the crash_isolation check of the plug-in conformance part (DENG-1093,
 * DENG-1099, Disegno DBE-R17.AC3).
 *
 * A game plug-in that crashes must end only its own session, which is marked aborted with its
 * input log kept. The check runs the crashing test plug-in through the real session pool with
 * worker processes (de_session_pool, DE_SESSION_POOL_ISOLATION_PROCESS): a tenant with two
 * workers of one session each, clients over the in-process loopback, tickets through a test
 * redeemer and a fixed seed. It checks that
 *   - the crashing step kills only its worker: the pool reports that session as aborted with
 *     worker_crashed set and disconnects its clients,
 *   - the session on the other worker and the pool (this process) are not affected: the other
 *     session accepts an action after the crash and later ends normally,
 *   - the pool restarts the worker, and the restarted worker takes a new session,
 *   - the crashed session's log is kept: it holds every action accepted before the crash, no END
 *     record (the session never ended: the supervisor marked it aborted), and it replays through
 *     the plug-in to the same state.
 * POSIX only (fork); elsewhere the check is skipped.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* mkdtemp under -std=c11 */
#endif
#include "backend_internal.h"

#include <dengine/de_memory.h>
#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include <stdio.h>
#include <string.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <stdlib.h>
#include <unistd.h>

#define CX_SEATS_MAX 16u
#define CX_LOBBY_BAD 1
#define CX_LOBBY_GOOD 2
#define CX_LOBBY_NEXT 3
#define CX_ACCOUNT0 100

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9, 0, 4, 5,
                                                 2, 3, 5, 3, 6, 0, 2, 8, 7, 4, 7, 1, 3, 5, 2, 6, 6};

/* What the pool reported. */
typedef struct cx_seen {
    u32 results;
    bool bad_seen;
    bool bad_crashed;
    de_session_end_reason bad_reason;
    bool good_crashed;
} cx_seen;

static void cx_on_result(void *user, const de_session_pool_result *r) {
    cx_seen *s = (cx_seen *)user;
    ++s->results;
    if (r->lobby_id == CX_LOBBY_BAD) {
        s->bad_seen = true;
        s->bad_crashed = r->worker_crashed;
        s->bad_reason = r->report->reason;
    } else if (r->worker_crashed) {
        s->good_crashed = true;
    }
}

/* Tickets are "<lobby>:<account>". */
static de_result cx_redeem(void *user, const char *tenant, const char *ticket, i64 *lobby,
                           i64 *account) {
    (void)user;
    (void)tenant;
    long long l = 0, a = 0;
    if (sscanf(ticket, "%lld:%lld", &l, &a) != 2)
        return DE_ERR_NOT_FOUND;
    *lobby = (i64)l;
    *account = (i64)a;
    return DE_OK;
}

static void cx_drain(de_session_loopback *lb, u64 c) {
    static u8 buf[8192];
    while (de_session_loopback_recv(lb, c, buf, sizeof buf) > 0) {
    }
}

static de_result cx_join(de_session_loopback *lb, i64 lobby, u32 seat, u64 *out) {
    char t[64];
    const int n = snprintf(t, sizeof t, "%lld:%lld", (long long)lobby,
                           (long long)(CX_ACCOUNT0 + (i64)seat));
    u8 m[2 + 64];
    m[0] = 1;
    m[1] = (u8)n;
    memcpy(m + 2, t, (size_t)n);
    de_result r = de_session_loopback_connect(lb, out);
    if (r == DE_OK)
        r = de_session_loopback_send(lb, *out, m, 2u + (u32)n);
    cx_drain(lb, *out);
    return r;
}

static void cx_act(de_session_loopback *lb, u64 c, u32 seq,
                   const de_backend_conformance_crash_step *s) {
    u8 msg[5 + DE_SESSION_ACTION_MAX];
    msg[0] = 2;
    msg[1] = (u8)seq;
    msg[2] = (u8)(seq >> 8);
    msg[3] = (u8)(seq >> 16);
    msg[4] = (u8)(seq >> 24);
    memcpy(msg + 5, s->action, s->size);
    (void)de_session_loopback_send(lb, c, msg, 5u + s->size);
    cx_drain(lb, c);
}

/* The one log file `<dir>/<prefix>-<id>.delog`, read whole. NULL when absent. */
static u8 *cx_read_log(const char *dir, const char *prefix, size_t *size) {
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    char path[1024] = "";
    size_t pl = strlen(prefix);
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (strncmp(e->d_name, prefix, pl) == 0 && e->d_name[pl] == '-')
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    closedir(d);
    if (!path[0])
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    u8 *buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long len = ftell(f);
        if (len > 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = (u8 *)malloc((size_t)len)) != NULL) {
            if (fread(buf, 1, (size_t)len, f) == (size_t)len)
                *size = (size_t)len;
            else {
                free(buf);
                buf = NULL;
            }
        }
    }
    fclose(f);
    return buf;
}

static void cx_cleanup(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        for (struct dirent *e; (e = readdir(d)) != NULL;) {
            if (e->d_name[0] == '.')
                continue;
            char p[1024];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            (void)unlink(p);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

#define CX_FAIL(...)                                  \
    do {                                              \
        snprintf(detail, cap, __VA_ARGS__);           \
        result = DE_BACKEND_CRASH_FAIL;               \
        goto done;                                    \
    } while (0)

int de_backend_conformance_crash_isolation(const de_backend_conformance_plugins_desc *d, u32 seats,
                                           char *detail, size_t cap) {
    detail[0] = '\0';
    if (!d->crasher || d->crash_step_count < 2 || !d->crash_steps) {
        snprintf(detail, cap, "no crashing plug-in given (de_backend_conformance_plugins_desc.crasher)");
        return DE_BACKEND_CRASH_SKIP;
    }
    if (seats == 0 || seats > CX_SEATS_MAX) {
        snprintf(detail, cap, "%u seats: the crash check plays 1 to %u", seats, CX_SEATS_MAX);
        return DE_BACKEND_CRASH_FAIL;
    }
    const u32 n = d->crash_step_count;
    for (u32 i = 0; i < n; ++i)
        if (d->crash_steps[i].seat >= seats || !d->crash_steps[i].action ||
            d->crash_steps[i].size == 0 || d->crash_steps[i].size > DE_SESSION_ACTION_MAX) {
            snprintf(detail, cap, "crash step %u is malformed", i);
            return DE_BACKEND_CRASH_FAIL;
        }
    const char *tmp = getenv("TMPDIR");
    char dir[512];
    snprintf(dir, sizeof dir, "%s/de-crash-XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
    if (!mkdtemp(dir)) {
        snprintf(detail, cap, "cannot make a temporary directory");
        return DE_BACKEND_CRASH_FAIL;
    }
    int result = DE_BACKEND_CRASH_PASS;
    u8 *log = NULL, *log_ok = NULL;
    size_t log_size = 0, ok_size = 0;
    cx_seen seen = {0};
    de_session_loopback *lb = NULL;
    de_session_pool *pool = NULL;
    de_session_transport tr = {0};
    if (de_session_loopback_create(NULL, &lb, &tr) != DE_OK)
        CX_FAIL("cannot create the loopback transport");
    de_session_pool_desc pd = {0};
    pd.transport = tr;
    pd.on_result = cx_on_result;
    pd.on_result_user = &seen;
    pd.log_dir = dir;
    pd.log_prefix = "cx";
    pd.isolation = DE_SESSION_POOL_ISOLATION_PROCESS;
    pd.worker_timeout_ms = 10000;
    if (de_session_pool_create(&pd, &pool) != DE_OK)
        CX_FAIL("cannot create the session pool");
    de__session_pool_set_test_hooks(pool, cx_redeem, NULL, k_seed);
    de_session_pool_tenant_desc td = {0};
    td.tenant = "crash";
    td.plugin = d->crasher;
    td.pool_size = 2;
    td.sessions_per_worker = 1;
    if (de_session_pool_add_tenant(pool, &td) != DE_OK)
        CX_FAIL("cannot start the worker processes");
    de_session_endpoint ep;
    if (de_session_pool_endpoint(pool, "crash", &ep) != DE_OK)
        CX_FAIL("the pool has no endpoint for the tenant");
    de_session_loopback_bind_endpoint(lb, &ep);

    i64 accounts[CX_SEATS_MAX];
    for (u32 s = 0; s < seats; ++s)
        accounts[s] = CX_ACCOUNT0 + (i64)s;
    (void)de_session_pool_assign_host("crash", CX_LOBBY_BAD, accounts, seats, pool);
    (void)de_session_pool_assign_host("crash", CX_LOBBY_GOOD, accounts, seats, pool);
    u32 w_bad = 0, w_good = 0;
    if (de_session_pool_find(pool, "crash", CX_LOBBY_BAD, &w_bad, NULL) != DE_OK ||
        de_session_pool_find(pool, "crash", CX_LOBBY_GOOD, &w_good, NULL) != DE_OK ||
        w_bad == w_good)
        CX_FAIL("the pool did not start a session on each worker");
    u64 bad[CX_SEATS_MAX] = {0}, good[CX_SEATS_MAX] = {0};
    for (u32 s = 0; s < seats; ++s)
        if (cx_join(lb, CX_LOBBY_BAD, s, &bad[s]) != DE_OK ||
            cx_join(lb, CX_LOBBY_GOOD, s, &good[s]) != DE_OK ||
            !de_session_loopback_is_open(lb, bad[s]) || !de_session_loopback_is_open(lb, good[s]))
            CX_FAIL("seat %u could not join its pooled session", s);

    /* Both sessions play the accepted steps but the other session keeps its last one for after
     * the crash. */
    for (u32 i = 0; i + 1u < n; ++i) {
        cx_act(lb, bad[d->crash_steps[i].seat], i, &d->crash_steps[i]);
        if (i + 2u < n)
            cx_act(lb, good[d->crash_steps[i].seat], i, &d->crash_steps[i]);
    }
    if (seen.results != 0)
        CX_FAIL("a session ended before the crashing step (%u results)", seen.results);
    cx_act(lb, bad[d->crash_steps[n - 1u].seat], n - 1u, &d->crash_steps[n - 1u]);
    if (!seen.bad_seen)
        CX_FAIL("the crashing step did not end the crashing session");
    if (!seen.bad_crashed)
        CX_FAIL("the crashing step did not crash the plug-in's worker process");
    if (seen.bad_reason != DE_SESSION_END_ABORTED)
        CX_FAIL("the crashed session was reported with reason %d, not aborted",
                (int)seen.bad_reason);
    for (u32 s = 0; s < seats; ++s)
        if (de_session_loopback_is_open(lb, bad[s]))
            CX_FAIL("a client of the crashed session is still connected");
    if (seen.good_crashed || seen.results != 1)
        CX_FAIL("the crash ended other sessions (%u results)", seen.results);
    /* The other session keeps playing. */
    cx_act(lb, good[d->crash_steps[n - 2u].seat], n - 2u, &d->crash_steps[n - 2u]);
    for (u32 s = 0; s < seats; ++s)
        if (!de_session_loopback_is_open(lb, good[s]))
            CX_FAIL("a client of the session on the other worker was disconnected");
    de_session_pool_stats st;
    if (de_session_pool_get_stats(pool, "crash", &st) != DE_OK || st.crashes != 1 ||
        st.restarts != 1 || st.sessions != 1)
        CX_FAIL("the pool did not restart the crashed worker (crashes %u, restarts %u, "
                "sessions %u)", st.crashes, st.restarts, st.sessions);
    (void)de_session_pool_assign_host("crash", CX_LOBBY_NEXT, accounts, seats, pool);
    u32 w_next = 0;
    if (de_session_pool_find(pool, "crash", CX_LOBBY_NEXT, &w_next, NULL) != DE_OK ||
        w_next != w_bad)
        CX_FAIL("the restarted worker does not take a new session");
    /* Destroy closes the other two sessions: END (aborted) in their logs. */
    de_session_pool_destroy(pool);
    pool = NULL;
    if (seen.good_crashed || seen.results != 3)
        CX_FAIL("the pool did not close the remaining sessions cleanly");

    char prefix[64];
    snprintf(prefix, sizeof prefix, "cx-crash-w%u", w_bad);
    log = cx_read_log(dir, prefix, &log_size);
    if (!log)
        CX_FAIL("the crashed session's input log is missing");
    de_session_replay_result r;
    de_result rc = de_session_replay(d->crasher, log, log_size, k_seed, &r);
    if (rc != DE_OK)
        CX_FAIL("the crashed session's log does not replay (result %d)", (int)rc);
    if (r.actions != n - 1u)
        CX_FAIL("the crashed session's log holds %u actions, expected the %u accepted before the "
                "crash", r.actions, n - 1u);
    if (r.ended)
        CX_FAIL("the crashed session's log has an END record: the session was not aborted by "
                "its supervisor");
    snprintf(prefix, sizeof prefix, "cx-crash-w%u", w_good);
    log_ok = cx_read_log(dir, prefix, &ok_size);
    if (!log_ok || de_session_replay(d->crasher, log_ok, ok_size, k_seed, &r) != DE_OK ||
        r.actions != n - 1u || !r.ended)
        CX_FAIL("the session on the other worker did not end cleanly with its log");
done:
    de_session_pool_destroy(pool);
    de_session_loopback_destroy(lb);
    de_error_clear();
    free(log);
    free(log_ok);
    cx_cleanup(dir);
    return result;
}
#else
int de_backend_conformance_crash_isolation(const de_backend_conformance_plugins_desc *d, u32 seats,
                                           char *detail, size_t cap) {
    (void)d;
    (void)seats;
    snprintf(detail, cap, "worker processes are not available on this platform");
    return DE_BACKEND_CRASH_SKIP;
}
#endif
