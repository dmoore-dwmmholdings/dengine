/*
 * main.c: `de-backend-service`, the reference host for de_backend (DENG-995, Disegno DBE-R46).
 *
 *   de-backend-service run --db <file> (--signing-key-file <file> | --signing-key-store <name>)
 *                          [--kid <id>] [--bind <addr>]
 *                          [--port <n>] [--admin-network <cidr>]... [--trusted-proxy <cidr>]...
 *                          [--name <service>]
 *   de-backend-service install --name <service> --exe <path> [--display-name <text>]
 *                              [--account <account>] -- <run options>
 *   de-backend-service reconfigure --name <service> --exe <path> [--account <account>]
 *                                  -- <run options>
 *   de-backend-service uninstall --name <service>
 *
 * `run` composes the server (health route and API spec on), rate limits, auth, tenancy, content,
 * profiles, lobbies, leaderboards, saves and the admin routes, then hands the process to
 * de_backend_service_run: the service control manager on Windows, SIGTERM/SIGINT elsewhere.
 * install, reconfigure and uninstall are Windows only (README.md is the runbook). The signing key
 * is read with de_backend_secret_file_read, or from the OS secret store with
 * de_backend_secret_store_read (DENG-1054, DBE-R31), and never printed.
 */
#define _CRT_SECURE_NO_WARNINGS /* strncpy */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dengine/de_backend.h"

#define LIST_MAX 16u

typedef struct host_opts {
    const char *name;
    const char *db;
    const char *key_file;
    const char *key_store;
    const char *kid;
    const char *bind;
    u16 port;
    const char *networks[LIST_MAX];
    u32 network_count;
    const char *proxies[LIST_MAX];
    u32 proxy_count;
} host_opts;

typedef struct host {
    host_opts o;
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_content *content;
    de_backend_profiles *profiles;
    de_backend_lobbies *lobbies;
    de_backend_leaderboards *boards;
    de_backend_session_host_api *shapi;
    de_backend_saves *saves;
    de_backend_admin *admin;
} host;

static void usage(void) {
    fputs("usage: de-backend-service run --db <file>\n"
          "           (--signing-key-file <file> | --signing-key-store <name>) [--kid <id>]\n"
          "           [--bind <addr>] [--port <n>] [--admin-network <cidr>]...\n"
          "           [--trusted-proxy <cidr>]... [--name <service>]\n"
          "       de-backend-service install --name <service> --exe <path>\n"
          "           [--display-name <text>] [--account <account>] -- <run options>\n"
          "       de-backend-service reconfigure --name <service> --exe <path>\n"
          "           [--account <account>] -- <run options>\n"
          "       de-backend-service uninstall --name <service>\n",
          stderr);
}

static int fail(const char *what) {
    const de_error *e = de_error_last();
    fprintf(stderr, "de-backend-service: %s: %s\n", what, e ? e->message : "failed");
    return 1;
}

/* ---------- run ---------- */

static void host_stop(void *user) {
    host *h = (host *)user;
    de_backend_saves_destroy(h->saves);
    de_backend_session_host_api_destroy(h->shapi);
    de_backend_leaderboards_destroy(h->boards);
    de_backend_lobbies_destroy(h->lobbies);
    de_backend_profiles_destroy(h->profiles);
    de_backend_content_destroy(h->content);
    de_backend_tenancy_destroy(h->tc);
    de_backend_auth_destroy(h->auth);
    de_backend_ratelimit_destroy(h->rl);
    de_backend_admin_destroy(h->admin);
    de_backend_server_destroy(h->srv);
    const host_opts o = h->o;
    memset(h, 0, sizeof *h);
    h->o = o;
}

static de_result host_start(void *user) {
    host *h = (host *)user;
    u8 secret[64];
    u32 secret_len = 0;
    if (h->o.key_store)
        DE_TRY(de_backend_secret_store_read(h->o.key_store, secret, sizeof secret, &secret_len));
    else
        DE_TRY(de_backend_secret_file_read(h->o.key_file, secret, sizeof secret, &secret_len));
    if (secret_len < 32) {
        memset(secret, 0, sizeof secret);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "the signing key must be 32 to 64 bytes");
    }
    const de_backend_signing_key key = {h->o.kid ? h->o.kid : "k1", secret, secret_len};

    de_backend_server_desc sd = {0};
    sd.db_path = h->o.db;
    sd.bind_address = h->o.bind;
    sd.port = h->o.port;
    sd.allow_non_loopback = true; /* the bind address is the operator's choice; see README.md */
    sd.enable_health = true;
    sd.enable_api_spec = true;
    de_result r = de_backend_server_create(&sd, &h->srv);

    de_backend_ratelimit_desc rd = {0};
    rd.trusted_proxies = h->o.proxy_count ? h->o.proxies : NULL;
    rd.trusted_proxy_count = h->o.proxy_count;
    if (r == DE_OK)
        r = de_backend_ratelimit_create(h->srv, &rd, &h->rl);
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    if (r == DE_OK)
        r = de_backend_auth_create(h->srv, &ad, &h->auth);
    memset(secret, 0, sizeof secret); /* auth copied it */
    de_backend_tenancy_desc td = {0};
    td.auth = h->auth;
    td.ratelimit = h->rl;
    if (r == DE_OK)
        r = de_backend_tenancy_create(h->srv, &td, &h->tc);
    de_backend_content_desc cd = {0};
    cd.auth = h->auth;
    cd.tenancy = h->tc;
    if (r == DE_OK)
        r = de_backend_content_create(h->srv, &cd, &h->content);
    de_backend_profiles_desc pd = {0};
    pd.auth = h->auth;
    pd.tenancy = h->tc;
    pd.content = h->content;
    if (r == DE_OK)
        r = de_backend_profiles_create(h->srv, &pd, &h->profiles);
    de_backend_lobbies_desc ld = {0};
    ld.auth = h->auth;
    ld.tenancy = h->tc;
    ld.content = h->content;
    if (r == DE_OK)
        r = de_backend_lobbies_create(h->srv, &ld, &h->lobbies);
    de_backend_leaderboards_desc bd = {0};
    bd.tenancy = h->tc;
    if (r == DE_OK)
        r = de_backend_leaderboards_create(h->srv, &bd, &h->boards);
    const de_backend_session_host_api_desc shd = {h->auth, h->lobbies, h->boards};
    if (r == DE_OK)
        r = de_backend_session_host_api_create(h->srv, &shd, &h->shapi);
    de_backend_saves_desc vd = {0};
    vd.tenancy = h->tc;
    if (r == DE_OK)
        r = de_backend_saves_create(h->srv, &vd, &h->saves);
    de_backend_admin_desc md = {0};
    md.tenancy = h->tc;
    md.allowed_networks = h->o.network_count ? h->o.networks : NULL;
    md.allowed_network_count = h->o.network_count;
    md.trusted_proxies = h->o.proxy_count ? h->o.proxies : NULL;
    md.trusted_proxy_count = h->o.proxy_count;
    if (r == DE_OK)
        r = de_backend_admin_create(h->srv, &md, &h->admin);
    if (r == DE_OK)
        r = de_backend_tenancy_load(h->tc);
    if (r == DE_OK)
        r = de_backend_server_listen(h->srv);
    if (r != DE_OK) {
        const de_error *last = de_error_last();
        de_error saved;
        if (last)
            saved = *last;
        host_stop(h);
        if (!last)
            return r;
        return de_error_set_(saved.result, saved.file, saved.line, saved.function, "%s",
                             saved.message);
    }
    fprintf(stderr, "de-backend-service: %s listening on port %u\n", h->o.name,
            (unsigned)de_backend_server_port(h->srv));
    return DE_OK;
}

static de_result host_tick(void *user, u32 timeout_ms) {
    host *h = (host *)user;
    return de_backend_server_poll(h->srv, timeout_ms);
}

/* Parses the run options; returns false (after usage) on a bad one. */
static bool parse_run(int argc, char **argv, host_opts *o) {
    memset(o, 0, sizeof *o);
    o->name = "de_backend";
    o->bind = "127.0.0.1";
    o->port = 8443;
    for (int i = 0; i < argc; ++i) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) {
            fprintf(stderr, "de-backend-service: %s needs a value\n", a);
            return false;
        }
        ++i;
        if (strcmp(a, "--db") == 0) {
            o->db = v;
        } else if (strcmp(a, "--signing-key-file") == 0 && !o->key_file) {
            o->key_file = v;
        } else if (strcmp(a, "--signing-key-store") == 0 && !o->key_store) {
            o->key_store = v;
        } else if (strcmp(a, "--kid") == 0) {
            o->kid = v;
        } else if (strcmp(a, "--bind") == 0) {
            o->bind = v;
        } else if (strcmp(a, "--name") == 0) {
            o->name = v;
        } else if (strcmp(a, "--port") == 0) {
            char *end = NULL;
            const unsigned long p = strtoul(v, &end, 10);
            if (!end || *end || p == 0 || p > 65535) {
                fprintf(stderr, "de-backend-service: bad --port\n");
                return false;
            }
            o->port = (u16)p;
        } else if (strcmp(a, "--admin-network") == 0 && o->network_count < LIST_MAX) {
            o->networks[o->network_count++] = v;
        } else if (strcmp(a, "--trusted-proxy") == 0 && o->proxy_count < LIST_MAX) {
            o->proxies[o->proxy_count++] = v;
        } else {
            fprintf(stderr, "de-backend-service: unknown or repeated option %s\n", a);
            return false;
        }
    }
    if (!o->db || (!o->key_file == !o->key_store)) {
        fprintf(stderr, "de-backend-service: run needs --db and one of --signing-key-file or "
                        "--signing-key-store\n");
        return false;
    }
    return true;
}

static int cmd_run(int argc, char **argv) {
    host h;
    memset(&h, 0, sizeof h);
    if (!parse_run(argc, argv, &h.o)) {
        usage();
        return 2;
    }
    de_backend_service_desc d = {0};
    d.name = h.o.name;
    d.start = host_start;
    d.tick = host_tick;
    d.stop = host_stop;
    d.user = &h;
    if (de_backend_service_run(&d) != DE_OK)
        return fail("run");
    return 0;
}

/* ---------- install, reconfigure, uninstall ---------- */

static int cmd_install(int argc, char **argv, bool reconfigure) {
    de_backend_service_install_desc d = {0};
    int i = 0;
    for (; i < argc; i += 2) {
        if (strcmp(argv[i], "--") == 0)
            break;
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) {
            usage();
            return 2;
        }
        if (strcmp(argv[i], "--name") == 0)
            d.name = v;
        else if (strcmp(argv[i], "--exe") == 0)
            d.exe_path = v;
        else if (strcmp(argv[i], "--account") == 0)
            d.account = v;
        else if (!reconfigure && strcmp(argv[i], "--display-name") == 0)
            d.display_name = v;
        else {
            usage();
            return 2;
        }
    }
    if (!d.name || !d.exe_path || i >= argc) {
        usage();
        return 2;
    }
    /* Check the run options now, so a typo fails here and not at the first service start. */
    host_opts check;
    if (!parse_run(argc - i - 1, argv + i + 1, &check)) {
        usage();
        return 2;
    }
    char args[1536];
    size_t n = (size_t)snprintf(args, sizeof args, "run --name %s", d.name);
    for (int k = i + 1; k < argc; ++k) {
        if (strchr(argv[k], '"')) {
            fprintf(stderr, "de-backend-service: an option holds a quote\n");
            return 2;
        }
        const bool quote = strchr(argv[k], ' ') != NULL;
        const int w = snprintf(args + n, sizeof args - n, quote ? " \"%s\"" : " %s", argv[k]);
        if (w < 0 || (size_t)w >= sizeof args - n) {
            fprintf(stderr, "de-backend-service: the run options are too long\n");
            return 2;
        }
        n += (size_t)w;
    }
    d.arguments = args;
    d.description = "Playfoil backend (de_backend): API, sign-in, content and play services.";
    const de_result r =
        reconfigure ? de_backend_service_reconfigure(&d) : de_backend_service_install(&d);
    if (r != DE_OK)
        return fail(reconfigure ? "reconfigure" : "install");
    printf("%s %s\n", reconfigure ? "reconfigured" : "installed", d.name);
    return 0;
}

static int cmd_uninstall(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[0], "--name") != 0) {
        usage();
        return 2;
    }
    if (de_backend_service_uninstall(argv[1]) != DE_OK)
        return fail("uninstall");
    printf("uninstalled %s\n", argv[1]);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "run") == 0)
        return cmd_run(argc - 2, argv + 2);
    if (strcmp(cmd, "install") == 0)
        return cmd_install(argc - 2, argv + 2, false);
    if (strcmp(cmd, "reconfigure") == 0)
        return cmd_install(argc - 2, argv + 2, true);
    if (strcmp(cmd, "uninstall") == 0)
        return cmd_uninstall(argc - 2, argv + 2);
    usage();
    return 2;
}
