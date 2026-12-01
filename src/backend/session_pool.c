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
 * Everything that crosses the pool/worker line is a message (create, admit, bytes, disconnect,
 * close, update; back: send, disconnect, report). With process isolation (the POSIX default,
 * DENG-1099, DBE-R17.AC3) each worker is a sandboxed child process (session_worker.c). A worker
 * call that finds its process dead or hung marks the pool for a reap; at the end of every public
 * entry point the pool reports each session of a dead worker as aborted (lobby closed, on_result
 * with worker_crashed), disconnects its clients and starts a new process for the worker. The
 * crashed worker's input logs stay where they are; the new process writes under a new prefix. */
#include "backend_internal.h"

#include <dengine/de_session.h>
#include <dengine/de_session_net.h>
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
    de_session_host *host;      /* in-process worker */
    de_session_log_files *logs; /* in-process worker */
    de__sw *proc;               /* worker process; dead ones wait for reap() */
    u32 generation;             /* restarts of this worker */
    bool down;                  /* reaped and not restarted yet */
} sp_worker;

/* One lobby's session. `accounts` is in session seat order (the assign_host order). */
typedef struct sp_match {
    i64 lobby_id;
    u32 worker;
    u32 session_id;
    u32 seats;
    i64 content_item; /* the lobby's content item, 0 = none (DENG-1095) */
    i64 content_version; /* its version, 0 when content_item is 0 (DENG-1094) */
    bool joined;
    u32 age_ms;
    i64 accounts[DE_SESSION_SEATS_MAX];
} sp_match;

struct sp_tenant {
    de_session_pool *pool;
    char *name;
    u64 token_user; /* de_backend_tenant_token_user(name): the connect token's user (DENG-1097) */
    const de_session_plugin *plugin;
    void *config;
    u32 config_size;
    char *content_version;
    char *leaderboard;
    de_session_pool_content_fn content;
    void *content_user;
    u32 sessions_per_worker;
    u32 worker_count;
    sp_worker *workers;
    sp_match *matches;
    u32 match_count;
    u32 match_cap;
    u32 results;
    u32 crashes;
    u32 restarts;
    u32 log_records; /* worker process log records forwarded to the log */
    u32 log_dropped; /* ... dropped by a rate limit or as malformed */
    /* host settings, kept for restarts */
    u32 max_seats;
    u32 grace_ms;
    de_session_grace_policy grace_policy;
    u32 bot_level;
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
    u32 *conn_map;      /* open addressing hash: conns index + 1 by connection id, 0 is empty */
    u32 conn_map_cap;   /* power of two, at least twice conn_cap */
    de_log_category log_cat;
    bool processes;  /* workers are child processes */
    bool reap_due;   /* a worker process died */
    bool reaping;
    bool destroying;
    de__session_pool_redeem_fn test_redeem;
    void *test_redeem_user;
    bool test_seeded;
    u8 test_seed[DE_SESSION_SEED_BYTES];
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

/* Connection ids are opaque to the pool, so lookup is a hash table over the `conns` array
 * (DENG-1109). The array keeps its order: remove_conn moves the last entry into the hole. */
static u32 conn_hash(u64 id, u32 mask) {
    id ^= id >> 33;
    id *= 0xFF51AFD7ED558CCDull;
    id ^= id >> 33;
    return (u32)id & mask;
}

static sp_conn *find_conn(de_session_pool *p, u64 conn) {
    if (!p->conn_map)
        return NULL;
    const u32 mask = p->conn_map_cap - 1u;
    for (u32 h = conn_hash(conn, mask); p->conn_map[h]; h = (h + 1u) & mask)
        if (p->conns[p->conn_map[h] - 1u].conn == conn)
            return &p->conns[p->conn_map[h] - 1u];
    return NULL;
}

static void conn_map_put(de_session_pool *p, u32 index) {
    const u32 mask = p->conn_map_cap - 1u;
    u32 h = conn_hash(p->conns[index].conn, mask);
    while (p->conn_map[h])
        h = (h + 1u) & mask;
    p->conn_map[h] = index + 1u;
}

/* Makes room for one more connection in the array and the table. */
static bool conn_reserve(de_session_pool *p) {
    if (!grow(p->alloc, (void **)&p->conns, &p->conn_cap, p->conn_count + 1, sizeof(sp_conn)))
        return false;
    if (p->conn_map_cap >= p->conn_cap * 2u)
        return true;
    u32 n = p->conn_cap * 2u;
    u32 *m = (u32 *)DE_ALLOC(p->alloc, sizeof(u32) * n, DE_ALIGNOF(u32), DE_MEM_NET);
    if (!m)
        return false;
    memset(m, 0, sizeof(u32) * n);
    if (p->conn_map)
        DE_FREE(p->alloc, p->conn_map, sizeof(u32) * p->conn_map_cap);
    p->conn_map = m;
    p->conn_map_cap = n;
    for (u32 i = 0; i < p->conn_count; ++i)
        conn_map_put(p, i);
    return true;
}

/* Clears the table entry at slot `h` and shifts later probes back, so no tombstones. */
static void conn_map_erase(de_session_pool *p, u32 h) {
    const u32 mask = p->conn_map_cap - 1u;
    u32 hole = h;
    for (u32 j = (h + 1u) & mask; p->conn_map[j]; j = (j + 1u) & mask) {
        const u32 home = conn_hash(p->conns[p->conn_map[j] - 1u].conn, mask);
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            p->conn_map[hole] = p->conn_map[j];
            hole = j;
        }
    }
    p->conn_map[hole] = 0;
}

static void remove_conn(de_session_pool *p, u64 conn) {
    if (!p->conn_map)
        return;
    const u32 mask = p->conn_map_cap - 1u;
    u32 h = conn_hash(conn, mask);
    while (p->conn_map[h] && p->conns[p->conn_map[h] - 1u].conn != conn)
        h = (h + 1u) & mask;
    if (!p->conn_map[h])
        return;
    const u32 index = p->conn_map[h] - 1u;
    conn_map_erase(p, h);
    const u32 last = --p->conn_count;
    if (index != last) {
        /* The last entry moves into the hole: repoint its table entry. */
        for (u32 k = conn_hash(p->conns[last].conn, mask);; k = (k + 1u) & mask) {
            if (p->conn_map[k] == last + 1u) {
                p->conn_map[k] = index + 1u;
                break;
            }
        }
        p->conns[index] = p->conns[last];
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


static i64 pool_now(const de_session_pool *p) {
    return p->desc.clock ? p->desc.clock(p->desc.clock_user) : 0;
}

/* ---------- worker side: transport, tickets, reports ---------- */

static de_result worker_send(void *user, u64 conn, const void *data, u32 size) {
    const de_session_pool *p = ((const sp_worker *)user)->pool;
    return p->desc.transport.send(p->desc.transport.user, conn, data, size);
}

/* A worker closed a connection (kick, session end): forget its route first. */
static void worker_disconnect(void *user, u64 conn) {
    de_session_pool *p = ((sp_worker *)user)->pool;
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

/* Sends a finished match back to de_backend (scores, lobby close) and to on_result, and removes
 * it. `at` indexes t->matches. */
static void finish_match(sp_tenant *t, u32 at, const de_session_report *rep, bool crashed) {
    de_session_pool *p = t->pool;
    sp_match m = t->matches[at];
    t->matches[at] = t->matches[--t->match_count];

    u32 submitted = 0;
    if (rep->reason == DE_SESSION_END_FINISHED && t->leaderboard && p->desc.leaderboards &&
        rep->scores) {
        const u32 n = rep->seats < m.seats ? rep->seats : m.seats;
        /* A per content board takes the lobby's item; any other board takes 0 (DENG-1095). */
        i64 item = 0;
        bool per_content = false;
        if (m.content_item > 0 &&
            de_backend_leaderboards_per_content(p->desc.leaderboards, t->name, t->leaderboard,
                                                &per_content) == DE_OK &&
            per_content)
            item = m.content_item;
        else
            de_error_clear();
        for (u32 s = 0; s < n; ++s) {
            if (de_backend_leaderboards_submit(p->desc.leaderboards, t->name, t->leaderboard, item,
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
    DE_INFO(p->log_cat, "session %u of lobby %lld (tenant %s, worker %u) ended: reason %d%s",
            rep->session_id, (long long)m.lobby_id, t->name, m.worker, (int)rep->reason,
            crashed ? " (worker crashed)" : "");
    if (p->desc.on_result) {
        de_session_pool_result r = {.tenant = t->name,
                                    .lobby_id = m.lobby_id,
                                    .worker = m.worker,
                                    .accounts = m.accounts,
                                    .report = rep,
                                    .scores_submitted = submitted,
                                    .worker_crashed = crashed,
                                    .content_item = m.content_item,
                                    .content_version = m.content_version};
        p->desc.on_result(p->desc.on_result_user, &r);
    }
}

static void worker_report(void *user, const de_session_report *rep) {
    sp_worker *w = (sp_worker *)user;
    sp_tenant *t = w->tenant;
    for (u32 i = 0; i < t->match_count; ++i) {
        if (t->matches[i].worker == w->index && t->matches[i].session_id == rep->session_id) {
            finish_match(t, i, rep, false);
            return;
        }
    }
    /* a session the pool did not create */
}

/* A log record from a worker process (DENG-1103): into the log with the tenant and the worker
 * index, at the child's level (a fatal one only as an error: it must not end this process). */
static void worker_log(void *user, const de__sw_log *rec) {
    sp_worker *w = (sp_worker *)user;
    sp_tenant *t = w->tenant;
    de_session_pool *p = w->pool;
    if (rec->dropped) {
        const u32 room = 0xffffffffu - t->log_dropped;
        t->log_dropped = rec->dropped > room ? 0xffffffffu : t->log_dropped + rec->dropped;
        DE_WARN(p->log_cat, "tenant %s worker %u: %u log records dropped", t->name, w->index,
                rec->dropped);
    }
    if (!rec->message_len)
        return;
    ++t->log_records;
    const de_log_level lvl = rec->level == DE_LOG_FATAL ? DE_LOG_ERROR : rec->level;
    DE_LOG(lvl, p->log_cat, "tenant %s worker %u: [%s] %s", t->name, w->index, rec->category,
           rec->message);
}

/* ---------- worker calls: in-process host or worker process ---------- */

static bool w_up(const sp_worker *w) {
    return w->host || de__sw_alive(w->proc);
}

/* A worker process call failed: if the process is gone, reap it at the end of the entry point. */
static de_result w_check(sp_worker *w, de_result r) {
    if (w->proc && !de__sw_alive(w->proc))
        w->pool->reap_due = true;
    return r;
}

static de_result w_create(sp_worker *w, u32 seats, const void *config, u32 config_size,
                          const char *content_version, u32 *out_id) {
    sp_tenant *t = w->tenant;
    de_session_pool *p = w->pool;
    if (w->host) {
        const de_session_desc sd = {.plugin = t->plugin,
                                    .seats = seats,
                                    .config = config ? config : t->config,
                                    .config_size = config ? config_size : t->config_size,
                                    .seed = p->test_seeded ? p->test_seed : NULL,
                                    .content_version =
                                        content_version ? content_version : t->content_version};
        return de_session_create(w->host, &sd, out_id);
    }
    if (!de__sw_alive(w->proc))
        return DE_FAIL(DE_ERR_IO, "worker %u is down", w->index);
    return w_check(w, de__sw_create(w->proc, seats, config, config_size, content_version,
                                          pool_now(p), out_id));
}

static de_result w_admit(sp_worker *w, u32 sid, u32 seat, u64 conn) {
    if (w->host) {
        u8 join[2u + DE_SESSION_TICKET_BYTES];
        join[0] = (u8)MSG_JOIN;
        join[1] = (u8)DE_SESSION_TICKET_BYTES;
        de_result r = de_session_issue_ticket(w->host, sid, seat, join + 2);
        if (r == DE_OK)
            r = de_session_host_on_connect(w->host, conn);
        if (r == DE_OK)
            de_session_host_on_message(w->host, conn, join, sizeof join);
        return r;
    }
    if (!de__sw_alive(w->proc))
        return DE_FAIL(DE_ERR_IO, "worker %u is down", w->index);
    return w_check(w, de__sw_admit(w->proc, sid, seat, conn, pool_now(w->pool)));
}

static void w_message(sp_worker *w, u64 conn, const void *data, u32 size) {
    if (w->host)
        de_session_host_on_message(w->host, conn, data, size);
    else if (de__sw_alive(w->proc))
        (void)w_check(w, de__sw_message(w->proc, conn, data, size, pool_now(w->pool)));
}

static void w_disconnect(sp_worker *w, u64 conn) {
    if (w->host)
        de_session_host_on_disconnect(w->host, conn);
    else if (de__sw_alive(w->proc))
        (void)w_check(w, de__sw_disconnect(w->proc, conn, pool_now(w->pool)));
}

static void w_close(sp_worker *w, u32 sid) {
    if (w->host)
        de_session_close(w->host, sid);
    else if (de__sw_alive(w->proc))
        (void)w_check(w, de__sw_close(w->proc, sid, pool_now(w->pool)));
}

static void w_update(sp_worker *w, u32 dt_ms) {
    if (w->host)
        de_session_host_update(w->host, dt_ms);
    else if (de__sw_alive(w->proc))
        (void)w_check(w, de__sw_update(w->proc, dt_ms, pool_now(w->pool)));
}

/* Pipeline (DENG-1102): takes the replies and events of the requests written to worker process
 * `w` without waiting. */
static void w_sync(sp_worker *w) {
    if (w->proc)
        (void)w_check(w, de__sw_sync(w->proc));
}

/* Sessions the pool placed on worker k. */
static u32 w_count(const sp_tenant *t, u32 k) {
    u32 n = 0;
    for (u32 i = 0; i < t->match_count; ++i)
        if (t->matches[i].worker == k)
            ++n;
    return n;
}

static de_result start_worker(de_session_pool *p, sp_tenant *t, u32 k);
static bool create_match(de_session_pool *p, sp_tenant *t, i64 lobby_id, const i64 *accounts,
                         u32 count, i64 item, i64 item_version);

/* Ends every session of a dead worker as aborted, disconnects its clients and restarts it. Runs
 * at the end of the public entry points, never inside a worker call. */
static void reap(de_session_pool *p) {
    if (!p->reap_due || p->reaping)
        return;
    p->reaping = true;
    p->reap_due = false;
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        for (u32 k = 0; k < t->worker_count; ++k) {
            sp_worker *w = &t->workers[k];
            if (w->proc && !de__sw_alive(w->proc)) {
                const int sig = de__sw_signal(w->proc);
                const int code = de__sw_exit_code(w->proc);
                de__sw_free(w->proc);
                w->proc = NULL;
                w->down = true;
                ++t->crashes;
                u32 aborted = 0;
                for (u32 j = t->match_count; j-- > 0;) {
                    if (j >= t->match_count || t->matches[j].worker != k)
                        continue;
                    const de_session_report rep = {.session_id = t->matches[j].session_id,
                                                   .reason = DE_SESSION_END_ABORTED,
                                                   .seats = t->matches[j].seats};
                    finish_match(t, j, &rep, true);
                    ++aborted;
                }
                for (u32 c = p->conn_count; c-- > 0;) {
                    if (c >= p->conn_count)
                        continue;
                    const sp_conn *cn = &p->conns[c];
                    if (cn->tenant == t && cn->routed && cn->worker == k)
                        kick(p, cn->conn);
                }
                DE_WARN(p->log_cat,
                        "worker %u of tenant %s died (signal %d, exit code %d): %u sessions "
                        "aborted, input logs kept",
                        k, t->name, sig, code, aborted);
            }
            if (w->down && !p->destroying) {
                ++w->generation;
                if (start_worker(p, t, k) == DE_OK) {
                    w->down = false;
                    ++t->restarts;
                    DE_INFO(p->log_cat, "worker %u of tenant %s restarted (generation %u)", k,
                            t->name, w->generation);
                } else {
                    warn_error(p, "worker restart failed", t->name, 0);
                    p->reap_due = true; /* try again at the next update */
                }
            }
        }
    }
    p->reaping = false;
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
    if (!conn_reserve(p))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "connection");
    p->conns[p->conn_count] = (sp_conn){.conn = conn, .tenant = t};
    conn_map_put(p, p->conn_count++);
    return DE_OK;
}

static de_result redeem(de_session_pool *p, sp_tenant *t, const char *text, i64 *lobby,
                        i64 *account) {
    if (p->test_redeem)
        return p->test_redeem(p->test_redeem_user, t->name, text, lobby, account);
    if (!p->desc.lobbies)
        return DE_ERR_NOT_FOUND;
    de_backend_join_ticket jt = {0};
    de_result r = de_backend_lobbies_redeem_ticket(p->desc.lobbies, t->name, text, &jt);
    *lobby = jt.lobby_id;
    *account = jt.account_id;
    return r;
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
    i64 lobby_id = 0, account_id = 0;
    if (redeem(p, t, text, &lobby_id, &account_id) != DE_OK) {
        de_error_clear();
        kick(p, conn);
        return;
    }
    /* A connection that came with a connect token is that token's player: a ticket of another
     * account is refused (DENG-1097). The ticket is used up either way. */
    const u64 peer = p->desc.transport.peer_id
                         ? p->desc.transport.peer_id(p->desc.transport.user, conn)
                         : 0u;
    if (peer != 0u && peer != (u64)account_id) {
        DE_WARN(p->log_cat, "join to lobby %lld (tenant %s) with another player's ticket",
                (long long)lobby_id, t->name);
        kick(p, conn);
        return;
    }
    sp_match *mt = find_match_lobby(t, lobby_id);
    if (!mt && p->desc.adopt) {
        /* Several session host processes (DENG-1106): a lobby placed on this host by another
         * one gets its session when its first player joins here. */
        de_session_pool_lobby lob;
        memset(&lob, 0, sizeof lob);
        if (p->desc.adopt(t->name, lobby_id, p->desc.adopt_user, &lob) && lob.count > 0 &&
            lob.count <= DE_SESSION_SEATS_MAX &&
            create_match(p, t, lobby_id, lob.accounts, lob.count,
                         lob.content_item > 0 ? lob.content_item : 0,
                         lob.content_item > 0 ? lob.content_version : 0))
            mt = find_match_lobby(t, lobby_id);
        if (!find_conn(p, conn))
            return; /* reaped meanwhile */
    }
    u32 seat = DE_SESSION_SEATS_MAX;
    if (mt) {
        for (u32 s = 0; s < mt->seats; ++s) {
            if (mt->accounts[s] == account_id) {
                seat = s;
                break;
            }
        }
    }
    if (!mt || seat == DE_SESSION_SEATS_MAX) {
        DE_WARN(p->log_cat, "ticket for lobby %lld (tenant %s) has no pooled session",
                (long long)lobby_id, t->name);
        kick(p, conn);
        return;
    }
    sp_worker *w = &t->workers[mt->worker];
    const u32 sid = mt->session_id;
    /* Route first: the worker's WELCOME and views go out during the admit, and the worker may
     * kick the connection (session ended meanwhile), which worker_disconnect handles. The admit
     * can also end the match (a report), so look it up again afterwards. */
    sp_conn *c = find_conn(p, conn);
    c->routed = true;
    c->worker = w->index;
    if (w_admit(w, sid, seat, conn) != DE_OK) {
        warn_error(p, "worker refused the join", t->name, lobby_id);
        c = find_conn(p, conn);
        if (c) {
            c->routed = false;
            kick(p, conn);
        }
        return;
    }
    mt = find_match_lobby(t, lobby_id);
    if (mt)
        mt->joined = true;
}

static void ep_message(void *user, u64 conn, const void *data, u32 size) {
    sp_tenant *t = (sp_tenant *)user;
    de_session_pool *p = t->pool;
    sp_conn *c = find_conn(p, conn);
    if (!c || c->tenant != t)
        return;
    if (c->routed)
        w_message(&t->workers[c->worker], conn, data, size);
    else if (!data || size == 0)
        kick(p, conn);
    else
        route_join(p, t, conn, (const u8 *)data, size);
    reap(p);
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
        w_disconnect(&t->workers[worker], conn);
    reap(p);
}

/* ---------- pool ---------- */

de_result de_session_pool_create(const de_session_pool_desc *desc, de_session_pool **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL out");
    *out = NULL;
    if (!desc || !desc->transport.send || !desc->transport.disconnect)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "pool needs a transport");
    /* On Windows a worker process is this executable started again: it needs
     * de_session_pool_worker_main() in main() (DENG-1101). Without it DEFAULT runs the sessions
     * here and PROCESS is refused, rather than every worker start timing out. */
    if (desc->isolation == DE_SESSION_POOL_ISOLATION_PROCESS && !de__sw_available())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "worker processes on Windows need "
                                           "de_session_pool_worker_main() at the start of main()");
    const bool processes =
        desc->isolation != DE_SESSION_POOL_ISOLATION_IN_PROCESS && de__sw_available();
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_pool *p = DE_NEW(a, de_session_pool, DE_MEM_NET);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "pool");
    memset(p, 0, sizeof *p);
    p->alloc = a;
    p->desc = *desc;
    p->desc.allocator = a;
    p->processes = processes;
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

void de__session_pool_set_test_hooks(de_session_pool *p, de__session_pool_redeem_fn redeem_fn,
                                     void *redeem_user, const u8 *seed) {
    if (!p)
        return;
    p->test_redeem = redeem_fn;
    p->test_redeem_user = redeem_user;
    p->test_seeded = seed != NULL;
    if (seed)
        memcpy(p->test_seed, seed, sizeof p->test_seed);
}

void de_session_pool_set_backend(de_session_pool *p, struct de_backend_lobbies *lobbies,
                                 struct de_backend_leaderboards *leaderboards) {
    if (!p)
        return;
    p->desc.lobbies = lobbies;
    p->desc.leaderboards = leaderboards;
}

static void stop_worker(sp_worker *w) {
    if (w->proc) {
        de__sw_stop(w->proc);
        w->proc = NULL;
    }
    de_session_host_destroy(w->host);
    w->host = NULL;
    de_session_log_files_destroy(w->logs);
    w->logs = NULL;
}

static void free_tenant(de_session_pool *p, sp_tenant *t) {
    const de_allocator *a = p->alloc;
    if (t->workers) {
        for (u32 k = 0; k < t->worker_count; ++k)
            stop_worker(&t->workers[k]);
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
    p->destroying = true;
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        /* Each close reports, which removes the match; a dead worker's are reaped as aborted. */
        while (t->match_count) {
            const sp_match *m = &t->matches[t->match_count - 1];
            const u32 before = t->match_count;
            w_close(&t->workers[m->worker], m->session_id);
            p->reap_due = true; /* aborts what a dead worker still holds */
            reap(p);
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
    if (p->conn_map)
        DE_FREE(a, p->conn_map, sizeof(u32) * p->conn_map_cap);
    free_str(a, p->log_dir);
    free_str(a, p->log_prefix);
    DE_FREE(a, p, sizeof *p);
}

static de_result start_worker(de_session_pool *p, sp_tenant *t, u32 k) {
    sp_worker *w = &t->workers[k];
    w->pool = p;
    w->tenant = t;
    w->index = k;
    char prefix[256] = "";
    if (p->log_dir) {
        const int n = w->generation
                          ? snprintf(prefix, sizeof prefix, "%s-%s-w%ur%u", p->log_prefix,
                                     t->name, k, w->generation)
                          : snprintf(prefix, sizeof prefix, "%s-%s-w%u", p->log_prefix, t->name,
                                     k);
        if (n < 0 || (size_t)n >= sizeof prefix)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "log prefix too long for tenant %s", t->name);
    }
    const de_session_host_desc hd = {
        .allocator = p->alloc,
        .mode = DE_SESSION_MODE_ONLINE,
        .transport = {.send = worker_send, .disconnect = worker_disconnect, .user = w},
        .check_ticket = worker_check_ticket,
        .check_ticket_user = w,
        .report = worker_report,
        .report_user = w,
        .max_seats = t->max_seats,
        .max_sessions = t->sessions_per_worker,
        .grace_ms = t->grace_ms,
        .grace_policy = t->grace_policy,
        .bot_level = t->bot_level,
        .clock = p->desc.clock,
        .clock_user = p->desc.clock_user,
    };
    if (p->processes) {
        const de__sw_desc sd = {
            .alloc = p->alloc,
            .host = hd,
            .session = {.plugin = t->plugin,
                        .config = t->config,
                        .config_size = t->config_size,
                        .seed = p->test_seeded ? p->test_seed : NULL,
                        .content_version = t->content_version},
            .log_dir = p->log_dir,
            .log_prefix = prefix,
            .forward_log = true,
            .forward_clock = p->desc.clock != NULL,
            .timeout_ms = p->desc.worker_timeout_ms,
            .pipeline = p->desc.pipeline,
            /* a log file per session, plus stdio and the socket */
            .max_files = t->sessions_per_worker + 32u,
        };
        const de__sw_events ev = {.send = worker_send,
                                  .disconnect = worker_disconnect,
                                  .report = worker_report,
                                  .log = worker_log,
                                  .user = w};
        return de__sw_start(&sd, &ev, &w->proc);
    }
    de_session_host_desc ihd = hd;
    if (p->log_dir) {
        const de_session_log_files_desc ld = {
            .allocator = p->alloc, .dir = p->log_dir, .prefix = prefix};
        de_result r = de_session_log_files_create(&ld, &w->logs, &ihd.log, &ihd.log_user);
        if (r != DE_OK)
            return r;
    }
    return de_session_host_create(&ihd, &w->host);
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
    const u64 token_user = de_backend_tenant_token_user(td->tenant);
    for (u32 i = 0; i < p->tenant_count; ++i)
        if (p->tenants[i]->token_user == token_user) /* 64-bit hash collision: never in practice */
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, "tenants %s and %s have one token value",
                           p->tenants[i]->name, td->tenant);
    const de_allocator *a = p->alloc;
    if (!grow(a, (void **)&p->tenants, &p->tenant_cap, p->tenant_count + 1, sizeof(sp_tenant *)))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "tenant");
    sp_tenant *t = DE_NEW(a, sp_tenant, DE_MEM_NET);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "tenant");
    memset(t, 0, sizeof *t);
    t->pool = p;
    t->token_user = token_user;
    t->plugin = td->plugin;
    t->sessions_per_worker = td->sessions_per_worker ? td->sessions_per_worker
                                                     : SESSIONS_PER_WORKER_DEFAULT;
    t->max_seats = td->max_seats;
    t->grace_ms = td->grace_ms;
    t->grace_policy = td->grace_policy;
    t->bot_level = td->bot_level;
    const u32 workers = td->pool_size ? td->pool_size : 1u;
    t->name = dup_str(a, td->tenant);
    t->content_version = dup_str(a, td->content_version ? td->content_version : "");
    t->leaderboard = td->leaderboard ? dup_str(a, td->leaderboard) : NULL;
    t->content = td->content;
    t->content_user = td->content_user;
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
        de_result r = start_worker(p, t, k);
        if (r != DE_OK) {
            free_tenant(p, t);
            return r;
        }
    }
    p->tenants[p->tenant_count++] = t;
    DE_INFO(p->log_cat, "tenant %s: %u workers (%s), %u sessions each", t->name, workers,
            p->processes ? "processes" : "in process", t->sessions_per_worker);
    return DE_OK;
}

i64 de_session_pool_assign_host(const char *tenant, i64 lobby_id, const i64 *accounts, u32 count,
                                void *user) {
    return de_session_pool_assign_host_ex(tenant, lobby_id, accounts, count, NULL, user);
}

i64 de_session_pool_assign_host_ex(const char *tenant, i64 lobby_id, const i64 *accounts,
                                   u32 count, const de_backend_lobby_content *content,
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
    /* Several session host processes (DENG-1106): another host may run this lobby. It creates the
     * session when the first player joins there (desc.adopt). */
    if (p->desc.place && !p->desc.place(tenant, lobby_id, p->desc.place_user)) {
        DE_INFO(p->log_cat, "lobby %lld (tenant %s): placed on another session host",
                (long long)lobby_id, t->name);
        return 0;
    }
    const i64 item = content && content->item > 0 ? content->item : 0;
    (void)create_match(p, t, lobby_id, accounts, count, item, item ? content->version : 0);
    return 0;
}

/* Creates a lobby's session on the tenant's least loaded worker. False (logged) when it cannot. */
static bool create_match(de_session_pool *p, sp_tenant *t, i64 lobby_id, const i64 *accounts,
                         u32 count, i64 item, i64 item_version) {
    u32 best = t->worker_count;
    u32 best_n = 0;
    for (u32 k = 0; k < t->worker_count; ++k) {
        if (!w_up(&t->workers[k]))
            continue;
        const u32 n = w_count(t, k);
        if (n < t->sessions_per_worker && (best == t->worker_count || n < best_n)) {
            best = k;
            best_n = n;
        }
    }
    if (best == t->worker_count) {
        DE_WARN(p->log_cat, "lobby %lld (tenant %s): every worker is full", (long long)lobby_id,
                t->name);
        return false;
    }
    if (!grow(p->alloc, (void **)&t->matches, &t->match_cap, t->match_count + 1,
              sizeof(sp_match))) {
        DE_WARN(p->log_cat, "lobby %lld (tenant %s): out of memory", (long long)lobby_id, t->name);
        return false;
    }
    /* The lobby's content picks the session's config and log header version (DENG-1095). */
    de_session_pool_content sc = {0};
    char version[256];
    if (item && t->content && t->content(t->name, item, item_version, t->content_user, &sc)) {
        if (sc.content_version) {
            const size_t n = strlen(sc.content_version);
            if (n > 255u) {
                DE_WARN(p->log_cat, "lobby %lld (tenant %s): content version too long",
                        (long long)lobby_id, t->name);
                return false;
            }
            memcpy(version, sc.content_version, n + 1u);
            sc.content_version = version;
        }
        if (sc.config && !sc.config_size)
            sc.config = NULL;
    } else {
        sc = (de_session_pool_content){0};
    }
    u32 sid = 0;
    if (w_create(&t->workers[best], count, sc.config, sc.config_size, sc.content_version,
                 &sid) != DE_OK) {
        warn_error(p, "session create failed", t->name, lobby_id);
        reap(p);
        return false;
    }
    sp_match *m = &t->matches[t->match_count++];
    memset(m, 0, sizeof *m);
    m->lobby_id = lobby_id;
    m->worker = best;
    m->session_id = sid;
    m->seats = count;
    m->content_item = item;
    m->content_version = item ? item_version : 0;
    memcpy(m->accounts, accounts, sizeof(i64) * count);
    DE_INFO(p->log_cat, "lobby %lld (tenant %s): session %u on worker %u", (long long)lobby_id,
            t->name, sid, best);
    reap(p);
    return true;
}

bool de_session_pool_route(void *pool, const de_session_udp_peer *peer, de_session_endpoint *out) {
    const de_session_pool *p = (const de_session_pool *)pool;
    if (!p || !peer || !out || peer->client_id == 0u || peer->token_user == 0u)
        return false; /* a direct connect names no tenant */
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        if (t->token_user == peer->token_user) {
            *out = (de_session_endpoint){.on_connect = ep_connect,
                                         .on_message = ep_message,
                                         .on_disconnect = ep_disconnect,
                                         .user = t};
            return true;
        }
    }
    return false;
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
    /* Pipeline (DENG-1102): every worker process gets its update first and they run in parallel;
     * then the pool takes their replies in tenant and worker order, so results, forwarded log
     * records and client bytes come in the same order every run. */
    const bool pipe = p->desc.pipeline;
    if (pipe)
        for (u32 i = 0; i < p->tenant_count; ++i)
            for (u32 k = 0; k < p->tenants[i]->worker_count; ++k)
                if (p->tenants[i]->workers[k].proc)
                    w_update(&p->tenants[i]->workers[k], dt_ms);
    for (u32 i = 0; i < p->tenant_count; ++i) {
        sp_tenant *t = p->tenants[i];
        for (u32 k = 0; k < t->worker_count; ++k) {
            if (pipe && t->workers[k].proc)
                w_sync(&t->workers[k]);
            else
                w_update(&t->workers[k], dt_ms);
        }
        /* Backwards: a close reports, which swap-removes only the match being closed. */
        for (u32 j = t->match_count; j-- > 0;) {
            if (j >= t->match_count)
                continue;
            sp_match *m = &t->matches[j];
            if (m->joined || !w_up(&t->workers[m->worker]))
                continue;
            m->age_ms = (m->age_ms > 0xffffffffu - dt_ms) ? 0xffffffffu : m->age_ms + dt_ms;
            if (m->age_ms <= p->desc.join_timeout_ms)
                continue;
            DE_INFO(p->log_cat, "lobby %lld (tenant %s): nobody joined, session closed",
                    (long long)m->lobby_id, t->name);
            const u32 before = t->match_count;
            const sp_worker *w = &t->workers[m->worker];
            w_close(&t->workers[m->worker], m->session_id);
            if (t->match_count == before && w_up(w)) /* the worker no longer had it */
                t->matches[j] = t->matches[--t->match_count];
        }
    }
    reap(p);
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
    out->crashes = t->crashes;
    out->restarts = t->restarts;
    out->log_records = t->log_records;
    out->log_dropped = t->log_dropped;
    out->idlest = 0xffffffffu;
    for (u32 k = 0; k < t->worker_count; ++k) {
        const u32 n = w_count(t, k);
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
