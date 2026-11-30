/*
 * main.c: the `de-backend-conformance` command line (DENG-958, Disegno DBE-R39). Runs the API part
 * of the conformance suite (src/backend/conformance.c) against a deployment or a dev server.
 *
 *   de-backend-conformance --target host:port --tenant-a <t> --tenant-b <t>
 *                          (--dev-user <name> | --token-a-file <f> --token-b-file <f>)
 *                          [--spec <file>] [--probes <file>] [--rate-limits]
 *                          [--timeout-ms <n>] [--max-wait-s <n>] [--quiet]
 *
 * The two tokens are of ONE account, signed in to tenant A and to tenant B. With --dev-user the
 * tool signs that user in to both tenants through the dev provider (dev mode only). Tokens are
 * never printed. A probes file has one probe per line: `METHOD path status [json body]`, for
 * example `POST items 201 {"title":"{marker}"}`; `#` starts a comment.
 *
 * Exit status: 0 when every check passed or was skipped, 1 when a check failed, 2 on a usage or
 * setup error.
 */
#define _CRT_SECURE_NO_WARNINGS /* fopen, strtoul */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dengine/de_backend.h"

#define MAX_PROBES 64
#define TOKEN_CAP 4096

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    size_t cap = 4096, n = 0;
    char *buf = (char *)malloc(cap + 1);
    while (buf) {
        if (n == cap) {
            if (cap >= (64u << 20)) {
                free(buf);
                buf = NULL;
                break;
            }
            char *nb = (char *)realloc(buf, cap * 2 + 1);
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
        return NULL;
    }
    buf[n] = '\0';
    if (len)
        *len = n;
    return buf;
}

/* Reads a token file: the first line, without surrounding white space. Never printed. */
static bool read_token(const char *path, char *out, size_t cap) {
    size_t n = 0;
    char *t = read_file(path, &n);
    if (!t)
        return false;
    size_t s = 0;
    while (s < n && (t[s] == ' ' || t[s] == '\t' || t[s] == '\r' || t[s] == '\n'))
        ++s;
    size_t e = s;
    while (e < n && t[e] != '\r' && t[e] != '\n')
        ++e;
    while (e > s && (t[e - 1] == ' ' || t[e - 1] == '\t'))
        --e;
    const bool ok = e > s && e - s < cap;
    if (ok) {
        memcpy(out, t + s, e - s);
        out[e - s] = '\0';
    }
    memset(t, 0, n);
    free(t);
    return ok;
}

/* "1.2.3.4:8443" or "[::1]:8443". */
static bool parse_target(char *arg, de_backend_conformance_tcp *tcp) {
    char *colon;
    if (arg[0] == '[') {
        char *close = strchr(arg, ']');
        if (!close || close[1] != ':')
            return false;
        *close = '\0';
        tcp->host = arg + 1;
        colon = close + 1;
    } else {
        colon = strrchr(arg, ':');
        if (!colon || colon == arg)
            return false;
        *colon = '\0';
        tcp->host = arg;
    }
    char *end = NULL;
    const unsigned long p = strtoul(colon + 1, &end, 10);
    if (!end || *end || p == 0 || p > 65535)
        return false;
    tcp->port = (u16)p;
    return true;
}

static bool method_of(const char *s, de_backend_method *m) {
    static const char *const k[] = {"GET", "POST", "PUT", "PATCH", "DELETE"};
    for (int i = 0; i < 5; ++i)
        if (strcmp(s, k[i]) == 0) {
            *m = (de_backend_method)i;
            return true;
        }
    return false;
}

/* Parses the probes file in place (the probe strings point into `text`). */
static int parse_probes(char *text, de_backend_conformance_probe *out, u32 *count) {
    *count = 0;
    int line_no = 0;
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        ++line_no;
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\r' || line[l - 1] == ' ' || line[l - 1] == '\t'))
            line[--l] = '\0';
        while (*line == ' ' || *line == '\t')
            ++line;
        if (*line == '\0' || *line == '#') {
            line = next;
            continue;
        }
        if (*count == MAX_PROBES)
            return line_no;
        char *method = line;
        char *path = strchr(method, ' ');
        if (!path)
            return line_no;
        *path++ = '\0';
        char *status = strchr(path, ' ');
        if (!status)
            return line_no;
        *status++ = '\0';
        char *body = strchr(status, ' ');
        if (body)
            *body++ = '\0';
        de_backend_conformance_probe *p = &out[*count];
        char *end = NULL;
        const unsigned long st = strtoul(status, &end, 10);
        if (!method_of(method, &p->method) || !end || *end || st < 100 || st > 599 || !*path)
            return line_no;
        p->path = path;
        p->status = (u16)st;
        p->body = body && *body ? body : NULL;
        ++*count;
        line = next;
    }
    return 0;
}

typedef struct printer {
    bool quiet;
} printer;

static void report(const de_backend_conformance_check *c, void *user) {
    const printer *p = (const printer *)user;
    if (p->quiet && c->status == DE_BACKEND_CONFORMANCE_PASS)
        return;
    printf("%-4s %s %s%s%s%s%s\n", de_backend_conformance_status_name(c->status), c->part, c->name,
           c->target[0] ? " " : "", c->target, c->detail[0] ? ": " : "", c->detail);
}

static void usage(FILE *f) {
    fputs("usage: de-backend-conformance --target host:port --tenant-a <t> --tenant-b <t>\n"
          "         (--dev-user <name> | --token-a-file <file> --token-b-file <file>)\n"
          "         [--spec <file>] [--probes <file>] [--rate-limits] [--timeout-ms <n>]\n"
          "         [--max-wait-s <n>] [--quiet]\n",
          f);
}

int main(int argc, char **argv) {
    de_backend_conformance_tcp tcp = {NULL, 0, 0};
    const char *tenant_a = NULL, *tenant_b = NULL, *dev_user = NULL;
    const char *token_a_file = NULL, *token_b_file = NULL, *spec_file = NULL, *probes_file = NULL;
    bool rate_limits = false;
    printer pr = {false};
    u32 max_wait_s = 0;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--rate-limits") == 0) {
            rate_limits = true;
            continue;
        }
        if (strcmp(a, "--quiet") == 0) {
            pr.quiet = true;
            continue;
        }
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(stdout);
            return 0;
        }
        if (!v) {
            usage(stderr);
            return 2;
        }
        ++i;
        if (strcmp(a, "--target") == 0) {
            if (!parse_target(argv[i], &tcp)) {
                fputs("de-backend-conformance: --target must be host:port (numeric host)\n",
                      stderr);
                return 2;
            }
        } else if (strcmp(a, "--tenant-a") == 0)
            tenant_a = v;
        else if (strcmp(a, "--tenant-b") == 0)
            tenant_b = v;
        else if (strcmp(a, "--dev-user") == 0)
            dev_user = v;
        else if (strcmp(a, "--token-a-file") == 0)
            token_a_file = v;
        else if (strcmp(a, "--token-b-file") == 0)
            token_b_file = v;
        else if (strcmp(a, "--spec") == 0)
            spec_file = v;
        else if (strcmp(a, "--probes") == 0)
            probes_file = v;
        else if (strcmp(a, "--timeout-ms") == 0)
            tcp.timeout_ms = (u32)strtoul(v, NULL, 10);
        else if (strcmp(a, "--max-wait-s") == 0)
            max_wait_s = (u32)strtoul(v, NULL, 10);
        else {
            usage(stderr);
            return 2;
        }
    }
    const bool have_files = token_a_file && token_b_file;
    if (!tcp.host || !tenant_a || !tenant_b || (dev_user ? (token_a_file || token_b_file)
                                                         : !have_files)) {
        usage(stderr);
        return 2;
    }

    static char token_a[TOKEN_CAP], token_b[TOKEN_CAP];
    if (dev_user) {
        if (de_backend_conformance_dev_sign_in(de_backend_conformance_tcp_exchange, &tcp,
                                               tenant_a, dev_user, token_a, sizeof token_a) !=
                DE_OK ||
            de_backend_conformance_dev_sign_in(de_backend_conformance_tcp_exchange, &tcp,
                                               tenant_b, dev_user, token_b, sizeof token_b) !=
                DE_OK) {
            fputs("de-backend-conformance: dev sign-in failed (is the target in dev mode?)\n",
                  stderr);
            return 2;
        }
    } else if (!read_token(token_a_file, token_a, sizeof token_a) ||
               !read_token(token_b_file, token_b, sizeof token_b)) {
        fputs("de-backend-conformance: cannot read a token file\n", stderr);
        return 2;
    }

    char *spec = NULL;
    size_t spec_len = 0;
    if (spec_file && !(spec = read_file(spec_file, &spec_len))) {
        fputs("de-backend-conformance: cannot read the spec file\n", stderr);
        return 2;
    }
    char *probes_text = NULL;
    static de_backend_conformance_probe probes[MAX_PROBES];
    u32 probe_count = 0;
    if (probes_file) {
        if (!(probes_text = read_file(probes_file, NULL))) {
            fputs("de-backend-conformance: cannot read the probes file\n", stderr);
            free(spec);
            return 2;
        }
        const int bad = parse_probes(probes_text, probes, &probe_count);
        if (bad) {
            fprintf(stderr, "de-backend-conformance: probes file line %d: expected "
                            "`METHOD path status [body]` (at most %d probes)\n",
                    bad, MAX_PROBES);
            free(probes_text);
            free(spec);
            return 2;
        }
    }

    de_backend_conformance_api_desc d;
    memset(&d, 0, sizeof d);
    d.exchange = de_backend_conformance_tcp_exchange;
    d.exchange_user = &tcp;
    d.api_spec = (de_str){spec, spec_len};
    d.tenant_a = tenant_a;
    d.tenant_b = tenant_b;
    d.token_a = token_a;
    d.token_b = token_b;
    d.probes = probe_count ? probes : NULL;
    d.probe_count = probe_count;
    d.check_rate_limits = rate_limits;
    d.max_wait_s = max_wait_s;
    d.report = report;
    d.report_user = &pr;
    de_backend_conformance_totals t = {0, 0, 0};
    const de_result r = de_backend_conformance_api(&d, &t);
    memset(token_a, 0, sizeof token_a);
    memset(token_b, 0, sizeof token_b);
    free(probes_text);
    free(spec);
    if (r != DE_OK) {
        fputs("de-backend-conformance: the suite could not run\n", stderr);
        return 2;
    }
    printf("api: %u passed, %u failed, %u skipped\n", t.passed, t.failed, t.skipped);
    return t.failed ? 1 : 0;
}
