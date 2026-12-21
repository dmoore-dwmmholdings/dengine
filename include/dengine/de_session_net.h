/* de_session_net.h — the network transport of the session host: encrypted UDP (DENG-1086, Disegno
 * DBE-R16).
 *
 * The session host (de_session.h) owns no sockets: a transport delivers connections to an endpoint
 * (a de_session_host, or a tenant's de_session_pool) and sends what the host gives it. This header
 * is the transport for LAN and online clients. It carries each session message over the de_net
 * connection layer (src/net): a UDP socket, the connect-token handshake, XChaCha20-Poly1305 on every
 * packet, and the reliable-ordered channel with fragmentation, so a message of any size up to
 * DE_SESSION_UDP_MESSAGE_MAX arrives once, whole and in order, or the connection ends.
 *
 * Server side: de_session_udp_create() binds a socket and returns the de_session_transport for
 * de_session_host_desc.transport or de_session_pool_desc.transport. Bind the endpoint that
 * receives connections (de_session_udp_bind / _bind_endpoint), or set `route` to choose an
 * endpoint per connection from its connect token (one socket for every tenant of a pool). Call
 * de_session_udp_poll() once per loop iteration, next to de_session_host_update().
 *
 * Client side: de_session_udp_client_* connects to a server, sends JOIN and ACTION messages and
 * pops WELCOME, VIEW, REJECT and END messages (the wire protocol in de_session.h).
 *
 * Libraries (DENG-1439): the client side is in de_session_client, which every platform builds,
 * iOS included; the server side is in de_backend, which iOS does not build.
 *
 * Admission. The connection layer refuses a client before any session byte flows when its connect
 * token is forged, changed, expired or for another server key, when the client id is already
 * connected, or when the server is full. With `require_connect_token` false (the default, for a
 * LAN host) a client may connect without a token; the host still sends nothing until a valid JOIN
 * ticket (DBE-R16.AC1). Online servers set `require_connect_token`: the game backend makes connect
 * tokens with de_net_connect_token_generate() and the same server key.
 *
 * Connection ids are `(generation << 32) | (slot + 1)`: never 0, and a reused slot gets a new id.
 *
 * Threading: a transport, its clients and the endpoint it delivers to belong to one thread. Every
 * callback (on_connect, on_message, on_disconnect, route) runs inside de_session_udp_poll().
 *
 * Built only with the net module (DE_WITH_NET). Without it, the create functions return
 * DE_ERR_UNSUPPORTED and the other functions do nothing.
 *
 * This header is not part of dengine.h. */
#ifndef DE_SESSION_NET_H
#define DE_SESSION_NET_H
#include "de_base.h"
#include "de_session.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/** Size of a connect token (DE_NET_CONNECT_TOKEN_BYTES in de_net.h). */
#define DE_SESSION_UDP_TOKEN_BYTES 128u
/** Size of the server key that opens connect tokens (DE_NET_SERVER_KEY_BYTES in de_net.h). */
#define DE_SESSION_UDP_SERVER_KEY_BYTES 32u
/** Largest message either side sends (the de_net reassembly limit, 256 KiB). */
#define DE_SESSION_UDP_MESSAGE_MAX (256u * 1024u)
/** Most connections one transport accepts (the de_net slot limit). */
#define DE_SESSION_UDP_CONNECTIONS_MAX 4096u
/** Default protocol id: "DSES" and protocol version 1. Both ends must use the same id. */
#define DE_SESSION_UDP_PROTOCOL_ID 0x5345534400000001ull

/** What a connect token said about a connection, for `route`. */
typedef struct de_session_udp_peer {
    u64 client_id;  /**< the token's client id (the backend's player id); 0 for a direct connect */
    u64 token_user; /**< the token's opaque value (for example the tenant); 0 for a direct connect */
    char address[72]; /**< the client's address as text (`1.2.3.4:5`, `[::1]:5`) */
} de_session_udp_peer;

/** Chooses the endpoint for a new connection. Return false to refuse it (it is disconnected and
 * no endpoint sees it). */
typedef bool (*de_session_udp_route_fn)(void *user, const de_session_udp_peer *peer,
                                        de_session_endpoint *out);

/* ---------- Server ---------- */

typedef struct de_session_udp de_session_udp;

/** de_session_udp_create() settings. `(de_session_udp_desc){0}` is valid: an ephemeral port on
 * 127.0.0.1, 64 connections, direct connects allowed, encrypted. */
typedef struct de_session_udp_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** Numeric address to bind: `0.0.0.0:7777` for every IPv4 interface, `[::]:7777` for dual
     * stack, port 0 for an ephemeral port. NULL = `127.0.0.1:0` (this machine only). */
    const char *bind_address;
    u64 protocol_id;     /**< 0 = DE_SESSION_UDP_PROTOCOL_ID */
    u32 max_connections; /**< 0 = 64; at most DE_SESSION_UDP_CONNECTIONS_MAX */
    /** Opens connect tokens. All zero is allowed only with require_connect_token false. */
    u8 server_key[DE_SESSION_UDP_SERVER_KEY_BYTES];
    /** Refuse clients without a connect token (online servers). Default false (LAN). */
    bool require_connect_token;
    /** Dev and Debug builds only, and only when the client asks too: plaintext packets with a
     * keyed tag, for packet captures. Ignored in Release and Shipping. */
    bool disable_encryption;
    /** Idle timeout and keepalive in ms. 0 = the cvars `net.timeout_s` and `net.keepalive_ms`. */
    u32 idle_timeout_ms, keepalive_ms;
    /** How long a connection the host closed keeps sending its last messages (an END, a REJECT)
     * without the peer acknowledging any of them, before the disconnect. While acks keep
     * arriving the host keeps sending, for at most ten lingers in total. 0 = 2000. */
    u32 linger_ms;
    /** Reassembly memory per connection for client messages (JOIN and ACTION are small).
     * 0 = 64 KiB. */
    u32 reassembly_bytes;
    /** NULL = deliver every connection to the bound endpoint. */
    de_session_udp_route_fn route;
    void *route_user;
} de_session_udp_desc;

/**
 * Binds the socket and makes the transport. `*out_transport` is the value for
 * de_session_host_desc.transport (or de_session_pool_desc.transport).
 *
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL out, more than DE_SESSION_UDP_CONNECTIONS_MAX
 *         connections, require_connect_token with an all-zero key); DE_ERR_PARSE (bad address);
 *         DE_ERR_ALREADY_EXISTS (the address is in use); DE_ERR_NETWORK; DE_ERR_OUT_OF_MEMORY;
 *         DE_ERR_UNSUPPORTED (built without the net module).
 */
DE_API de_result de_session_udp_create(const de_session_udp_desc *desc, de_session_udp **out,
                                       de_session_transport *out_transport);
/** Disconnects every client (no on_disconnect calls), closes the socket and frees. Destroy the
 * host or pool first. NULL is ignored. */
DE_API void de_session_udp_destroy(de_session_udp *t);
/** Binds the host that receives connections. */
DE_API void de_session_udp_bind(de_session_udp *t, de_session_host *h);
/** Binds any endpoint (for example de_session_pool_endpoint) instead of a host. */
DE_API void de_session_udp_bind_endpoint(de_session_udp *t, const de_session_endpoint *ep);
/** Receives every waiting datagram, delivers connections and messages to the endpoints, runs the
 * timers and sends what is queued. Call it once per loop iteration. */
DE_API void de_session_udp_poll(de_session_udp *t);
/** The bound port (the ephemeral one when bind_address asked for port 0). */
DE_API u16 de_session_udp_port(const de_session_udp *t);

/** Counters, for tools and tests. */
typedef struct de_session_udp_stats {
    u32 connections;       /**< open connections an endpoint knows */
    u32 lingering;         /**< connections the host closed that are still sending */
    u64 accepted;          /**< connections delivered to an endpoint */
    u64 refused;           /**< handshakes the connection layer denied (token, full) */
    u64 dropped;           /**< datagrams dropped: malformed, unauthenticated, replayed */
    u64 messages_in;       /**< messages delivered to an endpoint */
    u64 messages_out;      /**< messages the host sent */
    u64 bytes_out;         /**< their bytes */
    size_t channel_bytes;  /**< memory of the per-connection channel state */
} de_session_udp_stats;
DE_API de_session_udp_stats de_session_udp_get_stats(const de_session_udp *t);

/* ---------- Client ---------- */

typedef struct de_session_udp_client de_session_udp_client;

typedef enum de_session_udp_client_state {
    DE_SESSION_UDP_CLIENT_CONNECTING = 0, /**< the handshake runs */
    DE_SESSION_UDP_CLIENT_CONNECTED,      /**< messages flow */
    DE_SESSION_UDP_CLIENT_CLOSED          /**< refused, timed out, or closed by either side */
} de_session_udp_client_state;

/** Why a client connection closed (de_session_udp_client_closed_reason). */
typedef enum de_session_udp_close_reason {
    DE_SESSION_UDP_CLOSE_NONE = 0,
    DE_SESSION_UDP_CLOSE_LOCAL,           /**< de_session_udp_client_close */
    DE_SESSION_UDP_CLOSE_REMOTE,          /**< the host disconnected it */
    DE_SESSION_UDP_CLOSE_TIMEOUT,         /**< nothing heard for the idle timeout */
    DE_SESSION_UDP_CLOSE_CONNECT_TIMEOUT, /**< the handshake did not finish */
    DE_SESSION_UDP_CLOSE_DENIED,          /**< the server refused the connect token or is full */
    DE_SESSION_UDP_CLOSE_ERROR            /**< socket, random source or protocol failure */
} de_session_udp_close_reason;

/** de_session_udp_client_create() settings. */
typedef struct de_session_udp_client_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** Numeric server address, `1.2.3.4:7777` or `[::1]:7777` (required). Resolve names first
     * with de_net_resolve(), off the frame thread. */
    const char *server_address;
    u64 protocol_id; /**< 0 = DE_SESSION_UDP_PROTOCOL_ID */
    /** The connect token from the game backend; all zero for a direct (LAN) connect. */
    u8 connect_token[DE_SESSION_UDP_TOKEN_BYTES];
    bool disable_encryption; /**< Dev and Debug builds only; see de_session_udp_desc */
    /** 0 = the cvars `net.connect_timeout_s`, `net.timeout_s`, `net.keepalive_ms`. */
    u32 connect_timeout_ms, idle_timeout_ms, keepalive_ms;
} de_session_udp_client_desc;

/**
 * Opens a socket on an ephemeral port of the server address's family and starts the handshake.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT; DE_ERR_PARSE (bad address); DE_ERR_NETWORK;
 *         DE_ERR_OUT_OF_MEMORY; DE_ERR_UNSUPPORTED (built without the net module).
 */
DE_API de_result de_session_udp_client_create(const de_session_udp_client_desc *desc,
                                              de_session_udp_client **out);
/** Closes (sends the disconnect at once) and frees. NULL is ignored. */
DE_API void de_session_udp_client_destroy(de_session_udp_client *c);
/** Receives, runs the timers and sends what is queued. Once per frame. */
DE_API void de_session_udp_client_poll(de_session_udp_client *c);
DE_API de_session_udp_client_state de_session_udp_client_get_state(
    const de_session_udp_client *c);
DE_API de_session_udp_close_reason de_session_udp_client_closed_reason(
    const de_session_udp_client *c);
/** Queues one reliable ordered message (sent by the next poll). DE_ERR_NOT_FOUND when not
 * connected; DE_ERR_INVALID_ARGUMENT for 0 or more than DE_SESSION_UDP_MESSAGE_MAX bytes. */
DE_API de_result de_session_udp_client_send(de_session_udp_client *c, const void *data,
                                            u32 size);
/**
 * Pops the oldest host message into `buf`. Messages that arrived before a close stay readable.
 * @return its size, 0 when none is queued, or the needed size (> cap) with nothing popped.
 */
DE_API u32 de_session_udp_client_recv(de_session_udp_client *c, void *buf, u32 cap);
/** Closes the connection (the host sees on_disconnect). */
DE_API void de_session_udp_client_close(de_session_udp_client *c);

/** Largest ticket response de_session_udp_client_create_from_ticket() reads. */
#define DE_SESSION_UDP_TICKET_RESPONSE_MAX 4096u

/** de_session_udp_client_create_from_ticket() settings. */
typedef struct de_session_udp_ticket_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** The body of the 201 reply of POST lobbies/{id}/ticket (DENG-1097): a JSON object with
     * "ticket", "connect_token" and "session_address". Not NUL-terminated; `response_len` bytes. */
    char *response;
    size_t response_len; /**< 1 to DE_SESSION_UDP_TICKET_RESPONSE_MAX */
    /** True = the helper overwrites `response` (the connect token is in it) before it returns,
     * on success and on failure. The buffer must then be writable. */
    bool wipe_response;
    u64 protocol_id;         /**< 0 = DE_SESSION_UDP_PROTOCOL_ID */
    bool disable_encryption; /**< Dev and Debug builds only; see de_session_udp_desc */
    u32 connect_timeout_ms, idle_timeout_ms, keepalive_ms; /**< 0 = the cvars */
} de_session_udp_ticket_desc;

/**
 * One call from a lobby ticket reply to a client that joins. It parses "connect_token" (base64url,
 * 128 bytes), "session_address" (`1.2.3.4:7777` or `[::1]:7777`, at most
 * DE_BACKEND_SESSION_ADDRESS_MAX bytes) and "ticket" (1 to DE_SESSION_TICKET_MAX characters),
 * opens the client like de_session_udp_client_create(), and sends JOIN with the ticket as soon as
 * the handshake completes (inside de_session_udp_client_poll()). The game then polls the client
 * and pops WELCOME, VIEW, REJECT and END as usual.
 *
 * The connect token is wiped from every buffer the helper owns (parsed copy, decoded bytes, the
 * client settings) before it returns, with a wipe the compiler cannot remove; the connection layer
 * wipes its own copy after the handshake. The ticket is wiped after JOIN is sent. With
 * `wipe_response` the reply buffer is wiped too.
 *
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL argument, empty or oversized response);
 *         DE_ERR_PARSE (not a JSON object, a field missing, not a string or oversized, a token
 *         that is not 128 bytes of base64url, a bad address, a bad ticket); and the errors of
 *         de_session_udp_client_create(). `*out` is NULL on failure.
 */
DE_API de_result de_session_udp_client_create_from_ticket(const de_session_udp_ticket_desc *desc,
                                                          de_session_udp_client **out);

DE_EXTERN_C_END
#endif
