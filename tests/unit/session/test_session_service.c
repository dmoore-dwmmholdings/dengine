/*
 * test_session_service.c: the headless session host service, `de-session-host` (DENG-1089,
 * Disegno DBE-R16). Covers the config parser (defaults, every refusal names its key), the
 * composed service in-process (health routes, ticks, start failures leave nothing running), and on
 * POSIX the executable as a child process: a bad config exits 2, a good one serves health on
 * 127.0.0.1 (ephemeral ports) and stops cleanly on SIGTERM and on SIGINT sent to the child.
 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_platform.h>
#include <dengine/de_session_service.h>

#include "backend/backend_internal.h"
#include "backend_test_client.h"
#include "de_test.h"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define TMPDIR_ DE_SESSION_TEST_TMP

static const char k_alpha_cfg[] =
    "{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}"
    ",\"lobbies\":{\"min_seats\":2,\"max_seats\":4}"
    ",\"leaderboards\":{\"boards\":{\"wins\":{\"order\":\"desc\",\"reset\":\"none\"}}}}";

/* Test-only key bytes. */
static const u8 k_sign[32] = {'t', 'e', 's', 't', '-', 'o', 'n', 'l', 'y', '-', 's', 'i', 'g', 'n'};
static const u8 k_connect[32] = {'t', 'e', 's', 't', '-', 'o', 'n', 'l', 'y', '-', 'c', 'o', 'n'};

typedef struct paths {
    char db[512];
    char sign[512];
    char connect[512];
    char logs[512];
    char config[512];
} paths;

static long run_id(void) {
#if defined(_WIN32)
    return (long)(de_time_now_ns() % 1000000007ull);
#else
    return (long)getpid();
#endif
}

static bool write_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    const bool ok = fwrite(data, 1, len, f) == len;
    fclose(f);
#if !defined(_WIN32)
    chmod(path, 0600); /* de_backend_secret_file_read refuses group or other bits */
#endif
    return ok;
}

/* Fresh file names for one test, the key files written and the database seeded with "alpha". */
static void setup(paths *p, const char *tag) {
    const long id = run_id();
    snprintf(p->db, sizeof p->db, "%s/svc_%s_%ld.db", TMPDIR_, tag, id);
    snprintf(p->sign, sizeof p->sign, "%s/svc_%s_%ld.sign", TMPDIR_, tag, id);
    snprintf(p->connect, sizeof p->connect, "%s/svc_%s_%ld.conn", TMPDIR_, tag, id);
    snprintf(p->logs, sizeof p->logs, "%s", TMPDIR_);
    snprintf(p->config, sizeof p->config, "%s/svc_%s_%ld.toml", TMPDIR_, tag, id);
    remove(p->db);
    ASSERT_TRUE(write_file(p->sign, k_sign, sizeof k_sign));
    ASSERT_TRUE(write_file(p->connect, k_connect, sizeof k_connect));

    de_backend_server *srv = NULL;
    de_backend_server_desc sd = {0};
    sd.db_path = p->db;
    ASSERT_EQ(de_backend_server_create(&sd, &srv), DE_OK);
    de_backend_ratelimit *rl = NULL;
    de_backend_ratelimit_desc rd = {0};
    ASSERT_EQ(de_backend_ratelimit_create(srv, &rd, &rl), DE_OK);
    const de_backend_signing_key key = {"k1", k_sign, sizeof k_sign};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    de_backend_auth *auth = NULL;
    ASSERT_EQ(de_backend_auth_create(srv, &ad, &auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = auth;
    td.ratelimit = rl;
    de_backend_tenancy *tc = NULL;
    ASSERT_EQ(de_backend_tenancy_create(srv, &td, &tc), DE_OK);
    /* The lobbies and leaderboards check their sections of the tenant config. */
    de_backend_lobbies_desc ld = {0};
    ld.auth = auth;
    ld.tenancy = tc;
    de_backend_lobbies *lob = NULL;
    ASSERT_EQ(de_backend_lobbies_create(srv, &ld, &lob), DE_OK);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = tc;
    de_backend_leaderboards *lb = NULL;
    ASSERT_EQ(de_backend_leaderboards_create(srv, &bd, &lb), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(tc), DE_OK);
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result ar = de_backend_tenancy_apply(tc, de_str_from_cstr(k_alpha_cfg), false, jw);
    if (ar != DE_OK && de_error_last())
        fprintf(stderr, "tenancy_apply: %s\n", de_error_last()->message);
    EXPECT_EQ(ar, DE_OK);
    de_backend_jw_destroy(jw);
    de_backend_leaderboards_destroy(lb);
    de_backend_lobbies_destroy(lob);
    de_backend_tenancy_destroy(tc);
    de_backend_auth_destroy(auth);
    de_backend_ratelimit_destroy(rl);
    de_backend_server_destroy(srv);
    de_error_clear();
}

static void teardown(const paths *p) {
    char wal[600];
    remove(p->db);
    snprintf(wal, sizeof wal, "%s-wal", p->db);
    remove(wal);
    snprintf(wal, sizeof wal, "%s-shm", p->db);
    remove(wal);
    remove(p->sign);
    remove(p->connect);
    remove(p->config);
}

/* A config for `p`; `tenant` and `plugin` fill the one [[tenant]] table. */
static size_t make_config(const paths *p, const char *isolation, const char *tenant,
                          const char *plugin, char *out, size_t cap) {
    const int n = snprintf(out, cap,
                           "name = \"svc_test\"\n"
                           "database = \"%s\"\n"
                           "signing_key_file = \"%s\"\n"
                           "connect_key_file = \"%s\"\n"
                           "http_bind = \"127.0.0.1\"\n"
                           "http_port = 0\n"
                           "udp_bind = \"127.0.0.1:0\"\n"
                           "public_address = \"127.0.0.1:7777\"\n"
                           "log_dir = \"%s\"\n"
                           "isolation = \"%s\"\n"
                           "tick_ms = 5\n"
                           "\n"
                           "[[tenant]]\n"
                           "id = \"%s\"\n"
                           "plugin = \"%s\"\n"
                           "pool_size = 1\n"
                           "grace_ms = 5000\n"
                           "grace_policy = \"end\"\n"
                           "leaderboard = \"wins\"\n",
                           p->db, p->sign, p->connect, p->logs, isolation, tenant, plugin);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* ---------- config ---------- */

TEST(config, parses_defaults_and_tenants) {
    static const char text[] = "database = \"/srv/de/backend.db\"\n"
                               "signing_key_store = \"de-signing\"\n"
                               "connect_key_file = \"/srv/de/connect.key\"\n"
                               "public_address = \"play.example.com:7777\"\n"
                               "log_dir = \"/var/log/de\"\n"
                               "[[tenant]]\n"
                               "id = \"playfoil\"\n"
                               "plugin = \"/srv/de/pf_rules.so\"\n"
                               "[[tenant]]\n"
                               "id = \"count21\"\n"
                               "plugin = \"/srv/de/count21.so\"\n"
                               "pool_size = 4\n"
                               "sessions_per_worker = 32\n"
                               "max_seats = 6\n"
                               "grace_ms = 30000\n"
                               "grace_policy = \"bot\"\n"
                               "bot_level = 2\n"
                               "leaderboard = \"wins\"\n";
    static de_session_service_config c;
    ASSERT_EQ(de_session_service_config_parse(text, sizeof text - 1, "t.toml", &c), DE_OK);
    EXPECT_STREQ(c.name, "de_session_host");
    EXPECT_STREQ(c.key_id, "k1");
    EXPECT_STREQ(c.http_bind, "127.0.0.1");
    EXPECT_STREQ(c.udp_bind, "127.0.0.1:0");
    EXPECT_EQ(c.max_connections, 1024u);
    EXPECT_EQ(c.tick_ms, 5u);
    EXPECT_EQ(c.join_timeout_ms, 120000u);
    EXPECT_EQ((int)c.isolation, (int)DE_SESSION_POOL_ISOLATION_DEFAULT);
    EXPECT_FALSE(c.pipeline);
    ASSERT_EQ(c.tenant_count, 2u);
    EXPECT_STREQ(c.tenants[0].id, "playfoil");
    EXPECT_EQ(c.tenants[0].pool_size, 1u);
    EXPECT_EQ(c.tenants[0].sessions_per_worker, 256u);
    EXPECT_EQ(c.tenants[0].grace_ms, 120000u);
    EXPECT_EQ((int)c.tenants[0].grace_policy, (int)DE_SESSION_GRACE_END);
    EXPECT_EQ(c.tenants[1].pool_size, 4u);
    EXPECT_EQ(c.tenants[1].sessions_per_worker, 32u);
    EXPECT_EQ(c.tenants[1].max_seats, 6u);
    EXPECT_EQ(c.tenants[1].grace_ms, 30000u);
    EXPECT_EQ((int)c.tenants[1].grace_policy, (int)DE_SESSION_GRACE_BOT);
    EXPECT_EQ(c.tenants[1].bot_level, 2u);
    EXPECT_STREQ(c.tenants[1].leaderboard, "wins");
}

TEST(config, refuses_bad_configs_naming_the_key) {
    static const char base[] = "database = \"d.db\"\n"
                               "signing_key_file = \"s.key\"\n"
                               "connect_key_file = \"c.key\"\n"
                               "public_address = \"127.0.0.1:7777\"\n"
                               "log_dir = \"logs\"\n";
    static const char tenant[] = "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\n";
    static const struct {
        const char *top;
        const char *tenant;
        const char *expect;
    } cases[] = {
        {"colour = 1\n", tenant, "colour: unknown key"},
        {"http_port = 70000\n", tenant, "http_port: must be 0 to 65535"},
        {"tick_ms = 0\n", tenant, "tick_ms"},
        {"isolation = \"thread\"\n", tenant, "isolation"},
        {"pipeline = 1\n", tenant, "pipeline: must be true or false"},
        {"pipeline = true\nisolation = \"in_process\"\n", tenant, "pipeline: needs isolation"},
        {"name = \"bad name\"\n", tenant, "name"},
        {"signing_key_store = \"x\"\n", tenant, "signing_key_file"},
        {"public_address = \"nocolon\"\n", tenant, "public_address"},
        {"", "", "tenant: at least one"},
        {"", "[[tenant]]\nplugin = \"p.so\"\n", "needs an id"},
        {"", "[[tenant]]\nid = \"alpha\"\n", "needs a plugin"},
        {"", "[[tenant]]\nid = \"Alpha\"\nplugin = \"p.so\"\n", "tenant[0].id"},
        {"", "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\npool_size = 0\n", "pool_size"},
        {"", "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\ngrace_ms = 10\n", "grace_ms"},
        {"", "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\ngrace_policy = \"x\"\n",
         "grace_policy"},
        {"", "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\nseats = 2\n", "unknown key"},
        {"", "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\n[[tenant]]\nid = \"alpha\"\n"
             "plugin = \"q.so\"\n",
         "listed twice"},
        {"database = 3\n", tenant, "database: must be a string"},
        {"database = \n", tenant, "t.toml"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        char text[2048];
        /* An override of a base key replaces it: TOML refuses a duplicate key. */
        const char *b = base;
        char trimmed[sizeof base];
        const char *eq = strchr(cases[i].top, ' ');
        if (eq) {
            const size_t kl = (size_t)(eq - cases[i].top);
            size_t o = 0;
            for (const char *line = base; *line;) {
                const char *nl = strchr(line, '\n');
                const size_t ll = (size_t)(nl - line) + 1;
                if (!(strncmp(line, cases[i].top, kl) == 0 && line[kl] == ' ')) {
                    memcpy(trimmed + o, line, ll);
                    o += ll;
                }
                line += ll;
            }
            trimmed[o] = 0;
            b = trimmed;
        }
        const int n = snprintf(text, sizeof text, "%s%s%s", b, cases[i].top, cases[i].tenant);
        ASSERT_GT(n, 0);
        static de_session_service_config c;
        const de_result r = de_session_service_config_parse(text, (size_t)n, "t.toml", &c);
        EXPECT_EQ(r, DE_ERR_PARSE);
        const de_error *e = de_error_last();
        const bool named = e && strstr(e->message, cases[i].expect) != NULL;
        if (!named)
            fprintf(stderr, "case %u: got \"%s\", want \"%s\"\n", (unsigned)i,
                    e ? e->message : "(none)", cases[i].expect);
        EXPECT_TRUE(named);
        EXPECT_EQ(c.tenant_count, 0u);
        de_error_clear();
    }
}

TEST(config, pipeline_key_parses) {
    static const char base[] = "database = \"d.db\"\n"
                               "signing_key_file = \"s.key\"\n"
                               "connect_key_file = \"c.key\"\n"
                               "public_address = \"127.0.0.1:7777\"\n"
                               "log_dir = \"logs\"\n";
    static const char tenant[] = "[[tenant]]\nid = \"alpha\"\nplugin = \"p.so\"\n";
    static const char *const tops[] = {"pipeline = true\n", "pipeline = true\nisolation = \"process\"\n",
                                       "pipeline = false\nisolation = \"in_process\"\n"};
    static const bool want[] = {true, true, false};
    for (size_t i = 0; i < 3; ++i) {
        char text[1024];
        const int n = snprintf(text, sizeof text, "%s%s%s", base, tops[i], tenant);
        ASSERT_GT(n, 0);
        static de_session_service_config c;
        ASSERT_EQ(de_session_service_config_parse(text, (size_t)n, "t.toml", &c), DE_OK);
        EXPECT_EQ(c.pipeline, want[i]);
    }
}

TEST(config, load_reports_a_missing_file) {
    static de_session_service_config c;
    EXPECT_EQ(de_session_service_config_load(TMPDIR_ "/no_such_config.toml", &c), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_session_service_config_parse(NULL, 0, NULL, NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

/* ---------- the service in-process ---------- */

static int get(de_session_service *s, const char *path, bt_resp *r) {
    char req[256];
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", path);
    memset(r, 0, sizeof *r);
    return bt_roundtrip(de__session_service_server(s), req, r) ? r->status : 0;
}

TEST(service, starts_serves_health_and_stops) {
    paths p;
    setup(&p, "run");
    char text[4096];
    const size_t n =
        make_config(&p, "in_process", "alpha", COUNT21_PLUGIN_PATH, text, sizeof text);
    ASSERT_GT(n, 0u);
    ASSERT_TRUE(write_file(p.config, text, n));
    static de_session_service_config c;
    ASSERT_EQ(de_session_service_config_load(p.config, &c), DE_OK);
    de_session_service *s = NULL;
    const de_result r = de_session_service_create(&c, &s);
    if (r == DE_ERR_UNSUPPORTED) {
        teardown(&p);
        SKIP("no UDP transport in this build");
    }
    ASSERT_EQ(r, DE_OK);
    EXPECT_GT(de_session_service_http_port(s), 0);
    EXPECT_GT(de_session_service_udp_port(s), 0);
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(de_session_service_tick(s, 1), DE_OK);
    static bt_resp resp;
    EXPECT_EQ(get(s, "/v1/_health", &resp), 200);
    EXPECT_EQ(get(s, "/v1/_session_health", &resp), 200);
    EXPECT_TRUE(strstr(resp.body, "\"id\":\"alpha\"") != NULL);
    EXPECT_TRUE(strstr(resp.body, "\"workers\":1") != NULL);
    EXPECT_TRUE(strstr(resp.body, "\"status\":\"ok\"") != NULL);
    de_session_service_destroy(s);
    teardown(&p);
}

TEST(service, refuses_a_tenant_missing_from_the_database) {
    paths p;
    setup(&p, "tenant");
    char text[4096];
    const size_t n = make_config(&p, "in_process", "beta", COUNT21_PLUGIN_PATH, text, sizeof text);
    static de_session_service_config c;
    ASSERT_EQ(de_session_service_config_parse(text, n, "t.toml", &c), DE_OK);
    de_session_service *s = NULL;
    const de_result r = de_session_service_create(&c, &s);
    if (r != DE_ERR_UNSUPPORTED) {
        EXPECT_EQ(r, DE_ERR_NOT_FOUND);
        const de_error *e = de_error_last();
        EXPECT_TRUE(e && strstr(e->message, "\"beta\"") != NULL);
    }
    EXPECT_TRUE(s == NULL);
    de_error_clear();
    teardown(&p);
}

TEST(service, refuses_a_bad_plugin_and_a_bad_key) {
    paths p;
    setup(&p, "plugin");
    char text[4096];
    size_t n = make_config(&p, "in_process", "alpha", TMPDIR_ "/no_such_plugin.so", text,
                           sizeof text);
    static de_session_service_config c;
    ASSERT_EQ(de_session_service_config_parse(text, n, "t.toml", &c), DE_OK);
    de_session_service *s = NULL;
    EXPECT_NE(de_session_service_create(&c, &s), DE_OK);
    const de_error *e = de_error_last();
    EXPECT_TRUE(e && strstr(e->message, "no_such_plugin") != NULL);
    EXPECT_TRUE(s == NULL);
    de_error_clear();

    /* A connect key of the wrong length. */
    ASSERT_TRUE(write_file(p.connect, k_connect, 16));
    n = make_config(&p, "in_process", "alpha", COUNT21_PLUGIN_PATH, text, sizeof text);
    ASSERT_EQ(de_session_service_config_parse(text, n, "t.toml", &c), DE_OK);
    EXPECT_EQ(de_session_service_create(&c, &s), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(s == NULL);
    de_error_clear();
    teardown(&p);
}

/* ---------- the executable ---------- */

#if !defined(_WIN32) && defined(DE_SESSION_HOST_EXE)
/* Starts the executable with `--config <config>`, stdout and stderr to files. */
static pid_t spawn_host(const char *config, const char *out, const char *err) {
    const pid_t pid = fork();
    if (pid == 0) {
        if (!freopen(out, "w", stdout) || !freopen(err, "w", stderr))
            _exit(126);
        execl(DE_SESSION_HOST_EXE, DE_SESSION_HOST_EXE, "--config", config, (char *)NULL);
        _exit(127);
    }
    return pid;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* Waits up to `max_ms` for the child; the exit status, or -1 (killed with SIGKILL then). */
static int wait_exit(pid_t pid, long max_ms) {
    int status = 0;
    for (long t = 0; t < max_ms; t += 20) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        sleep_ms(20);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}

static void read_text(const char *path, char *out, size_t cap) {
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    const size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
}

static int http_get(u16 port, const char *path, char *out, size_t cap) {
    char head[256];
    const int n = snprintf(head, sizeof head,
                           "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", path);
    const de_str pieces[1] = {{head, (size_t)n}};
    size_t len = 0;
    const int st = de__bc_exchange("127.0.0.1", port, pieces, 1, (de_str){NULL, 0}, 2000, out,
                                   cap - 1, &len);
    out[st == 0 ? len : 0] = 0;
    if (st != 0 || len < 12 || strncmp(out, "HTTP/1.1 ", 9) != 0) {
        fprintf(stderr, "GET %s on port %u: transport status %d, %u bytes: %.80s\n", path,
                (unsigned)port, st, (unsigned)len, out);
        return 0;
    }
    return atoi(out + 9);
}

TEST(host, bad_config_exits_2_with_a_clear_error) {
    char out[512], err[512], text[4096];
    snprintf(out, sizeof out, "%s/svc_bad_%ld.out", TMPDIR_, (long)getpid());
    snprintf(err, sizeof err, "%s/svc_bad_%ld.err", TMPDIR_, (long)getpid());

    pid_t pid = spawn_host(TMPDIR_ "/no_such_config.toml", out, err);
    ASSERT_GT(pid, 0);
    EXPECT_EQ(wait_exit(pid, 10000), 2);
    read_text(err, text, sizeof text);
    EXPECT_TRUE(strstr(text, "cannot open the config file") != NULL);

    char cfg[512];
    snprintf(cfg, sizeof cfg, "%s/svc_bad_%ld.toml", TMPDIR_, (long)getpid());
    static const char bad[] = "database = \"d.db\"\npool = 3\n";
    ASSERT_TRUE(write_file(cfg, bad, sizeof bad - 1));
    pid = spawn_host(cfg, out, err);
    ASSERT_GT(pid, 0);
    EXPECT_EQ(wait_exit(pid, 10000), 2);
    read_text(err, text, sizeof text);
    EXPECT_TRUE(strstr(text, ":2: pool: unknown key") != NULL);
    remove(cfg);
    remove(out);
    remove(err);
}

TEST(host, serves_health_and_stops_cleanly_on_a_signal) {
    paths p;
    setup(&p, "exe");
    char text[4096];
    const size_t n = make_config(&p, "default", "alpha", COUNT21_PLUGIN_PATH, text, sizeof text);
    ASSERT_GT(n, 0u);
    ASSERT_TRUE(write_file(p.config, text, n));
    char out[512], err[512];
    snprintf(out, sizeof out, "%s/svc_exe_%ld.out", TMPDIR_, (long)getpid());
    snprintf(err, sizeof err, "%s/svc_exe_%ld.err", TMPDIR_, (long)getpid());

    const int sigs[2] = {SIGTERM, SIGINT};
    for (int k = 0; k < 2; ++k) {
        remove(out); /* else the last run's ports could be read before the child truncates it */
        const pid_t pid = spawn_host(p.config, out, err);
        ASSERT_GT(pid, 0);
        unsigned http = 0, udp = 0;
        for (int t = 0; t < 500 && http == 0; ++t) {
            read_text(out, text, sizeof text);
            const char *at = strstr(text, "svc_test: http port ");
            if (!at || sscanf(at, "svc_test: http port %u, udp port %u", &http, &udp) != 2) {
                http = 0;
                int st;
                if (waitpid(pid, &st, WNOHANG) == pid)
                    break; /* it exited: see err */
                sleep_ms(20);
            }
        }
        if (http == 0) {
            read_text(err, text, sizeof text);
            fprintf(stderr, "de-session-host did not start: %s\n", text);
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            ASSERT_GT(http, 0u);
        }
        EXPECT_GT(udp, 0u);
        static char body[8192];
        EXPECT_EQ(http_get((u16)http, "/v1/_health", body, sizeof body), 200);
        int hs = 0;
        for (int t = 0; t < 100 && hs != 200; ++t) { /* the forked worker may still be starting */
            hs = http_get((u16)http, "/v1/_session_health", body, sizeof body);
            if (hs != 200)
                sleep_ms(20);
        }
        EXPECT_EQ(hs, 200);
        EXPECT_TRUE(strstr(body, "\"id\":\"alpha\"") != NULL);
        ASSERT_EQ(kill(pid, sigs[k]), 0);
        EXPECT_EQ(wait_exit(pid, 15000), 0);
    }
    remove(out);
    remove(err);
    teardown(&p);
}
#endif
