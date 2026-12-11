/* session_udp.c: the encrypted UDP transport of the session host (DENG-1086, Disegno DBE-R16).
 *
 * Server: one UDP socket, a de_net connection-layer server (handshake, connect tokens,
 * XChaCha20-Poly1305, keepalive and timeouts) and one de_net channel state per slot. Every
 * session message is one reliable-ordered channel message, fragmented and reassembled by the
 * channel. A message on another channel is a protocol violation and ends the connection.
 *
 * Connection-layer callbacks run inside de__net_server_update(). They only change slot states and
 * call the endpoint; kicks are deferred to the end of the poll, so the connection layer is never
 * re-entered from its own callback.
 *
 * Slot states: FREE (no endpoint knows it), OPEN (an endpoint knows it) and CLOSING (the host
 * called disconnect: nothing more is delivered, the queued messages keep being sent until the
 * peer acknowledges them all, or linger_ms passes with no acknowledged progress, or ten
 * lingers pass in total; then the slot is kicked). The endpoint gets
 * on_disconnect only for a connection that ends while OPEN.
 *
 * Client: the same layers from the other side, and a FIFO of received messages. */
#include <dengine/de_backend.h>
#include <dengine/de_memory.h>
#include <dengine/de_session_net.h>

#include "backend_internal.h"

#include <monocypher.h>

#include <string.h>

#if DE_HAS_NET

#include <dengine/de_net.h>
#include <dengine/de_platform.h>

#include "net/channel.h"
#include "net/connection.h"
#include "net/net_internal.h"

_Static_assert(DE_SESSION_UDP_TOKEN_BYTES == DE_NET_CONNECT_TOKEN_BYTES, "connect token size");
_Static_assert(DE_SESSION_UDP_SERVER_KEY_BYTES == DE__NET_KEY_BYTES, "server key size");

#define UDP_DEFAULT_CONNECTIONS 64u
#define UDP_DEFAULT_LINGER_MS 2000u
#define UDP_DEFAULT_REASSEMBLY (64u * 1024u)
#define UDP_MS 1000000ull

enum { SLOT_FREE = 0, SLOT_OPEN, SLOT_CLOSING };

typedef struct udp_slot {
    struct de_session_udp *t;
    u32 index;
    u32 generation;
    u8 state;
    bool kick;      /* kick at the end of this poll */
    bool violation; /* a message on the wrong channel: end the connection */
    u64 client_id;  /* the connect token's client id; 0 for a direct connect (DENG-1097) */
    u64 closed_ns; /* when the host disconnected a CLOSING slot */
    de__conn *chan; /* kept for the slot's next connection (bind resets it) */
    de_session_endpoint ep;
} udp_slot;

struct de_session_udp {
    const de_allocator *alloc;
    de__socket *socket;
    de__net_server *server;
    udp_slot *slots;
    u32 max;
    u64 linger_ns;
    u32 reassembly;
    de_session_endpoint ep;
    de_session_udp_route_fn route;
    void *route_user;
    u64 accepted, messages_in, messages_out, bytes_out;
};

static u64 conn_id(const udp_slot *s) {
    return ((u64)s->generation << 32) | (u64)(s->index + 1u);
}

static udp_slot *find_slot(de_session_udp *t, u64 conn) {
    const u32 low = (u32)(conn & 0xffffffffu);
    if (low == 0 || low > t->max)
        return NULL;
    udp_slot *s = &t->slots[low - 1u];
    if (s->state == SLOT_FREE || s->generation != (u32)(conn >> 32))
        return NULL;
    return s;
}

static de_result slot_send_packet(void *user, const void *data, u32 bytes) {
    udp_slot *s = (udp_slot *)user;
    return de__net_server_send(s->t->server, s->index, data, bytes);
}

/* ---------- connection-layer callbacks (inside de__net_server_update) ---------- */

static void on_net_connected(void *user, u32 index) {
    de_session_udp *t = (de_session_udp *)user;
    if (index >= t->max)
        return;
    udp_slot *s = &t->slots[index];
    const de__net_slot_info info = de__net_server_slot(t->server, index);
    *s = (udp_slot){.t = t,
                    .index = index,
                    .generation = info.generation,
                    .client_id = info.client_id,
                    .chan = s->chan};
    if (!s->chan) {
        const de__chan_desc cd = {.allocator = t->alloc,
                                  .send_packet = slot_send_packet,
                                  .send_user = s,
                                  .reassembly_pool_bytes = t->reassembly};
        if (de__chan_create(&cd, &s->chan) != DE_OK) {
            s->chan = NULL;
            s->kick = true;
            return;
        }
    }
    if (de__net_server_bind_channels(t->server, index, s->chan) != DE_OK) {
        s->kick = true;
        return;
    }
    de_session_endpoint ep = t->ep;
    if (t->route) {
        de_session_udp_peer peer = {.client_id = info.client_id, .token_user = info.user};
        de_net_address_to_string(&info.address, peer.address, sizeof peer.address);
        if (!t->route(t->route_user, &peer, &ep))
            ep = (de_session_endpoint){0};
    }
    if (!ep.on_connect || !ep.on_message) {
        s->kick = true;
        return;
    }
    s->ep = ep;
    s->state = SLOT_OPEN;
    if (ep.on_connect(ep.user, conn_id(s)) != DE_OK) {
        /* The endpoint refused it: it does not know the connection, so no on_disconnect. */
        s->state = SLOT_FREE;
        s->kick = true;
        return;
    }
    t->accepted++;
}

static void slot_ended(de_session_udp *t, u32 index) {
    if (index >= t->max)
        return;
    udp_slot *s = &t->slots[index];
    const u8 was = s->state;
    const u64 id = conn_id(s);
    s->state = SLOT_FREE;
    s->kick = false;
    if (was == SLOT_OPEN && s->ep.on_disconnect)
        s->ep.on_disconnect(s->ep.user, id);
}

static void on_net_disconnected(void *user, u32 index, de__net_end_reason why, u8 detail) {
    (void)why;
    (void)detail;
    slot_ended((de_session_udp *)user, index);
}

static void on_net_timed_out(void *user, u32 index, de__net_end_reason why) {
    (void)why;
    slot_ended((de_session_udp *)user, index);
}

/* ---------- transport (what the host calls) ---------- */

static de_result udp_send(void *user, u64 conn, const void *data, u32 size) {
    de_session_udp *t = (de_session_udp *)user;
    udp_slot *s = find_slot(t, conn);
    if (!s || s->state != SLOT_OPEN || !s->chan)
        return DE_FAIL(DE_ERR_NETWORK, "session connection %llu is closed",
                       (unsigned long long)conn);
    const de_result r = de__chan_send(s->chan, DE_CHANNEL_RELIABLE_ORDERED, data, size);
    if (r != DE_OK)
        return DE_FAIL(r, "session connection %llu: message of %u bytes not queued",
                       (unsigned long long)conn, size);
    t->messages_out++;
    t->bytes_out += size;
    return DE_OK;
}

static void udp_disconnect(void *user, u64 conn) {
    de_session_udp *t = (de_session_udp *)user;
    udp_slot *s = find_slot(t, conn);
    if (!s || s->state != SLOT_OPEN)
        return;
    s->state = SLOT_CLOSING;
    s->closed_ns = de_time_now_ns();
}

static u64 udp_peer_id(void *user, u64 conn) {
    const udp_slot *s = find_slot((de_session_udp *)user, conn);
    return s && s->state == SLOT_OPEN ? s->client_id : 0;
}

/* ---------- server ---------- */

static void deliver(void *user, de_channel channel, const void *data, u32 bytes) {
    udp_slot *s = (udp_slot *)user;
    if (s->state != SLOT_OPEN || s->violation)
        return; /* the host closed it, or it already broke the protocol */
    if (channel != DE_CHANNEL_RELIABLE_ORDERED) {
        s->violation = true;
        return;
    }
    s->t->messages_in++;
    s->ep.on_message(s->ep.user, conn_id(s), data, bytes);
}

static void kick_slot(de_session_udp *t, udp_slot *s) {
    s->state = SLOT_FREE; /* the LOCAL disconnected callback then finds nothing to report */
    s->kick = false;
    s->violation = false;
    if (de__net_server_slot(t->server, s->index).state != DE__NET_SLOT_FREE &&
        de__net_server_slot(t->server, s->index).generation == s->generation)
        de__net_server_kick(t->server, s->index, 0);
}

void de_session_udp_poll(de_session_udp *t) {
    if (!t)
        return;
    de__net_server_update(t->server);
    const u64 now = de_time_now_ns();
    for (u32 i = 0; i < t->max; ++i) {
        udp_slot *s = &t->slots[i];
        if (s->state == SLOT_OPEN && s->chan) {
            de__chan_receive(s->chan, deliver, s);
            if (s->violation) {
                const u64 id = conn_id(s);
                const de_session_endpoint ep = s->ep;
                kick_slot(t, s);
                if (ep.on_disconnect)
                    ep.on_disconnect(ep.user, id);
                continue;
            }
        }
        if (s->kick) {
            kick_slot(t, s);
            continue;
        }
        if (s->state == SLOT_FREE || !s->chan)
            continue;
        (void)de__conn_write_packets(s->chan, now);
        if (s->state == SLOT_CLOSING) {
            if (de__chan_drain_done(s->chan, s->closed_ns, now, t->linger_ns))
                kick_slot(t, s);
        }
    }
}

de_result de_session_udp_create(const de_session_udp_desc *desc, de_session_udp **out,
                                de_session_transport *out_transport) {
    if (!out || !out_transport)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_udp_create: NULL out");
    *out = NULL;
    const de_session_udp_desc d = desc ? *desc : (de_session_udp_desc){0};
    const u32 max = d.max_connections ? d.max_connections : UDP_DEFAULT_CONNECTIONS;
    if (max > DE_SESSION_UDP_CONNECTIONS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_udp_create: %u connections (max %u)",
                       max, DE_SESSION_UDP_CONNECTIONS_MAX);
    if (d.require_connect_token) {
        u8 any = 0;
        for (u32 i = 0; i < DE_SESSION_UDP_SERVER_KEY_BYTES; ++i)
            any |= d.server_key[i];
        if (!any)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_session_udp_create: connect tokens need a server key");
    }
    de_net_address bind = de_net_address_loopback(DE_NET_FAMILY_IPV4, 0);
    if (d.bind_address && de_net_address_parse(d.bind_address, &bind) != DE_OK)
        return DE_FAIL(DE_ERR_PARSE, "de_session_udp_create: bad bind address '%s'",
                       d.bind_address);
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    de_session_udp *t = DE_NEW(a, de_session_udp, DE_MEM_NET);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_session_udp");
    memset(t, 0, sizeof *t);
    t->alloc = a;
    t->max = max;
    t->linger_ns = (u64)(d.linger_ms ? d.linger_ms : UDP_DEFAULT_LINGER_MS) * UDP_MS;
    t->reassembly = d.reassembly_bytes ? d.reassembly_bytes : UDP_DEFAULT_REASSEMBLY;
    t->route = d.route;
    t->route_user = d.route_user;
    t->slots = (udp_slot *)DE_ALLOC(a, sizeof(udp_slot) * max, DE_ALIGNOF(udp_slot), DE_MEM_NET);
    if (!t->slots) {
        DE_FREE(a, t, sizeof *t);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_session_udp slots");
    }
    memset(t->slots, 0, sizeof(udp_slot) * max);
    de_result r = de__udp_open(&bind, NULL, a, &t->socket);
    if (r != DE_OK) {
        DE_FREE(a, t->slots, sizeof(udp_slot) * max);
        DE_FREE(a, t, sizeof *t);
        return DE_FAIL_WRAP(r, "de_session_udp_create: cannot bind '%s'",
                            d.bind_address ? d.bind_address : "127.0.0.1:0");
    }
    de__net_server_desc sd = {
        .allocator = a,
        .socket = t->socket,
        .protocol_id = d.protocol_id ? d.protocol_id : DE_SESSION_UDP_PROTOCOL_ID,
        .max_peers = max,
        .deny_direct_connect = d.require_connect_token,
        .disable_encryption = d.disable_encryption,
        .idle_timeout_ms = d.idle_timeout_ms,
        .keepalive_ms = d.keepalive_ms,
        .callbacks = {.connected = on_net_connected,
                      .disconnected = on_net_disconnected,
                      .timed_out = on_net_timed_out,
                      .user = t}};
    memcpy(sd.server_key, d.server_key, sizeof sd.server_key);
    r = de__net_server_create(&sd, &t->server);
    memset(sd.server_key, 0, sizeof sd.server_key);
    if (r != DE_OK) {
        de__socket_close(t->socket);
        DE_FREE(a, t->slots, sizeof(udp_slot) * max);
        DE_FREE(a, t, sizeof *t);
        return DE_FAIL_WRAP(r, "de_session_udp_create: connection layer");
    }
    for (u32 i = 0; i < max; ++i) {
        t->slots[i].t = t;
        t->slots[i].index = i;
    }
    *out = t;
    *out_transport = (de_session_transport){
        .send = udp_send, .disconnect = udp_disconnect, .user = t, .peer_id = udp_peer_id};
    return DE_OK;
}

void de_session_udp_destroy(de_session_udp *t) {
    if (!t)
        return;
    for (u32 i = 0; i < t->max; ++i) {
        udp_slot *s = &t->slots[i];
        if (s->state != SLOT_FREE || s->kick)
            kick_slot(t, s);
        (void)de__net_server_bind_channels(t->server, i, NULL);
    }
    de__net_server_destroy(t->server);
    for (u32 i = 0; i < t->max; ++i)
        if (t->slots[i].chan)
            de__chan_destroy(t->slots[i].chan);
    de__socket_close(t->socket);
    const de_allocator *a = t->alloc;
    DE_FREE(a, t->slots, sizeof(udp_slot) * t->max);
    DE_FREE(a, t, sizeof *t);
}

void de_session_udp_bind(de_session_udp *t, de_session_host *h) {
    if (t && h)
        t->ep = de_session_host_endpoint(h);
}

void de_session_udp_bind_endpoint(de_session_udp *t, const de_session_endpoint *ep) {
    if (t && ep)
        t->ep = *ep;
}

u16 de_session_udp_port(const de_session_udp *t) {
    return t ? t->socket->local.port : 0;
}

de_session_udp_stats de_session_udp_get_stats(const de_session_udp *t) {
    de_session_udp_stats st = {0};
    if (!t)
        return st;
    for (u32 i = 0; i < t->max; ++i) {
        const udp_slot *s = &t->slots[i];
        if (s->state == SLOT_OPEN)
            st.connections++;
        else if (s->state == SLOT_CLOSING)
            st.lingering++;
        if (s->chan)
            st.channel_bytes += de__chan_get_stats(s->chan).allocated_bytes;
    }
    const de__net_conn_stats *ns = de__net_server_stats(t->server);
    st.accepted = t->accepted;
    st.refused = ns->denied;
    st.dropped = de__net_conn_stats_dropped(ns);
    st.messages_in = t->messages_in;
    st.messages_out = t->messages_out;
    st.bytes_out = t->bytes_out;
    return st;
}

/* ---------- client ---------- */

typedef struct udp_msg {
    struct udp_msg *next;
    u32 size;
    u8 data[1]; /* payload; the allocation adds `size` bytes to sizeof (sized storage) */
} udp_msg;

struct de_session_udp_client {
    const de_allocator *alloc;
    de__socket *socket;
    de__net_client *client;
    de__conn *chan;
    bool bound, closed, violation;
    de_session_udp_close_reason reason;
    udp_msg *head, *tail;
    u8 join[2 + DE_SESSION_TICKET_MAX]; /* the JOIN of create_from_ticket until it is sent */
    u32 join_size;                      /* 0 = nothing pending */
};

static de_result client_send_packet(void *user, const void *data, u32 bytes) {
    return de__net_client_send(((de_session_udp_client *)user)->client, data, bytes);
}

static void client_connected(void *user, u32 slot) {
    (void)slot;
    de_session_udp_client *c = (de_session_udp_client *)user;
    if (de__net_client_bind_channels(c->client, c->chan) == DE_OK)
        c->bound = true;
}

static void client_enqueue(void *user, de_channel channel, const void *data, u32 bytes) {
    de_session_udp_client *c = (de_session_udp_client *)user;
    if (channel != DE_CHANNEL_RELIABLE_ORDERED) {
        c->violation = true;
        return;
    }
    udp_msg *m = (udp_msg *)DE_ALLOC(c->alloc, sizeof *m + bytes, DE_ALIGNOF(udp_msg), DE_MEM_NET);
    if (!m) {
        c->violation = true; /* a lost message breaks the ordered stream: end the connection */
        return;
    }
    m->next = NULL;
    m->size = bytes;
    if (bytes)
        memcpy(m->data, data, bytes);
    if (c->tail)
        c->tail->next = m;
    else
        c->head = m;
    c->tail = m;
}

static de_session_udp_close_reason map_reason(de__net_end_reason r) {
    switch (r) {
    case DE__NET_END_LOCAL: return DE_SESSION_UDP_CLOSE_LOCAL;
    case DE__NET_END_REMOTE: return DE_SESSION_UDP_CLOSE_REMOTE;
    case DE__NET_END_TIMEOUT: return DE_SESSION_UDP_CLOSE_TIMEOUT;
    case DE__NET_END_CONNECT_TIMEOUT: return DE_SESSION_UDP_CLOSE_CONNECT_TIMEOUT;
    case DE__NET_END_DENIED: return DE_SESSION_UDP_CLOSE_DENIED;
    case DE__NET_END_ERROR: return DE_SESSION_UDP_CLOSE_ERROR;
    default: return DE_SESSION_UDP_CLOSE_NONE;
    }
}

static void client_check_closed(de_session_udp_client *c) {
    if (c->closed)
        return;
    const de__net_client_state st = de__net_client_get_state(c->client);
    if (st == DE__NET_CLIENT_DISCONNECTED || st == DE__NET_CLIENT_DISCONNECTING) {
        c->closed = true;
        c->reason = map_reason(de__net_client_end_reason(c->client, NULL));
        if (c->reason == DE_SESSION_UDP_CLOSE_NONE)
            c->reason = DE_SESSION_UDP_CLOSE_ERROR;
    }
}

de_result de_session_udp_client_create(const de_session_udp_client_desc *desc,
                                       de_session_udp_client **out) {
    if (!out || !desc || !desc->server_address)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_udp_client_create: NULL argument");
    *out = NULL;
    de_net_address server;
    if (de_net_address_parse(desc->server_address, &server) != DE_OK || server.port == 0)
        return DE_FAIL(DE_ERR_PARSE, "de_session_udp_client_create: bad server address '%s'",
                       desc->server_address);
    /* A loopback server is reached from a loopback socket; anything else from every interface. */
    const de_net_address lo = de_net_address_loopback((de_net_family)server.family, server.port);
    const de_net_address bind = de_net_address_equal(&lo, &server)
                                    ? de_net_address_loopback((de_net_family)server.family, 0)
                                    : de_net_address_any((de_net_family)server.family, 0);
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_udp_client *c = DE_NEW(a, de_session_udp_client, DE_MEM_NET);
    if (!c)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_session_udp_client");
    memset(c, 0, sizeof *c);
    c->alloc = a;
    de_result r = de__udp_open(&bind, NULL, a, &c->socket);
    if (r != DE_OK) {
        DE_FREE(a, c, sizeof *c);
        return DE_FAIL_WRAP(r, "de_session_udp_client_create: socket");
    }
    const de__chan_desc cd = {.allocator = a, .send_packet = client_send_packet, .send_user = c};
    r = de__chan_create(&cd, &c->chan);
    if (r == DE_OK) {
        const de__net_client_desc nd = {
            .allocator = a,
            .socket = c->socket,
            .protocol_id = desc->protocol_id ? desc->protocol_id : DE_SESSION_UDP_PROTOCOL_ID,
            .disable_encryption = desc->disable_encryption,
            .connect_timeout_ms = desc->connect_timeout_ms,
            .idle_timeout_ms = desc->idle_timeout_ms,
            .keepalive_ms = desc->keepalive_ms,
            .callbacks = {.connected = client_connected, .user = c}};
        r = de__net_client_create(&nd, &c->client);
    }
    if (r == DE_OK) {
        u8 any = 0;
        for (u32 i = 0; i < DE_SESSION_UDP_TOKEN_BYTES; ++i)
            any |= desc->connect_token[i];
        r = de__net_client_connect(c->client, &server, any ? desc->connect_token : NULL);
    }
    if (r != DE_OK) {
        de_session_udp_client_destroy(c);
        return DE_FAIL_WRAP(r, "de_session_udp_client_create: connect to '%s'",
                            desc->server_address);
    }
    *out = c;
    return DE_OK;
}

void de_session_udp_client_destroy(de_session_udp_client *c) {
    if (!c)
        return;
    crypto_wipe(c->join, sizeof c->join);
    if (c->client) {
        if (de__net_client_get_state(c->client) != DE__NET_CLIENT_DISCONNECTED)
            de__net_client_disconnect(c->client, 0);
        (void)de__net_client_bind_channels(c->client, NULL);
        de__net_client_destroy(c->client);
    }
    if (c->chan)
        de__chan_destroy(c->chan);
    if (c->socket)
        de__socket_close(c->socket);
    while (c->head) {
        udp_msg *m = c->head;
        c->head = m->next;
        DE_FREE(c->alloc, m, sizeof *m + m->size);
    }
    DE_FREE(c->alloc, c, sizeof *c);
}

void de_session_udp_client_poll(de_session_udp_client *c) {
    if (!c || !c->client)
        return;
    de__net_client_update(c->client);
    /* Messages that arrived with the host's disconnect are still in the channel: drain first. */
    if (c->bound)
        de__chan_receive(c->chan, client_enqueue, c);
    if (c->violation && !c->closed) {
        de__net_client_disconnect(c->client, 0);
        c->closed = true;
        c->reason = DE_SESSION_UDP_CLOSE_ERROR;
    }
    client_check_closed(c);
    if (c->join_size && !c->closed &&
        de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CONNECTED) {
        const de_result jr = de__chan_send(c->chan, DE_CHANNEL_RELIABLE_ORDERED, c->join,
                                           c->join_size);
        crypto_wipe(c->join, sizeof c->join);
        c->join_size = 0;
        if (jr != DE_OK) {
            de_error_clear();
            de__net_client_disconnect(c->client, 0);
            c->closed = true;
            c->reason = DE_SESSION_UDP_CLOSE_ERROR;
        }
    }
    if (!c->closed && de__net_client_get_state(c->client) == DE__NET_CLIENT_CONNECTED && c->bound)
        (void)de__conn_write_packets(c->chan, de_time_now_ns());
}

de_session_udp_client_state de_session_udp_client_get_state(const de_session_udp_client *c) {
    if (!c || c->closed)
        return DE_SESSION_UDP_CLIENT_CLOSED;
    const de__net_client_state st = de__net_client_get_state(c->client);
    if (st == DE__NET_CLIENT_CONNECTED && c->bound)
        return DE_SESSION_UDP_CLIENT_CONNECTED;
    if (st == DE__NET_CLIENT_SENDING_REQUEST || st == DE__NET_CLIENT_SENDING_RESPONSE ||
        st == DE__NET_CLIENT_CONNECTED)
        return DE_SESSION_UDP_CLIENT_CONNECTING;
    return DE_SESSION_UDP_CLIENT_CLOSED;
}

de_session_udp_close_reason de_session_udp_client_closed_reason(const de_session_udp_client *c) {
    if (!c)
        return DE_SESSION_UDP_CLOSE_NONE;
    if (c->closed)
        return c->reason;
    const de__net_client_state st = de__net_client_get_state(c->client);
    if (st == DE__NET_CLIENT_DISCONNECTED || st == DE__NET_CLIENT_DISCONNECTING)
        return map_reason(de__net_client_end_reason(c->client, NULL));
    return DE_SESSION_UDP_CLOSE_NONE;
}

de_result de_session_udp_client_send(de_session_udp_client *c, const void *data, u32 size) {
    if (!c || !data || size == 0 || size > DE_SESSION_UDP_MESSAGE_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_udp_client_send: %u bytes", size);
    if (de_session_udp_client_get_state(c) != DE_SESSION_UDP_CLIENT_CONNECTED)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_session_udp_client_send: not connected");
    return de__chan_send(c->chan, DE_CHANNEL_RELIABLE_ORDERED, data, size);
}

u32 de_session_udp_client_recv(de_session_udp_client *c, void *buf, u32 cap) {
    if (!c || !c->head)
        return 0;
    udp_msg *m = c->head;
    if (m->size > cap || (m->size && !buf))
        return m->size;
    const u32 size = m->size;
    if (size)
        memcpy(buf, m->data, size);
    c->head = m->next;
    if (!c->head)
        c->tail = NULL;
    DE_FREE(c->alloc, m, sizeof *m + size);
    return size;
}

void de_session_udp_client_close(de_session_udp_client *c) {
    if (!c || !c->client || c->closed)
        return;
    de__net_client_disconnect(c->client, 0);
    c->closed = true;
    c->reason = DE_SESSION_UDP_CLOSE_LOCAL;
}


/* ---- lobby ticket reply -> client (DENG-1105) ---- */

#define TICKET_TOKEN_TEXT_MAX 192u /* base64url text of 128 bytes is 171 */

/* Copies the string member `key` into `out` (NUL-terminated); false when missing, not a string,
 * empty, holds a NUL or does not fit. */
static bool ticket_field(const de_backend_json *root, const char *key, char *out, size_t cap,
                         size_t *len) {
    const de_str v = de_backend_json_string(de_backend_json_get(root, key));
    if (!v.ptr || v.len == 0 || v.len >= cap || memchr(v.ptr, '\0', v.len))
        return false;
    memcpy(out, v.ptr, v.len);
    out[v.len] = '\0';
    *len = v.len;
    return true;
}

static bool ticket_text_ok(const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const char ch = s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_'))
            return false;
    }
    return true;
}

de_result de_session_udp_client_create_from_ticket(const de_session_udp_ticket_desc *desc,
                                                   de_session_udp_client **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_session_udp_client_create_from_ticket: NULL");
    *out = NULL;
    if (!desc || !desc->response || desc->response_len == 0 ||
        desc->response_len > DE_SESSION_UDP_TICKET_RESPONSE_MAX) {
        if (desc && desc->response && desc->wipe_response && desc->response_len &&
            desc->response_len <= DE_SESSION_UDP_TICKET_RESPONSE_MAX)
            crypto_wipe(desc->response, desc->response_len);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_session_udp_client_create_from_ticket: bad response buffer");
    }
    char token_text[TICKET_TOKEN_TEXT_MAX];
    char address[DE_BACKEND_SESSION_ADDRESS_MAX + 1];
    char ticket[DE_SESSION_TICKET_MAX + 1];
    size_t token_len = 0, address_len = 0, ticket_len = 0, decoded = 0;
    de_session_udp_client_desc cd;
    memset(&cd, 0, sizeof cd);
    de_backend_json_doc *doc = NULL;
    const de_backend_json *root = NULL;
    de_net_address probe;
    de_result r = DE_OK;
    const char *why = NULL;

    r = de_backend_json_parse(desc->allocator, (de_str){desc->response, desc->response_len}, 4,
                              &doc, NULL);
    if (r != DE_OK) {
        de_error_clear();
        r = DE_ERR_PARSE;
        why = "the response is not JSON";
        goto done;
    }
    root = de_backend_json_doc_root(doc);
    if (de_backend_json_type_of(root) != DE_BACKEND_JSON_OBJECT) {
        r = DE_ERR_PARSE;
        why = "the response is not an object";
        goto done;
    }
    if (!ticket_field(root, "connect_token", token_text, sizeof token_text, &token_len)) {
        r = DE_ERR_PARSE;
        why = "connect_token is missing, not a string or too long";
        goto done;
    }
    { /* The parsed document holds its own copy of the token: wipe it now. */
        const de_str raw = de_backend_json_string(de_backend_json_get(root, "connect_token"));
        crypto_wipe((void *)raw.ptr, raw.len);
    }
    if (!ticket_field(root, "session_address", address, sizeof address, &address_len)) {
        r = DE_ERR_PARSE;
        why = "session_address is missing, not a string or too long";
        goto done;
    }
    if (!ticket_field(root, "ticket", ticket, sizeof ticket, &ticket_len) ||
        !ticket_text_ok(ticket, ticket_len)) {
        r = DE_ERR_PARSE;
        why = "ticket is missing, not a string, too long or not base64url";
        goto done;
    }
    if (!de__b64url_decode((de_str){token_text, token_len}, cd.connect_token,
                           sizeof cd.connect_token, &decoded) ||
        decoded != DE_SESSION_UDP_TOKEN_BYTES) {
        r = DE_ERR_PARSE;
        why = "connect_token is not 128 bytes of base64url";
        goto done;
    }
    if (de_net_address_parse(address, &probe) != DE_OK || probe.port == 0) {
        de_error_clear();
        r = DE_ERR_PARSE;
        why = "session_address is not an IPv4 or [IPv6] address with a port";
        goto done;
    }
    cd.allocator = desc->allocator;
    cd.server_address = address;
    cd.protocol_id = desc->protocol_id;
    cd.disable_encryption = desc->disable_encryption;
    cd.connect_timeout_ms = desc->connect_timeout_ms;
    cd.idle_timeout_ms = desc->idle_timeout_ms;
    cd.keepalive_ms = desc->keepalive_ms;
    r = de_session_udp_client_create(&cd, out);
    if (r == DE_OK) {
        de_session_udp_client *c = *out;
        c->join[0] = 1; /* JOIN (de_session.h) */
        c->join[1] = (u8)ticket_len;
        memcpy(c->join + 2, ticket, ticket_len);
        c->join_size = (u32)(2 + ticket_len);
    }
done:
    crypto_wipe(token_text, sizeof token_text);
    crypto_wipe(ticket, sizeof ticket);
    crypto_wipe(cd.connect_token, sizeof cd.connect_token);
    de_backend_json_doc_destroy(doc);
    if (desc->wipe_response)
        crypto_wipe(desc->response, desc->response_len);
    if (why)
        return DE_FAIL(r, "de_session_udp_client_create_from_ticket: %s", why);
    return r;
}

#else /* !DE_HAS_NET */

de_result de_session_udp_create(const de_session_udp_desc *desc, de_session_udp **out,
                                de_session_transport *out_transport) {
    (void)desc;
    if (out)
        *out = NULL;
    if (out_transport)
        *out_transport = (de_session_transport){0};
    return DE_FAIL(DE_ERR_UNSUPPORTED, "de_session_udp_create: built without the net module");
}
void de_session_udp_destroy(de_session_udp *t) {
    (void)t;
}
void de_session_udp_bind(de_session_udp *t, de_session_host *h) {
    (void)t;
    (void)h;
}
void de_session_udp_bind_endpoint(de_session_udp *t, const de_session_endpoint *ep) {
    (void)t;
    (void)ep;
}
void de_session_udp_poll(de_session_udp *t) {
    (void)t;
}
u16 de_session_udp_port(const de_session_udp *t) {
    (void)t;
    return 0;
}
de_session_udp_stats de_session_udp_get_stats(const de_session_udp *t) {
    (void)t;
    return (de_session_udp_stats){0};
}
de_result de_session_udp_client_create(const de_session_udp_client_desc *desc,
                                       de_session_udp_client **out) {
    (void)desc;
    if (out)
        *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "de_session_udp_client_create: built without the net module");
}
de_result de_session_udp_client_create_from_ticket(const de_session_udp_ticket_desc *desc,
                                                   de_session_udp_client **out) {
    if (desc && desc->response && desc->wipe_response && desc->response_len &&
        desc->response_len <= DE_SESSION_UDP_TICKET_RESPONSE_MAX)
        crypto_wipe(desc->response, desc->response_len);
    if (out)
        *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "de_session_udp_client_create_from_ticket: built without the net module");
}
void de_session_udp_client_destroy(de_session_udp_client *c) {
    (void)c;
}
void de_session_udp_client_poll(de_session_udp_client *c) {
    (void)c;
}
de_session_udp_client_state de_session_udp_client_get_state(const de_session_udp_client *c) {
    (void)c;
    return DE_SESSION_UDP_CLIENT_CLOSED;
}
de_session_udp_close_reason de_session_udp_client_closed_reason(const de_session_udp_client *c) {
    (void)c;
    return DE_SESSION_UDP_CLOSE_ERROR;
}
de_result de_session_udp_client_send(de_session_udp_client *c, const void *data, u32 size) {
    (void)c;
    (void)data;
    (void)size;
    return DE_ERR_UNSUPPORTED;
}
u32 de_session_udp_client_recv(de_session_udp_client *c, void *buf, u32 cap) {
    (void)c;
    (void)buf;
    (void)cap;
    return 0;
}
void de_session_udp_client_close(de_session_udp_client *c) {
    (void)c;
}

#endif /* DE_HAS_NET */
