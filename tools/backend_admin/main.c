/*
 * main.c: the `de-backend-admin` command line (DENG-949, Disegno DBE-R11). A thin front end: the
 * commands are de_backend_admin_run (src/backend/admin_cli.c).
 *
 *   de-backend-admin [--server host:port] [--token-file <file>] <command> ...
 *
 * The server defaults to $DE_BACKEND_ADMIN_ADDR. The operator's access token comes from
 * --token-file or $DE_BACKEND_ADMIN_TOKEN; it is never printed. Every change needs
 * `--reason <text>`, which the service writes to its audit log; `audit` and `audit-verify` read
 * that log (DENG-957, DBE-R36, DBE-R37).
 *
 *   de-backend-admin backup run|tick|status|prune|restore|restore-tenant|verify ...
 *
 * runs on the backend host itself, without the service (DENG-992, DBE-R38): the backup key
 * comes from --key-file or $DE_BACKEND_BACKUP_KEY and is never printed.
 */
#define _CRT_SECURE_NO_WARNINGS /* fopen, getenv */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dengine/de_backend.h"

static de_result read_file(void *user, const char *path, char **data, size_t *len) {
    (void)user;
    FILE *f = fopen(path, "rb");
    if (!f)
        return DE_FAIL(DE_ERR_IO, "cannot open the file");
    size_t cap = 4096, n = 0;
    char *buf = (char *)malloc(cap);
    while (buf) {
        if (n == cap) {
            if (cap >= (64u << 20)) {
                free(buf);
                buf = NULL;
                break;
            }
            char *nb = (char *)realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
            cap *= 2;
        }
        const size_t k = fread(buf + n, 1, cap - n, f);
        if (k == 0)
            break;
        n += k;
    }
    const int bad = ferror(f);
    fclose(f);
    if (!buf || bad) {
        free(buf);
        return DE_FAIL(DE_ERR_IO, "cannot read the file");
    }
    *data = buf;
    *len = n;
    return DE_OK;
}

static void free_file(void *user, char *data, size_t len) {
    (void)user;
    (void)len;
    free(data);
}

static de_result write_file(void *user, const char *path, de_str data) {
    (void)user;
    FILE *f = fopen(path, "wb");
    if (!f)
        return DE_FAIL(DE_ERR_IO, "cannot create the file");
    const size_t k = data.len ? fwrite(data.ptr, 1, data.len, f) : 0;
    const int bad = fclose(f);
    if (k != data.len || bad)
        return DE_FAIL(DE_ERR_IO, "cannot write the file");
    return DE_OK;
}

static void out(void *user, const char *text) {
    (void)user;
    fputs(text, stdout);
}

static void err(void *user, const char *text) {
    (void)user;
    fputs(text, stderr);
}

int main(int argc, char **argv) {
    const char *server = getenv("DE_BACKEND_ADMIN_ADDR");
    const char *token_file = NULL;
    int i = 1;
    while (i + 1 < argc && strncmp(argv[i], "--", 2) == 0) {
        if (strcmp(argv[i], "--server") == 0)
            server = argv[i + 1];
        else if (strcmp(argv[i], "--token-file") == 0)
            token_file = argv[i + 1];
        else
            break;
        i += 2;
    }
    char token[4096] = {0};
    if (token_file) {
        char *data = NULL;
        size_t len = 0;
        if (read_file(NULL, token_file, &data, &len) != DE_OK || len >= sizeof token) {
            de_error_clear();
            free(data);
            fputs("error: cannot read the token file\n", stderr);
            return 1;
        }
        memcpy(token, data, len);
        free(data);
        while (len && (token[len - 1] == '\n' || token[len - 1] == '\r' || token[len - 1] == ' '))
            token[--len] = '\0';
    } else {
        const char *t = getenv("DE_BACKEND_ADMIN_TOKEN");
        if (t && strlen(t) < sizeof token)
            memcpy(token, t, strlen(t) + 1);
    }
    if (i < argc && strcmp(argv[i], "backup") == 0) {
        memset(token, 0, sizeof token);
        de_backend_admin_io bio = {NULL, read_file, free_file, write_file, out, err, NULL, NULL};
        const int brc = de_backend_backup_cli(argc - i, (const char *const *)(argv + i), &bio,
                                              getenv("DE_BACKEND_BACKUP_KEY"), (i64)time(NULL));
        fflush(stdout);
        fflush(stderr);
        return brc;
    }
    if (!server || !server[0]) {
        fputs("error: set --server host:port or DE_BACKEND_ADMIN_ADDR\n", stderr);
        return 2;
    }
    /* argv for de_backend_admin_run: the program name, then the command. */
    argv[i - 1] = argv[0];
    de_backend_admin_io io = {de_backend_admin_http_send, read_file, free_file, write_file,
                              out, err, token[0] ? token : NULL, (void *)server};
    const int rc = de_backend_admin_run(argc - (i - 1), (const char *const *)(argv + i - 1), &io);
    memset(token, 0, sizeof token);
    fflush(stdout);
    fflush(stderr);
    return rc;
}
