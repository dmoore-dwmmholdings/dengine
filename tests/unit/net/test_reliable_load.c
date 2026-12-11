/* DENG-1395: large reliable messages to several peers under CPU load, then an end message and a
 * host-side linger before the disconnect (the de_session_udp shape: one reliable-ordered channel
 * per peer, a game-end message, then a close that waits for the reliable queue).
 *
 * Everything runs on an injected clock over the loopback network and the net simulator (latency,
 * jitter, loss), so the result does not depend on the machine. "Load" is modelled the way a busy
 * machine looks to the transport: every endpoint (the host and each client) is polled at
 * irregular intervals with occasional long stalls, so round-trip samples swing far above the
 * near-zero loopback minimum. */
#include "de_test.h"
#include "net/channel.h"
#include "net/congestion.h"
#include "net/connection.h"
#include "net/net_sim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(DE_DEV) || defined(DE_DEBUG)

#define MS      1000000ull
#define CLIENTS 4u
#define VIEW    (8u * 1024u)
#define MOVES   24u
#define MOVE_MS 250u
#define LINGER  (2000u * MS)

typedef struct load_rig load_rig;
typedef struct load_link {
    load_rig *rig;
    u32 slot; /* CLIENTS = the client side of link `client` */
    u32 client;
} load_link;
typedef struct load_client {
    de__socket *socket;
    de__net_client *net;
    de__conn *chan;
    load_link link;
    u32 views;
    bool ended;
    u64 next_poll;
} load_client;
struct load_rig {
    u64 now, rng;
    de__loopback_net *net;
    de__socket *socket;
    de__net_server *server;
    de__conn *host[CLIENTS];
    load_link host_link[CLIENTS];
    load_client client[CLIENTS];
    bool closing[CLIENTS], kicked[CLIENTS];
    u64 closed_at[CLIENTS];
    u64 next_host_poll;
};

static u64 rig_now(void *p) {
    return *(u64 *)p;
}
static u64 rig_unix(void *p) {
    (void)p;
    return 1800000000ull;
}
static u64 next_random(load_rig *r) {
    r->rng ^= r->rng << 13;
    r->rng ^= r->rng >> 7;
    r->rng ^= r->rng << 17;
    return r->rng;
}
/* A busy machine: most polls come 1 to 20 ms apart, one in 25 stalls 40 to 120 ms. */
static u64 poll_gap(load_rig *r) {
    const u64 x = next_random(r);
    if (x % 25u == 0)
        return (40u + (x >> 8) % 81u) * MS;
    return (1u + (x >> 8) % 20u) * MS;
}
static de_result host_send(void *p, const void *data, u32 bytes) {
    const load_link *l = p;
    return de__net_server_send(l->rig->server, l->slot, data, bytes);
}
static de_result client_send(void *p, const void *data, u32 bytes) {
    const load_link *l = p;
    return de__net_client_send(l->rig->client[l->client].net, data, bytes);
}
static void client_receive(void *user, de_channel ch, const void *data, u32 bytes) {
    load_client *c = user;
    ASSERT_EQ(ch, DE_CHANNEL_RELIABLE_ORDERED);
    const u8 kind = ((const u8 *)data)[0];
    if (kind == 'V') {
        ASSERT_EQ(bytes, VIEW);
        ASSERT_FALSE(c->ended);
        c->views++;
    } else {
        ASSERT_EQ(kind, 'E');
        c->ended = true;
    }
}
static void ignore_message(void *user, de_channel ch, const void *data, u32 bytes) {
    (void)user;
    (void)ch;
    (void)data;
    (void)bytes;
}
static void sim_socket(load_rig *r, u64 seed, de__socket **out) {
    de__socket *inner = NULL;
    ASSERT_EQ(de__loopback_open(r->net, NULL, &inner), DE_OK);
    const de__net_sim_desc sd = {
        .queue_capacity = 4096, .seed = seed, .now_ns = rig_now, .clock_user = &r->now};
    ASSERT_EQ(de__net_sim_wrap_ex(inner, &sd, NULL, out), DE_OK);
    const de_net_sim sim = {.latency_ms = 1, .jitter_ms = 1, .loss = 0.02f};
    ASSERT_EQ(de__net_sim_set(*out, &sim), DE_OK);
}
static de__conn *make_channel(load_rig *r, de_result (*send)(void *, const void *, u32),
                              load_link *link) {
    const de__chan_desc d = {.send_packet = send,
                             .send_user = link,
                             .now_ns = rig_now,
                             .clock_user = &r->now};
    de__conn *c = NULL;
    ASSERT_EQ(de__chan_create(&d, &c), DE_OK);
    return c;
}
static void rig_open(load_rig *r, u64 seed) {
    memset(r, 0, sizeof *r);
    r->rng = seed * 0x9e3779b97f4a7c15ull + 1u;
    const de__loopback_desc ld = {.queue_capacity = 4096};
    ASSERT_EQ(de__loopback_net_create(&ld, NULL, &r->net), DE_OK);
    sim_socket(r, seed * 16u, &r->socket);
    const de__net_clock clock = {.now_ns = rig_now, .unix_s = rig_unix, .user = &r->now};
    const de__net_server_desc sd = {
        .socket = r->socket, .protocol_id = 1395, .max_peers = CLIENTS, .clock = clock};
    ASSERT_EQ(de__net_server_create(&sd, &r->server), DE_OK);
    for (u32 i = 0; i < CLIENTS; ++i) {
        load_client *c = &r->client[i];
        sim_socket(r, seed * 16u + 1u + i, &c->socket);
        const de__net_client_desc cd = {.socket = c->socket, .protocol_id = 1395, .clock = clock};
        ASSERT_EQ(de__net_client_create(&cd, &c->net), DE_OK);
        ASSERT_EQ(de__net_client_connect(c->net, &r->socket->local, NULL), DE_OK);
        for (u32 t = 0; t < 200 && de__net_client_get_state(c->net) != DE__NET_CLIENT_CONNECTED;
             ++t) {
            ASSERT_EQ(de__net_sim_pump(r->socket), DE_OK);
            ASSERT_EQ(de__net_sim_pump(c->socket), DE_OK);
            de__net_server_update(r->server);
            de__net_client_update(c->net);
            r->now += MS;
        }
        ASSERT_EQ(de__net_client_get_state(c->net), DE__NET_CLIENT_CONNECTED);
        ASSERT_EQ(de__net_server_slot(r->server, i).state, DE__NET_SLOT_CONNECTED);
        c->link = (load_link){r, CLIENTS, i};
        c->chan = make_channel(r, client_send, &c->link);
        ASSERT_EQ(de__net_client_bind_channels(c->net, c->chan), DE_OK);
        r->host_link[i] = (load_link){r, i, i};
        r->host[i] = make_channel(r, host_send, &r->host_link[i]);
        ASSERT_EQ(de__net_server_bind_channels(r->server, i, r->host[i]), DE_OK);
    }
}
static void rig_close(load_rig *r) {
    for (u32 i = 0; i < CLIENTS; ++i) {
        ASSERT_EQ(de__net_client_bind_channels(r->client[i].net, NULL), DE_OK);
        de__net_client_destroy(r->client[i].net);
        de__chan_destroy(r->client[i].chan);
        if (!r->kicked[i])
            ASSERT_EQ(de__net_server_bind_channels(r->server, i, NULL), DE_OK);
        de__chan_destroy(r->host[i]);
    }
    de__net_server_destroy(r->server);
    for (u32 i = 0; i < CLIENTS; ++i)
        de__socket_close(r->client[i].socket);
    de__socket_close(r->socket);
    de__loopback_net_destroy(r->net);
}
/* The host gave up on the connection: nothing more goes out on it. */
static void kick(load_rig *r, u32 i) {
    r->kicked[i] = true;
    ASSERT_EQ(de__net_server_bind_channels(r->server, i, NULL), DE_OK);
    de__net_server_kick(r->server, i, 0);
}
static void send_or_kick(load_rig *r, u32 i, const u8 *data, u32 bytes) {
    /* de_session_host kicks a connection whose send fails (a full window). */
    if (!r->kicked[i] && de__chan_send(r->host[i], DE_CHANNEL_RELIABLE_ORDERED, data, bytes) != DE_OK)
        kick(r, i);
}
static void host_poll(load_rig *r) {
    de__net_server_update(r->server);
    for (u32 i = 0; i < CLIENTS; ++i) {
        if (r->kicked[i])
            continue;
        de__chan_receive(r->host[i], ignore_message, NULL);
        (void)de__conn_write_packets(r->host[i], r->now);
        if (r->closing[i] && de__chan_drain_done(r->host[i], r->closed_at[i], r->now, LINGER))
            kick(r, i);
    }
}
static void client_poll(load_rig *r, load_client *c) {
    de__net_client_update(c->net);
    de__chan_receive(c->chan, client_receive, c);
    (void)de__conn_write_packets(c->chan, r->now);
}

/* Returns the number of clients that got the end message. */
static u32 run_game(u64 seed, bool verbose) {
    static u8 view[VIEW], end[16];
    memset(view, 'V', sizeof view);
    memset(end, 'E', sizeof end);
    load_rig *r = calloc(1, sizeof *r);
    ASSERT_TRUE(r != NULL);
    rig_open(r, seed);
    const u64 start = r->now;
    u32 moves = 0;
    bool ended = false;
    u64 end_at = 0;
    for (; r->now < start + 60000u * MS; r->now += MS) {
        ASSERT_EQ(de__net_sim_pump(r->socket), DE_OK);
        for (u32 i = 0; i < CLIENTS; ++i)
            ASSERT_EQ(de__net_sim_pump(r->client[i].socket), DE_OK);
        if (r->now >= r->next_host_poll) {
            r->next_host_poll = r->now + poll_gap(r);
            /* A move per MOVE_MS: the host sends every seat its view; then the game ends. */
            while (moves < MOVES && r->now >= start + (u64)(moves + 1u) * MOVE_MS * MS) {
                for (u32 i = 0; i < CLIENTS; ++i)
                    send_or_kick(r, i, view, sizeof view);
                moves++;
            }
            if (moves == MOVES && !ended) {
                ended = true;
                end_at = r->now;
                for (u32 i = 0; i < CLIENTS; ++i) {
                    send_or_kick(r, i, end, sizeof end);
                    r->closing[i] = true;
                    r->closed_at[i] = r->now;
                }
            }
            host_poll(r);
        }
        for (u32 i = 0; i < CLIENTS; ++i) {
            load_client *c = &r->client[i];
            if (r->now >= c->next_poll) {
                c->next_poll = r->now + poll_gap(r);
                client_poll(r, c);
            }
        }
        bool all_kicked = ended;
        for (u32 i = 0; i < CLIENTS; ++i)
            all_kicked = all_kicked && r->kicked[i];
        if (all_kicked)
            break;
    }
    /* Let the last datagrams land, then count who saw the end. */
    for (u32 t = 0; t < 1000; ++t, r->now += MS) {
        ASSERT_EQ(de__net_sim_pump(r->socket), DE_OK);
        for (u32 i = 0; i < CLIENTS; ++i) {
            ASSERT_EQ(de__net_sim_pump(r->client[i].socket), DE_OK);
            client_poll(r, &r->client[i]);
        }
    }
    u32 got = 0;
    for (u32 i = 0; i < CLIENTS; ++i) {
        const load_client *c = &r->client[i];
        const de__chan_stats st = de__chan_get_stats(r->host[i]);
        const de__cc_state *cc = de__conn_cc_view(r->host[i]);
        if (verbose || !c->ended)
            printf("seed %llu client %u: views %u/%u end %d, %.0f ms after the end message; "
                   "host rate %u B/s bad %d rtt %.1f ms resends %llu lost %llu\n",
                   (unsigned long long)seed, i, c->views, MOVES, c->ended,
                   (double)(r->now - end_at) / MS, cc->rate, cc->bad, (double)st.rtt_ns / MS,
                   (unsigned long long)st.channel[DE_CHANNEL_RELIABLE_ORDERED].resends,
                   (unsigned long long)st.lost);
        got += c->ended;
        if (c->ended)
            ASSERT_EQ(c->views, MOVES);
    }
    rig_close(r);
    free(r);
    return got;
}

static de_result drop_packet(void *p, const void *data, u32 bytes) {
    (void)p;
    (void)data;
    (void)bytes;
    return DE_OK;
}
/* A peer that acknowledges nothing is still cut off one linger after the close, and a close that
 * is newer than the caller's clock read does not end the drain early. */
TEST(net_reliable_load, drain_without_progress_ends_after_linger) {
    u64 now = 1000u * MS;
    const de__chan_desc d = {.send_packet = drop_packet, .now_ns = rig_now, .clock_user = &now};
    de__conn *c = NULL;
    ASSERT_EQ(de__chan_create(&d, &c), DE_OK);
    EXPECT_TRUE(de__chan_drain_done(c, now, now, LINGER)); /* nothing queued */
    static u8 end[16];
    ASSERT_EQ(de__chan_send(c, DE_CHANNEL_RELIABLE_ORDERED, end, sizeof end), DE_OK);
    const u64 closed = now;
    EXPECT_FALSE(de__chan_drain_done(c, closed, closed - MS, LINGER));
    for (; now < closed + LINGER; now += 10u * MS) {
        ASSERT_EQ(de__conn_write_packets(c, now), DE_OK);
        EXPECT_FALSE(de__chan_drain_done(c, closed, now, LINGER));
    }
    EXPECT_TRUE(de__chan_drain_done(c, closed, closed + LINGER, LINGER));
    de__chan_destroy(c);
}

/* The DENG-1395 acceptance: 8 KiB reliable views to 4 clients after each move under load; every
 * client receives the end message, 20 of 20 runs. */
TEST(net_reliable_load, large_views_then_end_reach_every_client) {
    u32 runs_ok = 0;
    for (u64 seed = 1; seed <= 20; ++seed)
        runs_ok += run_game(seed, false) == CLIENTS;
    printf("%u of 20 runs: every client got the end message\n", runs_ok);
    ASSERT_EQ(runs_ok, 20u);
}

#endif
