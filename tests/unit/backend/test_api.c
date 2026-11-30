/* de_backend API conventions over a loopback socket (DENG-955, Disegno DBE-R27, DBE-R28).
 *
 * DBE-R27.AC1 every_error_matches_schema       DBE-R27.AC2 spec_matches_route_table
 * DBE-R27.AC3 deprecated_route_sends_sunset    DBE-R28.AC1 paging_while_adding_has_no_duplicates
 * (DBE-R28.AC2 is idempotent_post_creates_one in test_content_meta.c.)
 * DBE-R28.AC1 also: paging_remaining_lists_while_adding (item versions, saves, lobbies/mine,
 * account credentials, the admin tenant list) and empty_ratings_page_reports_average_and_count.
 * also: the spec is served at GET /v1/_api, cursor and limit errors. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#define T0      1700000100
#define PLAYERS 2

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

static const u8 k_secret[32] = {9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3, 2, 3, 8, 4, 6,
                                2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5, 0, 2, 8, 8, 4};

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    de_backend_lobbies *lob;
    de_backend_leaderboards *lb;
    de_backend_saves *sv;
    de_backend_profiles *pf;
    bt_resp r;
    device dev[PLAYERS];
    char tok[PLAYERS][512];
    i64 acc[PLAYERS];
} env;

static void device_make(device *d, u8 seed_byte) {
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
}

static int sign_in(env *e, const char *tenant, const device *d, char access[512], i64 *account) {
    char path[96], ch[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    if (e->r.status != 200)
        return e->r.status;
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
    snprintf(path, sizeof path, "/v1/%s/auth/device", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    if (access)
        at_str(e->r.body, "access_token", access, 512);
    if (account)
        *account = at_int(e->r.body, "account_id");
    return e->r.status;
}

static de_result apply_config(env *e, const char *id, const char *extra) {
    char cfg[2048];
    snprintf(cfg, sizeof cfg, "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}%s}",
             id, extra ? extra : "");
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, jw);
    de_str text = {NULL, 0};
    if (r != DE_OK && de_backend_jw_text(jw, &text) == DE_OK)
        fprintf(stderr, "config %s refused: %.*s\n", id, (int)text.len, text.ptr);
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static const char k_alpha_cfg[] =
    ",\"lobbies\":{\"min_seats\":2,\"max_seats\":4}"
    ",\"leaderboards\":{\"boards\":{\"weekly\":{\"order\":\"desc\",\"reset\":\"none\"}}}"
    ",\"saves\":{\"max_bytes\":16,\"max_slots\":16}";

/* Every backend module, so the route table is the whole API. */
static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    g_now = T0;
    de_backend_server_desc d = {0};
    d.enable_health = true;
    d.enable_api_spec = true;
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
    de_backend_content_desc cd = {0};
    cd.auth = e->auth;
    cd.tenancy = e->tc;
    cd.clock = fake_clock;
    ASSERT_EQ(de_backend_content_create(e->srv, &cd, &e->ct), DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "pf.level";
    ASSERT_EQ(de_backend_content_register_type(e->ct, &level), DE_OK);
    de_backend_lobbies_desc ld = {0};
    ld.auth = e->auth;
    ld.tenancy = e->tc;
    ld.clock = fake_clock;
    ASSERT_EQ(de_backend_lobbies_create(e->srv, &ld, &e->lob), DE_OK);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = e->tc;
    bd.clock = fake_clock;
    ASSERT_EQ(de_backend_leaderboards_create(e->srv, &bd, &e->lb), DE_OK);
    de_backend_saves_desc sd = {0};
    sd.tenancy = e->tc;
    sd.clock = fake_clock;
    ASSERT_EQ(de_backend_saves_create(e->srv, &sd, &e->sv), DE_OK);
    de_backend_profiles_desc pd = {0};
    pd.auth = e->auth;
    pd.tenancy = e->tc;
    pd.content = e->ct;
    pd.clock = fake_clock;
    ASSERT_EQ(de_backend_profiles_create(e->srv, &pd, &e->pf), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(apply_config(e, "alpha", k_alpha_cfg), DE_OK);
    for (u32 i = 0; i < PLAYERS; ++i) {
        device_make(&e->dev[i], (u8)(90 + i));
        ASSERT_EQ(sign_in(e, "alpha", &e->dev[i], e->tok[i], &e->acc[i]), 200);
    }
}

static void env_close(env *e) {
    de_backend_profiles_destroy(e->pf);
    de_backend_saves_destroy(e->sv);
    de_backend_leaderboards_destroy(e->lb);
    de_backend_lobbies_destroy(e->lob);
    de_backend_content_destroy(e->ct);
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

/* The spec as a parsed document. */
static de_backend_json_doc *spec_doc(const de_backend_server *srv) {
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_server_api_spec(srv, jw), DE_OK);
    de_str text = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &text), DE_OK);
    de_backend_json_doc *doc = NULL;
    ASSERT_EQ(de_backend_json_parse(NULL, text, 0, &doc, NULL), DE_OK);
    de_backend_jw_destroy(jw);
    return doc;
}

/* The URL path of a route, written here on its own so the test checks the generator. */
static void path_of(const de_backend_route_info *ri, char *out, size_t cap) {
    switch (ri->scope) {
    case DE_BACKEND_SCOPE_TENANT:
        snprintf(out, cap, "/v1/%s/%s", ri->tenant ? ri->tenant : "{tenant}", ri->pattern);
        break;
    case DE_BACKEND_SCOPE_ACCOUNT:
        /* "" is /v1/account itself (DBE-R44). */
        snprintf(out, cap, "/v1/account%s%s", ri->pattern[0] ? "/" : "", ri->pattern);
        break;
    case DE_BACKEND_SCOPE_ADMIN:
        snprintf(out, cap, "/v1/_admin/%s", ri->pattern);
        break;
    default:
        snprintf(out, cap, "/v1/%s", ri->pattern);
        break;
    }
}

static bool str_is(de_str s, const char *c) {
    return s.ptr && s.len == strlen(c) && memcmp(s.ptr, c, s.len) == 0;
}

/* ---------- DBE-R27.AC2 ---------- */

TEST(backend_api, spec_matches_route_table) {
    env e;
    env_open(&e);
    de_backend_json_doc *doc = spec_doc(e.srv);
    const de_backend_json *root = de_backend_json_doc_root(doc);
    EXPECT_TRUE(str_is(de_backend_json_string(de_backend_json_get(root, "openapi")), "3.1.0"));
    const de_backend_json *paths = de_backend_json_get(root, "paths");
    ASSERT_EQ(de_backend_json_type_of(paths), DE_BACKEND_JSON_OBJECT);
    const u32 n = de_backend_server_route_count(e.srv);
    EXPECT_TRUE(n > 40u);
    /* Every route is in the spec, as declared. */
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_info ri;
        ASSERT_EQ(de_backend_server_route_info(e.srv, i, &ri), DE_OK);
        char path[256];
        path_of(&ri, path, sizeof path);
        const de_backend_json *op =
            de_backend_json_get(de_backend_json_get(paths, path), de_backend_method_name(ri.method));
        if (de_backend_json_type_of(op) != DE_BACKEND_JSON_OBJECT) {
            fprintf(stderr, "missing from the spec: %s %s\n", de_backend_method_name(ri.method),
                    path);
            EXPECT_TRUE(false);
            continue;
        }
        EXPECT_TRUE(str_is(de_backend_json_string(de_backend_json_get(op, "x-route-name")),
                           ri.name));
        EXPECT_EQ(de_backend_json_bool(de_backend_json_get(op, "deprecated")), ri.sunset != NULL);
        /* "security": [] marks a route that takes no token. */
        const bool secured = de_backend_json_count(de_backend_json_get(op, "security")) > 0;
        EXPECT_EQ(secured, ri.scope != DE_BACKEND_SCOPE_PUBLIC && !ri.skip_auth);
        const de_backend_json *schema = de_backend_json_get(
            de_backend_json_get(
                de_backend_json_get(
                    de_backend_json_get(de_backend_json_get(op, "responses"), "default"),
                    "content"),
                "application/json"),
            "schema");
        EXPECT_TRUE(str_is(de_backend_json_string(de_backend_json_get(schema, "$ref")),
                           "#/components/schemas/Error"));
    }
    /* ...and the spec has nothing else. */
    u32 ops = 0;
    for (u32 p = 0; p < de_backend_json_count(paths); ++p)
        ops += de_backend_json_count(de_backend_json_at(paths, p));
    EXPECT_EQ(ops, n);
    /* The routes the client library calls are there. */
    const de_backend_json *refresh = de_backend_json_get(paths, "/v1/{tenant}/auth/refresh");
    EXPECT_TRUE(de_backend_json_get(refresh, "post") != NULL);
    EXPECT_TRUE(de_backend_json_get(de_backend_json_get(paths, "/v1/{tenant}/items"), "get") !=
                NULL);
    const de_backend_json *err = de_backend_json_get(
        de_backend_json_get(de_backend_json_get(root, "components"), "schemas"), "Error");
    EXPECT_EQ(de_backend_json_type_of(err), DE_BACKEND_JSON_OBJECT);
    de_backend_json_doc_destroy(doc);
    env_close(&e);
}

static void h_ok(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req, (void)user;
    de_backend_respond_json(resp, 200, DE_STR("{\"ok\":true}"));
}

static de_backend_server *small_server(void) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    d.enable_api_spec = true;
    de_backend_server *srv = NULL;
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    return srv;
}

TEST(backend_api, spec_is_served) {
    de_backend_server *srv = small_server();
    ASSERT_EQ(de_backend_server_listen(srv), DE_OK);
    bt_resp r;
    ASSERT_TRUE(at_request(srv, "GET", "/v1/_api", NULL, NULL, &r));
    EXPECT_EQ(r.status, 200);
    de_backend_json_doc *doc = NULL;
    ASSERT_EQ(de_backend_json_parse(NULL, de_str_from_cstr(r.body), 0, &doc, NULL), DE_OK);
    const de_backend_json *paths = de_backend_json_get(de_backend_json_doc_root(doc), "paths");
    EXPECT_TRUE(de_backend_json_get(de_backend_json_get(paths, "/v1/_health"), "get") != NULL);
    EXPECT_TRUE(de_backend_json_get(de_backend_json_get(paths, "/v1/_api"), "get") != NULL);
    de_backend_json_doc_destroy(doc);
    de_backend_server_destroy(srv);
    /* Off by default. */
    de_backend_server_desc d = {0};
    ASSERT_EQ(de_backend_server_create(&d, &srv), DE_OK);
    ASSERT_EQ(de_backend_server_listen(srv), DE_OK);
    ASSERT_TRUE(at_request(srv, "GET", "/v1/_api", NULL, NULL, &r));
    EXPECT_EQ(r.status, 404);
    de_backend_server_destroy(srv);
}

/* ---------- DBE-R27.AC3 ---------- */

TEST(backend_api, deprecated_route_sends_sunset) {
    de_backend_server *srv = small_server();
    de_backend_route_desc rd = {0};
    rd.method = DE_BACKEND_GET;
    rd.scope = DE_BACKEND_SCOPE_PUBLIC;
    rd.pattern = "_old";
    rd.handler = h_ok;
    rd.sunset = "Sun, 06 Jun 2027 00:00:00 GMT";
    ASSERT_EQ(de_backend_server_add_route(srv, &rd), DE_OK);
    rd.pattern = "_new";
    rd.sunset = NULL;
    ASSERT_EQ(de_backend_server_add_route(srv, &rd), DE_OK);
    rd.pattern = "_bad";
    rd.sunset = "next summer";
    EXPECT_EQ(de_backend_server_add_route(srv, &rd), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    rd.sunset = "Sun, 06 Jun 2027 00:00:00 UTC";
    EXPECT_EQ(de_backend_server_add_route(srv, &rd), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    ASSERT_EQ(de_backend_server_listen(srv), DE_OK);

    bt_resp r;
    char v[64];
    ASSERT_TRUE(at_request(srv, "GET", "/v1/_old", NULL, NULL, &r));
    EXPECT_EQ(r.status, 200);
    ASSERT_TRUE(bt_header(&r, "Sunset", v, sizeof v) != NULL);
    EXPECT_STREQ(v, "Sun, 06 Jun 2027 00:00:00 GMT");
    ASSERT_TRUE(at_request(srv, "GET", "/v1/_new", NULL, NULL, &r));
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(bt_header(&r, "Sunset", v, sizeof v) == NULL);

    u32 found = 0;
    for (u32 i = 0; i < de_backend_server_route_count(srv); ++i) {
        de_backend_route_info ri;
        ASSERT_EQ(de_backend_server_route_info(srv, i, &ri), DE_OK);
        if (strcmp(ri.pattern, "_old") == 0) {
            ASSERT_TRUE(ri.sunset != NULL);
            EXPECT_STREQ(ri.sunset, "Sun, 06 Jun 2027 00:00:00 GMT");
            ++found;
        } else {
            EXPECT_TRUE(ri.sunset == NULL);
        }
    }
    EXPECT_EQ(found, 1u);
    de_backend_json_doc *doc = spec_doc(srv);
    const de_backend_json *paths = de_backend_json_get(de_backend_json_doc_root(doc), "paths");
    const de_backend_json *old = de_backend_json_get(de_backend_json_get(paths, "/v1/_old"), "get");
    EXPECT_TRUE(de_backend_json_bool(de_backend_json_get(old, "deprecated")));
    EXPECT_TRUE(str_is(de_backend_json_string(de_backend_json_get(old, "x-sunset")),
                       "Sun, 06 Jun 2027 00:00:00 GMT"));
    const de_backend_json *cur = de_backend_json_get(de_backend_json_get(paths, "/v1/_new"), "get");
    EXPECT_FALSE(de_backend_json_bool(de_backend_json_get(cur, "deprecated")));
    de_backend_json_doc_destroy(doc);
    de_backend_server_destroy(srv);
}

/* ---------- DBE-R27.AC1 ---------- */

static bool matches(de_str s, bool (*ok)(char c, size_t at)) {
    if (!s.ptr || !s.len)
        return false;
    for (size_t i = 0; i < s.len; ++i)
        if (!ok(s.ptr[i], i))
            return false;
    return true;
}

static bool code_char(char c, size_t at) {
    return (c >= 'a' && c <= 'z') || (at > 0 && ((c >= '0' && c <= '9') || c == '_'));
}

static bool hex_char(char c, size_t at) {
    (void)at;
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static u32 g_errors_checked;

/* An error response is {"error":{"code","message","request_id","details"}} with the request id
 * of the X-Request-Id header. */
static void check_error(const bt_resp *r, const char *what) {
    if (r->status < 400)
        return;
    ++g_errors_checked;
    de_backend_json_doc *doc = NULL;
    bool ok = de_backend_json_parse(NULL, de_str_from_cstr(r->body), 0, &doc, NULL) == DE_OK;
    const de_backend_json *root = ok ? de_backend_json_doc_root(doc) : NULL;
    const de_backend_json *er = de_backend_json_get(root, "error");
    ok = ok && de_backend_json_type_of(root) == DE_BACKEND_JSON_OBJECT &&
         de_backend_json_count(root) == 1 && de_backend_json_type_of(er) == DE_BACKEND_JSON_OBJECT &&
         de_backend_json_count(er) == 4;
    const de_str code = de_backend_json_string(de_backend_json_get(er, "code"));
    const de_str rid = de_backend_json_string(de_backend_json_get(er, "request_id"));
    ok = ok && matches(code, code_char) &&
         de_backend_json_type_of(de_backend_json_get(er, "message")) == DE_BACKEND_JSON_STRING &&
         de_backend_json_type_of(de_backend_json_get(er, "details")) == DE_BACKEND_JSON_OBJECT &&
         rid.len == 20 && memcmp(rid.ptr, "req_", 4) == 0 &&
         matches((de_str){rid.ptr + 4, 16}, hex_char);
    char hdr[64];
    ok = ok && bt_header(r, "X-Request-Id", hdr, sizeof hdr) != NULL && str_is(rid, hdr);
    if (!ok)
        fprintf(stderr, "error body off the schema (%s, %d): %.300s\n", what, r->status, r->body);
    EXPECT_TRUE(ok);
    if (doc)
        de_backend_json_doc_destroy(doc);
}

/* `path` with every {param} replaced by 1 (and {tenant} by alpha). */
static void fill_params(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 8 < cap;) {
        if (*p == '{') {
            const char *end = strchr(p, '}');
            const bool tenant = end && strncmp(p, "{tenant}", 8) == 0;
            const char *v = tenant ? "alpha" : "1";
            memcpy(out + o, v, strlen(v));
            o += strlen(v);
            p = end ? end + 1 : p + strlen(p);
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
}

static const char *method_upper(de_backend_method m) {
    static char buf[16];
    const char *s = de_backend_method_name(m);
    size_t i = 0;
    for (; s[i] && i + 1 < sizeof buf; ++i)
        buf[i] = (char)(s[i] - 'a' + 'A');
    buf[i] = '\0';
    return buf;
}

TEST(backend_api, every_error_matches_schema) {
    env e;
    env_open(&e);
    g_errors_checked = 0;
    const u32 n = de_backend_server_route_count(e.srv);
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_info ri;
        ASSERT_EQ(de_backend_server_route_info(e.srv, i, &ri), DE_OK);
        char pattern[256], path[256], what[300];
        path_of(&ri, pattern, sizeof pattern);
        fill_params(pattern, path, sizeof path);
        if (strcmp(ri.name, "api_spec") == 0)
            continue; /* never an error, and larger than the test client's buffer */
        const char *m = method_upper(ri.method);
        const bool body = ri.method == DE_BACKEND_POST || ri.method == DE_BACKEND_PUT ||
                          ri.method == DE_BACKEND_PATCH;
        snprintf(what, sizeof what, "%s %s", m, path);
        /* No token; a body that is not JSON; an empty object; no body. Player 1 only, so
         * player 0 keeps a working token for the list checks below. */
        ASSERT_TRUE(at_request(e.srv, m, path, NULL, body ? "{}" : NULL, &e.r));
        check_error(&e.r, what);
        if (body) {
            ASSERT_TRUE(at_request(e.srv, m, path, e.tok[1], "{", &e.r));
            check_error(&e.r, what);
            ASSERT_TRUE(at_request(e.srv, m, path, e.tok[1], "{}", &e.r));
            check_error(&e.r, what);
        } else {
            ASSERT_TRUE(at_request(e.srv, m, path, e.tok[1], NULL, &e.r));
            check_error(&e.r, what);
        }
    }
    /* Server-level errors: no route, a bad limit and cursor, a bad Idempotency-Key. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/nope", e.tok[0], NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    check_error(&e.r, "no route");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/nope/items", e.tok[0], NULL, &e.r));
    check_error(&e.r, "no tenant");
    EXPECT_EQ(req(&e, 0, "GET", "items/mine?limit=0", NULL), 400);
    check_error(&e.r, "limit 0");
    EXPECT_EQ(req(&e, 0, "GET", "items/mine?limit=x", NULL), 400);
    check_error(&e.r, "limit x");
    EXPECT_EQ(req(&e, 0, "GET", "items/mine?limit=101", NULL), 200); /* clamped to 100 */
    EXPECT_EQ(req(&e, 0, "GET", "items/mine?cursor=c1.x", NULL), 400);
    check_error(&e.r, "bad cursor");
    char code[64];
    EXPECT_STREQ(at_str(e.r.body, "code", code, sizeof code), "invalid_cursor");
    EXPECT_EQ(req(&e, 0, "GET", "items?sort=top&cursor=c1.5", NULL), 400);
    check_error(&e.r, "short top cursor");
    EXPECT_TRUE(g_errors_checked > n);
    env_close(&e);
}

/* ---------- DBE-R28.AC1 ---------- */

/* The `field` of every object in array `key`, appended to ids; the next cursor (or ""). */
static void read_page(const bt_resp *r, const char *key, const char *field, i64 *ids, u32 *count,
                      char *next, size_t cap) {
    de_backend_json_doc *doc = NULL;
    ASSERT_EQ(de_backend_json_parse(NULL, de_str_from_cstr(r->body), 0, &doc, NULL), DE_OK);
    const de_backend_json *root = de_backend_json_doc_root(doc);
    const de_backend_json *arr = de_backend_json_get(root, key);
    for (u32 i = 0; i < de_backend_json_count(arr); ++i) {
        i64 v = 0;
        const de_backend_json *m = de_backend_json_get(de_backend_json_at(arr, i), field);
        const de_str str = de_backend_json_string(m);
        if (str.ptr) { /* a name made of digits (save slots) */
            char tmp[32];
            snprintf(tmp, sizeof tmp, "%.*s", (int)str.len, str.ptr);
            v = strtoll(tmp, NULL, 10);
        } else {
            ASSERT_TRUE(de_backend_json_i64(m, &v));
        }
        ids[(*count)++] = v;
    }
    const de_str nc = de_backend_json_string(de_backend_json_get(root, "next_cursor"));
    snprintf(next, cap, "%.*s", (int)nc.len, nc.ptr ? nc.ptr : "");
    de_backend_json_doc_destroy(doc);
}

static bool no_duplicates(const i64 *ids, u32 n) {
    for (u32 i = 0; i < n; ++i)
        for (u32 j = i + 1; j < n; ++j)
            if (ids[i] == ids[j])
                return false;
    return true;
}

static bool has(const i64 *ids, u32 n, i64 v) {
    for (u32 i = 0; i < n; ++i)
        if (ids[i] == v)
            return true;
    return false;
}

static i64 new_item(env *e, bool publish) {
    ASSERT_EQ(req(e, 0, "POST", "items", "{\"type\":\"pf.level\",\"title\":\"Lvl\"}"), 201);
    const i64 id = at_int(e->r.body, "id");
    if (publish) {
        char path[64];
        snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
        ASSERT_EQ(req(e, 0, "POST", path, "{\"data\":\"YWFh\",\"changelog\":\"v1\"}"), 201);
        snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
        ASSERT_EQ(req(e, 0, "POST", path, "{\"state\":\"public\"}"), 200);
    }
    return id;
}

static void rate(env *e, i64 id, int stars) {
    char path[64], body[32];
    snprintf(path, sizeof path, "items/%lld/rating", (long long)id);
    snprintf(body, sizeof body, "{\"stars\":%d}", stars);
    ASSERT_EQ(req(e, 1, "PUT", path, body), 200);
}

/* Pages through `base` two at a time; `between` runs after the first page. */
static u32 page_all_at(env *e, const char *prefix, int who, const char *base, const char *key,
                       const char *field, i64 *ids, void (*between)(env *, void *), void *user) {
    u32 count = 0;
    char next[128] = "", path[256];
    for (u32 page = 0; page < 10; ++page) {
        const char sep = strchr(base, '?') ? '&' : '?';
        if (page == 0)
            snprintf(path, sizeof path, "%s%s%climit=2", prefix, base, sep);
        else
            snprintf(path, sizeof path, "%s%s%climit=2&cursor=%s", prefix, base, sep, next);
        ASSERT_TRUE(at_request(e->srv, "GET", path, e->tok[who], NULL, &e->r));
        ASSERT_EQ(e->r.status, 200);
        read_page(&e->r, key, field, ids, &count, next, sizeof next);
        if (page == 0 && between)
            between(e, user);
        if (!next[0])
            break;
    }
    return count;
}

static u32 page_all(env *e, const char *base, const char *key, const char *field, i64 *ids,
                    void (*between)(env *, void *), void *user) {
    return page_all_at(e, "/v1/alpha/", 0, base, key, field, ids, between, user);
}

static void add_mine(env *e, void *user) {
    *(i64 *)user = new_item(e, false);
}

static void add_top(env *e, void *user) {
    const i64 id = new_item(e, true);
    rate(e, id, 5);
    *(i64 *)user = id;
}

static void add_leader(env *e, void *user) {
    (void)user;
    ASSERT_EQ(de_backend_leaderboards_submit(e->lb, "alpha", "weekly", 0, 5099, 999), DE_OK);
}

TEST(backend_api, paging_while_adding_has_no_duplicates) {
    env e;
    env_open(&e);
    i64 made[5], ids[32], added = 0;

    /* items/mine, newest first: a new item lands before the cursor. */
    for (int i = 0; i < 5; ++i)
        made[i] = new_item(&e, false);
    u32 n = page_all(&e, "items/mine", "items", "id", ids, add_mine, &added);
    EXPECT_EQ(n, 5u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (int i = 0; i < 5; ++i)
        EXPECT_TRUE(has(ids, n, made[i]));
    EXPECT_FALSE(has(ids, n, added));

    /* items?sort=top: a new best-rated item lands before the cursor. */
    for (int i = 0; i < 5; ++i) {
        made[i] = new_item(&e, true);
        rate(&e, made[i], i + 1);
    }
    n = page_all(&e, "items?type=pf.level&sort=top", "items", "id", ids, add_top, &added);
    EXPECT_EQ(n, 5u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (int i = 0; i < 5; ++i)
        EXPECT_TRUE(has(ids, n, made[i]));
    EXPECT_EQ(ids[0], made[4]); /* best first */

    /* A leaderboard: a new top score pushes every rank down by one. */
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(de_backend_leaderboards_submit(e.lb, "alpha", "weekly", 0, 5000 + i, 10 * (i + 1)),
                  DE_OK);
    n = page_all(&e, "leaderboards/weekly", "entries", "account_id", ids, add_leader, NULL);
    EXPECT_EQ(n, 5u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (int i = 0; i < 5; ++i)
        EXPECT_TRUE(has(ids, n, 5000 + i));
    env_close(&e);
}

/* ---------- DBE-R28.AC1: the remaining list routes ---------- */

static void add_version(env *e, void *user) {
    char path[64];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)*(i64 *)user);
    ASSERT_EQ(req(e, 0, "POST", path, "{\"data\":\"YmJi\",\"changelog\":\"late\"}"), 201);
}

static void put_save(env *e, int slot, int base_version) {
    char path[32], body[96];
    snprintf(path, sizeof path, "saves/%d", slot);
    snprintf(body, sizeof body,
             "{\"schema\":\"pf.save.1\",\"base_version\":%d,\"data\":\"YWFh\"}", base_version);
    ASSERT_EQ(req(e, 0, "PUT", path, body), 200);
}

/* A new slot, and slot 1 (already sent) written again: neither may repeat or skip a slot. */
static void add_save(env *e, void *user) {
    (void)user;
    put_save(e, 6, 0);
    put_save(e, 1, 1);
}

static void add_lobby(env *e, void *user) {
    ASSERT_EQ(req(e, 0, "POST", "lobbies", "{}"), 201);
    *(i64 *)user = at_int(e->r.body, "id");
}

/* Links a new device to player 0's account; returns the credential id. */
static i64 link_device(env *e, u8 seed_byte) {
    device d;
    device_make(&d, seed_byte);
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/alpha/auth/device/challenge", NULL, "{}", &e->r));
    char ch[64];
    at_str(e->r.body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, d.sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96], body[512];
    de__b64url_encode(d.pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(body, sizeof body,
             "{\"provider\":\"device\",\"public_key\":\"%s\",\"challenge\":\"%s\","
             "\"signature\":\"%s\"}",
             pk64, ch, sig64);
    ASSERT_TRUE(at_request(e->srv, "POST", "/v1/account/credentials", e->tok[0], body, &e->r));
    ASSERT_EQ(e->r.status, 201);
    return at_int(e->r.body, "id");
}

static void add_credential(env *e, void *user) {
    *(i64 *)user = link_device(e, 200);
}

static void add_tenant(env *e, void *user) {
    (void)user;
    ASSERT_EQ(apply_config(e, "tenant9", NULL), DE_OK);
}

TEST(backend_api, paging_remaining_lists_while_adding) {
    env e;
    env_open(&e);
    i64 made[5], ids[32], added = 0;
    char path[96];
    u32 n;

    /* items/{id}/versions, newest first: a new version lands before the cursor. */
    const i64 item = new_item(&e, true); /* v1 */
    for (int i = 0; i < 4; ++i) {
        snprintf(path, sizeof path, "items/%lld/versions", (long long)item);
        ASSERT_EQ(req(&e, 0, "POST", path, "{\"data\":\"YWFh\",\"changelog\":\"more\"}"), 201);
    }
    snprintf(path, sizeof path, "items/%lld/versions", (long long)item);
    i64 vitem = item;
    n = page_all(&e, path, "versions", "version", ids, add_version, &vitem);
    EXPECT_EQ(n, 5u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (i64 v = 1; v <= 5; ++v)
        EXPECT_TRUE(has(ids, n, v));
    EXPECT_FALSE(has(ids, n, 6));
    EXPECT_EQ(ids[0], 5);

    /* saves, oldest first: a new slot is reached, and a slot written again does not move. */
    for (int i = 1; i <= 5; ++i)
        put_save(&e, i, 0);
    n = page_all(&e, "saves", "slots", "slot", ids, add_save, NULL);
    EXPECT_EQ(n, 6u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (i64 v = 1; v <= 6; ++v)
        EXPECT_TRUE(has(ids, n, v));

    /* lobbies/mine, newest first: a new lobby lands before the cursor. */
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(req(&e, 0, "POST", "lobbies", "{}"), 201);
        made[i] = at_int(e.r.body, "id");
    }
    n = page_all(&e, "lobbies/mine", "lobbies", "id", ids, add_lobby, &added);
    EXPECT_EQ(n, 5u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (int i = 0; i < 5; ++i)
        EXPECT_TRUE(has(ids, n, made[i]));
    EXPECT_FALSE(has(ids, n, added));

    /* account credentials, oldest first: the sign-in device plus four linked ones. */
    for (int i = 0; i < 4; ++i)
        made[i] = link_device(&e, (u8)(100 + i));
    n = page_all_at(&e, "/v1/account/", 0, "credentials", "credentials", "id", ids, add_credential,
                    &added);
    EXPECT_EQ(n, 6u);
    EXPECT_TRUE(no_duplicates(ids, n));
    for (int i = 0; i < 4; ++i)
        EXPECT_TRUE(has(ids, n, made[i]));
    EXPECT_TRUE(has(ids, n, added));

    /* The admin tenant list, in the order tenants were added. */
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.acc[0]), DE_OK);
    ASSERT_EQ(apply_config(&e, "tenant1", NULL), DE_OK);
    ASSERT_EQ(apply_config(&e, "tenant2", NULL), DE_OK);
    ASSERT_EQ(apply_config(&e, "tenant3", NULL), DE_OK);
    ASSERT_EQ(apply_config(&e, "tenant4", NULL), DE_OK);
    u32 count = 0;
    char next[128] = "";
    i64 seen[16];
    for (u32 page = 0; page < 10; ++page) {
        if (page == 0)
            snprintf(path, sizeof path, "/v1/_admin/tenants?limit=2");
        else
            snprintf(path, sizeof path, "/v1/_admin/tenants?limit=2&cursor=%s", next);
        ASSERT_TRUE(at_request(e.srv, "GET", path, e.tok[0], NULL, &e.r));
        ASSERT_EQ(e.r.status, 200);
        read_page(&e.r, "tenants", "id", seen, &count, next, sizeof next); /* ids: count rows */
        if (page == 0)
            add_tenant(&e, NULL);
        if (!next[0])
            break;
    }
    EXPECT_EQ(count, 6u); /* alpha, tenant1..4 and the one added after page 1 */
    env_close(&e);
}

TEST(backend_api, empty_ratings_page_reports_average_and_count) {
    env e;
    env_open(&e);
    const i64 id = new_item(&e, true);
    char path[96];
    snprintf(path, sizeof path, "items/%lld/ratings", (long long)id);
    ASSERT_EQ(req(&e, 0, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "count"), 0);
    rate(&e, id, 4);
    ASSERT_EQ(req(&e, 0, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(e.r.body, "count"), 1);
    char next[128] = "";
    i64 ids[4];
    u32 count = 0;
    read_page(&e.r, "ratings", "account_id", ids, &count, next, sizeof next);
    EXPECT_EQ(count, 1u);
    /* A cursor past the last rating gives an empty page that still has the average. */
    snprintf(path, sizeof path, "items/%lld/ratings?cursor=c1.0.0", (long long)id);
    ASSERT_EQ(req(&e, 0, "GET", path, NULL), 200);
    count = 0;
    read_page(&e.r, "ratings", "account_id", ids, &count, next, sizeof next);
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(at_int(e.r.body, "count"), 1);
    EXPECT_TRUE(strstr(e.r.body, "\"average\":4") != NULL);
    env_close(&e);
}
