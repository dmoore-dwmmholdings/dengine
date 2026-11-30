/* session_pool.c: online mode, session hosts as a per-tenant pool behind de_backend (DENG-1087,
 * Disegno DBE-R16).
 *
 * Each tenant has `pool_size` workers, one ONLINE de_session_host each. The lobbies' assign_host
 * hook creates a lobby's session on the least loaded worker and records the lobby's accounts in
 * seat order (a "match"). A connection reaches the pool through the tenant's endpoint; its first
 * message must be a JOIN with a de_backend join ticket. The pool redeems the ticket, maps the
 * ticket's account to its seat, has the worker issue its own single-use ticket for that seat and
 * forwards a JOIN with it. From then on the connection's messages go to that worker unchanged.
 * Anything else disconnects the connection before anything is sent to it (DBE-R16.AC1).
 *
 * A worker's check_ticket refuses every ticket: only the pool admits connections. When a worker
 * reports a session, the pool submits the scores of a finished game to the tenant's leaderboard,
 * closes the lobby and calls on_result.
 *
 * Workers are in-process hosts today. Everything that crosses the pool/worker line is a message
 * (connect, bytes, disconnect, issue-ticket, create, close, update, report), so a worker can move
 * into a sandboxed child process later (DENG-1093) without changing the public API. */
#include "backend_internal.h"

#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include <stdio.h>
#include <string.h>

#define MSG_JOIN 1u
#define JOIN_TIMEOUT_DEFAULT_MS 120000u
#define SESSIONS_PER_WORKER_DEFAULT 256u

typedef struct sp_tenant sp_tenant;

typedef struct sp_worker {
    de_session_pool *pool;
    sp_tenant *tenant;
    u32 index;
    de_session_host *host;
    de_session_log_files *logs;
} sp_worker;

/* One lobby's session. `accounts` is in session seat order (the assign_host order). */
typedef struct sp_match {
    i64 lobby_id;
    u32 worker;
    u32 session_id;
    u32 seats;
    bool joined;
    u32 age_ms;
    i64 accounts[DE_SESSION_SEATS_MAX];
} sp_match;

struct sp_tenant {
    de_session_pool *pool;
    char *name;
    const de_session_plugin *plugin;
    void *config;
    u32 config_size;
    char *content_version;
    char *leaderboard;
    u32 sessions_per_worker;
    u32 worker_count;
    sp_worker *workers;
    sp_match *matches;
    u32 match_count;
    u32 match_cap;
    u32 results;
};

typedef struct sp_conn {
    u64 conn;
    sp_tenant *tenant;
    u32 worker;
    bool routed;
} sp_conn;

struct de_session_pool {
    const de_allocator *alloc;
    de_session_pool_desc desc; /* log_dir and log_prefix point at the copies below */
    char *log_dir;
    char *log_prefix;
    sp_tenant **tenants;
    u32 tenant_count;
    u32 tenant_cap;
    sp_conn *conns;
    u32 conn_count;
    u32 conn_cap;
    de_log_category log_cat;
};

/* ---------- helpers ---------- */

static bool grow(const de_allocator *a, void **ptr, u32 *cap, u32 need, size_t elem) {
    if (need <= *cap)
        return true;
    u32 n = *cap ? *cap : 8u;
    while (n < need)
        n *= 2u;
    void *p = DE_REALLOC(a, *ptr, (size_t)*cap * elem, (size_t)n * elem, 16, DE_MEM_NET);
    if (!p)
        return false;
    *ptr = p;
    *cap = n;
    return true;
}

static char *dup_str(const de_allocator *a, const char *s) {
    size_t n = strlen(s) + 1u;
    char *d = (char *)DE_ALLOC(a, n, 1, DE_MEM_NET);
    if (d)
        memcpy(d, s, n);
    return d;
}

static void free_str(const de_allocator *a, char *s) {
    if (s)
        DE_FREE(a, s, strlen(s) + 1u);
}

/* Logs the thread's last error with `what` and clears it. */
static void warn_error(de_session_pool *p, const char *what, const char *tenant, i64 lobby_id) {
    const de_error *e = de_error_last();
    DE_WARN(p->log_cat, "%s (tenant %s, lobby %lld): %s", what, tenant, (long long)lobby_id,
            e ? e->message : "unknown error");
    de_error_clear();
}

static sp_tenant *find_tenant(const de_session_pool *p, const char *name) {
    if (!name)
        return NULL;
    for (u32 i = 0; i < p->tenant_count; ++i)
        if (strcmp(p->tenants[i]->name, name) == 0)
            return p->tenants[i];
    return NULL;
}

static sp_conn *find_conn(de_session_pool *p, u64 conn) {
    for (u32 i = 0; i < p->conn_count; ++i)
        if (p->conns[i].conn == conn)
            return &p->conns[i];
    return NULL;
}

static void remove_conn(de_session_pool *p, u64 conn) {
    for (u32 i = 0; i < p->conn_count; ++i) {
        if (p->conns[i].conn == conn) {
            p->conns[i] = p->conns[--p->conn_count];
            return;
        }
    }
}

static sp_match *find_match_lobby(sp_tenant *t, i64 lobby_id) {
    for (u32 i = 0; i < t->match_count; ++i)
        if (t->matches[i].lobby_id == lobby_id)
            return &t->matches[i];
    return NULL;
}

/* Disconnects a connection the pool has not handed to a worker. */
static void kick(de_session_pool *p, u64 conn) {
    remove_conn(p, conn);
    p->desc.transport.disconnect(p->desc.transport.user, conn);
}

/* ---------- worker side: transport, tickets, reports ---------- */

static de_result worker_send(void *user, u64 conn, const void *data, u32 size) {
    de_session_pool *p = (de_session_pool *)user;
    return p->desc.transport.send(p->desc.transport.user, conn, data, size);
}

/* A worker closed a connection (kick, session end): forget its route first. */
static void worker_disconnect(void *user, u64 conn) {
    de_session_pool *p = (de_session_pool *)user;
    kick(p, conn);
}

/* Only the pool admits connections, always with a worker-issued ticket. */
static de_result worker_check_ticket(void *user, const u8 *ticket, u32 size,
                                     de_session_ticket_info *out) {
    (void)user;
    (void)ticket;
    (void)size;
    (void)out;
    return DE_ERR_NOT_FOUND;
}

static void worker_report(void *user, const de_session_report *rep) {
    sp_worker *w = (sp_worker *)user;
    sp_tenant *t = w->tenant;
    de_session_pool *p = w->pool;
    u32 at = t->match_count;
    for (u32 i = 0; i < t->match_count; ++i) {
        if (t->matches[i].worker == w->index && t->matches[i].session_id == rep->session_id) {
            at = i;
            break;
        }
    }
    if (at == t->match_count)
        return; /* a session the pool did not create */
    sp_match m = t->matches[at];
    t->matches[at] = t->matches[--t->match_count];

    u32 submitted = 0;
    if (rep->reason == DE_SESSION_END_FINISHED && t->leaderboard && p->desc.leaderboards &&
        rep->scores) {
        const u32 n = rep->seats < m.seats ? rep->seats : m.seats;
        for (u32 s = 0; s < n; ++s) {
            if (de_backend_leaderboards_submit(p->desc.leaderboards, t->name, t->leaderboard, 0,
                                               m.accounts[s], rep->scores[s]) == DE_OK)
                ++submitted;
            else
                warn_error(p, "leaderboard submit failed", t->name, m.lobby_id);
        }
    }
    if (p->desc.lobbies &&
        de_backend_lobbies_close(p->desc.lobbies, t->name, m.lobby_id) != DE_OK)
        warn_error(p, "lobby close failed", t->name, m.lobby_id);
    ++t->results;
    DE_INFO(p->log_cat, "session %u of lobby %lld (tenant %s, worker %u) ended: reason %d",
            rep->session_id, (long long)m.lobby_id, t->name, w->index, (int)rep->reason);
    if (p->desc.on_result) {
        de_session_pool_result r = {.tenant = t->name,
                                    .lobby_id = m.lobby_id,
                                    .worker = w->index,
                                    .accounts = m.accounts,
                                    .report = rep,
                                    .scores_submitted = submitted};
        p->desc.on_result(p->desc.on_result_user, &r);
    }
}

/* ---------- the tenant endpoint ---------- */

static de_result ep_connect(void *user, u64 conn) {
    sp_tenant *t = (sp_tenant *)user;
    de_session_pool *p = t->pool;
    if (!conn)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "connection id 0");
    if (find_conn(p, conn))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "connection %llu is open",
                       (unsigned long long)conn);
    if (!grow(p->alloc, (void **)&p->conns, &p->conn_cap, p->conn_count + 1, sizeof(sp_conn)))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "connection");
    p->conns[p->conn_count++] = (sp_conn){.conn = conn, .tenant = t};
    return DE_OK;
}

/* The first message of a connection: JOIN with a de_backend join ticket. */
static void route_join(de_session_pool *p, sp_tenant *t, u64 conn, const u8 *m, u32 size) {
    if (size < 2 || m[0] != MSG_JOIN || m[1] == 0 || m[1] > DE_SESSION_TICKET_MAX ||
        size != 2u + m[1]) {
        kick(p, conn); /* nothing but a ticket before joining (DBE-R16.AC1) */
        return;
    }
    char text[DE_SESSION_TICKET_MAX + 1];
    memcpy(text, m + 2, m[1]);
    text[m[1]] = '\0';
    if (strlen(text) != m[1]) {
        kick(p, conn);
        return;
    }
    de_backend_join_ticket jt = {0};
    if (!p->desc.lobbies) {
        kick(p, conn);
        return;
    }
    if (de_backend_lobbies_redeem_ticket(p->desc.lobbies, t->name, text, &jt) != DE_OK) {
        de_error_clear();
        kick(p, conn);
        return;
    }
    sp_match *mt = find_match_lobby(t, jt.lobby_id);
    u32 seat = DE_SESSION_SEATS_MAX;
    if (mt) {
        for (u32 s = 0; s < mt->seats; ++s) {
            if (mt->accounts[s] == jt.account_id) {
                seat = s;
                break;
            }
        }
    }
    if (!mt || seat == DE_SESSION_SEATS_MAX) {
        DE_WARN(p->log_cat, "ticket for lobby %lld (tenant %s) has no pooled session",
                (long long)jt.lobby_id, t->name);
        kick(p, conn);
        return;
    }
    sp_worker *w = &t->workers[mt->worker];
    u8 join[2u + DE_SESSION_TICKET_BYTES];
    join[0] = (u8)MSG_JOIN;
    join[1] = (u8)DE_SESSION_TICKET_BYTES;
    if (de_session_issue_ticket(w->host, mt->session_id, seat, join + 2) != DE_OK ||
        de_session_host_on_connect(w->host, conn) != DE_OK) {
        warn_error(p, "worker refused the join", t->name, jt.lobby_id);
        kick(p, conn);
        return;
    }
    mt->joined = true;
    sp_conn *c = find_conn(p, conn);
    c->routed = true;
    c->worker = w->index;
    /* The worker may kick it (session ended meanwhile); worker_disconnect then drops the route. */
    de_session_host_on_message(w->host, conn, join, sizeof join);
}

static void ep_message(void *user, u64 conn, const void *data, u32 size) {
    sp_tenant *t = (sp_tenant *)user;
    de_session_pool *p = t->pool;
    sp_conn *c = find_conn(p, conn);
    if (!c || c->tenant != t)
        return;
    if (c->routed)
        de_session_host_on_message(t->workers[c->worker].host, conn, data, size);
    else if (!data || size == 0)
        kick(p, conn);
    else
        route_join(p, t, conn, (const u8 *)data, size);
}

static void ep_disconnect(void *user, u64 conn) {
    sp_tenant *t = (sp_tenant *)user;
    de_session_pool *p = t->pool;
    sp_conn *c = find_conn(p, conn);
    if (!c || c->tenant != t)
        return;
    const bool routed = c->routed;
    const u32 worker = c->worker;
    remove_conn(p, conn);
    if (routed)
        de_session_host_on_disconnect(t->workers[worker].host, conn);
}

/* ---------- pool ---------- */

de_result de_session_pool_create(const de_session_pool_desc *desc, de_session_pool **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL out");
    *out = NULL;
    if (!desc || !desc->transport.send || !desc->transport.disconnect)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "pool needs a transport");
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_pool *p = DE_NEW(a, de_session_pool, DE_MEM_NET);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "pool");
    memset(p, 0, sizeof *p);
    p->alloc = a;
    p->desc = *desc;
    p->desc.allocator = a;
    if (!p->desc.join_timeout_ms)
        p->desc.join_timeout_ms = JOIN_TIMEOUT_DEFAULT_MS;
    p->log_prefix = dup_str(a, desc->log_prefix ? desc->log_prefix : "pool");
    p->log_dir = desc->log_dir ? dup_str(a, desc->log_dir) : NULL;
    if (!p->log_prefix || (desc->log_dir && !p->log_dir)) {
        free_str(a, p->log_prefix);
        free_str(a, p->log_dir);
        DE_FREE(a, p, sizeof *p);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "pool");
    }
    p->desc.log_dir = p->log_dir;
    p->desc.log_prefix = p->log_prefix;
    p->log_cat = de_log_register_category("session_pool", DE_LOG_INFO);
    *out = p;
    return DE_OK;
}

void de_session_pool_set_backend(de_session_pool *p, struct de_backend_lobbies *lobbies,
                                 struct de_backend_leaderboards *leaderboards) {
    if (!p)
        return;
    p->desc.lobbies = lobbies;
    p->desc.leaderboards = leaderboards;
}

static void free_tenant(de_session_pool *p, sp_tenant *t) {
    const de_allocator *a = p->alloc;
    if (t->workers) {
        for (u32 k = 0; k < t->worker_count; ++k) {
            de_session_host_destroy(t->workers[k].host);
            de_session_log_files_destroy(t->workers[k].logs);
        }
        DE_FREE(a, t->workers, sizeof(sp_worker) * t->worker_count);
    }
    if (t->matches)
        DE_FREE(a, t->matches, sizeof(sp_match) * t->match_cap);
    if (t->config)
        DE_FREE(a, t->config, t->config_size);
    free_str(a, t->name);
    free_str(a, t->content_version);
    free_str(a, t->leaderboard);
    DE_FREE(a, t, sizeof *t);
}

void de_session_pool_destroy(de_session_pool *p) {
    if (!p)
        return;
    const de_allocator *a = p->alloc;
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        /* Each close reports, which removes the match. */
        while (t->match_count) {
            const sp_match *m = &t->matches[t->match_count - 1];
            const u32 before = t->match_count;
            de_session_close(t->workers[m->worker].host, m->session_id);
            if (t->match_count == before)
                --t->match_count; /* the worker no longer had it */
        }
    }
    while (p->conn_count)
        kick(p, p->conns[p->conn_count - 1].conn);
    for (u32 i = 0; i < p->tenant_count; ++i)
        free_tenant(p, p->tenants[i]);
    if (p->tenants)
        DE_FREE(a, p->tenants, sizeof(sp_tenant *) * p->tenant_cap);
    if (p->conns)
        DE_FREE(a, p->conns, sizeof(sp_conn) * p->conn_cap);
    free_str(a, p->log_dir);
    free_str(a, p->log_prefix);
    DE_FREE(a, p, sizeof *p);
}

static de_result start_worker(de_session_pool *p, sp_tenant *t, u32 k,
                              const de_session_pool_tenant_desc *td) {
    sp_worker *w = &t->workers[k];
    w->pool = p;
    w->tenant = t;
    w->index = k;
    de_session_log_fn log_fn = NULL;
    void *log_user = NULL;
    if (p->log_dir) {
        char prefix[256];
        const int n = snprintf(prefix, sizeof prefix, "%s-%s-w%u", p->log_prefix, t->name, k);
        if (n < 0 || (size_t)n >= sizeof prefix)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "log prefix too long for tenant %s", t->name);
        const de_session_log_files_desc ld = {
            .allocator = p->alloc, .dir = p->log_dir, .prefix = prefix};
        de_result r = de_session_log_files_create(&ld, &w->logs, &log_fn, &log_user);
        if (r != DE_OK)
            return r;
    }
    const de_session_host_desc hd = {
        .allocator = p->alloc,
        .mode = DE_SESSION_MODE_ONLINE,
        .transport = {.send = worker_send, .disconnect = worker_disconnect, .user = p},
        .check_ticket = worker_check_ticket,
        .check_ticket_user = w,
        .report = worker_report,
        .report_user = w,
        .max_seats = td->max_seats,
        .max_sessions = t->sessions_per_worker,
        .grace_ms = td->grace_ms,
        .log = log_fn,
        .log_user = log_user,
        .grace_policy = td->grace_policy,
        .bot_level = td->bot_level,
        .clock = p->desc.clock,
        .clock_user = p->desc.clock_user,
    };
    return de_session_host_create(&hd, &w->host);
}

de_result de_session_pool_add_tenant(de_session_pool *p, const de_session_pool_tenant_desc *td) {
    if (!p || !td || !td->tenant || !td->tenant[0] || !td->plugin)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "tenant pool needs a tenant and a plug-in");
    if (td->pool_size > DE_SESSION_POOL_WORKERS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "pool size %u over %u", td->pool_size,
                       DE_SESSION_POOL_WORKERS_MAX);
    if (td->config_size && !td->config)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "config size without config");
    if (find_tenant(p, td->tenant))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "tenant %s has a pool", td->tenant);
    const de_allocator *a = p->alloc;
    if (!grow(a, (void **)&p->tenants, &p->tenant_cap, p->tenant_count + 1, sizeof(sp_tenant *)))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "tenant");
    sp_tenant *t = DE_NEW(a, sp_tenant, DE_MEM_NET);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "tenant");
    memset(t, 0, sizeof *t);
    t->pool = p;
    t->plugin = td->plugin;
    t->sessions_per_worker = td->sessions_per_worker ? td->sessions_per_worker
                                                     : SESSIONS_PER_WORKER_DEFAULT;
    const u32 workers = td->pool_size ? td->pool_size : 1u;
    t->name = dup_str(a, td->tenant);
    t->content_version = dup_str(a, td->content_version ? td->content_version : "");
    t->leaderboard = td->leaderboard ? dup_str(a, td->leaderboard) : NULL;
    if (td->config_size) {
        t->config = DE_ALLOC(a, td->config_size, 16, DE_MEM_NET);
        if (t->config) {
            memcpy(t->config, td->config, td->config_size);
            t->config_size = td->config_size;
        }
    }
    t->workers = (sp_worker *)DE_ALLOC(a, sizeof(sp_worker) * workers, DE_ALIGNOF(sp_worker),
                                       DE_MEM_NET);
    if (!t->name || !t->content_version || (td->leaderboard && !t->leaderboard) ||
        (td->config_size && !t->config) || !t->workers) {
        free_tenant(p, t);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "tenant");
    }
    memset(t->workers, 0, sizeof(sp_worker) * workers);
    t->worker_count = workers;
    for (u32 k = 0; k < workers; ++k) {
        de_result r = start_worker(p, t, k, td);
        if (r != DE_OK) {
            free_tenant(p, t);
            return r;
        }
    }
    p->tenants[p->tenant_count++] = t;
    DE_INFO(p->log_cat, "tenant %s: %u workers, %u sessions each", t->name, workers,
            t->sessions_per_worker);
    return DE_OK;
}

i64 de_session_pool_assign_host(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count,
                                void *user) {
    de_session_pool *p = (de_session_pool *)user;
    if (!p)
        return 0;
    sp_tenant *t = find_tenant(p, tenant);
    if (!t)
        return p->desc.assign_host
                   ? p->desc.assign_host(tenant, lobby_id, accounts, count,
                                         p->desc.assign_host_user)
                   : 0;
    if (!accounts || count == 0 || count > DE_SESSION_SEATS_MAX) {
        DE_WARN(p->log_cat, "lobby %lld (tenant %s): %u seats cannot be pooled",
                (long long)lobby_id, t->name, count);
        return 0;
    }
    if (find_match_lobby(t, lobby_id))
        return 0; /* already running */
    u32 best = t->worker_count;
    u32 best_n = 0;
    for (u32 k = 0; k < t->worker_count; ++k) {
        const u32 n = de_session_host_count(t->workers[k].host);
        if (n < t->sessions_per_worker && (best == t->worker_count || n < best_n)) {
            best = k;
            best_n = n;
        }
    }
    if (best == t->worker_count) {
        DE_WARN(p->log_cat, "lobby %lld (tenant %s): every worker is full", (long long)lobby_id,
                t->name);
        return 0;
    }
    if (!grow(p->alloc, (void **)&t->matches, &t->match_cap, t->match_count + 1,
              sizeof(sp_match))) {
        DE_WARN(p->log_cat, "lobby %lld (tenant %s): out of memory", (long long)lobby_id, t->name);
        return 0;
    }
    const de_session_desc sd = {.plugin = t->plugin,
                                .seats = count,
                                .config = t->config,
                                .config_size = t->config_size,
                                .content_version = t->content_version};
    u32 sid = 0;
    if (de_session_create(t->workers[best].host, &sd, &sid) != DE_OK) {
        warn_error(p, "session create failed", t->name, lobby_id);
        return 0;
    }
    sp_match *m = &t->matches[t->match_count++];
    memset(m, 0, sizeof *m);
    m->lobby_id = lobby_id;
    m->worker = best;
    m->session_id = sid;
    m->seats = count;
    memcpy(m->accounts, accounts, sizeof(i64) * count);
    DE_INFO(p->log_cat, "lobby %lld (tenant %s): session %u on worker %u", (long long)lobby_id,
            t->name, sid, best);
    return 0;
}

de_result de_session_pool_endpoint(de_session_pool *p, const char *tenant,
                                   de_session_endpoint *out) {
    if (!p || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL pool or out");
    sp_tenant *t = find_tenant(p, tenant);
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no pool for tenant %s", tenant ? tenant : "(null)");
    *out = (de_session_endpoint){.on_connect = ep_connect,
                                 .on_message = ep_message,
                                 .on_disconnect = ep_disconnect,
                                 .user = t};
    return DE_OK;
}

void de_session_pool_update(de_session_pool *p, u32 dt_ms) {
    if (!p)
        return;
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        for (u32 k = 0; k < t->worker_count; ++k)
            de_session_host_update(t->workers[k].host, dt_ms);
        /* Backwards: a close reports, which swap-removes only the match being closed. */
        for (u32 j = t->match_count; j-- > 0;) {
            sp_match *m = &t->matches[j];
            if (m->joined)
                continue;
            m->age_ms = (m->age_ms > 0xffffffffu - dt_ms) ? 0xffffffffu : m->age_ms + dt_ms;
            if (m->age_ms <= p->desc.join_timeout_ms)
                continue;
            DE_INFO(p->log_cat, "lobby %lld (tenant %s): nobody joined, session closed",
                    (long long)m->lobby_id, t->name);
            const u32 before = t->match_count;
            de_session_close(t->workers[m->worker].host, m->session_id);
            if (t->match_count == before) /* the worker no longer had it */
                t->matches[j] = t->matches[--t->match_count];
        }
    }
}

de_result de_session_pool_get_stats(const de_session_pool *p, const char *tenant,
                                    de_session_pool_stats *out) {
    if (!p || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL pool or out");
    const sp_tenant *t = find_tenant(p, tenant);
    if (!t)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no pool for tenant %s", tenant ? tenant : "(null)");
    memset(out, 0, sizeof *out);
    out->workers = t->worker_count;
    out->results = t->results;
    out->idlest = 0xffffffffu;
    for (u32 k = 0; k < t->worker_count; ++k) {
        const u32 n = de_session_host_count(t->workers[k].host);
        out->sessions += n;
        if (n > out->busiest)
            out->busiest = n;
        if (n < out->idlest)
            out->idlest = n;
    }
    for (u32 i = 0; i < p->conn_count; ++i)
        if (p->conns[i].tenant == t)
            ++out->connections;
    return DE_OK;
}

de_result de_session_pool_find(const de_session_pool *p, const char *tenant, i64 lobby_id,
                               u32 *out_worker, u32 *out_session_id) {
    if (!p)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL pool");
    sp_tenant *t = find_tenant(p, tenant);
    sp_match *m = t ? find_match_lobby(t, lobby_id) : NULL;
    if (!m)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no pooled session for lobby %lld", (long long)lobby_id);
    if (out_worker)
        *out_worker = m->worker;
    if (out_session_id)
        *out_session_id = m->session_id;
    return DE_OK;
}
