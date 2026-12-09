/*
 * conformance.c: the backend conformance suite (DENG-958, Disegno DBE-R39).
 *
 * The API part reads the deployment's API spec and checks every route over a raw HTTP exchange
 * (a TCP socket or an in-process server): auth, tenant scope, the error model, limits,
 * pagination, Idempotency-Key and rate limits, and cross-tenant isolation for one account signed
 * in to two tenants. The hook part calls a content type's hooks directly with valid, invalid,
 * malformed and limit-sized inputs, under a metering allocator and a clock. The plug-in part
 * plays a session host game plug-in (de_session.h) through its ABI: determinism, snapshot and
 * restore, isolation between sessions, hidden-data leaks, timeouts and rejections (DENG-953).
 *
 * The suite never writes a token into a report.
 */
#include "backend_internal.h"

#include <dengine/de_platform.h>
#include <dengine/de_session.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RESP_CAP        (8u * 1024u * 1024u)
#define PATH_CAP        512u
#define DETAIL_CAP      512u
#define OPS_MAX         512u
#define PAGES_MAX       50u
#define PAGE_IDS_MAX    (PAGES_MAX * 2u)
#define RATE_BURST_MAX  3000u
#define DEFAULT_WAIT_S  300u
#define TENANT_BODY_MAX 67108864u /* the largest tenant body limit (tenancy.c) */
#define COUNT_OF(a)     (sizeof(a) / sizeof((a)[0]))

/* ---------- Reports ---------- */

typedef struct suite {
    const char *part;
    de_backend_conformance_report_fn report;
    void *user;
    de_backend_conformance_totals *totals;
} suite;

const char *de_backend_conformance_status_name(de_backend_conformance_status s) {
    switch (s) {
    case DE_BACKEND_CONFORMANCE_PASS:
        return "pass";
    case DE_BACKEND_CONFORMANCE_FAIL:
        return "fail";
    case DE_BACKEND_CONFORMANCE_SKIP:
        return "skip";
    }
    return "";
}

static void emit(suite *s, de_backend_conformance_status st, const char *name, const char *target,
                 const char *fmt, ...) DE_PRINTF_FMT(5, 6);

static void emit(suite *s, de_backend_conformance_status st, const char *name, const char *target,
                 const char *fmt, ...) {
    char detail[DETAIL_CAP];
    detail[0] = '\0';
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    if (st == DE_BACKEND_CONFORMANCE_PASS)
        s->totals->passed++;
    else if (st == DE_BACKEND_CONFORMANCE_FAIL)
        s->totals->failed++;
    else
        s->totals->skipped++;
    if (s->report) {
        const de_backend_conformance_check c = {s->part, name, target ? target : "", st, detail};
        s->report(&c, s->user);
    }
}

#define PASS(s, name, target) emit((s), DE_BACKEND_CONFORMANCE_PASS, (name), (target), NULL)

/* ---------- Small text helpers ---------- */

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static bool starts_with_ci(const char *p, size_t n, const char *prefix) {
    const size_t k = strlen(prefix);
    if (n < k)
        return false;
    for (size_t i = 0; i < k; ++i) {
        if (lower(p[i]) != lower(prefix[i]))
            return false;
    }
    return true;
}

static bool contains(de_str hay, const char *needle) {
    const size_t k = strlen(needle);
    if (!hay.ptr || k == 0 || hay.len < k)
        return false;
    for (size_t i = 0; i + k <= hay.len; ++i) {
        if (hay.ptr[i] == needle[0] && memcmp(hay.ptr + i, needle, k) == 0)
            return true;
    }
    return false;
}

static bool str_is(de_str s, const char *c) {
    const size_t k = strlen(c);
    return s.ptr && s.len == k && memcmp(s.ptr, c, k) == 0;
}

static void upper_method(de_backend_method m, char out[8]) {
    const char *n = de_backend_method_name(m);
    size_t i = 0;
    for (; n[i] && i < 7; ++i)
        out[i] = (n[i] >= 'a' && n[i] <= 'z') ? (char)(n[i] - 'a' + 'A') : n[i];
    out[i] = '\0';
}

static bool method_of(de_str name, de_backend_method *out) {
    for (u32 m = 0; m < DE_BACKEND_METHOD_COUNT_; ++m) {
        if (str_is(name, de_backend_method_name((de_backend_method)m))) {
            *out = (de_backend_method)m;
            return true;
        }
    }
    return false;
}

/* xorshift64*: the malformed inputs and the marker. */
static u64 next_rand(u64 *s) {
    u64 x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1Dull;
}

/* ---------- Transports ---------- */

de_result de_backend_conformance_tcp_exchange(void *user, de_str request, char *out, size_t cap,
                                              size_t *out_len) {
    const de_backend_conformance_tcp *t = user;
    if (!t || !t->host || !out || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance tcp: NULL argument");
    const int st = de__bc_exchange(t->host, t->port, &request, 1, (de_str){NULL, 0},
                                   t->timeout_ms ? t->timeout_ms : 30000u, out, cap, out_len);
    switch (st) {
    case 0:
        return DE_OK;
    case 1:
        return DE_FAIL(DE_ERR_IO, "conformance tcp: cannot connect to %s:%u", t->host,
                       (unsigned)t->port);
    case 3:
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "conformance tcp: the response is too large");
    default:
        return DE_FAIL(DE_ERR_IO, "conformance tcp: the exchange failed or timed out");
    }
}

de_result de_backend_conformance_server_exchange(void *user, de_str request, char *out, size_t cap,
                                                 size_t *out_len) {
    de_backend_conformance_server *s = user;
    if (!s || !s->server || !out || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance server: NULL argument");
    /* ::ffff:127.x.y.z, a new one per request, so per-IP buckets do not slow the suite. */
    const u32 n = (s->next_peer++ % 0xFFFFFEu) + 1u;
    u8 peer[16] = {0};
    peer[10] = 0xff;
    peer[11] = 0xff;
    peer[12] = 127;
    peer[13] = (u8)(n >> 16);
    peer[14] = (u8)(n >> 8);
    peer[15] = (u8)n;
    de_strbuf o;
    de_strbuf_init(&o, de_heap_allocator());
    de_result r = de__backend_server_feed(s->server, peer, request.ptr, request.len, 0,
                                          de_time_now_ns(), &o);
    if (r == DE_OK) {
        const de_str v = de_strbuf_view(&o);
        if (v.len > cap) {
            r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "conformance server: the response is too large");
        } else {
            if (v.len)
                memcpy(out, v.ptr, v.len);
            *out_len = v.len;
        }
    }
    de_strbuf_free(&o);
    return r;
}

/* ---------- Responses ---------- */

typedef struct reply {
    int status; /* 0: no response */
    de_str head;
    de_str body;
} reply;

static void parse_reply(char *buf, size_t len, reply *r) {
    memset(r, 0, sizeof *r);
    if (len < 12 || memcmp(buf, "HTTP/1.1 ", 9) != 0)
        return;
    size_t end = 0;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            end = i;
            break;
        }
    }
    if (!end)
        return;
    int st = 0;
    for (int i = 9; i < 12; ++i) {
        if (buf[i] < '0' || buf[i] > '9')
            return;
        st = st * 10 + (buf[i] - '0');
    }
    r->status = st;
    r->head = (de_str){buf, end + 2};
    r->body = (de_str){buf + end + 4, len - end - 4};
}

/* The value of header `name` (case-insensitive), trimmed, or {NULL, 0}. */
static de_str header_of(const reply *r, const char *name) {
    const size_t k = strlen(name);
    const char *p = r->head.ptr;
    const char *e = p ? p + r->head.len : NULL;
    while (p && p < e) {
        const char *nl = memchr(p, '\n', (size_t)(e - p));
        const char *le = nl ? nl : e;
        if ((size_t)(le - p) > k && starts_with_ci(p, (size_t)(le - p), name) && p[k] == ':') {
            const char *v = p + k + 1;
            const char *ve = le;
            while (v < ve && (*v == ' ' || *v == '\t'))
                ++v;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t'))
                --ve;
            return (de_str){v, (size_t)(ve - v)};
        }
        p = nl ? nl + 1 : e;
    }
    return (de_str){NULL, 0};
}

/* The error body's code, copied (empty when the body has none). Also tells whether the whole body
 * follows the error model: {"error":{"code","message","request_id","details":{}}}. */
static bool error_body(de_str body, char *code, size_t cap, char *why, size_t why_cap) {
    code[0] = '\0';
    de_backend_json_doc *doc = NULL;
    if (de_backend_json_parse(NULL, body, 0, &doc, NULL) != DE_OK) {
        de_error_clear();
        snprintf(why, why_cap, "the body is not JSON");
        return false;
    }
    bool ok = false;
    const de_backend_json *e = de_backend_json_get(de_backend_json_doc_root(doc), "error");
    const de_str c = de_backend_json_string(de_backend_json_get(e, "code"));
    const de_str m = de_backend_json_string(de_backend_json_get(e, "message"));
    const de_str id = de_backend_json_string(de_backend_json_get(e, "request_id"));
    const de_backend_json *d = de_backend_json_get(e, "details");
    if (c.ptr && c.len < cap) {
        memcpy(code, c.ptr, c.len);
        code[c.len] = '\0';
    }
    bool code_ok = c.len > 0 && c.ptr[0] >= 'a' && c.ptr[0] <= 'z';
    for (size_t i = 0; code_ok && i < c.len; ++i)
        code_ok = (c.ptr[i] >= 'a' && c.ptr[i] <= 'z') || (c.ptr[i] >= '0' && c.ptr[i] <= '9') ||
                  c.ptr[i] == '_';
    bool id_ok = id.len == 20 && memcmp(id.ptr, "req_", 4) == 0;
    for (size_t i = 4; id_ok && i < id.len; ++i)
        id_ok = (id.ptr[i] >= '0' && id.ptr[i] <= '9') || (id.ptr[i] >= 'a' && id.ptr[i] <= 'f');
    if (de_backend_json_type_of(e) != DE_BACKEND_JSON_OBJECT)
        snprintf(why, why_cap, "no \"error\" object");
    else if (!code_ok)
        snprintf(why, why_cap, "error.code is missing or not ^[a-z][a-z0-9_]*$");
    else if (!m.ptr)
        snprintf(why, why_cap, "error.message is missing");
    else if (!id_ok)
        snprintf(why, why_cap, "error.request_id is missing or not ^req_[0-9a-f]{16}$");
    else if (de_backend_json_type_of(d) != DE_BACKEND_JSON_OBJECT)
        snprintf(why, why_cap, "error.details is missing or not an object");
    else
        ok = true;
    de_backend_json_doc_destroy(doc);
    return ok;
}

/* ---------- The API part ---------- */

typedef struct op {
    de_backend_method method;
    de_backend_scope scope;
    char path[PATH_CAP]; /* as in the spec: /v1/{tenant}/items/{id} */
    char tenant_only[40]; /* tenant scope: the one tenant served, or "" */
    char name[80];
    bool secured;
    bool has_body;
    u32 max_body;
} op;

typedef struct api_run {
    suite s;
    const de_backend_conformance_api_desc *d;
    char *buf;
    de_strbuf req;
    de_strbuf spec_text;
    op *ops;
    u32 op_count;
    u64 waited_ns, max_wait_ns;
    char marker[40];
    char probe_id[48]; /* the last id a probe created */
    u32 error_bodies, bad_error_bodies;
} api_run;

typedef struct send_opts {
    const char *token;
    const char *idem_key;
    const char *content_type; /* NULL = application/json when there is a body */
    de_str body;
    bool has_body;
    i64 content_length; /* > 0: send this Content-Length (and no body) */
    bool no_retry;      /* the rate-limit check: no waiting on 429 */
} send_opts;

/* Sends one request and parses the response into `r` (r->status 0 when the exchange failed).
 * Waits on 429 Retry-After while the run's wait budget lasts. Checks every error body. */
static void api_send(api_run *a, de_backend_method m, const char *path, const send_opts *o,
                     reply *r) {
    char mname[8];
    upper_method(m, mname);
    for (;;) {
        de_strbuf_clear(&a->req);
        de_result w = de_strbuf_appendf(&a->req,
                                        "%s %s HTTP/1.1\r\nHost: conformance\r\nConnection: "
                                        "close\r\nAccept: application/json\r\n",
                                        mname, path);
        if (w == DE_OK && o && o->token)
            w = de_strbuf_appendf(&a->req, "Authorization: Bearer %s\r\n", o->token);
        if (w == DE_OK && o && o->idem_key)
            w = de_strbuf_appendf(&a->req, "Idempotency-Key: %s\r\n", o->idem_key);
        if (w == DE_OK && o && (o->has_body || o->content_length > 0))
            w = de_strbuf_appendf(
                &a->req, "Content-Type: %s\r\nContent-Length: %llu\r\n",
                o->content_type ? o->content_type : "application/json",
                (unsigned long long)(o->content_length > 0 ? (u64)o->content_length
                                                           : (u64)o->body.len));
        if (w == DE_OK)
            w = de_strbuf_append_cstr(&a->req, "\r\n");
        if (w == DE_OK && o && o->has_body && o->content_length <= 0 && o->body.len)
            w = de_strbuf_append(&a->req, o->body);
        size_t len = 0;
        if (w == DE_OK)
            w = a->d->exchange(a->d->exchange_user, de_strbuf_view(&a->req), a->buf, RESP_CAP,
                               &len);
        if (w != DE_OK) {
            de_error_clear();
            memset(r, 0, sizeof *r);
            return;
        }
        parse_reply(a->buf, len, r);
        if (r->status == 429 && !(o && o->no_retry)) {
            const de_str ra = header_of(r, "Retry-After");
            u64 secs = 0;
            for (size_t i = 0; ra.ptr && i < ra.len && ra.ptr[i] >= '0' && ra.ptr[i] <= '9'; ++i)
                secs = secs * 10 + (u64)(ra.ptr[i] - '0');
            if (secs == 0)
                secs = 1;
            const u64 ns = secs * 1000000000ull;
            if (a->waited_ns + ns <= a->max_wait_ns) {
                a->waited_ns += ns;
                de_sleep_ns(ns);
                continue;
            }
        }
        break;
    }
    if (r->status >= 400) {
        char code[64], why[128];
        a->error_bodies++;
        if (!error_body(r->body, code, sizeof code, why, sizeof why)) {
            a->bad_error_bodies++;
            char target[PATH_CAP + 16];
            snprintf(target, sizeof target, "%s %s", mname, path);
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "errors.body", target, "status %d: %s",
                 r->status, why);
        }
    }
}

static void reply_code(const reply *r, char *code, size_t cap) {
    char why[128];
    (void)error_body(r->body, code, cap, why, sizeof why);
}

/* Expects `status` and (when not NULL) error code `code`; reports the outcome. */
static bool expect(api_run *a, const char *check, const char *target, const reply *r, int status,
                   const char *code) {
    if (r->status == 0) {
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, check, target, "no response");
        return false;
    }
    char got[64];
    reply_code(r, got, sizeof got);
    if (r->status != status || (code && strcmp(got, code) != 0)) {
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, check, target, "expected %d %s, got %d %s",
             status, code ? code : "", r->status, got);
        return false;
    }
    PASS(&a->s, check, target);
    return true;
}

/* The concrete path of `o` in `tenant`: {tenant} becomes the tenant, {id} (and any parameter
 * named *id) the probe's id when there is one, every other parameter "1". */
static bool concrete_path(const api_run *a, const op *o, const char *tenant, char *out,
                          size_t cap) {
    size_t n = 0;
    for (const char *p = o->path; *p;) {
        const char *seg = p;
        if (*p == '{') {
            const char *e = strchr(p, '}');
            if (!e)
                return false;
            const size_t len = (size_t)(e - p - 1);
            const char *val = "1";
            if (len == 6 && memcmp(p + 1, "tenant", 6) == 0)
                val = tenant;
            else if (len >= 2 && memcmp(e - 2, "id", 2) == 0 && a->probe_id[0])
                val = a->probe_id;
            const size_t vl = strlen(val);
            if (n + vl >= cap)
                return false;
            memcpy(out + n, val, vl);
            n += vl;
            p = e + 1;
            continue;
        }
        if (n + 1 >= cap)
            return false;
        out[n++] = *seg;
        ++p;
    }
    out[n] = '\0';
    return true;
}

static bool serves(const op *o, const char *tenant) {
    return o->scope == DE_BACKEND_SCOPE_TENANT && (!o->tenant_only[0] || strcmp(o->tenant_only, tenant) == 0);
}

static void op_target(const op *o, char *out, size_t cap) {
    char m[8];
    upper_method(o->method, m);
    snprintf(out, cap, "%s %s", m, o->path);
}

/* Reads the ops from the spec text; reports spec.* checks. */
static bool load_spec(api_run *a, de_str text) {
    de_backend_json_doc *doc = NULL;
    if (de_backend_json_parse(NULL, text, 0, &doc, NULL) != DE_OK) {
        de_error_clear();
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "spec.parse", "", "the API spec is not JSON");
        return false;
    }
    const de_backend_json *root = de_backend_json_doc_root(doc);
    const de_str ver = de_backend_json_string(de_backend_json_get(root, "openapi"));
    if (ver.len >= 3 && memcmp(ver.ptr, "3.1", 3) == 0)
        PASS(&a->s, "spec.openapi", "");
    else
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "spec.openapi", "", "openapi is not 3.1.x");
    const de_backend_json *paths = de_backend_json_get(root, "paths");
    const u32 pc = de_backend_json_count(paths);
    u32 bad = 0;
    for (u32 i = 0; i < pc && a->op_count < OPS_MAX; ++i) {
        const de_str path = de_backend_json_key_at(paths, i);
        const de_backend_json *item = de_backend_json_at(paths, i);
        for (u32 j = 0; j < de_backend_json_count(item) && a->op_count < OPS_MAX; ++j) {
            de_backend_method m;
            if (!method_of(de_backend_json_key_at(item, j), &m))
                continue;
            const de_backend_json *opj = de_backend_json_at(item, j);
            op *o = &a->ops[a->op_count];
            memset(o, 0, sizeof *o);
            o->method = m;
            if (path.len >= sizeof o->path)
                continue;
            memcpy(o->path, path.ptr, path.len);
            const de_str rn = de_backend_json_string(de_backend_json_get(opj, "x-route-name"));
            snprintf(o->name, sizeof o->name, "%.*s", (int)rn.len, rn.ptr ? rn.ptr : "");
            const de_str xt = de_backend_json_string(de_backend_json_get(opj, "x-tenant"));
            if (xt.ptr)
                snprintf(o->tenant_only, sizeof o->tenant_only, "%.*s", (int)xt.len, xt.ptr);
            i64 mb = -1;
            const bool has_mb = de_backend_json_i64(de_backend_json_get(opj, "x-max-body-bytes"), &mb);
            o->max_body = has_mb && mb > 0 ? (u32)mb : 0;
            o->has_body = de_backend_json_get(opj, "requestBody") != NULL;
            const de_backend_json *sec = de_backend_json_get(opj, "security");
            o->secured = de_backend_json_count(sec) > 0;
            if (strncmp(o->path, "/v1/{tenant}", 12) == 0)
                o->scope = DE_BACKEND_SCOPE_TENANT;
            else if (strncmp(o->path, "/v1/account", 11) == 0 &&
                     (o->path[11] == '\0' || o->path[11] == '/'))
                o->scope = DE_BACKEND_SCOPE_ACCOUNT;
            else if (strncmp(o->path, "/v1/_admin", 10) == 0 &&
                     (o->path[10] == '\0' || o->path[10] == '/'))
                o->scope = DE_BACKEND_SCOPE_ADMIN;
            else if (strncmp(o->path, "/v1/_", 5) == 0)
                o->scope = DE_BACKEND_SCOPE_PUBLIC;
            else
                o->scope = DE_BACKEND_SCOPE_TENANT; /* a tenant's own route: /v1/<tenant>/... */
            /* x-route-name must be present and not empty (DENG-1067). */
            const char *missing = NULL;
            if (rn.len == 0)
                missing = "x-route-name";
            else if (de_backend_json_string(de_backend_json_get(opj, "x-rate-class")).len == 0)
                missing = "x-rate-class";
            else if (!has_mb)
                missing = "x-max-body-bytes";
            else if (sec == NULL)
                missing = "security";
            else if (de_backend_json_get(de_backend_json_get(opj, "responses"), "default") == NULL)
                missing = "responses.default";
            if (missing) {
                char t[PATH_CAP + 16];
                op_target(o, t, sizeof t);
                emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "spec.operation", t, "missing %s",
                     missing);
                ++bad;
            }
            if (o->scope == DE_BACKEND_SCOPE_TENANT && o->path[4] != '{' && !o->tenant_only[0]) {
                /* /v1/<tenant>/...: take the tenant from the path. */
                const char *s = o->path + 4;
                const char *e = strchr(s, '/');
                const size_t l = e ? (size_t)(e - s) : strlen(s);
                if (l < sizeof o->tenant_only) {
                    memcpy(o->tenant_only, s, l);
                    o->tenant_only[l] = '\0';
                }
            }
            if (o->scope == DE_BACKEND_SCOPE_TENANT && o->path[4] != '{') {
                /* Rewrite /v1/<tenant>/x to /v1/{tenant}/x so concrete_path works the same. */
                const char *rest = strchr(o->path + 4, '/');
                char tmp[PATH_CAP];
                snprintf(tmp, sizeof tmp, "/v1/{tenant}%s", rest ? rest : "");
                snprintf(o->path, sizeof o->path, "%s", tmp);
            }
            a->op_count++;
        }
    }
    de_backend_json_doc_destroy(doc);
    if (a->op_count == 0) {
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "spec.operations", "", "the spec has no routes");
        return false;
    }
    if (!bad)
        emit(&a->s, DE_BACKEND_CONFORMANCE_PASS, "spec.operations", "", "%u operations",
             a->op_count);
    return true;
}

static const char *body_for(const op *o) { return o->has_body ? "{}" : NULL; }

static void opts_body(send_opts *so, const char *body) {
    if (body) {
        so->body = de_str_from_cstr(body);
        so->has_body = true;
    }
}

/* auth.*, limits.body_size and errors.method_not_allowed for every operation. */
static void check_routes(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    char path[PATH_CAP], target[PATH_CAP + 16];
    reply r;
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        op_target(o, target, sizeof target);
        /* The tenant this route is tried in: A when it serves A, else B, else its own. */
        const char *home = serves(o, d->tenant_a) ? d->tenant_a
                           : serves(o, d->tenant_b) ? d->tenant_b
                                                    : NULL;
        const char *home_token = home == d->tenant_b ? d->token_b : d->token_a;
        if (o->scope == DE_BACKEND_SCOPE_TENANT && !home) {
            emit(&a->s, DE_BACKEND_CONFORMANCE_SKIP, "route", target,
                 "serves only tenant '%s', not one of the two under test", o->tenant_only);
            continue;
        }
        if (!concrete_path(a, o, home ? home : d->tenant_a, path, sizeof path))
            continue;
        /* auth.unauthenticated: no token is 401 with WWW-Authenticate: Bearer. */
        if (o->secured && (o->scope == DE_BACKEND_SCOPE_TENANT || o->scope == DE_BACKEND_SCOPE_ACCOUNT)) {
            send_opts so = {0};
            opts_body(&so, body_for(o));
            api_send(a, o->method, path, &so, &r);
            if (expect(a, "auth.unauthenticated", target, &r, 401, "unauthenticated") &&
                !starts_with_ci(header_of(&r, "WWW-Authenticate").ptr ? header_of(&r, "WWW-Authenticate").ptr : "",
                                header_of(&r, "WWW-Authenticate").len, "Bearer"))
                emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "auth.www_authenticate", target,
                     "401 without WWW-Authenticate: Bearer");
        } else if (o->scope == DE_BACKEND_SCOPE_ADMIN) {
            send_opts so = {0};
            opts_body(&so, body_for(o));
            api_send(a, o->method, path, &so, &r);
            if (r.status >= 400 && r.status < 500)
                PASS(&a->s, "auth.admin_refused", target);
            else
                emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "auth.admin_refused", target,
                     "an admin route without a token answered %d", r.status);
        }
        /* auth.tenant_mismatch: the other tenant's token is 403 tenant_mismatch. */
        if (o->secured && o->scope == DE_BACKEND_SCOPE_TENANT) {
            bool ok = true;
            for (int dir = 0; dir < 2 && ok; ++dir) {
                const char *tn = dir ? d->tenant_b : d->tenant_a;
                if (!serves(o, tn))
                    continue;
                char p2[PATH_CAP];
                if (!concrete_path(a, o, tn, p2, sizeof p2))
                    continue;
                send_opts so = {0};
                so.token = dir ? d->token_a : d->token_b;
                opts_body(&so, body_for(o));
                api_send(a, o->method, p2, &so, &r);
                char got[64];
                reply_code(&r, got, sizeof got);
                if (r.status != 403 || strcmp(got, "tenant_mismatch") != 0) {
                    emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "auth.tenant_mismatch", target,
                         "tenant %s with a token of tenant %s: expected 403 tenant_mismatch, "
                         "got %d %s",
                         tn, dir ? d->tenant_a : d->tenant_b, r.status, got);
                    ok = false;
                }
            }
            if (ok)
                PASS(&a->s, "auth.tenant_mismatch", target);
        }
        /* limits.body_size: one byte over the route's limit is 413, before the body is read. */
        if (o->has_body) {
            send_opts so = {0};
            so.token = o->scope == DE_BACKEND_SCOPE_TENANT ? home_token : d->token_a;
            so.content_length = (i64)(o->max_body ? o->max_body : TENANT_BODY_MAX) + 1;
            api_send(a, o->method, path, &so, &r);
            (void)expect(a, "limits.body_size", target, &r, 413, "payload_too_large");
        }
    }
    /* errors.method_not_allowed: once per path, a method the path does not take. */
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        bool first = true;
        u32 methods = 0;
        for (u32 j = 0; j < a->op_count; ++j) {
            if (strcmp(a->ops[j].path, o->path) != 0)
                continue;
            if (j < i)
                first = false;
            methods |= 1u << a->ops[j].method;
        }
        if (!first || (o->scope == DE_BACKEND_SCOPE_TENANT && !serves(o, d->tenant_a)))
            continue;
        de_backend_method miss = DE_BACKEND_METHOD_COUNT_;
        static const de_backend_method order[] = {DE_BACKEND_DELETE, DE_BACKEND_PUT,
                                                  DE_BACKEND_PATCH, DE_BACKEND_POST,
                                                  DE_BACKEND_GET};
        for (u32 k = 0; k < 5 && miss == DE_BACKEND_METHOD_COUNT_; ++k) {
            if (!(methods & (1u << order[k])))
                miss = order[k];
        }
        if (miss == DE_BACKEND_METHOD_COUNT_ || !concrete_path(a, o, d->tenant_a, path, sizeof path))
            continue;
        snprintf(target, sizeof target, "%s", o->path);
        api_send(a, miss, path, NULL, &r);
        if (!expect(a, "errors.method_not_allowed", target, &r, 405, "method_not_allowed"))
            continue;
        const de_str allow = header_of(&r, "Allow");
        for (u32 m = 0; m < DE_BACKEND_METHOD_COUNT_; ++m) {
            char um[8];
            upper_method((de_backend_method)m, um);
            if ((methods & (1u << m)) && !contains(allow, um)) {
                emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "errors.allow_header", target,
                     "Allow does not list %s", um);
                break;
            }
        }
    }
}

static void check_global_errors(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    char path[PATH_CAP];
    reply r;
    snprintf(path, sizeof path, "/v1/%s/conformance-no-such-route-%s", d->tenant_a, a->marker);
    api_send(a, DE_BACKEND_GET, path, NULL, &r);
    (void)expect(a, "errors.not_found", "", &r, 404, "not_found");
    /* The first tenant route, in a tenant that does not exist. */
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        if (o->scope != DE_BACKEND_SCOPE_TENANT || o->tenant_only[0] || o->method != DE_BACKEND_GET)
            continue;
        char tn[40];
        snprintf(tn, sizeof tn, "zz-conformance-%.8s", a->marker + 9);
        if (!concrete_path(a, o, tn, path, sizeof path))
            continue;
        send_opts so = {0};
        so.token = d->token_a;
        api_send(a, DE_BACKEND_GET, path, &so, &r);
        (void)expect(a, "errors.tenant_not_found", "", &r, 404, "tenant_not_found");
        break;
    }
}

/* Replaces each {marker} in `body` with the run's marker. */
static de_result fill_body(const api_run *a, const char *body, de_strbuf *out) {
    de_strbuf_clear(out);
    for (const char *p = body; *p;) {
        const char *m = strstr(p, "{marker}");
        if (!m)
            return de_strbuf_append_cstr(out, p);
        DE_TRY(de_strbuf_append(out, (de_str){p, (size_t)(m - p)}));
        DE_TRY(de_strbuf_append_cstr(out, a->marker));
        p = m + 8;
    }
    return DE_OK;
}

/* The probe's path with {id} filled. */
static bool probe_path(const api_run *a, const char *tenant, const char *rel, char *out,
                       size_t cap) {
    op tmp;
    memset(&tmp, 0, sizeof tmp);
    const int n = snprintf(tmp.path, sizeof tmp.path, "/v1/{tenant}/%s", rel);
    if (n <= 0 || (size_t)n >= sizeof tmp.path)
        return false;
    return concrete_path(a, &tmp, tenant, out, cap);
}

/* Takes "id" (integer or string) of a 2xx object body into a->probe_id. */
static void take_id(api_run *a, const reply *r) {
    de_backend_json_doc *doc = NULL;
    if (de_backend_json_parse(NULL, r->body, 0, &doc, NULL) != DE_OK) {
        de_error_clear();
        return;
    }
    const de_backend_json *id = de_backend_json_get(de_backend_json_doc_root(doc), "id");
    i64 v;
    const de_str s = de_backend_json_string(id);
    if (de_backend_json_i64(id, &v))
        snprintf(a->probe_id, sizeof a->probe_id, "%lld", (long long)v);
    else if (s.ptr && s.len > 0 && s.len < sizeof a->probe_id && !memchr(s.ptr, '/', s.len))
        snprintf(a->probe_id, sizeof a->probe_id, "%.*s", (int)s.len, s.ptr);
    de_backend_json_doc_destroy(doc);
}

/* Probes in tenant A, with the idempotency and JSON-error checks on each POST. */
static void run_probes(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    de_strbuf body, first;
    de_strbuf_init(&body, de_heap_allocator());
    de_strbuf_init(&first, de_heap_allocator());
    char path[PATH_CAP], target[PATH_CAP + 16], key[80];
    bool reuse_checked = false;
    reply r;
    for (u32 i = 0; i < d->probe_count; ++i) {
        const de_backend_conformance_probe *p = &d->probes[i];
        char m[8];
        upper_method(p->method, m);
        snprintf(target, sizeof target, "%s /v1/{tenant}/%s", m, p->path ? p->path : "");
        if (!p->path || !probe_path(a, d->tenant_a, p->path, path, sizeof path) ||
            fill_body(a, p->body ? p->body : "", &body) != DE_OK) {
            de_error_clear();
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "probe", target, "bad probe");
            continue;
        }
        send_opts so = {0};
        so.token = d->token_a;
        if (p->body) {
            so.body = de_strbuf_view(&body);
            so.has_body = true;
        }
        const bool post = p->method == DE_BACKEND_POST;
        if (post) {
            snprintf(key, sizeof key, "conf-%s-%u", a->marker + 9, i);
            so.idem_key = key;
        }
        api_send(a, p->method, path, &so, &r);
        if (!expect(a, "probe.status", target, &r, p->status, NULL))
            continue;
        if (r.status >= 200 && r.status < 300)
            take_id(a, &r);
        if (!post)
            continue;
        /* idempotency.replay: the same key and body give the same answer, marked replayed. */
        const int st0 = r.status;
        de_strbuf_clear(&first);
        if (de_strbuf_append(&first, r.body) != DE_OK) {
            de_error_clear();
            continue;
        }
        api_send(a, p->method, path, &so, &r);
        const de_str rep = header_of(&r, "Idempotent-Replayed");
        const de_str fb = de_strbuf_view(&first);
        if (r.status == st0 && str_is(rep, "true") && r.body.len == fb.len &&
            (fb.len == 0 || memcmp(r.body.ptr, fb.ptr, fb.len) == 0))
            PASS(&a->s, "idempotency.replay", target);
        else
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "idempotency.replay", target,
                 "replay answered %d (first %d), Idempotent-Replayed %s, body %s", r.status, st0,
                 rep.ptr ? "set" : "missing",
                 r.body.len == fb.len && (fb.len == 0 || memcmp(r.body.ptr, fb.ptr, fb.len) == 0)
                     ? "same"
                     : "different");
        /* idempotency.mismatch: the same key with another body is 409. */
        if (p->body) {
            send_opts so2 = so;
            de_strbuf_clear(&first);
            if (de_strbuf_append(&first, so.body) == DE_OK &&
                de_strbuf_append_cstr(&first, " ") == DE_OK) {
                so2.body = de_strbuf_view(&first);
                api_send(a, p->method, path, &so2, &r);
                (void)expect(a, "idempotency.mismatch", target, &r, 409,
                             "idempotency_key_mismatch");
            } else {
                de_error_clear();
            }
        }
        /* idempotency.reused: the same key on another route is 409 (once). */
        for (u32 k = 0; !reuse_checked && k < a->op_count; ++k) {
            const op *o = &a->ops[k];
            char p2[PATH_CAP];
            if (o->method != DE_BACKEND_POST || !serves(o, d->tenant_a) || !o->secured ||
                !concrete_path(a, o, d->tenant_a, p2, sizeof p2) || strcmp(p2, path) == 0)
                continue;
            send_opts so3 = {0};
            so3.token = d->token_a;
            so3.idem_key = key;
            opts_body(&so3, "{}");
            api_send(a, DE_BACKEND_POST, p2, &so3, &r);
            char t3[PATH_CAP + 16];
            op_target(o, t3, sizeof t3);
            (void)expect(a, "idempotency.reused", t3, &r, 409, "idempotency_key_reused");
            reuse_checked = true;
        }
        /* idempotency.invalid_key, errors.invalid_json and errors.media_type (each POST probe). */
        send_opts bad = {0};
        bad.token = d->token_a;
        bad.idem_key = "k-65-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
        opts_body(&bad, "{}");
        api_send(a, p->method, path, &bad, &r);
        (void)expect(a, "idempotency.invalid_key", target, &r, 400, "invalid_idempotency_key");
        if (p->body) {
            send_opts js = {0};
            js.token = d->token_a;
            opts_body(&js, "{\"conformance\":");
            api_send(a, p->method, path, &js, &r);
            (void)expect(a, "errors.invalid_json", target, &r, 400, "invalid_json");
            send_opts mt = {0};
            mt.token = d->token_a;
            mt.content_type = "text/plain";
            mt.body = de_strbuf_view(&body);
            mt.has_body = true;
            api_send(a, p->method, path, &mt, &r);
            (void)expect(a, "errors.media_type", target, &r, 415, "unsupported_media_type");
        }
    }
    de_strbuf_free(&first);
    de_strbuf_free(&body);
}

/* isolation.*: the probe data shows in tenant A and never in tenant B. */
static void check_isolation(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    if (d->probe_count == 0) {
        emit(&a->s, DE_BACKEND_CONFORMANCE_SKIP, "isolation", "",
             "no probes: nothing was created to look for");
        return;
    }
    char path[PATH_CAP], target[PATH_CAP + 16];
    reply r;
    u32 seen_in_a = 0;
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        if (o->method != DE_BACKEND_GET || !serves(o, d->tenant_a) ||
            !concrete_path(a, o, d->tenant_a, path, sizeof path))
            continue;
        send_opts so = {0};
        so.token = d->token_a;
        api_send(a, DE_BACKEND_GET, path, &so, &r);
        if (contains(r.body, a->marker))
            ++seen_in_a;
    }
    if (seen_in_a)
        emit(&a->s, DE_BACKEND_CONFORMANCE_PASS, "isolation.control", "",
             "the probe data shows on %u route(s) of tenant A", seen_in_a);
    else
        emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "isolation.control", "",
             "no GET route of tenant A shows the probe data, so tenant B proves nothing");
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        if (o->method != DE_BACKEND_GET || !serves(o, d->tenant_b) ||
            !concrete_path(a, o, d->tenant_b, path, sizeof path))
            continue;
        op_target(o, target, sizeof target);
        send_opts so = {0};
        so.token = d->token_b;
        api_send(a, DE_BACKEND_GET, path, &so, &r);
        if (contains(r.body, a->marker))
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "isolation.tenant_b", target,
                 "tenant B answered %d with tenant A's data", r.status);
        else
            PASS(&a->s, "isolation.tenant_b", target);
    }
}

/* The first array member of the root object: a list page's items. */
static const de_backend_json *page_items(const de_backend_json *root) {
    for (u32 i = 0; i < de_backend_json_count(root); ++i) {
        const de_backend_json *v = de_backend_json_at(root, i);
        if (de_backend_json_type_of(v) == DE_BACKEND_JSON_ARRAY)
            return v;
    }
    return NULL;
}

static void with_query(const char *path, const char *q, char *out, size_t cap) {
    snprintf(out, cap, "%s%s%s", path, strchr(path, '?') ? "&" : "?", q);
}

/* pagination.*: every GET of tenant A that answers next_cursor. */
static void check_pagination(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    char path[PATH_CAP], q[PATH_CAP + 128], target[PATH_CAP + 16];
    reply r;
    u32 lists = 0;
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        if (o->method != DE_BACKEND_GET || !serves(o, d->tenant_a) ||
            !concrete_path(a, o, d->tenant_a, path, sizeof path))
            continue;
        send_opts so = {0};
        so.token = d->token_a;
        api_send(a, DE_BACKEND_GET, path, &so, &r);
        if (r.status != 200 || !contains(r.body, "\"next_cursor\""))
            continue;
        ++lists;
        op_target(o, target, sizeof target);
        with_query(path, "limit=0", q, sizeof q);
        api_send(a, DE_BACKEND_GET, q, &so, &r);
        (void)expect(a, "pagination.invalid_limit", target, &r, 400, "invalid_limit");
        with_query(path, "cursor=zz-not-a-cursor", q, sizeof q);
        api_send(a, DE_BACKEND_GET, q, &so, &r);
        (void)expect(a, "pagination.invalid_cursor", target, &r, 400, "invalid_cursor");
        /* Walk with limit=1: at most one item a page, no item twice. */
        char ids[PAGE_IDS_MAX][48];
        u32 nids = 0, pages = 0;
        char cursor[128] = "";
        const char *fail = NULL;
        char why[160] = "";
        for (; pages < PAGES_MAX && !fail; ++pages) {
            char qs[200];
            if (cursor[0])
                snprintf(qs, sizeof qs, "limit=1&cursor=%s", cursor);
            else
                snprintf(qs, sizeof qs, "limit=1");
            with_query(path, qs, q, sizeof q);
            api_send(a, DE_BACKEND_GET, q, &so, &r);
            de_backend_json_doc *doc = NULL;
            if (r.status != 200 || de_backend_json_parse(NULL, r.body, 0, &doc, NULL) != DE_OK) {
                de_error_clear();
                fail = "page";
                snprintf(why, sizeof why, "page %u answered %d", pages + 1, r.status);
                break;
            }
            const de_backend_json *root = de_backend_json_doc_root(doc);
            const de_backend_json *items = page_items(root);
            if (de_backend_json_count(items) > 1) {
                fail = "limit";
                snprintf(why, sizeof why, "limit=1 gave %u items", de_backend_json_count(items));
            }
            for (u32 k = 0; !fail && k < de_backend_json_count(items); ++k) {
                const de_backend_json *id = de_backend_json_get(de_backend_json_at(items, k), "id");
                char idt[48] = "";
                i64 v;
                const de_str s = de_backend_json_string(id);
                if (de_backend_json_i64(id, &v))
                    snprintf(idt, sizeof idt, "%lld", (long long)v);
                else if (s.ptr && s.len < sizeof idt)
                    snprintf(idt, sizeof idt, "%.*s", (int)s.len, s.ptr);
                if (!idt[0])
                    continue;
                for (u32 j = 0; j < nids; ++j) {
                    if (strcmp(ids[j], idt) == 0) {
                        fail = "duplicate";
                        snprintf(why, sizeof why, "item %s came twice", idt);
                    }
                }
                if (nids < PAGE_IDS_MAX)
                    snprintf(ids[nids++], sizeof ids[0], "%s", idt);
            }
            const de_str nc = de_backend_json_string(de_backend_json_get(root, "next_cursor"));
            const bool more = nc.ptr && nc.len > 0 && nc.len < sizeof cursor;
            if (more)
                snprintf(cursor, sizeof cursor, "%.*s", (int)nc.len, nc.ptr);
            de_backend_json_doc_destroy(doc);
            if (!more)
                break;
        }
        if (fail)
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "pagination.walk", target, "%s", why);
        else
            emit(&a->s, DE_BACKEND_CONFORMANCE_PASS, "pagination.walk", target,
                 "%u page(s), %u item(s)", pages + (pages < PAGES_MAX ? 1u : 0u), nids);
    }
    if (!lists)
        emit(&a->s, DE_BACKEND_CONFORMANCE_SKIP, "pagination", "",
             "no GET route of tenant A answered a list with next_cursor");
}

/* limits.rate_limited: one route, burst until 429 with Retry-After. */
static void check_rate_limits(api_run *a) {
    const de_backend_conformance_api_desc *d = a->d;
    char path[PATH_CAP], target[PATH_CAP + 16];
    for (u32 i = 0; i < a->op_count; ++i) {
        const op *o = &a->ops[i];
        if (o->method != DE_BACKEND_GET || !o->secured || !serves(o, d->tenant_a) ||
            !concrete_path(a, o, d->tenant_a, path, sizeof path))
            continue;
        op_target(o, target, sizeof target);
        send_opts so = {0};
        so.token = d->token_a;
        so.no_retry = true;
        reply r;
        memset(&r, 0, sizeof r);
        u32 n = 0;
        for (; n < RATE_BURST_MAX; ++n) {
            api_send(a, DE_BACKEND_GET, path, &so, &r);
            if (r.status == 429 || r.status == 0)
                break;
        }
        if (r.status != 429) {
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "limits.rate_limited", target,
                 "no 429 after %u requests", n);
            return;
        }
        if (!expect(a, "limits.rate_limited", target, &r, 429, "rate_limited"))
            return;
        const de_str ra = header_of(&r, "Retry-After");
        bool num = ra.len > 0;
        for (size_t k = 0; num && k < ra.len; ++k)
            num = ra.ptr[k] >= '0' && ra.ptr[k] <= '9';
        if (num)
            PASS(&a->s, "limits.retry_after", target);
        else
            emit(&a->s, DE_BACKEND_CONFORMANCE_FAIL, "limits.retry_after", target,
                 "429 without a Retry-After in seconds");
        return;
    }
    emit(&a->s, DE_BACKEND_CONFORMANCE_SKIP, "limits.rate_limited", "",
         "no signed-in GET route in tenant A");
}

de_result de_backend_conformance_api(const de_backend_conformance_api_desc *d,
                                     de_backend_conformance_totals *totals) {
    if (!d || !totals || !d->exchange || !d->tenant_a || !d->tenant_b || !d->token_a ||
        !d->token_b || strcmp(d->tenant_a, d->tenant_b) == 0 || (d->probe_count && !d->probes))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_conformance_api: an exchange, two tenants and two tokens are "
                       "required");
    const de_allocator *heap = de_heap_allocator();
    const u32 tag = de__backend_tag();
    api_run a;
    memset(&a, 0, sizeof a);
    a.s = (suite){"api", d->report, d->report_user, totals};
    a.d = d;
    a.max_wait_ns = (u64)(d->max_wait_s ? d->max_wait_s : DEFAULT_WAIT_S) * 1000000000ull;
    a.buf = DE_ALLOC(heap, RESP_CAP, 16, tag);
    a.ops = DE_ALLOC(heap, sizeof(op) * OPS_MAX, DE_ALIGNOF(op), tag);
    if (!a.buf || !a.ops) {
        if (a.buf)
            DE_FREE(heap, a.buf, RESP_CAP);
        if (a.ops)
            DE_FREE(heap, a.ops, sizeof(op) * OPS_MAX);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_conformance_api: no memory");
    }
    de_strbuf_init(&a.req, heap);
    de_strbuf_init(&a.spec_text, heap);
    u8 rnd[8];
    u64 seed = de_time_now_ns();
    if (de__backend_random(rnd, sizeof rnd) == DE_OK)
        memcpy(&seed, rnd, sizeof seed);
    else
        de_error_clear();
    snprintf(a.marker, sizeof a.marker, "dbe-conf-%016llx", (unsigned long long)next_rand(&seed));

    de_str spec = d->api_spec;
    if (!spec.ptr || !spec.len) {
        reply r;
        api_send(&a, DE_BACKEND_GET, "/v1/_api", NULL, &r);
        if (r.status == 200 && de_strbuf_append(&a.spec_text, r.body) == DE_OK)
            spec = de_strbuf_view(&a.spec_text);
        else
            de_error_clear();
    }
    bool have_ops = false;
    if (spec.ptr && spec.len)
        have_ops = load_spec(&a, spec);
    else
        emit(&a.s, DE_BACKEND_CONFORMANCE_SKIP, "spec", "",
             "no API spec (GET /v1/_api did not answer 200); the per-route checks are skipped");
    if (have_ops)
        check_routes(&a);
    check_global_errors(&a);
    run_probes(&a);
    if (have_ops) {
        check_isolation(&a);
        check_pagination(&a);
    }
    if (d->check_rate_limits && have_ops)
        check_rate_limits(&a);
    if (a.bad_error_bodies == 0)
        emit(&a.s, DE_BACKEND_CONFORMANCE_PASS, "errors.body", "", "%u error bodies checked",
             a.error_bodies);
    de_strbuf_free(&a.spec_text);
    de_strbuf_free(&a.req);
    DE_FREE(heap, a.ops, sizeof(op) * OPS_MAX);
    DE_FREE(heap, a.buf, RESP_CAP);
    return DE_OK;
}

de_result de_backend_conformance_dev_sign_in(de_backend_conformance_exchange_fn exchange,
                                             void *exchange_user, const char *tenant,
                                             const char *user_name, char *token, size_t cap) {
    if (!exchange || !tenant || !user_name || !token || cap == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance sign-in: NULL argument");
    token[0] = '\0';
    for (const char *p = user_name; *p; ++p) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.'))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance sign-in: bad user name");
    }
    for (const char *p = tenant; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance sign-in: bad tenant");
    }
    char body[128];
    const int bl = snprintf(body, sizeof body, "{\"user\":\"%s\"}", user_name);
    if (bl <= 0 || (size_t)bl >= sizeof body)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance sign-in: user name too long");
    char req[512];
    const int rl = snprintf(req, sizeof req,
                            "POST /v1/%s/auth/dev HTTP/1.1\r\nHost: conformance\r\nConnection: "
                            "close\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%s",
                            tenant, bl, body);
    if (rl <= 0 || (size_t)rl >= sizeof req)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "conformance sign-in: tenant too long");
    const size_t out_cap = 65536;
    char *out = DE_ALLOC(de_heap_allocator(), out_cap, 1, de__backend_tag());
    if (!out)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "conformance sign-in: no memory");
    size_t len = 0;
    de_result r = exchange(exchange_user, (de_str){req, (size_t)rl}, out, out_cap, &len);
    if (r == DE_OK) {
        reply rep;
        parse_reply(out, len, &rep);
        de_backend_json_doc *doc = NULL;
        if (rep.status != 200 || de_backend_json_parse(NULL, rep.body, 0, &doc, NULL) != DE_OK) {
            de_error_clear();
            r = DE_FAIL(DE_ERR_PARSE, "conformance sign-in: tenant '%s' answered %d", tenant,
                        rep.status);
        } else {
            const de_str t = de_backend_json_string(
                de_backend_json_get(de_backend_json_doc_root(doc), "access_token"));
            if (!t.ptr || t.len == 0 || t.len >= cap) {
                r = DE_FAIL(DE_ERR_PARSE, "conformance sign-in: no access_token");
            } else {
                memcpy(token, t.ptr, t.len);
                token[t.len] = '\0';
            }
            de_backend_json_doc_destroy(doc);
        }
    }
    DE_FREE(de_heap_allocator(), out, out_cap);
    return r;
}

/* ---------- The hook part ---------- */

/* The allocator a hook gets: counts, refuses past the cap, and finds what was not freed. */
typedef struct meter {
    de_allocator a;
    const de_allocator *parent;
    u64 used, cap;
    bool refused;
} meter;

static void *meter_alloc(void *user, size_t size, size_t align, u32 tag) {
    meter *m = user;
    if (size > m->cap - m->used) {
        m->refused = true;
        return NULL;
    }
    void *p = DE_ALLOC(m->parent, size, align, tag);
    if (p)
        m->used += size;
    return p;
}

static void *meter_realloc(void *user, void *ptr, size_t old_size, size_t new_size, size_t align,
                           u32 tag) {
    meter *m = user;
    if (new_size > old_size && new_size - old_size > m->cap - m->used) {
        m->refused = true;
        return NULL;
    }
    void *p = DE_REALLOC(m->parent, ptr, old_size, new_size, align, tag);
    if (p) {
        m->used -= ptr ? old_size : 0;
        m->used += new_size;
    }
    return p;
}

static void meter_free(void *user, void *ptr, size_t size) {
    meter *m = user;
    if (!ptr)
        return;
    DE_FREE(m->parent, ptr, size);
    m->used -= size <= m->used ? size : m->used;
}

typedef struct hook_call {
    de_backend_hook_result result;
    u32 raw;
    de_backend_hook_reasons reasons;
    u64 elapsed_ns;
    bool refused;
    u64 leaked;
    de__hook_fault fault; /* sandbox runs: why the worker stopped the call */
    int signal;           /* sandbox runs: the signal that ended a crashed worker */
} hook_call;

typedef struct hook_run {
    suite s;
    const de_backend_conformance_hooks_desc *d;
    const char *tenant;
    u32 timeout_ms;
    u64 memory_bytes;
    bool sandboxed; /* each call runs in a hook worker (DENG-1066) */
} hook_run;

/* One call's inputs, for the body that runs in the worker child (or here, in-process). */
typedef struct hook_args {
    const hook_run *h;
    de_backend_content_hook_fn fn;
    de_str data, meta, text;
    de_backend_listing target;
    hook_call *out;
} hook_args;

/* The worker child can only send result, fault and reasons back. A value out of range, or memory
 * kept after the return, travels as a marked ERROR reason; the parent decodes it. */
#define HOOK_MARK_RAW  "\x01raw:"
#define HOOK_MARK_LEAK "\x01leak:"

/* Runs the hook under the metering allocator, in this process (in the worker child when
 * sandboxed). Fills `c` (result, raw, reasons, elapsed, refused, leaked). */
static void hook_exec(const hook_args *a, bool in_worker, hook_call *c) {
    const hook_run *h = a->h;
    meter m = {{meter_alloc, meter_realloc, meter_free, NULL},
               in_worker ? de__hook_worker_heap() : de_heap_allocator(), 0, h->memory_bytes, false};
    m.a.user = &m;
    de_backend_content_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.tenant = h->tenant;
    ctx.type = h->d->type->id;
    ctx.item_id = 1;
    ctx.account_id = 1;
    ctx.version = 1;
    ctx.data = a->data;
    ctx.changelog = DE_STR("conformance");
    ctx.target = a->target;
    ctx.text = a->text;
    ctx.metadata = a->meta.ptr ? a->meta : DE_STR("{}");
    ctx.alloc = &m.a;
    ctx.timeout_ms = h->timeout_ms;
    ctx.memory_bytes = h->memory_bytes;
    const u64 t0 = de_time_now_ns();
    const de_backend_hook_result res = a->fn(&ctx, &c->reasons, h->d->type->user);
    c->elapsed_ns = de_time_now_ns() - t0;
    c->raw = (u32)res;
    c->result = (u32)res > (u32)DE_BACKEND_HOOK_ERROR ? DE_BACKEND_HOOK_ERROR : res;
    c->refused = m.refused;
    c->leaked = m.used;
}

static void hook_worker_body(void *user, de__hook_outcome *out) {
    const hook_args *a = user;
    hook_call c;
    memset(&c, 0, sizeof c);
    hook_exec(a, true, &c);
    memset(&out->reasons, 0, sizeof out->reasons);
    out->fault = DE__HOOK_FAULT_NONE;
    out->result = c.result;
    out->reasons = c.reasons;
    if (c.elapsed_ns > (u64)a->h->timeout_ms * 1000000ull)
        out->fault = DE__HOOK_FAULT_TIMEOUT;
    else if (c.refused)
        out->fault = DE__HOOK_FAULT_MEMORY;
    else if (c.raw > (u32)DE_BACKEND_HOOK_ERROR || c.leaked) {
        out->result = DE_BACKEND_HOOK_ERROR;
        out->reasons.count = 1;
        snprintf(out->reasons.text[0], sizeof out->reasons.text[0], "%s%llu",
                 c.raw > (u32)DE_BACKEND_HOOK_ERROR ? HOOK_MARK_RAW : HOOK_MARK_LEAK,
                 c.raw > (u32)DE_BACKEND_HOOK_ERROR ? (unsigned long long)c.raw
                                                    : (unsigned long long)c.leaked);
    }
    if (out->fault != DE__HOOK_FAULT_NONE)
        out->result = DE_BACKEND_HOOK_ERROR;
}

static void call_hook(hook_run *h, de_backend_content_hook_fn fn, de_str data, de_str meta,
                      de_str text, de_backend_listing target, hook_call *out) {
    memset(out, 0, sizeof *out);
    hook_args a = {h, fn, data, meta, text, target, out};
    if (!h->sandboxed) {
        hook_exec(&a, false, out);
        de_error_clear();
        return;
    }
    /* One fresh sandboxed worker per call, with the limits the service gives a hook. */
    const de__hook_job job = {h->tenant, h->timeout_ms, h->timeout_ms, h->memory_bytes,
                              hook_worker_body, &a, NULL, NULL, NULL};
    de__hook_outcome o;
    memset(&o, 0, sizeof o);
    de__hook_worker_run(&job, &o);
    out->fault = o.fault;
    out->signal = o.signal;
    out->result = o.result;
    out->raw = (u32)o.result;
    out->reasons = o.reasons;
    if (o.fault == DE__HOOK_FAULT_NONE && o.result == DE_BACKEND_HOOK_ERROR &&
        o.reasons.count == 1) {
        const char *t = o.reasons.text[0];
        if (strncmp(t, HOOK_MARK_RAW, sizeof HOOK_MARK_RAW - 1) == 0) {
            out->raw = (u32)strtoul(t + sizeof HOOK_MARK_RAW - 1, NULL, 10);
            out->reasons.count = 0;
        } else if (strncmp(t, HOOK_MARK_LEAK, sizeof HOOK_MARK_LEAK - 1) == 0) {
            out->leaked = strtoull(t + sizeof HOOK_MARK_LEAK - 1, NULL, 10);
            out->reasons.count = 0;
        }
    }
    de_error_clear();
}

/* Why a call breaks the rules, or NULL. `allowed` is a bit mask of (1u << result). */
static const char *call_fault(const hook_run *h, const hook_call *c, u32 allowed, char *why,
                              size_t cap) {
    if (c->fault == DE__HOOK_FAULT_TIMEOUT || c->fault == DE__HOOK_FAULT_CPU)
        snprintf(why, cap, "was stopped at the %u ms %s limit", h->timeout_ms,
                 c->fault == DE__HOOK_FAULT_CPU ? "CPU-time" : "time");
    else if (c->fault == DE__HOOK_FAULT_MEMORY)
        snprintf(why, cap, "was stopped at the %llu-byte memory limit",
                 (unsigned long long)h->memory_bytes);
    else if (c->fault == DE__HOOK_FAULT_CRASH)
        snprintf(why, cap, "crashed its worker (signal %d)", c->signal);
    else if (c->fault == DE__HOOK_FAULT_SANDBOX)
        snprintf(why, cap, "ran in no worker: the sandbox could not start");
    else if (c->fault != DE__HOOK_FAULT_NONE)
        snprintf(why, cap, "ran in no worker (fault %d)", (int)c->fault);
    else if (c->raw > (u32)DE_BACKEND_HOOK_ERROR)
        snprintf(why, cap, "returned %u, not a de_backend_hook_result", c->raw);
    else if (c->elapsed_ns > (u64)h->timeout_ms * 1000000ull)
        snprintf(why, cap, "took %llu ms, over the %u ms limit",
                 (unsigned long long)(c->elapsed_ns / 1000000ull), h->timeout_ms);
    else if (c->refused)
        snprintf(why, cap, "asked for more than the %llu-byte memory limit",
                 (unsigned long long)h->memory_bytes);
    else if (c->leaked)
        snprintf(why, cap, "kept %llu bytes of ctx->alloc after it returned",
                 (unsigned long long)c->leaked);
    else if (!(allowed & (1u << c->result)))
        snprintf(why, cap, "returned %s",
                 c->result == DE_BACKEND_HOOK_ALLOW    ? "ALLOW"
                 : c->result == DE_BACKEND_HOOK_DENY   ? "DENY"
                 : c->result == DE_BACKEND_HOOK_REVIEW ? "REVIEW"
                                                       : "ERROR");
    else if (c->result == DE_BACKEND_HOOK_DENY && c->reasons.count == 0)
        snprintf(why, cap, "DENY without a reason");
    else
        return NULL;
    return why;
}

static bool same_answer(const hook_call *x, const hook_call *y) {
    if (x->result != y->result || x->reasons.count != y->reasons.count)
        return false;
    for (u32 i = 0; i < x->reasons.count; ++i) {
        if (strcmp(x->reasons.text[i], y->reasons.text[i]) != 0)
            return false;
    }
    return true;
}

#define OK_AD   ((1u << DE_BACKEND_HOOK_ALLOW) | (1u << DE_BACKEND_HOOK_DENY))
#define OK_ADR  (OK_AD | (1u << DE_BACKEND_HOOK_REVIEW))
#define OK_A    (1u << DE_BACKEND_HOOK_ALLOW)
#define OK_D    (1u << DE_BACKEND_HOOK_DENY)

/* Runs one input twice (for repeatability) and reports `check` for it. */
static bool run_case(hook_run *h, const char *check, const char *target,
                     de_backend_content_hook_fn fn, de_str data, de_str meta, de_str text,
                     de_backend_listing st, u32 allowed, const char *label) {
    hook_call *c = DE_ALLOC(de_heap_allocator(), sizeof(hook_call) * 2, DE_ALIGNOF(hook_call),
                            de__backend_tag());
    if (!c) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_FAIL, check, target, "no memory");
        return false;
    }
    char why[200];
    call_hook(h, fn, data, meta, text, st, &c[0]);
    const char *f = call_fault(h, &c[0], allowed, why, sizeof why);
    bool ok = !f;
    if (ok) {
        call_hook(h, fn, data, meta, text, st, &c[1]);
        f = call_fault(h, &c[1], allowed, why, sizeof why);
        if (!f && !same_answer(&c[0], &c[1])) {
            snprintf(why, sizeof why, "the same input gave another answer the second time");
            f = why;
        }
        ok = !f;
    }
    if (!ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_FAIL, check, target, "%s: %s", label, f);
    DE_FREE(de_heap_allocator(), c, sizeof(hook_call) * 2);
    return ok;
}

/* Builds malformed input `k` from `src` into `out` (cap at least src.len + 64). */
static size_t mutate(u64 *rng, de_str src, u32 k, u8 *out, size_t cap) {
    const size_t n = src.len;
    switch (k % 7u) {
    case 0: /* empty */
        return 0;
    case 1: { /* cut short */
        const size_t len = n ? (size_t)(next_rand(rng) % n) : 0;
        if (len)
            memcpy(out, src.ptr, len);
        return len;
    }
    case 2: { /* 1..8 flipped bits */
        if (n)
            memcpy(out, src.ptr, n);
        const u32 flips = 1u + (u32)(next_rand(rng) % 8u);
        for (u32 i = 0; n && i < flips; ++i) {
            const u64 b = next_rand(rng) % ((u64)n * 8u);
            out[b / 8u] ^= (u8)(1u << (b % 8u));
        }
        return n;
    }
    case 3: { /* random bytes of the same length */
        for (size_t i = 0; i < n; ++i)
            out[i] = (u8)next_rand(rng);
        return n;
    }
    case 4: /* all 0xFF */
        memset(out, 0xFF, n);
        return n;
    case 5: { /* random tail appended */
        if (n)
            memcpy(out, src.ptr, n);
        const size_t extra = 1u + (size_t)(next_rand(rng) % 63u);
        for (size_t i = 0; i < extra && n + i < cap; ++i)
            out[n + i] = (u8)next_rand(rng);
        return n + extra < cap ? n + extra : cap;
    }
    default: /* one byte */
        out[0] = (u8)next_rand(rng);
        return 1;
    }
}

static void hooks_validate(hook_run *h) {
    const de_backend_conformance_hooks_desc *d = h->d;
    char target[96];
    snprintf(target, sizeof target, "%s validate", d->type->id);
    de_backend_content_hook_fn fn = d->type->validate;
    if (!fn) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "validate", target, "the type has no validator");
        return;
    }
    char label[48];
    bool ok = true;
    for (u32 i = 0; i < d->valid_count; ++i) {
        snprintf(label, sizeof label, "valid sample %u", i);
        ok &= run_case(h, "validate.valid", target, fn, d->valid[i].data, d->valid[i].metadata,
                       (de_str){NULL, 0}, DE_BACKEND_LISTING_DRAFT, OK_A, label);
    }
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "validate.valid", target, "%u sample(s)",
             d->valid_count);
    ok = true;
    for (u32 i = 0; i < d->invalid_count; ++i) {
        snprintf(label, sizeof label, "invalid sample %u", i);
        ok &= run_case(h, "validate.invalid", target, fn, d->invalid[i].data,
                       d->invalid[i].metadata, (de_str){NULL, 0}, DE_BACKEND_LISTING_DRAFT, OK_D,
                       label);
    }
    if (!d->invalid_count)
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "validate.invalid", target,
             "no invalid samples given");
    else if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "validate.invalid", target, "%u sample(s)",
             d->invalid_count);

    /* Malformed inputs from each valid sample. */
    u64 rng = d->seed ? d->seed : 0xDB39u;
    const u32 muts = d->mutations ? d->mutations : 64u;
    ok = true;
    u32 runs = 0;
    for (u32 i = 0; i < d->valid_count && ok; ++i) {
        const de_str src = d->valid[i].data;
        const size_t cap = src.len + 64u;
        u8 *buf = DE_ALLOC(de_heap_allocator(), cap, 16, de__backend_tag());
        if (!buf) {
            ok = false;
            emit(&h->s, DE_BACKEND_CONFORMANCE_FAIL, "validate.malformed", target, "no memory");
            break;
        }
        for (u32 k = 0; k < muts && ok; ++k) {
            const size_t len = mutate(&rng, src, k, buf, cap);
            snprintf(label, sizeof label, "sample %u, malformed input %u", i, k);
            ok = run_case(h, "validate.malformed", target, fn, (de_str){(const char *)buf, len},
                          d->valid[i].metadata, (de_str){NULL, 0}, DE_BACKEND_LISTING_DRAFT,
                          OK_AD, label);
            ++runs;
        }
        DE_FREE(de_heap_allocator(), buf, cap);
    }
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "validate.malformed", target, "%u input(s)",
             runs);

    /* Limit-sized inputs: exactly the type's max_version_bytes, and one byte more. */
    const u32 maxb = d->type->max_version_bytes ? d->type->max_version_bytes : 1048576u;
    const size_t big = (size_t)maxb + 1u;
    u8 *buf = DE_ALLOC(de_heap_allocator(), big, 16, de__backend_tag());
    if (!buf) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_FAIL, "validate.limit_sized", target, "no memory");
        return;
    }
    const de_str src = d->valid[0].data;
    for (size_t i = 0; i < big; ++i)
        buf[i] = src.len ? (u8)src.ptr[i % src.len] : (u8)next_rand(&rng);
    ok = run_case(h, "validate.limit_sized", target, fn, (de_str){(const char *)buf, maxb},
                  d->valid[0].metadata, (de_str){NULL, 0}, DE_BACKEND_LISTING_DRAFT, OK_AD,
                  "max_version_bytes input");
    ok = ok && run_case(h, "validate.limit_sized", target, fn, (de_str){(const char *)buf, big},
                        d->valid[0].metadata, (de_str){NULL, 0}, DE_BACKEND_LISTING_DRAFT, OK_AD,
                        "max_version_bytes + 1 input");
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "validate.limit_sized", target, "%u bytes",
             maxb);
    DE_FREE(de_heap_allocator(), buf, big);
}

static void hooks_publish(hook_run *h) {
    const de_backend_conformance_hooks_desc *d = h->d;
    char target[96], label[64];
    snprintf(target, sizeof target, "%s publish", d->type->id);
    if (!d->type->publish) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "publish", target, "the type has no publish hook");
        return;
    }
    static const de_backend_listing states[] = {DE_BACKEND_LISTING_PRIVATE,
                                                DE_BACKEND_LISTING_LINK_SHARED,
                                                DE_BACKEND_LISTING_PUBLIC};
    bool ok = true;
    for (u32 i = 0; i < d->valid_count; ++i) {
        for (u32 s = 0; s < 3; ++s) {
            snprintf(label, sizeof label, "valid sample %u to %s", i,
                     de_backend_listing_name(states[s]));
            ok &= run_case(h, "publish.valid", target, d->type->publish, d->valid[i].data,
                           d->valid[i].metadata, (de_str){NULL, 0}, states[s], OK_ADR, label);
        }
    }
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "publish.valid", target, "%u call(s)",
             d->valid_count * 3u);
}

static void hooks_text(hook_run *h) {
    const de_backend_conformance_hooks_desc *d = h->d;
    char target[96], label[64];
    snprintf(target, sizeof target, "%s text_filter", d->type->id);
    de_backend_content_hook_fn fn = d->type->text_filter;
    if (!fn) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "text_filter", target,
             "the type has no text filter");
        return;
    }
    const de_str data = d->valid[0].data, meta = d->valid[0].metadata;
    bool ok = true;
    for (u32 i = 0; i < d->good_text_count; ++i) {
        snprintf(label, sizeof label, "good text %u", i);
        ok &= run_case(h, "text_filter.good", target, fn, data, meta, d->good_texts[i],
                       DE_BACKEND_LISTING_DRAFT, OK_A, label);
    }
    if (d->good_text_count && ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "text_filter.good", target, "%u text(s)",
             d->good_text_count);
    ok = true;
    for (u32 i = 0; i < d->bad_text_count; ++i) {
        snprintf(label, sizeof label, "bad text %u", i);
        ok &= run_case(h, "text_filter.bad", target, fn, data, meta, d->bad_texts[i],
                       DE_BACKEND_LISTING_DRAFT, OK_D, label);
    }
    if (d->bad_text_count && ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "text_filter.bad", target, "%u text(s)",
             d->bad_text_count);
    if (!d->good_text_count && !d->bad_text_count)
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "text_filter.samples", target,
             "no good or bad texts given");
    /* Malformed texts: valid UTF-8 (the service refuses anything else before the hook). */
    static char longtext[4097];
    memset(longtext, 'a', sizeof longtext - 1);
    longtext[sizeof longtext - 1] = '\0';
    const de_str odd[] = {
        {"", 0}, DE_STR(" "), DE_STR("\x01\x02\x7f\t\n\r"), DE_STR("\xc3\xa9\xe2\x82\xac\xf0\x9f\x99\x82"),
        DE_STR("<script>alert(1)</script>"), DE_STR("' OR 1=1 --"), {longtext, sizeof longtext - 1},
        DE_STR("\0hidden"),
    };
    ok = true;
    for (u32 i = 0; i < COUNT_OF(odd) && ok; ++i) {
        snprintf(label, sizeof label, "malformed text %u", i);
        ok = run_case(h, "text_filter.malformed", target, fn, data, meta, odd[i],
                      DE_BACKEND_LISTING_DRAFT, OK_AD, label);
    }
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "text_filter.malformed", target, "%u text(s)",
             (u32)COUNT_OF(odd));
}

static void hooks_rate(hook_run *h) {
    const de_backend_conformance_hooks_desc *d = h->d;
    char target[96], label[48];
    snprintf(target, sizeof target, "%s rate_eligible", d->type->id);
    if (!d->type->rate_eligible) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "rate_eligible", target,
             "the type has no rate_eligible hook");
        return;
    }
    bool ok = true;
    for (u32 i = 0; i < d->valid_count; ++i) {
        snprintf(label, sizeof label, "valid sample %u", i);
        ok &= run_case(h, "rate_eligible.valid", target, d->type->rate_eligible, d->valid[i].data,
                       d->valid[i].metadata, (de_str){NULL, 0}, DE_BACKEND_LISTING_PUBLIC, OK_AD,
                       label);
    }
    if (ok)
        emit(&h->s, DE_BACKEND_CONFORMANCE_PASS, "rate_eligible.valid", target, "%u sample(s)",
             d->valid_count);
}

/* The sandbox checks (DBE-R39, DENG-1066): probe hooks of the suite's own run in the same worker
 * and with the same limits as the type's hooks, so the checks show what the sandbox does to any
 * hook. The type's own hooks have already run in the sandbox above. */
static void hooks_sandbox(hook_run *h) {
    char target[96];
    snprintf(target, sizeof target, "%s", h->d->type->id);
    static const char *const names[DE__SANDBOX_CHECKS] = {"sandbox.time_limit",
                                                          "sandbox.memory_limit",
                                                          "sandbox.files", "sandbox.network"};
    if (!h->sandboxed) {
        emit(&h->s, DE_BACKEND_CONFORMANCE_SKIP, "sandbox", target, "%s",
             de__hook_worker_available() && de__hook_worker_runs_bodies()
                 ? "hooks were asked to run in-process (hook isolation IN_PROCESS)"
                 : "hooks run in-process here (the suite's Windows worker is a DENG-922 "
                   "follow-up of DENG-1157)");
        return;
    }
    de__sandbox_verdict v[DE__SANDBOX_CHECKS];
    memset(v, 0, sizeof v);
    de__conformance_sandbox_probes(h->tenant, h->timeout_ms, h->memory_bytes, v);
    for (u32 i = 0; i < DE__SANDBOX_CHECKS; ++i) {
        const de_backend_conformance_status st =
            v[i].verdict == DE__SANDBOX_PASS   ? DE_BACKEND_CONFORMANCE_PASS
            : v[i].verdict == DE__SANDBOX_FAIL ? DE_BACKEND_CONFORMANCE_FAIL
                                               : DE_BACKEND_CONFORMANCE_SKIP;
        emit(&h->s, st, names[i], target, "%s", v[i].detail);
    }
}

de_result de_backend_conformance_hooks(const de_backend_conformance_hooks_desc *d,
                                       de_backend_conformance_totals *totals) {
    if (!d || !totals || !d->type || !d->type->id || !d->valid || d->valid_count == 0 ||
        (d->invalid_count && !d->invalid) || (d->good_text_count && !d->good_texts) ||
        (d->bad_text_count && !d->bad_texts))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_conformance_hooks: a type and valid samples are required");
    hook_run h;
    memset(&h, 0, sizeof h);
    h.s = (suite){"hooks", d->report, d->report_user, totals};
    h.d = d;
    h.tenant = d->tenant ? d->tenant : "conformance";
    h.timeout_ms = d->timeout_ms ? d->timeout_ms : 1000u;
    h.memory_bytes = d->memory_bytes ? d->memory_bytes : 64ull * 1024u * 1024u;
    /* The suite's calls are bodies with its own probes and counters: a worker that runs only
     * calls as data (Windows, DENG-1157) cannot take them, so the suite runs in-process there. */
    const bool worker = de__hook_worker_available() && de__hook_worker_runs_bodies();
    if (d->isolation == DE_BACKEND_HOOK_ISOLATION_PROCESS && !worker)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "de_backend_conformance_hooks: no hook workers on this platform");
    h.sandboxed = worker && d->isolation != DE_BACKEND_HOOK_ISOLATION_IN_PROCESS;
    hooks_validate(&h);
    hooks_publish(&h);
    hooks_text(&h);
    hooks_rate(&h);
    hooks_sandbox(&h);
    return DE_OK;
}

/* ---------- plug-in part (DBE-R39.AC2, DENG-953) ---------- */

#define PC_SLOTS     4u
#define PC_BYTES_MAX (16u * 1024u * 1024u) /* the largest view or snapshot the suite reads */
#define PC_FAIL      0xffffffffu

/* One check's verdict: the first failure is reported, or a pass. */
typedef struct pc_check {
    const char *name;
    bool failed, ran;
    char detail[DETAIL_CAP];
} pc_check;

enum { PC_DETERMINISM, PC_SNAPSHOT, PC_ISOLATION, PC_HIDDEN, PC_TIMEOUTS, PC_REJECTED, PC_SEED,
       PC_CRASH, PC_COUNT };

typedef struct pc {
    suite s;
    const de_backend_conformance_plugins_desc *d;
    const de_session_plugin_api *api;
    const de_allocator *alloc;
    de_session_plugin_config cfg;
    u32 games, max_steps;
    u64 rng;
    u8 *buf[PC_SLOTS];
    u32 cap[PC_SLOTS];
    u8 act[DE_SESSION_ACTION_MAX];
    pc_check c[PC_COUNT];
} pc;

static void pc_fail(pc *p, u32 check, const char *fmt, ...) DE_PRINTF_FMT(3, 4);

static void pc_fail(pc *p, u32 check, const char *fmt, ...) {
    pc_check *c = &p->c[check];
    c->ran = true;
    if (c->failed)
        return;
    c->failed = true;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(c->detail, sizeof c->detail, fmt, ap);
    va_end(ap);
}

static u64 pc_next(u64 *x) {
    u64 z = (*x += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static void pc_seed(const pc *p, u32 game, u8 out[DE_SESSION_SEED_BYTES]) {
    u64 x = p->d->seed ^ ((u64)game * 0x2545f4914f6cdd1dull);
    for (u32 i = 0; i < DE_SESSION_SEED_BYTES; i += 8) {
        u64 v = pc_next(&x);
        for (u32 k = 0; k < 8; ++k)
            out[i + k] = (u8)(v >> (8 * k));
    }
}

static bool pc_fit(pc *p, u32 slot, u32 need) {
    if (need <= p->cap[slot])
        return true;
    u8 *b = (u8 *)DE_ALLOC(p->alloc, need, 1, DE_MEM_NET);
    if (!b)
        return false;
    if (p->buf[slot])
        DE_FREE(p->alloc, p->buf[slot], p->cap[slot]);
    p->buf[slot] = b;
    p->cap[slot] = need;
    return true;
}

/* view() or snapshot() (seat == PC_FAIL) into buffer `slot`; PC_FAIL when it does not fit. */
static u32 pc_bytes(pc *p, const void *st, u32 seat, u32 slot) {
    for (u32 attempt = 0; attempt < 2; ++attempt) {
        u32 n = seat == PC_FAIL ? p->api->snapshot(st, p->buf[slot], p->cap[slot])
                                : p->api->view(st, seat, p->buf[slot], p->cap[slot]);
        if (n <= p->cap[slot])
            return n;
        if (n > PC_BYTES_MAX || !pc_fit(p, slot, n))
            return PC_FAIL;
    }
    return PC_FAIL;
}

static bool pc_same(pc *p, const void *a, const void *b, u32 seat) {
    u32 na = pc_bytes(p, a, seat, 0), nb = pc_bytes(p, b, seat, 1);
    return na != PC_FAIL && na == nb && memcmp(p->buf[0], p->buf[1], na) == 0;
}

static void *pc_copy(pc *p, const void *st) {
    u32 n = pc_bytes(p, st, PC_FAIL, 2);
    return n == PC_FAIL ? NULL : p->api->restore(p->buf[2], n);
}

static void pc_result_init(de_session_plugin_result *r) {
    memset(r, 0, sizeof *r);
    r->timer_seat = DE_SESSION_NO_SEAT;
}

/*
 * Plays one step on `st`: the first seat with legal moves (or seat `step % seats` without
 * legal_moves) plays its bot action, or its default action. Returns false when no seat has an
 * accepted action (the game is stuck or over). The action played is left in p->act.
 */
static bool pc_play(pc *p, void *st, u32 step, u32 *seat_out, u32 *n_out,
                    de_session_plugin_result *res) {
    const de_session_plugin_api *api = p->api;
    u32 seats = p->cfg.seats;
    for (u32 k = 0; k < seats; ++k) {
        u32 seat = (step + k) % seats;
        if (api->legal_moves && api->legal_moves(st, seat, p->act, 0) == 0)
            continue;
        for (u32 way = 0; way < 2; ++way) {
            if (way == 0 && !api->bot_action)
                continue;
            u32 cap = (u32)sizeof p->act;
            u32 n = way == 0 ? api->bot_action(st, seat, 0, p->act, cap)
                             : api->default_action(st, seat, p->act, cap);
            if (n > cap)
                continue;
            pc_result_init(res);
            api->apply(st, seat, p->act, n, res);
            if (res->status == DE_SESSION_APPLY_ACCEPTED) {
                *seat_out = seat;
                *n_out = n;
                return true;
            }
        }
    }
    return false;
}

/* The views of every seat, folded into `h` (view_isolation compares these). */
static bool pc_hash_views(pc *p, const void *st, de__sha256_ctx *h) {
    for (u32 seat = 0; seat < p->cfg.seats; ++seat) {
        u32 n = pc_bytes(p, st, seat, 0);
        if (n == PC_FAIL)
            return false;
        de__sha256_update(h, &n, sizeof n);
        de__sha256_update(h, p->buf[0], n);
    }
    return true;
}

static void pc_tick(pc *p, void *st) {
    if (!p->api->tick)
        return;
    de_session_plugin_result r;
    pc_result_init(&r);
    p->api->tick(st, 16, &r);
}

/* Checks on one state after a step: restore, timers, rejections and the seed in views. */
static void pc_probe(pc *p, void *st, const u8 *seed, const de_session_plugin_result *res,
                     u32 game, u32 step) {
    const de_session_plugin_api *api = p->api;
    /* snapshot_restore: the copy has the same snapshot and the same views */
    void *copy = pc_copy(p, st);
    p->c[PC_SNAPSHOT].ran = true;
    if (!copy) {
        pc_fail(p, PC_SNAPSHOT, "game %u step %u: restore(snapshot()) failed", game, step);
    } else {
        u32 na = pc_bytes(p, st, PC_FAIL, 0), nb = pc_bytes(p, copy, PC_FAIL, 1);
        if (na == PC_FAIL || na != nb || memcmp(p->buf[0], p->buf[1], na) != 0)
            pc_fail(p, PC_SNAPSHOT, "game %u step %u: the restored snapshot differs", game, step);
        for (u32 seat = 0; seat < p->cfg.seats; ++seat)
            if (!pc_same(p, st, copy, seat))
                pc_fail(p, PC_SNAPSHOT, "game %u step %u: seat %u sees another view after restore",
                        game, step, seat);
        api->destroy(copy);
    }
    /* seed_in_view: no view carries the session seed */
    p->c[PC_SEED].ran = true;
    for (u32 seat = 0; seat < p->cfg.seats; ++seat) {
        u32 n = pc_bytes(p, st, seat, 0);
        for (u32 i = 0; n != PC_FAIL && i + DE_SESSION_SEED_BYTES <= n; ++i)
            if (memcmp(p->buf[0] + i, seed, DE_SESSION_SEED_BYTES) == 0) {
                pc_fail(p, PC_SEED, "game %u step %u: seat %u's view contains the seed", game,
                        step, seat);
                break;
            }
    }
    /* timeouts: the default action of a seat given a timer is accepted */
    if (res && res->timer_seat < p->cfg.seats && res->timer_ms) {
        p->c[PC_TIMEOUTS].ran = true;
        copy = pc_copy(p, st);
        if (copy) {
            u32 n = api->default_action(copy, res->timer_seat, p->act, (u32)sizeof p->act);
            de_session_plugin_result r;
            pc_result_init(&r);
            if (n <= sizeof p->act)
                api->apply(copy, res->timer_seat, p->act, n, &r);
            if (n > sizeof p->act || r.status != DE_SESSION_APPLY_ACCEPTED)
                pc_fail(p, PC_TIMEOUTS,
                        "game %u step %u: the default action of timed seat %u is not accepted",
                        game, step, res->timer_seat);
            api->destroy(copy);
        }
    } else if (res && res->timer_seat != DE_SESSION_NO_SEAT && res->timer_seat >= p->cfg.seats) {
        pc_fail(p, PC_TIMEOUTS, "game %u step %u: timer for seat %u of %u", game, step,
                res->timer_seat, p->cfg.seats);
    }
    /* timeouts, session clock (DENG-1091): a clock needs clock(), and clock() on the same state
     * twice gives the same state and result */
    if (res && res->clock_ms && res->clock_ms != DE_SESSION_CLOCK_CLEAR) {
        p->c[PC_TIMEOUTS].ran = true;
        if (!api->clock) {
            pc_fail(p, PC_TIMEOUTS, "game %u step %u: the plug-in set a session clock but has "
                    "no clock function", game, step);
        } else {
            void *c1 = pc_copy(p, st), *c2 = pc_copy(p, st);
            if (c1 && c2) {
                de_session_plugin_result r1, r2;
                pc_result_init(&r1);
                pc_result_init(&r2);
                api->clock(c1, &r1);
                api->clock(c2, &r2);
                u32 n1 = pc_bytes(p, c1, PC_FAIL, 0), n2 = pc_bytes(p, c2, PC_FAIL, 1);
                if (r1.status != r2.status || r1.ended != r2.ended ||
                    r1.clock_ms != r2.clock_ms || n1 == PC_FAIL || n1 != n2 ||
                    memcmp(p->buf[0], p->buf[1], n1) != 0)
                    pc_fail(p, PC_TIMEOUTS, "game %u step %u: the session clock gives another "
                            "state or result for the same state", game, step);
            }
            if (c1)
                api->destroy(c1);
            if (c2)
                api->destroy(c2);
        }
    }
    /* rejected_unchanged: a rejected action leaves the state as it was */
    copy = pc_copy(p, st);
    if (copy) {
        u32 n = (u32)(pc_next(&p->rng) % 9u);
        for (u32 i = 0; i < n; ++i)
            p->act[i] = (u8)pc_next(&p->rng);
        u32 seat = (u32)(pc_next(&p->rng) % p->cfg.seats);
        u32 before = pc_bytes(p, copy, PC_FAIL, 3);
        de_session_plugin_result r;
        pc_result_init(&r);
        api->apply(copy, seat, p->act, n, &r);
        if (r.status != DE_SESSION_APPLY_ACCEPTED) {
            p->c[PC_REJECTED].ran = true;
            u32 after = pc_bytes(p, copy, PC_FAIL, 0);
            if (before == PC_FAIL || after != before || memcmp(p->buf[0], p->buf[3], after) != 0)
                pc_fail(p, PC_REJECTED, "game %u step %u: a rejected action changed the state",
                        game, step);
        }
        api->destroy(copy);
    }
}

/* determinism, snapshot_restore, timeouts, rejected_unchanged, seed_in_view: two states from the
 * same seed, played in lockstep, must stay identical. */
static void pc_lockstep(pc *p, u32 game) {
    u8 seed[DE_SESSION_SEED_BYTES];
    pc_seed(p, game, seed);
    void *a = p->api->create(&p->cfg, seed);
    void *b = p->api->create(&p->cfg, seed);
    p->c[PC_DETERMINISM].ran = true;
    if (!a || !b) {
        pc_fail(p, PC_DETERMINISM, "game %u: create() failed", game);
    } else {
        pc_probe(p, a, seed, NULL, game, 0);
        for (u32 step = 0; step < p->max_steps; ++step) {
            u32 na = pc_bytes(p, a, PC_FAIL, 0), nb = pc_bytes(p, b, PC_FAIL, 1);
            if (na == PC_FAIL || na != nb || memcmp(p->buf[0], p->buf[1], na) != 0) {
                pc_fail(p, PC_DETERMINISM, "game %u step %u: the same seed and actions give "
                        "another state", game, step);
                break;
            }
            u32 seat, n;
            de_session_plugin_result ra, rb;
            if (!pc_play(p, a, step, &seat, &n, &ra))
                break;
            pc_result_init(&rb);
            p->api->apply(b, seat, p->act, n, &rb);
            if (rb.status != ra.status || rb.ended != ra.ended || rb.timer_seat != ra.timer_seat ||
                rb.timer_ms != ra.timer_ms || rb.clock_ms != ra.clock_ms) {
                pc_fail(p, PC_DETERMINISM, "game %u step %u: the same action gives another "
                        "result", game, step);
                break;
            }
            pc_tick(p, a);
            pc_tick(p, b);
            pc_probe(p, a, seed, &ra, game, step + 1);
            if (ra.ended)
                break;
        }
    }
    if (a)
        p->api->destroy(a);
    if (b)
        p->api->destroy(b);
}

/* Plays game `game` to the end (or max_steps); with `other`, a second game plays interleaved. */
static bool pc_run(pc *p, u32 game, bool other, u8 out[32]) {
    u8 seed[DE_SESSION_SEED_BYTES], seed2[DE_SESSION_SEED_BYTES];
    pc_seed(p, game, seed);
    pc_seed(p, game + 0x10000u, seed2);
    void *st = p->api->create(&p->cfg, seed);
    void *st2 = other ? p->api->create(&p->cfg, seed2) : NULL;
    bool ok = st && (!other || st2);
    bool live2 = other;
    de__sha256_ctx h;
    de__sha256_init(&h);
    for (u32 step = 0; ok && step < p->max_steps; ++step) {
        ok = pc_hash_views(p, st, &h);
        u32 seat, n;
        de_session_plugin_result r;
        if (live2) {
            /* the other session moves first and is asked for every view, twice */
            for (u32 s2 = 0; s2 < p->cfg.seats; ++s2)
                if (!pc_same(p, st2, st2, s2))
                    pc_fail(p, PC_ISOLATION, "view() of seat %u answered twice differently", s2);
            if (!pc_play(p, st2, step, &seat, &n, &r) || r.ended)
                live2 = false;
            pc_tick(p, st2);
        }
        if (!ok || !pc_play(p, st, step, &seat, &n, &r))
            break;
        pc_tick(p, st);
        if (r.ended) {
            ok = pc_hash_views(p, st, &h);
            break;
        }
    }
    de__sha256_final(&h, out);
    if (st)
        p->api->destroy(st);
    if (st2)
        p->api->destroy(st2);
    return ok;
}

/* view_isolation: a session's views do not depend on another session in the same process. */
static void pc_isolation(pc *p, u32 game) {
    u8 solo[32], mixed[32];
    p->c[PC_ISOLATION].ran = true;
    if (!pc_run(p, game, false, solo) || !pc_run(p, game, true, mixed))
        pc_fail(p, PC_ISOLATION, "game %u: create() or view() failed", game);
    else if (memcmp(solo, mixed, sizeof solo) != 0)
        pc_fail(p, PC_ISOLATION, "game %u: its views change when another session runs beside it",
                game);
}

/* hidden_data_leak: states that differ only in one seat's hidden data look the same to others. */
static void pc_hidden(pc *p) {
    for (u32 i = 0; i < p->d->hidden_count; ++i) {
        const de_backend_conformance_hidden_pair *hp = &p->d->hidden[i];
        p->c[PC_HIDDEN].ran = true;
        void *a = hp->a ? p->api->restore(hp->a, hp->a_size) : NULL;
        void *b = hp->b ? p->api->restore(hp->b, hp->b_size) : NULL;
        if (!a || !b) {
            pc_fail(p, PC_HIDDEN, "hidden pair %u: a snapshot does not restore", i);
        } else {
            for (u32 seat = 0; seat < p->cfg.seats; ++seat)
                if (seat != hp->seat && !pc_same(p, a, b, seat)) {
                    pc_fail(p, PC_HIDDEN, "hidden pair %u: seat %u's view changes with seat %u's "
                            "hidden data", i, seat, hp->seat);
                    break;
                }
        }
        if (a)
            p->api->destroy(a);
        if (b)
            p->api->destroy(b);
    }
}

de_result de_backend_conformance_plugins(const de_backend_conformance_plugins_desc *desc,
                                         de_backend_conformance_totals *totals) {
    if (!desc || !totals)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_conformance_plugins: NULL argument");
    const de_session_plugin_api *api = de_session_plugin_get_api(desc->plugin);
    if (!api)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_conformance_plugins: NULL plugin");
    u32 seats = desc->seats ? desc->seats : api->min_seats;
    if (seats < api->min_seats || seats > api->max_seats)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%u seats; the plug-in takes %u to %u", seats,
                       api->min_seats, api->max_seats);
    pc *p = DE_NEW(de_heap_allocator(), pc, DE_MEM_NET);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "plug-in conformance");
    memset(p, 0, sizeof *p);
    p->s = (suite){"plugin", desc->report, desc->report_user, totals};
    p->d = desc;
    p->api = api;
    p->alloc = de_heap_allocator();
    p->cfg = (de_session_plugin_config){.seats = seats, .data = desc->config,
                                        .size = desc->config ? desc->config_size : 0};
    p->games = desc->games ? desc->games : 4u;
    p->max_steps = desc->max_steps ? desc->max_steps : 200u;
    p->rng = desc->seed ^ 0x5bd1e995u;
    static const char *const names[PC_COUNT] = {"determinism",      "snapshot_restore",
                                                "view_isolation",   "hidden_data_leak",
                                                "timeouts",         "rejected_unchanged",
                                                "seed_in_view",      "crash_isolation"};
    for (u32 i = 0; i < PC_COUNT; ++i)
        p->c[i].name = names[i];
    for (u32 g = 0; g < p->games; ++g) {
        pc_lockstep(p, g);
        pc_isolation(p, g);
    }
    pc_hidden(p);
    char crash_detail[DETAIL_CAP];
    int crash = de_backend_conformance_crash_isolation(desc, seats, crash_detail,
                                                       sizeof crash_detail);
    if (crash == DE_BACKEND_CRASH_FAIL)
        pc_fail(p, PC_CRASH, "%s", crash_detail);
    else if (crash == DE_BACKEND_CRASH_PASS)
        p->c[PC_CRASH].ran = true;
    for (u32 i = 0; i < PC_COUNT; ++i) {
        pc_check *c = &p->c[i];
        if (c->failed)
            emit(&p->s, DE_BACKEND_CONFORMANCE_FAIL, c->name, api->name, "%s", c->detail);
        else if (c->ran)
            emit(&p->s, DE_BACKEND_CONFORMANCE_PASS, c->name, api->name, NULL);
        else if (i == PC_HIDDEN)
            emit(&p->s, DE_BACKEND_CONFORMANCE_SKIP, c->name, api->name,
                 "no hidden-data pairs given (de_backend_conformance_plugins_desc.hidden)");
        else if (i == PC_CRASH)
            emit(&p->s, DE_BACKEND_CONFORMANCE_SKIP, c->name, api->name, "%s", crash_detail);
        else if (i == PC_TIMEOUTS)
            emit(&p->s, DE_BACKEND_CONFORMANCE_SKIP, c->name, api->name,
                 "the plug-in set no turn timer in %u games", p->games);
        else
            emit(&p->s, DE_BACKEND_CONFORMANCE_SKIP, c->name, api->name,
                 "no step reached this check");
    }
    for (u32 i = 0; i < PC_SLOTS; ++i)
        if (p->buf[i])
            DE_FREE(p->alloc, p->buf[i], p->cap[i]);
    DE_FREE(p->alloc, p, sizeof *p);
    return DE_OK;
}
