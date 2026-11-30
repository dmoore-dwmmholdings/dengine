/* game.toml [backend] and dev mode (DENG-954, Disegno DBE-R23, DBE-R26).
 *
 * DBE-R23.AC1 errors_name_file_line_key     DBE-R23.AC2 tenant_config_round_trips
 * DBE-R26.AC2 binds_localhost_only           DBE-R26.AC3 dev_provider_refused_in_production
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
    EXPECT_EQ(c.hook_memory_bytes, 1048576u);
    EXPECT_STREQ(c.publish_default, "review");
    EXPECT_STREQ(c.hook_module, "cards_hooks");
    EXPECT_STREQ(c.session_plugin, "cards_sessions");
    EXPECT_EQ(c.dev_port, 8787u);
    /* No [backend] table. */
    EXPECT_EQ(parse("[game]\nname = \"x\"\n", &c, NULL, 0), DE_ERR_NOT_FOUND);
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
