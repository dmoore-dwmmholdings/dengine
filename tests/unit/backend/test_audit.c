/* Route audit and the in-process feed of de_backend (DENG-941, Disegno DBE-R34).
 *
 * DBE-R34.AC2 audit_*: every route declares auth, scope and a rate limit; the audit names each
 * route that does not. feed_*: de__backend_server_feed, the entry point of the server_request
 * fuzz target, behaves like a socket connection. */
#include <stdio.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_memory.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

static const u8 k_audit_secret[32] = BT_HMAC_TEST_SECRET;

static void noop_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    (void)user;
    de_backend_respond_empty(resp, 204);
}

static void add(de_backend_server *srv, de_backend_method m, de_backend_scope s,
                const char *pattern, bool skip_auth, de_backend_route_class cls) {
    de_backend_route_desc rd = {0};
    rd.method = m;
    rd.scope = s;
    rd.pattern = pattern;
    rd.handler = noop_handler;
    rd.skip_auth = skip_auth;
    rd.route_class = cls;
    ASSERT_EQ(de_backend_server_add_route(srv, &rd), DE_OK);
}

typedef struct tally {
    u32 count[DE_BACKEND_AUDIT_COUNT_];
    char last_pattern[64];
} tally;

static void on_problem(const de_backend_route_info *route, de_backend_audit_problem p, void *user) {
    tally *t = (tally *)user;
    t->count[p]++;
    (void)snprintf(t->last_pattern, sizeof t->last_pattern, "%s", route->pattern);
}

TEST(backend_audit, full_stack_has_no_problems) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    ASSERT_EQ(de_backend_server_add_tenant(srv, &t), DE_OK);
    const de_backend_signing_key key = {"k1", k_audit_secret, sizeof k_audit_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    de_backend_auth *auth = NULL;
    ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    de_backend_ratelimit *rl = NULL;
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "profiles/{id}", false, DE_BACKEND_CLASS_API);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "tenants", false, DE_BACKEND_CLASS_API);

    tally tl;
    memset(&tl, 0, sizeof tl);
    EXPECT_EQ(de_backend_server_audit_routes(srv, on_problem, &tl), 0u);
    /* The health route, the auth module's routes and the two above. */
    const u32 n = de_backend_server_route_count(srv);
    EXPECT_GE(n, 12u);
    u32 skip = 0, pub = 0;
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_info info;
        ASSERT_EQ(de_backend_server_route_info(srv, i, &info), DE_OK);
        EXPECT_TRUE(info.rate_limited);
        EXPECT_TRUE(info.pattern && info.pattern[0]);
        EXPECT_TRUE(info.name && info.name[0]);
        if (info.scope == DE_BACKEND_SCOPE_PUBLIC) {
            ++pub;
            EXPECT_EQ((int)info.method, (int)DE_BACKEND_GET);
            EXPECT_FALSE(info.authenticated);
        } else if (info.skip_auth) {
            ++skip;
            EXPECT_EQ((int)info.route_class, (int)DE_BACKEND_CLASS_AUTH);
            EXPECT_FALSE(info.authenticated);
        } else {
            EXPECT_TRUE(info.authenticated);
        }
    }
    EXPECT_EQ(pub, 1u);  /* _health */
    EXPECT_GE(skip, 4u); /* apple, steam, device challenge and sign-in, refresh */
    de_backend_route_info info;
    EXPECT_NE(de_backend_server_route_info(srv, n, &info), DE_OK);
    de_error_clear();

    de_backend_ratelimit_destroy(rl);
    de_backend_auth_destroy(auth);
    de_backend_server_destroy(srv);
}

TEST(backend_audit, missing_auth_and_rate_limits_are_reported) {
    de_backend_server_desc d = {0};
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "items", false, DE_BACKEND_CLASS_API);
    add(srv, DE_BACKEND_PUT, DE_BACKEND_SCOPE_ACCOUNT, "profile", false, DE_BACKEND_CLASS_API);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "stats", false, DE_BACKEND_CLASS_API);

    tally tl;
    memset(&tl, 0, sizeof tl);
    EXPECT_EQ(de_backend_server_audit_routes(srv, on_problem, &tl), 6u);
    EXPECT_EQ(tl.count[DE_BACKEND_AUDIT_NO_AUTH], 3u);
    EXPECT_EQ(tl.count[DE_BACKEND_AUDIT_NO_RATE_LIMIT], 3u);
    EXPECT_EQ(de_backend_server_audit_routes(srv, NULL, NULL), 6u);

    /* Adding rate limits clears one rule; the auth rule stays. */
    de_backend_ratelimit_desc rd = {0};
    de_backend_ratelimit *rl = NULL;
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    memset(&tl, 0, sizeof tl);
    EXPECT_EQ(de_backend_server_audit_routes(srv, on_problem, &tl), 3u);
    EXPECT_EQ(tl.count[DE_BACKEND_AUDIT_NO_RATE_LIMIT], 0u);
    de_backend_ratelimit_destroy(rl);
    de_backend_server_destroy(srv);
}

static bool allow_all(de_backend_request *req, de_backend_response *resp, de_backend_scope s,
                      void *user) {
    (void)req;
    (void)resp;
    (void)s;
    (void)user;
    return true;
}

TEST(backend_audit, open_routes_outside_the_rules_are_reported) {
    de_backend_server_desc d = {0};
    d.auth = allow_all;
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    de_backend_ratelimit *rl = NULL;
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "ok", false, DE_BACKEND_CLASS_API);
    add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "login", true, DE_BACKEND_CLASS_AUTH);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "open", true, DE_BACKEND_CLASS_SEARCH);
    add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_PUBLIC, "_version", false, DE_BACKEND_CLASS_API);
    add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_PUBLIC, "_ping", false, DE_BACKEND_CLASS_API);

    tally tl;
    memset(&tl, 0, sizeof tl);
    EXPECT_EQ(de_backend_server_audit_routes(srv, on_problem, &tl), 2u);
    EXPECT_EQ(tl.count[DE_BACKEND_AUDIT_SKIP_AUTH_CLASS], 1u);
    EXPECT_EQ(tl.count[DE_BACKEND_AUDIT_PUBLIC_WRITE], 1u);
    EXPECT_STREQ(tl.last_pattern, "_ping");
    de_backend_ratelimit_destroy(rl);
    de_backend_server_destroy(srv);
}

TEST(backend_audit, problem_names) {
    EXPECT_STREQ(de_backend_audit_problem_name(DE_BACKEND_AUDIT_NO_AUTH), "no_auth");
    EXPECT_STREQ(de_backend_audit_problem_name(DE_BACKEND_AUDIT_NO_RATE_LIMIT), "no_rate_limit");
    EXPECT_STREQ(de_backend_audit_problem_name(DE_BACKEND_AUDIT_SKIP_AUTH_CLASS),
                 "skip_auth_class");
    EXPECT_STREQ(de_backend_audit_problem_name(DE_BACKEND_AUDIT_PUBLIC_WRITE), "public_write");
    EXPECT_STREQ(de_backend_audit_problem_name(DE_BACKEND_AUDIT_COUNT_), "");
    EXPECT_EQ(de_backend_server_route_count(NULL), 0u);
    EXPECT_EQ(de_backend_server_audit_routes(NULL, NULL, NULL), 0u);
}

/* ---------- feed ---------- */

static u32 count_of(de_str s, const char *needle) {
    u32 n = 0;
    const size_t k = strlen(needle);
    for (size_t i = 0; i + k <= s.len; ++i)
        if (memcmp(s.ptr + i, needle, k) == 0)
            ++n;
    return n;
}

static de_backend_server *health_server(void) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    de_backend_server *srv = NULL;
    if (de_backend_server_create(&d, &srv) != DE_OK)
        return NULL;
    return srv;
}

TEST(backend_audit, feed_answers_pipelined_requests_at_any_chunk_size) {
    de_backend_server *srv = health_server();
    ASSERT_TRUE(srv != NULL);
    static const char k_in[] = "GET /v1/_health HTTP/1.1\r\nHost: a\r\n\r\n"
                               "GET /v1/_nope HTTP/1.1\r\nHost: a\r\n\r\n"
                               "GET /v1/_health HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n"
                               "GET /v1/_health HTTP/1.1\r\nHost: a\r\n\r\n";
    const size_t chunks[] = {0, 1, 7, 4096};
    for (u32 i = 0; i < 4; ++i) {
        de_strbuf out;
        de_strbuf_init(&out, de_heap_allocator());
        const u8 peer[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1};
        ASSERT_EQ(de__backend_server_feed(srv, peer, k_in, sizeof k_in - 1, chunks[i], 1000, &out),
                  DE_OK);
        const de_str v = de_strbuf_view(&out);
        /* Three answers: the request after Connection: close is never read. */
        EXPECT_EQ(count_of(v, "HTTP/1.1 "), 3u);
        EXPECT_EQ(count_of(v, "HTTP/1.1 200 "), 2u);
        EXPECT_EQ(count_of(v, "HTTP/1.1 404 "), 1u);
        EXPECT_EQ(count_of(v, "X-Request-Id: "), 3u);
        EXPECT_EQ(count_of(v, "Connection: close\r\n"), 1u);
        de_strbuf_free(&out);
    }
    de_backend_server_destroy(srv);
}

TEST(backend_audit, feed_times_out_a_stalled_request) {
    de_backend_server *srv = health_server();
    ASSERT_TRUE(srv != NULL);
    de_strbuf out;
    de_strbuf_init(&out, de_heap_allocator());
    static const char k_head[] = "GET /v1/_health HTTP/1.1\r\nHost: a\r\n";
    ASSERT_EQ(de__backend_server_feed(srv, NULL, k_head, sizeof k_head - 1, 0, 1000, &out), DE_OK);
    EXPECT_EQ(count_of(de_strbuf_view(&out), "HTTP/1.1 408 "), 1u);
    de_strbuf_clear(&out);
    /* Nothing sent: nothing answered. */
    ASSERT_EQ(de__backend_server_feed(srv, NULL, "", 0, 0, 1000, &out), DE_OK);
    EXPECT_EQ(out.len, 0u);
    EXPECT_NE(de__backend_server_feed(NULL, NULL, "", 0, 0, 1000, &out), DE_OK);
    de_error_clear();
    de_strbuf_free(&out);
    de_backend_server_destroy(srv);
}
