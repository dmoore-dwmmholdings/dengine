/* de_session_service.h — the headless session host service, `de-session-host` (DENG-1089,
 * Disegno DBE-R16).
 *
 * The session host (de_session.h) and the online pool (de_session_pool.h) are libraries. This
 * header composes them into one process that an operator runs as a service:
 *
 *   config   a TOML file (de_session_service_config_parse) names the deployment database, the
 *            keys, the HTTP and UDP addresses, and one [[tenant]] table per game: the plug-in path,
 *            the caps (pool size, sessions per worker, seats) and the reconnect grace settings.
 *            An unknown key, a missing required key or a value out of range is refused with
 *            "<file>:<line>: <key>: <why>".
 *   start    opens de_backend on the database (auth, tenancy, lobbies with connect tokens,
 *            leaderboards) with the health routes on, loads each tenant's plug-in with
 *            de_session_plugin_load(), and starts a de_session_pool with one encrypted UDP socket
 *            (de_session_net.h) in front of every tenant (de_session_pool_route). Each tenant must
 *            already exist in the database (de_backend_tenancy_apply).
 *   loop     one tick polls the HTTP server and the UDP transport, then advances the pool by the
 *            elapsed time (de_session_pool_update, which runs de_session_host_update on every
 *            worker).
 *   hosts    host_id = 0 (the default) runs one session host. host_id > 0 runs one of several
 *            hosts on the same database (DENG-1106, DBE-R16): each host writes its row (id,
 *            public_address, capacity) to the `session_host` table and refreshes it every second.
 *            A lobby start places the session on the live host with the fewest lobbies and
 *            records the choice in `session_host_lobby`; the ticket's session_address is that
 *            host's public_address. The chosen host creates the session when the first client
 *            joins. Tickets are redeemed through the shared database, so any host can redeem
 *            any ticket. A public_address that ends in ":0" means the bound UDP port.
 *   health   GET /v1/_health (the database, DBE-R46) and GET /v1/_session_health: 200 with each
 *            tenant's pool counters, or 503 `unavailable` when a tenant has no running worker.
 *   stop     de_session_service_run() uses de_backend_service_run(): SIGTERM or SIGINT on POSIX,
 *            the service control manager or Ctrl+C on Windows. The pool closes every session as
 *            aborted (reported, lobbies closed), then the transport, the backend and the plug-ins
 *            are freed.
 *
 * Config file (defaults shown; `#` comments allowed):
 *
 *   name = "de_session_host"         # service name, [A-Za-z0-9_.-]{1,64}
 *   database = "/srv/de/backend.db"  # required: the deployment database (shared with de_backend)
 *   signing_key_file = "..."         # required, or signing_key_store: the access-token key
 *   signing_key_store = "..."        #   (32 to 64 bytes; read, never printed)
 *   key_id = "k1"
 *   connect_key_file = "..."         # required: the 32-byte UDP server key (lobbies connect_key)
 *   http_bind = "127.0.0.1"          # health and lobby routes; the proxy is the front door
 *   http_port = 0                    # 0 = an ephemeral port
 *   udp_bind = "127.0.0.1:0"         # the session socket
 *   public_address = "..."           # required: what clients connect to (`host:port`)
 *   max_connections = 1024           # UDP connections, at most DE_SESSION_UDP_CONNECTIONS_MAX
 *   log_dir = "..."                  # required: input logs (DBE-R20); the directory must exist
 *   isolation = "default"            # "default", "process" or "in_process"
 *   join_timeout_ms = 120000
 *   worker_timeout_ms = 10000
 *   pipeline = false                 # DENG-1122: pool pipeline (process isolation only; refused
 *                                    # with isolation = "in_process")
 *   tick_ms = 5                      # longest wait in one loop iteration, 1 to 100
 *   host_id = 0                      # DENG-1106 (DBE-R16): 0 = a single session host; 1 to
 *                                    # 65535 = one of several hosts on the same database
 *
 *   [[tenant]]                       # 1 to DE_SESSION_SERVICE_TENANTS_MAX tables
 *   id = "playfoil"                  # required: the de_backend tenant id
 *   plugin = "/srv/de/pf_rules.so"   # required: the plug-in shared library
 *   plugin_config = ""               # bytes passed to the plug-in's create()
 *   content_version = ""
 *   pool_size = 1                    # workers, 1 to DE_SESSION_POOL_WORKERS_MAX
 *   sessions_per_worker = 256        # 1 to 65536
 *   max_seats = 0                    # 0 = DE_SESSION_SEATS_MAX
 *   grace_ms = 120000                # reconnect grace (DBE-R21), 1000 to 3600000
 *   grace_policy = "end"             # "end" or "bot"
 *   bot_level = 0
 *   leaderboard = ""                 # "" = scores are not submitted
 *
 * Threading: a service belongs to one thread. Run one service per process.
 *
 * This header is not part of dengine.h. */
#ifndef DE_SESSION_SERVICE_H
#define DE_SESSION_SERVICE_H
#include "de_base.h"
#include "de_session.h"
#include "de_session_pool.h"
DE_EXTERN_C_BEGIN

/** Most [[tenant]] tables in one config. */
#define DE_SESSION_SERVICE_TENANTS_MAX 16u
/** Longest path in a config, in bytes. */
#define DE_SESSION_SERVICE_PATH_MAX 1024u
/** Largest config file, in bytes. */
#define DE_SESSION_SERVICE_CONFIG_MAX (64u * 1024u)
/** Longest plugin_config, in bytes. */
#define DE_SESSION_SERVICE_PLUGIN_CONFIG_MAX 4096u

/** One [[tenant]] table. Empty strings mean "not set". */
typedef struct de_session_service_tenant {
    char id[33];
    char plugin[DE_SESSION_SERVICE_PATH_MAX + 1];
    char plugin_config[DE_SESSION_SERVICE_PLUGIN_CONFIG_MAX + 1];
    char content_version[256];
    char leaderboard[65];
    u32 pool_size;
    u32 sessions_per_worker;
    u32 max_seats;
    u32 grace_ms;
    de_session_grace_policy grace_policy;
    u32 bot_level;
} de_session_service_tenant;

/** A parsed config file, defaults filled in. Empty strings mean "not set". */
typedef struct de_session_service_config {
    char name[65];
    char database[DE_SESSION_SERVICE_PATH_MAX + 1];
    char signing_key_file[DE_SESSION_SERVICE_PATH_MAX + 1];
    char signing_key_store[129];
    char key_id[65];
    char connect_key_file[DE_SESSION_SERVICE_PATH_MAX + 1];
    char http_bind[64];
    u16 http_port;
    char udp_bind[72];
    char public_address[72];
    u32 max_connections;
    char log_dir[DE_SESSION_SERVICE_PATH_MAX + 1];
    de_session_pool_isolation isolation;
    u32 join_timeout_ms;
    u32 worker_timeout_ms;
    bool pipeline; /**< de_session_pool_desc.pipeline (DENG-1102); false = off */
    u32 tick_ms;
    u32 tenant_count;
    de_session_service_tenant tenants[DE_SESSION_SERVICE_TENANTS_MAX];
    u32 host_id; /**< DENG-1106: 0 = single host (the default); else this host's id */
} de_session_service_config;

/**
 * Parses and checks a config text. `source` names the file in errors (NULL = "config").
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `out`, a text over DE_SESSION_SERVICE_CONFIG_MAX)
 *         or DE_ERR_PARSE (bad TOML, an unknown key, a missing required key, a wrong type or a
 *         value out of range; the message names the line and the key). `*out` is zeroed on
 *         failure.
 */
DE_API de_result de_session_service_config_parse(const char *text, size_t len, const char *source,
                                                 de_session_service_config *out);

/** Reads the file at `path` and parses it. DE_ERR_NOT_FOUND when it cannot be opened,
 * DE_ERR_IO when it cannot be read, else as de_session_service_config_parse(). */
DE_API de_result de_session_service_config_load(const char *path, de_session_service_config *out);

typedef struct de_session_service de_session_service;

/**
 * Starts everything the config names (see the header comment) and listens.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, bad keys); DE_ERR_NOT_FOUND (a tenant
 *         that is not in the database, a plug-in file or key file that is missing); the errors of
 *         de_backend_server_create, de_session_plugin_load (DE_ERR_VERSION_MISMATCH, ...),
 *         de_session_udp_create (DE_ERR_UNSUPPORTED without the net module) and
 *         de_session_pool_create. Nothing is left running on failure.
 */
DE_API de_result de_session_service_create(const de_session_service_config *cfg,
                                           de_session_service **out);
/** Closes every session (reported as aborted), then frees. NULL is ignored. */
DE_API void de_session_service_destroy(de_session_service *s);
/** One loop iteration: waits up to `timeout_ms` for HTTP traffic, polls UDP, updates the pool. */
DE_API de_result de_session_service_tick(de_session_service *s, u32 timeout_ms);
/** The bound HTTP port. */
DE_API u16 de_session_service_http_port(const de_session_service *s);
/** The bound UDP port. */
DE_API u16 de_session_service_udp_port(const de_session_service *s);

/**
 * Runs the service until SIGTERM or SIGINT (POSIX) or a service stop (Windows), with
 * de_backend_service_run(). Prints "<name>: http port N, udp port M" to stdout once it listens.
 * @return DE_OK after a clean stop, else the start or tick error.
 */
DE_API de_result de_session_service_run(const de_session_service_config *cfg);

DE_EXTERN_C_END
#endif
