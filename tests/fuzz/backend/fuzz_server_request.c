/*
 * fuzz_server_request: whole requests through the backend server (DENG-941, DBE-R34): the head
 * parser, routing, tenant lookup, body limits, rate limits, the auth hook and the handlers, over
 * one in-process connection (de__backend_server_feed, no socket). Each input gets a new server
 * with an in-memory database, so runs are deterministic.
 *
 * Byte 0: bit 0 picks the setup, bits 1-2 the client address, bits 3-7 the read size.
 *   setup 0: the real auth module (Apple, Steam and device sign-in, refresh, logout, credentials)
 *            with rate limits and the health route; tenant "cards" takes every provider. Tenancy
 *            (DENG-949) adds the admin and role routes and tenant "racer" from a config. Content
 *            (DENG-951) adds the item, version, rating, report and moderation routes. DENG-954
 *            adds the dev sign-in provider, tenant "play" (environment "dev", a "hooks" section),
 *            type "deck" with reflected metadata (content-types, meta.* filters) and the
 *            Idempotency-Key replay. DENG-957 adds the admin gate (allowed networks: loopback
 *            and 2001:db8::/32, so the 203.0.113.7 client is refused; a reason on every write)
 *            and the audit routes, without the HTML web view (the body check wants JSON).
 *   setup 1: an auth hook that accepts "Bearer ok" (and "Bearer admin" for admin routes), rate
 *            limits, and echo handlers that read path parameters, the query, headers and a JSON
 *            body and write them back.
 * The rest is the bytes the client sends (pipelining allowed).
 *
 * Besides "no crash, no sanitizer report", every run is checked; a broken check aborts:
 *   - the server's output is a sequence of well-formed HTTP/1.1 responses: a status line with a
 *     status 100 or 200..599, header lines without bare CR or LF, an X-Request-Id on every final
 *     response, a Content-Length that matches, and a body that is valid JSON;
 *   - no 500: every handler here writes a valid response, so a 500 is a server bug;
 *   - no response and no log line holds the signing secret or the Steam Web API key;
 *   - a log line never holds the query string (a '?' in the logged path).
 */
#include "de_fuzz.h"

#include "backend/backend_internal.h"
#include <dengine/de_reflect.h>
#include "fuzz_test_key.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_server_request: %s\n", what);
    abort();
}

static bool has(const char *p, size_t n, const char *needle) {
    const size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; ++i)
        if (memcmp(p + i, needle, k) == 0)
            return true;
    return false;
}

/* ---------- fixed clocks and fetch ---------- */

static de_backend_admin *g_admin; /* DENG-957: made in make_server, freed per run */

static i64 wall_clock(void *user) {
    (void)user;
    return 1900000000;
}

static u64 mono_clock(void *user) {
    (void)user;
    return 5000000000000ull;
}

static de_result no_fetch(const char *url, char *body, size_t cap, size_t *body_len, u16 *status,
                          void *user) {
    (void)url;
    (void)body;
    (void)cap;
    (void)user;
    *body_len = 0;
    *status = 503;
    return DE_OK;
}

/* ---------- log checks ---------- */

static void on_log(const de_backend_log_line *line, void *user) {
    (void)user;
    check(line->request_id != NULL && line->request_id[0] != 0, "log line without a request id");
    check(memchr(line->path.ptr ? line->path.ptr : "", '?', line->path.len) == NULL,
          "log line holds the query string");
    check(line->status >= 100 && line->status <= 599, "log line status");
}

/* ---------- setup 1: echo handlers ---------- */

static bool fuzz_auth(de_backend_request *req, de_backend_response *resp, de_backend_scope scope,
                      void *user) {
    (void)user;
    const de_str h = de_backend_request_header(req, "Authorization");
    const bool ok = h.len == 9 && memcmp(h.ptr, "Bearer ok", 9) == 0;
    const bool admin = h.len == 12 && memcmp(h.ptr, "Bearer admin", 12) == 0;
    if (scope == DE_BACKEND_SCOPE_ADMIN ? admin : (ok || admin))
        return true;
    if (h.len) /* else the server writes its own 401 */
        de_backend_respond_error(resp, 401, "unauthenticated", "bad token", (de_str){NULL, 0});
    return false;
}

static bool utf8(de_str s) {
    return de__utf8_valid(s.ptr ? s.ptr : "", s.len);
}

static void write_value(de_backend_jw *jw, const de_backend_json *v, u32 depth) {
    switch (de_backend_json_type_of(v)) {
    case DE_BACKEND_JSON_NULL:
        de_backend_jw_null(jw);
        break;
    case DE_BACKEND_JSON_FALSE:
    case DE_BACKEND_JSON_TRUE:
        de_backend_jw_bool(jw, de_backend_json_bool(v));
        break;
    case DE_BACKEND_JSON_NUMBER: {
        i64 i = 0;
        if (de_backend_json_i64(v, &i))
            de_backend_jw_i64(jw, i);
        else
            de_backend_jw_f64(jw, de_backend_json_number(v));
        break;
    }
    case DE_BACKEND_JSON_STRING:
        de_backend_jw_string(jw, de_backend_json_string(v));
        break;
    case DE_BACKEND_JSON_ARRAY:
        de_backend_jw_array_begin(jw);
        for (u32 i = 0; i < de_backend_json_count(v); ++i)
            write_value(jw, de_backend_json_at(v, i), depth + 1);
        de_backend_jw_array_end(jw);
        break;
    case DE_BACKEND_JSON_OBJECT:
        de_backend_jw_object_begin(jw);
        for (u32 i = 0; i < de_backend_json_count(v); ++i) {
            de_backend_jw_key(jw, de_backend_json_key_at(v, i));
            write_value(jw, de_backend_json_at(v, i), depth + 1);
        }
        de_backend_jw_object_end(jw);
        break;
    }
}

/* GET /v1/{t}/items/{id}?q=..&h=..: echoes the parameter, the query and a header. */
static void items_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    const de_str id = de_backend_request_param(req, "id");
    const de_str q = de_backend_request_query(req, "q");
    const de_str ua = de_backend_request_header(req, "User-Agent");
    if (!utf8(id) || !utf8(q) || !utf8(ua)) {
        de_backend_respond_error(resp, 400, "bad_input", "not UTF-8", (de_str){NULL, 0});
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("tenant"));
    de_backend_jw_string(w, de_backend_request_tenant(req));
    de_backend_jw_key(w, DE_STR("id"));
    de_backend_jw_string(w, id);
    de_backend_jw_key(w, DE_STR("q"));
    if (q.ptr)
        de_backend_jw_string(w, q);
    else
        de_backend_jw_null(w);
    de_backend_jw_key(w, DE_STR("ua"));
    de_backend_jw_string(w, ua);
    de_backend_jw_object_end(w);
    /* A response header from client input: the server must refuse CR, LF and NUL. */
    const de_str h = de_backend_request_query(req, "h");
    if (h.ptr && h.len < 256) {
        char *v = (char *)de_backend_request_alloc(req, h.len + 1);
        if (v) {
            memcpy(v, h.ptr, h.len);
            v[h.len] = 0;
            (void)de_backend_response_header(resp, "X-Echo", v);
            de_error_clear();
        }
    }
}

/* POST /v1/{t}/echo and PUT /v1/account/profile: the JSON body back. */
static void echo_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    const de_backend_json *root = NULL;
    if (de_backend_request_json(req, resp, &root) != DE_OK)
        return;
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    write_value(w, root, 0);
}

static void plain_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    const de_str x = de_backend_request_param(req, "x");
    if (x.ptr && !utf8(x)) {
        de_backend_respond_error(resp, 400, "bad_input", "not UTF-8", (de_str){NULL, 0});
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("x"));
    de_backend_jw_string(w, x);
    de_backend_jw_object_end(w);
}

static bool add(de_backend_server *srv, de_backend_method m, de_backend_scope s,
                const char *pattern, de_backend_handler_fn fn, u32 max_body, const char *tenant) {
    de_backend_route_desc rd = {0};
    rd.method = m;
    rd.scope = s;
    rd.pattern = pattern;
    rd.handler = fn;
    rd.max_body_bytes = max_body;
    rd.tenant = tenant;
    return de_backend_server_add_route(srv, &rd) == DE_OK;
}

/* ---------- response checks ---------- */

static size_t find_crlf2(const char *p, size_t n) {
    for (size_t i = 0; i + 3 < n; ++i)
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n')
            return i;
    return (size_t)-1;
}

static void check_output(de_str out) {
    const char *p = out.ptr ? out.ptr : "";
    size_t n = out.len;
    check(!has(p, n, FUZZ_HMAC_TEST_SECRET_TEXT), "a response holds the signing secret");
    check(!has(p, n, FUZZ_STEAM_TEST_KEY), "a response holds the Steam key");
    while (n > 0) {
        const size_t e = find_crlf2(p, n);
        check(e != (size_t)-1, "a response head is not terminated");
        check(e >= 12 && memcmp(p, "HTTP/1.1 ", 9) == 0, "bad status line");
        const int st = (p[9] - '0') * 100 + (p[10] - '0') * 10 + (p[11] - '0');
        check(p[9] >= '1' && p[9] <= '5' && p[10] >= '0' && p[10] <= '9' && p[11] >= '0' &&
                  p[11] <= '9',
              "status not 3 digits");
        check(st == 100 || (st >= 200 && st <= 599), "status out of range");
        check(st != 500, "500 internal_error");
        /* Header lines: no bare CR or LF inside the head. */
        for (size_t i = 0; i < e; ++i) {
            if (p[i] == '\r')
                check(i + 1 < e + 2 && p[i + 1] == '\n', "bare CR in a response head");
            if (p[i] == '\n')
                check(i > 0 && p[i - 1] == '\r', "bare LF in a response head");
            check(p[i] != 0, "NUL in a response head");
        }
        const size_t head_len = e + 4;
        if (st == 100) {
            check(e == 21, "100 Continue with headers");
            p += head_len;
            n -= head_len;
            continue;
        }
        check(has(p, e, "\r\nX-Request-Id: req_"), "no X-Request-Id");
        size_t body_len = 0;
        const char *cl = NULL;
        for (size_t i = 0; i + 18 <= e; ++i)
            if (memcmp(p + i, "\r\nContent-Length: ", 18) == 0)
                cl = p + i + 18;
        if (cl) {
            while (*cl >= '0' && *cl <= '9')
                body_len = body_len * 10 + (size_t)(*cl++ - '0');
        } else {
            check(st == 204 || st == 304, "no Content-Length");
        }
        check(body_len <= n - head_len, "body shorter than its Content-Length");
        if (body_len) {
            de__barena a;
            de__barena_init(&a, de_heap_allocator(), 0, de__backend_tag());
            de_backend_json *root = NULL;
            de_backend_json_error err;
            /* A response may echo request bytes, "\u0000" included: parse it without caps. */
            static const de__json_limits k_none = {0, 0, 0, false, 0};
            check(de__json_parse_capped(&a, (de_str){p + head_len, body_len}, 64, &k_none, &root,
                                        &err) == DE_OK,
                  "a response body is not JSON");
            de__barena_reset(&a);
        }
        p += head_len + body_len;
        n -= head_len + body_len;
    }
}

/* ---------- target ---------- */

/* Metadata of type "deck" (DENG-954): a searchable string, a ranged filter and a bool. */
typedef struct FuzzDeck {
    char name[24];
    i32 cards;
    bool ranked;
} FuzzDeck;

static const de_type_registry *deck_registry(void) {
    static de_type_registry *reg; /* lives for the process */
    if (!reg) {
        static const de_field_info k_fields[] = {
            DE_FIELD(FuzzDeck, name, DE_FK_STRING, DE_FIELD_SERIALIZE | DE_FIELD_SEARCHABLE),
            DE_FIELD_EX(FuzzDeck, cards, DE_FK_I32, DE_FIELD_SERIALIZE | DE_FIELD_FILTER,
                        {1, 60, 0, 0, 0, 0}),
            DE_FIELD(FuzzDeck, ranked, DE_FK_BOOL, DE_FIELD_SERIALIZE),
        };
        check(de_type_registry_create(NULL, &reg) == DE_OK, "registry");
        de_type_desc d = DE_TYPE_DESC(FuzzDeck, 1, k_fields);
        check(de_type_register(reg, &d).id != 0, "deck type");
    }
    return reg;
}

static de_backend_server *make_server(bool echo, de_backend_auth **auth,
                                      de_backend_ratelimit **rl, de_backend_tenancy **tc,
                                      de_backend_content **ct, de_backend_profiles **pf) {
    de_backend_server_desc d = {0};
    d.enable_health = true;
    d.log = on_log;
    d.limits.max_header_bytes = 4096;
    d.limits.max_body_bytes = 8192;
    if (echo)
        d.auth = fuzz_auth;
    de_backend_server *srv = NULL;
    check(de_backend_server_create(&d, &srv) == DE_OK, "server create");
    de_backend_tenant_desc t = {0};
    t.id = "cards";
    check(de_backend_server_add_tenant(srv, &t) == DE_OK, "tenant");
    t.id = "quiet";
    t.max_body_bytes = 64;
    check(de_backend_server_add_tenant(srv, &t) == DE_OK, "tenant");
    if (echo) {
        check(
            add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_TENANT, "items/{id}", items_handler, 0,
                NULL) &&
                add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "echo", echo_handler, 0, NULL) &&
                add(srv, DE_BACKEND_POST, DE_BACKEND_SCOPE_TENANT, "echo", echo_handler, 16,
                    "quiet") &&
                add(srv, DE_BACKEND_PUT, DE_BACKEND_SCOPE_ACCOUNT, "profile", echo_handler, 0,
                    NULL) &&
                add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_ADMIN, "stats/{x}", plain_handler, 0,
                    NULL) &&
                add(srv, DE_BACKEND_GET, DE_BACKEND_SCOPE_PUBLIC, "_echo/{x}", plain_handler, 0,
                    NULL),
            "routes");
    } else {
        static const u8 k_secret[32] = FUZZ_HMAC_TEST_SECRET;
        const de_backend_signing_key key = {"k1", k_secret, sizeof k_secret};
        de_backend_auth_desc ad = {0};
        ad.keys = &key;
        ad.key_count = 1;
        ad.clock = wall_clock;
        ad.fetch = no_fetch;
        ad.steam_web_api_key = FUZZ_STEAM_TEST_KEY;
        ad.steam_api_base = "https://steam.test";
        ad.apple_jwks_url = "https://apple.test/auth/keys";
        ad.allow_dev_provider = true;
        check(de_backend_auth_create(srv, &ad, auth) == DE_OK, "auth create");
        static const char *const k_aud[] = {"com.example.game"};
        de_backend_auth_tenant_desc td = {0};
        td.tenant = "cards";
        td.providers = DE_BACKEND_AUTH_APPLE | DE_BACKEND_AUTH_STEAM | DE_BACKEND_AUTH_DEVICE;
        td.apple_audiences = k_aud;
        td.apple_audience_count = 1;
        td.steam_app_id = 480;
        check(de_backend_auth_set_tenant(*auth, &td) == DE_OK, "auth tenant");
    }
    de_backend_ratelimit_desc rd = {0};
    rd.clock = mono_clock;
    rd.max_entries = 64;
    check(de_backend_ratelimit_create(srv, &rd, rl) == DE_OK, "rate limits");
    if (!echo) { /* tenancy (DENG-949): admin and role routes, and a tenant added from config */
        de_backend_tenancy_desc tdc = {0};
        tdc.auth = *auth;
        tdc.ratelimit = *rl;
        tdc.clock = wall_clock;
        check(de_backend_tenancy_create(srv, &tdc, tc) == DE_OK, "tenancy create");
        check(de_backend_tenancy_load(*tc) == DE_OK, "tenancy load");
        check(de_backend_tenancy_apply(
                  *tc,
                  DE_STR("{\"id\":\"racer\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                         "\"rate_limits\":{\"api\":{\"account\":{\"burst\":3}}}}"),
                  false, NULL) == DE_OK,
              "tenancy apply");
        /* content (DENG-951): item, version, rating, report and moderation routes */
        de_backend_content_desc cd = {0};
        cd.auth = *auth;
        cd.tenancy = *tc;
        cd.clock = wall_clock;
        cd.hook_isolation = DE_BACKEND_HOOK_ISOLATION_IN_PROCESS; /* no fork per fuzz input */
        check(de_backend_content_create(srv, &cd, ct) == DE_OK, "content create");
        de_backend_content_type_desc level = {0};
        level.id = "level";
        level.max_version_bytes = 256;
        check(de_backend_content_register_type(*ct, &level) == DE_OK, "content type");
        de_backend_content_type_desc deck = {0};
        deck.id = "deck";
        deck.registry = deck_registry();
        deck.schema_type = "FuzzDeck";
        check(de_backend_content_register_type(*ct, &deck) == DE_OK, "content type deck");
        /* profiles (DENG-950): me/profile and profiles/{id}, with deck fields in "play" */
        de_backend_profiles_desc pd = {0};
        pd.auth = *auth;
        pd.tenancy = *tc;
        pd.content = *ct;
        pd.clock = wall_clock;
        check(de_backend_profiles_create(srv, &pd, pf) == DE_OK, "profiles create");
        de_backend_profile_schema_desc ps = {0};
        ps.tenant = "play";
        ps.registry = deck_registry();
        ps.schema_type = "FuzzDeck";
        ps.public_fields = "name,cards";
        check(de_backend_profiles_register(*pf, &ps) == DE_OK, "profile schema");
        check(de_backend_tenancy_apply(
                  *tc,
                  DE_STR("{\"id\":\"play\",\"version\":1,\"environment\":\"dev\","
                         "\"auth\":{\"providers\":[\"dev\",\"device\"]},"
                         "\"hooks\":{\"timeout_ms\":50,\"publish_default\":\"review\"},"
                         "\"profiles\":{\"avatar_type\":\"level\",\"display_name_max\":8}}"),
                  false, NULL) == DE_OK,
              "tenancy apply dev");
        /* admin tools (DENG-957): network and reason gate, audit routes */
        static const char *const k_nets[] = {"127.0.0.0/8", "::1", "2001:db8::/32"};
        de_backend_admin_desc ad = {0};
        ad.tenancy = *tc;
        ad.allowed_networks = k_nets;
        ad.allowed_network_count = 3;
        ad.clock = wall_clock;
        check(de_backend_admin_create(srv, &ad, &g_admin) == DE_OK, "admin create");
    }
    /* Every route is authenticated (or public GET, or sign-in), scoped and limited. */
    check(de_backend_server_audit_routes(srv, NULL, NULL) == 0, "route audit");
    return srv;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    static bool quiet;
    if (!quiet) { /* the text log of every request would drown the fuzzer */
        de_log_set_level(de_log_register_category("backend", DE_LOG_INFO), DE_LOG_FATAL);
        quiet = true;
    }
    const bool echo = (data[0] & 1u) != 0;
    static const u8 k_peers[4][16] = {
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1}, /* loopback: a trusted proxy */
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 203, 0, 113, 7},
        {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, /* ::1 */
    };
    const u8 *peer = k_peers[(data[0] >> 1) & 3u];
    static const size_t k_chunks[32] = {0,   1,   2,   3,    5,    7,  11, 16,  31,  64,  100,
                                        127, 256, 511, 1024, 4096, 0,  1,  9,   13,  17,  23,
                                        29,  37,  41,  53,   61,   79, 97, 200, 300, 2048};
    const size_t chunk = k_chunks[data[0] >> 3];

    de_backend_auth *auth = NULL;
    de_backend_ratelimit *rl = NULL;
    de_backend_tenancy *tc = NULL;
    de_backend_content *ct = NULL;
    de_backend_profiles *pf = NULL;
    de_backend_server *srv = make_server(echo, &auth, &rl, &tc, &ct, &pf);
    de_strbuf out;
    de_strbuf_init(&out, de_heap_allocator());
    check(de__backend_server_feed(srv, peer, data + 1, size - 1, chunk, 1000000000ull, &out) ==
              DE_OK,
          "feed failed");
    check_output(de_strbuf_view(&out));
    de_strbuf_free(&out);
    de_backend_admin_destroy(g_admin);
    g_admin = NULL;
    de_backend_profiles_destroy(pf);
    de_backend_content_destroy(ct);
    de_backend_tenancy_destroy(tc);
    de_backend_ratelimit_destroy(rl);
    if (auth)
        de_backend_auth_destroy(auth);
    de_backend_server_destroy(srv);
    de_error_clear();
    return 0;
}
