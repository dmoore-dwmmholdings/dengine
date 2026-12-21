/* Tests for the HTTPS client core (DENG-943, PFL-R89): request checks, retries and backoff,
 * Retry-After, cancellation, size limits and destroy. A fake backend stands in for the OS stack,
 * so these use no network. The real backends are tested against a local server in
 * test_http_loopback.c. */
#include "de_test.h"

#include <dengine/de_http.h>
#include <dengine/de_platform.h>

#include "platform/http_internal.h"

#include <string.h>

/* ---- fake backend ---- */

#define FAKE_STEPS 8

typedef struct fake_step {
    de_http_error error;
    u16 status;
    const char *retry_after; /* NULL = none */
    const char *body;        /* NULL = empty */
    u32 body_repeat;         /* append `body` this many times (0 = once) */
    bool block;              /* wait until released or aborted */
} fake_step;

typedef struct fake {
    de_mutex mu;
    de_cond cv;
    fake_step steps[FAKE_STEPS];
    u32 step_count;
    u32 performed;
    u32 aborts;
    u32 destroyed;
    bool release;
    bool blocked; /* a perform is waiting */
    bool aborted;
    char seen_ua[64];
    char seen_method[8];
    u32 seen_body_len;
} fake;

static void fake_init(fake *f) {
    memset(f, 0, sizeof *f);
    de_mutex_init(&f->mu);
    de_cond_init(&f->cv);
}

static void fake_fini(fake *f) {
    de_cond_destroy(&f->cv);
    de_mutex_destroy(&f->mu);
}

static bool ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y)
            return false;
    }
    return *a == *b;
}

static de_http_error fake_perform(void *user, de__http_job *job) {
    fake *f = user;
    const de__http_job_req *rq = de__http_job_request(job);
    de_mutex_lock(&f->mu);
    u32 i = f->performed < f->step_count ? f->performed : f->step_count - 1;
    fake_step s = f->steps[i];
    f->performed++;
    for (u32 h = 0; h < rq->header_count; h++)
        if (ieq(rq->headers[h].name, "User-Agent"))
            strncpy(f->seen_ua, rq->headers[h].value, sizeof f->seen_ua - 1);
    strncpy(f->seen_method, rq->method_name, sizeof f->seen_method - 1);
    f->seen_body_len = rq->body_len;
    de_mutex_unlock(&f->mu);

    if (s.block) {
        if (!de__http_job_attach(job, f))
            return DE_HTTP_ERR_CANCELLED;
        de_mutex_lock(&f->mu);
        f->blocked = true;
        de_cond_broadcast(&f->cv);
        while (!f->release && !f->aborted)
            de_cond_wait(&f->cv, &f->mu);
        bool aborted = f->aborted; /* sticky: destroy may abort several jobs at once */
        f->blocked = false;
        de_mutex_unlock(&f->mu);
        (void)de__http_job_detach(job);
        if (aborted)
            return DE_HTTP_ERR_CANCELLED;
    }
    if (s.error != DE_HTTP_OK)
        return s.error;
    de__http_job_set_status(job, s.status);
    if (!de__http_job_header_add(job, "Content-Type", 12, "text/plain", 10))
        return DE_HTTP_ERR_OUT_OF_MEMORY;
    if (s.retry_after &&
        !de__http_job_header_add(job, "Retry-After", 11, s.retry_after, strlen(s.retry_after)))
        return DE_HTTP_ERR_OUT_OF_MEMORY;
    if (s.body) {
        u32 n = s.body_repeat ? s.body_repeat : 1;
        for (u32 k = 0; k < n; k++) {
            bool big = false;
            if (!de__http_job_body_append(job, s.body, strlen(s.body), &big))
                return big ? DE_HTTP_ERR_TOO_LARGE : DE_HTTP_ERR_OUT_OF_MEMORY;
        }
    }
    return DE_HTTP_OK;
}

static void fake_abort(void *user, de__http_job *job, void *native) {
    (void)job;
    fake *f = native;
    f->aborts++; /* the client lock is held: no other abort runs at the same time */
    de_mutex_lock(&f->mu);
    f->aborted = true;
    de_cond_broadcast(&f->cv);
    de_mutex_unlock(&f->mu);
    (void)user;
}

static void fake_destroy(void *user) {
    fake *f = user;
    f->destroyed++;
}

static de__http_backend fake_backend(fake *f) {
    return (de__http_backend){
        .user = f, .perform = fake_perform, .abort = fake_abort, .destroy = fake_destroy};
}

static void fake_wait_blocked(fake *f) {
    de_mutex_lock(&f->mu);
    while (!f->blocked)
        de_cond_wait(&f->cv, &f->mu);
    de_mutex_unlock(&f->mu);
}

static void fake_release(fake *f) {
    de_mutex_lock(&f->mu);
    f->release = true;
    de_cond_broadcast(&f->cv);
    de_mutex_unlock(&f->mu);
}

/* ---- completions ---- */

typedef struct got {
    u32 calls;
    u64 id;
    de_http_error error;
    u16 status;
    u32 attempts;
    u32 body_len;
    char body[64];
    char ctype[32];
    u32 header_count;
} got;

static void on_done(void *user, const de_http_response *res) {
    got *g = user;
    g->calls++;
    g->id = res->id;
    g->error = res->error;
    g->status = res->status;
    g->attempts = res->attempts;
    g->body_len = res->body_len;
    g->header_count = res->header_count;
    size_t n = res->body_len < sizeof g->body - 1 ? res->body_len : sizeof g->body - 1;
    if (res->body)
        memcpy(g->body, res->body, n);
    g->body[n] = '\0';
    const char *ct = de_http_response_header(res, "content-TYPE");
    if (ct)
        strncpy(g->ctype, ct, sizeof g->ctype - 1);
}

/* Polls until `g` has `calls` completions, at most 5 s. */
static bool wait_calls(de_http_client *c, const got *g, u32 calls) {
    u64 end = de_time_now_ns() + 5000000000ull;
    while (g->calls < calls) {
        de_http_poll(c);
        if (g->calls >= calls)
            break;
        if (de_time_now_ns() > end)
            return false;
        de_sleep_ns(1000000ull);
    }
    return true;
}

typedef struct http_fx {
    fake f;
    de_http_client *c;
} http_fx;

static void http_fx_setup(http_fx *x) {
    fake_init(&x->f);
}

static void http_fx_teardown(http_fx *x) {
    fake_release(&x->f);
    de_http_client_destroy(x->c);
    fake_fini(&x->f);
}

static void make_client(http_fx *x, u32 workers, u32 base_ms, u32 max_ms) {
    de_http_client_desc d = {.worker_count = workers,
                             .retry_base_ms = base_ms,
                             .retry_max_ms = max_ms,
                             .max_response_bytes = 1024,
                             .allow_loopback_http = true};
    ASSERT_EQ(de__http_client_create_with(&d, fake_backend(&x->f), &x->c), DE_OK);
}

static de_result send_get(de_http_client *c, const char *url, got *g, u64 *id) {
    de_http_request r = {.url = url};
    return de_http_send(c, &r, on_done, g, id);
}

/* ---- URL and header checks ---- */

TEST(http, url_parse_accepts_https_and_loopback_http) {
    de__http_url u;
    ASSERT_TRUE(de__http_url_parse("https://api.example.com/v1/x?y=1", &u));
    EXPECT_TRUE(u.https);
    EXPECT_EQ(u.host.len, strlen("api.example.com"));
    EXPECT_EQ(u.port, 0);
    EXPECT_FALSE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("HTTPS://Example.COM:8443", &u));
    EXPECT_EQ(u.port, 8443);
    ASSERT_TRUE(de__http_url_parse("http://127.0.0.1:9000/echo", &u));
    EXPECT_FALSE(u.https);
    EXPECT_TRUE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("http://localhost/", &u));
    EXPECT_TRUE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("http://[::1]:80/x", &u));
    EXPECT_TRUE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("http://127.10.0.200", &u));
    EXPECT_TRUE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("http://127.0.0.1.evil.com/", &u));
    EXPECT_FALSE(u.loopback);
    ASSERT_TRUE(de__http_url_parse("http://localhost.evil.com/", &u));
    EXPECT_FALSE(u.loopback);
}

TEST(http, url_parse_refuses_bad_urls) {
    de__http_url u;
    const char *bad[] = {
        "",
        "ftp://example.com/",
        "https://",
        "https:///path",
        "https://user:pw@example.com/",
        "https://@example.com/",
        "https://example.com/a b",
        "https://example.com/#frag",
        "https://example.com:0/",
        "https://example.com:65536/",
        "https://example.com:/",
        "https://example.com:12a/",
        "https://exa_mple.com/",
        "https://example.com\\@evil.com/",
        "https://[::1/",
        "https://[]/",
        "https://example.com/\r\n",
        "example.com",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        EXPECT_FALSE(de__http_url_parse(bad[i], &u));
    EXPECT_FALSE(de__http_url_parse(NULL, &u));
}

TEST(http, header_checks) {
    EXPECT_TRUE(de__http_header_name_valid("X-Api-Key"));
    EXPECT_TRUE(de__http_header_value_valid("Bearer abc.def"));
    EXPECT_TRUE(de__http_header_value_valid(""));
    EXPECT_FALSE(de__http_header_name_valid(""));
    EXPECT_FALSE(de__http_header_name_valid("Bad Name"));
    EXPECT_FALSE(de__http_header_name_valid("X:Y"));
    EXPECT_FALSE(de__http_header_value_valid("a\r\nInjected: 1"));
    EXPECT_FALSE(de__http_header_value_valid("a\nb"));
    EXPECT_FALSE(de__http_header_value_valid(NULL));
}

TEST(http, retry_rules) {
    EXPECT_TRUE(de__http_retryable(DE_HTTP_ERR_TIMEOUT, 0));
    EXPECT_TRUE(de__http_retryable(DE_HTTP_ERR_CONNECT, 0));
    EXPECT_TRUE(de__http_retryable(DE_HTTP_ERR_DNS, 0));
    EXPECT_TRUE(de__http_retryable(DE_HTTP_ERR_NETWORK, 0));
    EXPECT_TRUE(de__http_retryable(DE_HTTP_OK, 503));
    EXPECT_TRUE(de__http_retryable(DE_HTTP_OK, 429));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_OK, 200));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_OK, 500));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_OK, 404));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_ERR_TLS, 0));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_ERR_CANCELLED, 0));
    EXPECT_FALSE(de__http_retryable(DE_HTTP_ERR_TOO_LARGE, 0));
    u64 ms = 0;
    EXPECT_TRUE(de__http_parse_retry_after(" 3 ", &ms));
    EXPECT_EQ(ms, 3000u);
    EXPECT_FALSE(de__http_parse_retry_after("Wed, 21 Oct 2015 07:28:00 GMT", &ms));
    EXPECT_FALSE(de__http_parse_retry_after("-1", &ms));
    EXPECT_FALSE(de__http_parse_retry_after("1.5", &ms));
}

TEST(http, names) {
    EXPECT_STREQ(de_http_method_name(DE_HTTP_PATCH), "PATCH");
    EXPECT_TRUE(de_http_method_name(DE_HTTP_METHOD_COUNT_) == NULL);
    EXPECT_STREQ(de_http_error_name(DE_HTTP_ERR_TLS), "DE_HTTP_ERR_TLS");
    EXPECT_STREQ(de_http_error_name(DE_HTTP_ERR_COUNT_), "DE_HTTP_ERR_UNKNOWN");
}

/* ---- client ---- */

TEST_F(http, create_refuses_bad_settings_and_frees_the_backend, http_fx) {
    de_http_client_desc d = {.worker_count = DE_HTTP_MAX_WORKERS + 1};
    EXPECT_EQ(de__http_client_create_with(&d, fake_backend(&f->f), &f->c),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(f->f.destroyed, 1u);
    d = (de_http_client_desc){.max_attempts = DE_HTTP_MAX_ATTEMPTS + 1};
    EXPECT_EQ(de__http_client_create_with(&d, fake_backend(&f->f), &f->c),
              DE_ERR_INVALID_ARGUMENT);
    d = (de_http_client_desc){.user_agent = "bad\r\nua"};
    EXPECT_EQ(de__http_client_create_with(&d, fake_backend(&f->f), &f->c),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(f->f.destroyed, 3u);
    EXPECT_EQ(de_http_client_create(NULL, NULL), DE_ERR_INVALID_ARGUMENT);
}

TEST_F(http, zero_desc_is_valid, http_fx) {
    ASSERT_EQ(de__http_client_create_with(NULL, fake_backend(&f->f), &f->c), DE_OK);
    de_http_client_destroy(f->c);
    f->c = NULL;
    EXPECT_EQ(f->f.destroyed, 1u);
}

TEST_F(http, send_refuses_bad_requests, http_fx) {
    make_client(f, 1, 1, 10);
    got g = {0};
    u64 id = 99;
    EXPECT_EQ(send_get(f->c, "http://example.com/", &g, &id), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(id, 0u);
    EXPECT_EQ(send_get(f->c, "https://user@example.com/", &g, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(send_get(f->c, "ws://example.com/", &g, NULL), DE_ERR_INVALID_ARGUMENT);
    de_http_request r = {.url = "https://example.com/", .body = "x", .body_len = 1};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT); /* GET body */
    r = (de_http_request){.method = DE_HTTP_POST, .url = "https://example.com/", .body_len = 4};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT); /* NULL body */
    de_http_header bad = {"X-Evil", "1\r\nHost: other"};
    r = (de_http_request){.url = "https://example.com/", .headers = &bad, .header_count = 1};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT);
    r = (de_http_request){.url = "https://example.com/", .max_attempts = DE_HTTP_MAX_ATTEMPTS + 1};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT);
    r = (de_http_request){.method = (de_http_method)42, .url = "https://example.com/"};
    EXPECT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_ERR_INVALID_ARGUMENT);
    r = (de_http_request){.url = "https://example.com/"};
    EXPECT_EQ(de_http_send(f->c, &r, NULL, &g, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_http_pending(f->c), 0u);
    EXPECT_EQ(f->f.performed, 0u);
}

TEST_F(http, loopback_http_needs_the_flag, http_fx) {
    de_http_client_desc d = {.worker_count = 1};
    ASSERT_EQ(de__http_client_create_with(&d, fake_backend(&f->f), &f->c), DE_OK);
    got g = {0};
    EXPECT_EQ(send_get(f->c, "http://127.0.0.1:8000/", &g, NULL), DE_ERR_INVALID_ARGUMENT);
}

TEST_F(http, completes_on_poll_with_status_headers_and_body, http_fx) {
    make_client(f, 2, 1, 10);
    f->f.steps[0] = (fake_step){.status = 200, .body = "hello"};
    f->f.step_count = 1;
    got g = {0};
    u64 id = 0;
    ASSERT_EQ(send_get(f->c, "https://example.com/x", &g, &id), DE_OK);
    EXPECT_NE(id, 0u);
    EXPECT_EQ(g.calls, 0u); /* never from send */
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.calls, 1u);
    EXPECT_EQ(g.id, id);
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
    EXPECT_EQ(g.attempts, 1u);
    EXPECT_STREQ(g.body, "hello");
    EXPECT_EQ(g.body_len, 5u);
    EXPECT_STREQ(g.ctype, "text/plain");
    EXPECT_STREQ(f->f.seen_ua, "DEngine");
    EXPECT_STREQ(f->f.seen_method, "GET");
    EXPECT_EQ(de_http_pending(f->c), 0u);
    EXPECT_EQ(de_http_poll(f->c), 0u);
}

TEST_F(http, request_user_agent_overrides_the_default, http_fx) {
    make_client(f, 1, 1, 10);
    f->f.steps[0] = (fake_step){.status = 204};
    f->f.step_count = 1;
    de_http_header h = {"user-agent", "Playfoil/1.0"};
    de_http_request r = {.method = DE_HTTP_POST,
                         .url = "https://example.com/",
                         .headers = &h,
                         .header_count = 1,
                         .body = "{}",
                         .body_len = 2};
    got g = {0};
    ASSERT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_STREQ(f->f.seen_ua, "Playfoil/1.0");
    EXPECT_STREQ(f->f.seen_method, "POST");
    EXPECT_EQ(f->f.seen_body_len, 2u);
    EXPECT_EQ(g.status, 204);
}

TEST_F(http, get_retries_transient_failures, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.error = DE_HTTP_ERR_CONNECT};
    f->f.steps[1] = (fake_step){.status = 503};
    f->f.steps[2] = (fake_step){.status = 200, .body = "ok"};
    f->f.step_count = 3;
    got g = {0};
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
    EXPECT_EQ(g.attempts, 3u);
    EXPECT_STREQ(g.body, "ok");
}

TEST_F(http, attempts_are_bounded, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.status = 503, .body = "busy"};
    f->f.step_count = 1;
    got g = {0};
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.error, DE_HTTP_OK); /* the last response is reported */
    EXPECT_EQ(g.status, 503);
    EXPECT_EQ(g.attempts, 3u); /* the default */
    EXPECT_STREQ(g.body, "busy");
    EXPECT_EQ(f->f.performed, 3u);

    got g2 = {0};
    de_http_request r = {.url = "https://example.com/", .max_attempts = 1};
    ASSERT_EQ(de_http_send(f->c, &r, on_done, &g2, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g2, 1));
    EXPECT_EQ(g2.attempts, 1u);
}

TEST_F(http, post_is_not_retried_unless_idempotent, http_fx) {
    make_client(f, 1, 1, 4);
    /* Steps count every perform: the first POST takes step 0, the idempotent one steps 1 and 2. */
    f->f.steps[0] = (fake_step){.status = 503};
    f->f.steps[1] = (fake_step){.status = 503};
    f->f.steps[2] = (fake_step){.status = 201};
    f->f.step_count = 3;
    de_http_request r = {.method = DE_HTTP_POST, .url = "https://example.com/"};
    got g = {0};
    ASSERT_EQ(de_http_send(f->c, &r, on_done, &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.status, 503);
    EXPECT_EQ(g.attempts, 1u);

    r.idempotent = true;
    got g2 = {0};
    ASSERT_EQ(de_http_send(f->c, &r, on_done, &g2, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g2, 1));
    EXPECT_EQ(g2.status, 201);
    EXPECT_EQ(g2.attempts, 2u);
}

TEST_F(http, tls_failure_is_never_retried, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.error = DE_HTTP_ERR_TLS};
    f->f.step_count = 1;
    got g = {0};
    ASSERT_EQ(send_get(f->c, "https://self-signed.example/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.error, DE_HTTP_ERR_TLS);
    EXPECT_EQ(g.status, 0);
    EXPECT_EQ(g.attempts, 1u);
    EXPECT_EQ(g.header_count, 0u);
    EXPECT_EQ(f->f.performed, 1u);
}

TEST_F(http, long_retry_after_returns_the_response, http_fx) {
    make_client(f, 1, 1, 50);
    f->f.steps[0] = (fake_step){.status = 429, .retry_after = "120"};
    f->f.step_count = 1;
    got g = {0};
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.status, 429);
    EXPECT_EQ(g.attempts, 1u);
}

TEST_F(http, short_retry_after_is_waited, http_fx) {
    make_client(f, 1, 1, 2000);
    f->f.steps[0] = (fake_step){.status = 503, .retry_after = "1"};
    f->f.steps[1] = (fake_step){.status = 200};
    f->f.step_count = 2;
    got g = {0};
    u64 t0 = de_time_now_ns();
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_GE(de_time_now_ns() - t0, 900000000ull);
    EXPECT_EQ(g.status, 200);
    EXPECT_EQ(g.attempts, 2u);
}

TEST_F(http, too_large_body_fails, http_fx) {
    make_client(f, 1, 1, 4); /* max_response_bytes = 1024 */
    f->f.steps[0] = (fake_step){.status = 200, .body = "0123456789abcdef", .body_repeat = 65};
    f->f.step_count = 1;
    got g = {0};
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.error, DE_HTTP_ERR_TOO_LARGE);
    EXPECT_EQ(g.attempts, 1u);
    EXPECT_EQ(g.body_len, 0u);
}

TEST_F(http, cancel_running_request_aborts_it, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.status = 200, .block = true};
    f->f.step_count = 1;
    got g = {0};
    u64 id = 0;
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, &id), DE_OK);
    fake_wait_blocked(&f->f);
    EXPECT_EQ(de_http_pending(f->c), 1u);
    de_http_cancel(f->c, id);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.error, DE_HTTP_ERR_CANCELLED);
    EXPECT_EQ(f->f.aborts, 1u);
    EXPECT_EQ(f->f.performed, 1u); /* not retried */
    de_http_cancel(f->c, id);       /* finished: ignored */
    de_http_cancel(f->c, 12345);    /* unknown: ignored */
    EXPECT_EQ(de_http_poll(f->c), 0u);
}

TEST_F(http, cancel_queued_request_never_runs_it, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.status = 200, .block = true};
    f->f.steps[1] = (fake_step){.status = 200};
    f->f.step_count = 2;
    got a = {0}, b = {0};
    u64 ida = 0, idb = 0;
    ASSERT_EQ(send_get(f->c, "https://example.com/a", &a, &ida), DE_OK);
    fake_wait_blocked(&f->f);
    ASSERT_EQ(send_get(f->c, "https://example.com/b", &b, &idb), DE_OK);
    EXPECT_NE(ida, idb);
    de_http_cancel(f->c, idb);
    ASSERT_TRUE(wait_calls(f->c, &b, 1));
    EXPECT_EQ(b.error, DE_HTTP_ERR_CANCELLED);
    EXPECT_EQ(b.attempts, 0u);
    EXPECT_EQ(a.calls, 0u);
    fake_release(&f->f);
    ASSERT_TRUE(wait_calls(f->c, &a, 1));
    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(f->f.performed, 1u);
}

TEST_F(http, cancel_wakes_a_backoff_wait, http_fx) {
    make_client(f, 1, 60000, 60000);
    f->f.steps[0] = (fake_step){.status = 503};
    f->f.step_count = 1;
    got g = {0};
    u64 id = 0;
    ASSERT_EQ(send_get(f->c, "https://example.com/", &g, &id), DE_OK);
    while (f->f.performed == 0)
        de_sleep_ns(1000000ull);
    de_sleep_ns(20000000ull); /* now in the backoff wait */
    u64 t0 = de_time_now_ns();
    de_http_cancel(f->c, id);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_LT(de_time_now_ns() - t0, 2000000000ull);
    EXPECT_EQ(g.error, DE_HTTP_ERR_CANCELLED);
    EXPECT_EQ(f->f.performed, 1u);
}

TEST_F(http, destroy_cancels_without_callbacks, http_fx) {
    make_client(f, 2, 1, 4);
    f->f.steps[0] = (fake_step){.status = 200, .block = true};
    f->f.step_count = 1;
    got g = {0};
    for (int i = 0; i < 4; i++)
        ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    fake_wait_blocked(&f->f);
    de_http_client_destroy(f->c);
    f->c = NULL;
    EXPECT_EQ(g.calls, 0u);
    EXPECT_GE(f->f.aborts, 1u);
    EXPECT_EQ(f->f.destroyed, 1u);
}

TEST_F(http, many_requests_all_complete_once, http_fx) {
    make_client(f, 4, 1, 4);
    f->f.steps[0] = (fake_step){.status = 200, .body = "x"};
    f->f.step_count = 1;
    got g = {0};
    for (int i = 0; i < 100; i++)
        ASSERT_EQ(send_get(f->c, "https://example.com/", &g, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 100));
    EXPECT_EQ(g.calls, 100u);
    EXPECT_EQ(de_http_pending(f->c), 0u);
}

static void send_from_callback(void *user, const de_http_response *res) {
    (void)res;
    void **p = user;
    de_http_client *c = p[0];
    got *g = p[1];
    de_http_request r = {.url = "https://example.com/again"};
    (void)de_http_send(c, &r, on_done, g, NULL);
}

TEST_F(http, callback_may_send, http_fx) {
    make_client(f, 1, 1, 4);
    f->f.steps[0] = (fake_step){.status = 200};
    f->f.step_count = 1;
    got g = {0};
    void *ctx[2] = {f->c, &g};
    de_http_request r = {.url = "https://example.com/"};
    ASSERT_EQ(de_http_send(f->c, &r, send_from_callback, ctx, NULL), DE_OK);
    ASSERT_TRUE(wait_calls(f->c, &g, 1));
    EXPECT_EQ(g.status, 200);
}
