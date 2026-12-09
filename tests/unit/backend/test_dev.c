/* game.toml [backend] and dev mode (DENG-954, Disegno DBE-R23, DBE-R26).
 *
 * DBE-R23.AC1 errors_name_file_line_key     DBE-R23.AC2 tenant_config_round_trips
 * DBE-R26.AC2 binds_localhost_only           DBE-R26.AC3 dev_provider_refused_in_production
 * DENG-1262 lobby_and_table_start
 * also: dev sign-in over a loopback socket, the dev route only in dev mode. */
#include <stdio.h>
#include <string.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

static const char k_game[] = "[game]\n"
                             "name = \"Cards\"\n"
                             "\n"
                             "[backend]\n"
                             "tenant = \"cards\"\n"
                             "environment = \"production\"\n"
                             "providers = [\"apple\", \"steam\", \"device\"]\n"
                             "apple_audiences = [\"com.example.cards\", \"com.example.cards.tv\"]\n"
                             "steam_app_id = 480\n"
                             "max_body_bytes = 2097152\n"
                             "\n"
                             "[backend.hooks]\n"
                             "timeout_ms = 250\n"
                             "cpu_ms = 120\n"
                             "memory_bytes = 1048576\n"
                             "publish_default = \"review\"\n"
                             "module = \"cards_hooks\"\n"
                             "session_plugin = \"cards_sessions\"\n"
                             "\n"
                             "[backend.dev]\n"
                             "port = 8787\n";

static de_result parse(const char *text, de_backend_game_config *out, char *msg, size_t cap) {
    const de_result r = de_backend_game_config_parse(text, strlen(text), "cards/game.toml", out);
    if (msg) {
        msg[0] = '\0';
        if (r != DE_OK)
            snprintf(msg, cap, "%s", de_error_last()->message);
    }
    de_error_clear();
    return r;
}

TEST(backend_game_config, parses_every_key) {
    de_backend_game_config c;
    ASSERT_EQ(parse(k_game, &c, NULL, 0), DE_OK);
    EXPECT_STREQ(c.tenant, "cards");
    EXPECT_FALSE(c.dev);
    EXPECT_EQ(c.providers,
              (u32)(DE_BACKEND_AUTH_APPLE | DE_BACKEND_AUTH_STEAM | DE_BACKEND_AUTH_DEVICE));
    EXPECT_EQ(c.apple_audience_count, 2u);
    EXPECT_STREQ(c.apple_audiences[1], "com.example.cards.tv");
    EXPECT_EQ(c.steam_app_id, 480u);
    EXPECT_EQ(c.max_body_bytes, 2097152u);
    EXPECT_TRUE(c.has_hooks);
    EXPECT_EQ(c.hook_timeout_ms, 250u);
    EXPECT_EQ(c.hook_cpu_ms, 120u);
    EXPECT_EQ(c.hook_memory_bytes, 1048576u);
    EXPECT_STREQ(c.publish_default, "review");
    EXPECT_STREQ(c.hook_module, "cards_hooks");
    EXPECT_STREQ(c.session_plugin, "cards_sessions");
    EXPECT_EQ(c.dev_port, 8787u);
    /* No [backend] table. */
    EXPECT_EQ(parse("[game]\nname = \"x\"\n", &c, NULL, 0), DE_ERR_NOT_FOUND);
}

/* DENG-1152: [backend.hooks] cpu_ms: range 1..60000, default 0 (timeout_ms), and it round-trips
 * through the tenant config. */
TEST(backend_game_config, hook_cpu_ms) {
    de_backend_game_config c;
    char msg[512];
    static const char head[] = "[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n"
                               "[backend.hooks]\n";
    char text[256];
    snprintf(text, sizeof text, "%scpu_ms = 60000\n", head);
    ASSERT_EQ(parse(text, &c, NULL, 0), DE_OK);
    EXPECT_EQ(c.hook_cpu_ms, 60000u);
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_game_config_write_tenant(&c, jw), DE_OK);
    de_str json = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &json), DE_OK);
    de_backend_game_config back;
    ASSERT_EQ(de_backend_game_config_from_tenant(json, &back), DE_OK);
    EXPECT_EQ(back.hook_cpu_ms, 60000u);
    de_backend_jw_destroy(jw);
    snprintf(text, sizeof text, "%stimeout_ms = 500\n", head);
    ASSERT_EQ(parse(text, &c, NULL, 0), DE_OK);
    EXPECT_EQ(c.hook_cpu_ms, 0u); /* omitted: the worker uses timeout_ms */
    static const char *const bad[] = {"cpu_ms = 0\n", "cpu_ms = 60001\n", "cpu_ms = \"5\"\n"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        snprintf(text, sizeof text, "%s%s", head, bad[i]);
        EXPECT_EQ(parse(text, &c, msg, sizeof msg), DE_ERR_PARSE);
        EXPECT_TRUE(strstr(msg, ":5: backend.hooks.cpu_ms:") != NULL);
    }
}

/* DENG-1150: [backend.json_limits] (tenant) and max_json_* (server) keys: parsed, defaulted,
 * written to the tenant config, read back, and bad values refused with file, line and key. */
TEST(backend_game_config, json_cap_keys) {
    de_backend_game_config c;
    char msg[512];
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n"
                    "max_json_depth = 32\nmax_json_string_bytes = 4096\nmax_json_array_len = 50\n"
                    "max_json_members = 20\nmax_json_values = 777\n"
                    "[backend.json_limits]\nmax_depth = 8\nmax_string_bytes = 100\n"
                    "max_array_len = 5\nmax_members = 4\nmax_values = 99\n",
                    &c, NULL, 0),
              DE_OK);
    EXPECT_EQ(c.server_json.max_depth, 32u);
    EXPECT_EQ(c.server_json.max_string_bytes, 4096u);
    EXPECT_EQ(c.server_json.max_array_len, 50u);
    EXPECT_EQ(c.server_json.max_members, 20u);
    EXPECT_EQ(c.server_json.max_values, 777u);
    EXPECT_EQ(c.json_limits.max_depth, 8u);
    EXPECT_EQ(c.json_limits.max_string_bytes, 100u);
    EXPECT_EQ(c.json_limits.max_array_len, 5u);
    EXPECT_EQ(c.json_limits.max_members, 4u);
    EXPECT_EQ(c.json_limits.max_values, 99u);
    /* The tenant caps round-trip; the server caps are not part of the tenant config. */
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_game_config_write_tenant(&c, jw), DE_OK);
    de_str text = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &text), DE_OK);
    de_backend_game_config back;
    ASSERT_EQ(de_backend_game_config_from_tenant(text, &back), DE_OK);
    EXPECT_EQ(memcmp(&back.json_limits, &c.json_limits, sizeof c.json_limits), 0);
    EXPECT_EQ(back.server_json.max_values, 0u);
    de_backend_jw_destroy(jw);
    /* Defaults: every cap 0, no json_limits in the tenant config. */
    ASSERT_EQ(parse("[backend]\ntenant = \"tiny\"\nproviders = [\"device\"]\n", &c, NULL, 0),
              DE_OK);
    EXPECT_EQ(c.json_limits.max_values, 0u);
    EXPECT_EQ(c.server_json.max_depth, 0u);
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_game_config_write_tenant(&c, jw), DE_OK);
    ASSERT_EQ(de_backend_jw_text(jw, &text), DE_OK);
    char copy[1024];
    ASSERT_TRUE(text.len < sizeof copy);
    memcpy(copy, text.ptr, text.len);
    copy[text.len] = '\0';
    EXPECT_TRUE(strstr(copy, "json_limits") == NULL);
    de_backend_jw_destroy(jw);
    /* Bad values. */
    static const char head[] = "[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n";
    static const struct {
        const char *tail, *expect;
    } bad[] = {
        {"max_json_values = 0\n", ":4: backend.max_json_values:"},
        {"max_json_depth = 257\n", ":4: backend.max_json_depth:"},
        {"max_json_members = 4294967296\n", ":4: backend.max_json_members:"},
        {"max_json_array_len = \"5\"\n", ":4: backend.max_json_array_len: must be an integer"},
        {"[backend.json_limits]\nmax_values = 0\n", ":5: backend.json_limits.max_values:"},
        {"[backend.json_limits]\nmax_depth = 300\n", ":5: backend.json_limits.max_depth:"},
        {"[backend.json_limits]\nmax_members = 1.5\n", ":5: backend.json_limits.max_members:"},
        {"[backend.json_limits]\nmax_nodes = 3\n", ":5: backend.json_limits.max_nodes: unknown"},
        {"json_limits = 3\n", ":4: backend.json_limits: must be a table"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        char text2[256];
        snprintf(text2, sizeof text2, "%s%s", head, bad[i].tail);
        EXPECT_EQ(parse(text2, &c, msg, sizeof msg), DE_ERR_PARSE);
        EXPECT_TRUE(strstr(msg, bad[i].expect) != NULL);
    }
}

/* DBE-R23.AC1: an unknown key or an out-of-range value names the file, the line and the key. */
TEST(backend_game_config, errors_name_file_line_key) {
    de_backend_game_config c;
    char msg[512];
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\ncolour = 3\n", &c,
                    msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, "cards/game.toml:4: backend.colour: unknown key") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n\n[backend.hooks]\n"
                    "timeout_ms = 60001\n",
                    &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, "cards/game.toml:6: backend.hooks.timeout_ms: must be 1 to 60000") !=
                NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n[backend.dev]\n"
                    "port = 80\n",
                    &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, ":5: backend.dev.port: must be 1024 to 65535") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n"
                    "max_body_bytes = 0\n",
                    &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, ":4: backend.max_body_bytes:") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"fax\"]\n", &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, ":3: backend.providers") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n[backend.hooks]\n"
                    "publish_default = \"maybe\"\n",
                    &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, ":5: backend.hooks.publish_default:") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n[backend.hooks]\n"
                    "sandbox = true\n",
                    &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, ":5: backend.hooks.sandbox: unknown key") != NULL);
    /* Required keys and provider needs. */
    EXPECT_EQ(parse("[backend]\nproviders = [\"device\"]\n", &c, msg, sizeof msg), DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, "backend.tenant: is required") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"apple\"]\n", &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, "backend.apple_audiences") != NULL);
    EXPECT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"dev\"]\n", &c, msg, sizeof msg),
              DE_ERR_PARSE);
    EXPECT_TRUE(strstr(msg, "\"dev\" needs environment = \"dev\"") != NULL);
    /* Not TOML at all. */
    EXPECT_EQ(parse("[backend\n", &c, msg, sizeof msg), DE_ERR_PARSE);
}

/* DBE-R23.AC2: the generated tenant config is accepted and reads back to the same block. */
TEST(backend_game_config, tenant_config_round_trips) {
    de_backend_game_config c, back;
    ASSERT_EQ(parse(k_game, &c, NULL, 0), DE_OK);
    c.dev_port = 0; /* not part of the tenant config */
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_game_config_write_tenant(&c, jw), DE_OK);
    de_str text = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &text), DE_OK);
    ASSERT_EQ(de_backend_game_config_from_tenant(text, &back), DE_OK);
    EXPECT_EQ(memcmp(&c, &back, sizeof c), 0);
    /* The tenancy module accepts it as is. */
    de_backend_server *srv = NULL;
    de_backend_server_desc sd = {0};
    ASSERT_EQ(de_backend_server_create(&sd, &srv), DE_OK);
    static const u8 secret[32] = {1};
    const de_backend_signing_key key = {"k1", secret, sizeof secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    de_backend_auth *auth = NULL;
    ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = auth;
    de_backend_tenancy *tc = NULL;
    ASSERT_EQ(de_backend_tenancy_create(srv, &td, &tc), DE_OK);
    de_backend_content_desc cd = {0};
    cd.auth = auth;
    cd.tenancy = tc;
    de_backend_content *ct = NULL;
    ASSERT_EQ(de_backend_content_create(srv, &cd, &ct), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(tc), DE_OK);
    de_backend_jw *errs = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &errs), DE_OK);
    const de_result r = de_backend_tenancy_apply(tc, text, false, errs);
    de_str et = {NULL, 0};
    (void)de_backend_jw_text(errs, &et);
    if (r != DE_OK)
        fprintf(stderr, "refused: %.*s\n", (int)et.len, et.ptr);
    EXPECT_EQ(r, DE_OK);
    /* A minimal block round-trips too. */
    de_backend_game_config m;
    ASSERT_EQ(parse("[backend]\ntenant = \"tiny\"\nproviders = [\"device\"]\n", &m, NULL, 0),
              DE_OK);
    de_backend_jw *jw2 = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw2), DE_OK);
    ASSERT_EQ(de_backend_game_config_write_tenant(&m, jw2), DE_OK);
    ASSERT_EQ(de_backend_jw_text(jw2, &text), DE_OK);
    ASSERT_EQ(de_backend_game_config_from_tenant(text, &back), DE_OK);
    EXPECT_EQ(memcmp(&m, &back, sizeof m), 0);
    de_backend_jw_destroy(jw2);
    de_backend_jw_destroy(errs);
    de_backend_jw_destroy(jw);
    de_backend_content_destroy(ct);
    de_backend_tenancy_destroy(tc);
    de_backend_auth_destroy(auth);
    de_backend_server_destroy(srv);
    de_error_clear();
}

/* DBE-R26.AC3: a production tenant config cannot enable the dev provider, and a deployment that
 * is not dev mode refuses it even with environment "dev". */
TEST(backend_dev, dev_provider_refused_in_production) {
    de_backend_server *srv = NULL;
    de_backend_server_desc sd = {0};
    ASSERT_EQ(de_backend_server_create(&sd, &srv), DE_OK);
    static const u8 secret[32] = {2};
    const de_backend_signing_key key = {"k1", secret, sizeof secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    de_backend_auth *auth = NULL;
    ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = auth;
    de_backend_tenancy *tc = NULL;
    ASSERT_EQ(de_backend_tenancy_create(srv, &td, &tc), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(tc), DE_OK);
    de_backend_jw *errs = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &errs), DE_OK);
    EXPECT_NE(de_backend_tenancy_apply(
                  tc,
                  DE_STR("{\"id\":\"cards\",\"version\":1,\"auth\":{\"providers\":[\"dev\"]}}"),
                  false, errs),
              DE_OK);
    de_str et = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(errs, &et), DE_OK);
    EXPECT_TRUE(strstr(et.ptr, "needs environment") != NULL);
    de_error_clear();
    de_backend_jw_destroy(errs);
    ASSERT_EQ(de_backend_jw_create(NULL, &errs), DE_OK);
    EXPECT_NE(de_backend_tenancy_apply(tc,
                                       DE_STR("{\"id\":\"cards\",\"version\":1,\"environment\":"
                                              "\"dev\",\"auth\":{\"providers\":[\"dev\"]}}"),
                                       false, errs),
              DE_OK);
    de_error_clear();
    EXPECT_NE(de_backend_tenancy_apply(tc,
                                       DE_STR("{\"id\":\"cards\",\"version\":1,\"environment\":"
                                              "\"staging\",\"auth\":{\"providers\":[\"device\"]}}"),
                                       false, errs),
              DE_OK);
    de_error_clear();
    /* Without dev mode, POST auth/dev does not exist. */
    ASSERT_EQ(de_backend_server_listen(srv), DE_OK);
    ASSERT_EQ(de_backend_tenancy_apply(
                  tc,
                  DE_STR("{\"id\":\"cards\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}}"),
                  false, NULL),
              DE_OK);
    bt_resp r;
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/dev", NULL, "{\"user\":\"alice\"}", &r));
    EXPECT_EQ(r.status, 404);
    de_backend_jw_destroy(errs);
    de_backend_tenancy_destroy(tc);
    de_backend_auth_destroy(auth);
    de_backend_server_destroy(srv);
}

/* DBE-R26.AC2: dev mode binds loopback only. */
TEST(backend_dev, binds_localhost_only) {
    de_backend_game_config g;
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n", &g, NULL, 0),
              DE_OK);
    static const char *const bad[] = {"0.0.0.0", "::", "192.168.1.10", "10.0.0.1", "example.com",
                                      ""};
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        de_backend_dev_desc d = {0};
        d.game = &g;
        d.bind_address = bad[i];
        de_backend_dev *dev = NULL;
        EXPECT_EQ(de_backend_dev_create(&d, &dev), DE_ERR_INVALID_ARGUMENT);
        EXPECT_TRUE(dev == NULL);
        de_error_clear();
    }
    static const char *const good[] = {"127.0.0.1", "localhost", "::1"};
    for (u32 i = 0; i < sizeof good / sizeof good[0]; ++i) {
        de_backend_dev_desc d = {0};
        d.game = &g;
        d.bind_address = good[i];
        de_backend_dev *dev = NULL;
        ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
        EXPECT_NE(de_backend_server_port(de_backend_dev_server(dev)), 0u);
        de_backend_dev_destroy(dev);
    }
}

/* Dev mode end to end: sign in by name, use the token, the route audit stays clean. */
TEST(backend_dev, dev_sign_in_works) {
    de_backend_game_config g;
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n", &g, NULL, 0),
              DE_OK);
    de_backend_content_type_desc level = {0};
    level.id = "cards.deck";
    de_backend_dev_desc d = {0};
    d.game = &g;
    d.types = &level;
    d.type_count = 1;
    de_backend_dev *dev = NULL;
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    de_backend_server *srv = de_backend_dev_server(dev);
    EXPECT_EQ(de_backend_server_audit_routes(srv, NULL, NULL), 0u);
    bt_resp r;
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/dev", NULL, "{\"user\":\"alice\"}", &r));
    ASSERT_EQ(r.status, 200);
    char tok[1024];
    ASSERT_TRUE(at_str(r.body, "access_token", tok, sizeof tok)[0] != '\0');
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/items", tok,
                           "{\"type\":\"cards.deck\",\"title\":\"Starter\"}", &r));
    EXPECT_EQ(r.status, 201);
    /* Bad user names. */
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/dev", NULL, "{\"user\":\"a b\"}", &r));
    EXPECT_EQ(r.status, 400);
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/dev", NULL, "{}", &r));
    EXPECT_EQ(r.status, 400);
    de_backend_dev_destroy(dev);
}

/* DENG-1349: signs in `n` times from the one loopback IP; returns how many got 429. */
static u32 dev_sign_ins_limited(de_backend_server *srv, u32 n) {
    u32 limited = 0;
    for (u32 i = 0; i < n; ++i) {
        char body[64];
        snprintf(body, sizeof body, "{\"user\":\"user%u\"}", i);
        bt_resp r;
        if (!at_request(srv, "POST", "/v1/cards/auth/dev", NULL, body, &r))
            return 0xFFFFFFFFu;
        if (r.status == 429)
            ++limited;
    }
    return limited;
}

TEST(backend_dev, ratelimit_option_raises_limits) {
    de_backend_game_config g;
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n", &g, NULL, 0),
              DE_OK);
    /* Unset: today's behavior, the auth bucket (burst 10) runs out. */
    de_backend_dev_desc d = {0};
    d.game = &g;
    de_backend_dev *dev = NULL;
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    EXPECT_GT(dev_sign_ins_limited(de_backend_dev_server(dev), 40), 0u);
    de_backend_dev_destroy(dev);

    /* Set: the raised defaults let the clients through; the ceiling is the set ceiling. */
    de_backend_ratelimit_desc rd = {0};
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c)
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            rd.defaults.rules[c][s].per_minute = 100000;
            rd.defaults.rules[c][s].burst = 10000;
            rd.ceiling.rules[c][s].per_minute = 200000;
            rd.ceiling.rules[c][s].burst = 20000;
        }
    d.ratelimit = &rd;
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    EXPECT_EQ(dev_sign_ins_limited(de_backend_dev_server(dev), 40), 0u);

    /* The ceiling still applies: a tenant may reach it but not pass it. */
    de_backend_ratelimit *rl = de_backend_dev_ratelimit(dev);
    ASSERT_TRUE(rl != NULL);
    de_backend_rate_config cfg = {0};
    cfg.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 20000;
    EXPECT_EQ(de_backend_ratelimit_set_tenant(rl, "cards", &cfg), DE_OK);
    cfg.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 20001;
    EXPECT_EQ(de_backend_ratelimit_set_tenant(rl, "cards", &cfg), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_dev_destroy(dev);

    /* Unset ceiling = the defaults, so a tenant may only lower. */
    rd.ceiling = (de_backend_rate_config){0};
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    cfg = (de_backend_rate_config){0};
    cfg.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP].burst = 10001;
    EXPECT_EQ(de_backend_ratelimit_set_tenant(de_backend_dev_ratelimit(dev), "cards", &cfg),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_backend_dev_destroy(dev);
}

/* DENG-1356: the dev backend serves cloud saves; desc.saves sets the ceilings. */
TEST(backend_dev, saves_ceiling_option) {
    de_backend_game_config g;
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n", &g, NULL, 0),
              DE_OK);
    de_backend_dev_desc d = {0};
    d.game = &g;
    de_backend_dev *dev = NULL;
    const char *over = "{\"id\":\"cards\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                       "\"saves\":{\"max_bytes\":8388608}}";
    const char *fit = "{\"id\":\"cards\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                      "\"saves\":{\"max_bytes\":8388608,\"max_slots\":300}}";
    de_backend_jw *jw = NULL;
    /* Unset: the 4 MiB ceiling refuses 8 MiB. */
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    EXPECT_EQ(de_backend_tenancy_apply(de_backend_dev_tenancy(dev), de_str_from_cstr(over), false, jw),
              DE_ERR_PARSE);
    de_error_clear();
    de_backend_jw_destroy(jw);
    de_backend_dev_destroy(dev);
    /* Set: the raised ceiling accepts it. */
    de_backend_saves_limits lim = {.max_bytes_ceiling = 8388608u, .max_slots_ceiling = 512u};
    d.saves = &lim;
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    EXPECT_EQ(de_backend_tenancy_apply(de_backend_dev_tenancy(dev), de_str_from_cstr(fit), false, jw),
              DE_OK);
    de_backend_jw_destroy(jw);
    de_backend_dev_destroy(dev);
    /* A ceiling over the hard maximum fails create. */
    lim.max_bytes_ceiling = DE_BACKEND_SAVE_BYTES_HARD_MAX + 1u;
    EXPECT_EQ(de_backend_dev_create(&d, &dev), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

/* DENG-1262: dev mode wires the lobbies module and exposes the auth and lobbies handles, so a
 * game can create a lobby, start a table and redeem a join ticket on it. */
TEST(backend_dev, lobby_and_table_start) {
    de_backend_game_config g;
    ASSERT_EQ(parse("[backend]\ntenant = \"cards\"\nproviders = [\"device\"]\n", &g, NULL, 0),
              DE_OK);
    de_backend_dev_desc d = {0};
    d.game = &g;
    de_backend_dev *dev = NULL;
    ASSERT_EQ(de_backend_dev_create(&d, &dev), DE_OK);
    de_backend_server *srv = de_backend_dev_server(dev);
    EXPECT_TRUE(de_backend_dev_auth(dev) != NULL);
    de_backend_lobbies *lob = de_backend_dev_lobbies(dev);
    ASSERT_TRUE(lob != NULL);
    EXPECT_TRUE(de_backend_dev_auth(NULL) == NULL);
    EXPECT_TRUE(de_backend_dev_lobbies(NULL) == NULL);
    EXPECT_EQ(de_backend_server_audit_routes(srv, NULL, NULL), 0u);

    char tok[2][1024];
    i64 acc[2];
    static const char *const users[2] = {"{\"user\":\"alice\"}", "{\"user\":\"bob\"}"};
    bt_resp r;
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/auth/dev", NULL, users[i], &r));
        ASSERT_EQ(r.status, 200);
        at_str(r.body, "access_token", tok[i], sizeof tok[i]);
        acc[i] = at_int(r.body, "account_id");
    }
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/lobbies", tok[0], "{}", &r));
    ASSERT_EQ(r.status, 201);
    const i64 id = at_int(r.body, "id");
    char code[16], body[64], path[96];
    at_str(r.body, "join_code", code, sizeof code);
    snprintf(body, sizeof body, "{\"code\":\"%s\"}", code);
    ASSERT_TRUE(at_request(srv, "POST", "/v1/cards/lobbies/join", tok[1], body, &r));
    ASSERT_EQ(r.status, 200);
    snprintf(path, sizeof path, "/v1/cards/lobbies/%lld/start", (long long)id);
    ASSERT_TRUE(at_request(srv, "POST", path, tok[0], "{}", &r));
    ASSERT_EQ(r.status, 200);

    de_backend_lobby_session ls;
    ASSERT_EQ(de_backend_lobbies_session(lob, "cards", id, &ls), DE_OK);
    ASSERT_EQ(ls.count, 2u);
    EXPECT_EQ(ls.accounts[0], acc[0]);
    EXPECT_EQ(ls.accounts[1], acc[1]);

    snprintf(path, sizeof path, "/v1/cards/lobbies/%lld/ticket", (long long)id);
    ASSERT_TRUE(at_request(srv, "POST", path, tok[1], "{}", &r));
    ASSERT_EQ(r.status, 201);
    char ticket[128];
    at_str(r.body, "ticket", ticket, sizeof ticket);
    de_backend_join_ticket jt;
    ASSERT_EQ(de_backend_lobbies_redeem_ticket(lob, "cards", ticket, &jt), DE_OK);
    EXPECT_EQ(jt.lobby_id, id);
    EXPECT_EQ(jt.account_id, acc[1]);
    EXPECT_EQ(de_backend_lobbies_close(lob, "cards", id), DE_OK);
    de_backend_dev_destroy(dev);
}
