/*
 * client.c: the game-side client of a de_backend service (DENG-954, Disegno DBE-R22).
 *
 * Every call runs as a DEngine background task; the caller only copies its arguments and submits
 * (DBE-R22.AC1). The task sends the request with the transport, refreshes an expired access token
 * once and retries (AC2), and retries connection failures, timeouts, 429 and 5xx with backoff.
 * A POST gets one random Idempotency-Key that every attempt reuses, so the service creates one
 * resource however many attempts reach it (AC3). Errors map 1:1 to the API codes through
 * DE_BACKEND_API_ERRORS.
 */
#include "backend_internal.h"

#include <dengine/de_backend_client.h>
#include <dengine/de_json.h>
#include <dengine/de_platform.h>
#include <dengine/de_task.h>

#include <stdio.h>
#include <string.h>

#define TOKEN_MAX 2048u
#define URL_MAX   1024u
#define HEAD_MAX  16384u
#define BACKOFF_CAP_MS 8000u

struct de_backend_client {
    const de_allocator *alloc;
    u32 tag;
    de_task_system *ts;
    char base[URL_MAX];
    char tenant[33];
    de_backend_transport_fn transport;
    void *transport_user;
    de_backend_token_store store;
    bool has_store;
    u32 max_attempts, backoff_ms, timeout_ms, max_reply;
    void (*sleep_ms)(u32 ms, void *user);
    void *sleep_user;
    char host[64]; /* built-in transport: numeric loopback address */
    u16 port;
    de_mutex lock; /* everything below */
    de_cond idle;
    u32 inflight;
    bool online;
    char access[TOKEN_MAX];
    char refresh[TOKEN_MAX];
    u64 token_gen; /* bumped on every new token pair */
};

struct de_backend_call {
    de_backend_client *c;
    const de_allocator *alloc;
    u32 tag;
    de_mutex lock;
    de_cond done_cond;
    u32 refs; /* caller + task */
    bool done;
    bool sign_in;
    bool needs_auth;
    bool account_scope; /* /v1/account/... instead of /v1/{tenant}/... */
    bool forget_tokens; /* a 2xx reply signs the client out (account deletion) */
    char method[8];
    char path[URL_MAX];
    char idem[33];
    char *body; /* request body copy */
    size_t body_len;
    char *reply;
    size_t reply_cap;
    de_backend_call_result result;
    char code[64];
};

/* ---------- Error names ---------- */

static const char *const k_client_names[] = {"ok",         "offline",   "timeout",
                                             "protocol",   "signed_out", "too_large",
                                             "unknown_api_error"};
static const char *const k_api_codes[] = {
#define X(name, code) code,
    DE_BACKEND_API_ERRORS(X)
#undef X
};
#define API_FIRST ((u32)DE_BACKEND_CLIENT_UNKNOWN_API_ERROR + 1u)

const char *de_backend_client_error_name(de_backend_client_error e) {
    if ((u32)e < API_FIRST)
        return k_client_names[e];
    if ((u32)e < (u32)DE_BACKEND_CLIENT_ERROR_COUNT_)
        return k_api_codes[(u32)e - API_FIRST];
    return "";
}

de_backend_client_error de_backend_client_error_from_code(de_str code) {
    for (u32 i = 0; i < sizeof k_api_codes / sizeof k_api_codes[0]; ++i) {
        if (code.len == strlen(k_api_codes[i]) && code.ptr &&
            memcmp(code.ptr, k_api_codes[i], code.len) == 0)
            return (de_backend_client_error)(API_FIRST + i);
    }
    return DE_BACKEND_CLIENT_UNKNOWN_API_ERROR;
}

/* ---------- Built-in transport: plain HTTP/1.1 to loopback ---------- */

/* Finds header `name` (lower case) in the head `h`; writes its value. */
static bool head_value(de_str h, const char *name, de_str *out) {
    const size_t nl = strlen(name);
    size_t i = 0;
    while (i < h.len) {
        size_t e = i;
        while (e < h.len && h.ptr[e] != '\n')
            ++e;
        if (e - i > nl && h.ptr[i + nl] == ':') {
            bool same = true;
            for (size_t k = 0; k < nl && same; ++k) {
                char ch = h.ptr[i + k];
                if (ch >= 'A' && ch <= 'Z')
                    ch = (char)(ch - 'A' + 'a');
                same = ch == name[k];
            }
            if (same) {
                size_t v = i + nl + 1, ve = e;
                while (v < ve && (h.ptr[v] == ' ' || h.ptr[v] == '\t'))
                    ++v;
                while (ve > v && (h.ptr[ve - 1] == '\r' || h.ptr[ve - 1] == ' '))
                    --ve;
                *out = (de_str){h.ptr + v, ve - v};
                return true;
            }
        }
        i = e + 1;
    }
    return false;
}

static de_backend_transport_status builtin_transport(const de_backend_http_request *req,
                                                     u16 *status, char *body, size_t cap,
                                                     size_t *body_len, void *user) {
    de_backend_client *c = user;
    /* url = base + path; the base is "http://host:port". */
    const size_t bl = strlen(c->base);
    const char *path = req->url + bl;
    char head[URL_MAX + 512];
    int n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\nAccept: "
                     "application/json\r\nContent-Length: %zu\r\n",
                     req->method, path, c->host, (unsigned)c->port, req->body.len);
    if (n > 0 && (size_t)n < sizeof head && req->body.len)
        n += snprintf(head + n, sizeof head - (size_t)n,
                      "Content-Type: application/json\r\n");
    if (n > 0 && (size_t)n < sizeof head && req->idempotency_key)
        n += snprintf(head + n, sizeof head - (size_t)n, "Idempotency-Key: %s\r\n",
                      req->idempotency_key);
    if (n > 0 && (size_t)n < sizeof head)
        n += snprintf(head + n, sizeof head - (size_t)n, "\r\n");
    if (n <= 0 || (size_t)n >= sizeof head)
        return DE_BACKEND_TRANSPORT_OFFLINE;
    /* The Authorization header can be long: send it as its own piece before the blank line. */
    char auth[TOKEN_MAX + 32];
    int an = 0;
    if (req->authorization) {
        an = snprintf(auth, sizeof auth, "Authorization: %s\r\n", req->authorization);
        if (an <= 0 || (size_t)an >= sizeof auth)
            return DE_BACKEND_TRANSPORT_OFFLINE;
    }
    const size_t raw_cap = cap + HEAD_MAX;
    char *raw = (char *)DE_ALLOC(c->alloc, raw_cap, 1, c->tag);
    if (!raw)
        return DE_BACKEND_TRANSPORT_OFFLINE;
    size_t raw_len = 0;
    const de_str pieces[3] = {{head, (size_t)n - 2u}, {auth, (size_t)an}, {"\r\n", 2}};
    de_backend_transport_status st = (de_backend_transport_status)de__bc_exchange(
        c->host, c->port, pieces, 3, req->body, req->timeout_ms, raw, raw_cap, &raw_len);
    if (st == DE_BACKEND_TRANSPORT_OK) {
        /* "HTTP/1.1 200 ...\r\n...\r\n\r\nbody" */
        size_t he = 0;
        for (size_t i = 0; i + 3 < raw_len; ++i) {
            if (memcmp(raw + i, "\r\n\r\n", 4) == 0) {
                he = i + 4;
                break;
            }
        }
        if (he == 0 || raw_len < 12 || memcmp(raw, "HTTP/1.", 7) != 0 || raw[9] < '1' ||
            raw[9] > '5') {
            st = DE_BACKEND_TRANSPORT_TIMEOUT; /* incomplete or not HTTP */
        } else {
            *status = (u16)((raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0'));
            size_t blen = raw_len - he;
            de_str cl;
            if (head_value((de_str){raw, he}, "content-length", &cl)) {
                size_t want = 0;
                for (size_t i = 0; i < cl.len && cl.ptr[i] >= '0' && cl.ptr[i] <= '9'; ++i)
                    want = want * 10u + (size_t)(cl.ptr[i] - '0');
                if (want > blen)
                    st = DE_BACKEND_TRANSPORT_TIMEOUT;
                else
                    blen = want;
            }
            if (st == DE_BACKEND_TRANSPORT_OK && blen > cap)
                st = DE_BACKEND_TRANSPORT_TOO_LARGE;
            if (st == DE_BACKEND_TRANSPORT_OK) {
                memcpy(body, raw + he, blen);
                *body_len = blen;
            }
        }
    }
    DE_FREE(c->alloc, raw, raw_cap);
    return st;
}

/* Splits "http://host:port" into a numeric loopback host; false when it is not one. */
static bool parse_loopback(const char *url, char host[64], u16 *port) {
    if (strncmp(url, "http://", 7) != 0)
        return false;
    const char *h = url + 7;
    const char *colon = NULL;
    if (h[0] == '[') {
        const char *e = strchr(h, ']');
        if (!e || e[1] != ':')
            return false;
        if ((size_t)(e - h - 1) >= 64)
            return false;
        memcpy(host, h + 1, (size_t)(e - h - 1));
        host[e - h - 1] = 0;
        colon = e + 1;
    } else {
        colon = strchr(h, ':');
        if (!colon || (size_t)(colon - h) >= 64)
            return false;
        memcpy(host, h, (size_t)(colon - h));
        host[colon - h] = 0;
    }
    if (strcmp(host, "localhost") == 0)
        snprintf(host, 64, "127.0.0.1");
    u32 p = 0;
    const char *d = colon + 1;
    if (!*d)
        return false;
    for (; *d; ++d) {
        if (*d < '0' || *d > '9' || (p = p * 10u + (u32)(*d - '0')) > 65535u)
            return false;
    }
    if (p == 0)
        return false;
    *port = (u16)p;
    bool loopback = false;
    if (de__bs_check_address(host, &loopback) != DE_OK) {
        de_error_clear();
        return false;
    }
    return loopback;
}

/* ---------- Client ---------- */

static void sleep_ms(de_backend_client *c, u32 ms) {
    if (c->sleep_ms)
        c->sleep_ms(ms, c->sleep_user);
    else
        de_sleep_ns((u64)ms * 1000000ull);
}

de_result de_backend_client_create(const de_backend_client_desc *d, de_backend_client **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_client_create: NULL out");
    *out = NULL;
    if (!d || !d->tasks || !d->base_url || !d->tenant || strlen(d->tenant) < 2 ||
        strlen(d->tenant) > 32 || strlen(d->base_url) >= URL_MAX / 2)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_client_create: tasks, base_url and tenant are required");
    char host[64] = {0};
    u16 port = 0;
    if (!d->transport) {
        if (strncmp(d->base_url, "https://", 8) == 0)
            return DE_FAIL(DE_ERR_UNSUPPORTED,
                           "de_backend_client_create: https needs a platform transport");
        if (!parse_loopback(d->base_url, host, &port))
            return DE_FAIL(DE_ERR_UNSUPPORTED,
                           "de_backend_client_create: the built-in transport speaks plain HTTP "
                           "to loopback only (http://127.0.0.1:<port>)");
    }
    const de_allocator *alloc = d->allocator ? d->allocator : de_heap_allocator();
    const u32 tag = de__backend_tag();
    de_backend_client *c = DE_NEW(alloc, de_backend_client, tag);
    if (!c)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_client_create: no memory");
    memset(c, 0, sizeof *c);
    c->alloc = alloc;
    c->tag = tag;
    c->ts = d->tasks;
    snprintf(c->base, sizeof c->base, "%s", d->base_url);
    snprintf(c->tenant, sizeof c->tenant, "%s", d->tenant);
    c->transport = d->transport ? d->transport : builtin_transport;
    c->transport_user = d->transport ? d->transport_user : c;
    if (d->token_store) {
        c->store = *d->token_store;
        c->has_store = c->store.load && c->store.save && c->store.clear;
    }
    c->max_attempts = d->max_attempts ? d->max_attempts : 4u;
    c->backoff_ms = d->backoff_ms ? d->backoff_ms : 250u;
    c->timeout_ms = d->timeout_ms ? d->timeout_ms : 10000u;
    c->max_reply = d->max_reply_bytes ? d->max_reply_bytes : (1u << 20);
    c->sleep_ms = d->sleep_ms;
    c->sleep_user = d->sleep_user;
    memcpy(c->host, host, sizeof host);
    c->port = port;
    c->online = true;
    de_mutex_init(&c->lock);
    de_cond_init(&c->idle);
    if (c->has_store) {
        size_t len = 0;
        if (c->store.load(c->store.user, c->tenant, c->refresh, sizeof c->refresh - 1, &len) ==
                DE_OK &&
            len < sizeof c->refresh)
            c->refresh[len] = 0;
        else
            c->refresh[0] = 0;
        de_error_clear();
    }
    *out = c;
    return DE_OK;
}

void de_backend_client_destroy(de_backend_client *c) {
    if (!c)
        return;
    de_mutex_lock(&c->lock);
    while (c->inflight)
        de_cond_wait(&c->idle, &c->lock);
    de_mutex_unlock(&c->lock);
    de_cond_destroy(&c->idle);
    de_mutex_destroy(&c->lock);
    memset(c->access, 0, sizeof c->access);
    memset(c->refresh, 0, sizeof c->refresh);
    DE_FREE(c->alloc, c, sizeof *c);
}

bool de_backend_client_online(const de_backend_client *c) {
    if (!c)
        return false;
    de_mutex_lock((de_mutex *)&c->lock);
    const bool on = c->online;
    de_mutex_unlock((de_mutex *)&c->lock);
    return on;
}

bool de_backend_client_signed_in(const de_backend_client *c) {
    if (!c)
        return false;
    de_mutex_lock((de_mutex *)&c->lock);
    const bool in = c->refresh[0] != 0;
    de_mutex_unlock((de_mutex *)&c->lock);
    return in;
}

void de_backend_client_sign_out(de_backend_client *c) {
    if (!c)
        return;
    de_mutex_lock(&c->lock);
    memset(c->access, 0, sizeof c->access);
    memset(c->refresh, 0, sizeof c->refresh);
    c->token_gen++;
    if (c->has_store)
        (void)c->store.clear(c->store.user, c->tenant);
    de_mutex_unlock(&c->lock);
    de_error_clear();
}

/* Parses a reply body as JSON; NULL when it is not JSON. */
static de_json_doc *parse_reply(de_str body) {
    de_json_doc *doc = NULL;
    if (!body.len || de_json_parse(NULL, body, &doc, NULL) != DE_OK) {
        de_error_clear();
        return NULL;
    }
    return doc;
}

/* Reads the tokens of a sign-in or refresh reply and keeps them. Caller holds no lock. */
static bool take_tokens(de_backend_client *c, de_str body) {
    de_json_doc *doc = parse_reply(body);
    if (!doc)
        return false;
    const de_json *root = de_json_doc_root(doc);
    de_str at = {NULL, 0}, rt = {NULL, 0};
    const bool ok = de_json_as_string(de_json_get(root, "access_token"), &at) &&
                    de_json_as_string(de_json_get(root, "refresh_token"), &rt) && at.len &&
                    rt.len && at.len < TOKEN_MAX && rt.len < TOKEN_MAX &&
                    !memchr(at.ptr, '\r', at.len) && !memchr(at.ptr, '\n', at.len) &&
                    !memchr(rt.ptr, '"', rt.len) && !memchr(rt.ptr, '\\', rt.len);
    if (ok) {
        de_mutex_lock(&c->lock);
        memcpy(c->access, at.ptr, at.len);
        c->access[at.len] = 0;
        memcpy(c->refresh, rt.ptr, rt.len);
        c->refresh[rt.len] = 0;
        c->token_gen++;
        if (c->has_store)
            (void)c->store.save(c->store.user, c->tenant, rt);
        de_mutex_unlock(&c->lock);
        de_error_clear();
    }
    de_json_doc_destroy(doc);
    return ok;
}

static void url_of(const de_backend_client *c, const char *path, char *url, size_t cap) {
    snprintf(url, cap, "%s/v1/%s/%s", c->base, c->tenant, path);
}

/* /v1/account itself for an empty path, else /v1/account/{path}. */
static void account_url_of(const de_backend_client *c, const char *path, char *url, size_t cap) {
    snprintf(url, cap, "%s/v1/account%s%s", c->base, path[0] ? "/" : "", path);
}

static void set_online(de_backend_client *c, bool on) {
    de_mutex_lock(&c->lock);
    c->online = on;
    de_mutex_unlock(&c->lock);
}

/* Refreshes the token pair unless another call already did since `seen_gen`. The lock is held
 * across the exchange, so calls that expire together share one refresh. */
static bool refresh_tokens(de_backend_client *c, de_backend_call *call, u64 seen_gen) {
    de_mutex_lock(&c->lock);
    if (c->token_gen != seen_gen) {
        de_mutex_unlock(&c->lock);
        return true;
    }
    if (!c->refresh[0]) {
        de_mutex_unlock(&c->lock);
        return false;
    }
    char body[TOKEN_MAX + 32];
    snprintf(body, sizeof body, "{\"refresh_token\":\"%s\"}", c->refresh);
    char url[URL_MAX + 64];
    url_of(c, "auth/refresh", url, sizeof url);
    const de_backend_http_request r = {"POST", url, NULL, NULL, de_str_from_cstr(body),
                                       c->timeout_ms};
    u16 status = 0;
    size_t len = 0;
    const de_backend_transport_status st =
        c->transport(&r, &status, call->reply, c->max_reply, &len, c->transport_user);
    memset(body, 0, sizeof body);
    call->result.attempts++;
    if (st == DE_BACKEND_TRANSPORT_OK)
        c->online = true;
    else if (st == DE_BACKEND_TRANSPORT_OFFLINE)
        c->online = false;
    if (st != DE_BACKEND_TRANSPORT_OK || status != 200) {
        if (st == DE_BACKEND_TRANSPORT_OK && status == 401) {
            /* The refresh token is dead: sign out. */
            memset(c->access, 0, sizeof c->access);
            memset(c->refresh, 0, sizeof c->refresh);
            c->token_gen++;
            if (c->has_store)
                (void)c->store.clear(c->store.user, c->tenant);
            de_error_clear();
        }
        de_mutex_unlock(&c->lock);
        return false;
    }
    de_mutex_unlock(&c->lock);
    return take_tokens(c, (de_str){call->reply, len});
}

/* Sets result.error and result.code from an error reply. */
static void fill_error(de_backend_call *call, de_str body) {
    call->result.error = DE_BACKEND_CLIENT_PROTOCOL;
    de_json_doc *doc = parse_reply(body);
    if (!doc)
        return;
    de_str code = {NULL, 0};
    if (de_json_as_string(de_json_get(de_json_get(de_json_doc_root(doc), "error"), "code"),
                          &code) &&
        code.len && code.len < sizeof call->code) {
        memcpy(call->code, code.ptr, code.len);
        call->code[code.len] = 0;
        call->result.code = (de_str){call->code, code.len};
        call->result.error = de_backend_client_error_from_code(call->result.code);
    }
    de_json_doc_destroy(doc);
}

static bool code_is(const de_backend_call *call, const char *code) {
    return call->result.code.len && strcmp(call->code, code) == 0;
}

static void call_free(de_backend_call *call) {
    de_cond_destroy(&call->done_cond);
    de_mutex_destroy(&call->lock);
    if (call->body)
        DE_FREE(call->alloc, call->body, call->body_len);
    if (call->reply)
        DE_FREE(call->alloc, call->reply, call->reply_cap);
    DE_FREE(call->alloc, call, sizeof *call);
}

static void call_unref(de_backend_call *call) {
    de_mutex_lock(&call->lock);
    const u32 left = --call->refs;
    de_mutex_unlock(&call->lock);
    if (!left)
        call_free(call);
}

/* The task: attempts, refresh, backoff. */
static void run_call(void *user) {
    de_backend_call *call = user;
    de_backend_client *c = call->c;
    char url[URL_MAX * 2 + 64];
    if (call->account_scope)
        account_url_of(c, call->path, url, sizeof url);
    else
        url_of(c, call->path, url, sizeof url);
    char auth[TOKEN_MAX + 16];
    bool refreshed = false;
    u32 backoff = c->backoff_ms;
    u32 tries = 0; /* attempts counted against max_attempts */
    call->result.error = DE_BACKEND_CLIENT_OFFLINE;
    for (;;) {
        u64 gen = 0;
        const char *authz = NULL;
        if (call->needs_auth) {
            de_mutex_lock(&c->lock);
            gen = c->token_gen;
            const bool have_access = c->access[0] != 0;
            const bool have_refresh = c->refresh[0] != 0;
            if (have_access)
                snprintf(auth, sizeof auth, "Bearer %s", c->access);
            de_mutex_unlock(&c->lock);
            if (!have_access) {
                /* A stored refresh token but no access token yet (a new run): refresh first. */
                if (!have_refresh || refreshed || !refresh_tokens(c, call, gen)) {
                    /* Signed out, or the refresh could not reach the service. */
                    call->result.error = de_backend_client_signed_in(c)
                                             ? DE_BACKEND_CLIENT_OFFLINE
                                             : DE_BACKEND_CLIENT_SIGNED_OUT;
                    break;
                }
                refreshed = true;
                continue;
            }
            authz = auth;
        }
        const de_backend_http_request r = {
            call->method, url, authz, call->idem[0] ? call->idem : NULL,
            (de_str){call->body, call->body_len}, c->timeout_ms};
        u16 status = 0;
        size_t len = 0;
        const de_backend_transport_status st =
            c->transport(&r, &status, call->reply, call->reply_cap, &len, c->transport_user);
        memset(auth, 0, sizeof auth);
        call->result.attempts++;
        tries++;
        call->result.code = (de_str){NULL, 0};
        bool retry = false;
        if (st == DE_BACKEND_TRANSPORT_OK) {
            set_online(c, true);
            call->result.status = status;
            call->result.body = (de_str){call->reply, len};
            if (status >= 200 && status < 300) {
                call->result.error = DE_BACKEND_CLIENT_OK;
                if (call->sign_in && !take_tokens(c, call->result.body))
                    call->result.error = DE_BACKEND_CLIENT_PROTOCOL;
                if (call->forget_tokens)
                    de_backend_client_sign_out(c);
                break;
            }
            fill_error(call, call->result.body);
            if (status == 401 && call->needs_auth && !refreshed &&
                (code_is(call, "token_expired") || code_is(call, "invalid_access_token"))) {
                /* DBE-R22.AC2: refresh once, retry once (not counted against max_attempts). */
                refreshed = true;
                if (refresh_tokens(c, call, gen)) {
                    tries--;
                    continue;
                }
                break;
            }
            retry = status == 429 || status >= 500;
        } else {
            call->result.status = 0;
            call->result.body = (de_str){NULL, 0};
            if (st == DE_BACKEND_TRANSPORT_OFFLINE) {
                set_online(c, false);
                call->result.error = DE_BACKEND_CLIENT_OFFLINE;
            } else if (st == DE_BACKEND_TRANSPORT_TIMEOUT) {
                call->result.error = DE_BACKEND_CLIENT_TIMEOUT;
            } else {
                call->result.error = DE_BACKEND_CLIENT_TOO_LARGE;
            }
            retry = st != DE_BACKEND_TRANSPORT_TOO_LARGE;
        }
        if (!retry || tries >= c->max_attempts)
            break;
        sleep_ms(c, backoff);
        backoff = backoff >= BACKOFF_CAP_MS / 2 ? BACKOFF_CAP_MS : backoff * 2u;
    }
    de_mutex_lock(&call->lock);
    call->done = true;
    de_cond_broadcast(&call->done_cond);
    de_mutex_unlock(&call->lock);
    call_unref(call);
    /* Last: after this the client may be destroyed. */
    de_mutex_lock(&c->lock);
    if (--c->inflight == 0)
        de_cond_broadcast(&c->idle);
    de_mutex_unlock(&c->lock);
}

static bool method_ok(const char *m) {
    static const char *const k[] = {"GET", "POST", "PUT", "PATCH", "DELETE"};
    for (u32 i = 0; i < 5; ++i)
        if (strcmp(m, k[i]) == 0)
            return true;
    return false;
}

static bool path_ok(const char *p) {
    if (!*p || *p == '/' || strlen(p) >= URL_MAX)
        return false;
    for (; *p; ++p)
        if ((unsigned char)*p <= ' ' || (unsigned char)*p >= 0x7f)
            return false;
    return true;
}

typedef struct call_opts {
    bool account_scope;
    bool forget_tokens;
    bool no_auth; /* sends no Authorization header; only the fixed auth-challenge paths */
} call_opts;

static de_result start_opts(de_backend_client *c, const char *method, const char *path,
                            de_str body, bool sign_in, call_opts opts, de_backend_call **out);

static de_result start(de_backend_client *c, const char *method, const char *path, de_str body,
                       bool sign_in, de_backend_call **out) {
    return start_opts(c, method, path, body, sign_in, (call_opts){false, false, false}, out);
}

static de_result start_opts(de_backend_client *c, const char *method, const char *path,
                            de_str body, bool sign_in, call_opts opts, de_backend_call **out) {
    const de_allocator *a = c->alloc;
    de_backend_call *call = DE_NEW(a, de_backend_call, c->tag);
    if (!call)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_client: no memory for a call");
    memset(call, 0, sizeof *call);
    call->c = c;
    call->alloc = a;
    call->tag = c->tag;
    call->refs = 2;
    call->sign_in = sign_in;
    call->needs_auth = !sign_in && !opts.no_auth;
    call->account_scope = opts.account_scope;
    call->forget_tokens = opts.forget_tokens;
    snprintf(call->method, sizeof call->method, "%s", method);
    snprintf(call->path, sizeof call->path, "%s", path);
    call->reply_cap = c->max_reply;
    call->reply = (char *)DE_ALLOC(a, call->reply_cap, 1, c->tag);
    if (body.len) {
        call->body = (char *)DE_ALLOC(a, body.len, 1, c->tag);
        if (call->body) {
            memcpy(call->body, body.ptr, body.len);
            call->body_len = body.len;
        }
    }
    if (!call->reply || (body.len && !call->body)) {
        if (call->reply)
            DE_FREE(a, call->reply, call->reply_cap);
        if (call->body)
            DE_FREE(a, call->body, call->body_len);
        DE_FREE(a, call, sizeof *call);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_client: no memory for a call");
    }
    if (strcmp(method, "POST") == 0) {
        /* DBE-R22.AC3: one key for every attempt of this POST. */
        u8 raw[16];
        if (de__backend_random(raw, sizeof raw) != DE_OK) {
            de_error_clear();
            for (u32 i = 0; i < sizeof raw; ++i)
                raw[i] = (u8)(((uintptr_t)call >> (i % 8u)) ^ (i * 151u));
        }
        static const char hex[] = "0123456789abcdef";
        for (u32 i = 0; i < sizeof raw; ++i) {
            call->idem[2 * i] = hex[raw[i] >> 4];
            call->idem[2 * i + 1] = hex[raw[i] & 15u];
        }
        call->idem[32] = 0;
    }
    de_mutex_init(&call->lock);
    de_cond_init(&call->done_cond);
    de_mutex_lock(&c->lock);
    c->inflight++;
    de_mutex_unlock(&c->lock);
    *out = call;
    de_task_submit(c->ts, DE_TASK_POOL_BACKGROUND, run_call, call, NULL);
    return DE_OK;
}

de_result de_backend_client_sign_in(de_backend_client *c, const char *provider, de_str body,
                                    de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_client_sign_in: NULL out");
    *out = NULL;
    if (!c || !provider || !*provider || strlen(provider) > 32 || strchr(provider, '/') ||
        (body.len && !body.ptr))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_client_sign_in: bad arguments");
    char path[64];
    snprintf(path, sizeof path, "auth/%s", provider);
    if (!path_ok(path))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_client_sign_in: bad provider");
    return start(c, "POST", path, body, true, out);
}

/* DENG-1264: the only routes a signed-out client may call besides sign-in. The paths are fixed
 * here; de_backend_client_call never reaches them without a token. */
static de_result start_unauthenticated(de_backend_client *c, const char *path, const char *fn,
                                       de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL out", fn);
    *out = NULL;
    if (!c)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL client", fn);
    return start_opts(c, "POST", path, (de_str){NULL, 0}, false, (call_opts){false, false, true},
                      out);
}

de_result de_backend_auth_challenge_get(de_backend_client *c, de_backend_call **out) {
    return start_unauthenticated(c, "auth/device/challenge", "de_backend_auth_challenge_get",
                                 out);
}

de_result de_backend_auth_apple_nonce_get(de_backend_client *c, de_backend_call **out) {
    return start_unauthenticated(c, "auth/apple/nonce", "de_backend_auth_apple_nonce_get", out);
}

de_result de_backend_client_call(de_backend_client *c, const char *method, const char *path,
                                 de_str body, de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_client_call: NULL out");
    *out = NULL;
    if (!c || !method || !path || !method_ok(method) || !path_ok(path) ||
        (body.len && !body.ptr))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_client_call: a method (GET, POST, PUT, PATCH, DELETE) and a "
                       "relative path are required");
    return start(c, method, path, body, false, out);
}

de_result de_backend_account_export(de_backend_client *c, de_backend_data_scope scope,
                                    de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_account_export: NULL out");
    *out = NULL;
    if (!c || (scope != DE_BACKEND_DATA_TENANT && scope != DE_BACKEND_DATA_ACCOUNT))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_account_export: bad arguments");
    const bool account = scope == DE_BACKEND_DATA_ACCOUNT;
    return start_opts(c, "GET", account ? "export" : "me/export", (de_str){NULL, 0}, false,
                      (call_opts){account, false, false}, out);
}

de_result de_backend_account_delete(de_backend_client *c, de_backend_data_scope scope,
                                    de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_account_delete: NULL out");
    *out = NULL;
    if (!c || (scope != DE_BACKEND_DATA_TENANT && scope != DE_BACKEND_DATA_ACCOUNT))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_account_delete: bad arguments");
    const bool account = scope == DE_BACKEND_DATA_ACCOUNT;
    return start_opts(c, "DELETE", account ? "" : "me", (de_str){NULL, 0}, false,
                      (call_opts){account, true, false}, out);
}

de_result de_backend_auth_link(de_backend_client *c, de_str body, de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_link: NULL out");
    *out = NULL;
    if (!c || !body.ptr || body.len == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_link: bad arguments");
    return start_opts(c, "POST", "credentials", body, false, (call_opts){true, false, false}, out);
}

de_result de_backend_auth_unlink(de_backend_client *c, i64 id, de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_unlink: NULL out");
    *out = NULL;
    if (!c || id <= 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_auth_unlink: bad arguments");
    char path[48];
    (void)snprintf(path, sizeof path, "credentials/%lld", (long long)id);
    return start_opts(c, "DELETE", path, (de_str){NULL, 0}, false,
                      (call_opts){true, false, false}, out);
}

de_result de_backend_moderation_account_get(de_backend_client *c, i64 account_id,
                                            de_backend_call **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_moderation_account_get: NULL out");
    *out = NULL;
    if (!c || account_id <= 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_moderation_account_get: bad arguments");
    char path[64];
    (void)snprintf(path, sizeof path, "moderation/accounts/%lld", (long long)account_id);
    return start(c, "GET", path, (de_str){NULL, 0}, false, out);
}

bool de_backend_call_done(const de_backend_call *call) {
    if (!call)
        return true;
    de_mutex_lock((de_mutex *)&call->lock);
    const bool d = call->done;
    de_mutex_unlock((de_mutex *)&call->lock);
    return d;
}

de_result de_backend_call_result_get(const de_backend_call *call, de_backend_call_result *out) {
    if (!call || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_call_result_get: NULL argument");
    if (!de_backend_call_done(call))
        return DE_ERR_BUSY;
    *out = call->result;
    return DE_OK;
}

void de_backend_call_wait(de_backend_call *call) {
    if (!call)
        return;
    de_mutex_lock(&call->lock);
    while (!call->done)
        de_cond_wait(&call->done_cond, &call->lock);
    de_mutex_unlock(&call->lock);
}

void de_backend_call_release(de_backend_call *call) {
    if (call)
        call_unref(call);
}
