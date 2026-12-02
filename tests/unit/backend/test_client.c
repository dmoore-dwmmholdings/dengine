/* The game-side backend client (DENG-954, Disegno DBE-R22).
 *
 * DBE-R22.AC1 calls_never_block            DBE-R22.AC2 expired_token_refreshed_once
 * DBE-R22.AC3 retried_post_same_key (scripted) and retried_post_creates_one (dev server)
 * also: typed errors map 1:1 to API codes, offline detection, backoff, sign-out, token store. */
#include <stdio.h>
#include <string.h>

#include <dengine/de_backend_client.h>
#include <dengine/de_math.h>
#include <dengine/de_platform.h>
#include <dengine/de_task.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

/* ---------- a scripted transport ---------- */

#define FT_MAX 16

typedef struct ft_reply {
    de_backend_transport_status st;
    u16 status;
    const char *body;
} ft_reply;

typedef struct ft_seen {
    char method[8];
    char url[256];
    char auth[256];
    char idem[64];
    char body[256];
} ft_seen;

typedef struct fake {
    de_mutex lock;
    de_cond cond;
    ft_reply script[FT_MAX];
    u32 script_len;
    ft_seen seen[FT_MAX];
    u32 calls;
    bool gate_closed; /* the transport waits while true */
    u32 sleeps[FT_MAX];
    u32 sleep_count;
} fake;

static de_backend_transport_status fake_send(const de_backend_http_request *req, u16 *status,
                                             char *body, size_t cap, size_t *body_len,
                                             void *user) {
    fake *f = user;
    de_mutex_lock(&f->lock);
    while (f->gate_closed)
        de_cond_wait(&f->cond, &f->lock);
    const u32 i = f->calls++;
    if (i < FT_MAX) {
        ft_seen *s = &f->seen[i];
        snprintf(s->method, sizeof s->method, "%s", req->method);
        snprintf(s->url, sizeof s->url, "%s", req->url);
        snprintf(s->auth, sizeof s->auth, "%s", req->authorization ? req->authorization : "");
        snprintf(s->idem, sizeof s->idem, "%s", req->idempotency_key ? req->idempotency_key : "");
        snprintf(s->body, sizeof s->body, "%.*s", (int)req->body.len,
                 req->body.ptr ? req->body.ptr : "");
    }
    const ft_reply r = i < f->script_len ? f->script[i]
                                         : (ft_reply){DE_BACKEND_TRANSPORT_OK, 200, "{}"};
    de_mutex_unlock(&f->lock);
    if (r.st != DE_BACKEND_TRANSPORT_OK)
        return r.st;
    const size_t n = strlen(r.body);
    if (n > cap)
        return DE_BACKEND_TRANSPORT_TOO_LARGE;
    memcpy(body, r.body, n);
    *body_len = n;
    *status = r.status;
    return DE_BACKEND_TRANSPORT_OK;
}

static void fake_sleep(u32 ms, void *user) {
    fake *f = user;
    if (f->sleep_count < FT_MAX)
        f->sleeps[f->sleep_count++] = ms;
}

/* A token store in memory that the test can look into. */
typedef struct store {
    char token[256];
    bool has;
    u32 saves, clears;
} store;

static de_result st_load(void *user, const char *tenant, char *token, size_t cap, size_t *len) {
    store *s = user;
    (void)tenant;
    if (!s->has)
        return DE_ERR_NOT_FOUND;
    const size_t n = strlen(s->token);
    if (n > cap)
        return DE_ERR_INVALID_ARGUMENT;
    memcpy(token, s->token, n);
    *len = n;
    return DE_OK;
}

static de_result st_save(void *user, const char *tenant, de_str token) {
    store *s = user;
    (void)tenant;
    snprintf(s->token, sizeof s->token, "%.*s", (int)token.len, token.ptr);
    s->has = true;
    s->saves++;
    return DE_OK;
}

static de_result st_clear(void *user, const char *tenant) {
    store *s = user;
    (void)tenant;
    s->has = false;
    s->token[0] = '\0';
    s->clears++;
    return DE_OK;
}

typedef struct cenv {
    de_task_system *ts;
    fake f;
    store s;
    de_backend_token_store ts_desc;
    de_backend_client *c;
} cenv;

static void cenv_open(cenv *e, bool with_store) {
    memset(e, 0, sizeof *e);
    de_task_system_desc td = {0};
    td.worker_count = 1;
    td.background_worker_count = 2;
    de_fp_env_init_thread();
    ASSERT_EQ(de_task_system_create(&td, &e->ts), DE_OK);
    de_mutex_init(&e->f.lock);
    de_cond_init(&e->f.cond);
    e->ts_desc = (de_backend_token_store){st_load, st_save, st_clear, &e->s};
    de_backend_client_desc d = {0};
    d.tasks = e->ts;
    d.base_url = "https://api.example.test";
    d.tenant = "cards";
    d.transport = fake_send;
    d.transport_user = &e->f;
    d.token_store = with_store ? &e->ts_desc : NULL;
    d.sleep_ms = fake_sleep;
    d.sleep_user = &e->f;
    ASSERT_EQ(de_backend_client_create(&d, &e->c), DE_OK);
}

static void cenv_close(cenv *e) {
    de_backend_client_destroy(e->c);
    de_task_system_destroy(e->ts);
    de_cond_destroy(&e->f.cond);
    de_mutex_destroy(&e->f.lock);
}

static void script(cenv *e, const ft_reply *r, u32 n) {
    de_mutex_lock(&e->f.lock);
    memcpy(e->f.script, r, n * sizeof *r);
    e->f.script_len = n;
    e->f.calls = 0;
    e->f.sleep_count = 0;
    de_mutex_unlock(&e->f.lock);
}

#define TOKENS(a, r) "{\"access_token\":\"" a "\",\"refresh_token\":\"" r "\",\"expires_in\":900}"

static de_backend_call_result run(cenv *e, de_backend_call *call) {
    (void)e;
    de_backend_call_wait(call);
    de_backend_call_result res;
    memset(&res, 0, sizeof res);
    EXPECT_EQ(de_backend_call_result_get(call, &res), DE_OK);
    return res;
}

static void sign_in(cenv *e) {
    const ft_reply r[] = {{DE_BACKEND_TRANSPORT_OK, 200, TOKENS("A1", "R1")}};
    script(e, r, 1);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_sign_in(e->c, "dev", DE_STR("{\"user\":\"alice\"}"), &call),
              DE_OK);
    const de_backend_call_result res = run(e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e->f.seen[0].url, "https://api.example.test/v1/cards/auth/dev");
    EXPECT_STREQ(e->f.seen[0].auth, "");
    EXPECT_TRUE(de_backend_client_signed_in(e->c));
}

/* ---------- tests ---------- */

TEST(backend_client, errors_map_one_to_one) {
    EXPECT_STREQ(de_backend_client_error_name(DE_BACKEND_CLIENT_OK), "ok");
    EXPECT_STREQ(de_backend_client_error_name(DE_BACKEND_CLIENT_OFFLINE), "offline");
    EXPECT_STREQ(de_backend_client_error_name(DE_BACKEND_CLIENT_ERROR_COUNT_), "");
    EXPECT_STREQ(de_backend_client_error_name(DE_BACKEND_E_TOKEN_EXPIRED), "token_expired");
    EXPECT_EQ(de_backend_client_error_from_code(DE_STR("hook_timeout")), DE_BACKEND_E_HOOK_TIMEOUT);
    EXPECT_EQ(de_backend_client_error_from_code(DE_STR("invalid_metadata")),
              DE_BACKEND_E_INVALID_METADATA);
    EXPECT_EQ(de_backend_client_error_from_code(DE_STR("no_such_code")),
              DE_BACKEND_CLIENT_UNKNOWN_API_ERROR);
    /* Every API value has a distinct code that maps back to it. */
    u32 api = 0;
    for (u32 e = (u32)DE_BACKEND_CLIENT_UNKNOWN_API_ERROR + 1u;
         e < (u32)DE_BACKEND_CLIENT_ERROR_COUNT_; ++e, ++api) {
        const char *name = de_backend_client_error_name((de_backend_client_error)e);
        ASSERT_TRUE(name[0] != '\0');
        EXPECT_EQ((u32)de_backend_client_error_from_code(de_str_from_cstr(name)), e);
    }
    EXPECT_GT(api, 100u);
}

TEST(backend_client, create_checks_url) {
    de_task_system *ts = NULL;
    de_task_system_desc td = {0};
    td.worker_count = 1;
    td.background_worker_count = 1;
    de_fp_env_init_thread();
    ASSERT_EQ(de_task_system_create(&td, &ts), DE_OK);
    de_backend_client_desc d = {0};
    d.tasks = ts;
    d.tenant = "cards";
    de_backend_client *c = NULL;
    d.base_url = "https://api.example.test";
    EXPECT_EQ(de_backend_client_create(&d, &c), DE_ERR_UNSUPPORTED); /* needs a TLS transport */
    d.base_url = "http://192.168.1.4:8787";
    EXPECT_EQ(de_backend_client_create(&d, &c), DE_ERR_UNSUPPORTED); /* plain HTTP off-box */
    d.base_url = "http://localhost";
    EXPECT_EQ(de_backend_client_create(&d, &c), DE_ERR_UNSUPPORTED); /* no port */
    d.base_url = "http://127.0.0.1:8787";
    d.tenant = NULL;
    EXPECT_EQ(de_backend_client_create(&d, &c), DE_ERR_INVALID_ARGUMENT);
    d.tenant = "cards";
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_call *call = NULL;
    EXPECT_EQ(de_backend_client_call(c, "TRACE", "items", DE_STR(""), &call),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_client_call(c, "GET", "/items", DE_STR(""), &call),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_client_call(c, "GET", "it ems", DE_STR(""), &call),
              DE_ERR_INVALID_ARGUMENT);
    de_backend_client_destroy(c);
    d.base_url = "http://[::1]:8787";
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_client_destroy(c);
    de_task_system_destroy(ts);
    de_error_clear();
}

/* DBE-R22.AC1: starting a call never waits for the network. The transport is held shut while
 * the calls start; each start is timed. */
TEST(backend_client, calls_never_block) {
    cenv e;
    cenv_open(&e, false);
    sign_in(&e);
    de_mutex_lock(&e.f.lock);
    e.f.gate_closed = true;
    e.f.script_len = 0;
    e.f.calls = 0;
    de_mutex_unlock(&e.f.lock);
    enum { N = 32 };
    de_backend_call *calls[N];
    u64 took[N];
    for (u32 i = 0; i < N; ++i) {
        const u64 t0 = de_time_now_ns();
        ASSERT_EQ(de_backend_client_call(&*e.c, i % 2 ? "POST" : "GET", "items",
                                         i % 2 ? DE_STR("{\"title\":\"x\"}") : DE_STR(""),
                                         &calls[i]),
                  DE_OK);
        took[i] = de_time_now_ns() - t0;
        EXPECT_FALSE(de_backend_call_done(calls[i]));
        de_backend_call_result res;
        EXPECT_EQ(de_backend_call_result_get(calls[i], &res), DE_ERR_BUSY);
    }
    /* Nothing reached the network while the calls started. */
    de_mutex_lock(&e.f.lock);
    EXPECT_EQ(e.f.calls, 0u);
    e.f.gate_closed = false;
    de_cond_broadcast(&e.f.cond);
    de_mutex_unlock(&e.f.lock);
    u32 under = 0;
    u64 worst = 0;
    for (u32 i = 0; i < N; ++i) {
        under += took[i] < 1000000ull;
        worst = took[i] > worst ? took[i] : worst;
        EXPECT_EQ(run(&e, calls[i]).error, DE_BACKEND_CLIENT_OK);
        de_backend_call_release(calls[i]);
    }
    /* Every start is far under 1 ms; allow one scheduler hiccup on a loaded build machine. */
    EXPECT_GE(under, (u32)N - 1u);
    if (under < N)
        fprintf(stderr, "slowest call start: %llu ns\n", (unsigned long long)worst);
    cenv_close(&e);
}

/* DBE-R22.AC2: a 401 token_expired refreshes the pair once and retries the call once. */
TEST(backend_client, expired_token_refreshed_once) {
    cenv e;
    cenv_open(&e, true);
    sign_in(&e);
    EXPECT_STREQ(e.s.token, "R1");
    const ft_reply r[] = {
        {DE_BACKEND_TRANSPORT_OK, 401,
         "{\"error\":{\"code\":\"token_expired\",\"message\":\"x\",\"request_id\":\"r\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 200, TOKENS("A2", "R2")},
        {DE_BACKEND_TRANSPORT_OK, 200, "{\"items\":[]}"}};
    script(&e, r, 3);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items?limit=5", DE_STR(""), &call), DE_OK);
    de_backend_call_result res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 200);
    EXPECT_EQ(res.attempts, 3u);
    EXPECT_TRUE(de_str_eq(res.body, DE_STR("{\"items\":[]}")));
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].auth, "Bearer A1");
    EXPECT_STREQ(e.f.seen[1].url, "https://api.example.test/v1/cards/auth/refresh");
    EXPECT_STREQ(e.f.seen[1].body, "{\"refresh_token\":\"R1\"}");
    EXPECT_STREQ(e.f.seen[2].auth, "Bearer A2");
    EXPECT_STREQ(e.f.seen[2].url, "https://api.example.test/v1/cards/items?limit=5");
    EXPECT_STREQ(e.s.token, "R2"); /* the store holds the new refresh token */
    /* Expired again after the refresh: no second refresh, the error is typed. */
    const ft_reply r2[] = {
        {DE_BACKEND_TRANSPORT_OK, 401, "{\"error\":{\"code\":\"token_expired\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 200, TOKENS("A3", "R3")},
        {DE_BACKEND_TRANSPORT_OK, 401, "{\"error\":{\"code\":\"token_expired\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 200, TOKENS("A4", "R4")}};
    script(&e, r2, 4);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_E_TOKEN_EXPIRED);
    EXPECT_EQ(res.status, 401);
    EXPECT_TRUE(de_str_eq(res.code, DE_STR("token_expired")));
    EXPECT_EQ(res.attempts, 3u);
    de_backend_call_release(call);
    EXPECT_EQ(e.f.calls, 3u);
    /* A dead refresh token signs the client out and clears the store. */
    const ft_reply r3[] = {
        {DE_BACKEND_TRANSPORT_OK, 401, "{\"error\":{\"code\":\"token_expired\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 401, "{\"error\":{\"code\":\"invalid_refresh_token\"}}"}};
    script(&e, r3, 2);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_E_TOKEN_EXPIRED);
    de_backend_call_release(call);
    EXPECT_FALSE(de_backend_client_signed_in(e.c));
    EXPECT_FALSE(e.s.has);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_SIGNED_OUT);
    de_backend_call_release(call);
    cenv_close(&e);
}

/* A stored refresh token signs the client in at the next run: the first call refreshes. */
TEST(backend_client, stored_token_used_at_start) {
    cenv e;
    memset(&e, 0, sizeof e);
    cenv_open(&e, true);
    cenv_close(&e);
    cenv_open(&e, true);
    EXPECT_FALSE(de_backend_client_signed_in(e.c));
    cenv_close(&e);
    /* Now with a token in the store before create. */
    store keep = {"R9", true, 0, 0};
    de_task_system *ts = NULL;
    de_task_system_desc td = {0};
    td.worker_count = 1;
    td.background_worker_count = 1;
    de_fp_env_init_thread();
    ASSERT_EQ(de_task_system_create(&td, &ts), DE_OK);
    fake f;
    memset(&f, 0, sizeof f);
    de_mutex_init(&f.lock);
    de_cond_init(&f.cond);
    f.script[0] = (ft_reply){DE_BACKEND_TRANSPORT_OK, 200, TOKENS("A9", "R10")};
    f.script[1] = (ft_reply){DE_BACKEND_TRANSPORT_OK, 200, "{\"ok\":true}"};
    f.script_len = 2;
    const de_backend_token_store tsd = {st_load, st_save, st_clear, &keep};
    de_backend_client_desc d = {0};
    d.tasks = ts;
    d.base_url = "https://api.example.test";
    d.tenant = "cards";
    d.transport = fake_send;
    d.transport_user = &f;
    d.token_store = &tsd;
    de_backend_client *c = NULL;
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    EXPECT_TRUE(de_backend_client_signed_in(c));
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_call(c, "GET", "me", DE_STR(""), &call), DE_OK);
    de_backend_call_wait(call);
    de_backend_call_result res;
    ASSERT_EQ(de_backend_call_result_get(call, &res), DE_OK);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_TRUE(strstr(f.seen[0].url, "/auth/refresh") != NULL);
    EXPECT_STREQ(f.seen[1].auth, "Bearer A9");
    EXPECT_STREQ(keep.token, "R10");
    de_backend_client_sign_out(c);
    EXPECT_FALSE(de_backend_client_signed_in(c));
    EXPECT_FALSE(keep.has);
    de_backend_client_destroy(c);
    de_task_system_destroy(ts);
    de_cond_destroy(&f.cond);
    de_mutex_destroy(&f.lock);
}

/* DBE-R22.AC3 (client side): every attempt of a POST carries the same Idempotency-Key; another
 * POST gets another key; GET gets none. Retries back off. */
TEST(backend_client, retried_post_same_key) {
    cenv e;
    cenv_open(&e, false);
    sign_in(&e);
    const ft_reply r[] = {{DE_BACKEND_TRANSPORT_TIMEOUT, 0, NULL},
                          {DE_BACKEND_TRANSPORT_OK, 503,
                           "{\"error\":{\"code\":\"unavailable\",\"message\":\"x\"}}"},
                          {DE_BACKEND_TRANSPORT_OK, 429, "{\"error\":{\"code\":\"rate_limited\"}}"},
                          {DE_BACKEND_TRANSPORT_OK, 201, "{\"id\":7}"}};
    script(&e, r, 4);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_call(e.c, "POST", "items", DE_STR("{\"title\":\"Cave\"}"), &call),
              DE_OK);
    de_backend_call_result res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 201);
    EXPECT_EQ(res.attempts, 4u);
    de_backend_call_release(call);
    EXPECT_EQ(strlen(e.f.seen[0].idem), 32u);
    for (u32 i = 1; i < 4; ++i) {
        EXPECT_STREQ(e.f.seen[i].idem, e.f.seen[0].idem);
        EXPECT_STREQ(e.f.seen[i].body, "{\"title\":\"Cave\"}");
    }
    /* 250, 500, 1000 ms of backoff. */
    EXPECT_EQ(e.f.sleep_count, 3u);
    EXPECT_EQ(e.f.sleeps[0], 250u);
    EXPECT_EQ(e.f.sleeps[1], 500u);
    EXPECT_EQ(e.f.sleeps[2], 1000u);
    char first[64];
    snprintf(first, sizeof first, "%s", e.f.seen[0].idem);
    script(&e, r + 3, 1);
    ASSERT_EQ(de_backend_client_call(e.c, "POST", "items", DE_STR("{}"), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_EQ(strlen(e.f.seen[0].idem), 32u);
    EXPECT_NE(strcmp(e.f.seen[0].idem, first), 0);
    script(&e, r + 3, 1);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].idem, "");
    /* A 4xx is final; it is not retried. */
    const ft_reply bad[] = {{DE_BACKEND_TRANSPORT_OK, 422,
                             "{\"error\":{\"code\":\"invalid_metadata\",\"details\":{}}}"}};
    script(&e, bad, 1);
    ASSERT_EQ(de_backend_client_call(e.c, "POST", "items", DE_STR("{}"), &call), DE_OK);
    res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_E_INVALID_METADATA);
    EXPECT_EQ(res.attempts, 1u);
    de_backend_call_release(call);
    cenv_close(&e);
}

/* DBE-R42 (client side): link and unlink are account-scoped; a refused merge maps its code. */
TEST(backend_client, link_and_unlink_credentials) {
    cenv e;
    cenv_open(&e, false);
    sign_in(&e);
    const ft_reply r[] = {
        {DE_BACKEND_TRANSPORT_OK, 409,
         "{\"error\":{\"code\":\"credential_in_use\",\"details\":{\"merge_possible\":true}}}"},
        {DE_BACKEND_TRANSPORT_OK, 409, "{\"error\":{\"code\":\"merge_limit\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 204, ""}};
    script(&e, r, 1);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_auth_link(e.c, DE_STR("{\"provider\":\"steam\"}"), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_E_CREDENTIAL_IN_USE);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].method, "POST");
    EXPECT_STREQ(e.f.seen[0].url, "https://api.example.test/v1/account/credentials");
    EXPECT_STREQ(e.f.seen[0].auth, "Bearer A1");
    script(&e, r + 1, 1);
    ASSERT_EQ(de_backend_auth_link(e.c, DE_STR("{\"merge\":true}"), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_E_MERGE_LIMIT);
    de_backend_call_release(call);
    script(&e, r + 2, 1);
    ASSERT_EQ(de_backend_auth_unlink(e.c, 42, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].method, "DELETE");
    EXPECT_STREQ(e.f.seen[0].url, "https://api.example.test/v1/account/credentials/42");
    EXPECT_NE(de_backend_auth_unlink(e.c, 0, &call), DE_OK);
    de_error_clear();
    EXPECT_NE(de_backend_auth_link(e.c, DE_STR(""), &call), DE_OK);
    de_error_clear();
    cenv_close(&e);
}

/* DENG-1257: the moderator account-state read is a GET under the tenant. */
TEST(backend_client, moderation_account_get) {
    cenv e;
    cenv_open(&e, false);
    sign_in(&e);
    const ft_reply r[] = {
        {DE_BACKEND_TRANSPORT_OK, 200,
         "{\"account_id\":7,\"banned\":false,\"banned_since\":null,\"ban_expires_at\":null,"
         "\"ban_reason\":null,\"warnings\":0,\"last_warning_at\":null}"},
        {DE_BACKEND_TRANSPORT_OK, 403, "{\"error\":{\"code\":\"role_required\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 404, "{\"error\":{\"code\":\"account_not_found\"}}"}};
    script(&e, r, 1);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_moderation_account_get(e.c, 7, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].method, "GET");
    EXPECT_STREQ(e.f.seen[0].url, "https://api.example.test/v1/cards/moderation/accounts/7");
    EXPECT_STREQ(e.f.seen[0].auth, "Bearer A1");
    script(&e, r + 1, 1);
    ASSERT_EQ(de_backend_moderation_account_get(e.c, 7, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_E_ROLE_REQUIRED);
    de_backend_call_release(call);
    script(&e, r + 2, 1);
    ASSERT_EQ(de_backend_moderation_account_get(e.c, 8, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_E_ACCOUNT_NOT_FOUND);
    de_backend_call_release(call);
    EXPECT_NE(de_backend_moderation_account_get(e.c, 0, &call), DE_OK);
    de_error_clear();
    EXPECT_NE(de_backend_moderation_account_get(e.c, 7, NULL), DE_OK);
    de_error_clear();
    cenv_close(&e);
}

/* DENG-1264: a signed-out client fetches the device challenge and the Apple nonce without a
 * token; every other call still needs one, de_backend_client_call included on these paths. */
TEST(backend_client, auth_challenge_and_nonce_signed_out) {
    cenv e;
    cenv_open(&e, false);
    ASSERT_FALSE(de_backend_client_signed_in(e.c));
    const ft_reply r[] = {
        {DE_BACKEND_TRANSPORT_OK, 200, "{\"challenge\":\"CH1\",\"expires_in\":300}"},
        {DE_BACKEND_TRANSPORT_OK, 200, "{\"nonce\":\"N1\",\"expires_in\":300}"}};
    script(&e, r, 2);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_auth_challenge_get(e.c, &call), DE_OK);
    de_backend_call_result res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 200);
    char got[128] = {0};
    snprintf(got, sizeof got, "%.*s", (int)res.body.len, res.body.ptr ? res.body.ptr : "");
    EXPECT_STREQ(got, "{\"challenge\":\"CH1\",\"expires_in\":300}");
    de_backend_call_release(call);
    ASSERT_EQ(de_backend_auth_apple_nonce_get(e.c, &call), DE_OK);
    res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_EQ(e.f.calls, 2u);
    EXPECT_STREQ(e.f.seen[0].method, "POST");
    EXPECT_STREQ(e.f.seen[0].url, "https://api.example.test/v1/cards/auth/device/challenge");
    EXPECT_STREQ(e.f.seen[0].auth, "");
    EXPECT_STREQ(e.f.seen[0].body, "");
    EXPECT_STREQ(e.f.seen[1].method, "POST");
    EXPECT_STREQ(e.f.seen[1].url, "https://api.example.test/v1/cards/auth/apple/nonce");
    EXPECT_STREQ(e.f.seen[1].auth, "");
    EXPECT_FALSE(de_backend_client_signed_in(e.c)); /* the reply is not a token pair */

    /* Signed out, de_backend_client_call sends nothing, whatever the path. */
    script(&e, r, 0);
    static const char *const paths[][2] = {{"GET", "items"},
                                           {"POST", "auth/device/challenge"},
                                           {"POST", "auth/apple/nonce"},
                                           {"POST", "auth/device/challenge?x=1"},
                                           {"POST", "auth/logout"},
                                           {"GET", "moderation/accounts/7"}};
    for (u32 i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        ASSERT_EQ(de_backend_client_call(e.c, paths[i][0], paths[i][1], (de_str){NULL, 0},
                                         &call),
                  DE_OK);
        EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_SIGNED_OUT);
        de_backend_call_release(call);
    }
    ASSERT_EQ(de_backend_moderation_account_get(e.c, 7, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_SIGNED_OUT);
    de_backend_call_release(call);
    EXPECT_EQ(e.f.calls, 0u);

    /* A disabled provider is a typed error; a 401 is not refreshed (there is no token). */
    const ft_reply r2[] = {
        {DE_BACKEND_TRANSPORT_OK, 403, "{\"error\":{\"code\":\"provider_disabled\"}}"},
        {DE_BACKEND_TRANSPORT_OK, 401, "{\"error\":{\"code\":\"token_expired\"}}"}};
    script(&e, r2, 2);
    ASSERT_EQ(de_backend_auth_apple_nonce_get(e.c, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_E_PROVIDER_DISABLED);
    de_backend_call_release(call);
    ASSERT_EQ(de_backend_auth_challenge_get(e.c, &call), DE_OK);
    res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_E_TOKEN_EXPIRED);
    EXPECT_EQ(res.attempts, 1u);
    de_backend_call_release(call);
    EXPECT_EQ(e.f.calls, 2u);

    /* Signed in, the challenge still goes without the token and leaves the tokens alone. */
    sign_in(&e);
    script(&e, r, 1);
    ASSERT_EQ(de_backend_auth_challenge_get(e.c, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].auth, "");
    script(&e, r, 0);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", (de_str){NULL, 0}, &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_STREQ(e.f.seen[0].auth, "Bearer A1");

    EXPECT_NE(de_backend_auth_challenge_get(e.c, NULL), DE_OK);
    de_error_clear();
    EXPECT_NE(de_backend_auth_apple_nonce_get(NULL, &call), DE_OK);
    EXPECT_TRUE(call == NULL);
    de_error_clear();
    cenv_close(&e);
}

/* Offline detection: connection failures are retried, then reported, and online() follows. */
TEST(backend_client, offline_detected) {
    cenv e;
    cenv_open(&e, false);
    sign_in(&e);
    EXPECT_TRUE(de_backend_client_online(e.c));
    const ft_reply off[] = {{DE_BACKEND_TRANSPORT_OFFLINE, 0, NULL},
                            {DE_BACKEND_TRANSPORT_OFFLINE, 0, NULL},
                            {DE_BACKEND_TRANSPORT_OFFLINE, 0, NULL},
                            {DE_BACKEND_TRANSPORT_OFFLINE, 0, NULL}};
    script(&e, off, 4);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    de_backend_call_result res = run(&e, call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OFFLINE);
    EXPECT_EQ(res.attempts, 4u);
    EXPECT_EQ(res.status, 0);
    de_backend_call_release(call);
    EXPECT_FALSE(de_backend_client_online(e.c));
    script(&e, NULL, 0);
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    EXPECT_EQ(run(&e, call).error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    EXPECT_TRUE(de_backend_client_online(e.c));
    /* A handle released before the call ends is freed by the task. */
    ASSERT_EQ(de_backend_client_call(e.c, "GET", "items", DE_STR(""), &call), DE_OK);
    de_backend_call_release(call);
    cenv_close(&e);
}

/* ---------- against a dev-mode server over loopback ---------- */

typedef struct server_thread {
    de_backend_server *srv;
    de_mutex lock;
    bool stop;
} server_thread;

static i32 serve(void *user) {
    server_thread *t = user;
    for (;;) {
        de_mutex_lock(&t->lock);
        const bool stop = t->stop;
        de_mutex_unlock(&t->lock);
        if (stop)
            return 0;
        (void)de_backend_server_poll(t->srv, 5);
    }
}

/* Sends the request itself and drops the first reply, as if the connection broke after the
 * server answered. */
typedef struct lossy {
    char host_port[64];
    char host[32];
    u16 port;
    u32 sent;
    u32 dropped;
} lossy;

static de_backend_transport_status lossy_send(const de_backend_http_request *req, u16 *status,
                                              char *body, size_t cap, size_t *body_len,
                                              void *user) {
    lossy *l = user;
    const char *path = strstr(req->url + 7, "/");
    char head[2048];
    int n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nContent-Length: %zu\r\n"
                     "Content-Type: application/json\r\n",
                     req->method, path, l->host_port, req->body.len);
    if (req->authorization)
        n += snprintf(head + n, sizeof head - (size_t)n, "Authorization: %s\r\n",
                      req->authorization);
    if (req->idempotency_key)
        n += snprintf(head + n, sizeof head - (size_t)n, "Idempotency-Key: %s\r\n",
                      req->idempotency_key);
    n += snprintf(head + n, sizeof head - (size_t)n, "\r\n");
    static char raw[65536];
    size_t raw_len = 0;
    const de_str piece = {head, (size_t)n};
    const int st = de__bc_exchange(l->host, l->port, &piece, 1, req->body, req->timeout_ms, raw,
                                   sizeof raw, &raw_len);
    l->sent++;
    if (st != 0)
        return (de_backend_transport_status)st;
    if (req->idempotency_key && l->dropped == 0) {
        l->dropped++;
        return DE_BACKEND_TRANSPORT_TIMEOUT;
    }
    const char *he = NULL;
    for (size_t i = 0; i + 3 < raw_len; ++i)
        if (memcmp(raw + i, "\r\n\r\n", 4) == 0) {
            he = raw + i + 4;
            break;
        }
    if (!he || raw_len < 12)
        return DE_BACKEND_TRANSPORT_TIMEOUT;
    *status = (u16)((raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0'));
    const size_t bl = raw_len - (size_t)(he - raw);
    if (bl > cap)
        return DE_BACKEND_TRANSPORT_TOO_LARGE;
    memcpy(body, he, bl);
    *body_len = bl;
    return DE_BACKEND_TRANSPORT_OK;
}

typedef struct live {
    de_backend_dev *dev;
    server_thread st;
    de_thread *thread;
    de_task_system *ts;
    char base[64];
    u16 port;
} live;

static void live_open(live *l) {
    memset(l, 0, sizeof *l);
    de_backend_game_config g;
    static const char toml[] = "[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n";
    ASSERT_EQ(de_backend_game_config_parse(toml, sizeof toml - 1, NULL, &g), DE_OK);
    static de_backend_content_type_desc deck;
    memset(&deck, 0, sizeof deck);
    deck.id = "cards.deck";
    de_backend_dev_desc d = {0};
    d.game = &g;
    d.types = &deck;
    d.type_count = 1;
    ASSERT_EQ(de_backend_dev_create(&d, &l->dev), DE_OK);
    l->st.srv = de_backend_dev_server(l->dev);
    l->port = de_backend_server_port(l->st.srv);
    snprintf(l->base, sizeof l->base, "http://127.0.0.1:%u", (unsigned)l->port);
    de_mutex_init(&l->st.lock);
    ASSERT_EQ(de_thread_create(serve, &l->st, "dev-server", DE_THREAD_NORMAL, 0,
                               &l->thread),
              DE_OK);
    de_task_system_desc td = {0};
    td.worker_count = 1;
    td.background_worker_count = 2;
    de_fp_env_init_thread();
    ASSERT_EQ(de_task_system_create(&td, &l->ts), DE_OK);
}

static void live_close(live *l) {
    de_task_system_destroy(l->ts);
    de_mutex_lock(&l->st.lock);
    l->st.stop = true;
    de_mutex_unlock(&l->st.lock);
    (void)de_thread_join(l->thread);
    de_mutex_destroy(&l->st.lock);
    de_backend_dev_destroy(l->dev);
}

static de_backend_call_result live_run(de_backend_call *call) {
    de_backend_call_wait(call);
    de_backend_call_result res;
    memset(&res, 0, sizeof res);
    EXPECT_EQ(de_backend_call_result_get(call, &res), DE_OK);
    return res;
}

/* The built-in transport against dev mode: sign in, create, read, typed error. */
TEST(backend_client, builtin_transport_against_dev_server) {
    live l;
    live_open(&l);
    de_backend_client_desc d = {0};
    d.tasks = l.ts;
    d.base_url = l.base;
    d.tenant = "cards";
    de_backend_client *c = NULL;
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_sign_in(c, "dev", DE_STR("{\"user\":\"alice\"}"), &call), DE_OK);
    de_backend_call_result res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 200);
    de_backend_call_release(call);
    ASSERT_TRUE(de_backend_client_signed_in(c));
    ASSERT_EQ(de_backend_client_call(c, "POST", "items",
                                     DE_STR("{\"type\":\"cards.deck\",\"title\":\"Starter\"}"),
                                     &call),
              DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 201);
    de_backend_call_release(call);
    ASSERT_EQ(de_backend_client_call(c, "POST", "items",
                                     DE_STR("{\"type\":\"no.such\",\"title\":\"x\"}"), &call),
              DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.status, 422);
    EXPECT_NE(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_NE(res.error, DE_BACKEND_CLIENT_UNKNOWN_API_ERROR);
    EXPECT_NE(res.error, DE_BACKEND_CLIENT_PROTOCOL);
    de_backend_call_release(call);
    de_backend_client_destroy(c);
    live_close(&l);
}

/* DENG-1264 end to end: a signed-out client gets a device challenge from dev mode without a
 * token; the Apple nonce route answers provider_disabled (not enabled here). */
TEST(backend_client, builtin_transport_challenge_signed_out) {
    live l;
    live_open(&l);
    de_backend_client_desc d = {0};
    d.tasks = l.ts;
    d.base_url = l.base;
    d.tenant = "cards";
    de_backend_client *c = NULL;
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_auth_challenge_get(c, &call), DE_OK);
    de_backend_call_result res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 200);
    char body[256] = {0};
    snprintf(body, sizeof body, "%.*s", (int)res.body.len, res.body.ptr ? res.body.ptr : "");
    EXPECT_TRUE(strstr(body, "\"challenge\":\"") != NULL);
    de_backend_call_release(call);
    ASSERT_EQ(de_backend_auth_apple_nonce_get(c, &call), DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.status, 403);
    EXPECT_EQ(res.error, DE_BACKEND_E_PROVIDER_DISABLED);
    de_backend_call_release(call);
    ASSERT_EQ(de_backend_client_call(c, "GET", "items", (de_str){NULL, 0}, &call), DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_SIGNED_OUT);
    EXPECT_EQ(res.attempts, 0u);
    de_backend_call_release(call);
    EXPECT_FALSE(de_backend_client_signed_in(c));
    de_backend_client_destroy(c);
    live_close(&l);
}

/* DBE-R22.AC3 end to end: the first reply to a POST is lost, the client retries with the same
 * key, and the server creates one resource (the next item gets the next id). */
TEST(backend_client, retried_post_creates_one) {
    live l;
    live_open(&l);
    lossy lt;
    memset(&lt, 0, sizeof lt);
    snprintf(lt.host, sizeof lt.host, "127.0.0.1");
    lt.port = l.port;
    snprintf(lt.host_port, sizeof lt.host_port, "127.0.0.1:%u", (unsigned)l.port);
    de_backend_client_desc d = {0};
    d.tasks = l.ts;
    d.base_url = l.base;
    d.tenant = "cards";
    d.transport = lossy_send;
    d.transport_user = &lt;
    d.backoff_ms = 1;
    de_backend_client *c = NULL;
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_sign_in(c, "dev", DE_STR("{\"user\":\"bob\"}"), &call), DE_OK);
    /* The sign-in POST is the first keyless... it has a key too: its first reply is lost and the
     * retry signs in again. */
    de_backend_call_result res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    de_backend_call_release(call);
    lt.dropped = 0;
    lt.sent = 0;
    ASSERT_EQ(de_backend_client_call(c, "POST", "items",
                                     DE_STR("{\"type\":\"cards.deck\",\"title\":\"One\"}"), &call),
              DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OK);
    EXPECT_EQ(res.status, 201);
    EXPECT_EQ(res.attempts, 2u);
    EXPECT_EQ(lt.sent, 2u);
    char body[512];
    snprintf(body, sizeof body, "%.*s", (int)res.body.len, res.body.ptr);
    const i64 first = at_int(body, "id");
    EXPECT_GT(first, 0);
    de_backend_call_release(call);
    lt.dropped = 1; /* no more losses */
    ASSERT_EQ(de_backend_client_call(c, "POST", "items",
                                     DE_STR("{\"type\":\"cards.deck\",\"title\":\"Two\"}"), &call),
              DE_OK);
    res = live_run(call);
    EXPECT_EQ(res.status, 201);
    snprintf(body, sizeof body, "%.*s", (int)res.body.len, res.body.ptr);
    EXPECT_EQ(at_int(body, "id"), first + 1);
    de_backend_call_release(call);
    de_backend_client_destroy(c);
    live_close(&l);
}

/* The built-in transport reports a closed port as offline. */
TEST(backend_client, builtin_transport_offline) {
    live l;
    live_open(&l);
    char base[64];
    snprintf(base, sizeof base, "%s", l.base);
    live_close(&l); /* the port is free again */
    de_task_system *ts = NULL;
    de_task_system_desc td = {0};
    td.worker_count = 1;
    td.background_worker_count = 1;
    de_fp_env_init_thread();
    ASSERT_EQ(de_task_system_create(&td, &ts), DE_OK);
    de_backend_client_desc d = {0};
    d.tasks = ts;
    d.base_url = base;
    d.tenant = "cards";
    d.backoff_ms = 1;
    d.max_attempts = 2;
    de_backend_client *c = NULL;
    ASSERT_EQ(de_backend_client_create(&d, &c), DE_OK);
    de_backend_call *call = NULL;
    ASSERT_EQ(de_backend_client_sign_in(c, "dev", DE_STR("{\"user\":\"a\"}"), &call), DE_OK);
    const de_backend_call_result res = live_run(call);
    EXPECT_EQ(res.error, DE_BACKEND_CLIENT_OFFLINE);
    EXPECT_EQ(res.attempts, 2u);
    de_backend_call_release(call);
    EXPECT_FALSE(de_backend_client_online(c));
    de_backend_client_destroy(c);
    de_task_system_destroy(ts);
}
