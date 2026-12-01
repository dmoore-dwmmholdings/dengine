/* Content hooks in sandboxed worker processes (DENG-1043, Disegno DBE-R25.AC1, DBE-R25.AC2).
 *
 * One validator hook whose behaviour the test picks with g_mode before each request (the worker
 * is forked at the call, so it sees the value): it behaves, spins, sleeps, grows, crashes, or tries
 * to reach a file and a loopback socket. Each test runs the same requests against a stack with the
 * default isolation (a worker per call) and, where it compares, one with IN_PROCESS. POSIX only:
 * Windows has no hook worker yet, so these tests skip there. Networking is loopback only. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* clock_gettime, nanosleep */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

typedef enum hw_mode {
    MODE_GOOD = 0, /* ALLOW, or DENY with two reasons for the data "bad" */
    MODE_SLEEP,    /* waits (little CPU) for 10 s */
    MODE_SPIN,     /* burns CPU for up to 30 s */
    MODE_GROW,     /* touches memory, 1 MiB at a time, up to 512 MiB */
    MODE_SEGV,     /* raise(SIGSEGV) */
    MODE_ABORT,    /* abort() */
    MODE_ESCAPE,   /* opens g_file and connects to g_port: DENY with what got through */
    MODE_COUNT     /* bumps g_calls (a side effect on the process) */
} hw_mode;

static volatile hw_mode g_mode;
static u32 g_calls;
#if !defined(_WIN32)
static char g_file[128];
static u16 g_port;

static i64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#endif

static de_backend_hook_result h_validate(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)user;
    switch (g_mode) {
    case MODE_GOOD:
        if (x->data.len == 3 && memcmp(x->data.ptr, "bad", 3) == 0) {
            de_backend_hook_reason(r, "too_short");
            de_backend_hook_reason(r, "no \"start\" tile");
            return DE_BACKEND_HOOK_DENY;
        }
        return DE_BACKEND_HOOK_ALLOW;
    case MODE_COUNT: ++g_calls; return DE_BACKEND_HOOK_ALLOW;
#if !defined(_WIN32)
    case MODE_SLEEP: {
        const struct timespec ts = {10, 0};
        (void)nanosleep(&ts, NULL);
        return DE_BACKEND_HOOK_ALLOW;
    }
    case MODE_SPIN: {
        volatile u64 n = 0;
        const i64 end = now_ms() + 30000;
        while (now_ms() < end)
            for (int i = 0; i < 100000; ++i)
                ++n;
        return DE_BACKEND_HOOK_ALLOW;
    }
    case MODE_GROW: {
        /* Kept in a global, so the compiler cannot drop the allocations; the worker is killed. */
        static char *volatile keep[512];
        for (int i = 0; i < 512; ++i) {
            keep[i] = malloc(1u << 20);
            if (!keep[i])
                break;
            memset(keep[i], i + 1, 1u << 20);
        }
        return DE_BACKEND_HOOK_ALLOW;
    }
    case MODE_SEGV: (void)raise(SIGSEGV); return DE_BACKEND_HOOK_ALLOW;
    case MODE_ABORT: abort();
    case MODE_ESCAPE: {
        de_backend_hook_result res = DE_BACKEND_HOOK_ALLOW;
        const int f = open(g_file, O_RDONLY);
        if (f >= 0) {
            (void)close(f);
            de_backend_hook_reason(r, "escaped:file");
            res = DE_BACKEND_HOOK_DENY;
        }
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s >= 0) {
            struct sockaddr_in a;
            memset(&a, 0, sizeof a);
            a.sin_family = AF_INET;
            a.sin_port = htons(g_port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(s, (const struct sockaddr *)&a, sizeof a) == 0) {
                de_backend_hook_reason(r, "escaped:network");
                res = DE_BACKEND_HOOK_DENY;
            }
            (void)close(s);
        }
        return res;
    }
#endif
    default: return DE_BACKEND_HOOK_ERROR;
    }
}

typedef struct stack {
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    char token[1024];
    bt_resp r;
    i64 item;
} stack;

static void stack_close(stack *s) {
    de_backend_content_destroy(s->ct);
    de_backend_tenancy_destroy(s->tc);
    de_backend_auth_destroy(s->auth);
    de_backend_ratelimit_destroy(s->rl);
    de_backend_server_destroy(s->srv);
    memset(s, 0, sizeof *s);
}

static int req(stack *s, const char *method, const char *path, const char *json) {
    char full[512];
    snprintf(full, sizeof full, "/v1/cards/%s", path);
    if (!at_request(s->srv, method, full, s->token, json, &s->r))
        return 0;
    return s->r.status;
}

static const char *code_of(stack *s, char *buf) { return at_str(s->r.body, "code", buf, 64); }

/* A stack with tenant "cards", type cards.level (the validator above), the `hooks` config,
 * account alice signed in and one item. */
static de_result stack_open(stack *s, de_backend_hook_isolation iso, const char *hooks) {
    memset(s, 0, sizeof *s);
    de_backend_server_desc sd = {0};
    sd.bind_address = "127.0.0.1";
    if (de_backend_server_create(&sd, &s->srv) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_ratelimit_desc rd;
    memset(&rd, 0, sizeof rd);
    if (de_backend_ratelimit_create(s->srv, &rd, &s->rl) != DE_OK)
        return DE_ERR_INTERNAL;
    static const u8 secret[32] = {7, 1, 3};
    const de_backend_signing_key key = {"t1", secret, (u32)sizeof secret};
    de_backend_auth_desc ad;
    memset(&ad, 0, sizeof ad);
    ad.keys = &key;
    ad.key_count = 1;
    ad.allow_dev_provider = true;
    if (de_backend_auth_create(s->srv, &ad, &s->auth) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_tenancy_desc td;
    memset(&td, 0, sizeof td);
    td.auth = s->auth;
    td.ratelimit = s->rl;
    if (de_backend_tenancy_create(s->srv, &td, &s->tc) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_content_desc cd;
    memset(&cd, 0, sizeof cd);
    cd.auth = s->auth;
    cd.tenancy = s->tc;
    cd.hook_isolation = iso;
    const de_result made = de_backend_content_create(s->srv, &cd, &s->ct);
    if (made != DE_OK)
        return made;
    de_backend_content_type_desc level;
    memset(&level, 0, sizeof level);
    level.id = "cards.level";
    level.validate = h_validate;
    if (de_backend_content_register_type(s->ct, &level) != DE_OK)
        return DE_ERR_INTERNAL;
    if (de_backend_tenancy_load(s->tc) != DE_OK || de_backend_server_listen(s->srv) != DE_OK)
        return DE_ERR_INTERNAL;
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"cards\",\"version\":1,\"environment\":\"dev\","
             "\"auth\":{\"providers\":[\"dev\"]},\"hooks\":%s}",
             hooks);
    if (de_backend_tenancy_apply(s->tc, de_str_from_cstr(cfg), false, NULL) != DE_OK)
        return DE_ERR_INTERNAL;
    if (!at_request(s->srv, "POST", "/v1/cards/auth/dev", NULL, "{\"user\":\"alice\"}", &s->r) ||
        s->r.status != 200)
        return DE_ERR_INTERNAL;
    at_str(s->r.body, "access_token", s->token, sizeof s->token);
    g_mode = MODE_GOOD;
    if (req(s, "POST", "items", "{\"type\":\"cards.level\",\"title\":\"L\"}") != 201)
        return DE_ERR_INTERNAL;
    s->item = at_int(s->r.body, "id");
    return DE_OK;
}

/* Posts a version (base64 `b64`) to the stack's item under `mode`; returns the status. */
static int post_version(stack *s, hw_mode mode, const char *b64) {
    char path[96], body[128];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)s->item);
    snprintf(body, sizeof body, "{\"data\":\"%s\"}", b64);
    g_mode = mode;
    const int st = req(s, "POST", path, body);
    g_mode = MODE_GOOD;
    return st;
}

#if !defined(_WIN32)
#define NEED_WORKER()                                                                              \
    do {                                                                                           \
        if (!de__hook_worker_available()) {                                                        \
            SKIP("no hook worker on this platform");                                               \
            return;                                                                                \
        }                                                                                          \
    } while (0)
#else
#define NEED_WORKER()                                                                              \
    do {                                                                                           \
        SKIP("no hook worker on Windows yet (DENG-922 follow-up)");                                \
        return;                                                                                    \
    } while (0)
#endif

/* A well-behaved hook answers the same in a worker as in-process: ALLOW, and DENY with the same
 * reasons (DBE-R25). */
TEST(backend_hook_worker, well_behaved_hook_same_results) {
    NEED_WORKER();
    char a[2][1024], code[64];
    const de_backend_hook_isolation isos[2] = {DE_BACKEND_HOOK_ISOLATION_PROCESS,
                                               DE_BACKEND_HOOK_ISOLATION_IN_PROCESS};
    for (int i = 0; i < 2; ++i) {
        stack s;
        ASSERT_EQ(stack_open(&s, isos[i], "{\"timeout_ms\":5000}"), DE_OK);
        EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201); /* "aaa" */
        EXPECT_EQ(post_version(&s, MODE_GOOD, "YmFk"), 422); /* "bad" */
        EXPECT_STREQ(code_of(&s, code), "invalid_content");
        const char *details = strstr(s.r.body, "\"details\""); /* not the request id */
        snprintf(a[i], sizeof a[i], "%s", details ? details : "");
        EXPECT_TRUE(strstr(s.r.body, "too_short") != NULL);
        EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFi"), 201);
        stack_close(&s);
    }
    EXPECT_STREQ(a[0], a[1]);
    de_error_clear();
}

/* A hook past its wall time is killed at timeout_ms: 503 hook_timeout, well before it ends. */
TEST(backend_hook_worker, wall_time_kill) {
    NEED_WORKER();
#if !defined(_WIN32)
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":200}"), DE_OK);
    const i64 t0 = now_ms();
    EXPECT_EQ(post_version(&s, MODE_SLEEP, "YWFh"), 503);
    const i64 took = now_ms() - t0;
    EXPECT_STREQ(code_of(&s, code), "hook_timeout");
    EXPECT_TRUE(took >= 200 && took < 3000);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201); /* the server goes on */
    stack_close(&s);
    de_error_clear();
#endif
}

/* A hook past its CPU time is ended by RLIMIT_CPU: 503 hook_timeout ("CPU time limit"), while the
 * wall-time limit is far off. */
TEST(backend_hook_worker, cpu_time_kill) {
    NEED_WORKER();
#if !defined(_WIN32)
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT,
                         "{\"timeout_ms\":20000,\"cpu_ms\":1000}"),
              DE_OK);
    const i64 t0 = now_ms();
    EXPECT_EQ(post_version(&s, MODE_SPIN, "YWFh"), 503);
    const i64 took = now_ms() - t0;
    EXPECT_STREQ(code_of(&s, code), "hook_timeout");
    EXPECT_TRUE(strstr(s.r.body, "CPU") != NULL);
    EXPECT_TRUE(took < 15000);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201);
    stack_close(&s);
    de_error_clear();
#endif
}

/* A hook that grows past memory_bytes (with malloc, not ctx->alloc) is killed: 503
 * hook_memory_limit. */
TEST(backend_hook_worker, memory_kill) {
    NEED_WORKER();
#if !defined(_WIN32)
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT,
                         "{\"timeout_ms\":20000,\"memory_bytes\":1048576}"),
              DE_OK);
    EXPECT_EQ(post_version(&s, MODE_GROW, "YWFh"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_memory_limit");
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201);
    stack_close(&s);
    de_error_clear();
#endif
}

/* A crashing hook ends only its worker: 503 hook_failed, and the next request is served. */
TEST(backend_hook_worker, crash_does_not_stop_server) {
    NEED_WORKER();
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_version(&s, MODE_SEGV, "YWFh"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_failed");
    EXPECT_EQ(post_version(&s, MODE_ABORT, "YWFh"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_failed");
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201);
    /* Nothing was stored for the failed calls: the item has one version. */
    char path[64];
    snprintf(path, sizeof path, "items/%lld", (long long)s.item);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(s.r.body, "latest"), 1);
    stack_close(&s);
    de_error_clear();
}

/* DBE-R25.AC2: in its worker a hook cannot open a file or a socket; in-process it can (the check
 * is real). Loopback only. */
TEST(backend_hook_worker, no_files_no_network) {
    NEED_WORKER();
#if !defined(_WIN32)
    snprintf(g_file, sizeof g_file, "hook_worker_secret_%d.txt", (int)getpid());
    FILE *f = fopen(g_file, "w");
    ASSERT_TRUE(f != NULL);
    fputs("secret", f);
    fclose(f);
    const int ls = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(ls >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0; /* an ephemeral port */
    ASSERT_EQ(bind(ls, (const struct sockaddr *)&a, sizeof a), 0);
    ASSERT_EQ(listen(ls, 8), 0);
    socklen_t al = sizeof a;
    ASSERT_EQ(getsockname(ls, (struct sockaddr *)&a, &al), 0);
    g_port = ntohs(a.sin_port);

    char code[64];
    stack s;
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_version(&s, MODE_ESCAPE, "YWFh"), 201);
    stack_close(&s);

    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_version(&s, MODE_ESCAPE, "YWFh"), 422);
    EXPECT_STREQ(code_of(&s, code), "invalid_content");
    EXPECT_TRUE(strstr(s.r.body, "escaped:file") != NULL);
    EXPECT_TRUE(strstr(s.r.body, "escaped:network") != NULL);
    stack_close(&s);
    (void)close(ls);
    remove(g_file);
    de_error_clear();
#endif
}

/* A hook's side effects stay in its worker; IN_PROCESS keeps the old behaviour. */
TEST(backend_hook_worker, side_effects_stay_in_worker) {
    NEED_WORKER();
    stack s;
    g_calls = 0;
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_PROCESS, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_version(&s, MODE_COUNT, "YWFh"), 201);
    EXPECT_EQ(g_calls, 0u);
    stack_close(&s);
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_version(&s, MODE_COUNT, "YWFh"), 201);
    EXPECT_EQ(g_calls, 1u);
    stack_close(&s);
    de_error_clear();
}

/* "cpu_ms" is checked like timeout_ms. */
TEST(backend_hook_worker, cpu_ms_config_checked) {
    stack s;
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS, "{\"cpu_ms\":60000}"), DE_OK);
    EXPECT_NE(de_backend_tenancy_apply(
                  s.tc,
                  DE_STR("{\"id\":\"cards\",\"version\":2,\"environment\":\"dev\","
                         "\"auth\":{\"providers\":[\"dev\"]},\"hooks\":{\"cpu_ms\":0}}"),
                  false, NULL),
              DE_OK);
    de_error_clear();
    stack_close(&s);
}
