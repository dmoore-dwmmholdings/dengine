/*
 * main.c: `de-session-host`, the headless session host service (DENG-1089, Disegno DBE-R16).
 *
 *   de-session-host [run] --config <file>
 *   de-session-host check --config <file>
 *
 * `run` loads the config (include/dengine/de_session_service.h has the format), starts the
 * backend, the plug-ins, the session pool and the UDP socket, prints the bound ports and runs
 * until SIGTERM or SIGINT (a service stop on Windows). `check` only parses the config.
 *
 * Exit codes: 0 after a clean stop or a good check, 1 when the service fails to start or run,
 * 2 for a usage error or a missing or bad config file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dengine/de_session_service.h"

static void usage(void) {
    fputs("usage: de-session-host [run] --config <file>\n"
          "       de-session-host check --config <file>\n",
          stderr);
}

static int fail(const char *what, int code) {
    const de_error *e = de_error_last();
    fprintf(stderr, "de-session-host: %s: %s\n", what, e ? e->message : "failed");
    return code;
}

int main(int argc, char **argv) {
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
