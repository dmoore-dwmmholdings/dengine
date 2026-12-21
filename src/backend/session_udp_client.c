/* session_udp_client.c: the client of the encrypted UDP session transport (DENG-1086, DENG-1105,
 * Disegno DBE-R16).
 *
 * The same layers as the server in session_udp.c (module backend), from the other side: a
 * de_net connection-layer client, one reliable-ordered de_net channel and a FIFO of received
 * messages. It is in module session_client, which builds on iOS, so a device can join a LAN or
 * online session without the server side (DENG-1439). */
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
