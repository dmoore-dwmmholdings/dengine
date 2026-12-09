/* Content hooks in sandboxed worker processes (DENG-1043, DENG-1157, Disegno DBE-R25.AC1,
 * DBE-R25.AC2).
 *
 * One validator hook whose behaviour the test picks before each request: it behaves, spins,
 * sleeps, grows, crashes, or tries to reach a file and a loopback socket. post_version() picks the
 * mode through the data ("slp", "spn", ...), which every worker sees; a POSIX worker is forked at
 * the call, so it sees g_mode too, but a Windows worker is a new process and sees only the data.
 * Each test runs the same requests against a stack with the default isolation (a worker per call)
 * and, where it compares, one with IN_PROCESS. Networking is loopback only.
 * The tenant isolation tests (DENG-1030, DBE-R12.AC1) add a second tenant and check that a hook
 * that hangs, crashes or grows in one tenant does not delay or fail the other.
 * Windows (DENG-1157): the worker is this test executable started again (the constructor below).
 * The file and network probe and the lane-only tests stay POSIX-only (DENG-922 follow-ups). */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* nanosleep */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_platform.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
/* DENG-1157: a Windows hook worker is this test executable started again. The hook runs the
 * worker before de_test's main() (it never returns there). In this process it leaves the
 * out-of-process path off, so the other backend tests keep their hooks in-process; stack_open()
 * turns it on for the tests below. */
DE__CONSTRUCTOR(de__test_hook_worker_hook) {
    int code = 0;
    if (de_backend_hook_worker_main(&code))
        exit(code);
    de__hook_worker_set_available(false);
}
#endif

typedef enum hw_mode {
    MODE_GOOD = 0, /* ALLOW, or DENY with two reasons for the data "bad" */
    MODE_SLEEP,    /* waits (little CPU) for 10 s */
    MODE_SPIN,     /* burns CPU for up to 30 s */
    MODE_GROW,     /* touches memory, 1 MiB at a time, up to 512 MiB */
    MODE_SEGV,     /* writes through a NULL pointer */
    MODE_ABORT,    /* abort() */
    MODE_ESCAPE,   /* opens g_file and connects to g_port: DENY with what got through */
    MODE_COUNT     /* bumps g_calls (a side effect on the process) */
} hw_mode;

static volatile hw_mode g_mode;
static u32 g_calls;
static int *volatile g_null; /* MODE_SEGV writes through it */
#if !defined(_WIN32)
static char g_file[128];
static u16 g_port;
#endif

static i64 now_ms(void) { return (i64)(de_time_now_ns() / 1000000u); }

/* The data picks the mode (DENG-1030, DENG-1157): "slp" sleeps, "spn" spins, "grw" grows, "sgv"
 * crashes, "abt" aborts, "cnt" counts. Other data uses g_mode. */
static hw_mode mode_of(const de_backend_content_ctx *x) {
    static const struct {
        char data[4];
        hw_mode mode;
    } by_data[] = {{"slp", MODE_SLEEP}, {"spn", MODE_SPIN},  {"grw", MODE_GROW},
                   {"sgv", MODE_SEGV},  {"abt", MODE_ABORT}, {"cnt", MODE_COUNT}};
    if (x->data.len == 3)
        for (size_t i = 0; i < sizeof by_data / sizeof by_data[0]; ++i)
            if (memcmp(x->data.ptr, by_data[i].data, 3) == 0)
                return by_data[i].mode;
    return g_mode;
}

static de_backend_hook_result h_validate(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)user;
    switch (mode_of(x)) {
    case MODE_GOOD:
        if (x->data.len == 3 && memcmp(x->data.ptr, "bad", 3) == 0) {
            de_backend_hook_reason(r, "too_short");
            de_backend_hook_reason(r, "no \"start\" tile");
            return DE_BACKEND_HOOK_DENY;
        }
        return DE_BACKEND_HOOK_ALLOW;
    case MODE_COUNT: ++g_calls; return DE_BACKEND_HOOK_ALLOW;
    case MODE_SLEEP: de_sleep_ns(10000000000ull); return DE_BACKEND_HOOK_ALLOW;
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
    case MODE_SEGV: *g_null = 1; return DE_BACKEND_HOOK_ALLOW;
    case MODE_ABORT: abort();
#if !defined(_WIN32)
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
    char token_b[1024]; /* tenant "arcade" (stack_add_arcade) */
    i64 item_b;
} stack;

static void stack_close(stack *s) {
    de__hook_worker_set_available(false); /* Windows: back to in-process for other tests */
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
    de__hook_worker_set_available(true); /* Windows: this file's hooks run in workers */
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

/* The base64 data that picks `mode` in every worker, or NULL for modes only g_mode picks. */
static const char *mode_data(hw_mode mode) {
    switch (mode) {
    case MODE_SLEEP: return "c2xw"; /* "slp" */
    case MODE_SPIN: return "c3Bu";  /* "spn" */
    case MODE_GROW: return "Z3J3";  /* "grw" */
    case MODE_SEGV: return "c2d2";  /* "sgv" */
    case MODE_ABORT: return "YWJ0"; /* "abt" */
    case MODE_COUNT: return "Y250"; /* "cnt" */
    default: return NULL;
    }
}

/* Posts a version to the stack's item under `mode`, with the data that picks the mode, or base64
 * `b64` for the other modes; returns the status. */
static int post_version(stack *s, hw_mode mode, const char *b64) {
    char path[96], body[128];
    if (mode_data(mode))
        b64 = mode_data(mode);
    snprintf(path, sizeof path, "items/%lld/versions", (long long)s->item);
    snprintf(body, sizeof body, "{\"data\":\"%s\"}", b64);
    g_mode = mode;
    const int st = req(s, "POST", path, body);
    g_mode = MODE_GOOD;
    return st;
}

/* Whether this platform has a hook worker: POSIX without seccomp has none. Windows always has
 * one here (the constructor above ran de_backend_hook_worker_main()). A run-time check on every
 * platform: an unconditional return would leave the rest of a test unreachable (MSVC C4702). */
static bool have_worker(void) {
#if defined(_WIN32)
    return true;
#else
    return de__hook_worker_available();
#endif
}

#define NEED_WORKER()                                                                              \
    do {                                                                                           \
        if (!have_worker()) {                                                                      \
            SKIP("no hook worker on this platform");                                               \
            return;                                                                                \
        }                                                                                          \
    } while (0)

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
}

/* A hook past its CPU time is ended by RLIMIT_CPU: 503 hook_timeout ("CPU time limit"), while the
 * wall-time limit is far off. */
TEST(backend_hook_worker, cpu_time_kill) {
    NEED_WORKER();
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
}

/* A hook that grows past memory_bytes (with malloc, not ctx->alloc) is killed: 503
 * hook_memory_limit. */
TEST(backend_hook_worker, memory_kill) {
    NEED_WORKER();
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

/* ---------- Per-tenant isolation (DENG-1030, Disegno DBE-R12.AC1) ----------
 * A second tenant, "arcade", on the same server: a hook that hangs, crashes or grows in tenant
 * "cards" must not delay or fail arcade's requests. */

static int treq(stack *s, const char *tenant, const char *token, const char *method,
                const char *path, const char *json) {
    char full[512];
    snprintf(full, sizeof full, "/v1/%s/%s", tenant, path);
    if (!at_request(s->srv, method, full, token, json, &s->r))
        return 0;
    return s->r.status;
}

/* Adds tenant "arcade" with the `hooks` config, alice signed in and one item. */
static de_result stack_add_arcade(stack *s, const char *hooks) {
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"arcade\",\"version\":1,\"environment\":\"dev\","
             "\"auth\":{\"providers\":[\"dev\"]},\"hooks\":%s}",
             hooks);
    if (de_backend_tenancy_apply(s->tc, de_str_from_cstr(cfg), false, NULL) != DE_OK)
        return DE_ERR_INTERNAL;
    if (treq(s, "arcade", NULL, "POST", "auth/dev", "{\"user\":\"alice\"}") != 200)
        return DE_ERR_INTERNAL;
    at_str(s->r.body, "access_token", s->token_b, sizeof s->token_b);
    if (treq(s, "arcade", s->token_b, "POST", "items",
             "{\"type\":\"cards.level\",\"title\":\"A\"}") != 201)
        return DE_ERR_INTERNAL;
    s->item_b = at_int(s->r.body, "id");
    return DE_OK;
}

static int post_b(stack *s, const char *b64) {
    char path[96], body[128];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)s->item_b);
    snprintf(body, sizeof body, "{\"data\":\"%s\"}", b64);
    return treq(s, "arcade", s->token_b, "POST", path, body);
}

/* Sends a version post to cards' item on `c` without reading the answer, then polls the server
 * a little, so the request is parked on its hook call. */
static bool send_cards_version(stack *s, bt_conn *c, const char *b64) {
    char body[128], head[2048];
    const int bl = snprintf(body, sizeof body, "{\"data\":\"%s\"}", b64);
    const int hl = snprintf(head, sizeof head,
                            "POST /v1/cards/items/%lld/versions HTTP/1.1\r\nHost: x\r\n"
                            "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                            "Content-Length: %d\r\n\r\n%s",
                            (long long)s->item, s->token, bl, body);
    if (hl <= 0 || (size_t)hl >= sizeof head || !bt_open(s->srv, c) ||
        !bt_send(s->srv, c, head, (size_t)hl))
        return false;
    for (int i = 0; i < 25; ++i)
        de_backend_server_poll(s->srv, 2);
    return true;
}

/* A hook that hangs in tenant cards does not delay tenant arcade's hook calls, nor cards'
 * requests without hooks; the hung call still ends at its own timeout. */
TEST(backend_hook_worker, hang_in_one_tenant_does_not_delay_another) {
    NEED_WORKER();
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":1500}"), DE_OK);
    ASSERT_EQ(stack_add_arcade(&s, "{\"timeout_ms\":5000}"), DE_OK);
    bt_conn *hung = calloc(1, sizeof *hung);
    bt_resp *r = calloc(1, sizeof *r);
    ASSERT_TRUE(hung != NULL && r != NULL);
    const i64 t0 = now_ms();
    ASSERT_TRUE(send_cards_version(&s, hung, "c2xw")); /* "slp": sleeps 10 s */
    EXPECT_EQ(post_b(&s, "YWFh"), 201);
    EXPECT_EQ(post_b(&s, "YmFk"), 422); /* arcade's hook still answers, reasons and all */
    EXPECT_TRUE(strstr(s.r.body, "too_short") != NULL);
    char path[64];
    snprintf(path, sizeof path, "items/%lld", (long long)s.item);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200); /* cards without a hook */
    EXPECT_TRUE(now_ms() - t0 < 1000);          /* all while the cards call hangs */
    EXPECT_TRUE(bt_read(s.srv, hung, r, 5000));
    EXPECT_EQ(r->status, 503);
    EXPECT_STREQ(at_str(r->body, "code", code, sizeof code), "hook_timeout");
    EXPECT_TRUE(now_ms() - t0 >= 1500);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201);
    bt_close(hung);
    free(r);
    free(hung);
    stack_close(&s);
    de_error_clear();
}

/* A hook that crashes or grows past its memory in tenant cards fails only cards' requests:
 * arcade's same hook answers as usual, before and after. */
TEST(backend_hook_worker, crash_and_memory_in_one_tenant_leave_another_alone) {
    NEED_WORKER();
    stack s;
    char code[64];
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT,
                         "{\"timeout_ms\":20000,\"memory_bytes\":1048576}"),
              DE_OK);
    ASSERT_EQ(stack_add_arcade(&s, "{\"timeout_ms\":5000}"), DE_OK);
    EXPECT_EQ(post_b(&s, "YWFh"), 201);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "c2d2"), 503); /* "sgv" */
    EXPECT_STREQ(code_of(&s, code), "hook_failed");
    EXPECT_EQ(post_b(&s, "YmFk"), 422); /* "bad": arcade's hook still answers DENY */
    EXPECT_TRUE(strstr(s.r.body, "too_short") != NULL);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "Z3J3"), 503); /* "grw" */
    EXPECT_STREQ(code_of(&s, code), "hook_memory_limit");
    EXPECT_EQ(post_b(&s, "YWFi"), 201);
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201); /* cards goes on too */
    stack_close(&s);
    de_error_clear();
}

/* DENG-1154: a client that closes while its request waits for a hook call cancels the call. The
 * hung worker is killed and cards' lane is free again, so cards' next hook call runs at once
 * instead of waiting behind the 10 s sleep. */
TEST(backend_hook_worker, client_close_cancels_hook_call) {
    NEED_WORKER();
    stack s;
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":20000}"), DE_OK);
    bt_conn *hung = calloc(1, sizeof *hung);
    ASSERT_TRUE(hung != NULL);
    ASSERT_TRUE(send_cards_version(&s, hung, "c2xw")); /* "slp": sleeps 10 s */
    bt_close(hung);
    for (int i = 0; i < 50; ++i)
        de_backend_server_poll(s.srv, 2);
    const i64 t0 = now_ms();
    EXPECT_EQ(post_version(&s, MODE_GOOD, "YWFh"), 201);
    EXPECT_TRUE(now_ms() - t0 < 3000);
    /* Nothing was stored for the cancelled call: the item has one version. */
    char path[64];
    snprintf(path, sizeof path, "items/%lld", (long long)s.item);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(s.r.body, "latest"), 1);
    free(hung);
    stack_close(&s);
    de_error_clear();
}

#if !defined(_WIN32)
static void lane_sleep_body(void *user, de__hook_outcome *out) {
    (void)user;
    const struct timespec ts = {10, 0};
    (void)nanosleep(&ts, NULL);
    out->result = DE_BACKEND_HOOK_ALLOW;
}

static void lane_good_body(void *user, de__hook_outcome *out) {
    (void)user;
    out->result = DE_BACKEND_HOOK_ALLOW;
}

static void lane_count_free(void *user, void *free_user) {
    (void)user;
    ++*(u32 *)free_user;
}

static bool lane_wait(de__hook_task *t, de__hook_outcome *out, i64 max_ms) {
    const i64 end = now_ms() + max_ms;
    while (now_ms() < end) {
        if (de__hook_task_poll(t, out))
            return true;
        const struct timespec ts = {0, 2000000};
        (void)nanosleep(&ts, NULL);
    }
    return false;
}
#endif

/* DENG-1158: a call that waits in the queue past the queue wait answers BUSY. The wait is lowered
 * to 150 ms through the test hook, so the 10 s default is not slept through. One call runs on the
 * tenant's lane for 10 s; the queued one is not started, gives up, and is dropped from the queue. */
TEST(backend_hook_worker, lane_queue_wait_expires_busy) {
    NEED_WORKER();
#if !defined(_WIN32)
    de__hook_lanes *l = NULL;
    ASSERT_EQ(de__hook_lanes_create(de_heap_allocator(), 0, &l), DE_OK);
    de__hook_lanes_set_queue_wait_ms(l, 150);
    u32 freed = 0;
    const de__hook_job slow = {"cards", 20000, 20000, 64u << 20, lane_sleep_body, NULL, NULL, NULL,
                               NULL};
    de__hook_task *running = de__hook_lanes_submit(l, &slow, lane_count_free, &freed);
    de__hook_task *waiting = de__hook_lanes_submit(l, &slow, lane_count_free, &freed);
    ASSERT_TRUE(running != NULL && waiting != NULL);
    de__hook_outcome o;
    memset(&o, 0, sizeof o);
    EXPECT_FALSE(de__hook_task_poll(waiting, &o)); /* inside the wait: still queued */
    const struct timespec ts = {0, 300 * 1000000L};
    (void)nanosleep(&ts, NULL);
    EXPECT_TRUE(de__hook_task_poll(waiting, &o)); /* past it: answered at once */
    EXPECT_EQ((int)o.fault, (int)DE__HOOK_FAULT_BUSY);
    EXPECT_EQ(o.result, DE_BACKEND_HOOK_ERROR);
    EXPECT_TRUE(de__hook_task_poll(waiting, &o)); /* the answer is stable */
    EXPECT_EQ((int)o.fault, (int)DE__HOOK_FAULT_BUSY);
    EXPECT_FALSE(de__hook_task_poll(running, &o)); /* the running call is not affected */
    de__hook_task_release(waiting);
    /* Another tenant's lane is unaffected by the first one's wait. */
    const de__hook_job good = {"arcade", 5000, 5000, 64u << 20, lane_good_body, NULL, NULL, NULL,
                               NULL};
    de__hook_task *other = de__hook_lanes_submit(l, &good, lane_count_free, &freed);
    ASSERT_TRUE(other != NULL);
    EXPECT_TRUE(lane_wait(other, &o, 3000));
    EXPECT_EQ((int)o.fault, (int)DE__HOOK_FAULT_NONE);
    de__hook_task_release(other);
    de__hook_task_release(running);
    de__hook_lanes_destroy(l);
    EXPECT_EQ(freed, 3u);
#endif
}

/* The lanes themselves: a tenant that fills its own lane gets BUSY, the other tenant's call runs
 * at once, a released running call is killed, and every task's inputs are freed once. */
TEST(backend_hook_worker, lanes_full_queue_is_busy_per_tenant) {
    NEED_WORKER();
#if !defined(_WIN32)
    de__hook_lanes *l = NULL;
    ASSERT_EQ(de__hook_lanes_create(de_heap_allocator(), 0, &l), DE_OK);
    u32 freed = 0;
    enum { N = 1 + DE__HOOK_LANE_QUEUE_MAX }; /* one running, the rest queued */
    de__hook_task *tasks[N + 1];
    const de__hook_job slow = {"cards", 20000, 20000, 64u << 20, lane_sleep_body, NULL, NULL, NULL,
                               NULL};
    for (int i = 0; i < N + 1; ++i) {
        tasks[i] = de__hook_lanes_submit(l, &slow, lane_count_free, &freed);
        ASSERT_TRUE(tasks[i] != NULL);
    }
    de__hook_outcome o;
    EXPECT_TRUE(de__hook_task_poll(tasks[N], &o)); /* past the queue: done at once */
    EXPECT_EQ((int)o.fault, (int)DE__HOOK_FAULT_BUSY);
    EXPECT_EQ(o.result, DE_BACKEND_HOOK_ERROR);
    EXPECT_FALSE(de__hook_task_poll(tasks[0], &o));
    const de__hook_job good = {"arcade", 5000, 5000, 64u << 20, lane_good_body, NULL, NULL, NULL,
                               NULL};
    de__hook_task *b = de__hook_lanes_submit(l, &good, lane_count_free, &freed);
    ASSERT_TRUE(b != NULL);
    const i64 t0 = now_ms();
    EXPECT_TRUE(lane_wait(b, &o, 3000));
    EXPECT_TRUE(now_ms() - t0 < 2000);
    EXPECT_EQ((int)o.fault, (int)DE__HOOK_FAULT_NONE);
    EXPECT_EQ(o.result, DE_BACKEND_HOOK_ALLOW);
    EXPECT_EQ(de__hook_lanes_live(l), 2u);
    de__hook_task_release(b);
    /* Release the queued calls, then the running one: its worker is killed, the lane goes on. */
    for (int i = N; i >= 1; --i)
        de__hook_task_release(tasks[i]);
    de__hook_task_release(tasks[0]);
    de__hook_task *next = de__hook_lanes_submit(l, &good, lane_count_free, &freed);
    ASSERT_TRUE(next != NULL);
    const de__hook_job cards_good = {"cards", 5000, 5000, 64u << 20, lane_good_body, NULL, NULL,
                                     NULL, NULL};
    de__hook_task *c2 = de__hook_lanes_submit(l, &cards_good, lane_count_free, &freed);
    ASSERT_TRUE(c2 != NULL);
    const i64 t1 = now_ms();
    EXPECT_TRUE(lane_wait(c2, &o, 3000));
    EXPECT_TRUE(now_ms() - t1 < 2000); /* not the 10 s of the released call */
    EXPECT_EQ(o.result, DE_BACKEND_HOOK_ALLOW);
    de__hook_task_release(c2);
    de__hook_task_release(next);
    de__hook_lanes_destroy(l);
    EXPECT_EQ(freed, (u32)N + 4u);
    de_error_clear();
#endif
}

/* Destroying the content service with a hook call running kills its worker at once. */
TEST(backend_hook_worker, destroy_with_a_running_hook_is_fast) {
    NEED_WORKER();
#if !defined(_WIN32)
    stack s;
    ASSERT_EQ(stack_open(&s, DE_BACKEND_HOOK_ISOLATION_DEFAULT, "{\"timeout_ms\":20000}"), DE_OK);
    bt_conn *hung = calloc(1, sizeof *hung);
    ASSERT_TRUE(hung != NULL);
    ASSERT_TRUE(send_cards_version(&s, hung, "c2xw"));
    const i64 t0 = now_ms();
    stack_close(&s);
    EXPECT_TRUE(now_ms() - t0 < 2000);
    bt_close(hung);
    free(hung);
    de_error_clear();
#endif
}
