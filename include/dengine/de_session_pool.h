/* de_session_pool.h — online mode: session hosts as a per-tenant pool behind de_backend
 * (DENG-1087, Disegno DBE-R16).
 *
 * A pool runs the online session hosts of a deployment. Each tenant added to it gets `pool_size`
 * workers; a worker is one de_session_host (de_session.h) in ONLINE mode that serves up to
 * `sessions_per_worker` sessions of the tenant's plug-in. The pool is the bridge between the hosts
 * and de_backend:
 *
 *   start   de_session_pool_assign_host() is the lobbies' assign_host hook
 *           (de_backend_lobbies_desc). When a lobby of a pooled tenant starts, it creates the
 *           session on the least loaded worker, with one seat per seated player in lobby seat
 *           order, and returns 0 (the lobby record keeps the lobby host as session_host; online
 *           clients connect to the tenant's pool endpoint). Lobbies of other tenants go to the
 *           `assign_host` fallback in de_session_pool_desc.
 *   join    a transport delivers each tenant's connections to de_session_pool_endpoint(). A
 *           connection's first message must be a JOIN whose ticket is a de_backend join ticket
 *           (the 43-character base64url text from POST lobbies/{id}/ticket). The pool redeems it
 *           with de_backend_lobbies_redeem_ticket() (single use, 60 seconds), finds the session
 *           of the ticket's lobby and the seat of the ticket's account, and admits the connection
 *           to that worker with a host-issued ticket. Anything else disconnects it before any
 *           state is sent (DBE-R16.AC1).
 *   results when a session ends, its de_session_report goes back to de_backend: on FINISHED each
 *           seat's score is submitted to the tenant's leaderboard (if one is configured), the
 *           lobby is closed (de_backend_lobbies_close, which unpins its content version), and
 *           `on_result` receives the report with the tenant, the lobby and each seat's account
 *           (for match history and game-specific bookkeeping).
 *   timeout a session that nobody joined within `join_timeout_ms` is closed as aborted and
 *           reported like any other.
 *
 * Workers run in this process today. The worker boundary is drawn so that a worker can move into
 * a sandboxed child process without changing this API (crash isolation, DENG-1093): a worker only
 * receives connections, messages, host-issued tickets, session creation and update steps, and
 * only sends transport messages, disconnects, log records and reports.
 *
 * Threading: a pool, its workers and de_backend (lobbies, leaderboards) belong to one thread.
 *
 * This header is not part of dengine.h. */
#ifndef DE_SESSION_POOL_H
#define DE_SESSION_POOL_H
#include "de_base.h"
#include "de_session.h"
DE_EXTERN_C_BEGIN

struct de_allocator;             /* de_memory.h */
struct de_backend_lobbies;       /* de_backend.h */
struct de_backend_leaderboards;  /* de_backend.h */

/** Most workers one tenant may have. */
#define DE_SESSION_POOL_WORKERS_MAX 64u

typedef struct de_session_pool de_session_pool;

/** A finished pooled session, given to de_session_pool_desc.on_result. Pointers are valid during
 * the callback only. */
typedef struct de_session_pool_result {
    const char *tenant;
    i64 lobby_id;
    u32 worker;                       /**< index of the worker that ran it */
    const i64 *accounts;              /**< report->seats entries: each seat's account */
    const de_session_report *report;  /**< the host's report (scores, seed, hashes) */
    /** Scores submitted to the tenant's leaderboard (0 when not FINISHED or no board). */
    u32 scores_submitted;
} de_session_pool_result;

typedef void (*de_session_pool_result_fn)(void *user, const de_session_pool_result *result);

/** Same signature as de_backend_assign_host_fn (de_backend.h). */
typedef i64 (*de_session_pool_assign_fn)(const char *tenant, i64 lobby_id, const i64 *accounts,
                                         u32 count, void *user);

/** de_session_pool_create() settings. */
typedef struct de_session_pool_desc {
    const struct de_allocator *allocator;        /**< NULL = de_heap_allocator() */
    /** Ticket redeem and lobby close. NULL = set with de_session_pool_set_backend() (the lobbies
     * take the pool as their assign_host user, so one of the two is made first). Until it is set,
     * every JOIN is refused. */
    struct de_backend_lobbies *lobbies;
    struct de_backend_leaderboards *leaderboards;/**< NULL = scores are not submitted */
    de_session_transport transport;              /**< required: shared by every worker */
    /** Input logs (DBE-R20): each worker writes `<log_dir>/<log_prefix>-<tenant>-w<k>-<id>.delog`.
     * NULL = no logs (tests and dev mode only). The directory must exist. */
    const char *log_dir;
    /** Unique per pool run (for example the start time). NULL = "pool". */
    const char *log_prefix;
    de_session_pool_result_fn on_result;         /**< NULL = none */
    void *on_result_user;
    /** Lobbies of tenants without a pool go here. NULL = the lobby host. */
    de_session_pool_assign_fn assign_host;
    void *assign_host_user;
    /** A session nobody joined is closed as aborted after this. 0 = 120000 ms. */
    u32 join_timeout_ms;
    /** Log timestamps for every worker. NULL = the system clock. */
    de_session_clock_fn clock;
    void *clock_user;
} de_session_pool_desc;

/** A tenant's pool settings (tenant config). */
typedef struct de_session_pool_tenant_desc {
    const char *tenant;               /**< required: the de_backend tenant id */
    const de_session_plugin *plugin;  /**< required: the tenant's game; outlives the pool */
    const void *config;               /**< passed to create() for every session; copied */
    u32 config_size;
    const char *content_version;      /**< recorded in each log header; NULL = "" */
    /** Workers (host processes) for this tenant: the per-tenant pool size. 0 = 1, at most
     * DE_SESSION_POOL_WORKERS_MAX. */
    u32 pool_size;
    /** Sessions one worker runs at once. 0 = 256. */
    u32 sessions_per_worker;
    /** Seat cap (Playfoil: 12). 0 = DE_SESSION_SEATS_MAX. */
    u32 max_seats;
    u32 grace_ms;                          /**< reconnect grace; 0 = 120000 */
    de_session_grace_policy grace_policy;  /**< DBE-R21 */
    u32 bot_level;
    /** Leaderboard that receives each seat's score of a finished session. NULL = none. */
    const char *leaderboard;
} de_session_pool_tenant_desc;

/** Pool status for a tenant, for tools and tests. */
typedef struct de_session_pool_stats {
    u32 workers;
    u32 sessions;     /**< running sessions across the workers */
    u32 busiest;      /**< sessions on the busiest worker */
    u32 idlest;       /**< sessions on the idlest worker */
    u32 connections;  /**< open connections, joined or not */
    u32 results;      /**< sessions reported since the tenant was added */
} de_session_pool_stats;

/**
 * Creates an empty pool.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (no transport) or DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_session_pool_create(const de_session_pool_desc *desc, de_session_pool **out);

/** Sets the lobbies and leaderboards after de_backend_lobbies_create() (whose assign_host_user is
 * the pool). Call it before the transport delivers connections. */
DE_API void de_session_pool_set_backend(de_session_pool *p, struct de_backend_lobbies *lobbies,
                                        struct de_backend_leaderboards *leaderboards);

/** Closes every session as aborted (reported), then frees the workers and the pool. Destroy the
 * pool before de_backend's lobbies and leaderboards. NULL is ignored. */
DE_API void de_session_pool_destroy(de_session_pool *p);

/**
 * Adds a tenant and starts its workers.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (missing tenant or plug-in, pool size over the limit),
 *         DE_ERR_ALREADY_EXISTS (the tenant has a pool), the log sink's error or
 *         DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_session_pool_add_tenant(de_session_pool *p,
                                            const de_session_pool_tenant_desc *desc);

/**
 * The lobbies' assign_host hook: pass it as de_backend_lobbies_desc.assign_host with the pool as
 * assign_host_user. Creates the lobby's session on the tenant's least loaded worker. A session
 * that cannot be created (every worker full, seat count outside the plug-in's range) is logged;
 * the lobby still starts, and its tickets are then refused at join.
 */
DE_API i64 de_session_pool_assign_host(const char *tenant, i64 lobby_id, const i64 *accounts,
                                       u32 count, void *user);

/**
 * The endpoint a transport delivers `tenant`'s connections to (de_session_loopback_bind_endpoint,
 * the network transport of DENG-1086). Connection ids are unique across the pool.
 * @return DE_OK or DE_ERR_NOT_FOUND (no pool for the tenant).
 */
DE_API de_result de_session_pool_endpoint(de_session_pool *p, const char *tenant,
                                          de_session_endpoint *out);

/** Advances every worker by `dt_ms` (de_session_host_update) and closes sessions past the join
 * timeout. A headless pool calls it once per loop iteration. */
DE_API void de_session_pool_update(de_session_pool *p, u32 dt_ms);

/** DE_ERR_NOT_FOUND when the tenant has no pool. */
DE_API de_result de_session_pool_get_stats(const de_session_pool *p, const char *tenant,
                                           de_session_pool_stats *out);

/** Where a lobby's session runs. DE_ERR_NOT_FOUND when it does not (yet, or any more). */
DE_API de_result de_session_pool_find(const de_session_pool *p, const char *tenant, i64 lobby_id,
                                      u32 *out_worker, u32 *out_session_id);

DE_EXTERN_C_END
#endif
