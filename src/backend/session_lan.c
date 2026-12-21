/* session_lan.c — the host side of LAN sessions (DENG-1088, Disegno DBE-R16).
 *
 * The protocol and the secret handling are described in include/dengine/de_session_lan.h. In
 * short: the host advertises a public TXT record over DNS-SD (de_mdns.h), a joining device opens a
 * direct encrypted connection to it and sends TICKET_REQUEST, and the host answers with the same
 * JSON object a lobby ticket reply has (DENG-1097), so the joining device builds its session
 * client with de_session_udp_client_create_from_ticket() (DENG-1105). The connection with the
 * connect token then goes to the session host.
 *
 * Host authentication (DENG-1112): CPace over the ticket connection, keyed by the join code the
 * host shows, seals the reply (the header has the protocol and the threat model).
 *
 * The codecs, the browser, the join and the CPace helpers are in session_lan_client.c (module
 * session_client, DENG-1439), so that iOS, which has no backend module, can find and join a
 * host. The host needs the net module. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* strnlen under -std=c11 */
#endif
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session_lan.h>

#include "backend_internal.h"
#include "session_lan_internal.h"

#include <monocypher.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

#if DE_HAS_NET
#include <dengine/de_net.h>
#endif

#if DE_HAS_NET

/* ---------- Host ---------- */

/* An open ticket connection. Once CHALLENGE is sent it holds the expected confirm mac and the
 * reply key; both are wiped when the connection ends. */
typedef struct lan_pending {
    u64 conn;
    bool challenged;
    de_session_lan_request req;
    u8 confirm[LAN_KEY];
    u8 reply_key[LAN_KEY];
} lan_pending;

struct de_session_lan_host {
    const de_allocator *alloc;
    de_session_udp *udp;
    de_session_transport transport;
    de_session_host *host;
    u32 session_id;
    u8 server_key[DE_SESSION_UDP_SERVER_KEY_BYTES];
    de_mdns_backend mdns;
    u64 advert_id;
    char name[DE_MDNS_NAME_MAX + 1];
    char type[DE_MDNS_TYPE_MAX + 1];
    de_session_lan_advert advert;
    u16 port;
    u32 token_ttl_s, ticket_ttl_s;
    de_session_lan_seat_fn choose_seat;
    void *choose_seat_user;
    u32 next_seat;
    u32 tickets;
    bool allow_unauthenticated;
    u32 max_failed, failed;
    char code[DE_SESSION_LAN_CODE_DIGITS + 1];
    lan_pending pending[LAN_PENDING_MAX];
};

static de_result lan_advertise(de_session_lan_host *lan) {
    if (!lan->mdns.advertise)
        return DE_OK;
    u8 txt[DE_MDNS_TXT_MAX];
    u32 len = 0;
    DE_TRY(de_session_lan_advert_encode(&lan->advert, txt, sizeof txt, &len));
    if (lan->advert_id && lan->mdns.withdraw) {
        lan->mdns.withdraw(lan->mdns.user, lan->advert_id);
        lan->advert_id = 0;
    }
    const de_mdns_service svc = {lan->name, lan->type, lan->port, txt, len};
    return lan->mdns.advertise(lan->mdns.user, &svc, &lan->advert_id);
}

/* A uniform code: rejection sampling below the largest multiple of 10^6 under 2^32. */
static bool lan_make_code(de_session_lan_host *lan) {
    u32 v = 0;
    do {
        if (de__backend_random(&v, sizeof v) != DE_OK)
            return false;
    } while (v >= 4294000000u);
    v %= 1000000u;
    for (u32 i = DE_SESSION_LAN_CODE_DIGITS; i-- > 0; v /= 10u)
        lan->code[i] = (char)('0' + v % 10u);
    lan->code[DE_SESSION_LAN_CODE_DIGITS] = '\0';
    crypto_wipe(&v, sizeof v);
    return true;
}

static lan_pending *pending_find(de_session_lan_host *lan, u64 conn) {
    for (u32 i = 0; i < LAN_PENDING_MAX; ++i)
        if (lan->pending[i].conn == conn)
            return &lan->pending[i];
    return NULL;
}

static de_result ticket_on_connect(void *user, u64 conn) {
    de_session_lan_host *lan = (de_session_lan_host *)user;
    lan_pending *slot = pending_find(lan, 0);
    if (!slot)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan host: too many ticket requests");
    slot->conn = conn;
    return DE_OK;
}

static void ticket_on_disconnect(void *user, u64 conn) {
    lan_pending *slot = pending_find((de_session_lan_host *)user, conn);
    if (slot)
        crypto_wipe(slot, sizeof *slot);
}

static void ticket_close(de_session_lan_host *lan, u64 conn) {
    ticket_on_disconnect(lan, conn);
    lan->transport.disconnect(lan->transport.user, conn);
}

static void ticket_refuse(de_session_lan_host *lan, u64 conn, de_session_lan_refusal why) {
    const u8 m[5] = {LAN_REFUSED, (u8)why, (u8)(why >> 8), (u8)(why >> 16), (u8)(why >> 24)};
    (void)lan->transport.send(lan->transport.user, conn, m, sizeof m);
    ticket_close(lan, conn);
}

static bool default_seat(de_session_lan_host *lan, u32 *out) {
    if (lan->next_seat >= lan->advert.seats_total)
        return false;
    *out = lan->next_seat++;
    return true;
}

/* Picks the seat and writes the ticket reply JSON into `json`. Returns its length, or 0 after
 * refusing the connection (FULL or INTERNAL). */
static u32 ticket_make(de_session_lan_host *lan, u64 conn, const de_session_lan_request *req,
                       char json[DE__SESSION_LAN_BODY_MAX + 1]) {
    u32 seat = 0;
    const bool got = lan->choose_seat
                         ? lan->choose_seat(lan->choose_seat_user, req->player_name, &seat)
                         : default_seat(lan, &seat);
    if (!got || seat >= DE_SESSION_SEATS_MAX) {
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_FULL);
        return 0;
    }
    u8 raw_ticket[DE_SESSION_TICKET_BYTES];
    u8 raw_token[DE_NET_CONNECT_TOKEN_BYTES];
    char ticket[DE_SESSION_TICKET_TEXT_BYTES + 1];
    char token[176];
    u64 client_id = 0;
    bool ok = de_session_issue_ticket(lan->host, lan->session_id, seat, raw_ticket) == DE_OK &&
              de__backend_random(&client_id, sizeof client_id) == DE_OK;
    if (ok) /* DENG-1396: every device shows this name; an unusable name is dropped, not refused */
        if (de_session_set_seat_name(lan->host, lan->session_id, seat, req->player_name) != DE_OK)
            de_error_clear();
    client_id |= 1u; /* never 0: 0 is a direct connect */
    ok = ok && de_net_connect_token_generate(lan->server_key, client_id,
                                             (u64)time(NULL) + lan->token_ttl_s,
                                             LAN_TOKEN_USER, raw_token) == DE_OK;
    int n = -1;
    if (ok) {
        ticket[de__b64url_encode(raw_ticket, sizeof raw_ticket, ticket)] = '\0';
        token[de__b64url_encode(raw_token, sizeof raw_token, token)] = '\0';
        n = snprintf(json, DE__SESSION_LAN_BODY_MAX + 1,
                     "{\"ticket\":\"%s\",\"expires_in\":%lu,\"seat\":%lu,\"connect_token\":\"%s\","
                     "\"connect_expires_in\":%lu,\"session_address\":\"%s\"}",
                     ticket, (unsigned long)lan->ticket_ttl_s, (unsigned long)seat, token,
                     (unsigned long)lan->token_ttl_s, req->address);
    }
    crypto_wipe(raw_ticket, sizeof raw_ticket);
    crypto_wipe(raw_token, sizeof raw_token);
    crypto_wipe(ticket, sizeof ticket);
    crypto_wipe(token, sizeof token);
    if (n <= 0 || (u32)n > DE__SESSION_LAN_BODY_MAX) {
        de_error_clear();
        crypto_wipe(json, DE__SESSION_LAN_BODY_MAX + 1);
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_INTERNAL);
        return 0;
    }
    return (u32)n;
}

/* TICKET_REQUEST version 2: answer with CHALLENGE and keep the keys for CONFIRM. */
static void ticket_challenge(de_session_lan_host *lan, lan_pending *p, const void *data,
                             u32 size) {
    u8 g[32], y[32], msg[1 + 32];
    msg[0] = LAN_CHALLENGE;
    de__lan_generator(g, lan->code, &p->req);
    const bool ok = de__lan_share(y, msg + 1, g) &&
                    de__lan_keys(y, p->req.share, (const u8 *)data, size, msg + 1, p->confirm,
                             p->reply_key);
    crypto_wipe(g, sizeof g);
    crypto_wipe(y, sizeof y);
    if (!ok) { /* a low-order client share, or no randomness */
        ticket_refuse(lan, p->conn, DE_SESSION_LAN_REFUSED_BAD_REQUEST);
        return;
    }
    p->challenged = true;
    (void)lan->transport.send(lan->transport.user, p->conn, msg, sizeof msg);
}

/* CONFIRM: a constant-time check of the mac, then the reply sealed with the reply key. */
static void ticket_confirm(de_session_lan_host *lan, lan_pending *p, const de__session_lan_msg *m) {
    const u64 conn = p->conn;
    if (lan->failed >= lan->max_failed) { /* another connection used the last attempt */
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_LOCKED);
        return;
    }
    if (crypto_verify32(m->key, p->confirm) != 0) {
        ++lan->failed;
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_BAD_CODE);
        return;
    }
    u8 key[LAN_KEY];
    memcpy(key, p->reply_key, sizeof key);
    const de_session_lan_request req = p->req;
    char json[DE__SESSION_LAN_BODY_MAX + 1];
    const u32 n = ticket_make(lan, conn, &req, json);
    if (n) {
        u8 out[1u + LAN_NONCE + LAN_TAG + DE__SESSION_LAN_BODY_MAX];
        out[0] = LAN_SEALED;
        if (de__backend_random(out + 1, LAN_NONCE) == DE_OK) {
            crypto_aead_lock(out + 1 + LAN_NONCE + LAN_TAG, out + 1 + LAN_NONCE, key, out + 1,
                             out, 1, (const u8 *)json, n);
            (void)lan->transport.send(lan->transport.user, conn, out,
                                      1u + LAN_NONCE + LAN_TAG + n);
            ++lan->tickets;
            ticket_close(lan, conn);
        } else {
            de_error_clear();
            ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_INTERNAL);
        }
        crypto_wipe(out, sizeof out);
    }
    crypto_wipe(json, sizeof json);
    crypto_wipe(key, sizeof key);
}

static void ticket_on_message(void *user, u64 conn, const void *data, u32 size) {
    de_session_lan_host *lan = (de_session_lan_host *)user;
    lan_pending *p = pending_find(lan, conn);
    if (!p || conn == 0)
        return;
    if (p->challenged) {
        de__session_lan_msg m;
        if (!de__session_lan_msg_parse(data, size, &m) || m.type != LAN_CONFIRM)
            ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_BAD_REQUEST);
        else
            ticket_confirm(lan, p, &m);
        return;
    }
    u16 port = 0;
    if (de_session_lan_request_decode(data, size, &p->req) != DE_OK ||
        !de__lan_address_parse(p->req.address, strlen(p->req.address), &port) || port != lan->port) {
        de_error_clear();
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_BAD_REQUEST);
        return;
    }
    const bool auth = p->req.version == LAN_REQUEST_VERSION_AUTH;
    if (!auth && !lan->allow_unauthenticated) {
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_AUTH_REQUIRED);
        return;
    }
    if (!lan->host) {
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_NOT_OPEN);
        return;
    }
    if (auth) {
        if (lan->failed >= lan->max_failed)
            ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_LOCKED);
        else
            ticket_challenge(lan, p, data, size);
        return;
    }
    /* The unauthenticated opt-out: the reply JSON in clear inside the connection. */
    const de_session_lan_request req = p->req;
    char reply[LAN_REPLY_MAX + 1];
    const u32 n = ticket_make(lan, conn, &req, reply + 1);
    if (n) {
        reply[0] = (char)LAN_REPLY;
        (void)lan->transport.send(lan->transport.user, conn, reply, n + 1u);
        ++lan->tickets;
        ticket_close(lan, conn);
    }
    crypto_wipe(reply, sizeof reply);
}

static bool lan_route(void *user, const de_session_udp_peer *peer, de_session_endpoint *out) {
    de_session_lan_host *lan = (de_session_lan_host *)user;
    if (peer->client_id == 0 && peer->token_user == 0) {
        *out = (de_session_endpoint){ticket_on_connect, ticket_on_message, ticket_on_disconnect,
                                     lan};
        return true;
    }
    if (peer->token_user != LAN_TOKEN_USER || !lan->host)
        return false;
    *out = de_session_host_endpoint(lan->host);
    return true;
}

de_result de_session_lan_host_create(const de_session_lan_host_desc *desc,
                                     de_session_lan_host **out,
                                     de_session_transport *out_transport) {
    if (!out || !out_transport)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan host: NULL out");
    *out = NULL;
    const de_session_lan_host_desc d = desc ? *desc : (de_session_lan_host_desc){0};
    const char *name = d.name ? d.name : "DEngine host";
    const char *type = d.service_type ? d.service_type : DE_SESSION_LAN_SERVICE_TYPE;
    if (!de_mdns_name_valid(name) || !de_mdns_type_valid(type))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan host: bad name or service type");
    u8 probe[DE_MDNS_TXT_MAX];
    u32 probe_len = 0;
    DE_TRY(de_session_lan_advert_encode(&d.advert, probe, sizeof probe, &probe_len));
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    de_session_lan_host *lan = DE_NEW(a, de_session_lan_host, DE_MEM_NET);
    if (!lan)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan host");
    memset(lan, 0, sizeof *lan);
    lan->alloc = a;
    lan->mdns = d.mdns;
    memcpy(lan->name, name, strlen(name) + 1);
    memcpy(lan->type, type, strlen(type) + 1);
    lan->advert = d.advert;
    if (!lan->advert.version)
        lan->advert.version = DE_SESSION_LAN_ADVERT_VERSION;
    if (!lan->advert.protocol)
        lan->advert.protocol = DE_SESSION_PROTOCOL_VERSION;
    while (!lan->advert.session_id) /* DENG-944: a random public id when the game gives none */
        if (de__backend_random(&lan->advert.session_id, sizeof lan->advert.session_id) != DE_OK)
            break;
    lan->token_ttl_s = d.connect_token_ttl_s ? d.connect_token_ttl_s : 60u;
    lan->ticket_ttl_s = (d.ticket_ttl_ms ? d.ticket_ttl_ms : 60000u) / 1000u;
    lan->choose_seat = d.choose_seat;
    lan->choose_seat_user = d.choose_seat_user;
    lan->next_seat = d.first_remote_seat;
    lan->allow_unauthenticated = d.allow_unauthenticated;
    lan->max_failed = d.max_failed_attempts ? d.max_failed_attempts
                                            : DE_SESSION_LAN_AUTH_ATTEMPTS_DEFAULT;
    de_result r = lan_make_code(lan) ? DE_OK
                                     : DE_FAIL(DE_ERR_INTERNAL, "lan host: no randomness");
    if (r == DE_OK)
        r = de_net_server_key_generate(lan->server_key);
    if (r == DE_OK) {
        de_session_udp_desc ud = {
            .allocator = a,
            .bind_address = d.bind_address ? d.bind_address : "0.0.0.0:0",
            .protocol_id = d.protocol_id,
            .max_connections = d.max_connections,
            .disable_encryption = d.disable_encryption,
            .idle_timeout_ms = d.idle_timeout_ms,
            .keepalive_ms = d.keepalive_ms,
            .route = lan_route,
            .route_user = lan,
        };
        memcpy(ud.server_key, lan->server_key, sizeof ud.server_key);
        r = de_session_udp_create(&ud, &lan->udp, &lan->transport);
        crypto_wipe(ud.server_key, sizeof ud.server_key);
    }
    if (r == DE_OK) {
        lan->port = de_session_udp_port(lan->udp);
        r = lan_advertise(lan);
    }
    if (r != DE_OK) {
        de_session_lan_host_destroy(lan);
        return r;
    }
    *out = lan;
    *out_transport = lan->transport;
    return DE_OK;
}

void de_session_lan_host_destroy(de_session_lan_host *lan) {
    if (!lan)
        return;
    if (lan->advert_id && lan->mdns.withdraw)
        lan->mdns.withdraw(lan->mdns.user, lan->advert_id);
    de_session_udp_destroy(lan->udp);
    const de_allocator *a = lan->alloc;
    crypto_wipe(lan, sizeof *lan);
    DE_FREE(a, lan, sizeof *lan);
}

void de_session_lan_host_bind(de_session_lan_host *lan, de_session_host *h, u32 session_id) {
    if (!lan)
        return;
    lan->host = h;
    lan->session_id = session_id;
}

de_result de_session_lan_host_set_seats(de_session_lan_host *lan, u32 seats_open,
                                        u32 seats_total) {
    if (!lan || seats_total == 0 || seats_total > DE_SESSION_SEATS_MAX || seats_open > seats_total)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan host: bad seat counts");
    lan->advert.seats_open = seats_open;
    lan->advert.seats_total = seats_total;
    return lan_advertise(lan);
}

void de_session_lan_host_poll(de_session_lan_host *lan) {
    if (lan)
        de_session_udp_poll(lan->udp);
}

u16 de_session_lan_host_port(const de_session_lan_host *lan) { return lan ? lan->port : 0; }

bool de_session_lan_host_advert(const de_session_lan_host *lan, de_session_lan_advert *out) {
    if (!lan || !out)
        return false;
    *out = lan->advert;
    return true;
}

u32 de_session_lan_host_tickets_issued(const de_session_lan_host *lan) {
    return lan ? lan->tickets : 0;
}

bool de_session_lan_host_code(const de_session_lan_host *lan,
                              char out[DE_SESSION_LAN_CODE_DIGITS + 1]) {
    if (!lan || !out)
        return false;
    memcpy(out, lan->code, DE_SESSION_LAN_CODE_DIGITS + 1);
    return true;
}

de_result de_session_lan_host_new_code(de_session_lan_host *lan) {
    if (!lan)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan host: NULL");
    crypto_wipe(lan->code, sizeof lan->code);
    if (!lan_make_code(lan)) {
        de_error_clear();
        lan->failed = lan->max_failed; /* no code: stay locked */
        return DE_FAIL(DE_ERR_INTERNAL, "lan host: no randomness for a join code");
    }
    lan->failed = 0;
    return DE_OK;
}

u32 de_session_lan_host_failed_attempts(const de_session_lan_host *lan) {
    return lan ? lan->failed : 0;
}

#else /* !DE_HAS_NET */

struct de_session_lan_host {
    int unused;
};

de_result de_session_lan_host_create(const de_session_lan_host_desc *desc,
                                     de_session_lan_host **out,
                                     de_session_transport *out_transport) {
    (void)desc, (void)out_transport;
    if (out)
        *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "lan host: built without the net module");
}
void de_session_lan_host_destroy(de_session_lan_host *lan) { (void)lan; }
void de_session_lan_host_bind(de_session_lan_host *lan, de_session_host *h, u32 session_id) {
    (void)lan, (void)h, (void)session_id;
}
de_result de_session_lan_host_set_seats(de_session_lan_host *lan, u32 seats_open,
                                        u32 seats_total) {
    (void)lan, (void)seats_open, (void)seats_total;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "lan host: built without the net module");
}
void de_session_lan_host_poll(de_session_lan_host *lan) { (void)lan; }
u16 de_session_lan_host_port(const de_session_lan_host *lan) {
    (void)lan;
    return 0;
}
u32 de_session_lan_host_tickets_issued(const de_session_lan_host *lan) {
    (void)lan;
    return 0;
}
bool de_session_lan_host_advert(const de_session_lan_host *lan, de_session_lan_advert *out) {
    (void)lan, (void)out;
    return false;
}
bool de_session_lan_host_code(const de_session_lan_host *lan,
                              char out[DE_SESSION_LAN_CODE_DIGITS + 1]) {
    (void)lan, (void)out;
    return false;
}
de_result de_session_lan_host_new_code(de_session_lan_host *lan) {
    (void)lan;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "lan host: built without the net module");
}
u32 de_session_lan_host_failed_attempts(const de_session_lan_host *lan) {
    (void)lan;
    return 0;
}

#endif /* DE_HAS_NET */
