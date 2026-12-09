/* The backend conformance suite (DENG-958, Disegno DBE-R39).
 *
 * DBE-R39.AC1 api_passes_for_two_tenants, hooks_pass_for_a_good_type: dev mode with two reference
 *             tenants and one account signed in to both passes every API and hook check.
 * DBE-R39.AC3 api_passes_for_two_tenants also checks that the run takes under 10 minutes.
 * Negative cases: each kind of fault the suite looks for makes it fail (a leaking route, a bad
 * error body, hooks that allow garbage, run too long, use too much memory, leak, or fail).
 * DBE-R39.AC2 plugin_part_passes_count21, leaking_plugin_fails (DENG-953, DENG-1065): the plug-in
 * part passes the count21 sample game, and fails variants that leak a seat's secret, are not
 * deterministic, lose state in restore() or change state on a rejected action. */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "backend/backend_internal.h"
#include "de_test.h"
#include "platform/de_atomic.h"

#include <dengine/de_platform.h>
#include <dengine/de_session.h>

/* ---------- Report collector ---------- */

#define SEEN_MAX 1024u

typedef struct seen_check {
    char part[16];
    char name[48];
    char target[160];
    char detail[200];
    de_backend_conformance_status status;
} seen_check;

typedef struct collector {
    seen_check checks[SEEN_MAX];
    u32 count;
    bool print_failures;
} collector;

static void collect(const de_backend_conformance_check *c, void *user) {
    collector *col = user;
    if (col->print_failures && c->status == DE_BACKEND_CONFORMANCE_FAIL)
        printf("  FAIL %s %s %s: %s\n", c->part, c->name, c->target, c->detail);
    if (col->count >= SEEN_MAX)
        return;
    seen_check *s = &col->checks[col->count++];
    snprintf(s->part, sizeof s->part, "%s", c->part);
    snprintf(s->name, sizeof s->name, "%s", c->name);
    snprintf(s->target, sizeof s->target, "%s", c->target);
    snprintf(s->detail, sizeof s->detail, "%s", c->detail);
    s->status = c->status;
}

/* True when a check named `name` (and, when not NULL, with `target_part` in its target) has
 * status `st`. */
static bool has(const collector *col, de_backend_conformance_status st, const char *name,
                const char *target_part) {
    for (u32 i = 0; i < col->count; ++i) {
        const seen_check *s = &col->checks[i];
        if (s->status == st && strcmp(s->name, name) == 0 &&
            (!target_part || strstr(s->target, target_part)))
            return true;
    }
    return false;
}

/* True when a skipped check `name` has `part` in its detail. */
static bool skip_detail_has(const collector *col, const char *name, const char *part) {
    for (u32 i = 0; i < col->count; ++i) {
        const seen_check *s = &col->checks[i];
        if (s->status == DE_BACKEND_CONFORMANCE_SKIP && strcmp(s->name, name) == 0 &&
            strstr(s->detail, part))
            return true;
    }
    return false;
}

static collector *new_collector(bool print_failures) {
    static collector col;
    memset(&col, 0, sizeof col);
    col.print_failures = print_failures;
    return &col;
}

/* ---------- Two reference tenants in dev mode ---------- */

static de_backend_hook_result level_validate(const de_backend_content_ctx *ctx,
                                             de_backend_hook_reasons *reasons, void *user) {
    (void)user;
    if (ctx->data.len < 4 || memcmp(ctx->data.ptr, "LVL1", 4) != 0) {
        de_backend_hook_reason(reasons, "a level starts with LVL1");
        return DE_BACKEND_HOOK_DENY;
    }
    return DE_BACKEND_HOOK_ALLOW;
}

static de_backend_hook_result level_publish(const de_backend_content_ctx *ctx,
                                            de_backend_hook_reasons *reasons, void *user) {
    (void)user;
    (void)reasons;
    return ctx->target == DE_BACKEND_LISTING_PUBLIC ? DE_BACKEND_HOOK_REVIEW : DE_BACKEND_HOOK_ALLOW;
}

static de_backend_hook_result level_text(const de_backend_content_ctx *ctx,
                                         de_backend_hook_reasons *reasons, void *user) {
    (void)user;
    /* Uses ctx->alloc the way a real filter would, and gives it all back. */
    char *copy = NULL;
    if (ctx->text.len) {
        copy = DE_ALLOC(ctx->alloc, ctx->text.len, 1, 0);
        if (!copy)
            return DE_BACKEND_HOOK_ERROR;
        memcpy(copy, ctx->text.ptr, ctx->text.len);
    }
    bool bad = false;
    for (size_t i = 0; i + 7 <= ctx->text.len; ++i)
        bad = bad || memcmp(copy + i, "badword", 7) == 0;
    if (copy)
        DE_FREE(ctx->alloc, copy, ctx->text.len);
    if (bad) {
        de_backend_hook_reason(reasons, "the review uses a blocked word");
        return DE_BACKEND_HOOK_DENY;
    }
    return DE_BACKEND_HOOK_ALLOW;
}

static de_backend_content_type_desc level_type(void) {
    de_backend_content_type_desc t = {0};
    t.id = "sample.level";
    t.validate = level_validate;
    t.publish = level_publish;
    t.text_filter = level_text;
    t.max_version_bytes = 65536;
    return t;
}

typedef struct env {
    de_backend_dev *dev;
    de_backend_server *srv;
    de_backend_conformance_server ex;
    char token_a[1024];
    char token_b[1024];
} env;

static de_result add_tenant(de_backend_dev *dev, const char *toml) {
    de_backend_game_config cfg;
    DE_TRY(de_backend_game_config_parse(toml, strlen(toml), "game.toml", &cfg));
    cfg.dev = true;
    cfg.providers |= DE_BACKEND_AUTH_DEV;
    de_backend_jw *jw = NULL, *errs = NULL;
    DE_TRY(de_backend_jw_create(NULL, &jw));
    de_result r = de_backend_jw_create(NULL, &errs);
    de_str text = {NULL, 0};
    if (r == DE_OK)
        r = de_backend_game_config_write_tenant(&cfg, jw);
    if (r == DE_OK)
        r = de_backend_jw_text(jw, &text);
    if (r == DE_OK)
        r = de_backend_tenancy_apply(de_backend_dev_tenancy(dev), text, false, errs);
    de_backend_jw_destroy(errs);
    de_backend_jw_destroy(jw);
    return r;
}

static bool env_up(env *e) {
    memset(e, 0, sizeof *e);
    de_backend_game_config g;
    static const char k_a[] = "[backend]\ntenant = \"alpha\"\nproviders = [\"device\"]\n";
    if (de_backend_game_config_parse(k_a, strlen(k_a), "alpha/game.toml", &g) != DE_OK)
        return false;
    static de_backend_content_type_desc type;
    type = level_type();
    de_backend_dev_desc d = {0};
    d.game = &g;
    d.types = &type;
    d.type_count = 1;
    if (de_backend_dev_create(&d, &e->dev) != DE_OK)
        return false;
    e->srv = de_backend_dev_server(e->dev);
    e->ex.server = e->srv;
    if (add_tenant(e->dev, "[backend]\ntenant = \"bravo\"\nproviders = [\"device\"]\n") != DE_OK)
        return false;
    /* The same user name in both tenants: one dev account, signed in to two tenants. */
    return de_backend_conformance_dev_sign_in(de_backend_conformance_server_exchange, &e->ex,
                                              "alpha", "conformance", e->token_a,
                                              sizeof e->token_a) == DE_OK &&
           de_backend_conformance_dev_sign_in(de_backend_conformance_server_exchange, &e->ex,
                                              "bravo", "conformance", e->token_b,
                                              sizeof e->token_b) == DE_OK;
}

static void env_down(env *e) {
    if (e->dev)
        de_backend_dev_destroy(e->dev);
    de_error_clear();
}

static const de_backend_conformance_probe k_probes[] = {
    {DE_BACKEND_POST, "items", "{\"type\":\"sample.level\",\"title\":\"{marker} one\"}", 201},
    {DE_BACKEND_POST, "items", "{\"type\":\"sample.level\",\"title\":\"{marker} two\"}", 201},
    {DE_BACKEND_GET, "items/{id}", NULL, 200},
};

static de_backend_conformance_api_desc api_desc(env *e, collector *col) {
    de_backend_conformance_api_desc d;
    memset(&d, 0, sizeof d);
    d.exchange = de_backend_conformance_server_exchange;
    d.exchange_user = &e->ex;
    d.tenant_a = "alpha";
    d.tenant_b = "bravo";
    d.token_a = e->token_a;
    d.token_b = e->token_b;
    d.probes = k_probes;
    d.probe_count = (u32)(sizeof k_probes / sizeof k_probes[0]);
    d.report = collect;
    d.report_user = col;
    return d;
}

/* DBE-R39.AC1, AC3: the whole API part passes for both reference tenants, in under 10 minutes. */
TEST(backend_conformance, api_passes_for_two_tenants) {
    env e;
    ASSERT_TRUE(env_up(&e));
    collector *col = new_collector(true);
    de_backend_conformance_api_desc d = api_desc(&e, col);
    d.check_rate_limits = true;
    de_backend_conformance_totals t = {0};
    const u64 t0 = de_time_now_ns();
    ASSERT_EQ(de_backend_conformance_api(&d, &t), DE_OK);
    const u64 secs = (de_time_now_ns() - t0) / 1000000000ull;
    printf("  api: %u passed, %u failed, %u skipped in %llu s\n", t.passed, t.failed, t.skipped,
           (unsigned long long)secs);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_GT(t.passed, 100u);
    EXPECT_LT(secs, 600u);
    /* Every family of checks ran. */
    static const char *const families[] = {
        "spec.openapi",        "spec.operations",       "auth.unauthenticated",
        "auth.tenant_mismatch", "auth.admin_refused",   "limits.body_size",
        "errors.method_not_allowed", "errors.not_found", "errors.tenant_not_found",
        "errors.invalid_json", "errors.media_type",     "errors.body",
        "probe.status",        "idempotency.replay",    "idempotency.mismatch",
        "idempotency.reused",  "idempotency.invalid_key", "isolation.control",
        "isolation.tenant_b",  "pagination.invalid_limit", "pagination.invalid_cursor",
        "pagination.walk",     "limits.rate_limited",   "limits.retry_after",
    };
    for (u32 i = 0; i < sizeof families / sizeof families[0]; ++i) {
        if (!has(col, DE_BACKEND_CONFORMANCE_PASS, families[i], NULL))
            printf("  missing pass: %s\n", families[i]);
        EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, families[i], NULL));
    }
    /* No report carries a token. */
    for (u32 i = 0; i < col->count; ++i)
        EXPECT_TRUE(strstr(col->checks[i].target, e.token_a) == NULL);
    env_down(&e);
}

/* ---------- Faulty routes ---------- */

static char g_notes[8][256];
static u32 g_note_count;

/* Stores notes for every tenant in one list: the cross-tenant leak the suite must find. */
static void leaky_post(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    const de_str s = de_backend_json_string(de_backend_json_get(body, "text"));
    if (g_note_count < 8)
        snprintf(g_notes[g_note_count++], sizeof g_notes[0], "%.*s", (int)s.len,
                 s.ptr ? s.ptr : "");
    de_backend_respond_json(resp, 201, DE_STR("{\"id\":1}"));
}

static void leaky_get(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    (void)user;
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("notes"));
    de_backend_jw_array_begin(w);
    for (u32 i = 0; i < g_note_count; ++i)
        de_backend_jw_string(w, de_str_from_cstr(g_notes[i]));
    de_backend_jw_array_end(w);
    de_backend_jw_object_end(w);
}

static void bad_error(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    (void)user;
    de_backend_respond_json(resp, 400, DE_STR("{\"oops\":true}"));
}

static de_result add(de_backend_server *srv, de_backend_method m, const char *pattern,
                     de_backend_handler_fn fn) {
    de_backend_route_desc r;
    memset(&r, 0, sizeof r);
    r.method = m;
    r.scope = DE_BACKEND_SCOPE_TENANT;
    r.pattern = pattern;
    r.handler = fn;
    return de_backend_server_add_route(srv, &r);
}

/* A route that shows tenant A's data in tenant B fails isolation.tenant_b. */
TEST(backend_conformance, leaking_route_fails_isolation) {
    env e;
    ASSERT_TRUE(env_up(&e));
    g_note_count = 0;
    ASSERT_EQ(add(e.srv, DE_BACKEND_POST, "conf-notes", leaky_post), DE_OK);
    ASSERT_EQ(add(e.srv, DE_BACKEND_GET, "conf-notes", leaky_get), DE_OK);
    collector *col = new_collector(false);
    de_backend_conformance_api_desc d = api_desc(&e, col);
    static const de_backend_conformance_probe probes[] = {
        {DE_BACKEND_POST, "conf-notes", "{\"text\":\"{marker}\"}", 201},
    };
    d.probes = probes;
    d.probe_count = 1;
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_api(&d, &t), DE_OK);
    EXPECT_GT(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, "isolation.control", NULL));
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_FAIL, "isolation.tenant_b", "conf-notes"));
    env_down(&e);
}

/* An error that is not the DBE error body fails errors.body. */
TEST(backend_conformance, bad_error_body_fails) {
    env e;
    ASSERT_TRUE(env_up(&e));
    ASSERT_EQ(add(e.srv, DE_BACKEND_GET, "conf-broken", bad_error), DE_OK);
    collector *col = new_collector(false);
    de_backend_conformance_api_desc d = api_desc(&e, col);
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_api(&d, &t), DE_OK);
    EXPECT_GT(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_FAIL, "errors.body", "conf-broken"));
    env_down(&e);
}

/* No spec and no exchange answer: the suite reports, it does not crash. */
TEST(backend_conformance, unreachable_target_fails_cleanly) {
    de_backend_conformance_tcp tcp = {"127.0.0.1", 1, 500};
    collector *col = new_collector(false);
    de_backend_conformance_api_desc d;
    memset(&d, 0, sizeof d);
    d.exchange = de_backend_conformance_tcp_exchange;
    d.exchange_user = &tcp;
    d.tenant_a = "alpha";
    d.tenant_b = "bravo";
    d.token_a = "x";
    d.token_b = "y";
    d.report = collect;
    d.report_user = col;
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_api(&d, &t), DE_OK);
    EXPECT_GT(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "spec", NULL));
    /* Bad arguments. */
    d.tenant_b = "alpha";
    EXPECT_EQ(de_backend_conformance_api(&d, &t), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

/* ---------- Over TCP ---------- */

typedef struct poller {
    de_backend_server *srv;
    de_atomic_u32 stop;
} poller;

static i32 poll_loop(void *user) {
    poller *p = user;
    while (!de_atomic_load_u32(&p->stop, DE_ATOMIC_ACQUIRE))
        (void)de_backend_server_poll(p->srv, 10);
    return 0;
}

/* The TCP transport (the CLI's) against a dev server polled on its own thread. */
TEST(backend_conformance, tcp_transport_signs_in_and_checks) {
    de_backend_game_config g;
    static const char k_a[] = "[backend]\ntenant = \"alpha\"\nproviders = [\"device\"]\n";
    ASSERT_EQ(de_backend_game_config_parse(k_a, strlen(k_a), "alpha/game.toml", &g), DE_OK);
    de_backend_dev_desc dd = {0};
    dd.game = &g;
    de_backend_dev *dev = NULL;
    ASSERT_EQ(de_backend_dev_create(&dd, &dev), DE_OK);
    ASSERT_EQ(add_tenant(dev, "[backend]\ntenant = \"bravo\"\nproviders = [\"device\"]\n"), DE_OK);
    poller p;
    p.srv = de_backend_dev_server(dev);
    de_atomic_init_u32(&p.stop, 0);
    de_thread *th = NULL;
    ASSERT_EQ(de_thread_create(poll_loop, &p, "conformance-poll", DE_THREAD_NORMAL, 0, &th), DE_OK);
    de_backend_conformance_tcp tcp = {"127.0.0.1", de_backend_server_port(p.srv), 10000};
    char ta[1024], tb[1024];
    EXPECT_EQ(de_backend_conformance_dev_sign_in(de_backend_conformance_tcp_exchange, &tcp,
                                                 "alpha", "conformance", ta, sizeof ta),
              DE_OK);
    EXPECT_EQ(de_backend_conformance_dev_sign_in(de_backend_conformance_tcp_exchange, &tcp,
                                                 "bravo", "conformance", tb, sizeof tb),
              DE_OK);
    /* A bad user name never reaches the server. */
    char tx[64];
    EXPECT_EQ(de_backend_conformance_dev_sign_in(de_backend_conformance_tcp_exchange, &tcp,
                                                 "alpha", "a b", tx, sizeof tx),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    /* The spec over TCP and the global error checks. */
    collector *col = new_collector(true);
    de_backend_conformance_api_desc d;
    memset(&d, 0, sizeof d);
    d.exchange = de_backend_conformance_tcp_exchange;
    d.exchange_user = &tcp;
    d.tenant_a = "alpha";
    d.tenant_b = "bravo";
    d.token_a = ta;
    d.token_b = tb;
    d.report = collect;
    d.report_user = col;
    de_backend_conformance_totals t = {0};
    EXPECT_EQ(de_backend_conformance_api(&d, &t), DE_OK);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, "spec.operations", NULL));
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, "auth.tenant_mismatch", NULL));
    de_atomic_store_u32(&p.stop, 1, DE_ATOMIC_RELEASE);
    (void)de_thread_join(th);
    de_backend_dev_destroy(dev);
}

/* ---------- Hooks ---------- */

/* Brace initializer form of DE_STR: the compound literal is not a constant
 * expression, which MSVC rejects (C2099) in a static initializer. */
#define STR_INIT(lit) {(lit), sizeof(lit) - 1}
static const de_backend_conformance_sample k_valid[] = {
    {STR_INIT("LVL1 grass grass rock"), STR_INIT("{}")},
    {STR_INIT("LVL1"), STR_INIT("{}")},
};
static const de_backend_conformance_sample k_invalid[] = {
    {STR_INIT("LVL0 old format"), STR_INIT("{}")},
    {STR_INIT(""), STR_INIT("{}")},
};
static const de_str k_good[] = {STR_INIT("Great level"), STR_INIT("Fun, short.")};
static const de_str k_bad[] = {STR_INIT("this is a badword review")};

static de_backend_conformance_hooks_desc hooks_desc(const de_backend_content_type_desc *type,
                                                    collector *col) {
    de_backend_conformance_hooks_desc d;
    memset(&d, 0, sizeof d);
    d.type = type;
    d.valid = k_valid;
    d.valid_count = 2;
    d.invalid = k_invalid;
    d.invalid_count = 2;
    d.good_texts = k_good;
    d.good_text_count = 2;
    d.bad_texts = k_bad;
    d.bad_text_count = 1;
    d.timeout_ms = 1000;
    d.memory_bytes = 1u << 20;
    d.seed = 42;
    d.report = collect;
    d.report_user = col;
    return d;
}

TEST(backend_conformance, hooks_pass_for_a_good_type) {
    const de_backend_content_type_desc type = level_type();
    collector *col = new_collector(true);
    de_backend_conformance_hooks_desc d = hooks_desc(&type, col);
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_hooks(&d, &t), DE_OK);
    EXPECT_EQ(t.failed, 0u);
    static const char *const names[] = {"validate.valid",   "validate.invalid",
                                        "validate.malformed", "validate.limit_sized",
                                        "publish.valid",    "text_filter.good",
                                        "text_filter.bad",  "text_filter.malformed"};
    for (u32 i = 0; i < sizeof names / sizeof names[0]; ++i)
        EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, names[i], NULL));
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "rate_eligible", NULL));
    if (de__hook_worker_available()) {
        /* DBE-R39, DENG-1066: the hooks ran in workers, and the sandbox limits held. */
        static const char *const sb[] = {"sandbox.time_limit", "sandbox.memory_limit",
                                         "sandbox.files", "sandbox.network"};
        for (u32 i = 0; i < sizeof sb / sizeof sb[0]; ++i)
            EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, sb[i], NULL));
        EXPECT_FALSE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "sandbox", NULL));
    } else {
        /* Windows: hooks still run in-process (DENG-1157), reported as skipped with the reason. */
        EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "sandbox", NULL));
        EXPECT_TRUE(skip_detail_has(col, "sandbox", "DENG-1157"));
    }
    /* Bad arguments. */
    d.valid_count = 0;
    EXPECT_EQ(de_backend_conformance_hooks(&d, &t), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

static de_backend_hook_result allow_all(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                        void *u) {
    (void)c, (void)r, (void)u;
    return DE_BACKEND_HOOK_ALLOW;
}

static de_backend_hook_result deny_silent(const de_backend_content_ctx *c,
                                          de_backend_hook_reasons *r, void *u) {
    (void)r, (void)u;
    return c->data.len >= 4 && memcmp(c->data.ptr, "LVL1", 4) == 0 ? DE_BACKEND_HOOK_ALLOW
                                                                   : DE_BACKEND_HOOK_DENY;
}

static de_backend_hook_result slow(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                   void *u) {
    (void)u;
    de_sleep_ns((u64)(c->timeout_ms + 5u) * 1000000ull);
    return level_validate(c, r, NULL);
}

static de_backend_hook_result greedy(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                     void *u) {
    (void)u;
    void *p = DE_ALLOC(c->alloc, (size_t)c->memory_bytes + 1u, 16, 0);
    if (p)
        DE_FREE(c->alloc, p, (size_t)c->memory_bytes + 1u);
    return level_validate(c, r, NULL);
}

static de_backend_hook_result leaky(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                    void *u) {
    (void)u;
    (void)DE_ALLOC(c->alloc, 64, 16, 0); /* kept on purpose: the suite must see it */
    return level_validate(c, r, NULL);
}

static de_backend_hook_result failing(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                      void *u) {
    (void)u;
    if (c->data.len > 0 && c->data.len < 4)
        return DE_BACKEND_HOOK_ERROR;
    return level_validate(c, r, NULL);
}

static u32 g_flip;
static de_backend_hook_result flaky(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                    void *u) {
    (void)u;
    if (c->data.len >= 4 && memcmp(c->data.ptr, "LVL1", 4) == 0)
        return DE_BACKEND_HOOK_ALLOW;
    de_backend_hook_reason(r, (g_flip++ & 1u) ? "reason one" : "reason two");
    return DE_BACKEND_HOOK_DENY;
}

static de_backend_hook_result garbage_result(const de_backend_content_ctx *c,
                                             de_backend_hook_reasons *r, void *u) {
    (void)c, (void)r, (void)u;
    return (de_backend_hook_result)7;
}

/* Runs the hook part with `validate` swapped in; true when `check` failed. */
static bool validator_fails_in(de_backend_content_hook_fn validate, const char *check,
                               de_backend_hook_isolation iso) {
    de_backend_content_type_desc type = level_type();
    type.validate = validate;
    collector *col = new_collector(false);
    de_backend_conformance_hooks_desc d = hooks_desc(&type, col);
    d.isolation = iso;
    d.timeout_ms = 20;
    d.mutations = 14;
    de_backend_conformance_totals t = {0};
    if (de_backend_conformance_hooks(&d, &t) != DE_OK) {
        de_error_clear();
        return false;
    }
    return t.failed > 0 && has(col, DE_BACKEND_CONFORMANCE_FAIL, check, NULL);
}

static bool validator_fails(de_backend_content_hook_fn validate, const char *check) {
    return validator_fails_in(validate, check, DE_BACKEND_HOOK_ISOLATION_DEFAULT);
}

#if !defined(_WIN32)
static de_backend_hook_result crashing(const de_backend_content_ctx *c, de_backend_hook_reasons *r,
                                       void *u) {
    (void)u;
    if (c->data.len == 0)
        (void)raise(SIGSEGV);
    return level_validate(c, r, NULL);
}

/* A hook that burns its CPU time or dies is stopped in its worker: the suite reports it and goes
 * on (before the sandbox, such a hook stopped the suite). */
TEST(backend_conformance, hook_crash_is_a_failure_not_a_stop) {
    if (!de__hook_worker_available()) {
        SKIP("no hook worker");
        return;
    }
    de_backend_content_type_desc type = level_type();
    type.validate = crashing;
    collector *col = new_collector(false);
    de_backend_conformance_hooks_desc d = hooks_desc(&type, col);
    d.mutations = 14;
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_hooks(&d, &t), DE_OK);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_FAIL, "validate.malformed", NULL));
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, "sandbox.files", NULL));
}
#endif

/* In-process runs report the sandbox as skipped, and a hook with state between calls is still
 * found there (in a worker, each call is a fresh process). */
TEST(backend_conformance, in_process_hooks_skip_the_sandbox) {
    de_backend_content_type_desc type = level_type();
    collector *col = new_collector(false);
    de_backend_conformance_hooks_desc d = hooks_desc(&type, col);
    d.isolation = DE_BACKEND_HOOK_ISOLATION_IN_PROCESS;
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_hooks(&d, &t), DE_OK);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "sandbox", NULL));
    EXPECT_TRUE(skip_detail_has(col, "sandbox", "IN_PROCESS"));
    EXPECT_FALSE(has(col, DE_BACKEND_CONFORMANCE_PASS, "sandbox.time_limit", NULL));
}

TEST(backend_conformance, faulty_hooks_fail) {
    EXPECT_TRUE(validator_fails(allow_all, "validate.invalid"));
    EXPECT_TRUE(validator_fails(deny_silent, "validate.invalid"));
    EXPECT_TRUE(validator_fails(slow, "validate.valid"));
    EXPECT_TRUE(validator_fails(greedy, "validate.valid"));
    EXPECT_TRUE(validator_fails(leaky, "validate.valid"));
    EXPECT_TRUE(validator_fails(failing, "validate.malformed"));
    EXPECT_TRUE(validator_fails_in(flaky, "validate.invalid", DE_BACKEND_HOOK_ISOLATION_IN_PROCESS));
    EXPECT_TRUE(validator_fails(garbage_result, "validate.valid"));
    /* A text filter that lets the bad text through. */
    de_backend_content_type_desc type = level_type();
    type.text_filter = allow_all;
    collector *col = new_collector(false);
    de_backend_conformance_hooks_desc d = hooks_desc(&type, col);
    de_backend_conformance_totals t = {0};
    ASSERT_EQ(de_backend_conformance_hooks(&d, &t), DE_OK);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_FAIL, "text_filter.bad", NULL));
}

/* ---------- DBE-R39.AC2: the plug-in part (count21, tests/unit/session/count21_plugin.c) ---------- */

const de_session_plugin_api *count21_plugin_entry(void);

static de_session_plugin_api g_variant;
static const de_session_plugin_api *variant_entry(void) {
    return &g_variant;
}

/* Leaks: seat k's view also shows seat k+1's secret (in place of the "ended" field). */
static u32 leaky_view(const void *state, u32 seat, u8 *out, u32 cap) {
    const de_session_plugin_api *api = count21_plugin_entry();
    u32 n = api->view(state, seat, out, cap);
    u8 other[32];
    if (n != 20 || cap < 20 || api->view(state, (seat + 1u) % 2u, other, sizeof other) != 20)
        return n;
    memcpy(out + 16, other + 12, 4);
    return n;
}

/* Not deterministic: each create() draws the secrets from a different seed. */
static void *drifting_create(const de_session_plugin_config *cfg, const u8 *seed) {
    static u8 drift;
    u8 s[DE_SESSION_SEED_BYTES];
    memcpy(s, seed, sizeof s);
    s[0] = (u8)(s[0] + ++drift);
    return count21_plugin_entry()->create(cfg, s);
}

/* Loses the counter in restore(). */
static void *forgetful_restore(const void *data, u32 size) {
    u8 b[64];
    if (size > sizeof b || size < 8)
        return NULL;
    memcpy(b, data, size);
    memset(b + 4, 0, 4);
    return count21_plugin_entry()->restore(b, size);
}

/* Plays 1 for the seat to move whenever it rejects an action. */
static void sloppy_apply(void *state, u32 seat, const void *action, u32 size,
                         de_session_plugin_result *out) {
    const de_session_plugin_api *api = count21_plugin_entry();
    api->apply(state, seat, action, size, out);
    if (out->status == DE_SESSION_APPLY_ACCEPTED)
        return;
    u8 one = 1;
    for (u32 k = 0; k < 2; ++k) {
        de_session_plugin_result r = {0};
        api->apply(state, k, &one, 1, &r);
        if (r.status == DE_SESSION_APPLY_ACCEPTED)
            break;
    }
}

/* Two count21 snapshots (2 seats) that differ only in seat 1's secret. */
static u8 g_pair_a[24], g_pair_b[24];
static de_backend_conformance_hidden_pair count21_pair(void) {
    const de_session_plugin_api *api = count21_plugin_entry();
    de_session_plugin_config cfg = {.seats = 2};
    u8 seed[DE_SESSION_SEED_BYTES] = {3};
    void *st = api->create(&cfg, seed);
    u32 n = api->snapshot(st, g_pair_a, sizeof g_pair_a);
    api->destroy(st);
    memcpy(g_pair_b, g_pair_a, sizeof g_pair_b);
    g_pair_b[16 + 4] = (u8)(g_pair_b[16 + 4] ^ 0x40u); /* seat 1's secret */
    return (de_backend_conformance_hidden_pair){g_pair_a, n, g_pair_b, n, 1};
}

const de_session_plugin_api *crashing_plugin_entry(void);

/* count21: seat 0 then seat 1 add 1 each, then seat 0 plays the crash trigger (0xFF). */
static const u8 k_one = 1, k_trigger = 0xFF, k_two = 2;
static const de_backend_conformance_crash_step k_crash_script[] = {
    {0, &k_one, 1}, {1, &k_one, 1}, {0, &k_trigger, 1}};
/* The same, but the last action is legal: the plug-in does not crash. */
static const de_backend_conformance_crash_step k_no_crash_script[] = {
    {0, &k_one, 1}, {1, &k_one, 1}, {0, &k_two, 1}};

static const de_backend_conformance_crash_step *g_script = k_crash_script;
static u32 g_script_count = 3;
static bool g_use_crasher = true;
static u8 g_clock_cfg = 1;       /* count21 config: a session clock (DENG-1091) */
static bool g_use_clock = false;

/* Runs the plug-in part on `api`; returns the totals and leaves the checks in `col`. */
static de_backend_conformance_totals run_plugin_part(const de_session_plugin_api *api,
                                                     collector *col) {
    de_backend_conformance_totals t = {0};
    g_variant = *api;
    de_session_plugin *p = NULL;
    ASSERT_EQ(de_session_plugin_from_entry(variant_entry, NULL, &p), DE_OK);
    de_backend_conformance_hidden_pair pair = count21_pair();
    de_session_plugin *crasher = NULL;
    if (g_use_crasher)
        ASSERT_EQ(de_session_plugin_from_entry(crashing_plugin_entry, NULL, &crasher), DE_OK);
    de_backend_conformance_plugins_desc d = {.crasher = crasher,
                                             .crash_steps = g_script,
                                             .crash_step_count = g_script_count,.plugin = p,
                                             .seats = 2,
                                             .config = g_use_clock ? &g_clock_cfg : NULL,
                                             .config_size = g_use_clock ? 1u : 0u,
                                             .hidden = &pair,
                                             .hidden_count = 1,
                                             .seed = 953,
                                             .report = collect,
                                             .report_user = col};
    EXPECT_EQ(de_backend_conformance_plugins(&d, &t), DE_OK);
    de_session_plugin_unload(p);
    de_session_plugin_unload(crasher);
    return t;
}

TEST(backend_conformance, plugin_part_passes_count21) {
    collector *col = new_collector(true);
    de_backend_conformance_totals t = run_plugin_part(count21_plugin_entry(), col);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_EQ(t.skipped, 0u);
    EXPECT_EQ(t.passed, 8u);
    static const char *const names[] = {"determinism",      "snapshot_restore", "view_isolation",
                                        "hidden_data_leak", "timeouts",         "rejected_unchanged",
                                        "seed_in_view",     "crash_isolation"};
    for (u32 i = 0; i < sizeof names / sizeof names[0]; ++i)
        EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, names[i], "count21"));
    /* bad arguments */
    EXPECT_EQ(de_backend_conformance_plugins(NULL, &t), DE_ERR_INVALID_ARGUMENT);
    de_backend_conformance_plugins_desc none = {0};
    EXPECT_EQ(de_backend_conformance_plugins(&none, &t), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_STREQ(de_backend_conformance_status_name(DE_BACKEND_CONFORMANCE_FAIL), "fail");
}

static bool variant_fails(de_session_plugin_api api, const char *check) {
    collector *col = new_collector(false);
    de_backend_conformance_totals t = run_plugin_part(&api, col);
    return t.failed > 0 && has(col, DE_BACKEND_CONFORMANCE_FAIL, check, "count21");
}

TEST(backend_conformance, leaking_plugin_fails) {
    de_session_plugin_api api = *count21_plugin_entry();
    api.view = leaky_view;
    EXPECT_TRUE(variant_fails(api, "hidden_data_leak"));
    api = *count21_plugin_entry();
    api.create = drifting_create;
    EXPECT_TRUE(variant_fails(api, "determinism"));
    api = *count21_plugin_entry();
    api.restore = forgetful_restore;
    EXPECT_TRUE(variant_fails(api, "snapshot_restore"));
    api = *count21_plugin_entry();
    api.apply = sloppy_apply;
    EXPECT_TRUE(variant_fails(api, "rejected_unchanged"));
}

/* DBE-R21 (DENG-1091): a plug-in that runs a session clock passes the timeouts check; one that
 * sets the clock without a clock function fails it. */
TEST(backend_conformance, session_clock_checked) {
    g_use_clock = true;
    collector *col = new_collector(true);
    de_backend_conformance_totals t = run_plugin_part(count21_plugin_entry(), col);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_PASS, "timeouts", "count21"));
    de_session_plugin_api api = *count21_plugin_entry();
    api.clock = NULL;
    EXPECT_TRUE(variant_fails(api, "timeouts"));
    g_use_clock = false;
}

/* DBE-R17.AC3: the crashing plug-in ends only its own session (crash_isolation passes on the
 * count21 run above); the check fails when the plug-in does not crash, and is skipped without a
 * crasher. */
TEST(backend_conformance, crash_isolation_detects_faults) {
    g_script = k_no_crash_script;
    collector *col = new_collector(false);
    de_backend_conformance_totals t = run_plugin_part(count21_plugin_entry(), col);
    EXPECT_EQ(t.failed, 1u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_FAIL, "crash_isolation", "count21"));
    g_script = k_crash_script;
    g_use_crasher = false;
    col = new_collector(false);
    t = run_plugin_part(count21_plugin_entry(), col);
    EXPECT_EQ(t.failed, 0u);
    EXPECT_EQ(t.skipped, 1u);
    EXPECT_TRUE(has(col, DE_BACKEND_CONFORMANCE_SKIP, "crash_isolation", "count21"));
    g_use_crasher = true;
}
