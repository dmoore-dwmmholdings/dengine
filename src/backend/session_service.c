/*
 * session_service.c: the headless session host service behind `de-session-host` (DENG-1089,
 * Disegno DBE-R16). include/dengine/de_session_service.h describes the config file and the run.
 *
 * Nothing here is new session logic: it reads the config, then composes de_backend (auth,
 * tenancy, lobbies, leaderboards), de_session_plugin_load, de_session_pool (forked workers,
 * DENG-1099) and de_session_udp (DENG-1086), and runs them in de_backend_service_run (service.c),
 * which owns the platform stop handling (signals on POSIX, the service control manager on
 * Windows). The only route it adds is GET /v1/_session_health.
 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* fopen: the config file */
#endif
#include "backend_internal.h"
#include "core/de_toml_internal.h"

#include <dengine/de_platform.h>
#include <dengine/de_session_net.h>
#include <dengine/de_session_service.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---------- Config ---------- */

typedef struct sc_parser {
    const char *source;
} sc_parser;

static de_result sc_fail(const sc_parser *p, const toml_datum_t *d, const char *path,
                         const char *fmt, ...) DE_PRINTF_FMT(4, 5);
static de_result sc_fail(const sc_parser *p, const toml_datum_t *d, const char *path,
                         const char *fmt, ...) {
    char msg[192];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    if (d != NULL && d->lineno > 0)
        return DE_FAIL(DE_ERR_PARSE, "%s:%d: %s: %s", p->source, d->lineno, path, msg);
    return DE_FAIL(DE_ERR_PARSE, "%s: %s: %s", p->source, path, msg);
}

static bool sc_key_is(const toml_datum_t *tab, int32_t i, const char *name) {
    const size_t n = strlen(name);
    return (size_t)tab->u.tab.len[i] == n && memcmp(tab->u.tab.key[i], name, n) == 0;
}

/* Text without control characters (paths may hold UTF-8). `min` 0 allows "". */
static de_result sc_str(const sc_parser *p, const toml_datum_t *v, const char *path, size_t min,
                        size_t max, char *dst) {
    if (v->type != TOML_STRING)
        return sc_fail(p, v, path, "must be a string");
    const size_t n = (size_t)v->u.str.len;
    if (n < min || n > max)
        return sc_fail(p, v, path, "must be %u to %u bytes", (unsigned)min, (unsigned)max);
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)v->u.str.ptr[i];
        if (c < 0x20 || c == 0x7f)
            return sc_fail(p, v, path, "must not hold control characters");
    }
    memcpy(dst, v->u.str.ptr, n);
    dst[n] = 0;
    return DE_OK;
}

static de_result sc_u32(const sc_parser *p, const toml_datum_t *v, const char *path, i64 lo,
                        i64 hi, u32 *out) {
    if (v->type != TOML_INT64)
        return sc_fail(p, v, path, "must be an integer");
    if (v->u.int64 < lo || v->u.int64 > hi)
        return sc_fail(p, v, path, "must be %lld to %lld, found %lld", (long long)lo,
                       (long long)hi, (long long)v->u.int64);
    *out = (u32)v->u.int64;
    return DE_OK;
}

static de_result sc_bool(const sc_parser *p, const toml_datum_t *v, const char *path, bool *out) {
    if (v->type != TOML_BOOLEAN)
        return sc_fail(p, v, path, "must be true or false");
    *out = v->u.boolean;
    return DE_OK;
}

static bool sc_chars(const char *s, const char *extra) {
    for (; *s; ++s) {
        const char c = *s;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              strchr(extra, c)))
            return false;
    }
    return true;
}

static de_result sc_tenant(const sc_parser *p, const toml_datum_t *t, u32 index,
                           de_session_service_tenant *o) {
    char path[48];
    snprintf(path, sizeof path, "tenant[%u]", (unsigned)index);
    if (t->type != TOML_TABLE)
        return sc_fail(p, t, path, "must be a table");
    o->pool_size = 1;
    o->sessions_per_worker = 256;
    o->grace_ms = 120000;
    const toml_datum_t *id = NULL, *plugin = NULL;
    for (int32_t i = 0; i < t->u.tab.size; ++i) {
        const toml_datum_t *v = &t->u.tab.value[i];
        char kp[96];
        snprintf(kp, sizeof kp, "%s.%.*s", path, t->u.tab.len[i], t->u.tab.key[i]);
        de_result r;
        if (sc_key_is(t, i, "id")) {
            r = sc_str(p, v, kp, 2, 32, o->id);
            if (r == DE_OK && (o->id[0] < 'a' || o->id[0] > 'z' || !sc_chars(o->id, "_-")))
                r = sc_fail(p, v, kp, "must be a tenant id: [a-z][a-z0-9_-]{1,31}");
            id = v;
        } else if (sc_key_is(t, i, "plugin")) {
            r = sc_str(p, v, kp, 1, DE_SESSION_SERVICE_PATH_MAX, o->plugin);
            plugin = v;
        } else if (sc_key_is(t, i, "plugin_config")) {
            r = sc_str(p, v, kp, 0, DE_SESSION_SERVICE_PLUGIN_CONFIG_MAX, o->plugin_config);
        } else if (sc_key_is(t, i, "content_version")) {
            r = sc_str(p, v, kp, 0, 255, o->content_version);
        } else if (sc_key_is(t, i, "leaderboard")) {
            r = sc_str(p, v, kp, 0, 64, o->leaderboard);
        } else if (sc_key_is(t, i, "pool_size")) {
            r = sc_u32(p, v, kp, 1, DE_SESSION_POOL_WORKERS_MAX, &o->pool_size);
        } else if (sc_key_is(t, i, "sessions_per_worker")) {
            r = sc_u32(p, v, kp, 1, 65536, &o->sessions_per_worker);
        } else if (sc_key_is(t, i, "max_seats")) {
            r = sc_u32(p, v, kp, 0, DE_SESSION_SEATS_MAX, &o->max_seats);
        } else if (sc_key_is(t, i, "grace_ms")) {
            r = sc_u32(p, v, kp, 1000, 3600000, &o->grace_ms);
        } else if (sc_key_is(t, i, "bot_level")) {
            r = sc_u32(p, v, kp, 0, 1000, &o->bot_level);
        } else if (sc_key_is(t, i, "grace_policy")) {
            char gp[8];
            r = sc_str(p, v, kp, 1, sizeof gp - 1, gp);
            if (r == DE_OK && strcmp(gp, "end") == 0)
                o->grace_policy = DE_SESSION_GRACE_END;
            else if (r == DE_OK && strcmp(gp, "bot") == 0)
                o->grace_policy = DE_SESSION_GRACE_BOT;
            else if (r == DE_OK)
                r = sc_fail(p, v, kp, "must be \"end\" or \"bot\"");
        } else {
            r = sc_fail(p, v, kp, "unknown key");
        }
        if (r != DE_OK)
            return r;
    }
    if (!id)
        return sc_fail(p, t, path, "needs an id");
    if (!plugin)
        return sc_fail(p, t, path, "needs a plugin path");
    return DE_OK;
}

static de_result sc_top(const sc_parser *p, const toml_datum_t *top, de_session_service_config *c) {
    const toml_datum_t *tenants = NULL;
    const toml_datum_t *pipeline = NULL;
    for (int32_t i = 0; i < top->u.tab.size; ++i) {
        const toml_datum_t *v = &top->u.tab.value[i];
        char kp[64];
        snprintf(kp, sizeof kp, "%.*s", top->u.tab.len[i], top->u.tab.key[i]);
        const u32 pm = DE_SESSION_SERVICE_PATH_MAX;
        de_result r;
        u32 n = 0;
        if (sc_key_is(top, i, "name")) {
            r = sc_str(p, v, kp, 1, 64, c->name);
            if (r == DE_OK && !sc_chars(c->name, "_.-"))
                r = sc_fail(p, v, kp, "must be [A-Za-z0-9_.-]{1,64}");
        } else if (sc_key_is(top, i, "database")) {
            r = sc_str(p, v, kp, 1, pm, c->database);
        } else if (sc_key_is(top, i, "signing_key_file")) {
            r = sc_str(p, v, kp, 1, pm, c->signing_key_file);
        } else if (sc_key_is(top, i, "signing_key_store")) {
            r = sc_str(p, v, kp, 1, sizeof c->signing_key_store - 1, c->signing_key_store);
        } else if (sc_key_is(top, i, "key_id")) {
            r = sc_str(p, v, kp, 1, 32, c->key_id);
            if (r == DE_OK && !sc_chars(c->key_id, "_-"))
                r = sc_fail(p, v, kp, "must be [A-Za-z0-9_-]{1,32}");
        } else if (sc_key_is(top, i, "connect_key_file")) {
            r = sc_str(p, v, kp, 1, pm, c->connect_key_file);
        } else if (sc_key_is(top, i, "http_bind")) {
            r = sc_str(p, v, kp, 1, sizeof c->http_bind - 1, c->http_bind);
        } else if (sc_key_is(top, i, "http_port")) {
            r = sc_u32(p, v, kp, 0, 65535, &n);
            c->http_port = (u16)n;
        } else if (sc_key_is(top, i, "udp_bind")) {
            r = sc_str(p, v, kp, 1, sizeof c->udp_bind - 1, c->udp_bind);
        } else if (sc_key_is(top, i, "public_address")) {
            r = sc_str(p, v, kp, 3, DE_BACKEND_SESSION_ADDRESS_MAX, c->public_address);
            if (r == DE_OK && (!strchr(c->public_address, ':') ||
                               !sc_chars(c->public_address, ".:[]%-")))
                r = sc_fail(p, v, kp, "must be host:port of letters, digits and .:[]%%-");
        } else if (sc_key_is(top, i, "max_connections")) {
            r = sc_u32(p, v, kp, 1, DE_SESSION_UDP_CONNECTIONS_MAX, &c->max_connections);
        } else if (sc_key_is(top, i, "log_dir")) {
            r = sc_str(p, v, kp, 1, pm, c->log_dir);
        } else if (sc_key_is(top, i, "isolation")) {
            char iso[16];
            r = sc_str(p, v, kp, 1, sizeof iso - 1, iso);
            if (r == DE_OK && strcmp(iso, "default") == 0)
                c->isolation = DE_SESSION_POOL_ISOLATION_DEFAULT;
            else if (r == DE_OK && strcmp(iso, "process") == 0)
                c->isolation = DE_SESSION_POOL_ISOLATION_PROCESS;
            else if (r == DE_OK && strcmp(iso, "in_process") == 0)
                c->isolation = DE_SESSION_POOL_ISOLATION_IN_PROCESS;
            else if (r == DE_OK)
                r = sc_fail(p, v, kp, "must be \"default\", \"process\" or \"in_process\"");
        } else if (sc_key_is(top, i, "join_timeout_ms")) {
            r = sc_u32(p, v, kp, 1000, 86400000, &c->join_timeout_ms);
        } else if (sc_key_is(top, i, "worker_timeout_ms")) {
            r = sc_u32(p, v, kp, 100, 600000, &c->worker_timeout_ms);
        } else if (sc_key_is(top, i, "pipeline")) {
            r = sc_bool(p, v, kp, &c->pipeline);
            if (r == DE_OK && c->pipeline)
                pipeline = v;
        } else if (sc_key_is(top, i, "tick_ms")) {
            r = sc_u32(p, v, kp, 1, 100, &c->tick_ms);
        } else if (sc_key_is(top, i, "host_id")) {
            r = sc_u32(p, v, kp, 0, 65535, &c->host_id);
        } else if (sc_key_is(top, i, "tenant")) {
            tenants = v;
            r = v->type == TOML_ARRAY ? DE_OK : sc_fail(p, v, kp, "must be [[tenant]] tables");
        } else {
            r = sc_fail(p, v, kp, "unknown key");
        }
        if (r != DE_OK)
            return r;
    }
    if (pipeline && c->isolation == DE_SESSION_POOL_ISOLATION_IN_PROCESS)
        return sc_fail(p, pipeline, "pipeline", "needs isolation \"process\" (or \"default\")");
    if (!c->database[0])
        return sc_fail(p, NULL, "database", "is required");
    if (!c->signing_key_file[0] == !c->signing_key_store[0])
        return sc_fail(p, NULL, "signing_key_file", "set exactly one of signing_key_file and "
                                                    "signing_key_store");
    if (!c->connect_key_file[0])
        return sc_fail(p, NULL, "connect_key_file", "is required");
    if (!c->public_address[0])
        return sc_fail(p, NULL, "public_address", "is required");
    if (!c->log_dir[0])
        return sc_fail(p, NULL, "log_dir", "is required (input logs, DBE-R20)");
    if (!tenants || tenants->u.arr.size < 1)
        return sc_fail(p, NULL, "tenant", "at least one [[tenant]] table is required");
    if ((u32)tenants->u.arr.size > DE_SESSION_SERVICE_TENANTS_MAX)
        return sc_fail(p, tenants, "tenant", "at most %u tenants",
                       (unsigned)DE_SESSION_SERVICE_TENANTS_MAX);
    for (int32_t j = 0; j < tenants->u.arr.size; ++j) {
        DE_TRY(sc_tenant(p, &tenants->u.arr.elem[j], (u32)j, &c->tenants[j]));
        for (int32_t k = 0; k < j; ++k) {
            if (strcmp(c->tenants[k].id, c->tenants[j].id) == 0)
                return sc_fail(p, &tenants->u.arr.elem[j], "tenant", "\"%s\" is listed twice",
                               c->tenants[j].id);
        }
        c->tenant_count = (u32)j + 1;
    }
    return DE_OK;
}

de_result de_session_service_config_parse(const char *text, size_t len, const char *source,
                                          de_session_service_config *out) {
    if (!out || (!text && len) || len > DE_SESSION_SERVICE_CONFIG_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_session_service_config_parse: bad arguments or a config over %u bytes",
                       (unsigned)DE_SESSION_SERVICE_CONFIG_MAX);
    memset(out, 0, sizeof *out);
    strcpy(out->name, "de_session_host");
    strcpy(out->key_id, "k1");
    strcpy(out->http_bind, "127.0.0.1");
    strcpy(out->udp_bind, "127.0.0.1:0");
    out->max_connections = 1024;
    out->join_timeout_ms = 120000;
    out->worker_timeout_ms = 10000;
    out->tick_ms = 5;
    const sc_parser p = {source ? source : "config"};
    toml_result_t res = de__toml_parse(NULL, text ? text : "", (int)len);
    de_result r;
    if (!res.ok)
        r = DE_FAIL(DE_ERR_PARSE, "%s: %s", p.source, res.errmsg);
    else
        r = sc_top(&p, &res.toptab, out);
    de__toml_free(res);
    if (r != DE_OK)
        memset(out, 0, sizeof *out);
    return r;
}

de_result de_session_service_config_load(const char *path, de_session_service_config *out) {
    if (!path || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_service_config_load: NULL argument");
    FILE *f = fopen(path, "rb");
    if (!f)
        return DE_FAIL(DE_ERR_NOT_FOUND, "%s: cannot open the config file", path);
    static char buf[DE_SESSION_SERVICE_CONFIG_MAX + 1];
    const size_t n = fread(buf, 1, sizeof buf, f);
    const bool err = ferror(f) != 0;
    fclose(f);
    if (err)
        return DE_FAIL(DE_ERR_IO, "%s: cannot read the config file", path);
    if (n > DE_SESSION_SERVICE_CONFIG_MAX)
        return DE_FAIL(DE_ERR_PARSE, "%s: the config file is over %u bytes", path,
                       (unsigned)DE_SESSION_SERVICE_CONFIG_MAX);
    return de_session_service_config_parse(buf, n, path, out);
}

/* ---------- Service ---------- */

struct de_session_service {
    de_session_service_config cfg;
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_lobbies *lobbies;
    de_backend_leaderboards *boards;
    de_backend_matches *matches; /* match history from the pool's on_result (DENG-1094) */
    de_session_udp *udp;
    de_session_pool *pool;
    de_session_plugin *plugins[DE_SESSION_SERVICE_TENANTS_MAX];
    u64 last_ns;
    u64 carry_ns; /* elapsed time not yet given to the pool (under 1 ms) */
    char log_prefix[32];
    /* The public address with a ":0" port replaced by the bound UDP port (DENG-1106). */
    char address[DE_BACKEND_SESSION_ADDRESS_MAX + 1];
    u64 beat_ns;      /* last session_host heartbeat (host_id > 0) */
    bool hosts_ready; /* the session_hosts schema is migrated */
};

/* ---------- Several session hosts (DENG-1106, DBE-R16) ----------
 *
 * With host_id > 0 the hosts share the deployment database. Each host keeps one `session_host`
 * row per tenant (its public address and capacity, refreshed by a heartbeat); a lobby start
 * places the session on the live host with the fewest lobbies (`session_host_lobby`). Tickets are
 * redeemed from the shared `join_ticket` table, so the chosen host can admit the players. */

#define SH_LIVE_S 15   /* a host whose heartbeat is older is not given new lobbies */
#define SH_DEAD_S 60   /* ... and its lobbies are closed by the others after the join timeout */
#define SH_BEAT_NS 1000000000ull

static const de_backend_migration sh_migrations[] = {
    {1, "CREATE TABLE session_host (host_id INTEGER NOT NULL, tenant TEXT NOT NULL,"
        " public_address TEXT NOT NULL, capacity INTEGER NOT NULL, seen_at INTEGER NOT NULL,"
        " PRIMARY KEY (host_id, tenant));"
        "CREATE TABLE session_host_lobby (tenant TEXT NOT NULL, lobby_id INTEGER NOT NULL,"
        " host_id INTEGER NOT NULL, assigned_at INTEGER NOT NULL,"
        " PRIMARY KEY (tenant, lobby_id));"
        "CREATE INDEX session_host_lobby_host ON session_host_lobby (tenant, host_id);"},
};

static de_backend_db *sh_db(const de_session_service *s) {
    return s->cfg.host_id && s->hosts_ready ? de_backend_server_db(s->srv) : NULL;
}

static void sh_warn(const char *what) {
    const de_error *e = de_error_last();
    DE_WARN(de_log_register_category("session_pool", DE_LOG_INFO), "session hosts: %s: %s", what,
            e ? e->message : "error");
    de_error_clear();
}

/* Runs one statement whose parameters are i64 values or (for a NULL-terminated text) a tenant.
 * `kinds` has one letter per parameter: 'i' (i64) or 't' (const char *). */
static de_result sh_exec(de_backend_db *db, const char *sql, const char *kinds, ...) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_db_prepare(db, sql, &st));
    va_list ap;
    va_start(ap, kinds);
    de_result r = DE_OK;
    for (u32 i = 0; r == DE_OK && kinds[i]; ++i) {
        if (kinds[i] == 't')
            r = de_backend_stmt_bind_text(st, i + 1, de_str_from_cstr(va_arg(ap, const char *)));
        else
            r = de_backend_stmt_bind_i64(st, i + 1, va_arg(ap, i64));
    }
    va_end(ap);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    de_backend_stmt_finalize(st);
    return r;
}

/* Writes (or refreshes) this host's rows: one per tenant. */
static void sh_beat(de_session_service *s) {
    de_backend_db *db = sh_db(s);
    if (!db)
        return;
    for (u32 i = 0; i < s->cfg.tenant_count; ++i) {
        const de_session_service_tenant *t = &s->cfg.tenants[i];
        const i64 cap = (i64)(t->pool_size ? t->pool_size : 1) *
                        (i64)(t->sessions_per_worker ? t->sessions_per_worker : 256);
        if (sh_exec(db,
                    "INSERT INTO session_host (host_id, tenant, public_address, capacity, seen_at)"
                    " VALUES (?1, ?2, ?3, ?4, ?5) ON CONFLICT (host_id, tenant) DO UPDATE SET"
                    " public_address = excluded.public_address, capacity = excluded.capacity,"
                    " seen_at = excluded.seen_at",
                    "ittii", (i64)s->cfg.host_id, t->id, s->address, cap,
                    (i64)time(NULL)) != DE_OK)
            sh_warn("heartbeat");
    }
}

/* de_session_pool_place_fn: the live host with the fewest lobbies that has room (ties: the lowest
 * id); this host when none has room or the database fails. */
static bool sh_place(const char *tenant, i64 lobby_id, void *user) {
    de_session_service *s = (de_session_service *)user;
    de_backend_db *db = sh_db(s);
    if (!db)
        return true;
    const i64 self = (i64)s->cfg.host_id;
    const i64 now = (i64)time(NULL);
    i64 chosen = self;
    de_backend_stmt *st = NULL;
    de_result r = de_backend_db_prepare(
        db,
        "SELECT h.host_id, h.capacity, (SELECT COUNT(*) FROM session_host_lobby l"
        " WHERE l.tenant = h.tenant AND l.host_id = h.host_id) AS n FROM session_host h"
        " WHERE h.tenant = ?1 AND (h.seen_at >= ?2 OR h.host_id = ?3) ORDER BY n, h.host_id",
        &st);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(tenant));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, now - SH_LIVE_S);
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 3, self);
    for (bool row = true; r == DE_OK && row;) {
        r = de_backend_stmt_step(st, &row);
        if (r == DE_OK && row &&
            de_backend_stmt_column_i64(st, 2) < de_backend_stmt_column_i64(st, 1)) {
            chosen = de_backend_stmt_column_i64(st, 0);
            break;
        }
    }
    de_backend_stmt_finalize(st);
    if (r == DE_OK)
        r = sh_exec(db,
                    "INSERT OR REPLACE INTO session_host_lobby (tenant, lobby_id, host_id,"
                    " assigned_at) VALUES (?1, ?2, ?3, ?4)",
                    "tiii", tenant, lobby_id, chosen, now);
    if (r != DE_OK) {
        sh_warn("placement (this host runs the lobby)");
        return true;
    }
    return chosen == self;
}

/* de_backend_session_address_fn: the public address of the host the lobby was placed on. */
static size_t sh_address(const char *tenant, i64 lobby_id, i64 session_host, char *out, size_t cap,
                         void *user) {
    (void)session_host;
    de_session_service *s = (de_session_service *)user;
    de_backend_db *db = sh_db(s);
    if (!db || cap == 0)
        return 0;
    de_backend_stmt *st = NULL;
    size_t n = 0;
    de_result r = de_backend_db_prepare(
        db,
        "SELECT h.public_address FROM session_host_lobby l JOIN session_host h"
        " ON h.host_id = l.host_id AND h.tenant = l.tenant"
        " WHERE l.tenant = ?1 AND l.lobby_id = ?2",
        &st);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(tenant));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, lobby_id);
    bool row = false;
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        const de_str a = de_backend_stmt_column_text(st, 0);
        n = a.len < cap ? a.len : cap; /* n == cap: refused by the caller as too long */
        if (n < cap) {
            memcpy(out, a.ptr, n);
            out[n] = '\0';
        }
    }
    de_backend_stmt_finalize(st);
    if (r != DE_OK)
        sh_warn("session address");
    return n;
}

/* de_session_pool_adopt_fn: a lobby placed on this host gets its session at the first join. */
static bool sh_adopt(const char *tenant, i64 lobby_id, void *user, de_session_pool_lobby *out) {
    de_session_service *s = (de_session_service *)user;
    de_backend_db *db = sh_db(s);
    if (!db || !s->lobbies)
        return false;
    de_backend_stmt *st = NULL;
    i64 host = 0;
    bool row = false;
    de_result r = de_backend_db_prepare(
        db, "SELECT host_id FROM session_host_lobby WHERE tenant = ?1 AND lobby_id = ?2", &st);
    if (r == DE_OK)
        r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(tenant));
    if (r == DE_OK)
        r = de_backend_stmt_bind_i64(st, 2, lobby_id);
    if (r == DE_OK)
        r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row)
        host = de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    if (r != DE_OK) {
        sh_warn("adopt");
        return false;
    }
    if (host != (i64)s->cfg.host_id)
        return false; /* not placed here */
    de_backend_lobby_session ls;
    if (de_backend_lobbies_session(s->lobbies, tenant, lobby_id, &ls) != DE_OK) {
        de_error_clear();
        return false; /* closed or not started */
    }
    out->count = ls.count < DE_SESSION_SEATS_MAX ? ls.count : DE_SESSION_SEATS_MAX;
    memcpy(out->accounts, ls.accounts, sizeof(i64) * out->count);
    out->content_item = ls.content.item;
    out->content_version = ls.content.version;
    return out->count > 0;
}

static void sh_forget(de_session_service *s, const char *tenant, i64 lobby_id) {
    de_backend_db *db = sh_db(s);
    if (db && sh_exec(db, "DELETE FROM session_host_lobby WHERE tenant = ?1 AND lobby_id = ?2",
                      "ti", tenant, lobby_id) != DE_OK)
        sh_warn("forget lobby");
}

/* Closes the placed lobbies nobody will run: this host's lobbies without a session after the
 * join timeout (the players never came), and the lobbies of a host that stopped beating. With
 * `all`, every lobby of this host (the service is stopping). */
static void sh_reap(de_session_service *s, bool all) {
    de_backend_db *db = sh_db(s);
    if (!db || !s->lobbies)
        return;
    const i64 now = (i64)time(NULL);
    const i64 join_s = (i64)(s->cfg.join_timeout_ms / 1000u) + 1;
    for (u32 i = 0; i < s->cfg.tenant_count; ++i) {
        const char *tenant = s->cfg.tenants[i].id;
        i64 ids[64];
        u32 n = 0;
        de_backend_stmt *st = NULL;
        de_result r = de_backend_db_prepare(
            db,
            "SELECT l.lobby_id, l.host_id FROM session_host_lobby l LEFT JOIN session_host h"
            " ON h.host_id = l.host_id AND h.tenant = l.tenant WHERE l.tenant = ?1 AND"
            " ((l.host_id = ?2 AND (?4 OR l.assigned_at < ?3)) OR"
            " (l.host_id <> ?2 AND l.assigned_at < ?3 AND (h.host_id IS NULL OR h.seen_at < ?5)))"
            " LIMIT 64",
            &st);
        if (r == DE_OK)
            r = de_backend_stmt_bind_text(st, 1, de_str_from_cstr(tenant));
        if (r == DE_OK)
            r = de_backend_stmt_bind_i64(st, 2, (i64)s->cfg.host_id);
        if (r == DE_OK)
            r = de_backend_stmt_bind_i64(st, 3, now - join_s);
        if (r == DE_OK)
            r = de_backend_stmt_bind_i64(st, 4, all ? 1 : 0);
        if (r == DE_OK)
            r = de_backend_stmt_bind_i64(st, 5, now - SH_DEAD_S);
        for (bool row = true; r == DE_OK && row && n < 64;) {
            r = de_backend_stmt_step(st, &row);
            if (r != DE_OK || !row)
                break;
            const i64 id = de_backend_stmt_column_i64(st, 0);
            const bool mine = de_backend_stmt_column_i64(st, 1) == (i64)s->cfg.host_id;
            /* A session that runs here is ended by the pool, which reports and closes it. */
            if (!all && mine && s->pool &&
                de_session_pool_find(s->pool, tenant, id, NULL, NULL) == DE_OK)
                continue;
            de_error_clear();
            ids[n++] = id;
        }
        de_backend_stmt_finalize(st);
        if (r != DE_OK)
            sh_warn("reaper");
        for (u32 k = 0; k < n; ++k) {
            if (de_backend_lobbies_close(s->lobbies, tenant, ids[k]) != DE_OK)
                de_error_clear(); /* already closed */
            sh_forget(s, tenant, ids[k]);
        }
    }
}

/* The pool's on_result: stores the finished match in the match history (DENG-1094, DBE-R48). */
static void record_match(void *user, const de_session_pool_result *res) {
    de_session_service *s = (de_session_service *)user;
    if (res)
        sh_forget(s, res->tenant, res->lobby_id); /* DENG-1106: the lobby is done */
    if (!s->matches || !res || !res->report)
        return;
    const de_session_report *rep = res->report;
    const de_backend_match_record rec = {.lobby_id = res->lobby_id,
                                         .reason = (u32)rep->reason,
                                         .seats = rep->seats < DE_SESSION_SEATS_MAX
                                                      ? rep->seats
                                                      : DE_SESSION_SEATS_MAX,
                                         .accounts = res->accounts,
                                         .scores = rep->scores,
                                         .actions = rep->actions,
                                         .seed = rep->seed,
                                         .commitment = rep->commitment,
                                         .final_state_hash = rep->final_state_hash,
                                         .content_item = res->content_item,
                                         .content_version = res->content_version,
                                         .worker_crashed = res->worker_crashed};
    if (de_backend_matches_record(s->matches, res->tenant, &rec, NULL) != DE_OK) {
        const de_error *e = de_error_last();
        DE_WARN(de_log_register_category("session_pool", DE_LOG_INFO), "lobby %lld (tenant %s): match history not stored: %s",
                (long long)res->lobby_id, res->tenant, e ? e->message : "error");
        de_error_clear();
    }
}

/* GET /v1/_session_health: each tenant's pool counters; 503 when a tenant has no worker. */
static void session_health_handler(de_backend_request *req, de_backend_response *resp,
                                   void *user) {
    (void)req;
    const de_session_service *s = (const de_session_service *)user;
    de_session_pool_stats st[DE_SESSION_SERVICE_TENANTS_MAX];
    bool ok = s->pool != NULL;
    for (u32 i = 0; ok && i < s->cfg.tenant_count; ++i) {
        ok = de_session_pool_get_stats(s->pool, s->cfg.tenants[i].id, &st[i]) == DE_OK &&
             st[i].workers > 0;
    }
    if (!ok) {
        de_error_clear();
        de_backend_respond_error(resp, 503, "unavailable", "a session pool has no running worker",
                                 (de_str){NULL, 0});
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("status"));
    de_backend_jw_cstr(w, "ok");
    de_backend_jw_key(w, DE_STR("host_id"));
    de_backend_jw_i64(w, (i64)s->cfg.host_id);
    de_backend_jw_key(w, DE_STR("udp_connections"));
    de_backend_jw_i64(w, (i64)de_session_udp_get_stats(s->udp).connections);
    de_backend_jw_key(w, DE_STR("tenants"));
    de_backend_jw_array_begin(w);
    for (u32 i = 0; i < s->cfg.tenant_count; ++i) {
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("id"));
        de_backend_jw_cstr(w, s->cfg.tenants[i].id);
        const struct {
            const char *k;
            u32 v;
        } f[] = {{"workers", st[i].workers},         {"sessions", st[i].sessions},
                 {"connections", st[i].connections}, {"results", st[i].results},
                 {"crashes", st[i].crashes},         {"restarts", st[i].restarts}};
        for (size_t k = 0; k < sizeof f / sizeof f[0]; ++k) {
            de_backend_jw_key(w, de_str_from_cstr(f[k].k));
            de_backend_jw_i64(w, (i64)f[k].v);
        }
        de_backend_jw_object_end(w);
    }
    de_backend_jw_array_end(w);
    de_backend_jw_object_end(w);
}

void de_session_service_destroy(de_session_service *s) {
    if (!s)
        return;
    /* Order matters: the pool reports to the lobbies and leaderboards and sends through the
     * transport; the plug-ins outlive the pool. */
    de_session_pool_destroy(s->pool);
    s->pool = NULL;
    /* DENG-1106: the pool closed its sessions; close the lobbies placed here that had none and
     * remove this host, so no new lobby is placed on it. */
    sh_reap(s, true);
    de_backend_db *db = sh_db(s);
    if (db && sh_exec(db, "DELETE FROM session_host WHERE host_id = ?1", "i",
                      (i64)s->cfg.host_id) != DE_OK)
        sh_warn("leave");
    de_session_udp_destroy(s->udp);
    de_backend_leaderboards_destroy(s->boards);
    de_backend_matches_destroy(s->matches);
    de_backend_lobbies_destroy(s->lobbies);
    de_backend_tenancy_destroy(s->tc);
    de_backend_auth_destroy(s->auth);
    de_backend_ratelimit_destroy(s->rl);
    de_backend_server_destroy(s->srv);
    for (u32 i = 0; i < DE_SESSION_SERVICE_TENANTS_MAX; ++i)
        de_session_plugin_unload(s->plugins[i]);
    const de_allocator *a = de_heap_allocator();
    DE_FREE(a, s, sizeof *s);
}

/* The transport exists before the pool, so it routes through the service's pool pointer. */
static bool route_to_pool(void *user, const struct de_session_udp_peer *peer,
                          de_session_endpoint *out) {
    de_session_pool *const *pool = (de_session_pool *const *)user;
    return *pool != NULL && de_session_pool_route(*pool, peer, out);
}

static de_result read_keys(const de_session_service_config *c, u8 *sign, u32 *sign_len,
                           u8 connect[DE_BACKEND_CONNECT_KEY_BYTES]) {
    if (c->signing_key_store[0])
        DE_TRY(de_backend_secret_store_read(c->signing_key_store, sign, 64, sign_len));
    else
        DE_TRY(de_backend_secret_file_read(c->signing_key_file, sign, 64, sign_len));
    if (*sign_len < 32)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "the signing key must be 32 to 64 bytes");
    u8 ck[DE_BACKEND_CONNECT_KEY_BYTES + 1];
    u32 ck_len = 0;
    DE_TRY(de_backend_secret_file_read(c->connect_key_file, ck, sizeof ck, &ck_len));
    if (ck_len != DE_BACKEND_CONNECT_KEY_BYTES) {
        memset(ck, 0, sizeof ck);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "the connect key must be %u bytes",
                       (unsigned)DE_BACKEND_CONNECT_KEY_BYTES);
    }
    memcpy(connect, ck, DE_BACKEND_CONNECT_KEY_BYTES);
    memset(ck, 0, sizeof ck);
    return DE_OK;
}

static de_result check_tenants(const de_session_service *s) {
    for (u32 i = 0; i < s->cfg.tenant_count; ++i) {
        bool found = false;
        const u32 n = de_backend_server_tenant_count(s->srv);
        for (u32 k = 0; k < n && !found; ++k) {
            de_backend_tenant_info info;
            found = de_backend_server_tenant_info(s->srv, k, &info) == DE_OK && info.id &&
                    strcmp(info.id, s->cfg.tenants[i].id) == 0;
        }
        if (!found)
            return DE_FAIL(DE_ERR_NOT_FOUND,
                           "tenant \"%s\" is not in the database (apply its tenant config first)",
                           s->cfg.tenants[i].id);
    }
    return DE_OK;
}

static de_result build(de_session_service *s) {
    const de_session_service_config *c = &s->cfg;
    u8 sign[64];
    u32 sign_len = 0;
    u8 connect[DE_BACKEND_CONNECT_KEY_BYTES];
    de_result r = read_keys(c, sign, &sign_len, connect);

    /* The plug-ins first: a bad path or ABI fails before any socket is bound. */
    for (u32 i = 0; r == DE_OK && i < c->tenant_count; ++i) {
        r = de_session_plugin_load(c->tenants[i].plugin, NULL, &s->plugins[i]);
        if (r != DE_OK) {
            const de_error *e = de_error_last();
            r = DE_FAIL(r, "tenant \"%s\": plug-in %s: %s", c->tenants[i].id, c->tenants[i].plugin,
                        e ? e->message : "cannot load");
        }
    }

    de_session_transport tr = {0};
    if (r == DE_OK) {
        de_session_udp_desc ud = {0};
        ud.bind_address = c->udp_bind;
        ud.max_connections = c->max_connections;
        memcpy(ud.server_key, connect, sizeof ud.server_key);
        ud.require_connect_token = true;
        ud.route = route_to_pool;
        ud.route_user = &s->pool; /* the pool is created next, after the transport */
        r = de_session_udp_create(&ud, &s->udp, &tr);
        memset(ud.server_key, 0, sizeof ud.server_key);
    }
    if (r == DE_OK) {
        /* A public address that ends in ":0" names the bound UDP port (DENG-1106; tests, dev). */
        const size_t n = strlen(c->public_address);
        if (n >= 2 && strcmp(c->public_address + n - 2, ":0") == 0)
            snprintf(s->address, sizeof s->address, "%.*s:%u", (int)(n - 2), c->public_address,
                     (unsigned)de_session_udp_port(s->udp));
        else
            snprintf(s->address, sizeof s->address, "%s", c->public_address);
    }
    if (r == DE_OK) {
        de_session_pool_desc pd = {0};
        pd.transport = tr;
        pd.log_dir = c->log_dir;
        pd.log_prefix = s->log_prefix;
        pd.join_timeout_ms = c->join_timeout_ms;
        pd.worker_timeout_ms = c->worker_timeout_ms;
        pd.isolation = c->isolation;
        pd.pipeline = c->pipeline;
        pd.on_result = record_match; /* the match store is made after the server */
        pd.on_result_user = s;
        if (c->host_id) { /* several session hosts (DENG-1106) */
            pd.place = sh_place;
            pd.place_user = s;
            pd.adopt = sh_adopt;
            pd.adopt_user = s;
        }
        r = de_session_pool_create(&pd, &s->pool);
    }
    if (r == DE_OK) {
        de_backend_server_desc sd = {0};
        sd.db_path = c->database;
        sd.bind_address = c->http_bind;
        sd.port = c->http_port;
        sd.allow_non_loopback = true; /* the bind address is the operator's choice */
        sd.enable_health = true;
        r = de_backend_server_create(&sd, &s->srv);
    }
    if (r == DE_OK) {
        de_backend_ratelimit_desc rd = {0};
        r = de_backend_ratelimit_create(s->srv, &rd, &s->rl);
    }
    if (r == DE_OK) {
        const de_backend_signing_key key = {c->key_id, sign, sign_len};
        de_backend_auth_desc ad = {0};
        ad.keys = &key;
        ad.key_count = 1;
        r = de_backend_auth_create(s->srv, &ad, &s->auth);
    }
    memset(sign, 0, sizeof sign); /* auth copied it */
    if (r == DE_OK) {
        de_backend_tenancy_desc td = {0};
        td.auth = s->auth;
        td.ratelimit = s->rl;
        r = de_backend_tenancy_create(s->srv, &td, &s->tc);
    }
    if (r == DE_OK) {
        de_backend_lobbies_desc ld = {0};
        ld.auth = s->auth;
        ld.tenancy = s->tc;
        /* The _ex hook gives the pool the lobby's content item and version (DENG-1094). */
        ld.assign_host_ex = de_session_pool_assign_host_ex;
        ld.assign_host_ex_user = s->pool;
        ld.connect_key = connect;
        ld.session_address = s->address;
        if (c->host_id) {
            ld.session_address_fn = sh_address;
            ld.session_address_user = s;
        }
        r = de_backend_lobbies_create(s->srv, &ld, &s->lobbies);
    }
    memset(connect, 0, sizeof connect); /* the lobbies and the transport copied it */
    if (r == DE_OK) {
        de_backend_leaderboards_desc bd = {0};
        bd.tenancy = s->tc;
        r = de_backend_leaderboards_create(s->srv, &bd, &s->boards);
    }
    if (r == DE_OK) {
        de_backend_matches_desc md = {0};
        md.tenancy = s->tc;
        r = de_backend_matches_create(s->srv, &md, &s->matches);
    }
    if (r == DE_OK) {
        const de_backend_route_desc h = {.method = DE_BACKEND_GET,
                                         .scope = DE_BACKEND_SCOPE_PUBLIC,
                                         .pattern = "_session_health",
                                         .handler = session_health_handler,
                                         .user = s,
                                         .name = "session_health"};
        r = de_backend_server_add_route(s->srv, &h);
    }
    if (r == DE_OK)
        r = de_backend_tenancy_load(s->tc);
    if (r == DE_OK)
        r = check_tenants(s);
    if (r == DE_OK && c->host_id) {
        r = de_backend_db_migrate(de_backend_server_db(s->srv), "session_hosts", sh_migrations,
                                  (u32)(sizeof sh_migrations / sizeof sh_migrations[0]));
        s->hosts_ready = r == DE_OK;
        if (r == DE_OK)
            sh_beat(s);
    }
    if (r == DE_OK)
        de_session_pool_set_backend(s->pool, s->lobbies, s->boards);
    for (u32 i = 0; r == DE_OK && i < c->tenant_count; ++i) {
        const de_session_service_tenant *t = &c->tenants[i];
        de_session_pool_tenant_desc td = {0};
        td.tenant = t->id;
        td.plugin = s->plugins[i];
        td.config = t->plugin_config[0] ? t->plugin_config : NULL;
        td.config_size = (u32)strlen(t->plugin_config);
        td.content_version = t->content_version;
        td.pool_size = t->pool_size;
        td.sessions_per_worker = t->sessions_per_worker;
        td.max_seats = t->max_seats;
        td.grace_ms = t->grace_ms;
        td.grace_policy = t->grace_policy;
        td.bot_level = t->bot_level;
        td.leaderboard = t->leaderboard[0] ? t->leaderboard : NULL;
        r = de_session_pool_add_tenant(s->pool, &td);
    }
    if (r == DE_OK)
        r = de_backend_server_listen(s->srv);
    return r;
}

de_result de_session_service_create(const de_session_service_config *cfg,
                                    de_session_service **out) {
    if (!cfg || !out || cfg->tenant_count == 0 ||
        cfg->tenant_count > DE_SESSION_SERVICE_TENANTS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_service_create: bad arguments");
    *out = NULL;
    const de_allocator *a = de_heap_allocator();
    de_session_service *s =
        (de_session_service *)DE_ALLOC(a, sizeof *s, DE_ALIGNOF(de_session_service), DE_MEM_NET);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_session_service_create: out of memory");
    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    /* Unique per run, so a restarted service never overwrites the logs of the last run. */
    /* With several hosts the id keeps their logs apart in a shared log_dir (DENG-1106). */
    if (cfg->host_id)
        snprintf(s->log_prefix, sizeof s->log_prefix, "s%lldh%u", (long long)time(NULL),
                 (unsigned)cfg->host_id);
    else
        snprintf(s->log_prefix, sizeof s->log_prefix, "s%lld", (long long)time(NULL));
    const de_result r = build(s);
    if (r != DE_OK) {
        const de_error *last = de_error_last();
        de_error saved;
        if (last)
            saved = *last;
        de_session_service_destroy(s);
        if (!last)
            return r;
        return de_error_set_(saved.result, saved.file, saved.line, saved.function, "%s",
                             saved.message);
    }
    s->last_ns = de_time_now_ns();
    *out = s;
    return DE_OK;
}

de_result de_session_service_tick(de_session_service *s, u32 timeout_ms) {
    if (!s)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_service_tick: NULL service");
    DE_TRY(de_backend_server_poll(s->srv, timeout_ms));
    de_session_udp_poll(s->udp);
    const u64 now = de_time_now_ns();
    s->carry_ns += now - s->last_ns;
    s->last_ns = now;
    const u64 ms = s->carry_ns / 1000000u;
    s->carry_ns -= ms * 1000000u;
    de_session_pool_update(s->pool, ms > 0xffffffffu ? 0xffffffffu : (u32)ms);
    de_session_udp_poll(s->udp); /* send what the update queued */
    if (s->cfg.host_id && now - s->beat_ns >= SH_BEAT_NS) { /* DENG-1106 */
        s->beat_ns = now;
        sh_beat(s);
        sh_reap(s, false);
    }
    return DE_OK;
}

de_backend_server *de__session_service_server(de_session_service *s) {
    return s ? s->srv : NULL;
}

de_session_pool *de__session_service_pool(de_session_service *s) {
    return s ? s->pool : NULL;
}

u16 de_session_service_http_port(const de_session_service *s) {
    return s ? de_backend_server_port(s->srv) : 0;
}

u16 de_session_service_udp_port(const de_session_service *s) {
    return s ? de_session_udp_port(s->udp) : 0;
}

/* ---------- Run ---------- */

typedef struct sv_run {
    const de_session_service_config *cfg;
    de_session_service *svc;
} sv_run;

static de_result sv_start(void *user) {
    sv_run *r = (sv_run *)user;
    DE_TRY(de_session_service_create(r->cfg, &r->svc));
    printf("%s: http port %u, udp port %u\n", r->cfg->name,
           (unsigned)de_session_service_http_port(r->svc),
           (unsigned)de_session_service_udp_port(r->svc));
    fflush(stdout);
    return DE_OK;
}

static de_result sv_tick(void *user, u32 timeout_ms) {
    sv_run *r = (sv_run *)user;
    return de_session_service_tick(r->svc, timeout_ms);
}

static void sv_stop(void *user) {
    sv_run *r = (sv_run *)user;
    de_session_service_destroy(r->svc);
    r->svc = NULL;
}

de_result de_session_service_run(const de_session_service_config *cfg) {
    if (!cfg)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_service_run: NULL config");
    sv_run run = {cfg, NULL};
    de_backend_service_desc d = {0};
    d.name = cfg->name;
    d.start = sv_start;
    d.tick = sv_tick;
    d.stop = sv_stop;
    d.user = &run;
    d.tick_ms = cfg->tick_ms ? cfg->tick_ms : 5;
    return de_backend_service_run(&d);
}
