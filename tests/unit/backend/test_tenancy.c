/* de_backend multi-tenancy over a loopback socket (DENG-949, Disegno DBE-R10, DBE-R11, DBE-R12,
 * DBE-R41). Sign-ins use the device provider (Monocypher keys); the clock is fixed. The admin CLI
 * runs in-process with an in-memory file table and a send function that goes through the socket.
 *
 * DBE-R10.AC1 cross_tenant_routes_*, cross_tenant_random_*   DBE-R10.AC2 token_of_other_tenant_*
 * DBE-R10.AC3 role_grant_hides_other_tenants
 * DBE-R11.AC1 add_tenant_while_serving   DBE-R11.AC2 invalid_config_*   DBE-R11.AC3 remove_tenant_*
 * DBE-R12.AC2 role_scoped_to_tenant      DBE-R12.AC3 tenant_admin_is_not_operator
 * DBE-R41 remove_tenant_exports_then_purges
 * DENG-957: DBE-R36.AC1 network_not_allowed_is_refused   DBE-R36.AC2 every_write_needs_reason_*
 * DBE-R37.AC1 tampering_breaks_the_chain   DBE-R37.AC2 tenant_admin_reads_only_own_records
 * DBE-R37 retention prune_keeps_chain_verifiable */
#define _CRT_SECURE_NO_WARNINGS /* strncat (bounded) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#define T0 1700000100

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

static const u8 k_secret[32] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 11, 12, 13, 14, 15, 16,
                                17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

/* ---------- an in-memory file table for the CLI ---------- */

#define FILES_MAX 8

typedef struct mem_file {
    char name[64];
    char *data;
    size_t len;
} mem_file;

typedef struct env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    bt_resp r;
    mem_file files[FILES_MAX];
    char out[8192];
    char err[8192];
    char op_token[512]; /* an operator's access token (signed in to alpha) */
    i64 op_account;
} env;

static void file_put(env *e, const char *name, const char *data, size_t len) {
    for (u32 i = 0; i < FILES_MAX; ++i) {
        mem_file *f = &e->files[i];
        if (f->name[0] == 0 || strcmp(f->name, name) == 0) {
            free(f->data);
            snprintf(f->name, sizeof f->name, "%s", name);
            f->data = (char *)malloc(len + 1);
            ASSERT_TRUE(f->data != NULL);
            memcpy(f->data, data, len);
            f->data[len] = 0;
            f->len = len;
            return;
        }
    }
    ASSERT_TRUE(false);
}

static const mem_file *file_get(const env *e, const char *name) {
    for (u32 i = 0; i < FILES_MAX; ++i)
        if (e->files[i].name[0] && strcmp(e->files[i].name, name) == 0)
            return &e->files[i];
    return NULL;
}

static de_result cli_send(void *user, const char *method, const char *path, const char *token,
                          de_str body, u16 *status, char *reply, size_t cap, size_t *reply_len) {
    env *e = (env *)user;
    char *json = NULL;
    if (body.len) {
        json = (char *)malloc(body.len + 1);
        if (!json)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "cli_send");
        memcpy(json, body.ptr, body.len);
        json[body.len] = 0;
    }
    bt_resp r;
    const bool ok = at_request(e->srv, method, path, token, json, &r);
    free(json);
    if (!ok)
        return DE_FAIL(DE_ERR_NETWORK, "cli_send: no reply");
    *status = (u16)r.status;
    *reply_len = r.body_len;
    memcpy(reply, r.body, r.body_len < cap ? r.body_len : cap);
    return DE_OK;
}

static de_result cli_read(void *user, const char *path, char **data, size_t *len) {
    const mem_file *f = file_get((env *)user, path);
    if (!f)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no file %s", path);
    *data = (char *)malloc(f->len + 1);
    if (!*data)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "cli_read");
    memcpy(*data, f->data, f->len);
    *len = f->len;
    return DE_OK;
}

static void cli_free(void *user, char *data, size_t len) {
    (void)user, (void)len;
    free(data);
}

static de_result cli_write(void *user, const char *path, de_str data) {
    file_put((env *)user, path, data.ptr, data.len);
    return DE_OK;
}

static void cli_out(void *user, const char *text) {
    env *e = (env *)user;
    strncat(e->out, text, sizeof e->out - strlen(e->out) - 1);
}

static void cli_err(void *user, const char *text) {
    env *e = (env *)user;
    strncat(e->err, text, sizeof e->err - strlen(e->err) - 1);
}

/* Runs `de-backend-admin <args...> --reason test` (NULL-terminated) as the operator. Every change
 * needs a reason (DENG-957, DBE-R36); reads ignore it. */
static int cli(env *e, const char *a1, const char *a2, const char *a3, const char *a4,
               const char *a5) {
    const char *argv[9] = {"de-backend-admin", a1, a2, a3, a4, a5, NULL, NULL, NULL};
    int argc = 1;
    while (argc < 6 && argv[argc])
        ++argc;
    argv[argc++] = "--reason";
    argv[argc++] = "test";
    e->out[0] = e->err[0] = 0;
    de_backend_admin_io io = {0};
    io.send = cli_send;
    io.read_file = cli_read;
    io.free_file = cli_free;
    io.write_file = cli_write;
    io.out = cli_out;
    io.err = cli_err;
    io.token = e->op_token;
    io.user = e;
    return de_backend_admin_run(argc, argv, &io);
}

/* ---------- a game module with tenant data ("notes") ---------- */

static void notes_post(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_principal p;
    ASSERT_TRUE(de_backend_auth_principal(req, &p));
    const de_backend_json *j = NULL;
    if (de_backend_request_json(req, resp, &j) != DE_OK)
        return;
    const de_str text = de_backend_json_string(de_backend_json_get(j, "text"));
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_request_prepare(
                  req, "INSERT INTO notes(tenant, account_id, text) VALUES(?1, ?2, ?3)", &st),
              DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_bind_i64(st, 2, p.account_id), DE_OK);
    ASSERT_EQ(de_backend_stmt_bind_text(st, 3, text), DE_OK);
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    de_backend_stmt_finalize(st);
    de_backend_respond_empty(resp, 204);
}

static void notes_get(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_request_prepare(
                  req, "SELECT account_id, text FROM notes WHERE tenant = ?1 ORDER BY rowid",
                  &st),
              DE_OK);
    de_backend_jw *jw = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("notes"));
    de_backend_jw_array_begin(jw);
    for (;;) {
        bool row = false;
        ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
        if (!row)
            break;
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("account_id"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
        de_backend_jw_key(jw, DE_STR("text"));
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
        de_backend_jw_object_end(jw);
    }
    de_backend_stmt_finalize(st);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
}

static void mod_action(de_backend_request *req, de_backend_response *resp, void *user) {
    if (!de_backend_tenancy_require_role((de_backend_tenancy *)user, req, resp,
                                         DE_BACKEND_ROLE_MODERATOR))
        return;
    de_backend_respond_json(resp, 200, DE_STR("{\"done\":true}"));
}

static de_result notes_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                              void *user) {
    (void)user;
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(db, "SELECT text FROM notes WHERE tenant = ?1 ORDER BY rowid",
                                     de_str_from_cstr(tenant), &st));
    de_backend_jw_array_begin(jw);
    de_result r = DE_OK;
    for (;;) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_string(jw, de_backend_stmt_column_text(st, 0));
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

static de_result notes_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(db, "DELETE FROM notes WHERE tenant = ?1",
                                     de_str_from_cstr(tenant), &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    return r;
}

/* Notes belong to the tenant, not to a player: nothing to export or delete per account. */
static de_result notes_account_export(de_backend_db *db, const char *tenant, i64 account,
                                      de_backend_jw *jw, void *user) {
    (void)db, (void)tenant, (void)account, (void)user;
    de_backend_jw_array_begin(jw);
    de_backend_jw_array_end(jw);
    return DE_OK;
}

static de_result notes_account_purge(de_backend_db *db, const char *tenant, i64 account,
                                     bool whole, void *user) {
    (void)db, (void)tenant, (void)account, (void)whole, (void)user;
    return DE_OK;
}

/* A module section: "game": {"motd": "..."}. */
static char g_motd[64];
static void game_validate(const char *tenant, const de_backend_json *v,
                          de_backend_config_errors *errs, void *user) {
    (void)tenant, (void)user;
    const de_backend_json *m = de_backend_json_get(v, "motd");
    if (!m || de_backend_json_string(m).len == 0)
        de_backend_config_error(errs, "game.motd", "must be a non-empty string");
}
static de_result game_apply(const char *tenant, const de_backend_json *v, void *user) {
    (void)tenant, (void)user;
    const de_str s = de_backend_json_string(de_backend_json_get(v, "motd"));
    snprintf(g_motd, sizeof g_motd, "%.*s", (int)s.len, s.ptr);
    return DE_OK;
}

/* ---------- devices ---------- */

typedef struct device {
    u8 sk[64];
    u8 pk[32];
} device;

static void device_make(device *d, u8 seed_byte) {
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d->sk, d->pk, seed);
}

/* Signs in to `tenant`; returns the status, the access token and the account id. */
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

static const char *code_of(const bt_resp *r, char *buf) {
    return at_str(r->body, "code", buf, 64);
}

/* ---------- the environment ---------- */

static void config_of(const char *id, char *out, size_t cap) {
    snprintf(out, cap,
             "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
             "\"game\":{\"motd\":\"hello %s\"}}",
             id, id);
}

static void apply_config(env *e, const char *id) {
    char cfg[256];
    config_of(id, cfg, sizeof cfg);
    ASSERT_EQ(de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, NULL), DE_OK);
}

static void env_build(env *e, const char *db_path) {
    g_now = T0;
    de_backend_server_desc d = {0};
    d.db_path = db_path;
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
    const de_backend_tenant_section_desc game = {"game", game_validate, game_apply, NULL, NULL};
    ASSERT_EQ(de_backend_tenancy_add_section(e->tc, &game), DE_OK);
    ASSERT_EQ(de_backend_db_exec(de_backend_server_db(e->srv),
                                 "CREATE TABLE IF NOT EXISTS notes(tenant TEXT NOT NULL,"
                                 " account_id INTEGER NOT NULL, text TEXT NOT NULL)"),
              DE_OK);
    const de_backend_tenant_data_desc notes = {
        .name = "notes",
        .export_fn = notes_export,
        .purge_fn = notes_purge,
        .account_export_fn = notes_account_export,
        .account_purge_fn = notes_account_purge,
    };
    ASSERT_EQ(de_backend_tenancy_add_data(e->tc, &notes), DE_OK);
    de_backend_route_desc r = {0};
    r.scope = DE_BACKEND_SCOPE_TENANT;
    r.method = DE_BACKEND_POST;
    r.pattern = "notes";
    r.handler = notes_post;
    ASSERT_EQ(de_backend_server_add_route(e->srv, &r), DE_OK);
    r.method = DE_BACKEND_GET;
    r.handler = notes_get;
    ASSERT_EQ(de_backend_server_add_route(e->srv, &r), DE_OK);
    r.method = DE_BACKEND_POST;
    r.pattern = "mod/{target}";
    r.handler = mod_action;
    r.user = e->tc;
    ASSERT_EQ(de_backend_server_add_route(e->srv, &r), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
}

/* alpha and beta, and an operator signed in to alpha. */
static void env_open(env *e) {
    memset(e, 0, sizeof *e);
    env_build(e, NULL);
    apply_config(e, "alpha");
    apply_config(e, "beta");
    device op;
    device_make(&op, 200);
    ASSERT_EQ(sign_in(e, "alpha", &op, e->op_token, &e->op_account), 200);
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e->srv), e->op_account),
              DE_OK);
}

static void env_teardown(env *e) {
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
    e->tc = NULL;
    e->auth = NULL;
    e->rl = NULL;
    e->srv = NULL;
}

static void env_close(env *e) {
    env_teardown(e);
    for (u32 i = 0; i < FILES_MAX; ++i)
        free(e->files[i].data);
    memset(e->files, 0, sizeof e->files);
}

static void post_note(env *e, const char *tenant, const char *token, const char *text) {
    char path[96], body[256];
    snprintf(path, sizeof path, "/v1/%s/notes", tenant);
    snprintf(body, sizeof body, "{\"text\":\"%s\"}", text);
    ASSERT_TRUE(at_request(e->srv, "POST", path, token, body, &e->r));
    ASSERT_EQ(e->r.status, 204);
}

static void get_notes(env *e, const char *tenant, const char *token) {
    char path[96];
    snprintf(path, sizeof path, "/v1/%s/notes", tenant);
    ASSERT_TRUE(at_request(e->srv, "GET", path, token, NULL, &e->r));
    ASSERT_EQ(e->r.status, 200);
}

/* ---------- DBE-R10: tenant isolation ---------- */

TEST(backend_tenancy, route_audit_clean) {
    env e;
    env_open(&e);
    EXPECT_EQ(de_backend_server_audit_routes(e.srv, NULL, NULL), 0u);
    env_close(&e);
}

/* Fills `{name}` segments with "1"/"moderator" so every route shape can be called. */
static void concrete_path(const char *tenant, const char *pattern, char *out, size_t cap) {
    size_t n = (size_t)snprintf(out, cap, "/v1/%s/", tenant);
    for (const char *p = pattern; *p && n + 16 < cap;) {
        if (*p == '{') {
            const char *end = strchr(p, '}');
            const bool role = strncmp(p, "{role}", 6) == 0;
            n += (size_t)snprintf(out + n, cap - n, "%s", role ? "moderator" : "1");
            p = end ? end + 1 : p + strlen(p);
        } else {
            out[n++] = *p++;
            out[n] = 0;
        }
    }
}

static const char *method_name(de_backend_method m) {
    static const char *const k[] = {"GET", "POST", "PUT", "PATCH", "DELETE"};
    return m < DE_BACKEND_METHOD_COUNT_ ? k[m] : "GET";
}

TEST(backend_tenancy, cross_tenant_routes_all_refused) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 1);
    char access[512], buf[64];
    ASSERT_EQ(sign_in(&e, "alpha", &d, access, NULL), 200);
    u32 checked = 0;
    for (u32 i = 0; i < de_backend_server_route_count(e.srv); ++i) {
        de_backend_route_info ri;
        ASSERT_EQ(de_backend_server_route_info(e.srv, i, &ri), DE_OK);
        if (ri.scope != DE_BACKEND_SCOPE_TENANT || ri.skip_auth)
            continue;
        char path[256];
        concrete_path("beta", ri.pattern, path, sizeof path);
        const bool body = ri.method != DE_BACKEND_GET && ri.method != DE_BACKEND_DELETE;
        ASSERT_TRUE(at_request(e.srv, method_name(ri.method), path, access,
                               body ? "{\"text\":\"x\"}" : NULL, &e.r));
        EXPECT_EQ(e.r.status, 403);
        EXPECT_STREQ(code_of(&e.r, buf), "tenant_mismatch");
        ++checked;
    }
    EXPECT_GE(checked, 6u); /* auth session/logout..., roles, notes, mod */
    /* Nothing was written to beta. */
    device d2;
    device_make(&d2, 2);
    char beta[512];
    ASSERT_EQ(sign_in(&e, "beta", &d2, beta, NULL), 200);
    get_notes(&e, "beta", beta);
    EXPECT_STREQ(e.r.body, "{\"notes\":[]}");
    env_close(&e);
}

TEST(backend_tenancy, cross_tenant_random_no_leak) {
    env e;
    env_open(&e);
    const char *const tenants[] = {"alpha", "beta"};
    enum { USERS = 4 };
    char tok[2][USERS][512];
    for (u32 t = 0; t < 2; ++t)
        for (u32 u = 0; u < USERS; ++u) {
            device d;
            device_make(&d, (u8)(10 + t * USERS + u));
            ASSERT_EQ(sign_in(&e, tenants[t], &d, tok[t][u], NULL), 200);
        }
    u32 seed = 12345u;
    u32 written[2] = {0, 0}, refused = 0;
    for (u32 i = 0; i < 200; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const u32 from = (seed >> 8) & 1u, to = (seed >> 9) & 1u, u = (seed >> 10) % USERS;
        char text[64], path[64], body[128];
        snprintf(text, sizeof text, "%s-secret-%u", tenants[from], i);
        snprintf(path, sizeof path, "/v1/%s/notes", tenants[to]);
        snprintf(body, sizeof body, "{\"text\":\"%s\"}", text);
        const bool get = (seed >> 12) & 1u;
        ASSERT_TRUE(at_request(e.srv, get ? "GET" : "POST", path, tok[from][u], get ? NULL : body,
                               &e.r));
        if (from != to) {
            EXPECT_EQ(e.r.status, 403);
            ++refused;
        } else if (!get) {
            EXPECT_EQ(e.r.status, 204);
            ++written[from];
        } else {
            EXPECT_EQ(e.r.status, 200);
        }
        /* A reply never holds the other tenant's marker. */
        char other[32];
        snprintf(other, sizeof other, "%s-secret-", tenants[1 - to]);
        EXPECT_TRUE(strstr(e.r.body, other) == NULL);
    }
    EXPECT_GT(refused, 0u);
    for (u32 t = 0; t < 2; ++t) {
        get_notes(&e, tenants[t], tok[t][0]);
        u32 count = 0;
        for (const char *p = e.r.body; (p = strstr(p, "-secret-")) != NULL; ++p)
            ++count;
        EXPECT_EQ(count, written[t]);
    }
    env_close(&e);
}

TEST(backend_tenancy, token_of_other_tenant_is_403) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 3);
    char access[512], buf[64];
    ASSERT_EQ(sign_in(&e, "alpha", &d, access, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "tenant_mismatch");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/roles/me", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"roles\":[\"player\"]") != NULL);
    /* An unknown tenant is 404, whatever the token. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/nosuch/roles/me", access, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    env_close(&e);
}

static void error_shape(const bt_resp *r, char *out, size_t cap) {
    char code[64], msg[128];
    at_str(r->body, "code", code, sizeof code);
    at_str(r->body, "message", msg, sizeof msg);
    snprintf(out, cap, "%d|%s|%s", r->status, code, msg);
}

TEST(backend_tenancy, role_grant_hides_other_tenants) {
    env e;
    env_open(&e);
    device admin, other;
    device_make(&admin, 4);
    device_make(&other, 5);
    char admin_tok[512];
    i64 admin_acc = 0, other_acc = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &admin, admin_tok, &admin_acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", admin_acc, DE_BACKEND_ROLE_ADMIN),
              DE_OK);
    ASSERT_EQ(sign_in(&e, "beta", &other, NULL, &other_acc), 200); /* beta only */
    char path[128], a[256], b[256];
    snprintf(path, sizeof path, "/v1/alpha/roles/%lld/moderator", (long long)other_acc);
    ASSERT_TRUE(at_request(e.srv, "PUT", path, admin_tok, NULL, &e.r));
    error_shape(&e.r, a, sizeof a);
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/alpha/roles/999999/moderator", admin_tok, NULL,
                           &e.r));
    error_shape(&e.r, b, sizeof b);
    EXPECT_STREQ(a, "404|account_not_found|no such account in this tenant");
    EXPECT_STREQ(a, b);
    /* The same through the admin routes. */
    snprintf(path, sizeof path, "/v1/_admin/tenants/alpha/roles/%lld/creator",
             (long long)other_acc);
    ASSERT_TRUE(at_request(e.srv, "PUT", path, e.op_token, NULL, &e.r));
    error_shape(&e.r, a, sizeof a);
    EXPECT_STREQ(a, b);
    env_close(&e);
}

/* ---------- DBE-R12: roles ---------- */

TEST(backend_tenancy, role_scoped_to_tenant) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 6);
    char ta[512], tb[512], buf[64];
    i64 acc = 0, acc_b = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &d, ta, &acc), 200);
    ASSERT_EQ(sign_in(&e, "beta", &d, tb, &acc_b), 200);
    EXPECT_EQ(acc, acc_b); /* one account, two tenants */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/alpha/mod/1", ta, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "role_required");
    EXPECT_TRUE(strstr(e.r.body, "\"role\":\"moderator\"") != NULL);
    /* The operator grants moderator in alpha through the CLI. */
    char acc_s[32];
    snprintf(acc_s, sizeof acc_s, "%lld", (long long)acc);
    EXPECT_EQ(cli(&e, "grant-role", "alpha", acc_s, "moderator", NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/alpha/mod/1", ta, "{}", &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/beta/mod/1", tb, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "role_required");
    bool has = true;
    ASSERT_EQ(de_backend_tenancy_has_role(e.tc, "beta", acc, DE_BACKEND_ROLE_MODERATOR, &has),
              DE_OK);
    EXPECT_FALSE(has);
    /* Admin holds every role; revoking takes it away. */
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/beta/mod/1", tb, "{}", &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_EQ(de_backend_tenancy_revoke_role(e.tc, "beta", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/beta/mod/1", tb, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_EQ(cli(&e, "revoke-role", "alpha", acc_s, "moderator", NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/alpha/mod/1", ta, "{}", &e.r));
    EXPECT_EQ(e.r.status, 403);
    /* A player cannot grant roles. */
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/alpha/roles/1/admin", ta, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    env_close(&e);
}

TEST(backend_tenancy, tenant_admin_is_not_operator) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 7);
    char tok[512], buf[64];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &d, tok, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "operator_required");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", NULL, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"alpha\"") && strstr(e.r.body, "\"beta\""));
    /* Operators are managed by operators; the last one stays. */
    char path[96];
    snprintf(path, sizeof path, "/v1/_admin/operators/%lld", (long long)acc);
    ASSERT_TRUE(at_request(e.srv, "PUT", path, e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 204);
    snprintf(path, sizeof path, "/v1/_admin/operators/%lld", (long long)e.op_account);
    ASSERT_TRUE(at_request(e.srv, "DELETE", path, e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_STREQ(code_of(&e.r, buf), "last_operator");
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/operators/999999", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    env_close(&e);
}

/* ---------- DBE-R11: tenant config and lifecycle ---------- */

TEST(backend_tenancy, add_tenant_while_serving) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 8);
    char tok[512];
    ASSERT_EQ(sign_in(&e, "alpha", &d, tok, NULL), 200);
    /* A request to alpha is half sent while two tenants are added. */
    bt_conn c;
    ASSERT_TRUE(bt_open(e.srv, &c));
    char head[1024];
    const char *body = "{\"text\":\"during-reconfig\"}";
    snprintf(head, sizeof head,
             "POST /v1/alpha/notes HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\n"
             "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
             tok, strlen(body));
    ASSERT_TRUE(bt_send_cstr(e.srv, &c, head));
    ASSERT_TRUE(bt_send(e.srv, &c, body, 5));
    char cfg[256];
    config_of("gamma", cfg, sizeof cfg);
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/gamma", e.op_token, cfg, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":true") != NULL);
    config_of("delta", cfg, sizeof cfg);
    file_put(&e, "delta.json", cfg, strlen(cfg));
    EXPECT_EQ(cli(&e, "validate", "delta.json", NULL, NULL, NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants/delta", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404); /* validate changed nothing */
    EXPECT_EQ(cli(&e, "apply", "delta.json", NULL, NULL, NULL), 0);
    /* alpha keeps serving between the changes. */
    get_notes(&e, "alpha", tok);
    ASSERT_TRUE(bt_send_cstr(e.srv, &c, body + 5));
    bt_resp r;
    ASSERT_TRUE(bt_read(e.srv, &c, &r, 2000));
    EXPECT_EQ(r.status, 204);
    bt_close(&c);
    get_notes(&e, "alpha", tok);
    EXPECT_TRUE(strstr(e.r.body, "during-reconfig") != NULL);
    /* The new tenants serve at once. */
    device d2;
    device_make(&d2, 9);
    char tg[512], td[512];
    EXPECT_EQ(sign_in(&e, "gamma", &d2, tg, NULL), 200);
    EXPECT_EQ(sign_in(&e, "delta", &d2, td, NULL), 200);
    get_notes(&e, "delta", td);
    EXPECT_STREQ(e.r.body, "{\"notes\":[]}");
    EXPECT_STREQ(g_motd, "hello delta");
    /* list and show through the CLI */
    EXPECT_EQ(cli(&e, "list", NULL, NULL, NULL, NULL), 0);
    EXPECT_TRUE(strstr(e.out, "gamma") && strstr(e.out, "delta"));
    EXPECT_EQ(cli(&e, "show", "delta", NULL, NULL, NULL), 0);
    EXPECT_TRUE(strstr(e.out, "hello delta") != NULL);
    env_close(&e);
}

TEST(backend_tenancy, config_update_and_rate_limits) {
    env e;
    env_open(&e);
    const char *cfg = "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                      "\"game\":{\"motd\":\"v2\"},"
                      "\"rate_limits\":{\"api\":{\"account\":{\"burst\":3}}}}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/alpha", e.op_token, cfg, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"created\":false") != NULL);
    EXPECT_STREQ(g_motd, "v2");
    de_backend_rate_config rc;
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "alpha", &rc), DE_OK);
    EXPECT_EQ(rc.rules[DE_BACKEND_CLASS_API][DE_BACKEND_RATE_ACCOUNT].burst, 3u);
    ASSERT_EQ(de_backend_ratelimit_effective(e.rl, "beta", &rc), DE_OK);
    EXPECT_EQ(rc.rules[DE_BACKEND_CLASS_API][DE_BACKEND_RATE_ACCOUNT].burst, 100000u);
    /* Above the ceiling (the deployment default) is refused as a config error. */
    const char *high = "{\"id\":\"beta\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                       "\"game\":{\"motd\":\"x\"},"
                       "\"rate_limits\":{\"api\":{\"account\":{\"burst\":200000}}}}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/beta", e.op_token, high, &e.r));
    EXPECT_EQ(e.r.status, 422);
    EXPECT_TRUE(strstr(e.r.body, "\"path\":\"rate_limits\"") != NULL);
    env_close(&e);
}

/* DBE-R30 (DENG-1149): "json_limits" sets a tenant's downward-only JSON caps; bad values are
 * config errors; leaving the key out clears them. */
static bool tenant_caps(de_backend_server *srv, const char *id, de_backend_json_caps *out) {
    for (u32 i = 0; i < de_backend_server_tenant_count(srv); ++i) {
        de_backend_tenant_info info;
        if (de_backend_server_tenant_info(srv, i, &info) == DE_OK && strcmp(info.id, id) == 0) {
            *out = info.json;
            return true;
        }
    }
    return false;
}

TEST(backend_tenancy, config_json_limits) {
    env e;
    env_open(&e);
    const char *cfg = "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                      "\"game\":{\"motd\":\"v2\"},\"json_limits\":{\"max_depth\":8,"
                      "\"max_values\":4294967295,\"max_members\":16}}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/alpha", e.op_token, cfg, &e.r));
    EXPECT_EQ(e.r.status, 200);
    de_backend_json_caps c;
    ASSERT_TRUE(tenant_caps(e.srv, "alpha", &c));
    EXPECT_EQ(c.max_depth, 8u);
    EXPECT_EQ(c.max_values, 0xffffffffu); /* kept as given; clamped per request */
    EXPECT_EQ(c.max_members, 16u);
    EXPECT_EQ(c.max_string_bytes, 0u);
    EXPECT_EQ(c.max_array_len, 0u);
    const char *bad = "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                      "\"game\":{\"motd\":\"v3\"},\"json_limits\":{\"max_depth\":257,"
                      "\"max_values\":0,\"max_array_len\":\"9\",\"colour\":1}}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/alpha", e.op_token, bad, &e.r));
    EXPECT_EQ(e.r.status, 422);
    const char *paths[] = {"json_limits.max_depth", "json_limits.max_values",
                           "json_limits.max_array_len", "json_limits.colour"};
    for (u32 i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        char pat[64];
        snprintf(pat, sizeof pat, "\"path\":\"%s\"", paths[i]);
        EXPECT_TRUE(strstr(e.r.body, pat) != NULL);
    }
    const char *notobj = "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                         "\"game\":{\"motd\":\"v3\"},\"json_limits\":5}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/alpha", e.op_token, notobj, &e.r));
    EXPECT_EQ(e.r.status, 422);
    EXPECT_TRUE(strstr(e.r.body, "\"path\":\"json_limits\"") != NULL);
    ASSERT_TRUE(tenant_caps(e.srv, "alpha", &c));
    EXPECT_EQ(c.max_depth, 8u); /* refused configs change nothing */
    const char *plain = "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                        "\"game\":{\"motd\":\"v4\"}}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/alpha", e.op_token, plain, &e.r));
    EXPECT_EQ(e.r.status, 200);
    ASSERT_TRUE(tenant_caps(e.srv, "alpha", &c));
    EXPECT_EQ(c.max_depth, 0u);
    EXPECT_EQ(c.max_values, 0u);
    env_close(&e);
}

TEST(backend_tenancy, invalid_config_refused_whole) {
    env e;
    env_open(&e);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants/beta", e.op_token, NULL, &e.r));
    ASSERT_EQ(e.r.status, 200);
    char before[4096];
    snprintf(before, sizeof before, "%s", e.r.body);
    const char *bad = "{\"id\":\"beta\",\"version\":2,\"max_body_bytes\":0,"
                      "\"auth\":{\"providers\":[\"device\",\"fax\"],\"colour\":1},"
                      "\"game\":{\"motd\":\"\"},\"surprise\":true}";
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/beta", e.op_token, bad, &e.r));
    EXPECT_EQ(e.r.status, 422);
    char buf[64];
    EXPECT_STREQ(code_of(&e.r, buf), "invalid_config");
    const char *paths[] = {"version", "max_body_bytes", "auth.providers[1]", "auth.colour",
                           "game.motd", "surprise"};
    for (u32 i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        char pat[64];
        snprintf(pat, sizeof pat, "\"path\":\"%s\"", paths[i]);
        EXPECT_TRUE(strstr(e.r.body, pat) != NULL);
    }
    /* Not JSON, and an id that does not match the path. */
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/beta", e.op_token, "{\"id\":", &e.r));
    EXPECT_EQ(e.r.status, 422);
    char cfg[256];
    config_of("alpha", cfg, sizeof cfg);
    ASSERT_TRUE(at_request(e.srv, "PUT", "/v1/_admin/tenants/beta", e.op_token, cfg, &e.r));
    EXPECT_EQ(e.r.status, 422);
    EXPECT_TRUE(strstr(e.r.body, "\"path\":\"id\"") != NULL);
    /* The CLI shows the same errors and exits 1. */
    file_put(&e, "bad.json", bad, strlen(bad));
    EXPECT_EQ(cli(&e, "apply", "bad.json", NULL, NULL, NULL), 1);
    EXPECT_TRUE(strstr(e.err, "422") && strstr(e.err, "auth.colour"));
    EXPECT_EQ(cli(&e, "validate", "bad.json", NULL, NULL, NULL), 1);
    EXPECT_EQ(cli(&e, "apply", "missing.json", NULL, NULL, NULL), 1);
    EXPECT_EQ(cli(&e, "frobnicate", NULL, NULL, NULL, NULL), 2);
    EXPECT_EQ(cli(&e, "show", "Bad Id", NULL, NULL, NULL), 2);
    /* Nothing changed. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants/beta", e.op_token, NULL, &e.r));
    EXPECT_STREQ(e.r.body, before);
    EXPECT_STREQ(g_motd, "hello beta");
    /* The API reports errors in the same shape. */
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    EXPECT_EQ(de_backend_tenancy_apply(e.tc, de_str_from_cstr(bad), false, jw), DE_ERR_PARSE);
    de_error_clear();
    de_str txt;
    ASSERT_EQ(de_backend_jw_text(jw, &txt), DE_OK);
    EXPECT_EQ(txt.ptr[0], '[');
    de_backend_jw_destroy(jw);
    env_close(&e);
}

TEST(backend_tenancy, suspend_and_resume) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 11);
    char tok[512], buf[64];
    ASSERT_EQ(sign_in(&e, "beta", &d, tok, NULL), 200);
    EXPECT_EQ(cli(&e, "suspend", "beta", NULL, NULL, NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 503);
    EXPECT_STREQ(code_of(&e.r, buf), "tenant_suspended");
    get_notes(&e, "alpha", e.op_token); /* alpha is untouched */
    EXPECT_EQ(cli(&e, "resume", "beta", NULL, NULL, NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    env_close(&e);
}

TEST(backend_tenancy, remove_tenant_exports_then_purges) {
    env e;
    env_open(&e);
    device d;
    device_make(&d, 12);
    char ta[512], tb[512], buf[64];
    i64 acc = 0, acc2 = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &d, ta, &acc), 200);
    ASSERT_EQ(sign_in(&e, "beta", &d, tb, NULL), 200);
    post_note(&e, "alpha", ta, "alpha-keep");
    post_note(&e, "beta", tb, "beta-gone");
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "beta", acc, DE_BACKEND_ROLE_CREATOR), DE_OK);
    /* Without an export the removal is refused. */
    ASSERT_TRUE(at_request(e.srv, "DELETE", "/v1/_admin/tenants/beta?confirm=abc", e.op_token,
                           NULL, &e.r));
    EXPECT_EQ(e.r.status, 409);
    EXPECT_STREQ(code_of(&e.r, buf), "confirmation_required");
    /* Export only first, then remove with the code. */
    EXPECT_EQ(cli(&e, "remove", "beta", "--export", "beta-export.json", NULL), 0);
    const mem_file *f = file_get(&e, "beta-export.json");
    ASSERT_TRUE(f != NULL);
    EXPECT_TRUE(strstr(f->data, "beta-gone") != NULL);
    EXPECT_TRUE(strstr(f->data, "\"creator\"") != NULL);
    EXPECT_TRUE(strstr(f->data, "alpha-keep") == NULL);
    EXPECT_TRUE(strstr(f->data, "\"hello beta\"") != NULL);
    char code[64];
    at_str(f->data, "removal_code", code, sizeof code);
    ASSERT_GT(strlen(code), (size_t)0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tb, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200); /* still there */
    g_now += 601;               /* the code has expired */
    EXPECT_EQ(cli(&e, "remove", "beta", "--confirm", code, NULL), 1);
    /* --export --yes does both. */
    EXPECT_EQ(cli(&e, "remove", "beta", "--export", "beta-export2.json", "--yes"), 0);
    EXPECT_TRUE(strstr(e.out, "removed tenant beta") != NULL);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tb, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants/beta", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    /* The account and its alpha data are untouched. */
    char ta2[512];
    ASSERT_EQ(sign_in(&e, "alpha", &d, ta2, &acc2), 200);
    EXPECT_EQ(acc2, acc);
    get_notes(&e, "alpha", ta2);
    EXPECT_TRUE(strstr(e.r.body, "alpha-keep") != NULL);
    /* Re-adding beta starts empty: the old token, notes and roles are gone. */
    apply_config(&e, "beta");
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tb, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    bool has = true;
    ASSERT_EQ(de_backend_tenancy_has_role(e.tc, "beta", acc, DE_BACKEND_ROLE_CREATOR, &has),
              DE_OK);
    EXPECT_FALSE(has);
    char tb2[512];
    ASSERT_EQ(sign_in(&e, "beta", &d, tb2, NULL), 200);
    /* Family ids are not reused, so the old token stays dead after new beta sign-ins. */
    for (u8 i = 0; i < 3; ++i) {
        device n;
        device_make(&n, (u8)(100 + i));
        ASSERT_EQ(sign_in(&e, "beta", &n, NULL, NULL), 200);
    }
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/roles/me", tb, NULL, &e.r));
    EXPECT_EQ(e.r.status, 401);
    get_notes(&e, "beta", tb2);
    EXPECT_STREQ(e.r.body, "{\"notes\":[]}");
    env_close(&e);
}

TEST(backend_tenancy, config_survives_restart) {
    const char *path = "de_backend_tenancy_restart_test.db";
    remove(path);
    env e;
    memset(&e, 0, sizeof e);
    env_build(&e, path);
    apply_config(&e, "alpha");
    apply_config(&e, "beta");
    device op;
    device_make(&op, 13);
    ASSERT_EQ(sign_in(&e, "alpha", &op, e.op_token, &e.op_account), 200);
    ASSERT_EQ(cli(&e, "suspend", "beta", NULL, NULL, NULL), 1); /* no operator yet */
    ASSERT_EQ(de_backend_tenancy_grant_operator_db(de_backend_server_db(e.srv), e.op_account),
              DE_OK);
    ASSERT_EQ(cli(&e, "suspend", "beta", NULL, NULL, NULL), 0);
    env_teardown(&e);
    env_build(&e, path);
    EXPECT_EQ(de_backend_server_tenant_count(e.srv), 2u);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants/beta", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"state\":\"suspended\"") != NULL);
    device d;
    device_make(&d, 14);
    EXPECT_EQ(sign_in(&e, "alpha", &d, NULL, NULL), 200);
    env_close(&e);
    remove(path);
}

/* ---------- the data-access layer ---------- */

TEST(backend_tenancy, tenant_prepare_and_blob_path) {
    env e;
    env_open(&e);
    de_backend_db *db = de_backend_server_db(e.srv);
    de_backend_stmt *st = NULL;
    EXPECT_EQ(de_backend_tenant_prepare(db, "SELECT text FROM notes", DE_STR("alpha"), &st),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_EQ(de_backend_tenant_prepare(db, "SELECT text FROM notes WHERE tenant = ?1",
                                        DE_STR("Bad/Id"), &st),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    ASSERT_EQ(de_backend_tenant_prepare(db, "SELECT text FROM notes WHERE tenant = ?1",
                                        DE_STR("alpha"), &st),
              DE_OK);
    de_backend_stmt_finalize(st);
    char out[512];
    ASSERT_EQ(de_backend_tenant_blob_path(DE_STR("alpha"), DE_STR("saves/slot-1.bin"), out,
                                          sizeof out),
              DE_OK);
    EXPECT_STREQ(out, "t/alpha/saves/slot-1.bin");
    const char *bad[] = {"", "../beta/x", "a//b", "a/./b", "a/..", "/abs", "sp ace", "a\\b"};
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        EXPECT_EQ(de_backend_tenant_blob_path(DE_STR("alpha"), de_str_from_cstr(bad[i]), out,
                                              sizeof out),
                  DE_ERR_INVALID_ARGUMENT);
        de_error_clear();
    }
    EXPECT_EQ(de_backend_tenant_blob_path(DE_STR("../x"), DE_STR("k"), out, sizeof out),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_EQ(de_backend_tenant_blob_path(DE_STR("alpha"), DE_STR("k"), out, 4),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_STREQ(de_backend_role_name(DE_BACKEND_ROLE_MODERATOR), "moderator");
    EXPECT_STREQ(de_backend_role_name(DE_BACKEND_ROLE_COUNT_), "");
    env_close(&e);
}

/* ---------- DENG-957: admin tools (DBE-R36) and the audit log (DBE-R37) ---------- */

static i64 count_sql(env *e, const char *sql) {
    de_backend_stmt *st = NULL;
    ASSERT_EQ(de_backend_db_prepare(de_backend_server_db(e->srv), sql, &st), DE_OK);
    bool row = false;
    ASSERT_EQ(de_backend_stmt_step(st, &row), DE_OK);
    const i64 n = row ? de_backend_stmt_column_i64(st, 0) : -1;
    de_backend_stmt_finalize(st);
    return n;
}

static de_backend_admin *admin_open(env *e, const char *const *nets, u32 net_count, bool web) {
    de_backend_admin_desc ad = {0};
    ad.tenancy = e->tc;
    ad.allowed_networks = nets;
    ad.allowed_network_count = net_count;
    ad.enable_web_view = web;
    ad.clock = fake_clock;
    de_backend_admin *a = NULL;
    ASSERT_EQ(de_backend_admin_create(e->srv, &ad, &a), DE_OK);
    return a;
}

static void verify_ok(env *e) {
    de_backend_auditlog_check chk;
    ASSERT_EQ(de_backend_auditlog_verify(de_backend_server_db(e->srv), &chk), DE_OK);
    EXPECT_TRUE(chk.ok);
}

/* DBE-R36.AC1: a client outside the allowed networks is refused, before auth, on the admin routes
 * and the web view; through a trusted (loopback) proxy the forwarded address counts. */
TEST(backend_admin, network_not_allowed_is_refused) {
    env e;
    env_open(&e);
    char buf[64];
    {
        const char *nets[] = {"10.0.0.0/8", "fd00::/8"};
        de_backend_admin *a = admin_open(&e, nets, 2, true);
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", e.op_token, NULL, &e.r));
        EXPECT_EQ(e.r.status, 403);
        EXPECT_STREQ(code_of(&e.r, buf), "admin_network_denied");
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", NULL, NULL, &e.r));
        EXPECT_EQ(e.r.status, 403); /* refused before the auth hook */
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin-ui", NULL, NULL, &e.r));
        EXPECT_EQ(e.r.status, 403);
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin-ui/app.js", NULL, NULL, &e.r));
        EXPECT_EQ(e.r.status, 403);
        /* A loopback proxy forwards an allowed VPN address. */
        ASSERT_TRUE(bt_roundtrip(e.srv,
                                 "GET /v1/_admin-ui HTTP/1.1\r\nHost: x\r\n"
                                 "X-Forwarded-For: 10.8.0.7\r\n\r\n",
                                 &e.r));
        EXPECT_EQ(e.r.status, 200);
        de_backend_admin_destroy(a);
        env_close(&e);
    }
    {
        env_open(&e); /* the routes stay with the server: a fresh one */
        de_backend_admin *a = admin_open(&e, NULL, 0, true); /* loopback only */
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/tenants", e.op_token, NULL, &e.r));
        EXPECT_EQ(e.r.status, 200);
        ASSERT_TRUE(bt_roundtrip(e.srv,
                                 "GET /v1/_admin/tenants HTTP/1.1\r\nHost: x\r\n"
                                 "X-Forwarded-For: 203.0.113.5\r\n\r\n",
                                 &e.r));
        EXPECT_EQ(e.r.status, 403);
        EXPECT_STREQ(code_of(&e.r, buf), "admin_network_denied");
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin-ui", NULL, NULL, &e.r));
        EXPECT_EQ(e.r.status, 200);
        char h[256];
        EXPECT_TRUE(strstr(bt_header(&e.r, "Content-Type", h, sizeof h), "text/html") != NULL);
        EXPECT_TRUE(strstr(bt_header(&e.r, "Content-Security-Policy", h, sizeof h),
                           "default-src 'none'") != NULL);
        EXPECT_STREQ(bt_header(&e.r, "X-Frame-Options", h, sizeof h), "DENY");
        ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin-ui/app.js", NULL, NULL, &e.r));
        EXPECT_EQ(e.r.status, 200);
        EXPECT_TRUE(strstr(bt_header(&e.r, "Content-Type", h, sizeof h), "javascript") != NULL);
        de_backend_admin_destroy(a);
    }
    env_close(&e);
    env_open(&e);
    /* Bad network lists are refused at create. */
    const char *bad[] = {"10.0.0.0/33"};
    de_backend_admin_desc ad = {0};
    ad.tenancy = e.tc;
    ad.allowed_networks = bad;
    ad.allowed_network_count = 1;
    de_backend_admin *a = NULL;
    EXPECT_EQ(de_backend_admin_create(e.srv, &ad, &a), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    env_close(&e);
}

/* DBE-R36: every write needs a reason; DBE-R36.AC2: every admin write leaves an audit record. */
TEST(backend_admin, every_write_needs_reason_and_is_audited) {
    env e;
    env_open(&e);
    de_backend_admin *a = admin_open(&e, NULL, 0, false);
    char buf[64];
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/beta/suspend", e.op_token, NULL,
                           &e.r));
    EXPECT_EQ(e.r.status, 400);
    EXPECT_STREQ(code_of(&e.r, buf), "reason_required");
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/beta/suspend?reason=%01x",
                           e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 400);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'admin:%'"), 0);
    /* The CLI refuses a change without --reason before it sends anything. */
    const char *argv[] = {"de-backend-admin", "suspend", "beta"};
    de_backend_admin_io io = {0};
    io.send = cli_send;
    io.read_file = cli_read;
    io.free_file = cli_free;
    io.write_file = cli_write;
    io.out = cli_out;
    io.err = cli_err;
    io.token = e.op_token;
    io.user = &e;
    e.out[0] = e.err[0] = 0;
    EXPECT_EQ(de_backend_admin_run(3, argv, &io), 2);
    EXPECT_TRUE(strstr(e.err, "--reason") != NULL);

    /* Five writes, each audited with its reason; reads and dry runs are not. */
    EXPECT_EQ(cli(&e, "suspend", "beta", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "resume", "beta", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "list", NULL, NULL, NULL, NULL), 0);
    char cfg[256];
    config_of("gamma", cfg, sizeof cfg);
    file_put(&e, "gamma.json", cfg, strlen(cfg));
    EXPECT_EQ(cli(&e, "validate", "gamma.json", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "apply", "gamma.json", NULL, NULL, NULL), 0);
    char acc[24];
    snprintf(acc, sizeof acc, "%lld", (long long)e.op_account);
    EXPECT_EQ(cli(&e, "grant-role", "alpha", acc, "moderator", NULL), 0);
    EXPECT_EQ(cli(&e, "revoke-role", "alpha", acc, "moderator", NULL), 0);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'admin:%'"), 5);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'admin:%'"
                            " AND reason = 'test' AND actor > 0 AND request_id IS NOT NULL"),
              5);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action ="
                            " 'admin:POST tenants/{id}/suspend' AND tenant = 'beta'"
                            " AND target = '/v1/_admin/tenants/beta/suspend'"),
              1);
    /* The tenancy events are in the chain too, with the account as the target. */
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action ="
                            " 'tenancy:role_granted' AND tenant = 'alpha' AND target LIKE 'account:%'"),
              1);
    /* A refused write (404) is still audited. */
    ASSERT_TRUE(at_request(e.srv, "POST", "/v1/_admin/tenants/nope/suspend?reason=typo",
                           e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 404);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE detail = 'status=404'"), 1);
    /* The CLI reads the log back and verifies it. */
    EXPECT_EQ(cli(&e, "audit", "--tenant", "beta", NULL, NULL), 0);
    EXPECT_TRUE(strstr(e.out, "tenants/{id}/suspend") && !strstr(e.out, "\"alpha\""));
    EXPECT_EQ(cli(&e, "audit", "--limit", "2", NULL, NULL), 0);
    EXPECT_TRUE(strstr(e.out, "next_cursor") != NULL);
    EXPECT_EQ(cli(&e, "audit-verify", NULL, NULL, NULL, NULL), 0);
    EXPECT_TRUE(strstr(e.out, "\"ok\":true") != NULL);
    de_backend_admin_destroy(a);
    env_close(&e);
}

/* DBE-R37.AC1: records cannot be changed in place; altering or removing a past record breaks
 * the chain and verify names it. */
TEST(backend_admin, tampering_breaks_the_chain) {
    env e;
    env_open(&e);
    de_backend_admin *a = admin_open(&e, NULL, 0, false);
    de_backend_db *db = de_backend_server_db(e.srv);
    for (int i = 0; i < 4; ++i) {
        de_backend_auditlog_entry x = {0};
        x.actor = 7;
        x.tenant = DE_STR("alpha");
        x.target = DE_STR("tenant:alpha");
        x.action = DE_STR("test:event");
        x.reason = DE_STR("because");
        ASSERT_EQ(de_backend_auditlog_append(db, &x), DE_OK);
    }
    verify_ok(&e);
    EXPECT_EQ(cli(&e, "audit-verify", NULL, NULL, NULL, NULL), 0);
    const i64 mid = count_sql(&e, "SELECT MIN(id) + 1 FROM audit_log WHERE action = 'test:event'");
    /* The triggers refuse UPDATE and DELETE. */
    EXPECT_NE(de_backend_db_exec(db, "UPDATE audit_log SET reason = 'x'"), DE_OK);
    de_error_clear();
    EXPECT_NE(de_backend_db_exec(db, "DELETE FROM audit_log"), DE_OK);
    de_error_clear();
    verify_ok(&e);
    /* Someone with the database file drops the triggers and edits a record. */
    ASSERT_EQ(de_backend_db_exec(db, "DROP TRIGGER audit_log_no_update"), DE_OK);
    ASSERT_EQ(de_backend_db_exec(db, "UPDATE audit_log SET reason = 'edited' WHERE id ="
                                     " (SELECT MIN(id) + 1 FROM audit_log WHERE action = 'test:event')"),
              DE_OK);
    de_backend_auditlog_check chk;
    ASSERT_EQ(de_backend_auditlog_verify(db, &chk), DE_OK);
    EXPECT_FALSE(chk.ok);
    EXPECT_EQ(chk.first_bad_id, mid);
    EXPECT_STREQ(chk.problem, "record altered");
    EXPECT_EQ(cli(&e, "audit-verify", NULL, NULL, NULL, NULL), 1);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/audit/verify", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"ok\":false") != NULL);
    /* Put the text back: the record hashes again, then remove one. */
    ASSERT_EQ(de_backend_db_exec(db, "UPDATE audit_log SET reason = 'because' WHERE id ="
                                     " (SELECT MIN(id) + 1 FROM audit_log WHERE action = 'test:event')"),
              DE_OK);
    verify_ok(&e);
    ASSERT_EQ(de_backend_db_exec(db, "DROP TRIGGER audit_log_no_delete"), DE_OK);
    ASSERT_EQ(de_backend_db_exec(db, "DELETE FROM audit_log WHERE id ="
                                     " (SELECT MIN(id) + 1 FROM audit_log WHERE action = 'test:event')"),
              DE_OK);
    ASSERT_EQ(de_backend_auditlog_verify(db, &chk), DE_OK);
    EXPECT_FALSE(chk.ok);
    EXPECT_EQ(chk.first_bad_id, mid);
    de_backend_admin_destroy(a);
    env_close(&e);
}

/* DBE-R37: retention removes records older than 2 years behind an anchor; the rest verifies. */
TEST(backend_admin, prune_keeps_chain_verifiable) {
    env e;
    env_open(&e);
    de_backend_db *db = de_backend_server_db(e.srv);
    for (int i = 0; i < 3; ++i) {
        de_backend_auditlog_entry x = {0};
        x.action = DE_STR("test:old");
        x.at = T0 + i;
        ASSERT_EQ(de_backend_auditlog_append(db, &x), DE_OK);
    }
    de_backend_auditlog_entry x = {0};
    x.action = DE_STR("test:new");
    x.at = T0 + DE_BACKEND_AUDITLOG_RETENTION_S + 10;
    ASSERT_EQ(de_backend_auditlog_append(db, &x), DE_OK);
    const i64 before = count_sql(&e, "SELECT COUNT(*) FROM audit_log");
    u64 removed = 0;
    ASSERT_EQ(de_backend_auditlog_prune(db, T0 + 100, x.at + 1, &removed), DE_OK);
    EXPECT_GE(removed, 3u);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action = 'test:old'"), 0);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log WHERE action = 'audit_pruned'"), 1);
    EXPECT_EQ(count_sql(&e, "SELECT COUNT(*) FROM audit_log"), before - (i64)removed + 1);
    de_backend_auditlog_check chk;
    ASSERT_EQ(de_backend_auditlog_verify(db, &chk), DE_OK);
    EXPECT_TRUE(chk.ok);
    EXPECT_GT(chk.pruned_through, 0);
    /* The anchor itself cannot be edited. */
    EXPECT_NE(de_backend_db_exec(db, "DELETE FROM audit_anchor"), DE_OK);
    de_error_clear();
    env_close(&e);
}

/* DBE-R37.AC2: a tenant admin reads only that tenant's records; the full log is operators'. */
TEST(backend_admin, tenant_admin_reads_only_own_records) {
    env e;
    env_open(&e);
    de_backend_admin *a = admin_open(&e, NULL, 0, false);
    device d;
    device_make(&d, 31);
    char tok[512], buf[64];
    i64 acc = 0;
    ASSERT_EQ(sign_in(&e, "alpha", &d, tok, &acc), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e.tc, "alpha", acc, DE_BACKEND_ROLE_ADMIN), DE_OK);
    EXPECT_EQ(cli(&e, "suspend", "beta", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "resume", "beta", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "suspend", "alpha", NULL, NULL, NULL), 0);
    EXPECT_EQ(cli(&e, "resume", "alpha", NULL, NULL, NULL), 0);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/audit?limit=200", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"tenant\":\"alpha\"") != NULL);
    EXPECT_TRUE(strstr(e.r.body, "beta") == NULL);
    EXPECT_TRUE(strstr(e.r.body, "\"tenant\":null") == NULL);
    /* Not another tenant's, not the operators' log, not as a player. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/beta/audit", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/audit", tok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    EXPECT_STREQ(code_of(&e.r, buf), "operator_required");
    device p;
    device_make(&p, 32);
    char ptok[512];
    ASSERT_EQ(sign_in(&e, "alpha", &p, ptok, NULL), 200);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/alpha/audit", ptok, NULL, &e.r));
    EXPECT_EQ(e.r.status, 403);
    /* Operators read all, one tenant, or the deployment-wide records. */
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/audit?tenant=beta&limit=200", e.op_token,
                           NULL, &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "\"tenant\":\"beta\"") && !strstr(e.r.body, "\"alpha\""));
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/audit?tenant=deployment", e.op_token, NULL,
                           &e.r));
    EXPECT_EQ(e.r.status, 200);
    EXPECT_TRUE(strstr(e.r.body, "operator_granted_offline") != NULL);
    ASSERT_TRUE(at_request(e.srv, "GET", "/v1/_admin/audit?tenant=Bad!", e.op_token, NULL, &e.r));
    EXPECT_EQ(e.r.status, 400);
    de_backend_admin_destroy(a);
    env_close(&e);
}
