/* session_lan_client.c — the joining side of LAN sessions (DENG-1088, DENG-1439, Disegno DBE-R16).
 *
 * The protocol and the secret handling are described in include/dengine/de_session_lan.h. This
 * file is the part a joining device needs: the advert and request codecs, the ticket connection
 * message parser, the browser (DNS-SD, de_mdns.h) and the join (TICKET_REQUEST, the CPace host
 * authentication of DENG-1112, and the ticket reply that de_session_udp_client_create_from_ticket()
 * turns into a session client). It is in module session_client, which builds on iOS; the host
 * side is session_lan.c in module backend, which does not (DENG-1439).
 *
 * The codecs and the browser work without the net module; the join needs it. */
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

/* A numeric `ip:port` or `[ipv6]:port` with a port of 1..65535. An IPv6 address may end in
 * `%scope`, a decimal interface index (DENG-1111): `[fe80::1%4]:7777`. */
/* 1..16 hex digits, not 0 (the advert's `id`). */
static bool parse_id(de_str s, u64 *out) {
    if (s.len == 0 || s.len > 16)
        return false;
    u64 v = 0;
    for (size_t i = 0; i < s.len; ++i) {
        const char c = s.ptr[i];
        u32 d;
        if (c >= '0' && c <= '9')
            d = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f')
            d = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            d = (u32)(c - 'A' + 10);
        else
            return false;
        v = (v << 4) | d;
    }
    *out = v;
    return v != 0;
}

bool de__lan_address_parse(const char *s, size_t n, u16 *out_port) {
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
        const char *pct = memchr(host.ptr, '%', host.len);
        if (pct) {
            u32 scope = 0;
            const size_t keep = (size_t)(pct - host.ptr);
            if (!parse_u32((de_str){pct + 1, host.len - keep - 1}, &scope) || keep == 0)
                return false;
            host.len = keep;
        }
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
    if (a->session_id) { /* DENG-944: the public session id, lowercase hex */
        char id[17];
        snprintf(id, sizeof id, "%llx", (unsigned long long)a->session_id);
        DE_TRY(de_mdns_txt_add(txt, cap, &len, "id", id));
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
    de_str id;
    if (de_mdns_txt_find(txt, len, "id", &id) && !parse_id(id, &a.session_id))
        return DE_FAIL(DE_ERR_PARSE, "lan advert: bad session id");
    memcpy(a.game, g.ptr, g.len);
    *out = a;
    return DE_OK;
}

/* ---------- Ticket request ---------- */

static de_result request_write(const char *address, const char *player_name, const u8 *sid,
                               const u8 *share, u8 *out, u32 cap, u32 *out_len) {
    const size_t al = strlen(address);
    const size_t nl = player_name ? strlen(player_name) : 0;
    if (!de__lan_address_parse(address, al, NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: bad address");
    if (nl > DE_SESSION_LAN_PLAYER_NAME_MAX || !name_bytes_ok(player_name, nl))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: bad player name");
    const size_t auth = share ? DE_SESSION_LAN_SID_BYTES + DE_SESSION_LAN_SHARE_BYTES : 0u;
    const size_t total = 4u + auth + al + nl;
    if (total > cap)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan request: buffer too small");
    out[0] = LAN_REQUEST;
    out[1] = share ? LAN_REQUEST_VERSION_AUTH : LAN_REQUEST_VERSION;
    u8 *p = out + 2;
    if (share) {
        memcpy(p, sid, DE_SESSION_LAN_SID_BYTES);
        memcpy(p + DE_SESSION_LAN_SID_BYTES, share, DE_SESSION_LAN_SHARE_BYTES);
        p += auth;
    }
    p[0] = (u8)al;
    memcpy(p + 1, address, al);
    p[1 + al] = (u8)nl;
    if (nl)
        memcpy(p + 2 + al, player_name, nl);
    *out_len = (u32)total;
    return DE_OK;
}

de_result de_session_lan_request_encode(const char *address, const char *player_name, u8 *out,
                                        u32 cap, u32 *out_len) {
    if (!address || !out || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: NULL argument");
    return request_write(address, player_name, NULL, NULL, out, cap, out_len);
}

de_result de_session_lan_request_encode_auth(const char *address, const char *player_name,
                                             const u8 sid[DE_SESSION_LAN_SID_BYTES],
                                             const u8 share[DE_SESSION_LAN_SHARE_BYTES], u8 *out,
                                             u32 cap, u32 *out_len) {
    if (!address || !sid || !share || !out || !out_len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: NULL argument");
    return request_write(address, player_name, sid, share, out, cap, out_len);
}

de_result de_session_lan_request_decode(const void *msg, u32 size, de_session_lan_request *out) {
    if (!msg || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: NULL argument");
    memset(out, 0, sizeof *out);
    const u8 *m = (const u8 *)msg;
    if (size < 4 || m[0] != LAN_REQUEST ||
        (m[1] != LAN_REQUEST_VERSION && m[1] != LAN_REQUEST_VERSION_AUTH))
        return DE_FAIL(DE_ERR_PARSE, "lan request: wrong type or version");
    const u32 auth = m[1] == LAN_REQUEST_VERSION_AUTH
                         ? DE_SESSION_LAN_SID_BYTES + DE_SESSION_LAN_SHARE_BYTES
                         : 0u;
    if (size < 4u + auth)
        return DE_FAIL(DE_ERR_PARSE, "lan request: too short");
    const u8 *p = m + 2 + auth;
    const u32 rest = size - 2u - auth; /* address_len .. end, at least 2 */
    const u32 al = p[0];
    if (al == 0 || al >= DE_MDNS_ADDRESS_MAX || rest < 2u + al)
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad address length");
    const u32 nl = p[1 + al];
    if (nl > DE_SESSION_LAN_PLAYER_NAME_MAX || rest != 2u + al + nl)
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad length");
    if (!de__lan_address_parse((const char *)p + 1, al, NULL))
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad address");
    if (!name_bytes_ok((const char *)p + 2 + al, nl))
        return DE_FAIL(DE_ERR_PARSE, "lan request: bad player name");
    memcpy(out->address, p + 1, al);
    memcpy(out->player_name, p + 2 + al, nl);
    out->version = m[1];
    if (auth) {
        memcpy(out->sid, m + 2, DE_SESSION_LAN_SID_BYTES);
        memcpy(out->share, m + 2 + DE_SESSION_LAN_SID_BYTES, DE_SESSION_LAN_SHARE_BYTES);
    }
    return DE_OK;
}

/* ---------- Ticket connection messages (DENG-1112) ---------- */

bool de__session_lan_msg_parse(const void *msg, u32 size, de__session_lan_msg *out) {
    if (!out)
        return false;
    memset(out, 0, sizeof *out);
    const u8 *m = (const u8 *)msg;
    if (!m || size == 0)
        return false;
    out->type = m[0];
    switch (m[0]) {
    case LAN_REPLY: /* the clear JSON reply (unauthenticated join) */
        if (size < 2 || size > 1u + DE__SESSION_LAN_BODY_MAX)
            return false;
        out->body = m + 1;
        out->body_len = size - 1u;
        return true;
    case LAN_REFUSED:
        if (size != 5)
            return false;
        out->refusal = (u32)m[1] | (u32)m[2] << 8 | (u32)m[3] << 16 | (u32)m[4] << 24;
        return true;
    case LAN_CHALLENGE:
    case LAN_CONFIRM:
        if (size != 1u + LAN_KEY)
            return false;
        out->key = m + 1;
        return true;
    case LAN_SEALED:
        if (size < 1u + LAN_NONCE + LAN_TAG + 1u ||
            size > 1u + LAN_NONCE + LAN_TAG + DE__SESSION_LAN_BODY_MAX)
            return false;
        out->nonce = m + 1;
        out->tag = m + 1 + LAN_NONCE;
        out->body = m + 1 + LAN_NONCE + LAN_TAG;
        out->body_len = size - (1u + LAN_NONCE + LAN_TAG);
        return true;
    default:
        return false;
    }
}

/* ---------- Browser ---------- */

struct de_session_lan_browser {
    const de_allocator *alloc;
    de_mdns_backend mdns;
    u64 browse_id;
    char game[DE_SESSION_LAN_GAME_MAX + 1];
    u32 count, generation;
    u64 created_ns;
    de_session_lan_host_info hosts[DE_SESSION_LAN_HOSTS_MAX];
};

static u32 browser_find(const de_session_lan_browser *b, const char *name) {
    for (u32 i = 0; i < b->count; ++i)
        if (strcmp(b->hosts[i].name, name) == 0)
            return i;
    return b->count;
}

static u32 browser_find_id(const de_session_lan_browser *b, u64 id) {
    for (u32 i = 0; id && i < b->count; ++i)
        if (b->hosts[i].advert.session_id == id)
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
    u32 at = browser_find(b, ev->name);
    if (ev->kind == DE_MDNS_LOST) {
        browser_remove(b, at);
        return;
    }
    if (ev->kind != DE_MDNS_FOUND)
        return;
    de_session_lan_host_info info = {0};
    const bool ok =
        ev->address && de__lan_address_parse(ev->address, strlen(ev->address), NULL) &&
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
    if (at >= b->count) /* DENG-944: the same session under a new instance name */
        at = browser_find_id(b, info.advert.session_id);
    if (at < b->count) {
        info.found_after_ms = b->hosts[at].found_after_ms;
        if (memcmp(&b->hosts[at], &info, sizeof info) != 0) {
            b->hosts[at] = info;
            ++b->generation;
        }
        return;
    }
    if (b->count >= DE_SESSION_LAN_HOSTS_MAX)
        return;
    const u64 ms = (de_time_now_ns() - b->created_ns) / 1000000u;
    info.found_after_ms = ms > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)ms;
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
    b->created_ns = de_time_now_ns();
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

/* ---------- CPace with the join code (DENG-1112) ---------- */

/* Domain separation for every hash of the LAN PAKE. */
static const char k_lan_dsi[] = "DEngine LAN CPace X25519 BLAKE2b v1";

static bool code_valid(const char *code) {
    if (!code)
        return false;
    for (u32 i = 0; i < DE_SESSION_LAN_CODE_DIGITS; ++i)
        if (code[i] < '0' || code[i] > '9')
            return false;
    return code[DE_SESSION_LAN_CODE_DIGITS] == '\0';
}

static void absorb(crypto_blake2b_ctx *c, const void *p, size_t n) {
    const u8 len[2] = {(u8)n, (u8)(n >> 8)};
    crypto_blake2b_update(c, len, sizeof len);
    crypto_blake2b_update(c, (const u8 *)p, n);
}

/* The CPace generator: the code, the session id and the channel (dialed address, player name)
 * hashed and mapped onto Curve25519 with Elligator2. */
void de__lan_generator(u8 g[32], const char *code, const de_session_lan_request *r) {
    crypto_blake2b_ctx c;
    u8 h[32];
    crypto_blake2b_init(&c, sizeof h);
    absorb(&c, k_lan_dsi, sizeof k_lan_dsi - 1u);
    absorb(&c, "gen", 3);
    absorb(&c, code, DE_SESSION_LAN_CODE_DIGITS);
    absorb(&c, r->sid, sizeof r->sid);
    absorb(&c, r->address, strlen(r->address));
    absorb(&c, r->player_name, strlen(r->player_name));
    crypto_blake2b_final(&c, h);
    crypto_elligator_map(g, h);
    crypto_wipe(h, sizeof h);
    crypto_wipe(&c, sizeof c);
}

static bool all_zero(const u8 k[32]) {
    static const u8 zero[32] = {0};
    return crypto_verify32(k, zero) == 0;
}

/* A random scalar and its share y*g. False when the OS has no randomness. */
bool de__lan_share(u8 y[32], u8 share[32], const u8 g[32]) {
    if (de__backend_random(y, 32) != DE_OK) {
        de_error_clear();
        return false;
    }
    crypto_x25519(share, y, g);
    return !all_zero(share);
}

/* From the X25519 result K, the whole request and the host share: the client's confirm mac and
 * the key that seals the reply. False (nothing derived) when K is all zero (a low-order share). */
bool de__lan_keys(const u8 y[32], const u8 other[32], const u8 *request, u32 request_len,
                     const u8 host_share[32], u8 confirm[LAN_KEY], u8 reply_key[LAN_KEY]) {
    u8 k[32], isk[64];
    crypto_x25519(k, y, other);
    const bool ok = !all_zero(k);
    if (ok) {
        crypto_blake2b_ctx c;
        crypto_blake2b_init(&c, sizeof isk);
        absorb(&c, k_lan_dsi, sizeof k_lan_dsi - 1u);
        absorb(&c, "isk", 3);
        absorb(&c, k, sizeof k);
        absorb(&c, request, request_len);
        absorb(&c, host_share, 32);
        crypto_blake2b_final(&c, isk);
        crypto_wipe(&c, sizeof c);
        crypto_blake2b_keyed(confirm, LAN_KEY, isk, sizeof isk, (const u8 *)"client confirm", 14);
        crypto_blake2b_keyed(reply_key, LAN_KEY, isk, sizeof isk, (const u8 *)"host reply", 10);
    }
    crypto_wipe(k, sizeof k);
    crypto_wipe(isk, sizeof isk);
    return ok;
}

/* ---------- Join ---------- */

struct de_session_lan_join {
    const de_allocator *alloc;
    de_session_udp_client *ticket_conn;
    de_session_udp_client *client;
    de_session_lan_join_state state;
    de_session_lan_refusal refusal;
    bool sent;
    bool auth;          /* authenticate the host with the code (the default) */
    bool confirmed;     /* CONFIRM sent; only SEALED_REPLY may follow */
    bool authenticated; /* the host sealed the reply with the code's key */
    u32 request_len;
    u8 request[DE_SESSION_LAN_REQUEST_MAX];
    u8 secret[32];         /* the CPace scalar until CHALLENGE */
    u8 reply_key[LAN_KEY]; /* from CHALLENGE until the reply */
    u64 protocol_id;
    bool disable_encryption;
    u32 connect_timeout_ms, idle_timeout_ms, keepalive_ms;
    char reply[DE_SESSION_UDP_TICKET_RESPONSE_MAX + 1];
};

/* The authenticated request: a random sid, the generator from the code, a random scalar and its
 * share. The code is read here only; nothing derived from it but the scalar's share is kept. */
static de_result join_request_auth(de_session_lan_join *j, const de_session_lan_join_desc *d) {
    de_session_lan_request r = {0};
    const size_t al = strlen(d->host_address);
    const size_t nl = d->player_name ? strlen(d->player_name) : 0;
    if (al >= sizeof r.address || nl >= sizeof r.player_name)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan join: bad address or player name");
    memcpy(r.address, d->host_address, al);
    if (nl)
        memcpy(r.player_name, d->player_name, nl);
    if (de__backend_random(r.sid, sizeof r.sid) != DE_OK)
        return DE_FAIL(DE_ERR_INTERNAL, "lan join: no randomness");
    u8 g[32], share[32];
    de__lan_generator(g, d->code, &r);
    const bool ok = de__lan_share(j->secret, share, g);
    crypto_wipe(g, sizeof g);
    de_result res = ok ? DE_OK : DE_FAIL(DE_ERR_INTERNAL, "lan join: no randomness");
    if (res == DE_OK)
        res = de_session_lan_request_encode_auth(d->host_address, d->player_name, r.sid, share,
                                                 j->request, sizeof j->request, &j->request_len);
    crypto_wipe(&r, sizeof r);
    return res;
}

de_result de_session_lan_join_create(const de_session_lan_join_desc *desc,
                                     de_session_lan_join **out) {
    if (!out || !desc || !desc->host_address)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan join: NULL argument");
    *out = NULL;
    if (!desc->skip_host_auth && !code_valid(desc->code))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan join: the join code must be %u digits",
                       (unsigned)DE_SESSION_LAN_CODE_DIGITS);
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_lan_join *j = DE_NEW(a, de_session_lan_join, DE_MEM_NET);
    if (!j)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "lan join");
    memset(j, 0, sizeof *j);
    j->alloc = a;
    j->auth = !desc->skip_host_auth;
    j->protocol_id = desc->protocol_id;
    j->disable_encryption = desc->disable_encryption;
    j->connect_timeout_ms = desc->connect_timeout_ms;
    j->idle_timeout_ms = desc->idle_timeout_ms;
    j->keepalive_ms = desc->keepalive_ms;
    de_result r = j->auth ? DE_OK
                          : de_session_lan_request_encode(desc->host_address, desc->player_name,
                                                          j->request, sizeof j->request,
                                                          &j->request_len);
    /* Check the address before the PAKE: a bad one is the caller's error, not ours. */
    if (r == DE_OK && j->auth)
        r = de__lan_address_parse(desc->host_address, strlen(desc->host_address), NULL)
                ? join_request_auth(j, desc)
                : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "lan request: bad address");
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
        crypto_wipe(j, sizeof *j);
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
    crypto_wipe(j->secret, sizeof j->secret);
    crypto_wipe(j->reply_key, sizeof j->reply_key);
    crypto_wipe(j->request, sizeof j->request);
    j->state = s;
    return s;
}

/* CHALLENGE: derive the keys, forget the scalar, send CONFIRM. */
static de_session_lan_join_state join_confirm(de_session_lan_join *j, const u8 host_share[32]) {
    u8 msg[1 + LAN_KEY];
    msg[0] = LAN_CONFIRM;
    const bool ok = de__lan_keys(j->secret, host_share, j->request, j->request_len, host_share,
                             msg + 1, j->reply_key);
    crypto_wipe(j->secret, sizeof j->secret);
    if (!ok || de_session_udp_client_send(j->ticket_conn, msg, sizeof msg) != DE_OK) {
        crypto_wipe(msg, sizeof msg);
        de_error_clear();
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    }
    crypto_wipe(msg, sizeof msg);
    j->confirmed = true;
    de_session_udp_client_poll(j->ticket_conn);
    return DE_SESSION_LAN_JOIN_PENDING;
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
    de__session_lan_msg m;
    if (!j->sent || !de__session_lan_msg_parse(j->reply, n, &m))
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    if (m.type == LAN_REFUSED) { /* not authenticated: it can only make the join fail */
        j->refusal = (de_session_lan_refusal)m.refusal;
        return join_end(j, DE_SESSION_LAN_JOIN_REFUSED);
    }
    char *json = NULL; /* wiped by create_from_ticket */
    u32 json_len = 0;
    char plain[DE__SESSION_LAN_BODY_MAX];
    if (j->auth) {
        if (m.type == LAN_CHALLENGE && !j->confirmed)
            return join_confirm(j, m.key);
        /* Anything but the sealed reply after CONFIRM (a clear TICKET_REPLY included: a
         * downgrade) fails, and so does a reply sealed with another key. */
        if (m.type != LAN_SEALED || !j->confirmed ||
            crypto_aead_unlock((u8 *)plain, m.tag, j->reply_key, m.nonce, (const u8 *)j->reply,
                               1, m.body, m.body_len) != 0)
            return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
        json = plain;
        json_len = m.body_len;
    } else {
        if (m.type != LAN_REPLY)
            return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
        json = j->reply + (m.body - (const u8 *)j->reply);
        json_len = m.body_len;
    }
    const de_session_udp_ticket_desc td = {
        .allocator = j->alloc,
        .response = json,
        .response_len = json_len,
        .wipe_response = true,
        .protocol_id = j->protocol_id,
        .disable_encryption = j->disable_encryption,
        .connect_timeout_ms = j->connect_timeout_ms,
        .idle_timeout_ms = j->idle_timeout_ms,
        .keepalive_ms = j->keepalive_ms,
    };
    const de_result r = de_session_udp_client_create_from_ticket(&td, &j->client);
    crypto_wipe(plain, sizeof plain);
    if (r != DE_OK) {
        de_error_clear();
        return join_end(j, DE_SESSION_LAN_JOIN_FAILED);
    }
    j->authenticated = j->auth;
    return join_end(j, DE_SESSION_LAN_JOIN_READY);
}

bool de_session_lan_join_authenticated(const de_session_lan_join *j) {
    return j && j->state == DE_SESSION_LAN_JOIN_READY && j->authenticated;
}

#else /* !DE_HAS_NET */

struct de_session_lan_join {
    int unused;
};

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
bool de_session_lan_join_authenticated(const de_session_lan_join *j) {
    (void)j;
    return false;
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
