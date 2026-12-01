/*
 * main.c: `de-session-host`, the headless session host service (DENG-1089, Disegno DBE-R16).
 *
 *   de-session-host [run] --config <file>
 *   de-session-host check --config <file>
 *   de-session-host install --name <service> --exe <path> [--display-name <text>]
 *                           [--account <account>] [--dry-run] -- --config <file>
 *   de-session-host reconfigure --name <service> --exe <path> [--account <account>]
 *                               [--dry-run] -- --config <file>
 *   de-session-host uninstall --name <service>
 *
 * `run` loads the config (include/dengine/de_session_service.h has the format), starts the
 * backend, the plug-ins, the session pool and the UDP socket, prints the bound ports and runs
 * until SIGTERM or SIGINT (a service stop on Windows). `check` only parses the config.
 * install, reconfigure and uninstall use the de_backend service helpers, as de-backend-service
 * does (DENG-1107). They work on Windows only; README.md is the runbook, with a systemd unit for
 * Linux. `--dry-run` prints the service command line and changes nothing. The service name must
 * be the `name` of the config file, and the config path must be absolute.
 *
 * Exit codes: 0 after a clean stop or a good check, 1 when the service fails to start or run,
 * 2 for a usage error or a missing or bad config file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dengine/de_backend.h"
#include "dengine/de_session_pool.h"
#include "dengine/de_session_service.h"

static void usage(void) {
    fputs("usage: de-session-host [run] --config <file>\n"
          "       de-session-host check --config <file>\n"
          "       de-session-host install --name <service> --exe <path>\n"
          "           [--display-name <text>] [--account <account>] [--dry-run] -- --config <file>\n"
          "       de-session-host reconfigure --name <service> --exe <path>\n"
          "           [--account <account>] [--dry-run] -- --config <file>\n"
          "       de-session-host uninstall --name <service>\n",
          stderr);
}

static int fail(const char *what, int code) {
    const de_error *e = de_error_last();
    fprintf(stderr, "de-session-host: %s: %s\n", what, e ? e->message : "failed");
    return code;
}

/* ---------- install, reconfigure, uninstall ---------- */

static bool path_is_absolute(const char *p) {
    return p[0] == '/' || p[0] == '\\' ||
           (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' &&
            (p[2] == '\\' || p[2] == '/'));
}

static int cmd_install(int argc, char **argv, bool reconfigure) {
    de_backend_service_install_desc d = {0};
    bool dry_run = false;
    int i = 0;
    for (; i < argc; ++i) {
        if (strcmp(argv[i], "--") == 0)
            break;
        if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
            continue;
        }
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
        ++i;
    }
    /* The run options are exactly `--config <file>`. */
    if (!d.name || !d.exe_path || i + 3 != argc || strcmp(argv[i + 1], "--config") != 0) {
        usage();
        return 2;
    }
    const char *path = argv[i + 2];
    if (strchr(path, '"')) {
        fprintf(stderr, "de-session-host: the config path holds a quote\n");
        return 2;
    }
    if (!path_is_absolute(path)) {
        fprintf(stderr, "de-session-host: the service needs an absolute --config path\n");
        return 2;
    }
    /* Check the config now, so a typo fails here and not at the first service start. */
    static de_session_service_config cfg;
    if (de_session_service_config_load(path, &cfg) != DE_OK)
        return fail("bad config", 2);
    if (strcmp(cfg.name, d.name) != 0) {
        fprintf(stderr, "de-session-host: --name %s differs from the config name %s\n", d.name,
                cfg.name);
        return 2;
    }
    char args[1280];
    const int w = snprintf(args, sizeof args, strchr(path, ' ') ? "run --config \"%s\"" : "run --config %s",
                           path);
    if (w < 0 || (size_t)w >= sizeof args) {
        fprintf(stderr, "de-session-host: the config path is too long\n");
        return 2;
    }
    d.arguments = args;
    d.description = "Playfoil session host (de_session_service): game sessions, UDP and lobbies.";
    if (dry_run) {
        printf("dry run: would %s %s: \"%s\" %s\n", reconfigure ? "reconfigure" : "install", d.name,
               d.exe_path, args);
        return 0;
    }
    const de_result r =
        reconfigure ? de_backend_service_reconfigure(&d) : de_backend_service_install(&d);
    if (r != DE_OK)
        return fail(reconfigure ? "reconfigure" : "install", 1);
    printf("%s %s\n", reconfigure ? "reconfigured" : "installed", d.name);
    return 0;
}

static int cmd_uninstall(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[0], "--name") != 0) {
        usage();
        return 2;
    }
    if (de_backend_service_uninstall(argv[1]) != DE_OK)
        return fail("uninstall", 1);
    printf("uninstalled %s\n", argv[1]);
    return 0;
}

int main(int argc, char **argv) {
    int worker_exit = 0; /* Windows: this executable is also the pool's worker process */
    if (de_session_pool_worker_main(&worker_exit))
        return worker_exit;
    if (argc >= 2 && strcmp(argv[1], "install") == 0)
        return cmd_install(argc - 2, argv + 2, false);
    if (argc >= 2 && strcmp(argv[1], "reconfigure") == 0)
        return cmd_install(argc - 2, argv + 2, true);
    if (argc >= 2 && strcmp(argv[1], "uninstall") == 0)
        return cmd_uninstall(argc - 2, argv + 2);
    int i = 1;
    bool check = false;
    if (i < argc && strcmp(argv[i], "run") == 0) {
        ++i;
    } else if (i < argc && strcmp(argv[i], "check") == 0) {
        check = true;
        ++i;
    }
    const char *path = NULL;
    for (; i < argc; ++i) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc && !path) {
            path = argv[++i];
        } else {
            usage();
            return 2;
        }
    }
    if (!path) {
        usage();
        return 2;
    }
    static de_session_service_config cfg;
    if (de_session_service_config_load(path, &cfg) != DE_OK)
        return fail("bad config", 2);
    if (check) {
        printf("%s: config ok (%u tenants)\n", path, (unsigned)cfg.tenant_count);
        return 0;
    }
    if (de_session_service_run(&cfg) != DE_OK)
        return fail("stopped with an error", 1);
    return 0;
}
