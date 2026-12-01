/* The backend HTTP server over a loopback socket (DBE-R1). The client and the server run on the
 * same thread: backend_test_client.c polls the server between its reads.
 * DBE-R1.AC1: 413 before the body is read. DBE-R1.AC3: a second, non-card tenant with no source
 * change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_backend.h>

#include "backend_test_client.h"
#include "de_test.h"

/* ---------- fixtures ---------- */

typedef struct log_capture {
    char lines[16][512];
    u32 count;
} log_capture;

static void capture_log(const de_backend_log_line *l, void *user) {
    log_capture *lc = user;
    if (lc->count >= 16)
        return;
    snprintf(lc->lines[lc->count++], 512, "%s %.*s %.*s %.*s %s %u %s", l->request_id,
             (int)l->method.len, l->method.ptr, (int)l->path.len, l->path.ptr, (int)l->tenant.len,
             l->tenant.ptr ? l->tenant.ptr : "", l->route, (unsigned)l->status, l->error_code);
}

static de_backend_server *make_server(const de_backend_limits *limits, log_capture *lc,
                                      de_backend_auth_fn auth) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    if (limits)
        d.limits = *limits;
    d.log = lc ? capture_log : NULL;
    d.log_user = lc;
    d.auth = auth;
    de_backend_server *srv = NULL;
    if (de_backend_server_create(&d, &srv) != DE_OK)
        return NULL;
    if (de_backend_server_listen(srv) != DE_OK) {
        de_backend_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static void echo_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("route"));
    de_backend_jw_cstr(w, user);
    de_backend_jw_key(w, DE_STR("tenant"));
    de_backend_jw_string(w, de_backend_request_tenant(req));
    de_backend_jw_key(w, DE_STR("id"));
    de_backend_jw_string(w, de_backend_request_param(req, "id"));
    de_backend_jw_key(w, DE_STR("q"));
    de_backend_jw_string(w, de_backend_request_query(req, "q"));
    de_backend_jw_key(w, DE_STR("len"));
    de_backend_jw_i64(w, (i64)de_backend_request_body(req).len);
    de_backend_jw_object_end(w);
}

static void json_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    const de_backend_json *root = NULL;
    if (de_backend_request_json(req, resp, &root) != DE_OK) {
        de_error_clear();
        return;
    }
    const de_backend_json *n = de_backend_json_get(root, "n");
    i64 v = 0;
    de_backend_jw *w = de_backend_respond_writer(resp, 201);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("n"));
    if (n && de_backend_json_i64(n, &v))
        de_backend_jw_i64(w, v + 1);
    else
        de_backend_jw_null(w);
    de_backend_jw_object_end(w);
}

static void silent_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req, (void)resp, (void)user; /* writes nothing: the server sends 500 */
}

static void header_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    int *bad = user;
    *bad = 0;
    *bad += de_backend_response_header(resp, "Bad Name", "x") == DE_OK;
    *bad += de_backend_response_header(resp, "X-Ok", "a\r\nInjected: 1") == DE_OK;
    *bad += de_backend_response_header(resp, "Content-Length", "5") == DE_OK;
    *bad += de_backend_response_header(resp, "x-request-id", "mine") == DE_OK;
    de_error_clear();
    (void)de_backend_response_header(resp, "X-Ok", "yes");
    de_backend_respond_empty(resp, 204);
}

static de_result add(de_backend_server *srv, de_backend_method m, de_backend_scope s,
                     const char *pattern, const char *tenant, de_backend_handler_fn h, void *u) {
    de_backend_route_desc r = {0};
    r.method = m;
    r.scope = s;
    r.pattern = pattern;
    r.tenant = tenant;
    r.handler = h;
    r.user = u;
    return de_backend_server_add_route(srv, &r);
}

static de_result tenant(de_backend_server *srv, const char *id, u32 max_body) {
    de_backend_tenant_desc t = {0};
    t.id = id;
    t.max_body_bytes = max_body;
    return de_backend_server_add_tenant(srv, &t);
}

static bool has(const char *hay, const char *needle) {
    return strstr(hay, needle) != NULL;
}

/* ---------- tests ---------- */

TEST(backend_server, health_and_request_id) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_GT(de_backend_server_port(srv), 0);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    /* DBE-R46 (DENG-995) added the uptime in seconds. */
    EXPECT_TRUE(strncmp(r->body, "{\"status\":\"ok\",\"uptime_s\":", 26) == 0);
    char v[64];
    ASSERT_TRUE(bt_header(r, "X-Request-Id", v, sizeof v) != NULL);
    EXPECT_EQ(strlen(v), (size_t)20);
    EXPECT_TRUE(strncmp(v, "req_", 4) == 0);
    ASSERT_TRUE(bt_header(r, "Content-Type", v, sizeof v) != NULL);
    EXPECT_TRUE(has(v, "application/json"));
    free(r);
    de_backend_server_destroy(srv);
}

TEST(backend_server, not_found_and_method_not_allowed) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "decks/{id}", NULL, echo_handler,
                  "get"),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_DELETE, DE_BACKEND_SCOPE_TENANT, "decks/{id}", NULL,
                  echo_handler, "del"),
              DE_OK);
    EXPECT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "decks/{other}", NULL,
                  echo_handler, "dup"),
              DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/nope HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 404);
    EXPECT_TRUE(has(r->body, "\"code\":\"not_found\""));
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/chess/decks/1 HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 404);
    EXPECT_TRUE(has(r->body, "\"code\":\"tenant_not_found\""));
    ASSERT_TRUE(bt_roundtrip(srv, "PUT /v1/cards/decks/1 HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 405);
    char v[64];
    ASSERT_TRUE(bt_header(r, "Allow", v, sizeof v) != NULL);
    EXPECT_TRUE(has(v, "GET"));
    EXPECT_TRUE(has(v, "DELETE"));
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/decks/a%20b?q=x+y HTTP/1.1\r\nHost: x\r\n\r\n",
                             r));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"id\":\"a b\""));
    EXPECT_TRUE(has(r->body, "\"q\":\"x y\""));
    free(r);
    de_backend_server_destroy(srv);
}

TEST(backend_server, error_body_schema) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_nope HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 404);
    de_backend_json_doc *doc = NULL;
    ASSERT_EQ(de_backend_json_parse(NULL, (de_str){r->body, r->body_len}, 0, &doc, NULL), DE_OK);
    const de_backend_json *e = de_backend_json_get(de_backend_json_doc_root(doc), "error");
    ASSERT_TRUE(e != NULL);
    EXPECT_TRUE(de_str_eq(de_backend_json_string(de_backend_json_get(e, "code")),
                          DE_STR("not_found")));
    EXPECT_GT(de_backend_json_string(de_backend_json_get(e, "message")).len, (size_t)0);
    EXPECT_EQ(de_backend_json_type_of(de_backend_json_get(e, "details")), DE_BACKEND_JSON_OBJECT);
    char v[64];
    ASSERT_TRUE(bt_header(r, "X-Request-Id", v, sizeof v) != NULL);
    EXPECT_TRUE(de_str_eq(de_backend_json_string(de_backend_json_get(e, "request_id")),
                          de_str_from_cstr(v)));
    de_backend_json_doc_destroy(doc);
    free(r);
    de_backend_server_destroy(srv);
}

/* DBE-R1.AC1: the 413 comes back after the head alone; the body is never sent. */
TEST(backend_server, payload_too_large_before_body) {
    de_backend_limits lim = {0};
    lim.max_body_bytes = 1024;
    de_backend_server *srv = make_server(&lim, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(tenant(srv, "racer", 64), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "decks", NULL, echo_handler,
                  "post"),
              DE_OK);
    bt_conn *c = malloc(sizeof *c);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c,
                             "POST /v1/cards/decks HTTP/1.1\r\nHost: x\r\n"
                             "Content-Type: application/json\r\nContent-Length: 50000000\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 413);
    EXPECT_TRUE(has(r->body, "payload_too_large"));
    char v[32];
    ASSERT_TRUE(bt_header(r, "Connection", v, sizeof v) != NULL);
    EXPECT_STREQ(v, "close");
    EXPECT_TRUE(bt_wait_closed(srv, c, 2000));
    bt_close(c);

    /* The tenant's own limit applies: 100 bytes is over racer's 64 but under the server's 1024. */
    ASSERT_TRUE(bt_roundtrip(srv,
                             "POST /v1/racer/decks HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n",
                             r));
    EXPECT_EQ(r->status, 413);
    char body[128];
    memset(body, 'a', 100);
    snprintf(body + 100, 28, "%s", "");
    char req[512];
    snprintf(req, sizeof req, "POST /v1/cards/decks HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n%.*s",
             100, body);
    ASSERT_TRUE(bt_roundtrip(srv, req, r));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"len\":100"));
    free(r);
    free(c);
    de_backend_server_destroy(srv);
}

TEST(backend_server, expect_continue) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "decks", NULL, echo_handler,
                  "post"),
              DE_OK);
    bt_conn *c = malloc(sizeof *c);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c,
                             "POST /v1/cards/decks HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"
                             "Content-Length: 3\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 100);
    ASSERT_TRUE(bt_send_cstr(srv, c, "abc"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"len\":3"));
    bt_close(c);
    free(r);
    free(c);
    de_backend_server_destroy(srv);
}

TEST(backend_server, timeouts) {
    de_backend_limits lim = {0};
    lim.header_timeout_ms = 60;
    lim.body_timeout_ms = 60;
    lim.idle_timeout_ms = 60;
    de_backend_server *srv = make_server(&lim, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "decks", NULL, echo_handler,
                  "post"),
              DE_OK);
    bt_conn *c = malloc(sizeof *c);
    bt_resp *r = malloc(sizeof *r);
    /* A head that never ends. */
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, "GET /v1/_health HTTP/1.1\r\nHost"));
    ASSERT_TRUE(bt_read(srv, c, r, 3000));
    EXPECT_EQ(r->status, 408);
    EXPECT_TRUE(bt_wait_closed(srv, c, 3000));
    bt_close(c);
    /* A body that never ends. */
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c,
                             "POST /v1/cards/decks HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nab"));
    ASSERT_TRUE(bt_read(srv, c, r, 3000));
    EXPECT_EQ(r->status, 408);
    EXPECT_TRUE(bt_wait_closed(srv, c, 3000));
    bt_close(c);
    /* An idle keep-alive connection is closed quietly. */
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(bt_wait_closed(srv, c, 3000));
    EXPECT_EQ(c->len, (size_t)0);
    bt_close(c);
    for (int i = 0; i < 20 && de_backend_server_connection_count(srv) > 0; ++i)
        (void)de_backend_server_poll(srv, 5);
    EXPECT_EQ(de_backend_server_connection_count(srv), 0u);
    free(r);
    free(c);
    de_backend_server_destroy(srv);
}

TEST(backend_server, keep_alive_and_pipelining) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    bt_conn *c = malloc(sizeof *c);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c,
                             "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n"
                             "GET /v1/_missing HTTP/1.1\r\nHost: x\r\n\r\n"
                             "GET /v1/_health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 404);
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(bt_wait_closed(srv, c, 2000));
    bt_close(c);
    /* HTTP/1.0 without keep-alive closes after one response. */
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, "GET /v1/_health HTTP/1.0\r\nHost: x\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(bt_wait_closed(srv, c, 2000));
    bt_close(c);
    /* A malformed head: 400 and close. */
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, "GET /v1/_health HTTP/1.1\r\n\r\n"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 400);
    EXPECT_TRUE(bt_wait_closed(srv, c, 2000));
    bt_close(c);
    free(r);
    free(c);
    de_backend_server_destroy(srv);
}

TEST(backend_server, json_bodies) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "inc", NULL, json_handler, NULL),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "silent", NULL, silent_handler,
                  NULL),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv,
                             "POST /v1/cards/inc HTTP/1.1\r\nHost: x\r\nContent-Type: "
                             "application/json; charset=utf-8\r\nContent-Length: 8\r\n\r\n{\"n\":41}",
                             r));
    EXPECT_EQ(r->status, 201);
    EXPECT_STREQ(r->body, "{\"n\":42}");
    ASSERT_TRUE(bt_roundtrip(srv,
                             "POST /v1/cards/inc HTTP/1.1\r\nHost: x\r\nContent-Type: "
                             "application/json\r\nContent-Length: 6\r\n\r\n{\"n\":}",
                             r));
    EXPECT_EQ(r->status, 400);
    EXPECT_TRUE(has(r->body, "\"code\":\"invalid_json\""));
    EXPECT_TRUE(has(r->body, "\"offset\":"));
    ASSERT_TRUE(bt_roundtrip(srv,
                             "POST /v1/cards/inc HTTP/1.1\r\nHost: x\r\nContent-Type: "
                             "text/plain\r\nContent-Length: 8\r\n\r\n{\"n\":41}",
                             r));
    EXPECT_EQ(r->status, 415);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/silent HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 500);
    EXPECT_TRUE(has(r->body, "internal_error"));
    free(r);
    de_backend_server_destroy(srv);
}

/* Sends `body` to POST /v1/<tenant>/inc and returns the status; `r` holds the response. */
static int post_json_to(de_backend_server *srv, const char *tn, const char *body, bt_resp *r) {
    char req[512];
    snprintf(req, sizeof req,
             "POST /v1/%s/inc HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
             "Content-Length: %u\r\n\r\n%s",
             tn, (unsigned)strlen(body), body);
    if (!bt_roundtrip(srv, req, r))
        return -1;
    return r->status;
}

static int post_json(de_backend_server *srv, const char *body, bt_resp *r) {
    return post_json_to(srv, "cards", body, r);
}

/* DBE-R30 (DENG-1025): the JSON caps of de_backend_limits, each at the boundary and one over,
 * and "\u0000" refused. Over a cap: 400 invalid_json with the reason in details. */
TEST(backend_server, json_caps) {
    de_backend_limits L = {0};
    L.max_json_string_bytes = 4;
    L.max_json_array_len = 3;
    L.max_json_members = 2;
    de_backend_server *srv = make_server(&L, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "inc", NULL, json_handler, NULL),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(r != NULL);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"abcd\"}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"abcde\"}", r), 400);
    EXPECT_TRUE(has(r->body, "\"code\":\"invalid_json\""));
    EXPECT_TRUE(has(r->body, "\"reason\":\"string_too_long\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"abcde\":0}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"string_too_long\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2,3]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2,3,4]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_elements\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"b\":{}}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"b\":2,\"c\":3}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_members\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"a\\u0000\"}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"nul_in_string\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"\\u0000\":0}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"nul_in_string\""));
    /* The server keeps working after a refused body. */
    EXPECT_EQ(post_json(srv, "{\"n\":41}", r), 201);
    EXPECT_STREQ(r->body, "{\"n\":42}");
    free(r);
    de_backend_server_destroy(srv);
}

/* Sets the JSON caps of tenant "cards" (every other field as added). */
static de_result cards_caps(de_backend_server *srv, de_backend_json_caps caps) {
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    t.json = caps;
    return de_backend_server_update_tenant(srv, &t);
}

/* DBE-R30 (DENG-1149): the cap on the values in one whole body, at the boundary and one over.
 * Each container stays under its own cap, so only the total refuses the body. */
TEST(backend_server, json_total_values_cap) {
    de_backend_limits L = {0};
    L.max_json_values = 6;
    de_backend_server *srv = make_server(&L, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "inc", NULL, json_handler, NULL),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(r != NULL);
    /* root, n, a, 1, 2, 3 = 6 values. */
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2,3]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2],\"b\":[3]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"code\":\"invalid_json\""));
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_values\""));
    /* Nested containers count too: root, n, a, [], [], 1 = 6; one more is 7. */
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[],[1]]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[],[1,2]]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_values\""));
    /* The count is per body: the next request starts again. */
    EXPECT_EQ(post_json(srv, "{\"n\":41}", r), 201);
    EXPECT_STREQ(r->body, "{\"n\":42}");
    free(r);
    de_backend_server_destroy(srv);
}

/* DBE-R30 (DENG-1149): a tenant's caps lower the server's JSON limits for that tenant only. */
TEST(backend_server, json_tenant_caps_lower) {
    de_backend_limits L = {0};
    L.max_json_values = 6;
    L.max_json_string_bytes = 4;
    L.max_json_array_len = 3;
    L.max_json_members = 3;
    de_backend_server *srv = make_server(&L, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(tenant(srv, "racer", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "inc", NULL, json_handler, NULL),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(r != NULL);

    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){.max_values = 4}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1]}", r), 201); /* 4 values */
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_values\""));
    /* Another tenant keeps the server's limits. */
    EXPECT_EQ(post_json_to(srv, "racer", "{\"n\":1,\"a\":[1,2,3]}", r), 201);

    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){.max_string_bytes = 2}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"ab\"}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"abc\"}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"string_too_long\""));
    EXPECT_EQ(post_json_to(srv, "racer", "{\"n\":1,\"s\":\"abcd\"}", r), 201);

    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){.max_array_len = 1}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_elements\""));

    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){.max_members = 1}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"b\":2}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_members\""));

    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){.max_depth = 2}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[]]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_deep\""));
    EXPECT_EQ(post_json_to(srv, "racer", "{\"n\":1,\"a\":[[]]}", r), 201);

    /* The caps are reported as given; zero caps restore the server's limits. */
    de_backend_tenant_info info;
    ASSERT_EQ(de_backend_server_tenant_info(srv, 0, &info), DE_OK);
    EXPECT_STREQ(info.id, "cards");
    EXPECT_EQ(info.json.max_depth, 2u);
    ASSERT_EQ(cards_caps(srv, (de_backend_json_caps){0}), DE_OK);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[1,2]]}", r), 201);
    free(r);
    de_backend_server_destroy(srv);
}

/* DBE-R30 (DENG-1149): a tenant cap above the server's limit is clamped to it, never raising it. */
TEST(backend_server, json_tenant_caps_never_raise) {
    de_backend_limits L = {0};
    L.max_json_values = 6;
    L.max_json_string_bytes = 4;
    L.max_json_array_len = 3;
    L.max_json_members = 3;
    L.max_json_depth = 3;
    de_backend_server *srv = make_server(&L, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "inc", NULL, json_handler, NULL),
              DE_OK);
    const de_backend_json_caps high = {DE_BACKEND_JSON_DEPTH_MAX, 0xffffffffu, 0xffffffffu,
                                       0xffffffffu, 0xffffffffu};
    ASSERT_EQ(cards_caps(srv, high), DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(r != NULL);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2,3]}", r), 201);
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2],\"b\":[3]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_values\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"s\":\"abcde\"}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"string_too_long\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[1,2,3,4]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_elements\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"b\":2,\"c\":3,\"d\":4}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_many_members\""));
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[]]}", r), 201); /* depth 3 */
    EXPECT_EQ(post_json(srv, "{\"n\":1,\"a\":[[[]]]}", r), 400);
    EXPECT_TRUE(has(r->body, "\"reason\":\"too_deep\""));
    free(r);
    de_backend_server_destroy(srv);
}

/* DBE-R1.AC3: a second game with its own routes, added through the public API only. */
TEST(backend_server, second_tenant_without_source_change) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(tenant(srv, "racer", 0), DE_OK);
    EXPECT_EQ(tenant(srv, "racer", 0), DE_ERR_ALREADY_EXISTS);
    de_error_clear();
    EXPECT_NE(tenant(srv, "account", 0), DE_OK);
    de_error_clear();
    EXPECT_NE(tenant(srv, "Bad!", 0), DE_OK);
    de_error_clear();
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "profiles/{id}", NULL,
                  echo_handler, "shared"),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "profiles/{id}", "racer",
                  echo_handler, "racer-only"),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "laps/best", "racer",
                  echo_handler, "laps"),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ACCOUNT, "me", NULL, echo_handler, "me"),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/profiles/7 HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"route\":\"shared\""));
    EXPECT_TRUE(has(r->body, "\"tenant\":\"cards\""));
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/racer/profiles/7 HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"route\":\"racer-only\""));
    EXPECT_TRUE(has(r->body, "\"tenant\":\"racer\""));
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/racer/laps/best HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/laps/best HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 404);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/account/me HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"tenant\":\"\""));
    /* Both tenants are recorded in the core schema. */
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(srv),
                                    "SELECT count(*) FROM de_tenant WHERE id IN ('cards','racer')",
                                    &st),
              DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    EXPECT_EQ(de_backend_stmt_column_i64(st, 0), 2);
    de_backend_stmt_finalize(st);
    free(r);
    de_backend_server_destroy(srv);
}

static bool deny_all(de_backend_request *req, de_backend_response *resp, de_backend_scope scope,
                     void *user) {
    (void)req, (void)resp, (void)user;
    return scope == DE_BACKEND_SCOPE_TENANT;
}

TEST(backend_server, auth_hook_and_admin) {
    /* No hook: admin routes are refused, the others run. */
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "stats", NULL, echo_handler, "a"),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_admin/stats HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 403);
    de_backend_server_destroy(srv);

    srv = make_server(NULL, NULL, deny_all);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ACCOUNT, "me", NULL, echo_handler, "me"),
              DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "x", NULL, echo_handler, "x"),
              DE_OK);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/account/me HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 401);
    EXPECT_TRUE(has(r->body, "unauthenticated"));
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/x HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200); /* public routes skip the hook */
    free(r);
    de_backend_server_destroy(srv);
}

TEST(backend_server, response_headers) {
    de_backend_server *srv = make_server(NULL, NULL, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    int accepted_bad = -1;
    ASSERT_EQ(add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "h", NULL, header_handler,
                  &accepted_bad),
              DE_OK);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/cards/h HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 204);
    EXPECT_EQ(accepted_bad, 0);
    char v[32];
    ASSERT_TRUE(bt_header(r, "X-Ok", v, sizeof v) != NULL);
    EXPECT_STREQ(v, "yes");
    EXPECT_TRUE(bt_header(r, "Injected", v, sizeof v) == NULL);
    free(r);
    de_backend_server_destroy(srv);
}

TEST(backend_server, refuses_non_loopback_bind) {
    de_backend_server_desc d = {0};
    d.bind_address = "0.0.0.0";
    de_backend_server *srv = NULL;
    de_result res = de_backend_server_create(&d, &srv);
    if (res == DE_OK) {
        res = de_backend_server_listen(srv);
        de_backend_server_destroy(srv);
    }
    EXPECT_EQ(res, DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    d.bind_address = "localhost"; /* names are never resolved */
    srv = NULL;
    res = de_backend_server_create(&d, &srv);
    if (res == DE_OK) {
        res = de_backend_server_listen(srv);
        de_backend_server_destroy(srv);
    }
    EXPECT_NE(res, DE_OK);
    de_error_clear();
}

/* Logs never hold credentials, the query string or the body (DBE-R1 structured logs). */
typedef struct sink_capture {
    char text[4096];
    size_t len;
} sink_capture;

static void sink(const de_log_record *rec, void *user) {
    sink_capture *s = user;
    const size_t n = rec->message.len;
    if (s->len + n + 1 < sizeof s->text) {
        memcpy(s->text + s->len, rec->message.ptr, n);
        s->len += n;
        s->text[s->len++] = '\n';
        s->text[s->len] = '\0';
    }
}

TEST(backend_server, logs_hold_no_secrets) {
    log_capture *lc = calloc(1, sizeof *lc);
    sink_capture *sc = calloc(1, sizeof *sc);
    de_backend_server *srv = make_server(NULL, lc, NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(tenant(srv, "cards", 0), DE_OK);
    ASSERT_EQ(add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "decks/{id}", NULL, echo_handler,
                  "deck"),
              DE_OK);
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    de_log_add_sink(sink, sc);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv,
                             "POST /v1/cards/decks/9?token=QSECRET HTTP/1.1\r\nHost: x\r\n"
                             "Authorization: Bearer HSECRET\r\nCookie: s=CSECRET\r\n"
                             "Content-Length: 7\r\n\r\nBSECRET",
                             r));
    de_log_flush();
    de_log_remove_sink(sink, sc);
    de_log_shutdown();
    EXPECT_EQ(r->status, 200);
    ASSERT_EQ(lc->count, 1u);
    EXPECT_TRUE(has(lc->lines[0], "POST /v1/cards/decks/9 cards decks/{id} 200"));
    char rid[64];
    ASSERT_TRUE(bt_header(r, "X-Request-Id", rid, sizeof rid) != NULL);
    EXPECT_TRUE(has(lc->lines[0], rid));
    EXPECT_TRUE(has(sc->text, rid));
    static const char *const secrets[] = {"QSECRET", "HSECRET", "CSECRET", "BSECRET", "token"};
    for (size_t i = 0; i < sizeof secrets / sizeof secrets[0]; ++i) {
        EXPECT_FALSE(has(lc->lines[0], secrets[i]));
        EXPECT_FALSE(has(sc->text, secrets[i]));
    }
    free(r);
    free(sc);
    free(lc);
    de_backend_server_destroy(srv);
}

/* ---------- parked requests whose client leaves (DENG-1154) ---------- */

/* A wait the test opens by hand: the handler parks on it once, then answers 200. */
typedef struct park_wait {
    bool open;     /* the test sets it: the request may run again */
    u32 released;  /* how often the server released the wait */
    u32 runs;      /* handler runs */
} park_wait;

static bool park_ready(void *wait, u64 now_ns) {
    (void)now_ns;
    return ((park_wait *)wait)->open;
}

static void park_release(void *wait) { ((park_wait *)wait)->released++; }

static const de__backend_wait_ops k_park_ops = {park_ready, park_release};

static void park_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    park_wait *w = user;
    w->runs++;
    if (de__backend_request_wait(req) == NULL) {
        de__backend_request_defer(req, &k_park_ops, w, w);
        return;
    }
    de_backend_respond_json(resp, 200, DE_STR("{\"parked\":true}"));
}

static void poll_ms(de_backend_server *srv, u32 ms) {
    for (u32 i = 0; i < ms; ++i)
        (void)de_backend_server_poll(srv, 1);
}

static de_backend_server *park_server(park_wait *w, log_capture *lc) {
    de_backend_server *srv = make_server(NULL, lc, NULL);
    if (!srv)
        return NULL;
    if (tenant(srv, "cards", 0) != DE_OK ||
        add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "slow", NULL, park_handler, w) !=
            DE_OK) {
        de_backend_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define PARK_REQ "POST /v1/cards/slow HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}"

/* A client that closes while its request is parked: the server releases the wait at once (a hook
 * call would be cancelled), never runs the handler again and logs 499 client_closed. */
TEST(backend_server, parked_request_cancelled_when_client_closes) {
    park_wait w = {0};
    log_capture *lc = calloc(1, sizeof *lc);
    de_backend_server *srv = park_server(&w, lc);
    ASSERT_TRUE(srv != NULL);
    bt_conn *c = malloc(sizeof *c);
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, PARK_REQ));
    poll_ms(srv, 50);
    EXPECT_EQ(w.runs, 1u);
    EXPECT_EQ(w.released, 0u); /* parked, and still waiting */
    bt_close(c);
    for (u32 i = 0; i < 2000 && w.released == 0; ++i)
        (void)de_backend_server_poll(srv, 1);
    EXPECT_EQ(w.released, 1u);
    w.open = true; /* a late wake-up finds nothing to run */
    poll_ms(srv, 20);
    EXPECT_EQ(w.runs, 1u);
    ASSERT_EQ(lc->count, 1u);
    EXPECT_TRUE(has(lc->lines[0], "POST /v1/cards/slow cards slow 499 client_closed"));
    /* The server goes on. */
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_roundtrip(srv, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n", r));
    EXPECT_EQ(r->status, 200);
    free(r);
    free(c);
    free(lc);
    de_backend_server_destroy(srv);
}

/* A client that half-closes after its request (shutdown of its send side) still reads: its
 * request is not cancelled. It gets an interim 100 Continue, then its answer. An HTTP/1.0 client
 * gets no 100 and its answer. */
TEST(backend_server, parked_request_kept_for_half_closed_client) {
    static const char *const reqs[2] = {
        PARK_REQ, "POST /v1/cards/slow HTTP/1.0\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}"};
    for (int v = 0; v < 2; ++v) {
        park_wait w = {0};
        de_backend_server *srv = park_server(&w, NULL);
        ASSERT_TRUE(srv != NULL);
        bt_conn *c = malloc(sizeof *c);
        bt_resp *r = malloc(sizeof *r);
        ASSERT_TRUE(bt_open(srv, c));
        ASSERT_TRUE(bt_send_cstr(srv, c, reqs[v]));
        poll_ms(srv, 20);
        de__bs_shutdown_write(c->sock);
        poll_ms(srv, 300); /* time for a reset, if the probe drew one */
        EXPECT_EQ(w.released, 0u);
        w.open = true;
        ASSERT_TRUE(bt_read(srv, c, r, 2000));
        if (v == 0) {
            EXPECT_EQ(r->status, 100);
            ASSERT_TRUE(bt_read(srv, c, r, 2000));
        }
        EXPECT_EQ(r->status, 200);
        EXPECT_TRUE(has(r->body, "\"parked\":true"));
        EXPECT_EQ(w.runs, 2u);
        EXPECT_EQ(w.released, 1u);
        EXPECT_TRUE(bt_wait_closed(srv, c, 2000));
        bt_close(c);
        free(r);
        free(c);
        de_backend_server_destroy(srv);
    }
}

/* A pipelining client sends its next request while the first is parked: neither is cancelled,
 * and both are answered in order once the wait opens. */
TEST(backend_server, parked_request_kept_for_pipelined_client) {
    park_wait w = {0};
    de_backend_server *srv = park_server(&w, NULL);
    ASSERT_TRUE(srv != NULL);
    bt_conn *c = malloc(sizeof *c);
    bt_resp *r = malloc(sizeof *r);
    ASSERT_TRUE(bt_open(srv, c));
    ASSERT_TRUE(bt_send_cstr(srv, c, PARK_REQ));
    poll_ms(srv, 20);
    ASSERT_TRUE(bt_send_cstr(srv, c, "GET /v1/_health HTTP/1.1\r\nHost: x\r\n\r\n"));
    poll_ms(srv, 100);
    EXPECT_EQ(w.released, 0u);
    w.open = true;
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(has(r->body, "\"parked\":true"));
    ASSERT_TRUE(bt_read(srv, c, r, 2000));
    EXPECT_EQ(r->status, 200);
    EXPECT_FALSE(has(r->body, "parked"));
    EXPECT_EQ(w.released, 1u);
    bt_close(c);
    free(r);
    free(c);
    de_backend_server_destroy(srv);
}
