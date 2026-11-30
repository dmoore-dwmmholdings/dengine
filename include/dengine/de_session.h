/* de_session.h — the generic session host and the game plug-in ABI (DENG-942, Disegno DBE-R16,
 * DBE-R17).
 *
 * The session host is DEngine's headless, authoritative server for turn-based and tick-based
 * games. It owns seats, join tickets, the seed and reconnects; it knows no game rules. A game
 * supplies a plug-in: a table of C functions (de_session_plugin_api) that creates, changes,
 * filters and snapshots the game state. The host keeps the state opaque and sends a client only
 * the bytes the plug-in's view function returns for that client's seat.
 *
 * The same host library runs in three ways:
 *   - online: a server process behind de_backend loads each tenant's plug-in as a shared library
 *     (de_session_plugin_load);
 *   - LAN host: a device runs the host in-process, with the plug-in linked statically
 *     (de_session_plugin_from_entry), and issues its own join tickets (de_session_issue_ticket);
 *   - tests and dev mode: in-process, over the loopback transport below.
 *
 * Transport. The host does not own sockets. A transport calls de_session_host_on_connect(),
 * _on_message() and _on_disconnect() for its connections, and the host sends through the
 * transport's de_session_transport callbacks. Every message is one reliable, ordered datagram.
 * de_session_loopback is the in-process transport (tests, dev mode, the LAN host's own player).
 *
 * Wire protocol (version DE_SESSION_PROTOCOL_VERSION; integers little-endian):
 *   client -> host
 *     JOIN    u8 type=1, u8 ticket_len (1..DE_SESSION_TICKET_MAX), ticket bytes
 *     ACTION  u8 type=2, u32 client_seq, action bytes (at most DE_SESSION_ACTION_MAX)
 *   host -> client
 *     WELCOME u8 type=0x81, u8 protocol, u16 seat, u16 seats, u32 session_id
 *     VIEW    u8 type=0x82, u32 state_version, view bytes (exactly what view() returned)
 *     REJECT  u8 type=0x83, u32 client_seq, u32 reason (de_session_reject), u32 game_reason
 *     END     u8 type=0x84, u32 reason (de_session_end_reason), u16 seats, i32 score[seats]
 * A connection's first message must be a valid JOIN. Anything else (no ticket, a used, expired or
 * unknown ticket, a malformed message) disconnects it before any state is sent (DBE-R16.AC1).
 *
 * Threading: a host, its sessions and a loopback transport belong to one thread. Plug-in calls run
 * on that thread. Nothing here allocates per message except view buffers that grow to the largest
 * view seen.
 *
 * Deferred to DENG-953: the seed commitment and reveal, the input log and replay, turn timers with
 * default_action, bot hand-over and crash isolation in a sandboxed worker. The ABI already carries
 * their functions, so plug-ins built against v1.0 keep working.
 *
 * This header is not part of dengine.h. */
#ifndef DE_SESSION_H
#define DE_SESSION_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/* ---------- Plug-in ABI (DBE-R17) ---------- */

/** ABI version of de_session_plugin_api. A plug-in with another major version is refused. A
 * plug-in with a lower minor version loads; fields added by later minors are then absent. */
#define DE_SESSION_PLUGIN_ABI_MAJOR 1u
#define DE_SESSION_PLUGIN_ABI_MINOR 0u

/** The symbol a plug-in shared library exports: a de_session_plugin_entry_fn. */
#define DE_SESSION_PLUGIN_ENTRY_SYMBOL "de_session_plugin_entry"

/** Marks the entry point for export from a plug-in shared library. */
#if defined(_WIN32)
#define DE_SESSION_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define DE_SESSION_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define DE_SESSION_PLUGIN_EXPORT
#endif

/** Most seats one session can have (host limit; a tenant's limit may be lower). */
#define DE_SESSION_SEATS_MAX 64u
/** Largest action a client may send, in bytes. */
#define DE_SESSION_ACTION_MAX 4096u
/** Largest join ticket, in bytes. */
#define DE_SESSION_TICKET_MAX 64u
/** Size of a host-issued join ticket, in bytes. */
#define DE_SESSION_TICKET_BYTES 32u
/** Size of the session seed, in bytes. */
#define DE_SESSION_SEED_BYTES 32u
/** Wire protocol version sent in WELCOME. */
#define DE_SESSION_PROTOCOL_VERSION 1u

/** What the host passes to create(). */
typedef struct de_session_plugin_config {
    u32 seats;          /**< number of seats, within the plug-in's min_seats..max_seats */
    const void *data;   /**< game configuration bytes (content item, options); may be NULL */
    u32 size;           /**< bytes at `data` */
} de_session_plugin_config;

/** Whether apply() took an action. */
typedef enum de_session_apply_status {
    DE_SESSION_APPLY_ACCEPTED = 0, /**< the state changed (or may have) */
    DE_SESSION_APPLY_REJECTED = 1  /**< illegal or out of turn: the state did not change */
} de_session_apply_status;

/** What apply() and tick() report back. The host zeroes it before each call. */
typedef struct de_session_plugin_result {
    u32 status;   /**< de_session_apply_status */
    u32 reason;   /**< game-defined rejection code, sent to the client in REJECT */
    u32 ended;    /**< non-zero: the game is over; `scores` holds the result */
    /** Turn timer request (used from DENG-953): seat, or DE_SESSION_NO_SEAT for none. */
    u32 timer_seat;
    u32 timer_ms; /**< turn timer length; 0 clears it */
    i32 scores[DE_SESSION_SEATS_MAX]; /**< per seat, read when `ended` is set */
} de_session_plugin_result;

#define DE_SESSION_NO_SEAT 0xffffffffu

/**
 * A game plug-in: a versioned table of C functions (DBE-R17). The state is opaque to the host and
 * owned by the plug-in, which allocates it in create() or restore() and frees it in destroy().
 *
 * Functions that produce bytes write at most `cap` bytes to `out` and return the size they need;
 * when the return is larger than `cap`, nothing usable was written and the host calls again with
 * a bigger buffer. They must give the same bytes for the same state (the host compares views).
 *
 * Every function must be deterministic in (state, inputs): the seed passed to create() is the
 * only source of randomness. A plug-in must not keep global state between sessions.
 */
typedef struct de_session_plugin_api {
    u32 abi_major;      /**< DE_SESSION_PLUGIN_ABI_MAJOR the plug-in was built with */
    u32 abi_minor;      /**< DE_SESSION_PLUGIN_ABI_MINOR the plug-in was built with */
    u32 struct_size;    /**< sizeof(de_session_plugin_api) the plug-in was built with */
    const char *name;   /**< short ASCII id, e.g. "count21" */
    const char *version;/**< plug-in version, recorded with each session */
    u32 min_seats;      /**< at least 1 */
    u32 max_seats;      /**< at most DE_SESSION_SEATS_MAX */

    /** New state for `config` from `seed` (DE_SESSION_SEED_BYTES). NULL on failure. */
    void *(*create)(const de_session_plugin_config *config, const u8 *seed);
    /** Applies one action by `seat`. Rejected actions must leave the state unchanged. */
    void (*apply)(void *state, u32 seat, const void *action, u32 size,
                  de_session_plugin_result *out);
    /** The legal actions of `seat`, game-encoded. Optional (NULL). */
    u32 (*legal_moves)(const void *state, u32 seat, u8 *out, u32 cap);
    /** What `seat` may see of the state. The host sends clients nothing else (DBE-R18). */
    u32 (*view)(const void *state, u32 seat, u8 *out, u32 cap);
    /** Advances game time by `dt_ms`. Optional (NULL) for purely turn-based games. */
    void (*tick)(void *state, u32 dt_ms, de_session_plugin_result *out);
    /** The whole state as bytes. */
    u32 (*snapshot)(const void *state, u8 *out, u32 cap);
    /** A new state from snapshot() bytes. NULL when the bytes are not a valid snapshot. */
    void *(*restore)(const void *data, u32 size);
    /** The action applied for `seat` when its turn timer expires (DENG-953). */
    u32 (*default_action)(const void *state, u32 seat, u8 *out, u32 cap);
    /** A bot's action for `seat` at difficulty `level` (DENG-953). Optional (NULL). */
    u32 (*bot_action)(const void *state, u32 seat, u32 level, u8 *out, u32 cap);
    /** Frees a state from create() or restore(). */
    void (*destroy)(void *state);
} de_session_plugin_api;

/** The exported entry point: returns the plug-in's table, which lives as long as the image. */
typedef const de_session_plugin_api *(*de_session_plugin_entry_fn)(void);

/** A loaded or linked plug-in. */
typedef struct de_session_plugin de_session_plugin;

/**
 * Checks a plug-in table: the ABI major version (DBE-R17.AC1), the struct size, the seat range
 * and the required functions (create, apply, view, snapshot, restore, default_action, destroy).
 *
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `api`, bad seat range, a required function
 *         missing) or DE_ERR_VERSION_MISMATCH (another ABI major version, or a struct smaller than
 *         ABI 1.0's). The error message names the plug-in and both versions.
 */
DE_API de_result de_session_plugin_check(const de_session_plugin_api *api);

/**
 * Loads a plug-in shared library from the native path `path`, calls its
 * DE_SESSION_PLUGIN_ENTRY_SYMBOL and checks the table with de_session_plugin_check(). The library
 * stays loaded until de_session_plugin_unload().
 *
 * @param alloc  NULL = de_heap_allocator().
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT, DE_ERR_NOT_FOUND (no file, or no entry symbol), DE_ERR_IO
 *         (the OS could not load it), DE_ERR_VERSION_MISMATCH (refused at load, DBE-R17.AC1) or
 *         DE_ERR_OUT_OF_MEMORY. On failure the library is closed again.
 */
DE_API de_result de_session_plugin_load(const char *path, const struct de_allocator *alloc,
                                        de_session_plugin **out);

/**
 * Wraps a statically linked plug-in (devices, App Store rule 2.5.2; tests). Same checks as
 * de_session_plugin_load().
 */
DE_API de_result de_session_plugin_from_entry(de_session_plugin_entry_fn entry,
                                              const struct de_allocator *alloc,
                                              de_session_plugin **out);

/** The checked function table. */
DE_API const de_session_plugin_api *de_session_plugin_get_api(const de_session_plugin *p);

/** Frees `p` and closes its library. Destroy every host using it first. NULL is ignored. */
DE_API void de_session_plugin_unload(de_session_plugin *p);

/* ---------- Host (DBE-R16) ---------- */

typedef struct de_session_host de_session_host;

/** How the host runs. Only changes defaults and ticket checks; the host code is the same. */
typedef enum de_session_mode {
    DE_SESSION_MODE_LOCAL = 0, /**< in-process, tests and dev mode */
    DE_SESSION_MODE_LAN,       /**< in-process on a device; the host issues its own tickets */
    DE_SESSION_MODE_ONLINE     /**< server process; tickets checked by de_backend's callback */
} de_session_mode;

/** Callbacks the host sends through. Connections are transport-defined ids, never 0. */
typedef struct de_session_transport {
    /** Sends one reliable ordered message. A failure disconnects the connection. */
    de_result (*send)(void *user, u64 conn, const void *data, u32 size);
    /** Closes a connection. The transport must not call on_disconnect() for it afterwards. */
    void (*disconnect)(void *user, u64 conn);
    void *user;
} de_session_transport;

/** A checked join ticket. */
typedef struct de_session_ticket_info {
    u32 session_id; /**< from de_session_create() */
    u32 seat;
    i64 account_id; /**< 0 when the host issued the ticket itself */
} de_session_ticket_info;

/**
 * Checks and uses up a join ticket that the host did not issue (online: wraps
 * de_backend_lobbies_redeem_ticket). DE_OK fills `out`; any other result refuses the client.
 */
typedef de_result (*de_session_ticket_fn)(void *user, const u8 *ticket, u32 size,
                                          de_session_ticket_info *out);

/** Why a session ended, sent in END. */
typedef enum de_session_end_reason {
    DE_SESSION_END_FINISHED = 1,  /**< the plug-in reported the game over */
    DE_SESSION_END_ABANDONED = 2, /**< a seat stayed disconnected past the grace period */
    DE_SESSION_END_ABORTED = 3    /**< the host closed it (de_session_close, plug-in failure) */
} de_session_end_reason;

/** Why the host refused an action, sent in REJECT. */
typedef enum de_session_reject {
    DE_SESSION_REJECT_RULES = 1,     /**< the plug-in rejected it; see the game's own reason */
    DE_SESSION_REJECT_TOO_LARGE = 2, /**< more than DE_SESSION_ACTION_MAX bytes */
    DE_SESSION_REJECT_ENDED = 3      /**< the session is over */
} de_session_reject;

/** A finished session, reported once (online: to de_backend). */
typedef struct de_session_report {
    u32 session_id;
    de_session_end_reason reason;
    u32 seats;
    const i32 *scores; /**< `seats` entries, valid during the callback */
    u32 actions;       /**< actions accepted */
} de_session_report;

typedef void (*de_session_report_fn)(void *user, const de_session_report *report);

/** de_session_host_create() settings; `(de_session_host_desc){0}` is valid. */
typedef struct de_session_host_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    de_session_mode mode;
    de_session_transport transport;       /**< required before the first connection */
    /** Ticket check for tickets the host did not issue. NULL = host-issued tickets only. */
    de_session_ticket_fn check_ticket;
    void *check_ticket_user;
    de_session_report_fn report;          /**< NULL = no report */
    void *report_user;
    /** Seat cap for this tenant (Playfoil: 12). 0 = DE_SESSION_SEATS_MAX. */
    u32 max_seats;
    /** Sessions this host may run at once. 0 = 1024. */
    u32 max_sessions;
    /** Reconnect grace period in ms (DBE-R21). 0 = 120000. */
    u32 grace_ms;
    /** Lifetime of host-issued tickets in ms. 0 = 60000. */
    u32 ticket_ttl_ms;
} de_session_host_desc;

DE_API de_result de_session_host_create(const de_session_host_desc *desc, de_session_host **out);
/** Destroys every session (plug-in states included) and the host. NULL is ignored. */
DE_API void de_session_host_destroy(de_session_host *h);

/** de_session_create() settings. */
typedef struct de_session_desc {
    const de_session_plugin *plugin; /**< required */
    u32 seats;                       /**< required, within the plug-in's and host's range */
    const void *config;              /**< passed to create(); copied */
    u32 config_size;
    /** Test hook: a fixed seed instead of the OS CSPRNG. NULL in production. */
    const u8 *seed;
} de_session_desc;

/**
 * Starts a session: draws the seed from the OS CSPRNG and calls the plug-in's create().
 *
 * @return DE_OK with `*out_id` (never 0), DE_ERR_INVALID_ARGUMENT (seat count out of range),
 *         DE_ERR_BUSY (max_sessions reached), DE_ERR_INTERNAL (create() failed) or
 *         DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_session_create(de_session_host *h, const de_session_desc *desc,
                                   u32 *out_id);

/** Ends a session as aborted, disconnects its clients and frees it. */
DE_API void de_session_close(de_session_host *h, u32 session_id);

/**
 * Issues a single-use join ticket for `seat` (LAN and local modes; online tickets come from
 * de_backend). It expires after ticket_ttl_ms or at its first use. Issuing a ticket for a seat
 * that is held by a disconnected client is how that client reconnects.
 */
DE_API de_result de_session_issue_ticket(de_session_host *h, u32 session_id, u32 seat,
                                         u8 out[DE_SESSION_TICKET_BYTES]);

/** A connection opened. Nothing is sent until it joins. */
DE_API de_result de_session_host_on_connect(de_session_host *h, u64 conn);
/** A message arrived on `conn`. */
DE_API void de_session_host_on_message(de_session_host *h, u64 conn, const void *data, u32 size);
/** A connection closed. Its seat is held for the grace period. */
DE_API void de_session_host_on_disconnect(de_session_host *h, u64 conn);

/**
 * Advances host time by `dt_ms`: runs plug-in tick() for tick-based games, expires host-issued
 * tickets and ends sessions whose disconnected seat outlived the grace period. A headless host
 * calls it once per loop iteration.
 */
DE_API void de_session_host_update(de_session_host *h, u32 dt_ms);

/** Session status for tools and tests. */
typedef struct de_session_info {
    u32 seats;
    u32 connected;     /**< seats with a joined connection */
    u32 actions;       /**< actions accepted so far */
    u32 state_version; /**< increases with each accepted action or state-changing tick */
} de_session_info;

/** DE_ERR_NOT_FOUND when no such session runs (an ended session is freed at once). */
DE_API de_result de_session_get_info(const de_session_host *h, u32 session_id,
                                     de_session_info *out);
/** Sessions running now. */
DE_API u32 de_session_host_count(const de_session_host *h);

/* ---------- Loopback transport (tests, dev mode, LAN host's own player) ---------- */

typedef struct de_session_loopback de_session_loopback;

/** Creates a loopback transport and wires it as `*out_transport`, for de_session_host_desc. */
DE_API de_result de_session_loopback_create(const struct de_allocator *alloc,
                                            de_session_loopback **out,
                                            de_session_transport *out_transport);
/** Frees it. Destroy the host first. NULL is ignored. */
DE_API void de_session_loopback_destroy(de_session_loopback *lb);
/** Binds the host that receives client messages. */
DE_API void de_session_loopback_bind(de_session_loopback *lb, de_session_host *h);
/** Opens a client connection (calls on_connect) and returns its id. */
DE_API de_result de_session_loopback_connect(de_session_loopback *lb, u64 *out_conn);
/** Sends one client message to the host (delivered at once). */
DE_API de_result de_session_loopback_send(de_session_loopback *lb, u64 conn, const void *data,
                                          u32 size);
/**
 * Pops the oldest host message for `conn` into `buf`.
 * @return its size, 0 when none is queued, or the needed size (> cap) with nothing popped.
 */
DE_API u32 de_session_loopback_recv(de_session_loopback *lb, u64 conn, void *buf, u32 cap);
/** The client closes its side (calls on_disconnect). */
DE_API void de_session_loopback_close(de_session_loopback *lb, u64 conn);
/** true while the host has not disconnected `conn` and the client has not closed it. */
DE_API bool de_session_loopback_is_open(const de_session_loopback *lb, u64 conn);
/** Total bytes the host sent to `conn`, for leak tests. */
DE_API u64 de_session_loopback_bytes_sent(const de_session_loopback *lb, u64 conn);

DE_EXTERN_C_END
#endif
