/* admin_cli.c: the de-backend-admin command line (DENG-949, Disegno DBE-R11; DENG-957, DBE-R36).
 *
 * Operators change tenants while the service runs: every command is one or two calls to the
 * /v1/_admin routes of tenancy.c, so the service never restarts. The host (tools/backend_admin)
 * gives the I/O; tests run de_backend_admin_run in-process with their own `send`. The access
 * token is never printed. Every change carries `--reason <text>`, which goes to the service as
 * ?reason= and into the audit log; `audit` and `audit-verify` read the log (DBE-R37). */
#define _CRT_SECURE_NO_WARNINGS /* strncat, sscanf (bounded uses) */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>

#define REPLY_CAP   (16u * 1024u * 1024u)
#define PATH_CAP    2048u
#define REASON_MAX  500u
#define ARGS_MAX    16
#define HTTP_TIMEOUT_MS 30000

static const char *last_error(void) {
    const de_error *e = de_error_last();
    return e ? e->message : "unknown error";
}

typedef struct cli {
    const de_backend_admin_io *io;
    char *reply;
    size_t reply_len;
    u16 status;
    const char *reason; /* --reason, NULL when not given */
} cli;

static void outf(const cli *c, bool err, const char *fmt, const char *a, const char *b) {
    char line[1024];
    snprintf(line, sizeof line, fmt, a ? a : "", b ? b : "");
    if (err) {
        if (c->io->err)
            c->io->err(c->io->user, line);
    } else if (c->io->out) {
        c->io->out(c->io->user, line);
    }
}

static int usage(const cli *c) {
    outf(c, true,
         "usage: de-backend-admin validate|apply <config.json> | list | show|suspend|resume <id>\n"
         "       remove <id> --export <file> [--yes] | remove <id> --confirm <code>\n"
         "       grant-role|revoke-role <tenant> <account_id> <role>\n"
         "       grant-operator|revoke-operator <account_id>\n"
         "       audit [--tenant <id>|deployment] [--limit <n>] [--cursor <c>] | audit-verify\n"
         "every change (apply, suspend, resume, remove, grant-*, revoke-*) needs --reason <text>\n"
         "%s%s",
         NULL, NULL);
    return 2;
}

static bool chars_ok(const char *s, size_t min, size_t max, const char *extra, bool upper) {
    const size_t n = strlen(s);
    if (n < min || n > max)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const char ch = s[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            (upper && ch >= 'A' && ch <= 'Z') || (extra && ch && strchr(extra, ch)))
            continue;
        return false;
    }
    return true;
}

static bool tenant_ok(const char *s) {
    return chars_ok(s, 2, 32, "_-", false) && s[0] >= 'a' && s[0] <= 'z';
}

static bool account_ok(const char *s) {
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9')
            return false;
    }
    return s[0] != '\0' && strlen(s) <= 18;
}

/* Sends one request; prints the reply (out on 2xx, err otherwise). Returns the exit code. */
static int call(cli *c, const char *method, const char *path_in, de_str body, bool print) {
    char path[PATH_CAP + 3 * REASON_MAX + 16];
    snprintf(path, sizeof path, "%s", path_in);
    if (c->reason && strcmp(method, "GET") != 0 && !strstr(path_in, "dry_run=true")) {
        strncat(path, strchr(path_in, '?') ? "&reason=" : "?reason=",
                sizeof path - strlen(path) - 1);
        size_t n = strlen(path);
        static const char k_hex[] = "0123456789ABCDEF";
        for (const unsigned char *p = (const unsigned char *)c->reason; *p && n + 4 < sizeof path;
             ++p) {
            const unsigned char ch = *p;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                path[n++] = (char)ch;
            } else {
                path[n++] = '%';
                path[n++] = k_hex[ch >> 4];
                path[n++] = k_hex[ch & 15];
            }
        }
        path[n] = '\0';
    }
    c->reply_len = 0;
    c->status = 0;
    if (c->io->send(c->io->user, method, path, c->io->token, body, &c->status, c->reply,
                    REPLY_CAP - 1, &c->reply_len) != DE_OK) {
        outf(c, true, "error: %s: %s\n", path, last_error());
        de_error_clear();
        return 1;
    }
    if (c->reply_len > REPLY_CAP - 1) {
        outf(c, true, "error: %s: the reply is too large%s\n", path, NULL);
        return 1;
    }
    c->reply[c->reply_len] = '\0';
    const bool ok = c->status >= 200 && c->status < 300;
    char st[16];
    snprintf(st, sizeof st, "%u", (unsigned)c->status);
    if (!ok) {
        outf(c, true, "error: HTTP %s: ", st, NULL);
        if (c->io->err)
            c->io->err(c->io->user, c->reply_len ? c->reply : "(no body)");
        outf(c, true, "\n%s%s", NULL, NULL);
        return 1;
    }
    if (print) {
        if (c->reply_len && c->io->out) {
            c->io->out(c->io->user, c->reply);
            c->io->out(c->io->user, "\n");
        } else {
            outf(c, false, "ok (HTTP %s)\n", st, NULL);
        }
    }
    return 0;
}

/* Reads the config file and finds its "id" (the request path names the tenant). */
static int config_cmd(cli *c, const char *file, bool dry_run) {
    char *data = NULL;
    size_t len = 0;
    if (c->io->read_file(c->io->user, file, &data, &len) != DE_OK) {
        outf(c, true, "error: cannot read %s: %s\n", file, last_error());
        de_error_clear();
        return 1;
    }
    const de_str text = {data, len};
    char id[40] = {0};
    de_backend_json_doc *doc = NULL;
    de_backend_json_error perr = {0, NULL};
    if (de_backend_json_parse(de_heap_allocator(), text, 0, &doc, &perr) != DE_OK) {
        de_error_clear();
        char at[32];
        snprintf(at, sizeof at, "%llu", (unsigned long long)perr.offset);
        outf(c, true, "error: %s is not valid JSON (byte %s); nothing was changed\n", file, at);
        c->io->free_file(c->io->user, data, len);
        return 1;
    }
    const de_backend_json *v = de_backend_json_get(de_backend_json_doc_root(doc), "id");
    if (v && de_backend_json_type_of(v) == DE_BACKEND_JSON_STRING) {
        const de_str s = de_backend_json_string(v);
        if (s.len < sizeof id)
            memcpy(id, s.ptr, s.len);
    }
    de_backend_json_doc_destroy(doc);
    if (!tenant_ok(id)) {
        outf(c, true, "error: %s: \"id\" must be a tenant id (^[a-z][a-z0-9_-]{1,31}$)%s\n", file,
             NULL);
        c->io->free_file(c->io->user, data, len);
        return 1;
    }
    char path[PATH_CAP];
    snprintf(path, sizeof path, "/v1/_admin/tenants/%s%s", id, dry_run ? "?dry_run=true" : "");
    const int rc = call(c, "PUT", path, text, true);
    c->io->free_file(c->io->user, data, len);
    return rc;
}

/* Finds "removal_code" in an export reply. */
static bool removal_code(const cli *c, char out[64]) {
    de_backend_json_doc *doc = NULL;
    if (de_backend_json_parse(de_heap_allocator(), (de_str){c->reply, c->reply_len}, 0, &doc,
                              NULL) != DE_OK) {
        de_error_clear();
        return false;
    }
    const de_backend_json *v = de_backend_json_get(de_backend_json_doc_root(doc), "removal_code");
    bool ok = false;
    if (v && de_backend_json_type_of(v) == DE_BACKEND_JSON_STRING) {
        const de_str s = de_backend_json_string(v);
        if (s.len > 0 && s.len < 64) {
            memcpy(out, s.ptr, s.len);
            out[s.len] = '\0';
            ok = true;
        }
    }
    de_backend_json_doc_destroy(doc);
    return ok;
}

static int remove_cmd(cli *c, int argc, const char *const *argv) {
    const char *id = argv[2];
    char path[PATH_CAP];
    if (argc == 5 && strcmp(argv[3], "--confirm") == 0) {
        if (!chars_ok(argv[4], 1, 63, "_-", true))
            return usage(c);
        snprintf(path, sizeof path, "/v1/_admin/tenants/%s?confirm=%s", id, argv[4]);
        const int rc = call(c, "DELETE", path, (de_str){NULL, 0}, false);
        if (rc == 0)
            outf(c, false, "removed tenant %s%s\n", id, NULL);
        return rc;
    }
    const bool yes = argc == 6 && strcmp(argv[5], "--yes") == 0;
    if (!(argc == 5 || yes) || strcmp(argv[3], "--export") != 0)
        return usage(c);
    snprintf(path, sizeof path, "/v1/_admin/tenants/%s/export", id);
    int rc = call(c, "POST", path, (de_str){NULL, 0}, false);
    if (rc)
        return rc;
    char code[64];
    if (!removal_code(c, code)) {
        outf(c, true, "error: the export reply has no removal code%s%s\n", NULL, NULL);
        return 1;
    }
    if (c->io->write_file(c->io->user, argv[4], (de_str){c->reply, c->reply_len}) != DE_OK) {
        outf(c, true, "error: cannot write %s: %s; nothing was removed\n", argv[4],
             last_error());
        de_error_clear();
        return 1;
    }
    outf(c, false, "exported tenant %s to %s\n", id, argv[4]);
    if (!yes) {
        outf(c, false, "to remove it (within 10 minutes): de-backend-admin remove %s --confirm %s\n",
             id, code);
        return 0;
    }
    snprintf(path, sizeof path, "/v1/_admin/tenants/%s?confirm=%s", id, code);
    rc = call(c, "DELETE", path, (de_str){NULL, 0}, false);
    if (rc == 0)
        outf(c, false, "removed tenant %s%s\n", id, NULL);
    return rc;
}

/* True when the reply's "ok" member is true (audit-verify). */
static bool reply_ok(const cli *c) {
    de_backend_json_doc *doc = NULL;
    if (de_backend_json_parse(de_heap_allocator(), (de_str){c->reply, c->reply_len}, 0, &doc,
                              NULL) != DE_OK) {
        de_error_clear();
        return false;
    }
    const de_backend_json *v = de_backend_json_get(de_backend_json_doc_root(doc), "ok");
    const bool ok = v && de_backend_json_type_of(v) == DE_BACKEND_JSON_TRUE;
    de_backend_json_doc_destroy(doc);
    return ok;
}

static int audit_cmd(cli *c, int argc, const char *const *argv) {
    char path[PATH_CAP];
    snprintf(path, sizeof path, "/v1/_admin/audit");
    char sep = '?';
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 >= argc)
            return usage(c);
        const char *k = argv[i], *v = argv[i + 1];
        const char *name = NULL;
        if (strcmp(k, "--tenant") == 0 && (tenant_ok(v) || strcmp(v, "deployment") == 0))
            name = "tenant";
        else if (strcmp(k, "--limit") == 0 && account_ok(v) && strlen(v) <= 4)
            name = "limit";
        else if (strcmp(k, "--cursor") == 0 && chars_ok(v, 1, 128, "_-=", true))
            name = "cursor";
        if (!name)
            return usage(c);
        const size_t n = strlen(path);
        snprintf(path + n, sizeof path - n, "%c%s=%s", sep, name, v);
        sep = '&';
    }
    return call(c, "GET", path, (de_str){NULL, 0}, true);
}

static bool is_change(const char *cmd) {
    static const char *const k_changes[] = {"apply",         "suspend",         "resume",
                                            "remove",        "grant-role",      "revoke-role",
                                            "grant-operator", "revoke-operator"};
    for (size_t i = 0; i < sizeof k_changes / sizeof k_changes[0]; ++i) {
        if (strcmp(cmd, k_changes[i]) == 0)
            return true;
    }
    return false;
}

static bool reason_ok(const char *r) {
    const size_t n = strlen(r);
    if (n < 1 || n > REASON_MAX)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if ((unsigned char)r[i] < 0x20 || r[i] == 0x7F)
            return false;
    }
    return true;
}

int de_backend_admin_run(int argc_in, const char *const *argv_in, const de_backend_admin_io *io) {
    if (!io || !io->send || !io->read_file || !io->free_file || !io->write_file)
        return 2;
    cli c = {io, NULL, 0, 0, NULL};
    if (argc_in < 2 || !argv_in)
        return usage(&c);
    /* Take `--reason <text>` out wherever it is. */
    const char *args[ARGS_MAX];
    int argc = 0;
    for (int i = 0; i < argc_in; ++i) {
        if (i > 0 && argv_in[i] && strcmp(argv_in[i], "--reason") == 0) {
            if (i + 1 >= argc_in || c.reason || !reason_ok(argv_in[i + 1])) {
                outf(&c, true, "error: --reason needs a text of 1 to 500 characters%s%s\n", NULL,
                     NULL);
                return 2;
            }
            c.reason = argv_in[++i];
            continue;
        }
        if (argc >= ARGS_MAX)
            return usage(&c);
        args[argc++] = argv_in[i];
    }
    const char *const *argv = args;
    if (argc < 2)
        return usage(&c);
    if (is_change(argv[1]) && !c.reason) {
        outf(&c, true, "error: '%s' changes the service and needs --reason <text>%s\n", argv[1],
             NULL);
        return 2;
    }
    const de_allocator *a = de_heap_allocator();
    c.reply = (char *)DE_ALLOC(a, REPLY_CAP, 1, de__backend_tag());
    if (!c.reply) {
        outf(&c, true, "error: no memory%s%s\n", NULL, NULL);
        return 1;
    }
    const char *cmd = argv[1];
    char path[PATH_CAP];
    int rc = 2;
    const de_str none = {NULL, 0};
    if ((strcmp(cmd, "validate") == 0 || strcmp(cmd, "apply") == 0) && argc == 3) {
        rc = config_cmd(&c, argv[2], cmd[0] == 'v');
    } else if (strcmp(cmd, "list") == 0 && argc == 2) {
        rc = call(&c, "GET", "/v1/_admin/tenants", none, true);
    } else if (strcmp(cmd, "show") == 0 && argc == 3 && tenant_ok(argv[2])) {
        snprintf(path, sizeof path, "/v1/_admin/tenants/%s", argv[2]);
        rc = call(&c, "GET", path, none, true);
    } else if ((strcmp(cmd, "suspend") == 0 || strcmp(cmd, "resume") == 0) && argc == 3 &&
               tenant_ok(argv[2])) {
        snprintf(path, sizeof path, "/v1/_admin/tenants/%s/%s", argv[2], cmd);
        rc = call(&c, "POST", path, none, true);
    } else if (strcmp(cmd, "remove") == 0 && argc >= 5 && tenant_ok(argv[2])) {
        rc = remove_cmd(&c, argc, argv);
    } else if ((strcmp(cmd, "grant-role") == 0 || strcmp(cmd, "revoke-role") == 0) &&
               argc == 5 && tenant_ok(argv[2]) && account_ok(argv[3]) &&
               chars_ok(argv[4], 1, 16, NULL, false)) {
        snprintf(path, sizeof path, "/v1/_admin/tenants/%s/roles/%s/", argv[2], argv[3]);
        strncat(path, argv[4], sizeof path - strlen(path) - 1);
        rc = call(&c, cmd[0] == 'g' ? "PUT" : "DELETE", path, none, true);
    } else if ((strcmp(cmd, "grant-operator") == 0 || strcmp(cmd, "revoke-operator") == 0) &&
               argc == 3 && account_ok(argv[2])) {
        snprintf(path, sizeof path, "/v1/_admin/operators/%s%s", argv[2], "");
        rc = call(&c, cmd[0] == 'g' ? "PUT" : "DELETE", path, none, true);
    } else if (strcmp(cmd, "audit") == 0) {
        rc = audit_cmd(&c, argc, argv);
    } else if (strcmp(cmd, "audit-verify") == 0 && argc == 2) {
        rc = call(&c, "GET", "/v1/_admin/audit/verify", none, true);
        if (rc == 0 && !reply_ok(&c)) {
            outf(&c, true, "error: the audit log chain is broken%s%s\n", NULL, NULL);
            rc = 1;
        }
    } else {
        rc = usage(&c);
    }
    DE_FREE(a, c.reply, REPLY_CAP);
    return rc;
}

/* ---------- Plain HTTP/1.1 send ---------- */

static de_result send_all(de__bsock s, const char *p, size_t n) {
    size_t done = 0;
    while (done < n) {
        const i64 k = de__bs_send(s, p + done, n - done);
        if (k > 0) {
            done += (size_t)k;
            continue;
        }
        if (k == -1) {
            de__bpoll pf = {s, false, true, false, false, false, false};
            if (de__bs_poll(&pf, 1, HTTP_TIMEOUT_MS) > 0)
                continue;
        }
        return DE_FAIL(DE_ERR_NETWORK, "de-backend-admin: send failed");
    }
    return DE_OK;
}

de_result de_backend_admin_http_send(void *user, const char *method, const char *path,
                                     const char *token, de_str body, u16 *status, char *reply,
                                     size_t cap, size_t *reply_len) {
    const char *hp = (const char *)user;
    if (!hp || !method || !path || !status || !reply || !reply_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_http_send: NULL argument");
    const char *colon = strrchr(hp, ':');
    char host[64];
    unsigned port = 0;
    if (!colon || (size_t)(colon - hp) >= sizeof host || sscanf(colon + 1, "%u", &port) != 1 ||
        port == 0 || port > 65535)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de-backend-admin: the address must be host:port");
    const char *h0 = hp;
    size_t hl = (size_t)(colon - hp);
    if (hl >= 2 && h0[0] == '[' && h0[hl - 1] == ']') {
        h0++;
        hl -= 2;
    }
    memcpy(host, h0, hl);
    host[hl] = '\0';
    DE_TRY(de__bs_startup());
    de__bsock s = DE__BSOCK_INVALID;
    de_result r = de__bs_connect(host, (u16)port, &s);
    if (r != DE_OK) {
        de__bs_cleanup();
        return r;
    }
    char head[4096];
    const int hn = snprintf(head, sizeof head,
                            "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                            "Content-Type: application/json\r\nContent-Length: %llu\r\n",
                            method, path, hp, (unsigned long long)body.len);
    r = (hn > 0 && (size_t)hn < sizeof head) ? send_all(s, head, (size_t)hn)
                                             : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "path too long");
    if (r == DE_OK && token && token[0]) {
        r = send_all(s, "Authorization: Bearer ", 22);
        if (r == DE_OK)
            r = send_all(s, token, strlen(token));
        if (r == DE_OK)
            r = send_all(s, "\r\n", 2);
    }
    if (r == DE_OK)
        r = send_all(s, "\r\n", 2);
    if (r == DE_OK && body.len)
        r = send_all(s, body.ptr, body.len);
    /* Read to the end of the stream (Connection: close). The head goes into a small buffer;
     * the body goes into `reply`. */
    char hbuf[8192];
    size_t hlen = 0;
    bool in_body = false;
    size_t total = 0;
    while (r == DE_OK) {
        char buf[16384];
        const i64 k = de__bs_recv(s, buf, sizeof buf);
        if (k == 0)
            break;
        if (k == -1) {
            de__bpoll pf = {s, true, false, false, false, false, false};
            if (de__bs_poll(&pf, 1, HTTP_TIMEOUT_MS) <= 0)
                r = DE_FAIL(DE_ERR_TIMEOUT, "de-backend-admin: no reply");
            continue;
        }
        if (k < 0) {
            r = DE_FAIL(DE_ERR_NETWORK, "de-backend-admin: connection reset");
            break;
        }
        size_t off = 0;
        if (!in_body) {
            const size_t take =
                (size_t)k < sizeof hbuf - 1 - hlen ? (size_t)k : sizeof hbuf - 1 - hlen;
            memcpy(hbuf + hlen, buf, take);
            hlen += take;
            hbuf[hlen] = '\0';
            const char *end = strstr(hbuf, "\r\n\r\n");
            if (!end) {
                if (hlen >= sizeof hbuf - 1)
                    r = DE_FAIL(DE_ERR_PARSE, "de-backend-admin: reply head too large");
                continue;
            }
            unsigned st = 0;
            if (sscanf(hbuf, "HTTP/1.%*u %u", &st) != 1) {
                r = DE_FAIL(DE_ERR_PARSE, "de-backend-admin: bad status line");
                break;
            }
            *status = (u16)st;
            in_body = true;
            const size_t head_len = (size_t)(end - hbuf) + 4;
            const size_t before = hlen - take; /* head bytes from earlier reads */
            off = head_len - before;
        }
        for (size_t i = off; i < (size_t)k; ++i) {
            if (total < cap)
                reply[total] = buf[i];
            total++;
        }
    }
    de__bs_close(s);
    de__bs_cleanup();
    if (r == DE_OK && !in_body)
        r = DE_FAIL(DE_ERR_PARSE, "de-backend-admin: no reply head");
    *reply_len = total;
    return r;
}
