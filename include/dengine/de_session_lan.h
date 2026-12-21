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
 * Libraries (DENG-1439): the joining side (the advert and request codecs, the browser and the
 * join) is in de_session_client, which every platform builds, iOS included; the host
 * (de_session_lan_host_*) is in de_backend, which iOS does not build.
 *
 * Secrets. The advert (DNS-SD TXT record) is public and holds only: the advert version, the game
 * id and version, the open and total seats, the session protocol version and a public session id
 * (DENG-944; random per host unless the game sets it, for example from a de_backend lobby id).
 * The join ticket and the connect token travel only inside the encrypted ticket connection
 * (XChaCha20-Poly1305 after an X25519 exchange), are never logged, and are wiped from every buffer
 * once used. The LAN host's server key is random per host and never leaves it.
 *
 * Host authentication (DENG-1112). The ticket connection alone encrypts but does not prove who
 * answers: on a hostile network another device could answer the browse (or relay the
 * connection) and hand out its own tickets. So by default the join is bound to a short join code:
 * the host shows a 6-digit code (de_session_lan_host_code), the player types it on the joining
 * device (de_session_lan_join_desc.code), and both run CPace, a balanced PAKE, over the ticket
 * connection. Only a device that knows the code ends with the same key, so a device in the middle
 * learns nothing it can test offline and gets one guess per attempt; the host locks after
 * `max_failed_attempts` wrong codes (de_session_lan_host_new_code() unlocks it with a new code).
 * The ticket reply is sealed with that key, so it proves the host to the joiner and hides the
 * ticket and the connect token from the middle. The connect token's connection key (DENG-378)
 * then authenticates the session connection itself, even through a relay.
 * A host made with `allow_unauthenticated` also accepts the old unauthenticated request, and a
 * join with `skip_host_auth` sends it: both are explicit opt-outs that give up this protection.
 * Still not covered: the refusal messages are not authenticated (a device in the middle can make
 * a join fail, never succeed against the wrong host), and someone who can see the host's screen
 * knows the code.
 *
 * Ticket protocol (on a connection without a connect token; integers little-endian):
 *   client -> host  TICKET_REQUEST u8 type=0x40, u8 version=2, sid (16 random bytes), share (32,
 *                   the client's CPace share), u8 address_len (1..71), address (the `ip:port` the
 *                   client dialed), u8 name_len (0..32), name (UTF-8)
 *   host -> client  CHALLENGE      u8 type=0xC2, share (32, the host's CPace share)
 *   client -> host  CONFIRM        u8 type=0x42, mac (32): proves the client knows the code
 *   host -> client  SEALED_REPLY   u8 type=0xC3, nonce (24), tag (16), XChaCha20-Poly1305
 *                   ciphertext (1..1024) of the ticket reply JSON below
 *                   TICKET_REFUSED u8 type=0xC1, u32 reason (de_session_lan_refusal); the host
 *                   answers a wrong CONFIRM with BAD_CODE and every request while locked with
 *                   LOCKED
 * The reply JSON is DENG-1097's ticket reply: "ticket" (the 32-byte host ticket as 43 base64url
 * characters), "expires_in", "seat", "connect_token", "connect_expires_in", "session_address".
 * CPace (draft-irtf-cfrg-cpace, X25519 with Elligator2, BLAKE2b in place of SHA-512; Monocypher):
 *   g = elligator_map(BLAKE2b-256(DSI "gen" | code | sid | address | name)), every field
 *       length-prefixed; each side: random scalar y, share Y = X25519(y, g)
 *   K = X25519(y, other share), refused when all zero (a low-order share)
 *   ISK = BLAKE2b-512(DSI "isk" | K | the whole TICKET_REQUEST | the host share)
 *   CONFIRM mac = BLAKE2b-256 keyed with ISK of "client confirm"; the reply key = the same of
 *   "host reply". The host compares the mac in constant time.
 * Unauthenticated (opt-out) form: TICKET_REQUEST version=1 without sid and share, answered by
 *   TICKET_REPLY u8 type=0xC0 and the JSON in clear (inside the encrypted connection).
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
/** Digits in a join code (DENG-1112). */
#define DE_SESSION_LAN_CODE_DIGITS 6u
/** Wrong join codes a LAN host takes before it locks, when the desc says 0. */
#define DE_SESSION_LAN_AUTH_ATTEMPTS_DEFAULT 5u
/** Bytes of the session id and of a CPace share in an authenticated ticket request. */
#define DE_SESSION_LAN_SID_BYTES 16u
#define DE_SESSION_LAN_SHARE_BYTES 32u
/** Largest ticket request message (either version). */
#define DE_SESSION_LAN_REQUEST_MAX                                                                 \
    (4u + DE_SESSION_LAN_SID_BYTES + DE_SESSION_LAN_SHARE_BYTES + DE_MDNS_ADDRESS_MAX +           \
     DE_SESSION_LAN_PLAYER_NAME_MAX)

/* ---------- Advert ---------- */

/** The public part of a host, carried in its TXT record. No secret ever goes here. */
typedef struct de_session_lan_advert {
    u32 version;                         /**< `v`: DE_SESSION_LAN_ADVERT_VERSION */
    char game[DE_SESSION_LAN_GAME_MAX + 1]; /**< `g`: 1..31 of a-z 0-9 '.' '_' '-' */
    u32 game_version;                    /**< `gv` */
    u32 seats_open;                      /**< `so`: at most seats_total */
    u32 seats_total;                     /**< `st`: 1..DE_SESSION_SEATS_MAX */
    u32 protocol;                        /**< `p`: DE_SESSION_PROTOCOL_VERSION of the host */
    /** `id` (DENG-944, optional): a public id of the session or lobby, 1..16 lowercase hex digits.
     * 0 = absent. Unique per host. It is not a secret and grants nothing: joining still needs the
     * join code. The browser uses it to list a host once when DNS-SD renames the instance.
     * Players seated = seats_total - seats_open. */
    u64 session_id;
} de_session_lan_advert;

/**
 * Writes `a` as a TXT record (keys v, g, gv, so, st, p, and id when session_id is not 0).
 * `version` and `protocol` 0 are written as DE_SESSION_LAN_ADVERT_VERSION and
 * DE_SESSION_PROTOCOL_VERSION.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, bad game id, bad seat counts);
 *         DE_ERR_OUT_OF_MEMORY (`cap` too small; 128 bytes is always enough).
 */
DE_API de_result de_session_lan_advert_encode(const de_session_lan_advert *a, u8 *txt, u32 cap,
                                              u32 *out_len);
/**
 * Reads an advert from a TXT record. Unknown keys are ignored, so later versions can add some.
 * `id` is optional (session_id 0 when absent); a present `id` that is not 1..16 hex digits or is
 * 0 is DE_ERR_PARSE.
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
    DE_SESSION_LAN_REFUSED_INTERNAL,     /**< the host could not make a ticket */
    DE_SESSION_LAN_REFUSED_AUTH_REQUIRED, /**< an unauthenticated request to a host that needs the
                                               code (DENG-1112) */
    DE_SESSION_LAN_REFUSED_BAD_CODE,     /**< the join code was wrong; it counts as a failure */
    DE_SESSION_LAN_REFUSED_LOCKED        /**< too many wrong codes: the host needs a new code */
} de_session_lan_refusal;

/** A parsed ticket request. `address` and `player_name` are NUL-terminated. */
typedef struct de_session_lan_request {
    char address[DE_MDNS_ADDRESS_MAX];
    char player_name[DE_SESSION_LAN_PLAYER_NAME_MAX + 1];
    u32 version;                          /**< 1 = unauthenticated, 2 = with the CPace share */
    u8 sid[DE_SESSION_LAN_SID_BYTES];     /**< version 2 only, else zero */
    u8 share[DE_SESSION_LAN_SHARE_BYTES]; /**< version 2 only, else zero */
} de_session_lan_request;

/**
 * Writes a TICKET_REQUEST. `address` must be a numeric `ip:port` or `[ipv6]:port`.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, bad address, name too long or with a
 *         control byte); DE_ERR_OUT_OF_MEMORY (`cap` too small; DE_SESSION_LAN_REQUEST_MAX is
 *         always enough).
 */
DE_API de_result de_session_lan_request_encode(const char *address, const char *player_name,
                                               u8 *out, u32 cap, u32 *out_len);
/**
 * Writes an authenticated (version 2) TICKET_REQUEST with the session id and the client's CPace
 * share. de_session_lan_join_create() does this itself; the function is for tests and tools.
 * @return as de_session_lan_request_encode(), and DE_ERR_INVALID_ARGUMENT for a NULL sid or share.
 */
DE_API de_result de_session_lan_request_encode_auth(const char *address, const char *player_name,
                                                    const u8 sid[DE_SESSION_LAN_SID_BYTES],
                                                    const u8 share[DE_SESSION_LAN_SHARE_BYTES],
                                                    u8 *out, u32 cap, u32 *out_len);
/** Parses a TICKET_REQUEST of either version. @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL
 *  argument); DE_ERR_PARSE (wrong type or version, bad lengths, bad address, a control byte in the name). */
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
    /** What the advert says; seats_open and seats_total change with set_seats. advert.session_id
     * 0 = a random id (read it back with de_session_lan_host_advert). */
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
    /** Opt-out (DENG-1112): also accept unauthenticated ticket requests (a join with
     * skip_host_auth). Default false: every joiner must prove the join code. */
    bool allow_unauthenticated;
    /** Wrong join codes before the host locks (LOCKED) until de_session_lan_host_new_code().
     * 0 = DE_SESSION_LAN_AUTH_ATTEMPTS_DEFAULT. */
    u32 max_failed_attempts;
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
/** Copies the advert the host publishes now, with its session_id (DENG-944). @return false for
 * NULL arguments. */
DE_API bool de_session_lan_host_advert(const de_session_lan_host *lan, de_session_lan_advert *out);
/** Tickets issued so far. */
DE_API u32 de_session_lan_host_tickets_issued(const de_session_lan_host *lan);
/**
 * Copies the join code to show on the host's screen: DE_SESSION_LAN_CODE_DIGITS ASCII digits and a
 * NUL. It is random per host (and per de_session_lan_host_new_code()), never advertised and never
 * logged. The caller wipes its copy when it no longer shows it.
 * @return false for NULL arguments (then `out` is unchanged).
 */
DE_API bool de_session_lan_host_code(const de_session_lan_host *lan,
                                     char out[DE_SESSION_LAN_CODE_DIGITS + 1]);
/** Makes a new join code (wiping the old one) and resets the failed-attempt count, which unlocks
 * a locked host. Call it only on the host player's request: a game that calls it by itself would
 * give a guesser unlimited attempts. @return DE_OK, DE_ERR_INVALID_ARGUMENT, DE_ERR_INTERNAL (no
 * OS randomness; the host stays locked). */
DE_API de_result de_session_lan_host_new_code(de_session_lan_host *lan);
/** Wrong join codes since the code was made. The host is locked once it reaches the limit. */
DE_API u32 de_session_lan_host_failed_attempts(const de_session_lan_host *lan);

/* ---------- Joining side: browse ---------- */

typedef struct de_session_lan_browser de_session_lan_browser;

/** A host the browser knows. */
typedef struct de_session_lan_host_info {
    char name[DE_MDNS_NAME_MAX + 1];      /**< the DNS-SD instance name */
    char address[DE_MDNS_ADDRESS_MAX];    /**< numeric `ip:port` for de_session_lan_join_create */
    de_session_lan_advert advert;
    /** Milliseconds from de_session_lan_browser_create() to the first FOUND of this host
     * (DENG-944, the discovery time of PFL-R89.AC2). Kept when the host's advert changes. */
    u32 found_after_ms;
} de_session_lan_host_info;

typedef struct de_session_lan_browser_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    de_mdns_backend mdns;                 /**< used, not owned; must have `browse` */
    const char *service_type;             /**< NULL = DE_SESSION_LAN_SERVICE_TYPE */
    /** List only hosts of this game id. NULL = every game. */
    const char *game;
} de_session_lan_browser_desc;

/** Starts the browse. Hosts with an advert that does not decode are not listed. A host is listed
 * once: by instance name, and by advert session_id when it is not 0 (a FOUND under a new name with
 * a listed session id replaces that entry, as when DNS-SD renames a host after a name conflict).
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
    /** The join code the host shows (DE_SESSION_LAN_CODE_DIGITS digits, DENG-1112). Required
     * unless skip_host_auth. Read only inside de_session_lan_join_create(); the join keeps no
     * copy, and the caller wipes its own. */
    const char *code;
    /** Opt-out: send the unauthenticated request and trust whoever answers (a device on the LAN
     * can impersonate the host). Default false. */
    bool skip_host_auth;
} de_session_lan_join_desc;

/** Opens the ticket connection. @return DE_OK; DE_ERR_INVALID_ARGUMENT (also a missing or
 *  malformed code without skip_host_auth); DE_ERR_INTERNAL (no OS randomness); the errors of
 *  de_session_udp_client_create(); DE_ERR_UNSUPPORTED (no net module). */
DE_API de_result de_session_lan_join_create(const de_session_lan_join_desc *desc,
                                            de_session_lan_join **out);
/** Wipes what it holds and frees it (and a session client nobody took). NULL is ignored. */
DE_API void de_session_lan_join_destroy(de_session_lan_join *j);
/** Runs the ticket exchange. On the reply it calls de_session_udp_client_create_from_ticket(),
 * wiping the reply, and moves to READY. With the code: a reply the host did not seal with the
 * code's key (a host that does not know the code, or a downgrade to the clear reply) is FAILED;
 * a wrong code is REFUSED with BAD_CODE. */
DE_API de_session_lan_join_state de_session_lan_join_poll(de_session_lan_join *j);
DE_API de_session_lan_refusal de_session_lan_join_refusal(const de_session_lan_join *j);
/** In READY: hands over the session client (it sends JOIN once connected; poll it and read
 * WELCOME, VIEW, REJECT and END). The caller destroys it. NULL in any other state or once taken. */
DE_API de_session_udp_client *de_session_lan_join_take_client(de_session_lan_join *j);
/** True once the host proved the join code (READY without skip_host_auth). */
DE_API bool de_session_lan_join_authenticated(const de_session_lan_join *j);

DE_EXTERN_C_END
#endif
