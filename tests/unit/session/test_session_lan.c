/* LAN session discovery and join tickets (DENG-1088, Disegno DBE-R16; reuses the DENG-1097 ticket
 * reply and the DENG-1105 client helper).
 *
 * DNS-SD is the in-process fake of fake_mdns.c: no test sends multicast or binds port 5353. The
 * ticket and session traffic is real encrypted UDP on 127.0.0.1 with ephemeral ports.
 *
 * advert_codec, advert_decode_rejects, advert_has_no_secret   the public TXT record
 * request_codec                                               TICKET_REQUEST parsing
 * browser_found_lost_filter                                   browse list, game filter, bad adverts
 * join_over_udp                     discover, ticket, connect token, JOIN with the text ticket,
 *                                   WELCOME (full path through create_from_ticket)
 * refused_when_full, refused_not_open, refused_bad_address    the host's refusals */
#include <stdio.h>
#include <string.h>

#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_lan.h>
#include <dengine/de_session_net.h>

#include "de_test.h"
#include "fake_mdns.h"

#define WAIT_MS 5000u

static de_session_lan_advert sample_advert(void) {
    de_session_lan_advert a = {.game_version = 7, .seats_open = 1, .seats_total = 2};
    memcpy(a.game, "count21", 8);
    return a;
}

/* ---- the advert codec ---- */

TEST(session_lan, advert_codec) {
    u8 txt[128];
    u32 len = 0;
    de_session_lan_advert a = sample_advert();
    ASSERT_EQ(de_session_lan_advert_encode(&a, txt, sizeof txt, &len), DE_OK);
    EXPECT_LE(len, 96u);
    de_session_lan_advert b;
    ASSERT_EQ(de_session_lan_advert_decode(txt, len, &b), DE_OK);
    EXPECT_EQ(b.version, DE_SESSION_LAN_ADVERT_VERSION);
    EXPECT_STREQ(b.game, "count21");
    EXPECT_EQ(b.game_version, 7u);
    EXPECT_EQ(b.seats_open, 1u);
    EXPECT_EQ(b.seats_total, 2u);
    EXPECT_EQ(b.protocol, DE_SESSION_PROTOCOL_VERSION);

    /* Unknown keys are ignored, keys match without case, the first of a repeated key wins. */
    u8 t2[128];
    u32 l2 = 0;
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "future", "x"), DE_OK);
    memcpy(t2 + l2, "\003V=1", 4); /* de_mdns_txt_add writes lower case keys only */
    l2 += 4;
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "g", "a.b_c-1"), DE_OK);
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "g", "other"), DE_OK);
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "gv", "4294967295"), DE_OK);
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "so", "0"), DE_OK);
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "st", "64"), DE_OK);
    ASSERT_EQ(de_mdns_txt_add(t2, sizeof t2, &l2, "p", "2"), DE_OK);
    ASSERT_EQ(de_session_lan_advert_decode(t2, l2, &b), DE_OK);
    EXPECT_STREQ(b.game, "a.b_c-1");
    EXPECT_EQ(b.game_version, 4294967295u);
    EXPECT_EQ(b.seats_total, 64u);

    /* Encode refusals */
    EXPECT_EQ(de_session_lan_advert_encode(&a, txt, 10, &len), DE_ERR_OUT_OF_MEMORY);
    de_session_lan_advert bad = a;
    bad.seats_open = 3;
    EXPECT_EQ(de_session_lan_advert_encode(&bad, txt, sizeof txt, &len), DE_ERR_INVALID_ARGUMENT);
    bad = a;
    bad.seats_total = DE_SESSION_SEATS_MAX + 1u;
    bad.seats_open = 0;
    EXPECT_EQ(de_session_lan_advert_encode(&bad, txt, sizeof txt, &len), DE_ERR_INVALID_ARGUMENT);
    bad = a;
    memcpy(bad.game, "Count21", 8); /* upper case is not a game id */
    EXPECT_EQ(de_session_lan_advert_encode(&bad, txt, sizeof txt, &len), DE_ERR_INVALID_ARGUMENT);
    bad.game[0] = '\0';
    EXPECT_EQ(de_session_lan_advert_encode(&bad, txt, sizeof txt, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_advert_encode(NULL, txt, sizeof txt, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_advert_decode(NULL, 0, &b), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

static de_result decode_pairs(const char *const *kv, u32 n, de_session_lan_advert *out) {
    u8 t[256];
    u32 l = 0;
    for (u32 i = 0; i + 1 < n; i += 2)
        if (de_mdns_txt_add(t, sizeof t, &l, kv[i], kv[i + 1]) != DE_OK)
            return DE_ERR_INTERNAL;
    return de_session_lan_advert_decode(t, l, out);
}

TEST(session_lan, advert_decode_rejects) {
    de_session_lan_advert b;
    const char *ok[] = {"v", "1", "g", "x", "gv", "0", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(ok, 12, &b), DE_OK);
    const char *v2[] = {"v", "2", "g", "x", "gv", "0", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(v2, 12, &b), DE_ERR_VERSION_MISMATCH);
    const char *no_g[] = {"v", "1", "gv", "0", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(no_g, 10, &b), DE_ERR_PARSE);
    const char *too_open[] = {"v", "1", "g", "x", "gv", "0", "so", "2", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(too_open, 12, &b), DE_ERR_PARSE);
    const char *zero_seats[] = {"v", "1", "g", "x", "gv", "0", "so", "0", "st", "0", "p", "2"};
    EXPECT_EQ(decode_pairs(zero_seats, 12, &b), DE_ERR_PARSE);
    const char *neg[] = {"v", "1", "g", "x", "gv", "-1", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(neg, 12, &b), DE_ERR_PARSE);
    const char *big[] = {"v", "1", "g", "x", "gv", "4294967296", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(big, 12, &b), DE_ERR_PARSE);
    const char *empty_num[] = {"v", "1", "g", "x", "gv", "", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(empty_num, 12, &b), DE_ERR_PARSE);
    const char *bad_game[] = {"v", "1", "g", "a b", "gv", "0", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(bad_game, 12, &b), DE_ERR_PARSE);
    const char *long_game[] = {"v",  "1", "g",  "abcdefghijabcdefghijabcdefghijab",
                               "gv", "0", "so", "1", "st", "1", "p", "2"};
    EXPECT_EQ(decode_pairs(long_game, 12, &b), DE_ERR_PARSE);
    /* A record that overruns its length */
    const u8 overrun[] = {5, 'v', '=', '1'};
    EXPECT_EQ(de_session_lan_advert_decode(overrun, sizeof overrun, &b), DE_ERR_PARSE);
    EXPECT_EQ(de_session_lan_advert_decode((const u8 *)"", 0, &b), DE_ERR_PARSE);
    de_error_clear();
}

/* ---- the ticket request codec ---- */

TEST(session_lan, request_codec) {
    u8 m[DE_SESSION_LAN_REQUEST_MAX];
    u32 n = 0;
    de_session_lan_request r;
    ASSERT_EQ(de_session_lan_request_encode("192.168.1.20:7777", "Ana", m, sizeof m, &n), DE_OK);
    ASSERT_EQ(de_session_lan_request_decode(m, n, &r), DE_OK);
    EXPECT_STREQ(r.address, "192.168.1.20:7777");
    EXPECT_STREQ(r.player_name, "Ana");
    ASSERT_EQ(de_session_lan_request_encode("[fe80::1]:9", NULL, m, sizeof m, &n), DE_OK);
    ASSERT_EQ(de_session_lan_request_decode(m, n, &r), DE_OK);
    EXPECT_STREQ(r.player_name, "");

    const char *bad[] = {"",           "127.0.0.1",   "127.0.0.1:0", "127.0.0.1:65536",
                         "host:80",    "[::1]",       "[::1:80",     "::1:80",
                         "1.2.3.4:08", "1.2.3.4:-1",  "[1.2.3.4]:5", "1.2.3.4: 5"};
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        EXPECT_EQ(de_session_lan_request_encode(bad[i], "x", m, sizeof m, &n),
                  DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_request_encode("1.2.3.4:5", "tab\there", m, sizeof m, &n),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_request_encode("1.2.3.4:5", "123456789012345678901234567890123", m,
                                            sizeof m, &n),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_request_encode("1.2.3.4:5", "x", m, 8, &n), DE_ERR_OUT_OF_MEMORY);

    ASSERT_EQ(de_session_lan_request_encode("1.2.3.4:5", "x", m, sizeof m, &n), DE_OK);
    EXPECT_EQ(de_session_lan_request_decode(m, n - 1, &r), DE_ERR_PARSE);  /* short */
    EXPECT_EQ(de_session_lan_request_decode(m, n + 1, &r), DE_ERR_PARSE);  /* trailing byte */
    m[1] = 2;
    EXPECT_EQ(de_session_lan_request_decode(m, n, &r), DE_ERR_PARSE); /* version */
    m[1] = 1;
    m[0] = 1;
    EXPECT_EQ(de_session_lan_request_decode(m, n, &r), DE_ERR_PARSE); /* a JOIN is not one */
    EXPECT_EQ(de_session_lan_request_decode(NULL, 0, &r), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

/* ---- browse ---- */

static void put_advert(u8 *t, u32 *l, const char *game, const char *open) {
    *l = 0;
    de_mdns_txt_add(t, 256, l, "v", "1");
    de_mdns_txt_add(t, 256, l, "g", game);
    de_mdns_txt_add(t, 256, l, "gv", "1");
    de_mdns_txt_add(t, 256, l, "so", open);
    de_mdns_txt_add(t, 256, l, "st", "4");
    de_mdns_txt_add(t, 256, l, "p", "2");
}

TEST(session_lan, browser_found_lost_filter) {
    fake_mdns_net *net = fake_mdns_net_create();
    ASSERT_TRUE(net != NULL);
    de_mdns_backend dev = fake_mdns_backend(net, "10.0.0.2");
    de_session_lan_browser *all = NULL, *only = NULL;
    de_session_lan_browser_desc bd = {.mdns = dev};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &all), DE_OK);
    bd.game = "count21";
    ASSERT_EQ(de_session_lan_browser_create(&bd, &only), DE_OK);
    const char *type = DE_SESSION_LAN_SERVICE_TYPE;
    u8 t[256];
    u32 l = 0;
    put_advert(t, &l, "count21", "3");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad", "10.0.0.5:4000", t, l);
    put_advert(t, &l, "chess", "1");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Chess box", "10.0.0.6:4000", t, l);
    const u8 junk[] = {9, 'v', '=', '1'};
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Broken", "10.0.0.7:4000", junk, sizeof junk);
    put_advert(t, &l, "count21", "3");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Bad address", "not-an-ip:1", t, l);
    fake_mdns_inject(net, "_other._udp", DE_MDNS_FOUND, "Other type", "10.0.0.8:1", t, l);
    de_session_lan_browser_poll(all); /* one backend poll delivers to both browsers */
    EXPECT_EQ(de_session_lan_browser_count(all), 2u);
    EXPECT_EQ(de_session_lan_browser_count(only), 1u);
    de_session_lan_host_info hi;
    ASSERT_TRUE(de_session_lan_browser_get(only, 0, &hi));
    EXPECT_STREQ(hi.name, "Ana's iPad");
    EXPECT_STREQ(hi.address, "10.0.0.5:4000");
    EXPECT_EQ(hi.advert.seats_open, 3u);
    EXPECT_FALSE(de_session_lan_browser_get(only, 1, &hi));

    /* An update changes the entry and the generation; the same advert again changes nothing. */
    const u32 g0 = de_session_lan_browser_generation(only);
    put_advert(t, &l, "count21", "2");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad", "10.0.0.5:4000", t, l);
    de_session_lan_browser_poll(only);
    EXPECT_GT(de_session_lan_browser_generation(only), g0);
    ASSERT_TRUE(de_session_lan_browser_get(only, 0, &hi));
    EXPECT_EQ(hi.advert.seats_open, 2u);
    const u32 g1 = de_session_lan_browser_generation(only);
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad", "10.0.0.5:4000", t, l);
    de_session_lan_browser_poll(only);
    EXPECT_EQ(de_session_lan_browser_generation(only), g1);

    /* A host whose advert turns malformed leaves; LOST removes. */
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Chess box", "10.0.0.6:4000", junk, sizeof junk);
    fake_mdns_inject(net, type, DE_MDNS_LOST, "Ana's iPad", NULL, NULL, 0);
    de_session_lan_browser_poll(all);
    EXPECT_EQ(de_session_lan_browser_count(all), 0u);
    EXPECT_EQ(de_session_lan_browser_count(only), 0u);

    /* Refusals */
    de_session_lan_browser *b = NULL;
    de_session_lan_browser_desc none = {0};
    EXPECT_EQ(de_session_lan_browser_create(&none, &b), DE_ERR_INVALID_ARGUMENT);
    bd.game = "Bad Game";
    EXPECT_EQ(de_session_lan_browser_create(&bd, &b), DE_ERR_INVALID_ARGUMENT);
    bd.game = NULL;
    bd.service_type = "nope";
    EXPECT_EQ(de_session_lan_browser_create(&bd, &b), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(b == NULL);
    de_error_clear();

    de_session_lan_browser_destroy(all);
    de_session_lan_browser_destroy(only);
    de_mdns_backend_destroy(&dev);
    fake_mdns_net_destroy(net);
}

#if DE_HAS_NET

const de_session_plugin_api *count21_plugin_entry(void);

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9};

/* ---- fixture: a LAN host device and a joining device on one fake network ---- */

typedef struct lan_fx {
    fake_mdns_net *net;
    de_mdns_backend host_dev, join_dev;
    de_session_lan_host *lan;
    de_session_host *host;
    de_session_plugin *plugin;
    u32 sid;
    char address[DE_MDNS_ADDRESS_MAX];
} lan_fx;

static void lan_open(lan_fx *f, u32 seats, bool bind) {
    memset(f, 0, sizeof *f);
    f->net = fake_mdns_net_create();
    ASSERT_TRUE(f->net != NULL);
    f->host_dev = fake_mdns_backend(f->net, "127.0.0.1");
    f->join_dev = fake_mdns_backend(f->net, "127.0.0.1");
    de_session_lan_host_desc ld = {.mdns = f->host_dev,
                                   .name = "Test host",
                                   .advert = sample_advert(),
                                   .bind_address = "127.0.0.1:0",
                                   .first_remote_seat = 1};
    ld.advert.seats_total = seats;
    ld.advert.seats_open = seats - 1u;
    de_session_transport t;
    ASSERT_EQ(de_session_lan_host_create(&ld, &f->lan, &t), DE_OK);
    const de_session_host_desc hd = {.mode = DE_SESSION_MODE_LAN, .transport = t,
                                     .grace_ms = 5000};
    ASSERT_EQ(de_session_host_create(&hd, &f->host), DE_OK);
    ASSERT_EQ(de_session_plugin_from_entry(count21_plugin_entry, NULL, &f->plugin), DE_OK);
    const de_session_desc sd = {.plugin = f->plugin, .seats = seats, .seed = k_seed};
    ASSERT_EQ(de_session_create(f->host, &sd, &f->sid), DE_OK);
    if (bind)
        de_session_lan_host_bind(f->lan, f->host, f->sid);
    snprintf(f->address, sizeof f->address, "127.0.0.1:%u",
             (unsigned)de_session_lan_host_port(f->lan));
}

static void lan_close(lan_fx *f) {
    de_session_lan_host_destroy(f->lan);
    de_session_host_destroy(f->host);
    de_session_plugin_unload(f->plugin);
    de_mdns_backend_destroy(&f->host_dev);
    de_mdns_backend_destroy(&f->join_dev);
    fake_mdns_net_destroy(f->net);
}

static void lan_step(lan_fx *f, de_session_udp_client *c) {
    if (c)
        de_session_udp_client_poll(c);
    de_session_lan_host_poll(f->lan);
    de_session_host_update(f->host, 1);
    de_sleep_ns(200000ull);
}

static de_session_lan_join_state run_join(lan_fx *f, de_session_lan_join *j) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    de_session_lan_join_state s = DE_SESSION_LAN_JOIN_PENDING;
    while ((s = de_session_lan_join_poll(j)) == DE_SESSION_LAN_JOIN_PENDING &&
           de_time_now_ns() < end)
        lan_step(f, NULL);
    return s;
}

static u32 wait_msg(lan_fx *f, de_session_udp_client *c, u8 *buf, u32 cap) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    for (;;) {
        const u32 n = de_session_udp_client_recv(c, buf, cap);
        if (n || de_time_now_ns() >= end)
            return n;
        lan_step(f, c);
    }
}

static de_session_lan_join *join_to(const char *address, const char *name) {
    de_session_lan_join *j = NULL;
    const de_session_lan_join_desc jd = {.host_address = address, .player_name = name};
    ASSERT_EQ(de_session_lan_join_create(&jd, &j), DE_OK);
    return j;
}

TEST(session_lan, join_over_udp) {
    lan_fx f;
    lan_open(&f, 2, true);

    /* The joining device finds the host through DNS-SD. */
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = f.join_dev, .game = "count21"};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    de_session_lan_browser_poll(b);
    ASSERT_EQ(de_session_lan_browser_count(b), 1u);
    de_session_lan_host_info hi;
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_STREQ(hi.name, "Test host");
    EXPECT_STREQ(hi.address, f.address);
    EXPECT_EQ(hi.advert.seats_open, 1u);

    /* Ticket, connect token, JOIN with the ticket, WELCOME for seat 1. */
    de_session_lan_join *j = join_to(hi.address, "Ana");
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_NONE);
    de_session_udp_client *c = de_session_lan_join_take_client(j);
    ASSERT_TRUE(c != NULL);
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    u8 m[128];
    ASSERT_EQ(wait_msg(&f, c, m, sizeof m), 42u);
    EXPECT_EQ(m[0], 0x81);
    EXPECT_EQ((u32)(m[2] | (m[3] << 8)), 1u);
    ASSERT_EQ(wait_msg(&f, c, m, sizeof m), 25u);
    EXPECT_EQ(m[0], 0x82);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 1u);
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, f.sid, &info), DE_OK);
    EXPECT_EQ(info.connected, 1u);

    /* The advert follows the seat count and still holds only public keys. */
    ASSERT_EQ(de_session_lan_host_set_seats(f.lan, 0, 2), DE_OK);
    EXPECT_EQ(fake_mdns_adverts(f.net), 1u);
    de_session_lan_browser_poll(b);
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_EQ(hi.advert.seats_open, 0u);
    EXPECT_EQ(de_session_lan_host_set_seats(f.lan, 3, 2), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();

    de_session_udp_client_destroy(c);
    de_session_lan_browser_destroy(b);
    lan_close(&f);
}

TEST(session_lan, advert_has_no_secret) {
    lan_fx f;
    lan_open(&f, 2, true);
    u32 len = 0;
    const u8 *txt = fake_mdns_last_txt(f.net, &len);
    ASSERT_TRUE(de_mdns_txt_valid(txt, len));
    EXPECT_LE(len, 96u);
    /* Every string is one of the six public keys with a short value. */
    const char *keys[] = {"v=", "g=", "gv=", "so=", "st=", "p="};
    for (u32 at = 0; at < len;) {
        const u32 n = txt[at];
        bool known = false;
        for (u32 k = 0; k < 6; ++k) {
            const size_t kl = strlen(keys[k]);
            known |= n > kl && memcmp(txt + at + 1, keys[k], kl) == 0;
        }
        EXPECT_TRUE(known);
        EXPECT_LE(n, 34u); /* a connect token is 171 characters, a ticket 43 */
        at += 1u + n;
    }
    lan_close(&f);
}

TEST(session_lan, refused_when_full) {
    lan_fx f;
    lan_open(&f, 2, true); /* seat 0 is the host's player: one remote seat */
    de_session_lan_join *j = join_to(f.address, "Ana");
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    de_session_lan_join_destroy(j); /* also destroys the client nobody took */
    j = join_to(f.address, "Ben");
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_FULL);
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    lan_close(&f);
}

TEST(session_lan, refused_not_open) {
    lan_fx f;
    lan_open(&f, 2, false);
    de_session_lan_join *j = join_to(f.address, NULL);
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_NOT_OPEN);
    de_session_lan_join_destroy(j);
    lan_close(&f);
}

TEST(session_lan, refused_bad_address) {
    lan_fx f;
    lan_open(&f, 2, true);
    /* A request that names another port, sent on a raw direct connection. */
    de_session_udp_client *c = NULL;
    const de_session_udp_client_desc cd = {.server_address = f.address};
    ASSERT_EQ(de_session_udp_client_create(&cd, &c), DE_OK);
    const u16 port = de_session_lan_host_port(f.lan);
    char other[DE_MDNS_ADDRESS_MAX];
    snprintf(other, sizeof other, "127.0.0.1:%u", (unsigned)(port == 65535u ? 1u : port + 1u));
    u8 req[DE_SESSION_LAN_REQUEST_MAX];
    u32 n = 0;
    ASSERT_EQ(de_session_lan_request_encode(other, "x", req, sizeof req, &n), DE_OK);
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CONNECTING &&
           de_time_now_ns() < end)
        lan_step(&f, c);
    ASSERT_EQ(de_session_udp_client_send(c, req, n), DE_OK);
    u8 m[16];
    ASSERT_EQ(wait_msg(&f, c, m, sizeof m), 5u);
    EXPECT_EQ(m[0], 0xC1);
    EXPECT_EQ(m[1], (u8)DE_SESSION_LAN_REFUSED_BAD_REQUEST);
    de_session_udp_client_destroy(c);

    /* A JOIN on the ticket connection is not a ticket request either. */
    ASSERT_EQ(de_session_udp_client_create(&cd, &c), DE_OK);
    while (de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CONNECTING &&
           de_time_now_ns() < end + (u64)WAIT_MS * 1000000ull)
        lan_step(&f, c);
    u8 ticket[DE_SESSION_TICKET_BYTES], join[2 + DE_SESSION_TICKET_BYTES];
    ASSERT_EQ(de_session_issue_ticket(f.host, f.sid, 1, ticket), DE_OK);
    join[0] = 1;
    join[1] = (u8)sizeof ticket;
    memcpy(join + 2, ticket, sizeof ticket);
    ASSERT_EQ(de_session_udp_client_send(c, join, sizeof join), DE_OK);
    ASSERT_EQ(wait_msg(&f, c, m, sizeof m), 5u);
    EXPECT_EQ(m[0], 0xC1);
    de_session_udp_client_destroy(c);

    de_session_lan_join *j = NULL;
    de_session_lan_join_desc jd = {.host_address = "localhost:1"};
    EXPECT_EQ(de_session_lan_join_create(&jd, &j), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_join_create(NULL, &j), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(j == NULL);
    de_session_lan_host *l2 = NULL;
    de_session_transport t2;
    de_session_lan_host_desc bad = {.name = "a.b", .advert = sample_advert()};
    EXPECT_EQ(de_session_lan_host_create(&bad, &l2, &t2), DE_ERR_INVALID_ARGUMENT);
    bad.name = NULL;
    bad.advert.game[0] = '\0';
    EXPECT_EQ(de_session_lan_host_create(&bad, &l2, &t2), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(l2 == NULL);
    de_error_clear();
    lan_close(&f);
}

#else

TEST(session_lan, unsupported_without_net) {
    de_session_lan_host *l = NULL;
    de_session_transport t;
    EXPECT_EQ(de_session_lan_host_create(NULL, &l, &t), DE_ERR_UNSUPPORTED);
    de_session_lan_join *j = NULL;
    EXPECT_EQ(de_session_lan_join_create(NULL, &j), DE_ERR_UNSUPPORTED);
}

#endif
