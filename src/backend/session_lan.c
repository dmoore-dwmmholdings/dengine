/* session_lan.c — LAN session discovery and join tickets (DENG-1088, Disegno DBE-R16).
 *
 * The protocol and the secret handling are described in include/dengine/de_session_lan.h. In
 * short: the host advertises a public TXT record over DNS-SD (de_mdns.h), a joining device opens a
 * direct encrypted connection to it and sends TICKET_REQUEST, and the host answers with the same
 * JSON object a lobby ticket reply has (DENG-1097), so the joining device builds its session
 * client with de_session_udp_client_create_from_ticket() (DENG-1105). The connection with the
 * connect token then goes to the session host.
 *
 * The advert and request codecs work without the net module; the host and the join need it. */
#include <dengine/de_memory.h>
#include <dengine/de_session_lan.h>

#include "backend_internal.h"

#include <monocypher.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

#if DE_HAS_NET
#include <dengine/de_net.h>
#endif

#define LAN_REQUEST 0x40u
#define LAN_REPLY 0xC0u
#define LAN_REFUSED 0xC1u
#define LAN_REQUEST_VERSION 1u
/* token_user of the connect tokens a LAN host makes: "LANHOST1". The route sends a connection
 * with it to the session host; the token itself is authenticated by the host's random key. */
#define LAN_TOKEN_USER 0x4C414E484F535431ull
#define LAN_PENDING_MAX 16u
#define LAN_REPLY_MAX 1024u

/* ---------- Shared helpers ---------- */

static bool game_valid(const char *g, size_t n) {
    if (n == 0 || n > DE_SESSION_LAN_GAME_MAX)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = g[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
              c == '-'))
            return false;
    }
    return true;
}

static bool parse_u32(de_str s, u32 *out) {
    if (s.len == 0 || s.len > 10)
        return false;
    u64 v = 0;
    for (size_t i = 0; i < s.len; ++i) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9')
            return false;
        v = v * 10u + (u64)(s.ptr[i] - '0');
    }
    if (v > 0xFFFFFFFFull)
        return false;
    *out = (u32)v;
    return true;
}

/* A numeric `ip:port` or `[ipv6]:port` with a port of 1..65535. */
static bool address_parse(const char *s, size_t n, u16 *out_port) {
    if (!s || n == 0 || n >= DE_MDNS_ADDRESS_MAX)
        return false;
    size_t colon = n;
    while (colon > 0 && s[colon - 1] != ':')
        --colon;
    if (colon == 0 || colon == n)
        return false;
    u32 port = 0;
    if (!parse_u32((de_str){s + colon, n - colon}, &port) || port == 0 || port > 65535u ||
        s[colon] == '0')
        return false;
    de_str host = {s, colon - 1};
    if (host.len >= 2 && host.ptr[0] == '[') {
        if (host.ptr[host.len - 1] != ']')
            return false;
        host = (de_str){host.ptr + 1, host.len - 2};
        if (!memchr(host.ptr, ':', host.len))
            return false;
    } else if (memchr(host.ptr, ':', host.len)) {
        return false;
    }
    u8 ip[16];
    if (!de__bs_parse_ip(host, ip))
        return false;
    if (out_port)
        *out_port = (u16)port;
    return true;
}

static bool name_bytes_ok(const char *p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const u8 c = (u8)p[i];
        if (c < 0x20u || c == 0x7Fu)
            return false;
    }
    return true;
}

/* ---------- Advert ---------- */

de_result de_session_lan_advert_encode(const de_session_lan_advert *a, u8 *txt, u32 cap,
                                       u32 *out_len) {
    if (!a || !txt || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan advert: NULL argument");
    const size_t gl = strnlen(a->game, sizeof a->game);
    if (gl == sizeof a->game || !game_valid(a->game, gl))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan advert: bad game id");
    if (a->seats_total == 0 || a->seats_total > DE_SESSION_SEATS_MAX ||
        a->seats_open > a->seats_total)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan advert: bad seat counts");
    char num[6][11];
    const u32 vals[6] = {a->version ? a->version : DE_SESSION_LAN_ADVERT_VERSION, 0,
                         a->game_version, a->seats_open, a->seats_total,
                         a->protocol ? a->protocol : DE_SESSION_PROTOCOL_VERSION};
    for (u32 i = 0; i < 6; ++i)
        snprintf(num[i], sizeof num[i], "%lu", (unsigned long)vals[i]);
    const char *keys[6] = {"v", "g", "gv", "so", "st", "p"};
    u32 len = 0;
    for (u32 i = 0; i < 6; ++i) {
        const de_result r = de_mdns_txt_add(txt, cap, &len, keys[i], i == 1 ? a->game : num[i]);
        if (r != DE_OK)
            return r;
    }
    *out_len = len;
    return DE_OK;
}

de_result de_session_lan_advert_decode(const u8 *txt, u32 len, de_session_lan_advert *out) {
    if (!txt || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan advert: NULL argument");
    memset(out, 0, sizeof *out);
    if (!de_mdns_txt_valid(txt, len))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: not a TXT record");
    de_str v, g, gv, so, st, p;
    if (!de_mdns_txt_find(txt, len, "v", &v))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: no version");
    u32 version = 0;
    if (!parse_u32(v, &version))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: bad version");
    if (version != DE_SESSION_LAN_ADVERT_VERSION)
        return DE_FAIL(DE_ERR_VERSION_MISMATCH, "lan advert: version %lu",
                       (unsigned long)version);
    if (!de_mdns_txt_find(txt, len, "g", &g) || !de_mdns_txt_find(txt, len, "gv", &gv) ||
        !de_mdns_txt_find(txt, len, "so", &so) || !de_mdns_txt_find(txt, len, "st", &st) ||
        !de_mdns_txt_find(txt, len, "p", &p))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: a key is missing");
    if (!game_valid(g.ptr, g.len))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: bad game id");
    de_session_lan_advert a = {.version = version};
    if (!parse_u32(gv, &a.game_version) || !parse_u32(so, &a.seats_open) ||
        !parse_u32(st, &a.seats_total) || !parse_u32(p, &a.protocol))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: bad number");
    if (a.seats_total == 0 || a.seats_total > DE_SESSION_SEATS_MAX ||
        a.seats_open > a.seats_total)
        return DE_FAIL(DE_ERR_PARSE, "lan advert: bad seat counts");
    memcpy(a.game, g.ptr, g.len);
    *out = a;
    return DE_OK;
}

/* ---------- Ticket request ---------- */

de_result de_session_lan_request_encode(const char *address, const char *player_name, u8 *out,
                                        u32 cap, u32 *out_len) {
    if (!address || !out || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: NULL argument");
    const size_t al = strlen(address);
    const size_t nl = player_name ? strlen(player_name) : 0;
    if (!address_parse(address, al, NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: bad address");
    if (nl > DE_SESSION_LAN_PLAYER_NAME_MAX || !name_bytes_ok(player_name, nl))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: bad player name");
    const size_t total = 4u + al + nl;
    if (total > cap)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan request: buffer too small");
    out[0] = LAN_REQUEST;
    out[1] = LAN_REQUEST_VERSION;
    out[2] = (u8)al;
    memcpy(out + 3, address, al);
    out[3 + al] = (u8)nl;
    if (nl)
        memcpy(out + 4 + al, player_name, nl);
    *out_len = (u32)total;
    return DE_OK;
}

de_result de_session_lan_request_decode(const void *msg, u32 size, de_session_lan_request *out) {
    if (!msg || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: NULL argument");
    memset(out, 0, sizeof *out);
    const u8 *m = (const u8 *)msg;
    if (size < 4 || m[0] != LAN_REQUEST || m[1] != LAN_REQUEST_VERSION)
        return DE_FAIL(DE_ERR_PARSE, "lan request: wrong type or version");
    const u32 al = m[2];
    if (al == 0 || al >= DE_MDNS_ADDRESS_MAX || size < 4u + al)
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad address length");
    const u32 nl = m[3 + al];
    if (nl > DE_SESSION_LAN_PLAYER_NAME_MAX || size != 4u + al + nl)
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad length");
    if (!address_parse((const char *)m + 3, al, NULL))
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad address");
    if (!name_bytes_ok((const char *)m + 4 + al, nl))
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad player name");
    memcpy(out->address, m + 3, al);
    memcpy(out->player_name, m + 4 + al, nl);
    return DE_OK;
}

/* ---------- Browser ---------- */

struct de_session_lan_browser {
    const de_allocator *alloc;
    de_mdns_backend mdns;
    u64 browse_id;
    char game[DE_SESSION_LAN_GAME_MAX + 1];
    u32 count, generation;
    de_session_lan_host_info hosts[DE_SESSION_LAN_HOSTS_MAX];
};

static u32 browser_find(const de_session_lan_browser *b, const char *name) {
    for (u32 i = 0; i < b->count; ++i)
        if (strcmp(b->hosts[i].name, name) == 0)
            return i;
    return b->count;
}

static void browser_remove(de_session_lan_browser *b, u32 i) {
    if (i >= b->count)
        return;
    b->hosts[i] = b->hosts[--b->count];
    memset(&b->hosts[b->count], 0, sizeof b->hosts[b->count]);
    ++b->generation;
}

static void browser_event(void *user, const de_mdns_event *ev) {
    de_session_lan_browser *b = (de_session_lan_browser *)user;
    if (!ev || !ev->name || strlen(ev->name) > DE_MDNS_NAME_MAX)
        return;
    const u32 at = browser_find(b, ev->name);
    if (ev->kind == DE_MDNS_LOST) {
        browser_remove(b, at);
        return;
    }
    if (ev->kind != DE_MDNS_FOUND)
        return;
    de_session_lan_host_info info = {0};
    const bool ok =
        ev->address && address_parse(ev->address, strlen(ev->address), NULL) &&
        de_session_lan_advert_decode(ev->txt ? ev->txt : (const u8 *)"", ev->txt_len,
                                     &info.advert) == DE_OK &&
        (!b->game[0] || strcmp(b->game, info.advert.game) == 0);
    de_error_clear();
    if (!ok) { /* a host whose advert no longer qualifies leaves the list */
        browser_remove(b, at);
        return;
    }
    memcpy(info.name, ev->name, strlen(ev->name) + 1);
    memcpy(info.address, ev->address, strlen(ev->address) + 1);
    if (at < b->count) {
        if (memcmp(&b->hosts[at], &info, sizeof info) != 0) {
            b->hosts[at] = info;
            ++b->generation;
        }
        return;
    }
    if (b->count >= DE_SESSION_LAN_HOSTS_MAX)
        return;
    b->hosts[b->count++] = info;
    ++b->generation;
}

de_result de_session_lan_browser_create(const de_session_lan_browser_desc *desc,
                                        de_session_lan_browser **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan browser: NULL out");
    *out = NULL;
    const de_session_lan_browser_desc d = desc ? *desc : (de_session_lan_browser_desc){0};
    if (!d.mdns.browse)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan browser: the DNS-SD backend cannot browse");
    const char *type = d.service_type ? d.service_type : DE_SESSION_LAN_SERVICE_TYPE;
    if (!de_mdns_type_valid(type))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan browser: bad service type");
    const size_t gl = d.game ? strlen(d.game) : 0;
    if (d.game && !game_valid(d.game, gl))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan browser: bad game id");
    const de_allocator *a = d.allocator ? d.allocator : de_heap_allocator();
    de_session_lan_browser *b = DE_NEW(a, de_session_lan_browser, DE_MEM_NET);
    if (!b)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan browser");
    memset(b, 0, sizeof *b);
    b->alloc = a;
    b->mdns = d.mdns;
    if (gl)
        memcpy(b->game, d.game, gl);
    const de_result r = d.mdns.browse(d.mdns.user, type, browser_event, b, &b->browse_id);
    if (r != DE_OK) {
        DE_FREE(a, b, sizeof *b);
        return r;
    }
    *out = b;
    return DE_OK;
}

void de_session_lan_browser_destroy(de_session_lan_browser *b) {
    if (!b)
        return;
    if (b->mdns.browse_stop && b->browse_id)
        b->mdns.browse_stop(b->mdns.user, b->browse_id);
    const de_allocator *a = b->alloc;
    DE_FREE(a, b, sizeof *b);
}

void de_session_lan_browser_poll(de_session_lan_browser *b) {
    if (b && b->mdns.poll)
        b->mdns.poll(b->mdns.user);
}

u32 de_session_lan_browser_count(const de_session_lan_browser *b) { return b ? b->count : 0; }

bool de_session_lan_browser_get(const de_session_lan_browser *b, u32 i,
                                de_session_lan_host_info *out) {
    if (!b || !out || i >= b->count)
        return false;
    *out = b->hosts[i];
    return true;
}

u32 de_session_lan_browser_generation(const de_session_lan_browser *b) {
    return b ? b->generation : 0;
}

#if DE_HAS_NET

/* ---------- Host ---------- */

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
    u64 pending[LAN_PENDING_MAX]; /* open ticket connections */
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

static u64 *pending_find(de_session_lan_host *lan, u64 conn) {
    for (u32 i = 0; i < LAN_PENDING_MAX; ++i)
        if (lan->pending[i] == conn)
            return &lan->pending[i];
    return NULL;
}

static de_result ticket_on_connect(void *user, u64 conn) {
    de_session_lan_host *lan = (de_session_lan_host *)user;
    u64 *slot = pending_find(lan, 0);
    if (!slot)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan host: too many ticket requests");
    *slot = conn;
    return DE_OK;
}

static void ticket_on_disconnect(void *user, u64 conn) {
    u64 *slot = pending_find((de_session_lan_host *)user, conn);
    if (slot)
        *slot = 0;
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

static void ticket_on_message(void *user, u64 conn, const void *data, u32 size) {
    de_session_lan_host *lan = (de_session_lan_host *)user;
    if (!pending_find(lan, conn))
        return;
    de_session_lan_request req;
    u16 port = 0;
    if (de_session_lan_request_decode(data, size, &req) != DE_OK ||
        !address_parse(req.address, strlen(req.address), &port) || port != lan->port) {
        de_error_clear();
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_BAD_REQUEST);
        return;
    }
    if (!lan->host) {
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_NOT_OPEN);
        return;
    }
    u32 seat = 0;
    const bool got = lan->choose_seat
                         ? lan->choose_seat(lan->choose_seat_user, req.player_name, &seat)
                         : default_seat(lan, &seat);
    if (!got || seat >= DE_SESSION_SEATS_MAX) {
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_FULL);
        return;
    }
    u8 raw_ticket[DE_SESSION_TICKET_BYTES];
    u8 raw_token[DE_NET_CONNECT_TOKEN_BYTES];
    char ticket[DE_SESSION_TICKET_TEXT_BYTES + 1];
    char token[176];
    char reply[LAN_REPLY_MAX];
    u64 client_id = 0;
    bool ok = de_session_issue_ticket(lan->host, lan->session_id, seat, raw_ticket) == DE_OK &&
              de__backend_random(&client_id, sizeof client_id) == DE_OK;
    client_id |= 1u; /* never 0: 0 is a direct connect */
    ok = ok && de_net_connect_token_generate(lan->server_key, client_id,
                                             (u64)time(NULL) + lan->token_ttl_s,
                                             LAN_TOKEN_USER, raw_token) == DE_OK;
    int n = -1;
    if (ok) {
        ticket[de__b64url_encode(raw_ticket, sizeof raw_ticket, ticket)] = '\0';
        token[de__b64url_encode(raw_token, sizeof raw_token, token)] = '\0';
        reply[0] = (char)LAN_REPLY;
        n = snprintf(reply + 1, sizeof reply - 1,
                     "{\"ticket\":\"%s\",\"expires_in\":%lu,\"seat\":%lu,\"connect_token\":\"%s\","
                     "\"connect_expires_in\":%lu,\"session_address\":\"%s\"}",
                     ticket, (unsigned long)lan->ticket_ttl_s, (unsigned long)seat, token,
                     (unsigned long)lan->token_ttl_s, req.address);
    }
    if (n > 0 && (size_t)n < sizeof reply - 1) {
        (void)lan->transport.send(lan->transport.user, conn, reply, (u32)n + 1u);
        ++lan->tickets;
        ticket_close(lan, conn);
    } else {
        de_error_clear();
        ticket_refuse(lan, conn, DE_SESSION_LAN_REFUSED_INTERNAL);
    }
    crypto_wipe(raw_ticket, sizeof raw_ticket);
    crypto_wipe(raw_token, sizeof raw_token);
    crypto_wipe(ticket, sizeof ticket);
    crypto_wipe(token, sizeof token);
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
    lan->token_ttl_s = d.connect_token_ttl_s ? d.connect_token_ttl_s : 60u;
    lan->ticket_ttl_s = (d.ticket_ttl_ms ? d.ticket_ttl_ms : 60000u) / 1000u;
    lan->choose_seat = d.choose_seat;
    lan->choose_seat_user = d.choose_seat_user;
    lan->next_seat = d.first_remote_seat;
    de_result r = de_net_server_key_generate(lan->server_key);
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

u32 de_session_lan_host_tickets_issued(const de_session_lan_host *lan) {
    return lan ? lan->tickets : 0;
}

/* ---------- Join ---------- */

struct de_session_lan_join {
    const de_allocator *alloc;
    de_session_udp_client *ticket_conn;
    de_session_udp_client *client;
    de_session_lan_join_state state;
    de_session_lan_refusal refusal;
    bool sent;
    u32 request_len;
    u8 request[DE_SESSION_LAN_REQUEST_MAX];
    u64 protocol_id;
    bool disable_encryption;
    u32 connect_timeout_ms, idle_timeout_ms, keepalive_ms;
    char reply[DE_SESSION_UDP_TICKET_RESPONSE_MAX + 1];
};

de_result de_session_lan_join_create(const de_session_lan_join_desc *desc,
                                     de_session_lan_join **out) {
    if (!out || !desc || !desc->host_address)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan join: NULL argument");
    *out = NULL;
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_lan_join *j = DE_NEW(a, de_session_lan_join, DE_MEM_NET);
    if (!j)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan join");
    memset(j, 0, sizeof *j);
    j->alloc = a;
    j->protocol_id = desc->protocol_id;
    j->disable_encryption = desc->disable_encryption;
    j->connect_timeout_ms = desc->connect_timeout_ms;
    j->idle_timeout_ms = desc->idle_timeout_ms;
    j->keepalive_ms = desc->keepalive_ms;
    de_result r = de_session_lan_request_encode(desc->host_address, desc->player_name, j->request,
                                                sizeof j->request, &j->request_len);
    if (r == DE_OK) {
        const de_session_udp_client_desc cd = {
            .allocator = a,
            .server_address = desc->host_address,
            .protocol_id = desc->protocol_id,
            .disable_encryption = desc->disable_encryption,
            .connect_timeout_ms = desc->connect_timeout_ms,
            .idle_timeout_ms = desc->idle_timeout_ms,
            .keepalive_ms = desc->keepalive_ms,
        };
        r = de_session_udp_client_create(&cd, &j->ticket_conn);
    }
    if (r != DE_OK) {
        DE_FREE(a, j, sizeof *j);
        return r;
    }
    *out = j;
    return DE_OK;
}

void de_session_lan_join_destroy(de_session_lan_join *j) {
    if (!j)
        return;
    de_session_udp_client_destroy(j->ticket_conn);
    de_session_udp_client_destroy(j->client);
    const de_allocator *a = j->alloc;
    crypto_wipe(j, sizeof *j);
    DE_FREE(a, j, sizeof *j);
}

static de_session_lan_join_state join_end(de_session_lan_join *j, de_session_lan_join_state s) {
    de_session_udp_client_destroy(j->ticket_conn);
    j->ticket_conn = NULL;
    crypto_wipe(j->reply, sizeof j->reply);
    j->state = s;
    return s;
}

de_session_lan_join_state de_session_lan_join_poll(de_session_lan_join *j) {
    if (!j)
        return DE_SESSION_LAN_JOIN_FAILED;
    if (j->state != DE_SESSION_LAN_JOIN_PENDING)
        return j->state;
    de_session_udp_client_poll(j->ticket_conn);
    const de_session_udp_client_state cs = de_session_udp_client_get_state(j->ticket_conn);
    if (cs == DE_SESSION_UDP_CLIENT_CONNECTED && !j->sent) {
        if (de_session_udp_client_send(j->ticket_conn, j->request, j->request_len) != DE_OK)
            return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
        j->sent = true;
        de_session_udp_client_poll(j->ticket_conn);
    }
    const u32 n = de_session_udp_client_recv(j->ticket_conn, j->reply, sizeof j->reply);
    if (n > sizeof j->reply) {
        /* Larger than any reply: the host is not a LAN host. */
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    }
    if (n == 0) {
        if (cs == DE_SESSION_UDP_CLIENT_CLOSED)
            return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
        return DE_SESSION_LAN_JOIN_PENDING;
    }
    const u8 kind = (u8)j->reply[0];
    if (kind == LAN_REFUSED && n == 5) {
        const u8 *m = (const u8 *)j->reply + 1;
        j->refusal = (de_session_lan_refusal)((u32)m[0] | (u32)m[1] << 8 | (u32)m[2] << 16 |
                                              (u32)m[3] << 24);
        return join_end(j, DE_SESSION_LAN_JOIN_REFUSED);
    }
    if (kind != LAN_REPLY || n < 2)
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    const de_session_udp_ticket_desc td = {
        .allocator = j->alloc,
        .response = j->reply + 1,
        .response_len = n - 1u,
        .wipe_response = true,
        .protocol_id = j->protocol_id,
        .disable_encryption = j->disable_encryption,
        .connect_timeout_ms = j->connect_timeout_ms,
        .idle_timeout_ms = j->idle_timeout_ms,
        .keepalive_ms = j->keepalive_ms,
    };
    const de_result r = de_session_udp_client_create_from_ticket(&td, &j->client);
    if (r != DE_OK) {
        de_error_clear();
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    }
    return join_end(j, DE_SESSION_LAN_JOIN_READY);
}

#else /* !DE_HAS_NET */

struct de_session_lan_host {
    int unused;
};
struct de_session_lan_join {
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
de_result de_session_lan_join_create(const de_session_lan_join_desc *desc,
                                     de_session_lan_join **out) {
    (void)desc;
    if (out)
        *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "lan join: built without the net module");
}
void de_session_lan_join_destroy(de_session_lan_join *j) { (void)j; }
de_session_lan_join_state de_session_lan_join_poll(de_session_lan_join *j) {
    (void)j;
    return DE_SESSION_LAN_JOIN_FAILED;
}

#endif /* DE_HAS_NET */

de_session_lan_refusal de_session_lan_join_refusal(const de_session_lan_join *j) {
#if DE_HAS_NET
    return j ? j->refusal : DE_SESSION_LAN_REFUSED_NONE;
#else
    (void)j;
    return DE_SESSION_LAN_REFUSED_NONE;
#endif
}

de_session_udp_client *de_session_lan_join_take_client(de_session_lan_join *j) {
#if DE_HAS_NET
    if (!j || j->state != DE_SESSION_LAN_JOIN_READY)
        return NULL;
    de_session_udp_client *c = j->client;
    j->client = NULL;
    return c;
#else
    (void)j;
    return NULL;
#endif
}
