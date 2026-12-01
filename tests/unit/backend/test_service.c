/* Service hosting (DENG-995, Disegno DBE-R46).
 *
 * DBE-R46.AC1 crash_restores_within_budget (POSIX: a forked server is killed with SIGKILL, a new
 *             one starts on the same port; health is back in time and no acknowledged write is
 *             lost)
 * DBE-R46.AC3 crash_restores_within_budget (the client reports offline during the outage, and the
 *             call does not block), with backend_client.calls_never_block and
 *             builtin_transport_offline
 * also: the recovery defaults, the health route (200 and 503), the service loop (start, tick,
 * stop, errors, request_stop, SIGTERM), and install refused off Windows. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* sigaction, kill under -std=c11 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_backend_client.h>
#include <dengine/de_math.h>
#include <dengine/de_platform.h>
#include <dengine/de_task.h>

#include "backend/backend_internal.h"
#include "backend_test_client.h"
#include "de_test.h"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

TEST(backend_service, recovery_defaults_within_budget) {
    de_backend_service_recovery rec;
    memset(&rec, 0xff, sizeof rec);
    de_backend_service_default_recovery(&rec);
    for (u32 i = 0; i < 3; ++i) {
        EXPECT_GT(rec.restart_delay_ms[i], 0u);
        EXPECT_LT(rec.restart_delay_ms[i], DE_BACKEND_SERVICE_RESTORE_BUDGET_MS);
    }
    EXPECT_EQ(rec.restart_delay_ms[0], DE_BACKEND_SERVICE_RESTART_DELAY_MS);
    EXPECT_GT(rec.reset_period_s, 0u);
    de_backend_service_default_recovery(NULL); /* no crash */
}

TEST(backend_service, health_reports_database) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    ASSERT_EQ(de_backend_server_listen(srv), DE_OK);
    bt_resp r;
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n", &r));
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(strstr(r.body, "\"status\":\"ok\"") != NULL);
    EXPECT_TRUE(strstr(r.body, "\"uptime_s\":") != NULL);
    /* Storage gone: the proxy must see the service as down. */
    ASSERT_EQ(de_backend_db_exec(de_backend_server_db(srv), "DROP TABLE de_schema"), DE_OK);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n", &r));
    EXPECT_EQ(r.status, 503);
    EXPECT_TRUE(strstr(r.body, "unavailable") != NULL);
    de_error_clear();
    de_backend_server_destroy(srv);
}

/* ---------- the service loop ---------- */

typedef struct loop_rec {
    u32 starts, ticks, stops;
    u32 stop_after;     /* request a stop at this tick; 0 = never */
    u32 fail_at;        /* fail this tick; 0 = never */
    bool fail_start;
    bool raise_term_at; /* POSIX: raise SIGTERM at tick stop_after instead */
    u32 last_timeout;
} loop_rec;

static de_result lr_start(void *user) {
    loop_rec *l = (loop_rec *)user;
    ++l->starts;
    if (l->fail_start)
        return DE_FAIL(DE_ERR_IO, "start failed");
    return DE_OK;
}

static de_result lr_tick(void *user, u32 timeout_ms) {
    loop_rec *l = (loop_rec *)user;
    ++l->ticks;
    l->last_timeout = timeout_ms;
    if (l->fail_at && l->ticks == l->fail_at)
        return DE_FAIL(DE_ERR_NETWORK, "tick failed");
    if (l->stop_after && l->ticks == l->stop_after) {
#if !defined(_WIN32)
        if (l->raise_term_at) {
            (void)raise(SIGTERM);
            return DE_OK;
        }
#endif
        de_backend_service_request_stop();
    }
    return DE_OK;
}

static void lr_stop(void *user) { ++((loop_rec *)user)->stops; }

static de_backend_service_desc lr_desc(loop_rec *l) {
    de_backend_service_desc d = {0};
    d.name = "de_backend_test";
    d.start = lr_start;
    d.tick = lr_tick;
    d.stop = lr_stop;
    d.user = l;
    d.tick_ms = 1;
    return d;
}

TEST(backend_service, run_loop_lifecycle) {
    loop_rec l;
    memset(&l, 0, sizeof l);
    l.stop_after = 3;
    de_backend_service_desc d = lr_desc(&l);
    EXPECT_EQ(de_backend_service_run(&d), DE_OK);
    EXPECT_EQ(l.starts, 1u);
    EXPECT_EQ(l.ticks, 3u);
    EXPECT_EQ(l.stops, 1u);
    EXPECT_EQ(l.last_timeout, 1u);
    /* The stop flag is cleared by the next run. */
    memset(&l, 0, sizeof l);
    l.stop_after = 2;
    d.tick_ms = 0;
    EXPECT_EQ(de_backend_service_run(&d), DE_OK);
    EXPECT_EQ(l.ticks, 2u);
    EXPECT_EQ(l.last_timeout, 250u);
    memset(&l, 0, sizeof l);
    l.stop_after = 1;
    d.tick_ms = 60000;
    EXPECT_EQ(de_backend_service_run(&d), DE_OK);
    EXPECT_EQ(l.last_timeout, 1000u);
}

TEST(backend_service, run_loop_errors) {
    loop_rec l;
    memset(&l, 0, sizeof l);
    l.fail_start = true;
    de_backend_service_desc d = lr_desc(&l);
    EXPECT_EQ(de_backend_service_run(&d), DE_ERR_IO);
    EXPECT_EQ(l.ticks, 0u);
    EXPECT_EQ(l.stops, 0u); /* start cleans up after itself */

    memset(&l, 0, sizeof l);
    l.fail_at = 2;
    EXPECT_EQ(de_backend_service_run(&d), DE_ERR_NETWORK);
    EXPECT_EQ(l.stops, 1u);
    const de_error *e = de_error_last();
    ASSERT_TRUE(e != NULL);
    EXPECT_TRUE(strstr(e->message, "tick failed") != NULL);
    de_error_clear();

    EXPECT_EQ(de_backend_service_run(NULL), DE_ERR_INVALID_ARGUMENT);
    de_backend_service_desc bad = d;
    bad.tick = NULL;
    EXPECT_EQ(de_backend_service_run(&bad), DE_ERR_INVALID_ARGUMENT);
    bad = d;
    bad.name = "bad name";
    EXPECT_EQ(de_backend_service_run(&bad), DE_ERR_INVALID_ARGUMENT);
    bad.name = "";
    EXPECT_EQ(de_backend_service_run(&bad), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

static de_result nested_tick(void *user, u32 timeout_ms) {
    (void)timeout_ms;
    loop_rec *l = (loop_rec *)user;
    ++l->ticks;
    de_backend_service_desc d = lr_desc(l);
    l->fail_at = (u32)de_backend_service_run(&d); /* record the nested result */
    de_backend_service_request_stop();
    return DE_OK;
}

TEST(backend_service, one_run_per_process) {
    loop_rec l;
    memset(&l, 0, sizeof l);
    de_backend_service_desc d = lr_desc(&l);
    d.tick = nested_tick;
    EXPECT_EQ(de_backend_service_run(&d), DE_OK);
    EXPECT_EQ(l.fail_at, (u32)DE_ERR_BUSY);
    de_error_clear();
}

TEST(backend_service, install_refused_off_windows) {
#if defined(_WIN32)
    /* Installing needs an administrator; only argument checks run here. */
    de_backend_service_install_desc d = {0};
    d.name = "bad name";
    d.exe_path = "C:\\x.exe";
    EXPECT_EQ(de_backend_service_install(&d), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_service_uninstall("bad name"), DE_ERR_INVALID_ARGUMENT);
#else
    de_backend_service_install_desc d = {0};
    d.name = "de_backend";
    d.exe_path = "/opt/de/de-backend-service";
    EXPECT_EQ(de_backend_service_install(&d), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_backend_service_reconfigure(&d), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_backend_service_uninstall("de_backend"), DE_ERR_UNSUPPORTED);
#endif
    de_error_clear();
}

#if !defined(_WIN32)

TEST(backend_service, sigterm_stops_cleanly) {
    struct sigaction before, after;
    ASSERT_EQ(sigaction(SIGTERM, NULL, &before), 0);
    loop_rec l;
    memset(&l, 0, sizeof l);
    l.stop_after = 2;
    l.raise_term_at = true;
    de_backend_service_desc d = lr_desc(&l);
    EXPECT_EQ(de_backend_service_run(&d), DE_OK);
    EXPECT_EQ(l.ticks, 2u);
    EXPECT_EQ(l.stops, 1u);
    /* The previous handler is back. */
    ASSERT_EQ(sigaction(SIGTERM, NULL, &after), 0);
    EXPECT_TRUE(after.sa_handler == before.sa_handler);
}

/* ---------- AC1: kill the service, restart it, lose nothing ---------- */

typedef struct child_host {
    const char *db;
    u16 port;
    int report_fd;
    de_backend_server *srv;
} child_host;

static void write_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_server *srv = de_backend_request_server(req);
    const de_str body = de_backend_request_body(req);
    de_backend_stmt *st = NULL;
    bool row = false;
    de_result r =
        de_backend_db_prepare(de_backend_server_db(srv), "INSERT INTO svc_t(v) VALUES (?)", &st);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 1, body);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        de_error_clear();
        de_backend_respond_error(resp, 500, "internal", "write failed", (de_str){NULL, 0});
        return;
    }
    de_backend_respond_json(resp, 200, DE_STR("{\"ok\":true}"));
}

static de_result ch_start(void *user) {
    child_host *h = (child_host *)user;
    de_backend_server_desc d = {0};
    d.db_path = h->db;
    d.port = h->port;
    d.enable_health = true;
    DE_TRY(de_backend_server_create(&d, &h->srv));
    de_backend_route_desc rd = {0};
    rd.method = DE_BACKEND_POST;
    rd.scope = DE_BACKEND_SCOPE_PUBLIC;
    rd.pattern = "_svc_write";
    rd.handler = write_handler;
    de_result r = de_backend_db_exec(de_backend_server_db(h->srv),
                                     "CREATE TABLE IF NOT EXISTS svc_t(v TEXT NOT NULL)");
    if (r == DE_OK)
        r = de_backend_server_add_route(h->srv, &rd);
    if (r == DE_OK)
        r = de_backend_server_listen(h->srv);
    if (r != DE_OK)
        return r;
    const u16 port = de_backend_server_port(h->srv);
    if (write(h->report_fd, &port, sizeof port) != (ssize_t)sizeof port)
        return DE_FAIL(DE_ERR_IO, "report the port");
    return DE_OK;
}

static de_result ch_tick(void *user, u32 timeout_ms) {
    return de_backend_server_poll(((child_host *)user)->srv, timeout_ms);
}

static void ch_stop(void *user) { de_backend_server_destroy(((child_host *)user)->srv); }

/* Forks a backend process on `port` (0 = any); returns its pid and the port it bound. */
static pid_t spawn_backend(const char *db, u16 port, u16 *bound) {
    int fds[2];
    if (pipe(fds) != 0)
        return -1;
    const pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        child_host h;
        memset(&h, 0, sizeof h);
        h.db = db;
        h.port = port;
        h.report_fd = fds[1];
        de_backend_service_desc d = {0};
        d.name = "de_backend_test";
        d.start = ch_start;
        d.tick = ch_tick;
        d.stop = ch_stop;
        d.user = &h;
        d.tick_ms = 20;
        const de_result r = de_backend_service_run(&d);
        _exit(r == DE_OK ? 0 : 1);
    }
    close(fds[1]);
    *bound = 0;
    if (pid > 0 && read(fds[0], bound, sizeof *bound) != (ssize_t)sizeof *bound)
        *bound = 0;
    close(fds[0]);
    return pid;
}

static int http(u16 port, const char *method, const char *path, const char *body, char *out,
                size_t cap) {
    char head[256];
    const size_t bl = body ? strlen(body) : 0;
    const int n = snprintf(head, sizeof head,
                           "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
                           "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
                           method, path, bl);
    const de_str pieces[1] = {{head, (size_t)n}};
    size_t len = 0;
    const int st = de__bc_exchange("127.0.0.1", port, pieces, 1, (de_str){body, bl}, 2000, out,
                                   cap - 1, &len);
    out[st == 0 ? len : 0] = 0;
    if (st != 0 || len < 12 || strncmp(out, "HTTP/1.1 ", 9) != 0)
        return 0;
    return atoi(out + 9);
}

TEST(backend_service, crash_restores_within_budget) {
    char db[512];
    const char *dir = getenv("TMPDIR");
    snprintf(db, sizeof db, "%s/de_svc_%ld.db", dir && dir[0] ? dir : "/tmp", (long)getpid());
    u16 port = 0;
    pid_t pid = spawn_backend(db, 0, &port);
    ASSERT_GT(pid, 0);
    ASSERT_GT(port, 0);

    /* Acknowledged writes. */
    enum { WRITES = 20 };
    char out[4096];
    u32 acked = 0;
    for (u32 i = 0; i < WRITES; ++i) {
        char body[32];
        snprintf(body, sizeof body, "\"w%u\"", (unsigned)i);
        if (http(port, "POST", "/v1/_svc_write", body, out, sizeof out) == 200)
            ++acked;
    }
    EXPECT_EQ(acked, (u32)WRITES);

    /* The crash. */
    ASSERT_EQ(kill(pid, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFSIGNALED(status));

    /* During the outage the client reports offline with a typed error, and no call blocks
     * (DBE-R46.AC3). */
    {
        de_task_system *ts = NULL;
        de_task_system_desc td = {0};
        td.worker_count = 1;
        td.background_worker_count = 1;
        de_fp_env_init_thread();
        ASSERT_EQ(de_task_system_create(&td, &ts), DE_OK);
        char base[64];
        snprintf(base, sizeof base, "http://127.0.0.1:%u", (unsigned)port);
        de_backend_client_desc cd = {0};
        cd.tasks = ts;
        cd.base_url = base;
        cd.tenant = "cards";
        cd.backoff_ms = 1;
        cd.max_attempts = 2;
        cd.timeout_ms = 500;
        de_backend_client *c = NULL;
        ASSERT_EQ(de_backend_client_create(&cd, &c), DE_OK);
        de_backend_call *call = NULL;
        const u64 t0 = de_time_now_ns();
        ASSERT_EQ(de_backend_client_sign_in(c, "device", DE_STR("{}"), &call), DE_OK);
        EXPECT_LT(de_time_now_ns() - t0, 100000000ull); /* returns at once: < 100 ms */
        de_backend_call_wait(call);
        de_backend_call_result res;
        memset(&res, 0, sizeof res);
        EXPECT_EQ(de_backend_call_result_get(call, &res), DE_OK);
        EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OFFLINE);
        de_backend_call_release(call);
        EXPECT_FALSE(de_backend_client_online(c));
        de_backend_client_destroy(c);
        de_task_system_destroy(ts);
    }

    /* The restart, as the service manager does it, on the same port. */
    const u64 t0 = de_time_now_ns();
    u16 port2 = 0;
    pid = spawn_backend(db, port, &port2);
    ASSERT_GT(pid, 0);
    ASSERT_EQ(port2, port);
    int hs = 0;
    while (hs != 200 && de_time_now_ns() - t0 < 30000000000ull)
        hs = http(port, "GET", "/v1/_health", NULL, out, sizeof out);
    const u64 restore_ms = (de_time_now_ns() - t0) / 1000000ull;
    EXPECT_EQ(hs, 200);
    /* The service manager waits DE_BACKEND_SERVICE_RESTART_DELAY_MS before it starts the process
     * again; the rest is this start-up time. */
    EXPECT_LT(restore_ms + DE_BACKEND_SERVICE_RESTART_DELAY_MS,
              (u64)DE_BACKEND_SERVICE_RESTORE_BUDGET_MS);
    EXPECT_EQ(http(port, "POST", "/v1/_svc_write", "\"after\"", out, sizeof out), 200);

    /* A clean stop (SIGTERM) this time. */
    ASSERT_EQ(kill(pid, SIGTERM), 0);
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Every acknowledged write is there. */
    de_backend_db_desc dd = {0};
    dd.path = db;
    de_backend_db *d = NULL;
    ASSERT_EQ(de_backend_db_open(&dd, &d), DE_OK);
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(d, "SELECT count(*) FROM svc_t", &st), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    ASSERT_TRUE(row);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), (i64)acked + 1);
    de_backend_stmt_finalize(st);
    de_backend_db_close(d);

    char p[600];
    (void)remove(db);
    snprintf(p, sizeof p, "%s-wal", db);
    (void)remove(p);
    snprintf(p, sizeof p, "%s-shm", db);
    (void)remove(p);
}

#endif
