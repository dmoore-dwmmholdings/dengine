/* server.c: the backend HTTP/1.1 server (DENG-938, DBE-R1).
 *
 * One thread, non-blocking sockets and poll. Each connection moves through
 *     READ_HEAD -> READ_BODY -> WRITE -> (READ_HEAD again | DRAIN -> closed)
 * Routing runs as soon as the head is parsed, so 404, 405 and 413 go out before the body is read
 * (DBE-R1.AC1). A connection that answers before reading its body closes afterwards: the server
 * shuts down its write side and drains the input for a short time, so the client sees the
 * response instead of a reset. Keep-alive and pipelining work one request at a time.
 * A handler may defer (DENG-1005): its connection parks in CS_PENDING until the wait it named is
 * ready, and the handler then runs again on this thread, so slow outbound work (the auth provider
 * fetches) never blocks the poll loop.
 * A parked connection stays in the poll set (DENG-1154): when its client goes away, the server
 * releases the wait (which cancels a hook call or drops an auth fetch waiter) and closes the
 * connection, without running the handler again. See watch_parked for what counts as "gone".
 *
 * Logs (DBE-R1 "structured logs without secrets"): one line per request with the id, method,
 * path, tenant, route, status, error code, duration and sizes. Never headers, the query string
 * or the body. */
#include "backend/backend_internal.h"
#include "core/de_compiler.h"

#include <dengine/de_platform.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

#define MAX_SEGMENTS   16u
#define DRAIN_MS       1000u
#define PENDING_POLL_MS 5
#define CLIENT_CLOSED_STATUS 499u /* logged for a parked request whose client left (DENG-1154) */
#define READ_CHUNK     4096u
#define ID_LEN         21u /* "req_" + 16 hex + NUL */
#define ERR_CODE_MAX   48u
#define TENANT_ID_MAX  32u

/* ---------- Types ---------- */

typedef struct route_seg {
    de_str text; /* literal, or the parameter name */
    bool param;
} route_seg;

typedef struct route {
    de_backend_method method;
    de_backend_scope scope;
    route_seg segs[MAX_SEGMENTS];
    u32 seg_count;
    u32 literal_count;
    u32 max_body_bytes;
    de_backend_handler_fn handler;
    void *user;
    bool skip_auth;
    bool allow_banned; /* the account's own export and deletion (DBE-R45.AC4) */
    char service[33];  /* "" or the service id whose token this route takes (DENG-1035) */
    de_backend_route_class route_class;
    char *text; /* owned copy of pattern, name and tenant: "pattern\0name\0tenant\0" */
    size_t text_size;
    const char *name;
    const char *tenant; /* NULL = every tenant */
    char sunset[32];    /* IMF-fixdate of a deprecated route; "" = current (DBE-R27) */
} route;

typedef struct tenant {
    char id[TENANT_ID_MAX + 1];
    size_t id_len;
    u32 max_body_bytes;
    void *user;
    bool suspended; /* answers 503 tenant_suspended (DBE-R11) */
    bool removed;   /* kept until destroy: a request in flight may still point at it */
    u32 order;      /* 1-based place in the order tenants were added; never reused */
    de_backend_json_caps json; /* as given; clamped per request (DENG-1149) */
} tenant;

#define IDEMPOTENCY_KEY_MAX 64u
#define IDEMPOTENCY_TTL_S   86400

typedef struct idem {
    bool active;
    i64 account_id;
    de_str tenant, key;
    char method_path[600];
    char body_hash[65]; /* SHA-256 of the request body, hex */
} idem;

/* CS_PENDING: the handler deferred (DENG-1005); the connection waits for its wait to be ready. */
typedef enum conn_state {
    CS_READ_HEAD,
    CS_READ_BODY,
    CS_PENDING,
    CS_WRITE,
    CS_DRAIN,
    CS_DEAD
} conn_state;

struct de_backend_response {
    u16 status;
    bool written;
    bool using_writer;
    bool no_body;
    de_backend_jw jw;    /* also the body of respond_json / respond_error */
    de_strbuf headers;   /* extra "Name: value\r\n" lines */
    char error_code[ERR_CODE_MAX];
    char content_type[64]; /* "" = JSON; set by de__backend_respond_text (DENG-957) */
};

typedef struct conn conn;

struct de_backend_request {
    de_backend_server *srv;
    conn *c;
    de__http_head head;
    const route *rt;
    const tenant *tn;
    de_backend_scope scope;
    de_str segs[MAX_SEGMENTS]; /* path segments after the scope prefix */
    u32 seg_count;
    de_str body;
    char id[ID_LEN];
    de__barena arena;
    void *auth; /* the auth module's principal for this request (DENG-939) */
    /* Deferred responses (DENG-1005): set by de__backend_request_defer during a handler run. */
    const de__backend_wait_ops *defer_ops;
    void *defer_wait;
    void *defer_owner;
    void *resumed_wait; /* the wait of the run after a resume, for de__backend_request_wait */
};

struct conn {
    de__bsock sock;
    conn_state state;
    de_strbuf in;   /* received bytes; a request is in[0 .. head_len + body_len) */
    de_strbuf out;  /* bytes to send */
    size_t out_off;
    size_t head_len;
    size_t body_len;
    bool close_after;
    bool continue_sent;
    u64 accepted_ns;
    u64 first_byte_ns; /* of the current head; 0 until a byte arrives */
    u64 head_done_ns;
    u64 last_io_ns;
    u64 req_start_ns;
    u64 bytes_in;
    u8 peer[16]; /* client address (de__bs_accept) */
    de__http_header *headers; /* limits.max_headers entries */
    struct de_backend_request req;
    struct de_backend_response resp;
    /* While CS_PENDING: what the handler waits on and the state dispatch kept for the rerun. */
    const de__backend_wait_ops *wait_ops;
    void *wait;
    void *wait_owner;
    idem im;
    bool gated;
    /* Watching a parked connection (DENG-1154; watch_parked): */
    bool peer_eof;     /* the client sent FIN: it sends nothing more (connection-wide) */
    bool park_held;    /* bytes of a pipelined request wait unread behind the parked one */
    bool probe_sent;   /* the interim 100 Continue that asks a half-closed client to answer */
};

struct de_backend_server {
    const de_allocator *alloc;
    u32 tag;
    de_backend_limits limits;
    de_backend_db *db;
    char bind_address[64];
    u16 port_req;
    u16 port;
    de__bsock listener;
    bool sockets_started;
    de_backend_log_fn log;
    void *log_user;
    de_backend_auth_fn auth;
    void *auth_user;
    de__backend_limit_fn limiter; /* rate limits (DENG-940) */
    void *limiter_user;
    de__backend_admin_gate_fn admin_before; /* admin network, reason and audit (DENG-957) */
    de__backend_admin_after_fn admin_after;
    void *admin_user;
    de_log_category log_cat;
    /* Pointer arrays: a request keeps `rt` and `tn` while its body arrives, and adding a route or
     * a tenant during traffic must not move them (DBE-R11.AC1). */
    route **routes;
    u32 route_count, route_cap;
    tenant **tenants; /* removed tenants stay here (flagged) until destroy */
    u32 tenant_count, tenant_cap;
    conn **conns;
    u32 conn_count;
    de__bpoll *pollset;
    u64 id_counter;
    u64 started_ns; /* for the health route's uptime (DBE-R46) */
};

/* ---------- Small helpers ---------- */

static const char *const k_method_names[DE_BACKEND_METHOD_COUNT_] = {"GET", "POST", "PUT",
                                                                      "PATCH", "DELETE"};

const char *de_backend_method_name(de_backend_method m) {
    static const char *const lower[DE_BACKEND_METHOD_COUNT_] = {"get", "post", "put", "patch",
                                                                "delete"};
    return (unsigned)m < DE_BACKEND_METHOD_COUNT_ ? lower[m] : "";
}

/* An IMF-fixdate: "Sun, 06 Nov 1994 08:49:37 GMT" (RFC 9110 5.6.7), as the Sunset header needs. */
static bool valid_http_date(const char *s) {
    static const char shape[] = "Aaa, 00 Aaa 0000 00:00:00 GMT";
    if (strlen(s) != sizeof shape - 1)
        return false;
    for (size_t i = 0; i < sizeof shape - 1; ++i) {
        const char k = shape[i], c = s[i];
        if (k == '0' ? !(c >= '0' && c <= '9')
            : k == 'A' ? !(c >= 'A' && c <= 'Z')
            : k == 'a' ? !(c >= 'a' && c <= 'z')
                       : c != k)
            return false;
    }
    return true;
}

static u64 mix64(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static bool grow(const de_allocator *a, void **p, u32 *cap, u32 need, size_t elem, u32 tag) {
    if (need <= *cap)
        return true;
    u32 nc = *cap ? *cap * 2 : 8;
    while (nc < need)
        nc *= 2;
    void *np = DE_REALLOC(a, *p, (size_t)*cap * elem, (size_t)nc * elem, 16, tag);
    if (!np)
        return false;
    *p = np;
    *cap = nc;
    return true;
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ieq_cstr(const char *a, const char *b) {
    while (*a && *b) {
        if (lower(*a) != lower(*b))
            return false;
        a++;
        b++;
    }
    return *a == *b;
}

static bool valid_tenant_id(const char *id) {
    const size_t n = strlen(id);
    if (n < 2 || n > TENANT_ID_MAX || !(id[0] >= 'a' && id[0] <= 'z'))
        return false;
    for (size_t i = 1; i < n; ++i) {
        const char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return strcmp(id, "account") != 0;
}

static u32 limit_or(u32 v, u32 d) {
    return v ? v : d;
}

/* ---------- Server lifetime ---------- */

static de_result add_route_internal(de_backend_server *srv, const de_backend_route_desc *d);

/* GET /v1/_health, the route the reverse proxy and the service checks poll (DBE-R46). It reads
 * the database header, so a service that accepts connections but cannot reach its storage is
 * reported down (503 unavailable) and taken out of rotation. Holds no secrets. */
static void health_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_server *srv = de_backend_request_server(req);
    de_backend_stmt *st = NULL;
    bool row = false;
    de_result r = de_backend_db_prepare(srv->db, "SELECT version FROM de_schema LIMIT 1", &st);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        de_error_clear();
        de_backend_respond_error(resp, 503, "unavailable", "the database cannot be read",
                                 (de_str){NULL, 0});
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("status"));
    de_backend_jw_cstr(w, "ok");
    de_backend_jw_key(w, DE_STR("uptime_s"));
    de_backend_jw_i64(w, (i64)((de_time_now_ns() - srv->started_ns) / 1000000000ull));
    de_backend_jw_object_end(w);
}

static void api_spec_handler(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)user;
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    if (de_backend_server_api_spec(de_backend_request_server(req), w) != DE_OK) {
        de_error_clear();
        de_backend_respond_error(resp, 500, "internal_error", "the API spec could not be written",
                                 (de_str){NULL, 0});
    }
}

de_result de_backend_server_create(const de_backend_server_desc *desc, de_backend_server **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_create: NULL out");
    *out = NULL;
    const de_backend_server_desc d = desc ? *desc : (de_backend_server_desc){0};
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    const char *addr = d.bind_address ? d.bind_address : "127.0.0.1";
    if (strlen(addr) >= 64)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_create: bind_address too long");
    bool loopback = false;
    DE_TRY(de__bs_check_address(addr, &loopback));
    if (!loopback && !d.allow_non_loopback)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_server_create: %s is not loopback; TLS ends at the proxy, so "
                       "set allow_non_loopback to bind it",
                       addr);

    const u32 tag = de__backend_tag();
    de_backend_server *srv = DE_NEW(a, de_backend_server, tag);
    if (!srv)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_server_create: no memory");
    memset(srv, 0, sizeof *srv);
    srv->alloc = a;
    srv->tag = tag;
    srv->listener = DE__BSOCK_INVALID;
    memcpy(srv->bind_address, addr, strlen(addr) + 1);
    srv->port_req = d.port;
    srv->log = d.log;
    srv->log_user = d.log_user;
    srv->auth = d.auth;
    srv->auth_user = d.auth_user;
    srv->log_cat = de_log_register_category("backend", DE_LOG_INFO);
    srv->id_counter = mix64((u64)(uintptr_t)srv ^ de_time_now_ns());
    srv->started_ns = de_time_now_ns();

    de_backend_limits L = d.limits;
    L.max_header_bytes = limit_or(L.max_header_bytes, 16384);
    L.max_headers = limit_or(L.max_headers, 64);
    if (L.max_headers > DE__HTTP_MAX_HEADERS_HARD)
        L.max_headers = DE__HTTP_MAX_HEADERS_HARD;
    L.max_body_bytes = limit_or(L.max_body_bytes, 65536);
    L.max_json_depth = limit_or(L.max_json_depth, DE_BACKEND_JSON_DEPTH_DEFAULT);
    if (L.max_json_depth > DE_BACKEND_JSON_DEPTH_MAX)
        L.max_json_depth = DE_BACKEND_JSON_DEPTH_MAX;
    L.header_timeout_ms = limit_or(L.header_timeout_ms, 10000);
    L.body_timeout_ms = limit_or(L.body_timeout_ms, 30000);
    L.idle_timeout_ms = limit_or(L.idle_timeout_ms, 60000);
    L.max_connections = limit_or(L.max_connections, 256);
    L.max_json_string_bytes = limit_or(L.max_json_string_bytes, DE_BACKEND_JSON_STRING_DEFAULT);
    L.max_json_array_len = limit_or(L.max_json_array_len, DE_BACKEND_JSON_ARRAY_DEFAULT);
    L.max_json_members = limit_or(L.max_json_members, DE_BACKEND_JSON_MEMBERS_DEFAULT);
    L.max_json_values = limit_or(L.max_json_values, DE_BACKEND_JSON_VALUES_DEFAULT);
    if (L.max_header_bytes < 64)
        L.max_header_bytes = 64;
    srv->limits = L;

    de_result r = de__bs_startup();
    if (r != DE_OK) {
        DE_FREE(a, srv, sizeof *srv);
        return r;
    }
    srv->sockets_started = true;

    const de_backend_db_desc dd = {a, d.db_path, 0};
    r = de_backend_db_open(&dd, &srv->db);
    if (r == DE_OK)
        r = de_backend_db_migrate(srv->db, "core", de__backend_core_migrations,
                                  de__backend_core_migration_count);
    if (r == DE_OK)
        r = de_backend_auditlog_migrate(srv->db); /* DBE-R37: every module may append */
    if (r == DE_OK && d.enable_health) {
        const de_backend_route_desc h = {.method = DE_BACKEND_GET,
                                         .scope = DE_BACKEND_SCOPE_PUBLIC,
                                         .pattern = "_health",
                                         .handler = health_handler,
                                         .name = "health"};
        r = add_route_internal(srv, &h);
    }
    if (r == DE_OK && d.enable_api_spec) {
        const de_backend_route_desc h = {.method = DE_BACKEND_GET,
                                         .scope = DE_BACKEND_SCOPE_PUBLIC,
                                         .pattern = "_api",
                                         .handler = api_spec_handler,
                                         .name = "api_spec"};
        r = add_route_internal(srv, &h);
    }
    if (r != DE_OK) {
        de_backend_server_destroy(srv);
        return r;
    }
    *out = srv;
    return DE_OK;
}

static void conn_free(de_backend_server *srv, conn *c);

void de_backend_server_destroy(de_backend_server *srv) {
    if (!srv)
        return;
    const de_allocator *a = srv->alloc;
    for (u32 i = 0; i < srv->conn_count; ++i)
        conn_free(srv, srv->conns[i]);
    if (srv->conns)
        DE_FREE(a, srv->conns, sizeof(conn *) * srv->limits.max_connections);
    if (srv->pollset)
        DE_FREE(a, srv->pollset, sizeof(de__bpoll) * (srv->limits.max_connections + 1));
    de__bs_close(srv->listener);
    for (u32 i = 0; i < srv->route_count; ++i) {
        DE_FREE(a, srv->routes[i]->text, srv->routes[i]->text_size);
        DE_FREE(a, srv->routes[i], sizeof(route));
    }
    if (srv->routes)
        DE_FREE(a, srv->routes, sizeof(route *) * srv->route_cap);
    for (u32 i = 0; i < srv->tenant_count; ++i)
        DE_FREE(a, srv->tenants[i], sizeof(tenant));
    if (srv->tenants)
        DE_FREE(a, srv->tenants, sizeof(tenant *) * srv->tenant_cap);
    de_backend_db_close(srv->db);
    if (srv->sockets_started)
        de__bs_cleanup();
    DE_FREE(a, srv, sizeof *srv);
}

de_backend_db *de_backend_server_db(de_backend_server *srv) {
    return srv ? srv->db : NULL;
}

/* ---------- Routes and tenants ---------- */

static bool pattern_char_ok(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '.' || c == '~';
}

static de_result add_route_internal(de_backend_server *srv, const de_backend_route_desc *d) {
    if ((unsigned)d->method >= DE_BACKEND_METHOD_COUNT_ ||
        (unsigned)d->scope > DE_BACKEND_SCOPE_PUBLIC || !d->handler || !d->pattern)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: bad method, scope, handler or pattern");
    if (d->tenant && d->scope != DE_BACKEND_SCOPE_TENANT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: 'tenant' is for the tenant scope only");
    if (d->skip_auth && d->scope == DE_BACKEND_SCOPE_ADMIN)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: admin routes always need auth");
    if ((unsigned)d->route_class >= DE_BACKEND_CLASS_COUNT_)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: bad route_class");
    if (d->service && (d->scope != DE_BACKEND_SCOPE_TENANT || d->skip_auth || !d->service[0] ||
                       strlen(d->service) > 32))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "add_route: 'service' is for authenticated tenant routes, 1 to 32 chars");
    if (d->tenant && !valid_tenant_id(d->tenant))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: bad tenant id '%s'", d->tenant);
    if (d->sunset && !valid_http_date(d->sunset))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "add_route: sunset must be an HTTP date like 'Sun, 06 Jun 2027 00:00:00 GMT'");
    const size_t plen = strlen(d->pattern);
    const char *name = d->name ? d->name : d->pattern;
    const size_t nlen = strlen(name);
    const size_t tlen = d->tenant ? strlen(d->tenant) : 0;
    /* An empty pattern is the account scope's root, /v1/account (DBE-R44). */
    if ((plen == 0 && d->scope != DE_BACKEND_SCOPE_ACCOUNT) || plen > 512 || nlen > 128)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: pattern or name length");

    route rt;
    memset(&rt, 0, sizeof rt);
    rt.method = d->method;
    rt.scope = d->scope;
    rt.max_body_bytes = d->max_body_bytes;
    rt.handler = d->handler;
    rt.user = d->user;
    rt.skip_auth = d->skip_auth;
    rt.allow_banned = d->allow_banned;
    if (d->service)
        memcpy(rt.service, d->service, strlen(d->service) + 1);
    rt.route_class = d->route_class;
    if (d->sunset)
        memcpy(rt.sunset, d->sunset, strlen(d->sunset) + 1);
    rt.text_size = plen + 1 + nlen + 1 + tlen + 1;
    rt.text = (char *)DE_ALLOC(srv->alloc, rt.text_size, 1, srv->tag);
    if (!rt.text)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "add_route: no memory");
    memcpy(rt.text, d->pattern, plen + 1);
    memcpy(rt.text + plen + 1, name, nlen + 1);
    rt.name = rt.text + plen + 1;
    if (d->tenant) {
        memcpy(rt.text + plen + 1 + nlen + 1, d->tenant, tlen + 1);
        rt.tenant = rt.text + plen + 1 + nlen + 1;
    } else {
        rt.text[plen + 1 + nlen + 1] = 0;
    }

    /* Split the pattern. */
    de_result r = DE_OK;
    size_t i = 0;
    while (r == DE_OK && plen > 0 && i <= plen) {
        size_t j = i;
        while (j < plen && rt.text[j] != '/')
            j++;
        const de_str seg = {rt.text + i, j - i};
        if (seg.len == 0 || rt.seg_count >= MAX_SEGMENTS) {
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: '%s' has an empty segment or more "
                                                 "than %u",
                        d->pattern, MAX_SEGMENTS);
            break;
        }
        route_seg *rs = &rt.segs[rt.seg_count++];
        if (seg.ptr[0] == '{') {
            if (seg.len < 3 || seg.ptr[seg.len - 1] != '}') {
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: bad parameter in '%s'",
                            d->pattern);
                break;
            }
            rs->param = true;
            rs->text = (de_str){seg.ptr + 1, seg.len - 2};
        } else {
            rs->text = seg;
            rt.literal_count++;
        }
        for (size_t k = 0; k < rs->text.len; ++k) {
            if (!pattern_char_ok(rs->text.ptr[k])) {
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "add_route: bad character in '%s'",
                            d->pattern);
                break;
            }
        }
        i = j + 1;
    }
    if (r == DE_OK && rt.seg_count > 0) {
        const de_str first = rt.segs[0].text;
        const bool underscore = !rt.segs[0].param && first.ptr[0] == '_';
        if (d->scope == DE_BACKEND_SCOPE_PUBLIC &&
            (!underscore || de_str_eq(first, DE_STR("_admin"))))
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                        "add_route: a public pattern starts with '_' (not '_admin'): '%s'",
                        d->pattern);
        else if (d->scope != DE_BACKEND_SCOPE_PUBLIC && underscore)
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                        "add_route: only public patterns start with '_': '%s'", d->pattern);
    }
    /* Same method, scope, tenant and shape (literals equal, parameters in the same places). */
    for (u32 k = 0; r == DE_OK && k < srv->route_count; ++k) {
        const route *o = srv->routes[k];
        if (o->method != rt.method || o->scope != rt.scope || o->seg_count != rt.seg_count)
            continue;
        if ((o->tenant == NULL) != (rt.tenant == NULL) ||
            (o->tenant && strcmp(o->tenant, rt.tenant) != 0))
            continue;
        bool same = true;
        for (u32 s = 0; s < rt.seg_count && same; ++s) {
            if (o->segs[s].param != rt.segs[s].param)
                same = false;
            else if (!rt.segs[s].param && !de_str_eq(o->segs[s].text, rt.segs[s].text))
                same = false;
        }
        if (same)
            r = DE_FAIL(DE_ERR_ALREADY_EXISTS, "add_route: '%s %s' is already registered",
                        k_method_names[rt.method], d->pattern);
    }
    if (r == DE_OK && !grow(srv->alloc, (void **)&srv->routes, &srv->route_cap,
                            srv->route_count + 1, sizeof(route *), srv->tag))
        r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "add_route: no memory");
    route *slot = NULL;
    if (r == DE_OK) {
        slot = (route *)DE_ALLOC(srv->alloc, sizeof(route), DE_ALIGNOF(route), srv->tag);
        if (!slot)
            r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "add_route: no memory");
    }
    if (r != DE_OK) {
        DE_FREE(srv->alloc, rt.text, rt.text_size);
        return r;
    }
    *slot = rt; /* the segments point into rt.text (heap), so the copy keeps them valid */
    srv->routes[srv->route_count++] = slot;
    return DE_OK;
}

de_result de_backend_server_add_route(de_backend_server *srv, const de_backend_route_desc *desc) {
    if (!srv || !desc)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_add_route: NULL argument");
    return add_route_internal(srv, desc);
}

static tenant *find_tenant(const de_backend_server *srv, de_str id) {
    for (u32 i = 0; i < srv->tenant_count; ++i) {
        tenant *t = srv->tenants[i];
        if (!t->removed && de_str_eq((de_str){t->id, t->id_len}, id))
            return t;
    }
    return NULL;
}

static de_result tenant_row(de_backend_server *srv, const char *id) {
    de_backend_stmt *st;
    DE_TRY(de_backend_db_prepare(srv->db,
                                 "INSERT OR IGNORE INTO de_tenant(id, created_at) VALUES(?1, ?2)",
                                 &st));
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(id));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, (i64)time(NULL));
    if (r == DE_OK)
        r = de_backend_stmt_step(st, NULL);
    de_backend_stmt_finalize(st);
    return r;
}

de_result de_backend_server_add_tenant(de_backend_server *srv, const de_backend_tenant_desc *desc) {
    if (!srv || !desc || !desc->id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_add_tenant: NULL argument");
    if (!valid_tenant_id(desc->id))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_server_add_tenant: '%s' is not ^[a-z][a-z0-9_-]{1,31}$ (or is "
                       "reserved)",
                       desc->id);
    if (find_tenant(srv, de_str_from_cstr(desc->id)))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_backend_server_add_tenant: '%s' exists",
                       desc->id);
    if (!grow(srv->alloc, (void **)&srv->tenants, &srv->tenant_cap, srv->tenant_count + 1,
              sizeof(tenant *), srv->tag))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_server_add_tenant: no memory");
    DE_TRY(tenant_row(srv, desc->id));
    tenant *t = (tenant *)DE_ALLOC(srv->alloc, sizeof(tenant), DE_ALIGNOF(tenant), srv->tag);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_server_add_tenant: no memory");
    memset(t, 0, sizeof *t);
    t->id_len = strlen(desc->id);
    memcpy(t->id, desc->id, t->id_len + 1);
    t->max_body_bytes = desc->max_body_bytes;
    t->user = desc->user;
    t->json = desc->json;
    t->order = srv->tenant_count + 1;
    srv->tenants[srv->tenant_count++] = t;
    return DE_OK;
}

de_result de_backend_server_update_tenant(de_backend_server *srv,
                                          const de_backend_tenant_desc *desc) {
    if (!srv || !desc || !desc->id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_update_tenant: NULL argument");
    tenant *t = find_tenant(srv, de_str_from_cstr(desc->id));
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_server_update_tenant: no tenant '%s'",
                       desc->id);
    t->max_body_bytes = desc->max_body_bytes;
    t->user = desc->user;
    t->json = desc->json;
    return DE_OK;
}

de_result de_backend_server_set_tenant_state(de_backend_server *srv, const char *id,
                                             de_backend_tenant_state state) {
    if (!srv || !id || (unsigned)state > DE_BACKEND_TENANT_SUSPENDED)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_set_tenant_state: bad argument");
    tenant *t = find_tenant(srv, de_str_from_cstr(id));
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_server_set_tenant_state: no tenant '%s'", id);
    t->suspended = state == DE_BACKEND_TENANT_SUSPENDED;
    return DE_OK;
}

de_result de_backend_server_remove_tenant(de_backend_server *srv, const char *id) {
    if (!srv || !id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_remove_tenant: NULL argument");
    tenant *t = find_tenant(srv, de_str_from_cstr(id));
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_backend_server_remove_tenant: no tenant '%s'", id);
    de_backend_stmt *st;
    DE_TRY(de_backend_db_prepare(srv->db, "DELETE FROM de_tenant WHERE id = ?1", &st));
    de_result r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(id));
    if (r == DE_OK)
        r = de_backend_stmt_step(st, NULL);
    de_backend_stmt_finalize(st);
    if (r != DE_OK)
        return r;
    t->removed = true; /* the memory stays until destroy (requests in flight) */
    return DE_OK;
}

u32 de_backend_server_tenant_count(const de_backend_server *srv) {
    u32 n = 0;
    for (u32 i = 0; srv && i < srv->tenant_count; ++i)
        n += srv->tenants[i]->removed ? 0u : 1u;
    return n;
}

de_result de_backend_server_tenant_info(const de_backend_server *srv, u32 index,
                                        de_backend_tenant_info *out) {
    if (!srv || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_tenant_info: NULL argument");
    for (u32 i = 0; i < srv->tenant_count; ++i) {
        const tenant *t = srv->tenants[i];
        if (t->removed)
            continue;
        if (index-- == 0) {
            out->id = t->id;
            out->state = t->suspended ? DE_BACKEND_TENANT_SUSPENDED : DE_BACKEND_TENANT_ACTIVE;
            out->max_body_bytes = t->max_body_bytes;
            out->user = t->user;
            out->order = t->order;
            out->json = t->json;
            return DE_OK;
        }
    }
    return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_tenant_info: bad index");
}

/* ---------- Listening ---------- */

de_result de_backend_server_listen(de_backend_server *srv) {
    if (!srv)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_listen: NULL server");
    if (srv->listener != DE__BSOCK_INVALID)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_listen: already listening");
    const u32 mc = srv->limits.max_connections;
    if (!srv->conns) {
        srv->conns = (conn **)DE_ALLOC(srv->alloc, sizeof(conn *) * mc, 16, srv->tag);
        srv->pollset =
            (de__bpoll *)DE_ALLOC(srv->alloc, sizeof(de__bpoll) * (mc + 1), 16, srv->tag);
        if (!srv->conns || !srv->pollset)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_server_listen: no memory");
    }
    return de__bs_listen(srv->bind_address, srv->port_req, &srv->listener, &srv->port);
}

u16 de_backend_server_port(const de_backend_server *srv) {
    return (srv && srv->listener != DE__BSOCK_INVALID) ? srv->port : 0;
}

u32 de_backend_server_connection_count(const de_backend_server *srv) {
    return srv ? srv->conn_count : 0;
}

/* ---------- Connections ---------- */

static conn *conn_new(de_backend_server *srv, de__bsock s, u64 now) {
    conn *c = DE_NEW(srv->alloc, conn, srv->tag);
    if (!c)
        return NULL;
    memset(c, 0, sizeof *c);
    c->headers = (de__http_header *)DE_ALLOC(
        srv->alloc, sizeof(de__http_header) * srv->limits.max_headers, 16, srv->tag);
    if (!c->headers) {
        DE_FREE(srv->alloc, c, sizeof *c);
        return NULL;
    }
    c->sock = s;
    c->state = CS_READ_HEAD;
    c->accepted_ns = now;
    c->last_io_ns = now;
    de_strbuf_init(&c->in, srv->alloc);
    de_strbuf_init(&c->out, srv->alloc);
    c->req.srv = srv;
    c->req.c = c;
    de__barena_init(&c->req.arena, srv->alloc, 0, srv->tag);
    de__jw_init(&c->resp.jw, srv->alloc);
    de_strbuf_init(&c->resp.headers, srv->alloc);
    return c;
}

static void conn_free(de_backend_server *srv, conn *c) {
    if (c->wait_ops) /* a parked request whose connection goes away (DENG-1005) */
        c->wait_ops->release(c->wait);
    c->wait_ops = NULL;
    de__bs_close(c->sock);
    de_strbuf_free(&c->in);
    de_strbuf_free(&c->out);
    de__barena_reset(&c->req.arena);
    de__jw_free(&c->resp.jw);
    de_strbuf_free(&c->resp.headers);
    DE_FREE(srv->alloc, c->headers, sizeof(de__http_header) * srv->limits.max_headers);
    DE_FREE(srv->alloc, c, sizeof *c);
}

static void request_reset(conn *c) {
    de__barena_reset(&c->req.arena);
    de__jw_clear(&c->resp.jw);
    de_strbuf_clear(&c->resp.headers);
    c->resp.status = 0;
    c->resp.written = false;
    c->resp.using_writer = false;
    c->resp.no_body = false;
    c->resp.error_code[0] = 0;
    c->req.rt = NULL;
    c->req.tn = NULL;
    c->req.auth = NULL;
    c->req.seg_count = 0;
    c->req.body = (de_str){NULL, 0};
    memset(&c->req.head, 0, sizeof c->req.head);
    c->req.head.headers = c->headers;
    c->head_len = 0;
    c->body_len = 0;
    c->continue_sent = false;
    c->park_held = false;
    c->probe_sent = false;
    c->first_byte_ns = 0;
}

static void new_request_id(de_backend_server *srv, char out[ID_LEN]) {
    srv->id_counter++;
    const u64 v = mix64(srv->id_counter ^ (de_time_now_ns() << 1));
    (void)snprintf(out, ID_LEN, "req_%016llx", (unsigned long long)v);
}

/* ---------- Response building ---------- */

static void respond_reset(de_backend_response *resp) {
    de__jw_clear(&resp->jw);
    resp->using_writer = false;
    resp->no_body = false;
    resp->error_code[0] = 0;
    resp->content_type[0] = 0;
}

void de__backend_respond_text(de_backend_response *resp, u16 status, const char *content_type,
                              de_str body) {
    if (!resp || !content_type)
        return;
    de_backend_respond_json(resp, status, body);
    const size_t n = strlen(content_type);
    if (n < sizeof resp->content_type)
        memcpy(resp->content_type, content_type, n + 1);
    else
        resp->jw.w.failed = true; /* finish_response answers 500 */
}

void de_backend_respond_json(de_backend_response *resp, u16 status, de_str json) {
    if (!resp)
        return;
    respond_reset(resp);
    resp->status = status;
    resp->written = true;
    if (de_strbuf_append(&resp->jw.w.buf, json) != DE_OK)
        resp->jw.w.failed = true;
    resp->jw.w.done = true;
}

de_backend_jw *de_backend_respond_writer(de_backend_response *resp, u16 status) {
    if (!resp)
        return NULL;
    respond_reset(resp);
    resp->status = status;
    resp->written = true;
    resp->using_writer = true;
    return &resp->jw;
}

void de_backend_respond_empty(de_backend_response *resp, u16 status) {
    if (!resp)
        return;
    respond_reset(resp);
    resp->status = status;
    resp->written = true;
    resp->no_body = true;
    resp->jw.w.done = true;
}

static const char *request_id_of_resp(const de_backend_response *resp) {
    const conn *c = (const conn *)((const char *)resp - offsetof(conn, resp));
    return c->req.id;
}

void de_backend_respond_error(de_backend_response *resp, u16 status, const char *code,
                              const char *message, de_str details_json) {
    if (!resp)
        return;
    de_backend_jw *jw = de_backend_respond_writer(resp, status);
    jw->standalone = false;
    const char *cd = code ? code : "error";
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("error"));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("code"));
    de_backend_jw_cstr(jw, cd);
    de_backend_jw_key(jw, DE_STR("message"));
    de_backend_jw_cstr(jw, message ? message : "");
    de_backend_jw_key(jw, DE_STR("request_id"));
    de_backend_jw_cstr(jw, request_id_of_resp(resp));
    de_backend_jw_key(jw, DE_STR("details"));
    if (details_json.ptr && details_json.len) {
        if (!jw->w.failed && de_strbuf_append(&jw->w.buf, details_json) != DE_OK)
            jw->w.failed = true;
        jw->w.want_value = false;
        jw->w.need_comma = true;
    } else {
        de_backend_jw_object_begin(jw);
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_object_end(jw);
    de_backend_jw_object_end(jw);
    size_t n = strlen(cd);
    if (n >= ERR_CODE_MAX)
        n = ERR_CODE_MAX - 1;
    memcpy(resp->error_code, cd, n);
    resp->error_code[n] = 0;
}

static bool is_token(const char *s) {
    if (!*s)
        return false;
    for (; *s; ++s) {
        const unsigned char c = (unsigned char)*s;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              strchr("!#$%&'*+-.^_`|~", c)))
            return false;
    }
    return true;
}

de_result de_backend_response_header(de_backend_response *resp, const char *name,
                                     const char *value) {
    if (!resp || !name || !value)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_response_header: NULL argument");
    if (!is_token(name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_response_header: bad name");
    static const char *const reserved[] = {"content-length", "content-type", "connection",
                                           "transfer-encoding", "x-request-id"};
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; ++i) {
        if (ieq_cstr(name, reserved[i]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_backend_response_header: '%s' is set by the server", name);
    }
    for (const char *p = value; *p; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || (c < 0x20 && c != '\t') || c == 0x7F)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_backend_response_header: control character in the value");
    }
    if (de_strbuf_appendf(&resp->headers, "%s: %s\r\n", name, value) != DE_OK)
        return DE_ERR_OUT_OF_MEMORY;
    return DE_OK;
}

/* ---------- Requests ---------- */

de_backend_server *de_backend_request_server(de_backend_request *req) {
    return req ? req->srv : NULL;
}

de_backend_method de_backend_request_method(const de_backend_request *req) {
    return req ? (de_backend_method)req->head.method : DE_BACKEND_GET;
}

de_str de_backend_request_path(const de_backend_request *req) {
    return req ? req->head.path : (de_str){NULL, 0};
}

de_str de_backend_request_tenant(const de_backend_request *req) {
    if (!req || !req->tn)
        return (de_str){NULL, 0};
    return (de_str){req->tn->id, req->tn->id_len};
}

void *de_backend_request_tenant_user(const de_backend_request *req) {
    return (req && req->tn) ? req->tn->user : NULL;
}

void de__backend_request_set_auth(de_backend_request *req, void *principal) {
    if (req)
        req->auth = principal;
}

void *de__backend_request_auth(const de_backend_request *req) {
    return req ? req->auth : NULL;
}

const de_allocator *de__backend_server_alloc(const de_backend_server *srv) {
    return srv->alloc;
}

de__barena *de__backend_request_arena(de_backend_request *req) {
    return req ? &req->arena : NULL;
}

de_result de_backend_server_set_auth(de_backend_server *srv, de_backend_auth_fn fn, void *user) {
    if (!srv)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_set_auth: NULL server");
    if (fn && srv->auth)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_backend_server_set_auth: a hook is already set");
    srv->auth = fn;
    srv->auth_user = fn ? user : NULL;
    return DE_OK;
}

de_result de__backend_server_set_limiter(de_backend_server *srv, de__backend_limit_fn fn,
                                         void *user) {
    if (!srv)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "set_limiter: NULL server");
    if (fn && srv->limiter)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "set_limiter: rate limits are already set");
    srv->limiter = fn;
    srv->limiter_user = fn ? user : NULL;
    return DE_OK;
}

const u8 *de__backend_request_peer(const de_backend_request *req) {
    return req->c->peer;
}

/* The request whose handler (or admin gate) is running on this thread (DENG-957). */
static DE_THREAD_LOCAL de_backend_request *g_current_request;

de_backend_request *de__backend_current_request(void) {
    return g_current_request;
}

u16 de__backend_response_status(const de_backend_response *resp) {
    return resp && resp->written ? resp->status : 500;
}

de_backend_scope de__backend_request_scope(const de_backend_request *req) {
    return req && req->rt ? req->rt->scope : DE_BACKEND_SCOPE_PUBLIC;
}

const char *de__backend_request_route_name(const de_backend_request *req) {
    return req && req->rt ? req->rt->name : "";
}

de_result de__backend_server_set_admin_gate(de_backend_server *srv, de__backend_admin_gate_fn before,
                                            de__backend_admin_after_fn after, void *user) {
    if (!srv)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "set_admin_gate: NULL server");
    if ((before || after) && (srv->admin_before || srv->admin_after))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "set_admin_gate: an admin gate is already set");
    srv->admin_before = before;
    srv->admin_after = after;
    srv->admin_user = (before || after) ? user : NULL;
    return DE_OK;
}

de_backend_route_class de__backend_request_class(const de_backend_request *req) {
    return req->rt ? req->rt->route_class : DE_BACKEND_CLASS_API;
}

bool de__backend_request_allow_banned(const de_backend_request *req) {
    return req->rt && req->rt->allow_banned;
}

const char *de__backend_request_service(const de_backend_request *req) {
    return req->rt && req->rt->service[0] ? req->rt->service : NULL;
}

bool de__backend_request_needs_auth(const de_backend_request *req) {
    return req->rt && req->rt->scope != DE_BACKEND_SCOPE_PUBLIC && !req->rt->skip_auth;
}

de_str de__backend_request_last_header(const de_backend_request *req, const char *name) {
    const size_t nl = strlen(name);
    for (u32 i = req->head.header_count; i-- > 0;) {
        const de_str n = req->head.headers[i].name;
        if (n.len != nl)
            continue;
        bool eq = true;
        for (size_t k = 0; k < nl && eq; ++k)
            eq = lower(n.ptr[k]) == lower(name[k]);
        if (eq)
            return req->head.headers[i].value;
    }
    return (de_str){NULL, 0};
}

void *de_backend_request_alloc(de_backend_request *req, size_t size) {
    return req ? de__barena_push(&req->arena, size, 16) : NULL;
}

static de_str decode_into_arena(de_backend_request *req, de_str in, bool plus) {
    char *buf = (char *)de__barena_push(&req->arena, in.len + 1, 1);
    if (!buf)
        return (de_str){NULL, 0};
    size_t n = 0;
    if (!de__http_pct_decode(in, buf, &n, plus))
        return (de_str){NULL, 0};
    buf[n] = 0;
    return (de_str){buf, n};
}

de_str de_backend_request_param(const de_backend_request *req, const char *name) {
    if (!req || !req->rt || !name)
        return (de_str){NULL, 0};
    const de_str n = de_str_from_cstr(name);
    for (u32 i = 0; i < req->rt->seg_count && i < req->seg_count; ++i) {
        if (req->rt->segs[i].param && de_str_eq(req->rt->segs[i].text, n))
            return decode_into_arena((de_backend_request *)req, req->segs[i], false);
    }
    return (de_str){NULL, 0};
}

de_str de_backend_request_query(const de_backend_request *req, const char *name) {
    if (!req || !name)
        return (de_str){NULL, 0};
    de_backend_request *r = (de_backend_request *)req;
    const de_str q = req->head.query;
    const de_str want = de_str_from_cstr(name);
    size_t i = 0;
    while (i < q.len) {
        size_t j = i;
        while (j < q.len && q.ptr[j] != '&')
            j++;
        const de_str pair = {q.ptr + i, j - i};
        const char *eq = pair.len ? memchr(pair.ptr, '=', pair.len) : NULL;
        const de_str k = {pair.ptr, eq ? (size_t)(eq - pair.ptr) : pair.len};
        const de_str v = eq ? (de_str){eq + 1, pair.len - k.len - 1} : (de_str){pair.ptr, 0};
        const de_str kd = decode_into_arena(r, k, true);
        if (kd.ptr && de_str_eq(kd, want)) {
            const de_str vd = decode_into_arena(r, v, true);
            return vd.ptr ? vd : (de_str){"", 0};
        }
        i = j + 1;
    }
    return (de_str){NULL, 0};
}

bool de_backend_request_query_at(const de_backend_request *req, u32 index, de_str *name,
                                 de_str *value) {
    if (!req || !name || !value)
        return false;
    de_backend_request *r = (de_backend_request *)req;
    const de_str q = req->head.query;
    size_t i = 0;
    u32 at = 0;
    while (i < q.len) {
        size_t j = i;
        while (j < q.len && q.ptr[j] != '&')
            j++;
        const de_str pair = {q.ptr + i, j - i};
        if (pair.len && at++ == index) {
            const char *eq = memchr(pair.ptr, '=', pair.len);
            const de_str k = {pair.ptr, eq ? (size_t)(eq - pair.ptr) : pair.len};
            const de_str v = eq ? (de_str){eq + 1, pair.len - k.len - 1} : (de_str){pair.ptr, 0};
            *name = decode_into_arena(r, k, true);
            *value = decode_into_arena(r, v, true);
            if (!name->ptr)
                *name = (de_str){"", 0};
            if (!value->ptr)
                *value = (de_str){"", 0};
            return true;
        }
        i = j + 1;
    }
    return false;
}

de_str de_backend_request_header(const de_backend_request *req, const char *name) {
    if (!req || !name)
        return (de_str){NULL, 0};
    return de__http_find_header(&req->head, name);
}

de_str de_backend_request_body(const de_backend_request *req) {
    return req ? req->body : (de_str){NULL, 0};
}

const char *de_backend_request_id(const de_backend_request *req) {
    return req ? req->id : "";
}

static bool is_json_content_type(de_str v) {
    static const char want[] = "application/json";
    const size_t n = sizeof want - 1;
    if (v.len < n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (lower(v.ptr[i]) != want[i])
            return false;
    }
    return v.len == n || v.ptr[n] == ';' || v.ptr[n] == ' ' || v.ptr[n] == '\t';
}

/* The server's limit, lowered by a tenant's non-zero cap; a higher tenant cap is ignored. */
static u32 lower_cap(u32 server, u32 tenant) {
    return tenant && tenant < server ? tenant : server;
}

de_result de_backend_request_json(de_backend_request *req, de_backend_response *resp,
                                  const de_backend_json **out) {
    if (!req || !resp || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_request_json: NULL argument");
    *out = NULL;
    if (!is_json_content_type(de__http_find_header(&req->head, "content-type"))) {
        de_backend_respond_error(resp, 415, "unsupported_media_type",
                                 "the body must be application/json", (de_str){NULL, 0});
        return DE_ERR_PARSE;
    }
    de_backend_json_error err = {0, NULL};
    de_backend_json *root = NULL;
    const de_backend_limits *L = &req->srv->limits;
    /* DBE-R30: a tenant may lower the JSON limits, never raise them (DENG-1149). */
    const de_backend_json_caps *T = req->tn ? &req->tn->json : NULL;
    const de__json_limits caps = {
        lower_cap(L->max_json_string_bytes, T ? T->max_string_bytes : 0),
        lower_cap(L->max_json_array_len, T ? T->max_array_len : 0),
        lower_cap(L->max_json_members, T ? T->max_members : 0), true,
        lower_cap(L->max_json_values, T ? T->max_values : 0)};
    const u32 depth = lower_cap(L->max_json_depth, T ? T->max_depth : 0);
    const de_result r = de__json_parse_capped(&req->arena, req->body, depth, &caps, &root, &err);
    if (r != DE_OK) {
        if (r == DE_ERR_OUT_OF_MEMORY)
            de_error_clear();
        char details[160];
        (void)snprintf(details, sizeof details, "{\"offset\":%llu,\"reason\":\"%s\"}",
                       (unsigned long long)err.offset, err.reason ? err.reason : "out_of_memory");
        de_backend_respond_error(resp, 400, "invalid_json", "the body is not valid JSON",
                                 de_str_from_cstr(details));
        return DE_ERR_PARSE;
    }
    *out = root;
    return DE_OK;
}

/* ---------- Routing ---------- */

typedef enum route_outcome {
    RO_OK,
    RO_NOT_FOUND,
    RO_TENANT_NOT_FOUND,
    RO_METHOD_NOT_ALLOWED
} route_outcome;

/* Splits the path and finds the route. On RO_METHOD_NOT_ALLOWED `*allow_mask` holds the methods
 * that do match the path. */
static route_outcome route_request(de_backend_server *srv, de_backend_request *req,
                                   u32 *allow_mask) {
    *allow_mask = 0;
    const de_str path = req->head.path;
    if (path.len < 4 || memcmp(path.ptr, "/v1/", 4) != 0)
        return RO_NOT_FOUND;
    de_str all[MAX_SEGMENTS + 1];
    u32 n = 0;
    size_t i = 4;
    for (;;) {
        size_t j = i;
        while (j < path.len && path.ptr[j] != '/')
            j++;
        if (j == i || n > MAX_SEGMENTS)
            return RO_NOT_FOUND; /* empty segment, trailing slash, or too deep */
        all[n++] = (de_str){path.ptr + i, j - i};
        if (j >= path.len)
            break;
        i = j + 1;
    }
    u32 skip = 1;
    const de_str first = all[0];
    if (de_str_eq(first, DE_STR("account"))) {
        req->scope = DE_BACKEND_SCOPE_ACCOUNT;
    } else if (de_str_eq(first, DE_STR("_admin"))) {
        req->scope = DE_BACKEND_SCOPE_ADMIN;
    } else if (first.ptr[0] == '_') {
        req->scope = DE_BACKEND_SCOPE_PUBLIC;
        skip = 0;
    } else {
        req->scope = DE_BACKEND_SCOPE_TENANT;
        req->tn = find_tenant(srv, first);
        if (!req->tn)
            return RO_TENANT_NOT_FOUND;
    }
    if ((n - skip == 0 && req->scope != DE_BACKEND_SCOPE_ACCOUNT) || n - skip > MAX_SEGMENTS)
        return RO_NOT_FOUND;
    req->seg_count = n - skip;
    for (u32 k = 0; k < req->seg_count; ++k)
        req->segs[k] = all[k + skip];

    const route *best = NULL;
    u32 best_score = 0;
    for (u32 r = 0; r < srv->route_count; ++r) {
        const route *rt = srv->routes[r];
        if (rt->scope != req->scope || rt->seg_count != req->seg_count)
            continue;
        if (rt->tenant && (!req->tn || strcmp(rt->tenant, req->tn->id) != 0))
            continue;
        bool ok = true;
        for (u32 k = 0; k < rt->seg_count && ok; ++k) {
            if (!rt->segs[k].param && !de_str_eq(rt->segs[k].text, req->segs[k]))
                ok = false;
        }
        if (!ok)
            continue;
        if ((int)rt->method != req->head.method) {
            *allow_mask |= 1u << rt->method;
            continue;
        }
        const u32 score = 1 + rt->literal_count * 2 + (rt->tenant ? 1u : 0u);
        if (score > best_score) {
            best = rt;
            best_score = score;
        }
    }
    if (best) {
        req->rt = best;
        return RO_OK;
    }
    return *allow_mask ? RO_METHOD_NOT_ALLOWED : RO_NOT_FOUND;
}

/* ---------- Response serialisation and logs ---------- */

static void log_request(de_backend_server *srv, conn *c, u64 now, size_t bytes_out) {
    const de_backend_request *req = &c->req;
    de_backend_log_line line;
    memset(&line, 0, sizeof line);
    line.request_id = req->id;
    line.method = req->head.method_text;
    line.path = req->head.path;
    line.tenant = req->tn ? (de_str){req->tn->id, req->tn->id_len} : (de_str){"", 0};
    line.route = req->rt ? req->rt->name : "";
    line.error_code = c->resp.error_code;
    line.status = c->resp.status;
    line.duration_us = now > c->req_start_ns ? (now - c->req_start_ns) / 1000u : 0;
    line.bytes_in = (u64)(c->head_len + c->body_len);
    line.bytes_out = (u64)bytes_out;
    if (srv->log)
        srv->log(&line, srv->log_user);
    /* The method and path were checked to be printable ASCII by the head parser. */
    DE_INFO(srv->log_cat,
            "request id=%s method=%.*s path=%.*s tenant=%.*s route=%s status=%u error=%s "
            "duration_us=%llu in=%llu out=%llu",
            line.request_id, (int)line.method.len, line.method.ptr ? line.method.ptr : "",
            (int)line.path.len, line.path.ptr ? line.path.ptr : "", (int)line.tenant.len,
            line.tenant.ptr, line.route, (unsigned)line.status, line.error_code,
            (unsigned long long)line.duration_us, (unsigned long long)line.bytes_in,
            (unsigned long long)line.bytes_out);
}

/* Moves the response into c->out and logs the request. */
static void finish_response(de_backend_server *srv, conn *c, u64 now) {
    de_backend_response *resp = &c->resp;
    if (!resp->written || (resp->using_writer && (resp->jw.w.failed || !resp->jw.w.done)) ||
        (!resp->using_writer && resp->jw.w.failed) || resp->status < 200 || resp->status > 599) {
        de_strbuf_clear(&resp->headers);
        de_backend_respond_error(resp, 500, "internal_error", "the handler wrote no valid "
                                                              "response",
                                 (de_str){NULL, 0});
    }
    const u16 st = resp->status;
    const bool bodyless = resp->no_body || st == 204 || st == 304;
    const de_str body = bodyless ? (de_str){"", 0} : de_strbuf_view(&resp->jw.w.buf);
    const size_t before = c->out.len;
    de_result r = de_strbuf_appendf(&c->out, "HTTP/1.1 %u %s\r\n", (unsigned)st,
                                    de__http_reason(st));
    if (r == DE_OK && !bodyless)
        r = de_strbuf_appendf(&c->out,
                              "Content-Type: %s\r\n"
                              "Content-Length: %llu\r\n",
                              resp->content_type[0] ? resp->content_type
                                                    : "application/json; charset=utf-8",
                              (unsigned long long)body.len);
    else if (r == DE_OK && st != 204 && st != 304)
        r = de_strbuf_append_cstr(&c->out, "Content-Length: 0\r\n");
    if (r == DE_OK)
        r = de_strbuf_appendf(&c->out,
                              "X-Request-Id: %s\r\nCache-Control: no-store\r\n"
                              "X-Content-Type-Options: nosniff\r\n",
                              c->req.id);
    if (r == DE_OK && c->req.rt && c->req.rt->sunset[0]) /* deprecated route (DBE-R27.AC3) */
        r = de_strbuf_appendf(&c->out, "Sunset: %s\r\n",
                              c->req.rt->sunset);
    if (r == DE_OK && resp->headers.len)
        r = de_strbuf_append(&c->out, de_strbuf_view(&resp->headers));
    if (r == DE_OK && c->close_after)
        r = de_strbuf_append_cstr(&c->out, "Connection: close\r\n");
    if (r == DE_OK)
        r = de_strbuf_append_cstr(&c->out, "\r\n");
    if (r == DE_OK && body.len)
        r = de_strbuf_append(&c->out, body);
    if (r != DE_OK) {
        de_error_clear();
        c->state = CS_DEAD; /* no memory even for the response: drop the connection */
        return;
    }
    log_request(srv, c, now, c->out.len - before);
    c->state = CS_WRITE;
    c->last_io_ns = now;
}

/* An answer before (or instead of) reading the body: the connection closes afterwards when a
 * body is outstanding or the head was bad. */
static void early_error(de_backend_server *srv, conn *c, u64 now, u16 status, const char *code,
                        const char *message, bool must_close) {
    if (must_close)
        c->close_after = true;
    de_backend_respond_error(&c->resp, status, code, message, (de_str){NULL, 0});
    finish_response(srv, c, now);
}

/* ---------- Idempotency-Key (DENG-954, DBE-R22.AC3) ----------
 * A tenant or account POST from a signed-in account with an Idempotency-Key header runs once:
 * the answer (any status below 500) is kept for 24 hours and a retry with the same key and body
 * gets it again with Idempotent-Replayed: true. The same key with another body is 409
 * idempotency_key_mismatch, and on another route 409 idempotency_key_reused (DBE-R28.AC2).
 * Account-scope keys are kept under the tenant "" (no tenant id is empty). */


static bool idem_key_ok(de_str k) {
    if (k.len < 1 || k.len > IDEMPOTENCY_KEY_MAX)
        return false;
    for (size_t i = 0; i < k.len; ++i) {
        if ((unsigned char)k.ptr[i] < 0x21 || (unsigned char)k.ptr[i] > 0x7e)
            return false;
    }
    return true;
}

/* False when the request was answered here (a replay or a refusal). */
static bool idem_begin(de_backend_server *srv, de_backend_request *req, de_backend_response *resp,
                       idem *im) {
    im->active = false;
    if (!srv->db || req->rt->method != DE_BACKEND_POST ||
        (req->rt->scope != DE_BACKEND_SCOPE_TENANT && req->rt->scope != DE_BACKEND_SCOPE_ACCOUNT))
        return true;
    const de_str key = de_backend_request_header(req, "Idempotency-Key");
    if (!key.ptr)
        return true;
    if (!idem_key_ok(key)) {
        de_backend_respond_error(resp, 400, "invalid_idempotency_key",
                                 "Idempotency-Key must be 1..64 visible ASCII characters",
                                 (de_str){NULL, 0});
        return false;
    }
    de_backend_principal p;
    if (!de_backend_auth_principal(req, &p))
        return true; /* only a signed-in account's POSTs are kept */
    const de_str path = de_backend_request_path(req);
    if (path.len + 6 > sizeof im->method_path)
        return true;
    snprintf(im->method_path, sizeof im->method_path, "POST %.*s", (int)path.len, path.ptr);
    im->account_id = p.account_id;
    im->tenant = req->rt->scope == DE_BACKEND_SCOPE_TENANT ? de_backend_request_tenant(req)
                                                            : (de_str){"", 0};
    im->key = key;
    {
        static const char hex[] = "0123456789abcdef";
        u8 digest[32];
        de__sha256(req->body.ptr ? req->body.ptr : "", req->body.len, digest);
        for (u32 i = 0; i < 32; ++i) {
            im->body_hash[i * 2] = hex[digest[i] >> 4];
            im->body_hash[i * 2 + 1] = hex[digest[i] & 15];
        }
        im->body_hash[64] = 0;
    }
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(srv->db,
                              "SELECT method_path, status, body, body_hash FROM de_idempotency"
                              " WHERE tenant = ?1 AND account_id = ?2 AND key = ?3"
                              " AND created_at > ?4",
                              &st) != DE_OK) {
        de_error_clear();
        return true;
    }
    bool row = false;
    de_result r = de_backend_stmt_bind_text(st, 1, im->tenant);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, im->account_id);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 3, key);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 4, (i64)time(NULL) - IDEMPOTENCY_TTL_S);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    bool answered = false;
    if (r == DE_OK && row) {
        answered = true;
        if (!de_str_eq(de_backend_stmt_column_text(st, 0), de_str_from_cstr(im->method_path))) {
            de_backend_respond_error(resp, 409, "idempotency_key_reused",
                                     "this Idempotency-Key was used for another route",
                                     (de_str){NULL, 0});
        } else if (!de_str_eq(de_backend_stmt_column_text(st, 3),
                              de_str_from_cstr(im->body_hash))) {
            de_backend_respond_error(resp, 409, "idempotency_key_mismatch",
                                     "this Idempotency-Key was used with another request body",
                                     (de_str){NULL, 0});
        } else {
            const u16 status = (u16)de_backend_stmt_column_i64(st, 1);
            const de_str body = de_backend_stmt_column_text(st, 2);
            if (body.len)
                de_backend_respond_json(resp, status, body);
            else
                de_backend_respond_empty(resp, status);
            (void)de_backend_response_header(resp, "Idempotent-Replayed", "true");
        }
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK)
        de_error_clear();
    im->active = !answered && r == DE_OK;
    return !answered;
}

/* Keeps the handler's answer for later retries with the same key. */
static void idem_end(de_backend_server *srv, de_backend_response *resp, const idem *im) {
    if (!im->active || !resp->written || resp->status >= 500 || resp->jw.w.failed ||
        (resp->using_writer && !resp->jw.w.done))
        return;
    const de_str body = (resp->no_body || resp->status == 204) ? (de_str){"", 0}
                                                                 : de_strbuf_view(&resp->jw.w.buf);
    const i64 now = (i64)time(NULL);
    de_backend_stmt *st = NULL;
    if (de_backend_db_prepare(srv->db,
                              "INSERT OR REPLACE INTO de_idempotency(tenant, account_id, key,"
                              " method_path, status, body, created_at, body_hash)"
                              " VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
                              &st) != DE_OK) {
        de_error_clear();
        return;
    }
    bool row = false;
    de_result r = de_backend_stmt_bind_text(st, 1, im->tenant);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, im->account_id);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 3, im->key);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 4, de_str_from_cstr(im->method_path));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 5, resp->status);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 6, body);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 7, now);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 8, de_str_from_cstr(im->body_hash));
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    /* Old keys go as new ones arrive. */
    if (r == DE_OK && de_backend_db_prepare(srv->db,
                                            "DELETE FROM de_idempotency WHERE created_at <= ?1",
                                            &st) == DE_OK) {
        if (de_backend_stmt_bind_i64(st, 1, now - IDEMPOTENCY_TTL_S) == DE_OK)
            r = de_backend_stmt_step(st, &row);
        de_backend_stmt_finalize(st);
    }
    if (r != DE_OK)
        de_error_clear();
    de_error_clear();
}

/* After the handler (or instead of it): keep an idempotent answer, audit an admin request and
 * queue the response. */
static void complete_request(de_backend_server *srv, conn *c, u64 now) {
    de_backend_request *req = &c->req;
    de_backend_response *resp = &c->resp;
    g_current_request = req;
    idem_end(srv, resp, &c->im);
    /* Every admin request the gate let in is audited, refused or not (DBE-R36.AC2). */
    if (c->gated && srv->admin_after)
        srv->admin_after(req, resp, srv->admin_user);
    g_current_request = NULL;
    c->im.active = false;
    c->gated = false;
    finish_response(srv, c, now);
}

/* Runs the route's handler. A handler that defers parks the connection (DENG-1005); the wait it
 * resumed from, if any, is released after the run either way. */
static void run_handler(de_backend_server *srv, conn *c, u64 now) {
    de_backend_request *req = &c->req;
    de_backend_response *resp = &c->resp;
    const de__backend_wait_ops *old_ops = c->wait_ops;
    void *old_wait = c->wait;
    c->wait_ops = NULL;
    c->wait = NULL;
    c->wait_owner = NULL;
    req->resumed_wait = old_ops ? old_wait : NULL;
    req->defer_ops = NULL;
    req->defer_wait = NULL;
    req->defer_owner = NULL;
    g_current_request = req;
    resp->written = false;
    req->rt->handler(req, resp, req->rt->user);
    g_current_request = NULL;
    req->resumed_wait = NULL;
    if (old_ops)
        old_ops->release(old_wait);
    if (req->defer_ops) {
        c->wait_ops = req->defer_ops;
        c->wait = req->defer_wait;
        c->wait_owner = req->defer_owner;
        req->defer_ops = NULL;
        /* Drop whatever the handler wrote: the rerun writes the answer. */
        de_strbuf_clear(&resp->headers);
        respond_reset(resp);
        resp->status = 0;
        resp->written = false;
        c->state = CS_PENDING;
        c->last_io_ns = now;
        return;
    }
    complete_request(srv, c, now);
}

/* A parked request whose wait is over runs its handler again. */
static void resume_if_ready(de_backend_server *srv, conn *c, u64 now) {
    if (c->state == CS_PENDING && c->wait_ops && c->wait_ops->ready(c->wait, now))
        run_handler(srv, c, now);
}

void de__backend_request_defer(de_backend_request *req, const de__backend_wait_ops *ops,
                               void *wait, void *owner) {
    if (!req || !ops || !ops->ready || !ops->release)
        return;
    if (req->defer_ops) /* a second defer in one run: keep the first */
        ops->release(wait);
    else {
        req->defer_ops = ops;
        req->defer_wait = wait;
        req->defer_owner = owner;
    }
}

void *de__backend_request_wait(const de_backend_request *req) {
    return req ? req->resumed_wait : NULL;
}

void de__backend_server_cancel_waits(de_backend_server *srv, const void *owner, const char *code,
                                     const char *message) {
    if (!srv)
        return;
    const u64 now = de_time_now_ns();
    for (u32 i = 0; i < srv->conn_count; ++i) {
        conn *c = srv->conns[i];
        if (c->state != CS_PENDING || c->wait_owner != owner)
            continue;
        c->wait_ops->release(c->wait);
        c->wait_ops = NULL;
        c->wait = NULL;
        c->wait_owner = NULL;
        de_backend_respond_error(&c->resp, 503, code, message, (de_str){NULL, 0});
        complete_request(srv, c, now);
    }
}

/* The client of a parked request has gone (DENG-1154): release the wait now, so a hook call is
 * cancelled (its worker killed, its lane slot freed) and an auth fetch loses this waiter, then
 * close. Nothing is sent and the handler does not run again. The request is logged with status
 * 499 client_closed; a gated admin request is audited with that answer. No idempotent answer is
 * kept, so a retry with the same key runs again. */
static void cancel_parked(de_backend_server *srv, conn *c, u64 now) {
    c->wait_ops->release(c->wait);
    c->wait_ops = NULL;
    c->wait = NULL;
    c->wait_owner = NULL;
    de_backend_response *resp = &c->resp;
    de_strbuf_clear(&resp->headers);
    respond_reset(resp);
    de_backend_respond_error(resp, CLIENT_CLOSED_STATUS, "client_closed",
                             "the client closed the connection", (de_str){NULL, 0});
    g_current_request = &c->req;
    if (c->gated && srv->admin_after)
        srv->admin_after(&c->req, resp, srv->admin_user);
    g_current_request = NULL;
    c->im.active = false;
    c->gated = false;
    log_request(srv, c, now, 0);
    c->state = CS_DEAD;
}

/* Watches a parked connection's socket (DENG-1154). A client that is gone cancels its request;
 * one that is only quiet, half-closed or pipelining keeps it:
 * - A reset or socket error (POLLERR, or a peek that fails) means gone.
 * - Bytes (a pipelined request) are left unread: they belong to the next request, and reading
 *   them would move the parsed head. The socket leaves the read set until the request is answered,
 *   so poll does not spin; only a socket error is still seen.
 * - FIN (a peek of 0) is ambiguous: a client that closed and one that half-closed after sending
 *   (shutdown(SHUT_WR), still reading) look the same, and macOS reports POLLHUP for both. So an
 *   HTTP/1.1 client gets an interim "100 Continue" (RFC 9110 15.2: a client must accept unasked
 *   1xx responses): a closed socket answers it with a reset, seen on a later tick; a half-closed
 *   client reads it and later gets its answer. HTTP/1.0 clients may not get 1xx, so for them a FIN
 *   alone does not cancel: their request runs to its end and the write finds out. */
static void watch_parked(de_backend_server *srv, conn *c, const de__bpoll *p, u64 now) {
    if (c->sock == DE__BSOCK_INVALID)
        return;
    if (p->error) {
        cancel_parked(srv, c, now);
        return;
    }
    if (!c->peer_eof) {
        if (!p->readable || c->park_held)
            return;
        const i64 n = de__bs_peek(c->sock);
        if (n == -1)
            return;
        if (n < 0) {
            cancel_parked(srv, c, now);
            return;
        }
        if (n > 0) {
            c->park_held = true;
            return;
        }
        c->peer_eof = true;
    }
    if (c->req.head.minor < 1)
        return;
    if (!c->probe_sent) {
        if (de_strbuf_append_cstr(&c->out, "HTTP/1.1 100 Continue\r\n\r\n") != DE_OK) {
            de_error_clear();
            return;
        }
        c->probe_sent = true;
        return;
    }
    if (c->out_off < c->out.len)
        return; /* the probe is not out yet */
    if (de__bs_peek(c->sock) == -2)
        cancel_parked(srv, c, now);
}

static void dispatch(de_backend_server *srv, conn *c, u64 now) {
    de_backend_request *req = &c->req;
    de_backend_response *resp = &c->resp;
    req->body = (de_str){c->in.ptr + c->head_len, c->body_len};
    /* The arena may hold this many bytes: parsed JSON is a small multiple of its text. */
    const size_t body_limit = c->body_len < 65536 ? 65536 : c->body_len;
    req->arena.cap = body_limit * 64 + (size_t)1024 * 1024;
    bool run = true;
    /* The tenant may have been removed or suspended while the body arrived (DBE-R11). */
    if (req->tn && req->tn->removed) {
        run = false;
        de_backend_respond_error(resp, 404, "tenant_not_found", "no such tenant",
                                 (de_str){NULL, 0});
    } else if (req->tn && req->tn->suspended) {
        run = false;
        de_backend_respond_error(resp, 503, "tenant_suspended", "the tenant is suspended",
                                 (de_str){NULL, 0});
    }
    /* Admin scope: the network allow-list and the reason check run before the auth hook
     * (DBE-R36). */
    bool gated = false;
    if (run && req->rt->scope == DE_BACKEND_SCOPE_ADMIN && (srv->admin_before || srv->admin_after)) {
        g_current_request = req;
        run = !srv->admin_before || srv->admin_before(req, resp, srv->admin_user);
        g_current_request = NULL;
        gated = run;
    }
    if (run && req->rt->scope != DE_BACKEND_SCOPE_PUBLIC && !req->rt->skip_auth) {
        if (srv->auth) {
            run = srv->auth(req, resp, req->rt->scope, srv->auth_user);
            if (!run && !resp->written)
                de_backend_respond_error(resp, 401, "unauthenticated",
                                         "authentication is required", (de_str){NULL, 0});
            if (!run && srv->limiter) /* a refused credential costs an auth token (DBE-R35) */
                (void)srv->limiter(req, resp, DE__LIMIT_AUTH_FAILED, srv->limiter_user);
        } else if (req->rt->scope == DE_BACKEND_SCOPE_ADMIN) {
            run = false;
            de_backend_respond_error(resp, 403, "forbidden", "no admin authentication is set up",
                                     (de_str){NULL, 0});
        }
    }
    if (run && srv->limiter)
        run = srv->limiter(req, resp, DE__LIMIT_AFTER_AUTH, srv->limiter_user);
    c->im = (idem){0};
    if (run)
        run = idem_begin(srv, req, resp, &c->im);
    c->gated = gated;
    if (run) {
        run_handler(srv, c, now);
        return;
    }
    complete_request(srv, c, now);
}

/* Handles a complete head in c->in. */
static void on_head(de_backend_server *srv, conn *c, u64 now, i64 used) {
    de_backend_request *req = &c->req;
    c->head_len = (size_t)used;
    c->head_done_ns = now;
    c->req_start_ns = c->first_byte_ns ? c->first_byte_ns : now;
    if (!req->head.keep_alive)
        c->close_after = true;
    const i64 cl = req->head.content_length < 0 ? 0 : req->head.content_length;

    u32 allow = 0;
    const route_outcome ro = route_request(srv, req, &allow);
    if (ro == RO_TENANT_NOT_FOUND) {
        early_error(srv, c, now, 404, "tenant_not_found", "no such tenant", cl > 0);
        return;
    }
    if (req->tn && req->tn->suspended) { /* DBE-R11: a suspended tenant serves nothing */
        early_error(srv, c, now, 503, "tenant_suspended", "the tenant is suspended", cl > 0);
        return;
    }
    if (ro == RO_NOT_FOUND) {
        early_error(srv, c, now, 404, "not_found", "no such route", cl > 0);
        return;
    }
    if (ro == RO_METHOD_NOT_ALLOWED) {
        c->close_after = c->close_after || cl > 0;
        de_backend_respond_error(&c->resp, 405, "method_not_allowed",
                                 "the route does not take this method", (de_str){NULL, 0});
        char allow_text[64];
        size_t o = 0;
        allow_text[0] = 0;
        for (u32 m = 0; m < DE_BACKEND_METHOD_COUNT_; ++m) {
            if (allow & (1u << m))
                o += (size_t)snprintf(allow_text + o, sizeof allow_text - o, "%s%s",
                                      o ? ", " : "", k_method_names[m]);
        }
        (void)de_backend_response_header(&c->resp, "Allow", allow_text);
        finish_response(srv, c, now);
        return;
    }
    const u32 limit = req->rt->max_body_bytes
                          ? req->rt->max_body_bytes
                          : (req->tn && req->tn->max_body_bytes ? req->tn->max_body_bytes
                                                                : srv->limits.max_body_bytes);
    if (cl > (i64)limit) {
        char msg[96];
        (void)snprintf(msg, sizeof msg, "the body is larger than %u bytes", (unsigned)limit);
        early_error(srv, c, now, 413, "payload_too_large", msg, true); /* DBE-R1.AC1 */
        return;
    }
    /* Rate limits before the body is read, the auth hook or the handler (DBE-R35.AC1). */
    if (srv->limiter && !srv->limiter(req, &c->resp, DE__LIMIT_BEFORE_AUTH, srv->limiter_user)) {
        c->close_after = c->close_after || cl > 0;
        finish_response(srv, c, now);
        return;
    }
    c->body_len = (size_t)cl;
    /* Make room for the whole body now, so c->in never moves while the head points into it. */
    const char *old = c->in.ptr;
    const size_t need = c->head_len + c->body_len;
    if (need > c->in.len && de_strbuf_reserve(&c->in, need - c->in.len) != DE_OK) {
        de_error_clear();
        early_error(srv, c, now, 503, "unavailable", "out of memory", true);
        return;
    }
    if (c->in.ptr != old) {
        const de__http_limits hl = {srv->limits.max_header_bytes, srv->limits.max_headers};
        const char *code = NULL;
        (void)de__http_parse_head(c->in.ptr, c->in.len, &hl, c->headers, &req->head, &code);
        u32 unused = 0;
        const tenant *tn = req->tn;
        req->tn = NULL;
        (void)route_request(srv, req, &unused);
        req->tn = tn;
    }
    if (req->head.expect_continue && c->body_len > 0 && c->in.len < need) {
        (void)de_strbuf_append_cstr(&c->out, "HTTP/1.1 100 Continue\r\n\r\n");
        c->continue_sent = true;
    }
    c->state = CS_READ_BODY;
}

/* Runs the state machine over buffered input. */
static void process_input(de_backend_server *srv, conn *c, u64 now) {
    for (;;) {
        if (c->state == CS_READ_HEAD) {
            if (c->in.len == 0)
                return;
            if (c->first_byte_ns == 0)
                c->first_byte_ns = now;
            const de__http_limits hl = {srv->limits.max_header_bytes, srv->limits.max_headers};
            const char *code = NULL;
            const i64 used =
                de__http_parse_head(c->in.ptr, c->in.len, &hl, c->headers, &c->req.head, &code);
            if (used == 0)
                return;
            new_request_id(srv, c->req.id);
            if (used < 0) {
                c->req_start_ns = c->first_byte_ns;
                c->head_len = 0;
                c->close_after = true;
                const u16 st = (u16)(-used);
                const char *msg = st == 431   ? "the request head is too large"
                                  : st == 505 ? "only HTTP/1.1 is served"
                                  : st == 501 ? "not implemented"
                                  : st == 417 ? "only Expect: 100-continue is supported"
                                              : "malformed request";
                /* The head did not parse, so log nothing of it. */
                memset(&c->req.head, 0, sizeof c->req.head);
                c->req.head.headers = c->headers;
                early_error(srv, c, now, st, code ? code : "malformed_request", msg, true);
                return;
            }
            on_head(srv, c, now, used);
            if (c->state != CS_READ_BODY)
                return;
        }
        if (c->state == CS_READ_BODY) {
            if (c->in.len < c->head_len + c->body_len)
                return;
            dispatch(srv, c, now);
            return;
        }
        return;
    }
}

/* After a response is fully sent. */
static void after_write(de_backend_server *srv, conn *c, u64 now) {
    if (c->close_after) {
        if (c->sock != DE__BSOCK_INVALID) /* not for de__backend_server_feed */
            de__bs_shutdown_write(c->sock);
        c->state = CS_DRAIN;
        c->last_io_ns = now;
        de_strbuf_clear(&c->in);
        return;
    }
    const size_t used = c->head_len + c->body_len;
    const size_t rest = c->in.len - used;
    if (rest)
        memmove(c->in.ptr, c->in.ptr + used, rest);
    c->in.len = rest;
    if (c->in.ptr)
        c->in.ptr[rest] = 0;
    request_reset(c);
    c->state = CS_READ_HEAD;
    c->last_io_ns = now;
    process_input(srv, c, now); /* a pipelined request may already be here */
}

static void flush_output(de_backend_server *srv, conn *c, u64 now) {
    while (c->out_off < c->out.len) {
        const i64 n = de__bs_send(c->sock, c->out.ptr + c->out_off, c->out.len - c->out_off);
        if (n == -1)
            return;
        if (n < 0) {
            c->state = CS_DEAD;
            return;
        }
        c->out_off += (size_t)n;
        c->last_io_ns = now;
    }
    de_strbuf_clear(&c->out);
    c->out_off = 0;
    if (c->state == CS_WRITE)
        after_write(srv, c, now);
}

static void read_input(de_backend_server *srv, conn *c, u64 now) {
    for (;;) {
        size_t room;
        if (c->state == CS_DRAIN) {
            char sink[READ_CHUNK];
            const i64 n = de__bs_recv(c->sock, sink, sizeof sink);
            if (n == -1)
                return;
            if (n <= 0) {
                c->state = CS_DEAD;
                return;
            }
            continue;
        }
        if (c->state == CS_READ_HEAD) {
            const size_t cap = (size_t)srv->limits.max_header_bytes + READ_CHUNK;
            if (c->in.len >= cap)
                return; /* the parser answers 431 */
            room = cap - c->in.len;
            if (room > READ_CHUNK)
                room = READ_CHUNK;
        } else if (c->state == CS_READ_BODY) {
            const size_t need = c->head_len + c->body_len;
            if (c->in.len >= need)
                return;
            room = need - c->in.len;
            if (room > 65536)
                room = 65536;
        } else {
            return;
        }
        if (c->state == CS_READ_HEAD && de_strbuf_reserve(&c->in, room) != DE_OK) {
            de_error_clear();
            c->state = CS_DEAD;
            return;
        }
        const i64 n = de__bs_recv(c->sock, c->in.ptr + c->in.len, room);
        if (n == -1)
            return;
        if (n <= 0) {
            c->state = CS_DEAD; /* the client closed or reset */
            return;
        }
        c->in.len += (size_t)n;
        c->in.ptr[c->in.len] = 0;
        c->bytes_in += (u64)n;
        c->last_io_ns = now;
        process_input(srv, c, now);
        if (c->state != CS_READ_HEAD && c->state != CS_READ_BODY)
            return;
    }
}

static void check_timeouts(de_backend_server *srv, conn *c, u64 now) {
    const de_backend_limits *L = &srv->limits;
    const u64 ms = 1000000u;
    switch (c->state) {
    case CS_READ_HEAD:
        if (c->in.len == 0) {
            if (now - c->last_io_ns > (u64)L->idle_timeout_ms * ms)
                c->state = CS_DEAD; /* idle keep-alive: close quietly */
        } else if (c->first_byte_ns && now - c->first_byte_ns > (u64)L->header_timeout_ms * ms) {
            new_request_id(srv, c->req.id);
            c->req_start_ns = c->first_byte_ns;
            memset(&c->req.head, 0, sizeof c->req.head);
            c->req.head.headers = c->headers;
            early_error(srv, c, now, 408, "request_timeout", "the request head took too long",
                        true);
        }
        break;
    case CS_READ_BODY:
        if (now - c->head_done_ns > (u64)L->body_timeout_ms * ms) {
            c->req.rt = NULL;
            early_error(srv, c, now, 408, "request_timeout", "the request body took too long",
                        true);
        }
        break;
    case CS_WRITE:
        if (now - c->last_io_ns > (u64)L->idle_timeout_ms * ms)
            c->state = CS_DEAD;
        break;
    case CS_DRAIN:
        if (now - c->last_io_ns > (u64)DRAIN_MS * ms)
            c->state = CS_DEAD;
        break;
    case CS_PENDING: /* the wait owner bounds the wait (the auth fetch timeout, DENG-1005) */
    case CS_DEAD: break;
    }
}

static const char k_busy_response[] =
    "HTTP/1.1 503 Service Unavailable\r\n"
    "Content-Type: application/json; charset=utf-8\r\n"
    "Content-Length: 94\r\n"
    "Connection: close\r\n"
    "Cache-Control: no-store\r\n"
    "\r\n"
    "{\"error\":{\"code\":\"unavailable\",\"message\":\"too many connections\",\"request_id\":\"\","
    "\"details\":{}}}";

static void accept_all(de_backend_server *srv, u64 now) {
    for (;;) {
        u8 peer[16];
        const de__bsock s = de__bs_accept(srv->listener, peer);
        if (s == DE__BSOCK_INVALID)
            return;
        if (srv->conn_count >= srv->limits.max_connections) {
            (void)de__bs_send(s, k_busy_response, sizeof k_busy_response - 1);
            de__bs_shutdown_write(s);
            de__bs_close(s);
            continue;
        }
        conn *c = conn_new(srv, s, now);
        if (!c) {
            de__bs_close(s);
            continue;
        }
        memcpy(c->peer, peer, sizeof peer);
        request_reset(c);
        srv->conns[srv->conn_count++] = c;
    }
}

de_result de_backend_server_poll(de_backend_server *srv, u32 timeout_ms) {
    if (!srv || srv->listener == DE__BSOCK_INVALID)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_poll: not listening");
    de__bpoll *ps = srv->pollset;
    ps[0] = (de__bpoll){srv->listener, true, false, false, false, false, false};
    for (u32 i = 0; i < srv->conn_count; ++i) {
        const conn *c = srv->conns[i];
        const bool pending_out = c->out_off < c->out.len;
        /* A parked request watches for its client leaving (DENG-1154; watch_parked). */
        const bool watch = c->state == CS_PENDING && !c->peer_eof && !c->park_held;
        ps[i + 1] = (de__bpoll){c->sock,
                                c->state == CS_READ_HEAD || c->state == CS_READ_BODY ||
                                    c->state == CS_DRAIN || watch,
                                pending_out, false, false, false, false};
    }
    int wait = timeout_ms > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)timeout_ms;
    /* A parked request has no socket event to wake the poll: look at its wait every few ms
     * (DENG-1005). */
    for (u32 i = 0; i < srv->conn_count && wait > PENDING_POLL_MS; ++i) {
        if (srv->conns[i]->state == CS_PENDING)
            wait = PENDING_POLL_MS;
    }
    const int ready = de__bs_poll(ps, srv->conn_count + 1, wait);
    if (ready < 0)
        return DE_FAIL(DE_ERR_NETWORK, "de_backend_server_poll: poll failed");
    const u64 now = de_time_now_ns();
    const u32 polled = srv->conn_count;
    for (u32 i = 0; i < polled; ++i) {
        conn *c = srv->conns[i];
        const de__bpoll *p = &ps[i + 1];
        if (p->readable && c->state != CS_DEAD)
            read_input(srv, c, now);
        if (c->state == CS_PENDING)
            watch_parked(srv, c, p, now);
        if (c->state == CS_PENDING)
            resume_if_ready(srv, c, now);
        if (c->state != CS_DEAD && c->out_off < c->out.len)
            flush_output(srv, c, now); /* also writes what read_input just produced */
        if (c->state != CS_DEAD)
            check_timeouts(srv, c, now);
        if (c->state != CS_DEAD && c->out_off < c->out.len)
            flush_output(srv, c, now);
    }
    if (ps[0].readable)
        accept_all(srv, now);
    /* Drop dead connections, keeping the order of the others. */
    u32 w = 0;
    for (u32 i = 0; i < srv->conn_count; ++i) {
        conn *c = srv->conns[i];
        if (c->state == CS_DEAD)
            conn_free(srv, c);
        else
            srv->conns[w++] = c;
    }
    srv->conn_count = w;
    return DE_OK;
}

/* ---------- In-process feed (fuzz targets and tests, DBE-R34) ---------- */

de_result de__backend_server_feed(de_backend_server *srv, const u8 peer[16], const void *data,
                                  size_t len, size_t chunk, u64 now_ns, de_strbuf *out) {
    if (!srv || (!data && len) || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__backend_server_feed: bad argument");
    conn *c = conn_new(srv, DE__BSOCK_INVALID, now_ns);
    if (!c)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__backend_server_feed: out of memory");
    if (peer)
        memcpy(c->peer, peer, sizeof c->peer);
    request_reset(c);
    if (chunk == 0 || chunk > READ_CHUNK)
        chunk = READ_CHUNK;
    const char *p = (const char *)data;
    size_t off = 0;
    de_result r = DE_OK;
    for (;;) {
        /* A parked request (DENG-1005): this caller has no poll loop, so wait here. */
        while (c->state == CS_PENDING) {
            if (c->wait_ops->ready(c->wait, de_time_now_ns()))
                run_handler(srv, c, now_ns);
            else
                de_sleep_ns((u64)PENDING_POLL_MS * 1000000u);
        }
        /* Hand over what a socket would have sent; after_write may answer a pipelined request. */
        while (c->state == CS_WRITE) {
            if (r == DE_OK && c->out.len)
                r = de_strbuf_append(out, de_strbuf_view(&c->out));
            de_strbuf_clear(&c->out);
            c->out_off = 0;
            after_write(srv, c, now_ns);
        }
        if (c->state != CS_READ_HEAD && c->state != CS_READ_BODY)
            break;
        size_t room;
        if (c->state == CS_READ_HEAD) {
            const size_t cap = (size_t)srv->limits.max_header_bytes + READ_CHUNK;
            room = c->in.len >= cap ? 0 : cap - c->in.len;
        } else {
            const size_t need = c->head_len + c->body_len;
            room = c->in.len >= need ? 0 : need - c->in.len;
        }
        if (room > chunk)
            room = chunk;
        if (room > len - off)
            room = len - off;
        if (room == 0) {
            /* The client stalls: the timeouts answer what is outstanding. */
            if (c->in.len || c->state == CS_READ_BODY) {
                check_timeouts(srv, c, now_ns + (u64)3600u * 1000000000u);
                if (c->state == CS_WRITE)
                    continue;
            }
            break;
        }
        if (de_strbuf_reserve(&c->in, room) != DE_OK) {
            de_error_clear();
            break;
        }
        memcpy(c->in.ptr + c->in.len, p + off, room);
        off += room;
        c->in.len += room;
        c->in.ptr[c->in.len] = 0;
        c->bytes_in += (u64)room;
        process_input(srv, c, now_ns);
    }
    if (r == DE_OK && c->out.len)
        r = de_strbuf_append(out, de_strbuf_view(&c->out));
    conn_free(srv, c);
    return r;
}

/* ---------- Route audit (DBE-R34.AC2) ---------- */

u32 de_backend_server_route_count(const de_backend_server *srv) {
    return srv ? srv->route_count : 0;
}

de_result de_backend_server_route_info(const de_backend_server *srv, u32 index,
                                       de_backend_route_info *out) {
    if (!srv || !out || index >= srv->route_count)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_route_info: bad index");
    const route *rt = srv->routes[index];
    memset(out, 0, sizeof *out);
    out->method = rt->method;
    out->scope = rt->scope;
    out->pattern = rt->text;
    out->name = rt->name;
    out->tenant = rt->tenant;
    out->max_body_bytes = rt->max_body_bytes;
    out->skip_auth = rt->skip_auth;
    out->service = rt->service[0] ? rt->service : NULL;
    out->route_class = rt->route_class;
    out->sunset = rt->sunset[0] ? rt->sunset : NULL;
    /* As dispatch decides: public and skip_auth routes never call the hook. */
    out->authenticated =
        rt->scope != DE_BACKEND_SCOPE_PUBLIC && !rt->skip_auth && srv->auth != NULL;
    out->rate_limited = srv->limiter != NULL;
    return DE_OK;
}

const char *de_backend_audit_problem_name(de_backend_audit_problem p) {
    switch (p) {
    case DE_BACKEND_AUDIT_NO_AUTH:
        return "no_auth";
    case DE_BACKEND_AUDIT_NO_RATE_LIMIT:
        return "no_rate_limit";
    case DE_BACKEND_AUDIT_SKIP_AUTH_CLASS:
        return "skip_auth_class";
    case DE_BACKEND_AUDIT_PUBLIC_WRITE:
        return "public_write";
    case DE_BACKEND_AUDIT_COUNT_:
        break;
    }
    return "";
}

u32 de_backend_server_audit_routes(const de_backend_server *srv, de_backend_audit_fn fn,
                                   void *user) {
    u32 problems = 0;
    const u32 n = de_backend_server_route_count(srv);
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_info info;
        if (de_backend_server_route_info(srv, i, &info) != DE_OK)
            continue;
        bool bad[DE_BACKEND_AUDIT_COUNT_] = {false};
        if (info.scope == DE_BACKEND_SCOPE_PUBLIC) {
            bad[DE_BACKEND_AUDIT_PUBLIC_WRITE] = info.method != DE_BACKEND_GET;
        } else if (info.skip_auth) {
            bad[DE_BACKEND_AUDIT_SKIP_AUTH_CLASS] = info.route_class != DE_BACKEND_CLASS_AUTH;
        } else {
            bad[DE_BACKEND_AUDIT_NO_AUTH] = !info.authenticated;
        }
        bad[DE_BACKEND_AUDIT_NO_RATE_LIMIT] = !info.rate_limited;
        for (u32 p = 0; p < DE_BACKEND_AUDIT_COUNT_; ++p) {
            if (!bad[p])
                continue;
            ++problems;
            if (fn)
                fn(&info, (de_backend_audit_problem)p, user);
        }
    }
    return problems;
}
