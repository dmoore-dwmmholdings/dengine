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
 *           state is sent (DBE-R16.AC1). Over UDP (de_session_net.h), one socket serves every
 *           tenant: de_session_pool_route() picks the tenant from the connection's connect token,
 *           which the lobbies issue with each join ticket (DENG-1097).
 *   results when a session ends, its de_session_report goes back to de_backend: on FINISHED each
 *           seat's score is submitted to the tenant's leaderboard (if one is configured), the
 *           lobby is closed (de_backend_lobbies_close, which unpins its content version), and
 *           `on_result` receives the report with the tenant, the lobby and each seat's account
 *           (for match history and game-specific bookkeeping).
 *   timeout a session that nobody joined within `join_timeout_ms` is closed as aborted and
 *           reported like any other.
 *   hosts   several session host processes may share one deployment database (DENG-1106): the
 *           `place` hook decides, when a lobby starts, whether this pool runs it; a pool whose
 *           `adopt` hook claims a lobby creates its session when the first player joins (the
 *           join ticket is redeemed from the shared database). de_session_service.h does this
 *           with host_id.
 *
 *   crash   each worker runs in its own sandboxed child process (DENG-1099, DBE-R17.AC3) where
 *           the platform has them (POSIX; see de_session_pool_isolation). A worker only receives
 *           connections, messages, host-issued tickets, session creation and update steps, and
 *           only sends transport messages, disconnects and reports; it writes its own input logs.
 *           When a worker dies (a plug-in crash) or does not answer within `worker_timeout_ms`
 *           (it is killed), only its sessions end: each is reported as ABORTED with
 *           de_session_pool_result.worker_crashed set, its lobby is closed, its clients are
 *           disconnected, its input log is kept (no END record), and the worker is restarted.
 *           Sessions on other workers and the pool's process go on.
 *
 * The child process gets the plug-in, the tenant config and the pool settings as they are when it
 * is started (fork); it closes every inherited file descriptor but its socket and stdio, makes no
 * core files and caps its open files. Start the pool's tenants before the process starts other
 * threads where possible.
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
struct de_backend_lobby_content;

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
    /** The worker process died or hung: report->reason is DE_SESSION_END_ABORTED, report->actions
     * is 0, and scores, seed, commitment and final_state_hash are NULL (the input log has the
     * actions). */
    bool worker_crashed;
    /** The lobby's content item and version (de_session_pool_assign_host_ex); both 0 when the
     * lobby had no content (DENG-1094). */
    i64 content_item;
    i64 content_version;
} de_session_pool_result;

typedef void (*de_session_pool_result_fn)(void *user, const de_session_pool_result *result);

/** Same signature as de_backend_assign_host_fn (de_backend.h). */
typedef i64 (*de_session_pool_assign_fn)(const char *tenant, i64 lobby_id, const i64 *accounts,
                                         u32 count, void *user);

/** A lobby content's session settings (DENG-1095), filled by de_session_pool_content_fn. All fields
 * are optional: NULL config means the tenant's config, NULL content_version the tenant's. The
 * pointers need to stay valid during the call only (the pool copies them). */
typedef struct de_session_pool_content {
    const void *config; /**< passed to the plug-in's create() for this lobby's session */
    u32 config_size;
    const char *content_version; /**< recorded in the session's log header (at most 255 bytes) */
} de_session_pool_content;

/** Maps a lobby's content (`item` > 0 and its `version`) to its session settings. Return false to
 * use the tenant's config and content_version. Called while the lobby starts (inside the
 * assign_host hook): it must be quick and must not call back into the backend. */
typedef bool (*de_session_pool_content_fn)(const char *tenant, i64 item, i64 version, void *user,
                                           de_session_pool_content *out);

/** Several session host processes (DENG-1106). Called when a lobby of a pooled tenant starts,
 * before its session is made: true = this pool creates the session now, false = another session
 * host process runs it (that host creates it when the first player joins, see
 * de_session_pool_adopt_fn). Called inside the assign_host hook: it must be quick and must not
 * call back into the lobbies. */
typedef bool (*de_session_pool_place_fn)(const char *tenant, i64 lobby_id, void *user);

/** A started lobby's session inputs, filled by de_session_pool_adopt_fn (DENG-1106). */
typedef struct de_session_pool_lobby {
    i64 accounts[DE_SESSION_SEATS_MAX]; /**< seated accounts in seat order (the assign_host order) */
    u32 count;                          /**< 1 to DE_SESSION_SEATS_MAX */
    i64 content_item;                   /**< 0 = no content */
    i64 content_version;
} de_session_pool_lobby;

/** Several session host processes (DENG-1106). A JOIN's backend ticket (already redeemed) names a
 * lobby this pool has no session for. Return true and fill `out` when this host runs the lobby:
 * the pool creates the session on the least loaded worker and admits the connection. false = the
 * connection is refused, as without the hook. */
typedef bool (*de_session_pool_adopt_fn)(const char *tenant, i64 lobby_id, void *user,
                                         de_session_pool_lobby *out);

/** Where workers run. */
typedef enum de_session_pool_isolation {
    /** PROCESS where the process can start workers (POSIX; Windows once
     * de_session_pool_worker_main() ran), IN_PROCESS elsewhere. */
    DE_SESSION_POOL_ISOLATION_DEFAULT = 0,
    /** Each worker in a sandboxed child process: a crash ends only its worker's sessions. POSIX:
     * fork(). Windows: this executable started again, in a job object that kills it with the pool
     * (DENG-1101). de_session_pool_create() returns DE_ERR_UNSUPPORTED where the process cannot
     * start workers. */
    DE_SESSION_POOL_ISOLATION_PROCESS = 1,
    /** Workers in the pool's process: a crash takes the pool down (tools, debugging). */
    DE_SESSION_POOL_ISOLATION_IN_PROCESS = 2
} de_session_pool_isolation;

/** de_session_pool_create() settings. */
typedef struct de_session_pool_desc {
    const struct de_allocator *allocator;        /**< NULL = de_heap_allocator() */
    /** Ticket redeem and lobby close. NULL = set with de_session_pool_set_backend() (the lobbies
     * take the pool as their assign_host user, so one of the two is made first). Until it is set,
     * every JOIN is refused. */
    struct de_backend_lobbies *lobbies;
    struct de_backend_leaderboards *leaderboards;/**< NULL = scores are not submitted */
    de_session_transport transport;              /**< required: shared by every worker */
    /** Input logs (DBE-R20): each worker writes `<log_dir>/<log_prefix>-<tenant>-w<k>-<id>.delog`;
     * a worker restarted for the n-th time writes `...-w<k>r<n>-<id>.delog`, so a crashed
     * worker's logs are never overwritten. NULL = no logs (tests and dev mode only). The
     * directory must exist. */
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
    /** Log timestamps for every worker. NULL = the system clock. Worker processes read it in the
     * pool's process at each call. */
    de_session_clock_fn clock;
    void *clock_user;
    de_session_pool_isolation isolation;
    /** A worker process that does not answer a call within this is killed and handled as
     * crashed (a hung plug-in). 0 = 10000 ms. */
    u32 worker_timeout_ms;
    /** PROCESS isolation only (DENG-1102): write messages, disconnects and updates to the worker
     * processes without waiting for each answer, so the workers run in parallel. The pool takes
     * the answers at the next update (or create, admit or close), in worker order, so results,
     * log records, input logs and client bytes are the same as without it. Replies to clients
     * then go out at that point, not during the message call. Creates, admits and closes still
     * wait. false = one round trip per call (the default). Ignored by IN_PROCESS workers. */
    bool pipeline;
    /** Optional, additive (DENG-1106): several session host processes on one deployment database
     * (de_session_service.h host_id). NULL = every lobby of a pooled tenant runs in this pool
     * (one host, the default). */
    de_session_pool_place_fn place;
    void *place_user;
    /** Optional, additive (DENG-1106): creates the session of a lobby another host placed here
     * when its first player joins. NULL = a ticket for a lobby without a session is refused. */
    de_session_pool_adopt_fn adopt;
    void *adopt_user;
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
    /** Optional (DENG-1095): the session settings of a lobby with a content item. NULL = every
     * session uses `config` and `content_version`. A lobby without content always does. */
    de_session_pool_content_fn content;
    void *content_user;
} de_session_pool_tenant_desc;

/** Pool status for a tenant, for tools and tests. */
typedef struct de_session_pool_stats {
    u32 workers;
    u32 sessions;     /**< running sessions across the workers */
    u32 busiest;      /**< sessions on the busiest worker */
    u32 idlest;       /**< sessions on the idlest worker */
    u32 connections;  /**< open connections, joined or not */
    u32 results;      /**< sessions reported since the tenant was added */
    u32 crashes;      /**< workers that died or hung since the tenant was added */
    u32 restarts;     /**< workers restarted after a crash */
    u32 log_records;  /**< log records of worker processes forwarded to the log (DENG-1103) */
    u32 log_dropped;  /**< worker process log records dropped: rate limit or malformed frame */
} de_session_pool_stats;

/**
 * Worker process entry (DENG-1101). Call it first in main(), before anything else runs:
 *
 *     int code;
 *     if (de_session_pool_worker_main(&code))
 *         return code;
 *
 * On Windows a worker process is the pool's own executable started again with a worker argument;
 * in that process this runs the worker and does not return, except with true and `*out_exit_code`
 * when the worker cannot start. In any other process it returns false and marks the process as
 * able to start workers (without the call, Windows pools run their sessions in process). On POSIX
 * (fork) it always returns false.
 */
DE_API bool de_session_pool_worker_main(int *out_exit_code);

/**
 * Creates an empty pool.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (no transport), DE_ERR_UNSUPPORTED (PROCESS isolation
 *         where the process cannot start workers: on Windows without de_session_pool_worker_main())
 *         or DE_ERR_OUT_OF_MEMORY.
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
 * The same with the lobby's content (de_backend_lobbies_desc.assign_host_ex, DENG-1095): pass it
 * with the pool as assign_host_ex_user. A lobby with content item > 0 gets the session settings
 * of the tenant's `content` callback (config and log header content_version), and its scores go
 * to the leaderboard with that item when the board is per content item. A lobby without content
 * behaves as with de_session_pool_assign_host(). `content` may be NULL (no content).
 */
DE_API i64 de_session_pool_assign_host_ex(const char *tenant, i64 lobby_id, const i64 *accounts,
                                          u32 count, const struct de_backend_lobby_content *content,
                                          void *user);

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

struct de_session_udp_peer; /* de_session_net.h */

/**
 * A de_session_udp_route_fn (de_session_udp_desc.route, with the pool as route_user) for one UDP
 * socket in front of every tenant of the pool (DENG-1097). It delivers a connection to the
 * tenant whose de_backend_tenant_token_user() value is the connect token's user, the value the
 * lobbies put in the tokens they issue (de_backend_lobbies_desc.connect_key). A direct connect
 * (no token) or a token for a tenant without a pool is refused. Set require_connect_token with the
 * lobbies' connect_key as server_key. The pool then also refuses a JOIN whose backend ticket is
 * for another account than the token's (de_session_transport.peer_id).
 */
DE_API bool de_session_pool_route(void *pool, const struct de_session_udp_peer *peer,
                                  de_session_endpoint *out);

/** Advances every worker by `dt_ms` (de_session_host_update), closes sessions past the join
 * timeout and restarts workers that could not be restarted at once after a crash. A headless
 * pool calls it once per loop iteration. */
DE_API void de_session_pool_update(de_session_pool *p, u32 dt_ms);

/** DE_ERR_NOT_FOUND when the tenant has no pool. */
DE_API de_result de_session_pool_get_stats(const de_session_pool *p, const char *tenant,
                                           de_session_pool_stats *out);

/** Where a lobby's session runs. DE_ERR_NOT_FOUND when it does not (yet, or any more). */
DE_API de_result de_session_pool_find(const de_session_pool *p, const char *tenant, i64 lobby_id,
                                      u32 *out_worker, u32 *out_session_id);

DE_EXTERN_C_END
#endif
