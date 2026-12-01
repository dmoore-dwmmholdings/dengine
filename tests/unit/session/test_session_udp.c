/* The session host over the encrypted UDP transport (DENG-1086, Disegno DBE-R16).
 *
 * Real UDP sockets on 127.0.0.1 with ephemeral ports and the real clock: every wait polls with a
 * deadline. The game is the count21 sample plug-in (count21_plugin.c).
 *
 * DBE-R16.AC1 no_ticket_gets_nothing, bad_ticket_gets_nothing (over the network: the host sends
 *             zero bytes to a client without a valid JOIN ticket)
 * DENG-1105  create_from_ticket_ipv4, create_from_ticket_ipv6, create_from_ticket_malformed
 *             (the client helper that turns a lobby ticket reply into a joined client)
 * DBE-R16     full_game_over_udp (JOIN, ACTION, VIEW, END: every message reliable and ordered),
 *             connect_token_required, route_by_token, client_close_reaches_host,
 *             oversized_message_ends_connection, per_connection_memory, bad_desc_refused */
#include <stdio.h>
#include <string.h>

#include <dengine/de_memory.h>
#include <dengine/de_net.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_net.h>

#include "de_test.h"

#if DE_HAS_NET

const de_session_plugin_api *count21_plugin_entry(void);

#define WAIT_MS 5000u

static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u32 join_msg(u8 *out, const u8 *ticket, u32 size) {
    out[0] = 1;
    out[1] = (u8)size;
    memcpy(out + 2, ticket, size);
    return 2 + size;
}

static u32 action_msg(u8 *out, u32 seq, u8 amount) {
    out[0] = 2;
    out[1] = (u8)seq;
    out[2] = (u8)(seq >> 8);
    out[3] = (u8)(seq >> 16);
    out[4] = (u8)(seq >> 24);
    out[5] = amount;
    return 6;
}

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                                 12, 13, 14, 15, 16, 17};

/* ---- fixture: hosts behind one UDP transport, and up to 4 clients ---- */

typedef struct reported {
    u32 count;
    de_session_end_reason reason;
} reported;

typedef struct fx {
    de_session_udp *udp;
    de_session_host *host[2];
    de_session_plugin *plugin;
    de_session_udp_client *client[4];
    reported rep;
    char address[32];
} fx;

static void on_report(void *user, const de_session_report *r) {
    reported *rep = (reported *)user;
    rep->count++;
    rep->reason = r->reason;
}

/* Optional ticket check for the hosts fx_open_desc makes (online-style text tickets). */
static de_session_ticket_fn g_check;
static void *g_check_user;

static void fx_open_desc(fx *f, de_session_udp_desc *d, u32 hosts) {
    memset(f, 0, sizeof *f);
    de_session_transport t;
    ASSERT_EQ(de_session_udp_create(d, &f->udp, &t), DE_OK);
    for (u32 i = 0; i < hosts; ++i) {
        const de_session_host_desc hd = {.mode = DE_SESSION_MODE_LOCAL,
                                         .transport = t,
                                         .check_ticket = g_check,
                                         .check_ticket_user = g_check_user,
                                         .report = on_report,
                                         .report_user = &f->rep,
                                         .grace_ms = 5000,
                                         .ticket_ttl_ms = 60000};
        ASSERT_EQ(de_session_host_create(&hd, &f->host[i]), DE_OK);
    }
    de_session_udp_bind(f->udp, f->host[0]);
    ASSERT_EQ(de_session_plugin_from_entry(count21_plugin_entry, NULL, &f->plugin), DE_OK);
    const u16 port = de_session_udp_port(f->udp);
    ASSERT_NE(port, 0);
    const de_net_address a = de_net_address_loopback(DE_NET_FAMILY_IPV4, port);
    de_net_address_to_string(&a, f->address, sizeof f->address);
}

static void fx_open(fx *f) {
    de_session_udp_desc d = {0};
    fx_open_desc(f, &d, 1);
}

static void fx_close(fx *f) {
    for (u32 i = 0; i < 4; ++i)
        de_session_udp_client_destroy(f->client[i]);
    for (u32 i = 0; i < 2; ++i)
        de_session_host_destroy(f->host[i]);
    de_session_udp_destroy(f->udp);
    de_session_plugin_unload(f->plugin);
}

/* One loop iteration of the server and every client. */
static void step(fx *f) {
    for (u32 i = 0; i < 4; ++i)
        de_session_udp_client_poll(f->client[i]);
    de_session_udp_poll(f->udp);
    for (u32 i = 0; i < 2; ++i)
        if (f->host[i])
            de_session_host_update(f->host[i], 1);
    de_sleep_ns(200000ull);
}

static de_session_udp_client *connect_with(fx *f, u32 i, const u8 *token) {
    de_session_udp_client_desc d = {.server_address = f->address};
    if (token)
        memcpy(d.connect_token, token, sizeof d.connect_token);
    ASSERT_EQ(de_session_udp_client_create(&d, &f->client[i]), DE_OK);
    return f->client[i];
}

/* Polls until the client leaves CONNECTING (or the deadline). */
static de_session_udp_client_state settle(fx *f, de_session_udp_client *c) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CONNECTING &&
           de_time_now_ns() < end)
        step(f);
    return de_session_udp_client_get_state(c);
}

static de_session_udp_client *connect_client(fx *f, u32 i) {
    de_session_udp_client *c = connect_with(f, i, NULL);
    ASSERT_EQ(settle(f, c), DE_SESSION_UDP_CLIENT_CONNECTED);
    return c;
}

/* Waits for the next host message; 0 on timeout. */
static u32 wait_msg(fx *f, de_session_udp_client *c, u8 *buf, u32 cap) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    for (;;) {
        const u32 n = de_session_udp_client_recv(c, buf, cap);
        if (n || de_time_now_ns() >= end)
            return n;
        step(f);
    }
}

/* Waits until the client is closed. */
static bool wait_closed(fx *f, de_session_udp_client *c) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(c) != DE_SESSION_UDP_CLIENT_CLOSED &&
           de_time_now_ns() < end)
        step(f);
    return de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CLOSED;
}

static u32 start(fx *f, u32 host, u32 seats) {
    const de_session_desc d = {.plugin = f->plugin, .seats = seats, .seed = k_seed};
    u32 id = 0;
    ASSERT_EQ(de_session_create(f->host[host], &d, &id), DE_OK);
    return id;
}

/* Joins `seat` on host `host` through client `c`; checks WELCOME and the first VIEW. */
static void join(fx *f, u32 host, de_session_udp_client *c, u32 sid, u32 seat) {
    u8 ticket[DE_SESSION_TICKET_BYTES], m[128];
    ASSERT_EQ(de_session_issue_ticket(f->host[host], sid, seat, ticket), DE_OK);
    ASSERT_EQ(de_session_udp_client_send(c, m, join_msg(m, ticket, sizeof ticket)), DE_OK);
    ASSERT_EQ(wait_msg(f, c, m, sizeof m), 42u);
    EXPECT_EQ(m[0], 0x81);
    EXPECT_EQ((u32)(m[2] | (m[3] << 8)), seat);
    EXPECT_EQ(rd32(m + 6), sid);
    ASSERT_EQ(wait_msg(f, c, m, sizeof m), 25u);
    EXPECT_EQ(m[0], 0x82);
}

/* ---- DBE-R16: a whole game over the network ---- */

TEST(session_udp, full_game_over_udp) {
    fx f;
    fx_open(&f);
    const u32 sid = start(&f, 0, 2);
    de_session_udp_client *c[2] = {connect_client(&f, 0), connect_client(&f, 1)};
    join(&f, 0, c[0], sid, 0);
    join(&f, 0, c[1], sid, 1);
    u8 m[128];

    u32 seat = 0, seq = 1, counter = 0;
    while (counter < 21) {
        ASSERT_EQ(de_session_udp_client_send(c[seat], m, action_msg(m, seq++, 3)), DE_OK);
        counter += 3;
        for (u32 i = 0; i < 2; ++i) {
            ASSERT_EQ(wait_msg(&f, c[i], m, sizeof m), 25u);
            EXPECT_EQ(m[0], 0x82);
            EXPECT_EQ(rd32(m + 5), counter);
        }
        seat ^= 1u;
    }
    /* END after the last view, then the host closes the connection */
    for (u32 i = 0; i < 2; ++i) {
        ASSERT_EQ(wait_msg(&f, c[i], m, sizeof m), 47u);
        EXPECT_EQ(m[0], 0x84);
        EXPECT_EQ(rd32(m + 1), (u32)DE_SESSION_END_FINISHED);
        EXPECT_TRUE(wait_closed(&f, c[i]));
        EXPECT_EQ(de_session_udp_client_closed_reason(c[i]), DE_SESSION_UDP_CLOSE_REMOTE);
    }
    EXPECT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_FINISHED);
    const de_session_udp_stats st = de_session_udp_get_stats(f.udp);
    EXPECT_EQ(st.accepted, 2u);
    EXPECT_EQ(st.connections, 0u);
    EXPECT_EQ(st.lingering, 0u);
    EXPECT_EQ(st.messages_in, 2u + 7u);
    fx_close(&f);
}

/* ---- DBE-R16.AC1 over the network ---- */

TEST(session_udp, no_ticket_gets_nothing) {
    fx f;
    fx_open(&f);
    start(&f, 0, 2);
    de_session_udp_client *c = connect_client(&f, 0);
    u8 m[16];
    ASSERT_EQ(de_session_udp_client_send(c, m, action_msg(m, 1, 1)), DE_OK); /* before JOIN */
    EXPECT_TRUE(wait_closed(&f, c));
    EXPECT_EQ(de_session_udp_client_closed_reason(c), DE_SESSION_UDP_CLOSE_REMOTE);
    EXPECT_EQ(de_session_udp_client_recv(c, m, sizeof m), 0u);
    EXPECT_EQ(de_session_udp_get_stats(f.udp).bytes_out, 0u);
    fx_close(&f);
}

TEST(session_udp, bad_ticket_gets_nothing) {
    fx f;
    fx_open(&f);
    const u32 sid = start(&f, 0, 2);
    u8 ticket[DE_SESSION_TICKET_BYTES], m[64];
    ASSERT_EQ(de_session_issue_ticket(f.host[0], sid, 0, ticket), DE_OK);
    ticket[5] ^= 0x40;
    de_session_udp_client *c = connect_client(&f, 0);
    ASSERT_EQ(de_session_udp_client_send(c, m, join_msg(m, ticket, sizeof ticket)), DE_OK);
    EXPECT_TRUE(wait_closed(&f, c));
    EXPECT_EQ(de_session_udp_client_recv(c, m, sizeof m), 0u);
    /* a malformed JOIN: length byte larger than the message */
    de_session_udp_client *c2 = connect_client(&f, 1);
    const u8 junk[3] = {1, 60, 0};
    ASSERT_EQ(de_session_udp_client_send(c2, junk, sizeof junk), DE_OK);
    EXPECT_TRUE(wait_closed(&f, c2));
    EXPECT_EQ(de_session_udp_client_recv(c2, m, sizeof m), 0u);
    EXPECT_EQ(de_session_udp_get_stats(f.udp).bytes_out, 0u);
    fx_close(&f);
}

/* ---- online admission: connect tokens ---- */

TEST(session_udp, connect_token_required) {
    fx f;
    de_session_udp_desc d = {.require_connect_token = true};
    for (u32 i = 0; i < sizeof d.server_key; ++i)
        d.server_key[i] = (u8)(i * 7u + 1u);
    fx_open_desc(&f, &d, 1);
    const u64 expire = 4102444800ull; /* 2100-01-01 */

    de_session_udp_client *direct = connect_with(&f, 0, NULL);
    EXPECT_EQ(settle(&f, direct), DE_SESSION_UDP_CLIENT_CLOSED);
    EXPECT_EQ(de_session_udp_client_closed_reason(direct), DE_SESSION_UDP_CLOSE_DENIED);

    u8 other_key[DE_NET_SERVER_KEY_BYTES], token[DE_NET_CONNECT_TOKEN_BYTES];
    memset(other_key, 0x5a, sizeof other_key);
    ASSERT_EQ(de_net_connect_token_generate(other_key, 7, expire, 0, token), DE_OK);
    de_session_udp_client *forged = connect_with(&f, 1, token);
    EXPECT_EQ(settle(&f, forged), DE_SESSION_UDP_CLIENT_CLOSED);
    EXPECT_EQ(de_session_udp_client_closed_reason(forged), DE_SESSION_UDP_CLOSE_DENIED);

    ASSERT_EQ(de_net_connect_token_generate(d.server_key, 8, expire, 0, token), DE_OK);
    de_session_udp_client *good = connect_with(&f, 2, token);
    EXPECT_EQ(settle(&f, good), DE_SESSION_UDP_CLIENT_CONNECTED);

    const de_session_udp_stats st = de_session_udp_get_stats(f.udp);
    EXPECT_EQ(st.accepted, 1u);
    EXPECT_GE(st.refused, 2u);
    fx_close(&f);
}

/* ---- per-connection routing (one socket for several hosts or tenants) ---- */

typedef struct router {
    fx *f;
    u64 last_client_id;
    u32 calls;
} router;

static bool route_by_user(void *user, const de_session_udp_peer *peer, de_session_endpoint *out) {
    router *r = (router *)user;
    r->calls++;
    r->last_client_id = peer->client_id;
    if (peer->token_user < 1 || peer->token_user > 2)
        return false;
    *out = de_session_host_endpoint(r->f->host[peer->token_user - 1u]);
    return true;
}

TEST(session_udp, route_by_token) {
    fx f;
    router r = {.f = &f};
    de_session_udp_desc d = {.route = route_by_user, .route_user = &r};
    for (u32 i = 0; i < sizeof d.server_key; ++i)
        d.server_key[i] = (u8)(0xa0u + i);
    fx_open_desc(&f, &d, 2);
    r.f = &f;
    const u64 expire = 4102444800ull;
    const u32 sid = start(&f, 1, 2); /* on the second host */

    u8 token[DE_NET_CONNECT_TOKEN_BYTES];
    ASSERT_EQ(de_net_connect_token_generate(d.server_key, 42, expire, 2, token), DE_OK);
    de_session_udp_client *c = connect_with(&f, 0, token);
    ASSERT_EQ(settle(&f, c), DE_SESSION_UDP_CLIENT_CONNECTED);
    join(&f, 1, c, sid, 0);
    EXPECT_EQ(r.last_client_id, 42u);

    /* a token for no known tenant: the route refuses, no endpoint sees the connection */
    ASSERT_EQ(de_net_connect_token_generate(d.server_key, 43, expire, 9, token), DE_OK);
    de_session_udp_client *lost = connect_with(&f, 1, token);
    settle(&f, lost);
    EXPECT_TRUE(wait_closed(&f, lost));
    EXPECT_EQ(r.calls, 2u);
    EXPECT_EQ(de_session_udp_get_stats(f.udp).accepted, 1u);
    fx_close(&f);
}

/* ---- disconnects ---- */

TEST(session_udp, client_close_reaches_host) {
    fx f;
    fx_open(&f);
    const u32 sid = start(&f, 0, 2);
    de_session_udp_client *c = connect_client(&f, 0);
    join(&f, 0, c, sid, 0);
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host[0], sid, &info), DE_OK);
    EXPECT_EQ(info.connected, 1u);
    de_session_udp_client_close(c);
    EXPECT_EQ(de_session_udp_client_closed_reason(c), DE_SESSION_UDP_CLOSE_LOCAL);
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    while (de_session_udp_get_stats(f.udp).connections != 0 && de_time_now_ns() < end)
        step(&f);
    EXPECT_EQ(de_session_udp_get_stats(f.udp).connections, 0u);
    ASSERT_EQ(de_session_get_info(f.host[0], sid, &info), DE_OK);
    EXPECT_EQ(info.connected, 0u); /* seat 0 is in its reconnect grace */
    fx_close(&f);
}

TEST(session_udp, oversized_message_ends_connection) {
    fx f;
    de_session_udp_desc d = {.reassembly_bytes = 16u * 1024u};
    fx_open_desc(&f, &d, 1);
    start(&f, 0, 2);
    de_session_udp_client *c = connect_client(&f, 0);
    static u8 big[64u * 1024u];
    memset(big, 0, sizeof big);
    big[0] = 1;
    ASSERT_EQ(de_session_udp_client_send(c, big, sizeof big), DE_OK);
    EXPECT_TRUE(wait_closed(&f, c));
    EXPECT_EQ(de_session_udp_get_stats(f.udp).messages_in, 0u);
    EXPECT_EQ(de_session_udp_client_send(c, big, 8), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_session_udp_client_send(c, big, DE_SESSION_UDP_MESSAGE_MAX + 1u),
              DE_ERR_INVALID_ARGUMENT);
    fx_close(&f);
}

/* ---- memory per connection (DBE-R16.AC3 counts the host's state; this is the transport's) ---- */

TEST(session_udp, per_connection_memory) {
    fx f;
    fx_open(&f);
    const u32 sid = start(&f, 0, 4);
    for (u32 i = 0; i < 4; ++i)
        join(&f, 0, connect_client(&f, i), sid, i);
    const de_session_udp_stats st = de_session_udp_get_stats(f.udp);
    EXPECT_EQ(st.connections, 4u);
    /* DENG-1096: a joined, mostly idle connection measures about 191 KiB (a 97 KiB channel
     * block, the 64 KiB reassembly pool and its metadata, and the first payload chunk); it was
     * about 4.3 MB with inline windows. Message storage grows with traffic, so the bound has
     * headroom but stays well under the old size. */
    const size_t per = st.channel_bytes / 4u;
    EXPECT_GT(per, (size_t)0u);
    EXPECT_LT(per, (size_t)256u * 1024u);
    fx_close(&f);
}

TEST(session_udp, bad_desc_refused) {
    de_session_udp *t = NULL;
    de_session_transport tr;
    de_session_udp_desc d = {.require_connect_token = true}; /* all-zero key */
    EXPECT_EQ(de_session_udp_create(&d, &t, &tr), DE_ERR_INVALID_ARGUMENT);
    d = (de_session_udp_desc){.bind_address = "not-an-address"};
    EXPECT_EQ(de_session_udp_create(&d, &t, &tr), DE_ERR_PARSE);
    d = (de_session_udp_desc){.max_connections = DE_SESSION_UDP_CONNECTIONS_MAX + 1u};
    EXPECT_EQ(de_session_udp_create(&d, &t, &tr), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(t == NULL);
    de_session_udp_client *c = NULL;
    de_session_udp_client_desc cd = {.server_address = "127.0.0.1"}; /* no port */
    EXPECT_EQ(de_session_udp_client_create(&cd, &c), DE_ERR_PARSE);
    EXPECT_TRUE(c == NULL);
}

/* ---- DENG-1105: lobby ticket reply -> joined client ---- */

#define TEXT_TICKET "AbCdEfGhIjKlMnOpQrStUvWxYz0123456789-_AbCde" /* 43 characters */

typedef struct text_check {
    u32 session_id, used;
} text_check;

static de_result text_ticket_check(void *user, const u8 *ticket, u32 size,
                                   de_session_ticket_info *out) {
    text_check *tc = (text_check *)user;
    if (size != sizeof TEXT_TICKET - 1u || memcmp(ticket, TEXT_TICKET, size) != 0 || tc->used)
        return DE_ERR_NOT_FOUND;
    tc->used = 1;
    *out = (de_session_ticket_info){.session_id = tc->session_id, .seat = 0, .account_id = 0};
    return DE_OK;
}

static size_t b64url(const u8 *in, size_t n, char *out) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const u32 v = ((u32)in[i] << 16) | (i + 1 < n ? (u32)in[i + 1] << 8 : 0u) |
                      (i + 2 < n ? (u32)in[i + 2] : 0u);
        out[o++] = a[(v >> 18) & 63u];
        out[o++] = a[(v >> 12) & 63u];
        if (i + 1 < n)
            out[o++] = a[(v >> 6) & 63u];
        if (i + 2 < n)
            out[o++] = a[v & 63u];
    }
    out[o] = '\0';
    return o;
}

/* Builds the reply of POST lobbies/{id}/ticket for `token`. */
static size_t reply_json(char *out, size_t cap, const u8 *token, const char *address,
                         const char *ticket) {
    char tok[256];
    b64url(token, DE_NET_CONNECT_TOKEN_BYTES, tok);
    const int n = snprintf(out, cap,
                           "{\"ticket\":\"%s\",\"expires_in\":60,\"lobby_id\":1,\"session_host\":0,"
                           "\"seat\":0,\"connect_token\":\"%s\",\"connect_expires_in\":300,"
                           "\"session_address\":\"%s\"}",
                           ticket, tok, address);
    return n > 0 ? (size_t)n : 0;
}

static bool all_zero(const char *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i])
            return false;
    return true;
}

/* Runs a full join through the helper on `bind` ("127.0.0.1:0" or "[::1]:0"). */
static void ticket_join(const char *bind, bool ipv6) {
    fx f;
    text_check tc = {0};
    g_check = text_ticket_check;
    g_check_user = &tc;
    de_session_udp_desc d = {.bind_address = bind, .require_connect_token = true};
    for (u32 i = 0; i < sizeof d.server_key; ++i)
        d.server_key[i] = (u8)(0x31u + i);
    memset(&f, 0, sizeof f);
    de_session_transport t;
    if (de_session_udp_create(&d, &f.udp, &t) != DE_OK) {
        de_error_clear();
        g_check = NULL;
        g_check_user = NULL;
        ASSERT_TRUE(ipv6); /* only IPv6 may be missing on a host */
        return;
    }
    de_session_udp_destroy(f.udp);
    fx_open_desc(&f, &d, 1);
    g_check = NULL;
    g_check_user = NULL;
    tc.session_id = start(&f, 0, 2);

    const u16 port = de_session_udp_port(f.udp);
    char addr[48];
    snprintf(addr, sizeof addr, ipv6 ? "[::1]:%u" : "127.0.0.1:%u", (unsigned)port);
    u8 token[DE_NET_CONNECT_TOKEN_BYTES];
    ASSERT_EQ(de_net_connect_token_generate(d.server_key, 77, 4102444800ull, 0, token), DE_OK);
    char reply[1024];
    const size_t n = reply_json(reply, sizeof reply, token, addr, TEXT_TICKET);
    ASSERT_GT(n, 0u);
    char tok_text[256];
    b64url(token, sizeof token, tok_text);
    EXPECT_TRUE(strstr(reply, tok_text) != NULL);

    de_session_udp_ticket_desc td = {.response = reply, .response_len = n, .wipe_response = true};
    ASSERT_EQ(de_session_udp_client_create_from_ticket(&td, &f.client[0]), DE_OK);
    EXPECT_TRUE(all_zero(reply, n)); /* the token is gone from the reply buffer */
    u8 m[128];
    ASSERT_EQ(wait_msg(&f, f.client[0], m, sizeof m), 42u); /* JOIN was sent: WELCOME */
    EXPECT_EQ(m[0], 0x81);
    EXPECT_EQ(rd32(m + 6), tc.session_id);
    ASSERT_EQ(wait_msg(&f, f.client[0], m, sizeof m), 25u);
    EXPECT_EQ(m[0], 0x82);
    EXPECT_EQ(de_session_udp_get_stats(f.udp).accepted, 1u);
    fx_close(&f);
}

TEST(session_udp, create_from_ticket_ipv4) {
    ticket_join("127.0.0.1:0", false);
}

TEST(session_udp, create_from_ticket_ipv6) {
    ticket_join("[::1]:0", true);
}

static de_result from_reply(char *reply, size_t n, de_session_udp_client **c) {
    de_session_udp_ticket_desc td = {.response = reply, .response_len = n, .wipe_response = true};
    return de_session_udp_client_create_from_ticket(&td, c);
}

TEST(session_udp, create_from_ticket_malformed) {
    u8 token[DE_NET_CONNECT_TOKEN_BYTES];
    for (u32 i = 0; i < sizeof token; ++i)
        token[i] = (u8)(i + 1u);
    char tok[256];
    b64url(token, sizeof token, tok);
    char reply[1024];
    char big[8192];
    de_session_udp_client *c = NULL;
    const char *addr = "127.0.0.1:9";
    size_t n;

    /* bad tokens: not base64url, too short, too long, not a string */
    const char *bad_tokens[] = {"!!!notbase64!!!", "AAAA", ""};
    for (u32 i = 0; i < 3; ++i) {
        n = (size_t)snprintf(reply, sizeof reply,
                             "{\"ticket\":\"" TEXT_TICKET "\",\"connect_token\":\"%s\","
                             "\"session_address\":\"%s\"}", bad_tokens[i], addr);
        EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
        EXPECT_TRUE(c == NULL);
        EXPECT_TRUE(all_zero(reply, n));
    }
    n = (size_t)snprintf(reply, sizeof reply,
                         "{\"ticket\":\"" TEXT_TICKET "\",\"connect_token\":%d,"
                         "\"session_address\":\"%s\"}", 5, addr);
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    n = (size_t)snprintf(reply, sizeof reply,
                         "{\"ticket\":\"" TEXT_TICKET "\",\"connect_token\":\"%sAA\","
                         "\"session_address\":\"%s\"}", tok, addr); /* 130 bytes */
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);

    /* a missing field, one at a time */
    const char *fmt[] = {
        "{\"connect_token\":\"%s\",\"session_address\":\"%s\"}",
        "{\"ticket\":\"" TEXT_TICKET "\",\"session_address\":\"%s%s\"}",
        "{\"ticket\":\"" TEXT_TICKET "\",\"connect_token\":\"%s%s\"}"};
    n = (size_t)snprintf(reply, sizeof reply, fmt[0], tok, addr);
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    n = (size_t)snprintf(reply, sizeof reply, fmt[1], addr, "");
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    n = (size_t)snprintf(reply, sizeof reply, fmt[2], tok, "");
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    EXPECT_TRUE(c == NULL);

    /* oversized values */
    char longaddr[128];
    memset(longaddr, '1', sizeof longaddr - 1u);
    longaddr[sizeof longaddr - 1u] = '\0';
    n = reply_json(reply, sizeof reply, token, longaddr, TEXT_TICKET);
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    n = reply_json(reply, sizeof reply, token, addr,
                   TEXT_TICKET "0123456789012345678901"); /* 65 characters */
    EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
    memset(big, 'A', sizeof big);
    n = (size_t)snprintf(big, sizeof big, "{\"ticket\":\"x\",\"connect_token\":\"");
    memset(big + n, 'A', 4000);
    n += 4000;
    n += (size_t)snprintf(big + n, sizeof big - n, "\",\"session_address\":\"%s\"}", addr);
    EXPECT_EQ(from_reply(big, n, &c), DE_ERR_PARSE); /* a token value of 4000 characters */
    EXPECT_TRUE(all_zero(big, n));
    memset(big, ' ', sizeof big);
    EXPECT_EQ(from_reply(big, sizeof big, &c), DE_ERR_INVALID_ARGUMENT); /* reply over the cap */
    EXPECT_TRUE(c == NULL);

    /* not JSON, not an object, bad addresses, NULL arguments */
    char junk[] = "not json at all";
    EXPECT_EQ(from_reply(junk, sizeof junk - 1u, &c), DE_ERR_PARSE);
    char arr[] = "[1,2,3]";
    EXPECT_EQ(from_reply(arr, sizeof arr - 1u, &c), DE_ERR_PARSE);
    const char *bad_addr[] = {"127.0.0.1", "127.0.0.1:0", "[::1]", "localhost:80", "[::1:80"};
    for (u32 i = 0; i < 5; ++i) {
        n = reply_json(reply, sizeof reply, token, bad_addr[i], TEXT_TICKET);
        EXPECT_EQ(from_reply(reply, n, &c), DE_ERR_PARSE);
        EXPECT_TRUE(c == NULL);
    }
    de_session_udp_ticket_desc td = {0};
    EXPECT_EQ(de_session_udp_client_create_from_ticket(&td, &c), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_udp_client_create_from_ticket(NULL, &c), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_udp_client_create_from_ticket(&td, NULL), DE_ERR_INVALID_ARGUMENT);
}

#else

TEST(session_udp, unsupported_without_net) {
    de_session_udp *t = NULL;
    de_session_transport tr;
    EXPECT_EQ(de_session_udp_create(NULL, &t, &tr), DE_ERR_UNSUPPORTED);
}

#endif
