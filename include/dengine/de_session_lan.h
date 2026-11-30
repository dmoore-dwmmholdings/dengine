/* de_session_lan.h — finding a LAN session host and joining it (DENG-1088, Disegno DBE-R16).
 *
 * In LAN mode a device runs the session host in-process and issues its own join tickets
 * (de_session.h). This header lets the other devices on the network find that host and get a
 * ticket from it:
 *
 *   host device                                   joining device
 *   de_session_lan_host_create()                  de_session_lan_browser_create()
 *     encrypted UDP transport (de_session_net.h)    browses the service type over DNS-SD
 *     advertises "<name>._dengine-lan._udp"  ---->  host list: name, address, public advert
 *                                                 de_session_lan_join_create(address)
 *     ticket endpoint  <---- direct encrypted connection: TICKET_REQUEST (address, player name)
 *       picks a seat, de_session_issue_ticket(),
 *       makes a connect token          ---- TICKET_REPLY: the DENG-1097 ticket reply JSON ---->
 *                                                   de_session_udp_client_create_from_ticket()
 *     session host  <---- connection with the connect token, JOIN with the ticket ----
 *
 * Secrets. The advert (DNS-SD TXT record) is public and holds only: the advert version, the game
 * id and version, the open and total seats, and the session protocol version. The join ticket and
 * the connect token travel only inside the encrypted ticket connection (XChaCha20-Poly1305 after
 * an X25519 exchange), are never logged, and are wiped from every buffer once used. The LAN host's
 * server key is random per host and never leaves it.
 *
 * Trust. A direct connection encrypts but does not authenticate the host: on a hostile network
 * another device could answer the browse and hand out its own tickets. That is the normal LAN
 * game trade-off; online play authenticates through de_backend instead.
 *
 * Ticket protocol (on a connection without a connect token; integers little-endian):
 *   client -> host  TICKET_REQUEST u8 type=0x40, u8 version=1, u8 address_len (1..71),
 *                   address (the `ip:port` the client dialed), u8 name_len (0..32), name (UTF-8)
 *   host -> client  TICKET_REPLY   u8 type=0xC0, then the JSON object of DENG-1097's ticket reply:
 *                   "ticket" (the 32-byte host ticket as 43 base64url characters), "expires_in",
 *                   "seat", "connect_token", "connect_expires_in", "session_address"
 *                   TICKET_REFUSED u8 type=0xC1, u32 reason (de_session_lan_refusal)
 * The host then closes the ticket connection. A connection with a LAN connect token goes to the
 * session host, where the first message must be JOIN as usual.
 *
 * Testing. Every object takes a de_mdns_backend, so tests inject an in-process fake and never send
 * multicast (tests/unit/session/test_session_lan.c). Checks on a real network are an owner step:
 * docs/testing/lan-discovery.md.
 *
 * Threading: each object belongs to one thread; callbacks run inside its poll function.
 *
 * The host and the join need the net module (DE_WITH_NET); without it their create functions
 * return DE_ERR_UNSUPPORTED. The advert codec and the browser work everywhere.
 *
 * This header is not part of dengine.h. */
#ifndef DE_SESSION_LAN_H
#define DE_SESSION_LAN_H
#include "de_base.h"
#include "de_mdns.h"
#include "de_session.h"
#include "de_session_net.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/** The default DNS-SD service type. iOS apps list it in NSBonjourServices (cmake/DeIos.cmake). */
#define DE_SESSION_LAN_SERVICE_TYPE "_dengine-lan._udp"
/** The advert format version (TXT key `v`). */
#define DE_SESSION_LAN_ADVERT_VERSION 1u
/** Longest game id, in bytes. */
#define DE_SESSION_LAN_GAME_MAX 31u
/** Longest player name in a ticket request, in bytes. */
#define DE_SESSION_LAN_PLAYER_NAME_MAX 32u
/** Most hosts a browser lists. */
#define DE_SESSION_LAN_HOSTS_MAX 32u
/** Largest ticket request message. */
#define DE_SESSION_LAN_REQUEST_MAX (4u + DE_MDNS_ADDRESS_MAX + DE_SESSION_LAN_PLAYER_NAME_MAX)

/* ---------- Advert ---------- */

/** The public part of a host, carried in its TXT record. No secret ever goes here. */
typedef struct de_session_lan_advert {
    u32 version;                         /**< `v`: DE_SESSION_LAN_ADVERT_VERSION */
    char game[DE_SESSION_LAN_GAME_MAX + 1]; /**< `g`: 1..31 of a-z 0-9 '.' '_' '-' */
    u32 game_version;                    /**< `gv` */
    u32 seats_open;                      /**< `so`: at most seats_total */
    u32 seats_total;                     /**< `st`: 1..DE_SESSION_SEATS_MAX */
    u32 protocol;                        /**< `p`: DE_SESSION_PROTOCOL_VERSION of the host */
} de_session_lan_advert;

/**
 * Writes `a` as a TXT record (keys v, g, gv, so, st, p). `version` and `protocol` 0 are written as
 * DE_SESSION_LAN_ADVERT_VERSION and DE_SESSION_PROTOCOL_VERSION.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, bad game id, bad seat counts);
 *         DE_ERR_OUT_OF_MEMORY (`cap` too small; 96 bytes is always enough).
 */
DE_API de_result de_session_lan_advert_encode(const de_session_lan_advert *a, u8 *txt, u32 cap,
                                              u32 *out_len);
/**
 * Reads an advert from a TXT record. Unknown keys are ignored, so later versions can add some.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument); DE_ERR_PARSE (not a valid TXT record,
 *         a key missing, a number that does not parse or is out of range, a bad game id, more open
 *         seats than seats); DE_ERR_VERSION_MISMATCH (`v` is not DE_SESSION_LAN_ADVERT_VERSION).
 */
DE_API de_result de_session_lan_advert_decode(const u8 *txt, u32 len, de_session_lan_advert *out);

/* ---------- Ticket request ---------- */

/** Why a host refused a ticket request (TICKET_REFUSED). */
typedef enum de_session_lan_refusal {
    DE_SESSION_LAN_REFUSED_NONE = 0,
    DE_SESSION_LAN_REFUSED_FULL = 1,     /**< no seat for this player */
    DE_SESSION_LAN_REFUSED_BAD_REQUEST,  /**< malformed request or an address of another port */
    DE_SESSION_LAN_REFUSED_NOT_OPEN,     /**< no session is bound to the LAN host */
    DE_SESSION_LAN_REFUSED_INTERNAL      /**< the host could not make a ticket */
} de_session_lan_refusal;

/** A parsed ticket request. `address` and `player_name` are NUL-terminated. */
typedef struct de_session_lan_request {
    char address[DE_MDNS_ADDRESS_MAX];
    char player_name[DE_SESSION_LAN_PLAYER_NAME_MAX + 1];
} de_session_lan_request;

/**
 * Writes a TICKET_REQUEST. `address` must be a numeric `ip:port` or `[ipv6]:port`.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, bad address, name too long or with a
 *         control byte); DE_ERR_OUT_OF_MEMORY (`cap` too small; DE_SESSION_LAN_REQUEST_MAX is
 *         always enough).
 */
DE_API de_result de_session_lan_request_encode(const char *address, const char *player_name,
                                               u8 *out, u32 cap, u32 *out_len);
/** Parses a TICKET_REQUEST. @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument);
 *  DE_ERR_PARSE (wrong type or version, bad lengths, bad address, a control byte in the name). */
DE_API de_result de_session_lan_request_decode(const void *msg, u32 size,
                                               de_session_lan_request *out);

/* ---------- Host side ---------- */

typedef struct de_session_lan_host de_session_lan_host;

/**
 * Chooses the seat for a player who asks for a ticket. Return false to refuse (FULL). NULL in the
 * desc = seats in order from `first_remote_seat`, each handed out once.
 */
typedef bool (*de_session_lan_seat_fn)(void *user, const char *player_name, u32 *out_seat);

/** de_session_lan_host_create() settings. */
typedef struct de_session_lan_host_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** The DNS-SD backend to advertise with: de_mdns_system_create(), or a fake in tests. The LAN
     * host uses it but does not own it. A backend with no `advertise` = no advert (join by
     * address only). */
    de_mdns_backend mdns;
    /** Instance name shown to other players (de_mdns_name_valid). NULL = "DEngine host". */
    const char *name;
    /** Service type. NULL = DE_SESSION_LAN_SERVICE_TYPE. */
    const char *service_type;
    /** What the advert says; seats_open and seats_total change with set_seats. */
    de_session_lan_advert advert;
    /** Numeric bind address. NULL = `0.0.0.0:0` (every IPv4 interface, an ephemeral port). */
    const char *bind_address;
    u64 protocol_id;         /**< 0 = DE_SESSION_UDP_PROTOCOL_ID */
    u32 max_connections;     /**< 0 = 64 */
    bool disable_encryption; /**< Dev and Debug builds only; see de_session_udp_desc */
    u32 idle_timeout_ms, keepalive_ms; /**< 0 = the cvars */
    /** Connect token lifetime in s. 0 = 60. */
    u32 connect_token_ttl_s;
    /** The session host's de_session_host_desc.ticket_ttl_ms, reported as "expires_in".
     * 0 = 60000 (the host's default). */
    u32 ticket_ttl_ms;
    de_session_lan_seat_fn choose_seat;
    void *choose_seat_user;
    u32 first_remote_seat; /**< for the default seat choice; seat 0 is often the host's player */
} de_session_lan_host_desc;

/**
 * Binds the UDP socket and starts the advert. `*out_transport` is the value for
 * de_session_host_desc.transport of the LAN session host; then call de_session_lan_host_bind().
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL out, bad name, type or advert); the errors of
 *         de_session_udp_create() and of the backend's advertise; DE_ERR_UNSUPPORTED (built
 *         without the net module).
 */
DE_API de_result de_session_lan_host_create(const de_session_lan_host_desc *desc,
                                            de_session_lan_host **out,
                                            de_session_transport *out_transport);
/** Withdraws the advert and closes the socket. Destroy it before the session host. NULL is
 * ignored. */
DE_API void de_session_lan_host_destroy(de_session_lan_host *lan);
/** The session host and session that tickets are for. Ticket requests before this are refused
 * (NOT_OPEN). */
DE_API void de_session_lan_host_bind(de_session_lan_host *lan, de_session_host *h,
                                     u32 session_id);
/** Changes the seat counts in the advert and advertises again. @return DE_OK,
 *  DE_ERR_INVALID_ARGUMENT, or the backend's error. */
DE_API de_result de_session_lan_host_set_seats(de_session_lan_host *lan, u32 seats_open,
                                               u32 seats_total);
/** Runs the socket (ticket requests and session traffic). Call it next to
 * de_session_host_update(). Does not poll the DNS-SD backend: the game polls that once. */
DE_API void de_session_lan_host_poll(de_session_lan_host *lan);
/** The bound UDP port. */
DE_API u16 de_session_lan_host_port(const de_session_lan_host *lan);
/** Tickets issued so far. */
DE_API u32 de_session_lan_host_tickets_issued(const de_session_lan_host *lan);

/* ---------- Joining side: browse ---------- */

typedef struct de_session_lan_browser de_session_lan_browser;

/** A host the browser knows. */
typedef struct de_session_lan_host_info {
    char name[DE_MDNS_NAME_MAX + 1];      /**< the DNS-SD instance name */
    char address[DE_MDNS_ADDRESS_MAX];    /**< numeric `ip:port` for de_session_lan_join_create */
    de_session_lan_advert advert;
} de_session_lan_host_info;

typedef struct de_session_lan_browser_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    de_mdns_backend mdns;                 /**< used, not owned; must have `browse` */
    const char *service_type;             /**< NULL = DE_SESSION_LAN_SERVICE_TYPE */
    /** List only hosts of this game id. NULL = every game. */
    const char *game;
} de_session_lan_browser_desc;

/** Starts the browse. Hosts with an advert that does not decode are not listed.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT; DE_ERR_OUT_OF_MEMORY; the backend's browse errors. */
DE_API de_result de_session_lan_browser_create(const de_session_lan_browser_desc *desc,
                                               de_session_lan_browser **out);
DE_API void de_session_lan_browser_destroy(de_session_lan_browser *b);
/** Polls the DNS-SD backend (so the game need not) and updates the list. */
DE_API void de_session_lan_browser_poll(de_session_lan_browser *b);
/** Hosts listed now. */
DE_API u32 de_session_lan_browser_count(const de_session_lan_browser *b);
/** Copies host `i` (0..count-1). @return false when `i` is out of range. */
DE_API bool de_session_lan_browser_get(const de_session_lan_browser *b, u32 i,
                                       de_session_lan_host_info *out);
/** Increases each time the list changes, so a menu redraws only then. */
DE_API u32 de_session_lan_browser_generation(const de_session_lan_browser *b);

/* ---------- Joining side: ticket ---------- */

typedef struct de_session_lan_join de_session_lan_join;

typedef enum de_session_lan_join_state {
    DE_SESSION_LAN_JOIN_PENDING = 0, /**< connecting, or waiting for the reply */
    DE_SESSION_LAN_JOIN_READY,       /**< take the session client with _join_take_client */
    DE_SESSION_LAN_JOIN_REFUSED,     /**< the host said no (de_session_lan_join_refusal) */
    DE_SESSION_LAN_JOIN_FAILED       /**< no connection, a bad reply, or the client failed */
} de_session_lan_join_state;

typedef struct de_session_lan_join_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** The host's numeric `ip:port` (de_session_lan_host_info.address, or typed by the player). */
    const char *host_address;
    const char *player_name; /**< NULL = "" */
    u64 protocol_id;         /**< 0 = DE_SESSION_UDP_PROTOCOL_ID */
    bool disable_encryption; /**< Dev and Debug builds only */
    u32 connect_timeout_ms, idle_timeout_ms, keepalive_ms; /**< 0 = the cvars */
} de_session_lan_join_desc;

/** Opens the ticket connection. @return DE_OK; DE_ERR_INVALID_ARGUMENT; the errors of
 *  de_session_udp_client_create(); DE_ERR_UNSUPPORTED (no net module). */
DE_API de_result de_session_lan_join_create(const de_session_lan_join_desc *desc,
                                            de_session_lan_join **out);
/** Wipes what it holds and frees it (and a session client nobody took). NULL is ignored. */
DE_API void de_session_lan_join_destroy(de_session_lan_join *j);
/** Runs the ticket exchange. On the reply it calls de_session_udp_client_create_from_ticket(),
 * wiping the reply, and moves to READY. */
DE_API de_session_lan_join_state de_session_lan_join_poll(de_session_lan_join *j);
DE_API de_session_lan_refusal de_session_lan_join_refusal(const de_session_lan_join *j);
/** In READY: hands over the session client (it sends JOIN once connected; poll it and read
 * WELCOME, VIEW, REJECT and END). The caller destroys it. NULL in any other state or once taken. */
DE_API de_session_udp_client *de_session_lan_join_take_client(de_session_lan_join *j);

DE_EXTERN_C_END
#endif
