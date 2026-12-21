/* The HTTPS client on the platform's real backend (NSURLSession, WinHTTP) against a local test
 * server (http_test_server.py) on 127.0.0.1. No internet access is needed (DENG-943).
 *
 * PFL-R89.AC1: the client refuses invalid certificates. The server's HTTPS port presents a
 * self-signed certificate that is in no trust store; the request must fail with DE_HTTP_ERR_TLS,
 * and the server must serve no request over it. The happy path runs over plain http to loopback.
 *
 * Built only when Python 3 is found. Skips on platforms with no HTTPS backend (Linux for now). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* popen, pclose */
#endif
#include "de_test.h"

#include <dengine/de_http.h>
#include <dengine/de_platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define de__popen _popen
#define de__pclose _pclose
#else
#define de__popen popen
#define de__pclose pclose
#endif

#ifndef DE_HTTP_TEST_PYTHON
#error "DE_HTTP_TEST_PYTHON must name the Python 3 interpreter"
#endif
#ifndef DE_HTTP_TEST_SERVER
#error "DE_HTTP_TEST_SERVER must name http_test_server.py"
#endif

typedef struct got {
    u32 calls;
    de_http_error error;
    u16 status;
    u32 attempts;
    u32 body_len;
    char body[256];
    char method[16];
    char echo[64];
    char ua[64];
} got;

static void copy_header(const de_http_response *res, const char *name, char *dst, size_t cap) {
    const char *v = de_http_response_header(res, name);
    if (v) {
        strncpy(dst, v, cap - 1);
        dst[cap - 1] = '\0';
    }
}

static void on_done(void *user, const de_http_response *res) {
    got *g = user;
    g->calls++;
    g->error = res->error;
    g->status = res->status;
    g->attempts = res->attempts;
    g->body_len = res->body_len;
    size_t n = res->body_len < sizeof g->body - 1 ? res->body_len : sizeof g->body - 1;
    if (res->body)
        memcpy(g->body, res->body, n);
    g->body[n] = '\0';
    copy_header(res, "x-method", g->method, sizeof g->method);
    copy_header(res, "X-Test-Echo", g->echo, sizeof g->echo);
    copy_header(res, "X-UA", g->ua, sizeof g->ua);
}

typedef struct srv_fx {
    FILE *proc;
    int http_port;
    int https_port;
    de_http_client *c;
    char url[256];
} srv_fx;

static void srv_fx_setup(srv_fx *f) {
    char cmd[2048];
#if defined(_WIN32)
    snprintf(cmd, sizeof cmd, "\"\"%s\" \"%s\" 2>NUL\"", DE_HTTP_TEST_PYTHON, DE_HTTP_TEST_SERVER);
#else
    snprintf(cmd, sizeof cmd, "exec \"%s\" \"%s\" 2>/dev/null", DE_HTTP_TEST_PYTHON,
             DE_HTTP_TEST_SERVER);
#endif
    f->proc = de__popen(cmd, "r");
    ASSERT_TRUE(f->proc != NULL);
    char line[128] = {0};
    ASSERT_TRUE(fgets(line, sizeof line, f->proc) != NULL);
    ASSERT_EQ(sscanf(line, "PORTS %d %d", &f->http_port, &f->https_port), 2);

    de_http_client_desc d = {.worker_count = 4,
                             .timeout_ms = 10000,
                             .connect_timeout_ms = 5000,
                             .retry_base_ms = 10,
                             .retry_max_ms = 100,
                             .max_response_bytes = 1u << 20,
                             .allow_loopback_http = true,
                             .user_agent = "DEngineTest/1"};
    de_result r = de_http_client_create(&d, &f->c);
    if (r == DE_ERR_UNSUPPORTED)
        SKIP("no HTTPS backend on this platform");
    ASSERT_EQ(r, DE_OK);
}

static bool run(de_http_client *c, const de_http_request *r, got *g) {
    memset(g, 0, sizeof *g);
    if (de_http_send(c, r, on_done, g, NULL) != DE_OK)
        return false;
    u64 end = de_time_now_ns() + 30000000000ull;
    while (g->calls == 0 && de_time_now_ns() < end) {
        de_http_poll(c);
        if (g->calls == 0)
            de_sleep_ns(2000000ull);
    }
    return g->calls == 1;
}

static const char *url(srv_fx *f, bool https, const char *host, const char *path) {
    snprintf(f->url, sizeof f->url, "%s://%s:%d%s", https ? "https" : "http", host,
             https ? f->https_port : f->http_port, path);
    return f->url;
}

static void srv_fx_teardown(srv_fx *f) {
    if (f->c && f->proc) {
        got g;
        de_http_request r = {.url = url(f, false, "127.0.0.1", "/quit"), .max_attempts = 1};
        (void)run(f->c, &r, &g);
    }
    de_http_client_destroy(f->c);
    if (f->proc)
        de__pclose(f->proc);
}

TEST_F(http_loopback, get_happy_path, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/echo")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
    EXPECT_EQ(g.attempts, 1u);
    EXPECT_STREQ(g.method, "GET");
    EXPECT_STREQ(g.ua, "DEngineTest/1");
}

TEST_F(http_loopback, post_sends_body_and_headers, srv_fx) {
    de_http_header h[2] = {{"X-Test", "hello world"}, {"Content-Type", "application/json"}};
    const char *body = "{\"ping\":1}";
    de_http_request r = {.method = DE_HTTP_POST,
                         .url = url(f, false, "localhost", "/echo"),
                         .headers = h,
                         .header_count = 2,
                         .body = body,
                         .body_len = (u32)strlen(body)};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
    EXPECT_STREQ(g.method, "POST");
    EXPECT_STREQ(g.echo, "hello world");
    EXPECT_STREQ(g.body, body);
}

TEST_F(http_loopback, error_status_is_a_response, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/status/404")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 404);
    EXPECT_EQ(g.attempts, 1u);
    EXPECT_STREQ(g.body, "status 404");
}

TEST_F(http_loopback, get_retries_503_then_succeeds, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/flaky?key=get&fail=2")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
    EXPECT_EQ(g.attempts, 3u);
    EXPECT_STREQ(g.body, "ok");
    de_http_request h = {.url = url(f, false, "127.0.0.1", "/hits?key=get")};
    ASSERT_TRUE(run(f->c, &h, &g));
    EXPECT_STREQ(g.body, "3");
}

TEST_F(http_loopback, post_is_not_retried, srv_fx) {
    de_http_request r = {.method = DE_HTTP_POST,
                         .url = url(f, false, "127.0.0.1", "/flaky?key=post&fail=1")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.status, 503);
    EXPECT_EQ(g.attempts, 1u);
}

/* PFL-R89.AC1 */
TEST_F(http_loopback, self_signed_certificate_is_refused, srv_fx) {
    const char *hosts[] = {"127.0.0.1", "localhost"}; /* the certificate names both */
    for (int i = 0; i < 2; i++) {
        de_http_request r = {.url = url(f, true, hosts[i], "/echo")};
        got g;
        ASSERT_TRUE(run(f->c, &r, &g));
        EXPECT_EQ(g.error, DE_HTTP_ERR_TLS);
        EXPECT_EQ(g.status, 0);
        EXPECT_EQ(g.attempts, 1u); /* never retried */
        EXPECT_EQ(g.body_len, 0u);
    }
    /* The handshake was attempted and no request was served over it. */
    de_http_request s = {.url = url(f, false, "127.0.0.1", "/stats")};
    got g;
    ASSERT_TRUE(run(f->c, &s, &g));
    int attempts = -1, failures = -1, requests = -1;
    ASSERT_EQ(sscanf(g.body, "tls_attempts=%d tls_failures=%d tls_requests=%d", &attempts,
                     &failures, &requests),
              3);
    EXPECT_GE(attempts, 2);
    EXPECT_EQ(requests, 0);
}

TEST_F(http_loopback, attempt_timeout, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/slow?ms=5000"),
                         .timeout_ms = 400,
                         .max_attempts = 1};
    got g;
    u64 t0 = de_time_now_ns();
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_ERR_TIMEOUT);
    EXPECT_LT(de_time_now_ns() - t0, 4000000000ull);
}

TEST_F(http_loopback, cancel_in_flight, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/slow?ms=5000")};
    got g = {0};
    u64 id = 0;
    ASSERT_EQ(de_http_send(f->c, &r, on_done, &g, &id), DE_OK);
    de_sleep_ns(200000000ull);
    u64 t0 = de_time_now_ns();
    de_http_cancel(f->c, id);
    while (g.calls == 0 && de_time_now_ns() - t0 < 10000000000ull) {
        de_http_poll(f->c);
        de_sleep_ns(2000000ull);
    }
    EXPECT_EQ(g.calls, 1u);
    EXPECT_EQ(g.error, DE_HTTP_ERR_CANCELLED);
    EXPECT_LT(de_time_now_ns() - t0, 3000000000ull);
}

TEST_F(http_loopback, too_large_response, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/big?n=2000000")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_ERR_TOO_LARGE);
    EXPECT_EQ(g.attempts, 1u);
}

TEST_F(http_loopback, large_body_within_limit, srv_fx) {
    de_http_request r = {.url = url(f, false, "127.0.0.1", "/big?n=500000")};
    got g;
    ASSERT_TRUE(run(f->c, &r, &g));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.body_len, 500000u);
}

TEST_F(http_loopback, plain_http_to_other_hosts_is_refused, srv_fx) {
    de_http_request r = {.url = "http://example.com/"};
    got g = {0};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT);
}
