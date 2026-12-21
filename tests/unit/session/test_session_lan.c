/* LAN session discovery and join tickets (DENG-1088, Disegno DBE-R16; reuses the DENG-1097 ticket
 * reply and the DENG-1105 client helper).
 *
 * DNS-SD is the in-process fake of fake_mdns.c: no test sends multicast or binds port 5353. The
 * ticket and session traffic is real encrypted UDP on 127.0.0.1 with ephemeral ports.
 *
 * advert_codec, advert_decode_rejects, advert_has_no_secret   the public TXT record
 * request_codec                                               TICKET_REQUEST parsing
 * browser_found_lost_filter                                   browse list, game filter, bad adverts
 * advert_session_id                 DENG-944: the optional public `id` key
 * browser_dedup_session_id          DENG-944: one entry per session across a DNS-SD rename
 * browser_found_after_ms            DENG-944: discovery time, kept across updates
 * host_advert_session_id            DENG-944: a host gets a random id unless the game sets one
 * join_over_udp                     discover, ticket, connect token, JOIN with the text ticket,
 *                                   WELCOME (full path through create_from_ticket)
 * refused_when_full, refused_not_open, refused_bad_address    the host's refusals
 *
 * Host authentication (DENG-1112, CPace over the join code):
 * request_codec_auth                version 2 requests
 * auth_wrong_code                   a wrong code is refused and counted; no ticket
 * auth_attempt_limit                the host locks after max_failed_attempts; a new code unlocks
 * auth_mitm_relay                   a relay with its own keys learns nothing and joins nobody
 * auth_downgrade                    a clear reply to an authenticating join fails it
 * auth_opt_out                      v1 needs both explicit opt-outs; a join needs a valid code */
#include <stdio.h>
#include <string.h>

#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_lan.h>
#include <dengine/de_net.h>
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
    /* DENG-1111: a link-local IPv6 address with a numeric scope id. */
    ASSERT_EQ(de_session_lan_request_encode("[fe80::1%4]:7777", "Ana", m, sizeof m, &n), DE_OK);
    ASSERT_EQ(de_session_lan_request_decode(m, n, &r), DE_OK);
    EXPECT_STREQ(r.address, "[fe80::1%4]:7777");
    const char *scoped_bad[] = {"[fe80::1%]:9", "[fe80::1%en0]:9", "[%4]:9", "[fe80::1%4%5]:9",
                                "[fe80::1%4x]:9", "[fe80::1%99999999999]:9", "fe80::1%4:9",
                                "1.2.3.4%4:9", "[1.2.3.4%4]:9"};
    for (u32 i = 0; i < sizeof scoped_bad / sizeof scoped_bad[0]; ++i)
        EXPECT_EQ(de_session_lan_request_encode(scoped_bad[i], "x", m, sizeof m, &n),
                  DE_ERR_INVALID_ARGUMENT);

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

/* ---- the session id (DENG-944) ---- */

TEST(session_lan, advert_session_id) {
    u8 txt[128];
    u32 len = 0;
    de_session_lan_advert a = sample_advert(), b;
    /* Absent: 0, and nothing is written. */
    ASSERT_EQ(de_session_lan_advert_encode(&a, txt, sizeof txt, &len), DE_OK);
    de_str v;
    EXPECT_FALSE(de_mdns_txt_find(txt, len, "id", &v));
    ASSERT_EQ(de_session_lan_advert_decode(txt, len, &b), DE_OK);
    EXPECT_EQ(b.session_id, 0u);
    /* Round trip, the largest id included, and the record stays under 128 bytes with the longest
     * values. */
    const u64 ids[] = {1u, 0x0123456789abcdefull, 0xffffffffffffffffull};
    for (u32 i = 0; i < 3; ++i) {
        a.session_id = ids[i];
        ASSERT_EQ(de_session_lan_advert_encode(&a, txt, sizeof txt, &len), DE_OK);
        ASSERT_EQ(de_session_lan_advert_decode(txt, len, &b), DE_OK);
        EXPECT_EQ(b.session_id, ids[i]);
    }
    ASSERT_TRUE(de_mdns_txt_find(txt, len, "id", &v));
    EXPECT_EQ(v.len, 16u);
    de_session_lan_advert big = {.game_version = 0xffffffffu, .seats_open = DE_SESSION_SEATS_MAX,
                                 .seats_total = DE_SESSION_SEATS_MAX, .protocol = 0xffffffffu,
                                 .version = DE_SESSION_LAN_ADVERT_VERSION,
                                 .session_id = 0xffffffffffffffffull};
    memset(big.game, 'g', DE_SESSION_LAN_GAME_MAX);
    ASSERT_EQ(de_session_lan_advert_encode(&big, txt, sizeof txt, &len), DE_OK);
    EXPECT_LE(len, 128u);

    /* Upper-case hex reads; a bad id is a parse error, not an advert without one. */
    const char *bad[] = {"", "0", "00000000", "xyz", "12345678901234567", "-1", "1 "};
    for (u32 i = 0; i < 8; ++i) {
        u32 l = 0;
        a.session_id = 0;
        ASSERT_EQ(de_session_lan_advert_encode(&a, txt, sizeof txt, &l), DE_OK);
        const char *id = i < 7 ? bad[i] : "ABCDEF";
        if (de_mdns_txt_add(txt, sizeof txt, &l, "id", id) != DE_OK) {
            de_error_clear(); /* not printable ASCII for the TXT writer: nothing to test */
            continue;
        }
        const de_result r = de_session_lan_advert_decode(txt, l, &b);
        if (i < 7) {
            EXPECT_EQ(r, DE_ERR_PARSE);
        } else {
            EXPECT_EQ(r, DE_OK);
            EXPECT_EQ(b.session_id, 0xabcdefu);
        }
    }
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

static void put_advert_id(u8 *t, u32 *l, const char *open, const char *id) {
    put_advert(t, l, "count21", open);
    de_mdns_txt_add(t, 256, l, "id", id);
}

TEST(session_lan, browser_dedup_session_id) {
    fake_mdns_net *net = fake_mdns_net_create();
    ASSERT_TRUE(net != NULL);
    de_mdns_backend dev = fake_mdns_backend(net, "10.0.0.2");
    de_session_lan_browser *b = NULL;
    de_session_lan_browser_desc bd = {.mdns = dev};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    const char *type = DE_SESSION_LAN_SERVICE_TYPE;
    u8 t[256];
    u32 l = 0;
    /* The same instance twice (two interfaces) is one entry. */
    put_advert_id(t, &l, "3", "a1");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad", "10.0.0.5:4000", t, l);
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad", "10.0.0.5:4000", t, l);
    /* Another host with another id, and one with no id. */
    put_advert_id(t, &l, "3", "b2");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ben's Mac", "10.0.0.6:4000", t, l);
    put_advert(t, &l, "count21", "3");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Old host", "10.0.0.7:4000", t, l);
    de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 3u);

    /* DNS-SD renamed Ana's host after a name conflict: same id, new name, one entry. */
    put_advert_id(t, &l, "2", "a1");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Ana's iPad (2)", "10.0.0.5:4000", t, l);
    de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 3u);
    de_session_lan_host_info hi;
    u32 ana = 0, seen = 0;
    for (u32 i = 0; i < de_session_lan_browser_count(b); ++i) {
        ASSERT_TRUE(de_session_lan_browser_get(b, i, &hi));
        if (hi.advert.session_id == 0xa1u) {
            ana = i;
            ++seen;
        }
    }
    EXPECT_EQ(seen, 1u);
    ASSERT_TRUE(de_session_lan_browser_get(b, ana, &hi));
    EXPECT_STREQ(hi.name, "Ana's iPad (2)");
    EXPECT_EQ(hi.advert.seats_open, 2u);
    /* The old name going away removes nothing; the new name going away removes the host. */
    fake_mdns_inject(net, type, DE_MDNS_LOST, "Ana's iPad", NULL, NULL, 0);
    de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 3u);
    fake_mdns_inject(net, type, DE_MDNS_LOST, "Ana's iPad (2)", NULL, NULL, 0);
    de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 2u);
    /* Hosts without an id are still told apart by name. */
    put_advert(t, &l, "count21", "1");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Other old host", "10.0.0.8:4000", t, l);
    de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 3u);

    de_session_lan_browser_destroy(b);
    de_mdns_backend_destroy(&dev);
    fake_mdns_net_destroy(net);
}

TEST(session_lan, browser_found_after_ms) {
    fake_mdns_net *net = fake_mdns_net_create();
    ASSERT_TRUE(net != NULL);
    de_mdns_backend dev = fake_mdns_backend(net, "10.0.0.2");
    de_session_lan_browser *b = NULL;
    de_session_lan_browser_desc bd = {.mdns = dev};
    const u64 t0 = de_time_now_ns();
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    /* Nothing advertised: polling until a deadline finds nothing (the browse timeout path). */
    const u64 deadline = de_time_now_ns() + 30u * 1000000u;
    while (de_time_now_ns() < deadline)
        de_session_lan_browser_poll(b);
    EXPECT_EQ(de_session_lan_browser_count(b), 0u);
    EXPECT_EQ(de_session_lan_browser_generation(b), 0u);

    const char *type = DE_SESSION_LAN_SERVICE_TYPE;
    u8 t[256];
    u32 l = 0;
    put_advert_id(t, &l, "3", "c3");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Cy's phone", "10.0.0.9:4000", t, l);
    de_session_lan_browser_poll(b);
    const u64 elapsed_ms = (de_time_now_ns() - t0) / 1000000u;
    de_session_lan_host_info hi;
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_GE(hi.found_after_ms, 30u);
    EXPECT_LE((u64)hi.found_after_ms, elapsed_ms);
    /* An advert update keeps the first-seen time. */
    const u32 first = hi.found_after_ms;
    const u64 later = de_time_now_ns() + 5u * 1000000u;
    while (de_time_now_ns() < later)
        de_session_lan_browser_poll(b);
    put_advert_id(t, &l, "2", "c3");
    fake_mdns_inject(net, type, DE_MDNS_FOUND, "Cy's phone", "10.0.0.9:4000", t, l);
    de_session_lan_browser_poll(b);
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_EQ(hi.advert.seats_open, 2u);
    EXPECT_EQ(hi.found_after_ms, first);

    de_session_lan_browser_destroy(b);
    de_mdns_backend_destroy(&dev);
    fake_mdns_net_destroy(net);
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

static void lan_open_ex(lan_fx *f, u32 seats, bool bind, u32 max_failed, bool allow_unauth) {
    memset(f, 0, sizeof *f);
    f->net = fake_mdns_net_create();
    ASSERT_TRUE(f->net != NULL);
    f->host_dev = fake_mdns_backend(f->net, "127.0.0.1");
    f->join_dev = fake_mdns_backend(f->net, "127.0.0.1");
    de_session_lan_host_desc ld = {.mdns = f->host_dev,
                                   .name = "Test host",
                                   .advert = sample_advert(),
                                   .bind_address = "127.0.0.1:0",
                                   .first_remote_seat = 1,
                                   .max_failed_attempts = max_failed,
                                   .allow_unauthenticated = allow_unauth};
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

static void lan_open(lan_fx *f, u32 seats, bool bind) { lan_open_ex(f, seats, bind, 0, false); }

/* The host's code, read through the public API (what the host's screen shows). */
static const char *lan_code(lan_fx *f) {
    static char code[DE_SESSION_LAN_CODE_DIGITS + 1];
    if (!de_session_lan_host_code(f->lan, code))
        code[0] = '\0';
    return code;
}

/* A well-formed code that is not the host's. */
static const char *wrong_code(lan_fx *f, u32 k) {
    static char code[DE_SESSION_LAN_CODE_DIGITS + 1];
    memcpy(code, lan_code(f), sizeof code);
    code[0] = (char)('0' + (code[0] - '0' + 1 + (int)(k % 9u)) % 10);
    return code;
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

static de_session_lan_join *join_to(const char *address, const char *name, const char *code) {
    de_session_lan_join *j = NULL;
    const de_session_lan_join_desc jd = {.host_address = address, .player_name = name,
                                         .code = code};
    ASSERT_EQ(de_session_lan_join_create(&jd, &j), DE_OK);
    return j;
}

TEST(session_lan, join_over_udp) {
    lan_fx f;
    lan_open(&f, 2, true);
    char code[DE_SESSION_LAN_CODE_DIGITS + 1];
    ASSERT_TRUE(de_session_lan_host_code(f.lan, code));
    EXPECT_EQ(strlen(code), (size_t)DE_SESSION_LAN_CODE_DIGITS);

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
    de_session_lan_join *j = join_to(hi.address, "Ana", code);
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_NONE);
    EXPECT_TRUE(de_session_lan_join_authenticated(j));
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 0u);
    de_session_udp_client *c = de_session_lan_join_take_client(j);
    ASSERT_TRUE(c != NULL);
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    u8 m[128];
    /* DENG-1396: the host recorded the joiner's name, so WELCOME carries it (seat 0: no name). */
    const u32 wn = wait_msg(&f, c, m, sizeof m);
    ASSERT_EQ(wn, 42u + 1u + 1u + 3u);
    EXPECT_EQ(m[0], 0x81);
    EXPECT_EQ((u32)(m[2] | (m[3] << 8)), 1u);
    de_session_welcome wp;
    ASSERT_EQ(de_session_welcome_parse(m, wn, &wp), DE_OK);
    EXPECT_STREQ(de_session_welcome_seat_name(&wp, 0), "");
    EXPECT_STREQ(de_session_welcome_seat_name(&wp, 1), "Ana");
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
    EXPECT_LE(len, 128u);
    /* Every string is one of the seven public keys with a short value. */
    const char *keys[] = {"v=", "g=", "gv=", "so=", "st=", "p=", "id="};
    for (u32 at = 0; at < len;) {
        const u32 n = txt[at];
        bool known = false;
        for (u32 k = 0; k < 7; ++k) {
            const size_t kl = strlen(keys[k]);
            known |= n > kl && memcmp(txt + at + 1, keys[k], kl) == 0;
        }
        EXPECT_TRUE(known);
        EXPECT_LE(n, 34u); /* a connect token is 171 characters, a ticket 43 */
        at += 1u + n;
    }
    lan_close(&f);
}

/* DENG-944: the host advertises a random public id unless the game sets one; the browser on the
 * other device reads it back. */
TEST(session_lan, host_advert_session_id) {
    lan_fx f;
    lan_open(&f, 2, true);
    de_session_lan_advert a;
    ASSERT_TRUE(de_session_lan_host_advert(f.lan, &a));
    EXPECT_NE(a.session_id, 0u);
    EXPECT_FALSE(de_session_lan_host_advert(NULL, &a));
    EXPECT_FALSE(de_session_lan_host_advert(f.lan, NULL));
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = f.join_dev};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    de_session_lan_browser_poll(b);
    ASSERT_EQ(de_session_lan_browser_count(b), 1u);
    de_session_lan_host_info hi;
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_EQ(hi.advert.session_id, a.session_id);
    /* set_seats keeps the id. */
    ASSERT_EQ(de_session_lan_host_set_seats(f.lan, 0, 2), DE_OK);
    de_session_lan_browser_poll(b);
    ASSERT_TRUE(de_session_lan_browser_get(b, 0, &hi));
    EXPECT_EQ(hi.advert.seats_open, 0u);
    EXPECT_EQ(hi.advert.session_id, a.session_id);
    de_session_lan_browser_destroy(b);
    lan_close(&f);

    /* A game-chosen id (for example from a backend lobby) is advertised as given. */
    fake_mdns_net *net = fake_mdns_net_create();
    ASSERT_TRUE(net != NULL);
    de_mdns_backend dev = fake_mdns_backend(net, "127.0.0.1");
    de_session_lan_host_desc ld = {.mdns = dev, .advert = sample_advert(),
                                   .bind_address = "127.0.0.1:0"};
    ld.advert.session_id = 0x5eedu;
    de_session_lan_host *lan = NULL;
    de_session_transport t;
    ASSERT_EQ(de_session_lan_host_create(&ld, &lan, &t), DE_OK);
    ASSERT_TRUE(de_session_lan_host_advert(lan, &a));
    EXPECT_EQ(a.session_id, 0x5eedu);
    u32 len = 0;
    const u8 *txt = fake_mdns_last_txt(net, &len);
    de_session_lan_advert got;
    ASSERT_EQ(de_session_lan_advert_decode(txt, len, &got), DE_OK);
    EXPECT_EQ(got.session_id, 0x5eedu);
    de_session_lan_host_destroy(lan);
    de_mdns_backend_destroy(&dev);
    fake_mdns_net_destroy(net);
}

TEST(session_lan, refused_when_full) {
    lan_fx f;
    lan_open(&f, 2, true); /* seat 0 is the host's player: one remote seat */
    de_session_lan_join *j = join_to(f.address, "Ana", lan_code(&f));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    de_session_lan_join_destroy(j); /* also destroys the client nobody took */
    j = join_to(f.address, "Ben", lan_code(&f));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_FULL);
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    lan_close(&f);
}

TEST(session_lan, refused_not_open) {
    lan_fx f;
    lan_open(&f, 2, false);
    de_session_lan_join *j = join_to(f.address, NULL, lan_code(&f));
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
    de_session_lan_join_desc jd = {.host_address = "localhost:1", .code = "123456"};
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

/* ---- host authentication (DENG-1112) ---- */

/* A raw ticket connection to `address`, connected. */
static de_session_udp_client *raw_conn(lan_fx *f, const char *address) {
    de_session_udp_client *c = NULL;
    const de_session_udp_client_desc cd = {.server_address = address};
    ASSERT_EQ(de_session_udp_client_create(&cd, &c), DE_OK);
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    while (de_session_udp_client_get_state(c) == DE_SESSION_UDP_CLIENT_CONNECTING &&
           de_time_now_ns() < end)
        lan_step(f, c);
    return c;
}

static void random32(u8 out[32]) { ASSERT_EQ(de_net_server_key_generate(out), DE_OK); }

TEST(session_lan, request_codec_auth) {
    u8 sid[DE_SESSION_LAN_SID_BYTES], share[DE_SESSION_LAN_SHARE_BYTES];
    for (u32 i = 0; i < sizeof sid; ++i)
        sid[i] = (u8)(i + 1);
    for (u32 i = 0; i < sizeof share; ++i)
        share[i] = (u8)(0xA0 + i);
    u8 m[DE_SESSION_LAN_REQUEST_MAX];
    u32 n = 0;
    de_session_lan_request r;
    ASSERT_EQ(de_session_lan_request_encode_auth("192.168.1.20:7777", "Ana", sid, share, m,
                                                 sizeof m, &n),
              DE_OK);
    ASSERT_EQ(de_session_lan_request_decode(m, n, &r), DE_OK);
    EXPECT_EQ(r.version, 2u);
    EXPECT_STREQ(r.address, "192.168.1.20:7777");
    EXPECT_STREQ(r.player_name, "Ana");
    EXPECT_EQ(memcmp(r.sid, sid, sizeof sid), 0);
    EXPECT_EQ(memcmp(r.share, share, sizeof share), 0);
    EXPECT_EQ(de_session_lan_request_decode(m, n - 1, &r), DE_ERR_PARSE);
    EXPECT_EQ(de_session_lan_request_decode(m, n + 1, &r), DE_ERR_PARSE);
    EXPECT_EQ(de_session_lan_request_decode(m, 40, &r), DE_ERR_PARSE); /* cut in the share */
    EXPECT_EQ(de_session_lan_request_encode_auth("1.2.3.4:5", "x", NULL, share, m, sizeof m, &n),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_request_encode_auth("1.2.3.4", "x", sid, share, m, sizeof m, &n),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_lan_request_encode_auth("1.2.3.4:5", "x", sid, share, m, 30, &n),
              DE_ERR_OUT_OF_MEMORY);
    ASSERT_EQ(de_session_lan_request_encode("1.2.3.4:5", "x", m, sizeof m, &n), DE_OK);
    ASSERT_EQ(de_session_lan_request_decode(m, n, &r), DE_OK);
    EXPECT_EQ(r.version, 1u);
    de_error_clear();
}

TEST(session_lan, auth_wrong_code) {
    lan_fx f;
    lan_open(&f, 2, true);
    de_session_lan_join *j = join_to(f.address, "Ana", wrong_code(&f, 0));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_BAD_CODE);
    EXPECT_FALSE(de_session_lan_join_authenticated(j));
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 1u);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 0u);

    /* The right code still joins, and a success does not clear the count. */
    j = join_to(f.address, "Ana", lan_code(&f));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_TRUE(de_session_lan_join_authenticated(j));
    de_session_lan_join_destroy(j);
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 1u);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 1u);
    lan_close(&f);
}

TEST(session_lan, auth_attempt_limit) {
    lan_fx f;
    lan_open_ex(&f, 2, true, 3, false);
    for (u32 i = 0; i < 3; ++i) {
        de_session_lan_join *j = join_to(f.address, "Mallory", wrong_code(&f, i));
        ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
        EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_BAD_CODE);
        de_session_lan_join_destroy(j);
    }
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 3u);

    /* Locked: even the right code is refused before any key exchange. */
    char old[DE_SESSION_LAN_CODE_DIGITS + 1];
    memcpy(old, lan_code(&f), sizeof old);
    de_session_lan_join *j = join_to(f.address, "Ana", old);
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_LOCKED);
    de_session_lan_join_destroy(j);
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 3u);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 0u);

    /* A new code unlocks the host. */
    ASSERT_EQ(de_session_lan_host_new_code(f.lan), DE_OK);
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 0u);
    j = join_to(f.address, "Ana", lan_code(&f));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_TRUE(de_session_lan_join_authenticated(j));
    de_session_lan_join_destroy(j);
    EXPECT_EQ(de_session_lan_host_new_code(NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    lan_close(&f);
}

/* ---- a man in the middle: a UDP server the victim dials, a client to the real host ---- */

typedef struct mitm {
    de_session_udp *udp;
    de_session_transport t;
    u64 conn;
    u32 got;     /* messages from the victim */
    u8 last[DE_SESSION_LAN_REQUEST_MAX];
    u32 last_len;
    char address[DE_MDNS_ADDRESS_MAX];
} mitm;

static de_result mitm_connect(void *user, u64 conn) {
    ((mitm *)user)->conn = conn;
    return DE_OK;
}
static void mitm_message(void *user, u64 conn, const void *data, u32 size) {
    mitm *m = (mitm *)user;
    (void)conn;
    m->last_len = size < sizeof m->last ? size : (u32)sizeof m->last;
    memcpy(m->last, data, m->last_len);
    ++m->got;
}
static void mitm_disconnect(void *user, u64 conn) { (void)user, (void)conn; }
static bool mitm_route(void *user, const de_session_udp_peer *peer, de_session_endpoint *out) {
    (void)peer;
    *out = (de_session_endpoint){mitm_connect, mitm_message, mitm_disconnect, user};
    return true;
}

static void mitm_open(mitm *m) {
    memset(m, 0, sizeof *m);
    const de_session_udp_desc ud = {.bind_address = "127.0.0.1:0", .route = mitm_route,
                                    .route_user = m};
    ASSERT_EQ(de_session_udp_create(&ud, &m->udp, &m->t), DE_OK);
    snprintf(m->address, sizeof m->address, "127.0.0.1:%u", (unsigned)de_session_udp_port(m->udp));
}

/* Polls the victim's join, the relay and the host until the relay has `count` messages or the
 * join ends. */
static de_session_lan_join_state mitm_wait(lan_fx *f, mitm *m, de_session_lan_join *j, u32 count) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    de_session_lan_join_state s = DE_SESSION_LAN_JOIN_PENDING;
    while ((s = de_session_lan_join_poll(j)) == DE_SESSION_LAN_JOIN_PENDING && m->got < count &&
           de_time_now_ns() < end) {
        de_session_udp_poll(m->udp);
        lan_step(f, NULL);
    }
    return s;
}

static de_session_lan_join_state mitm_finish(lan_fx *f, mitm *m, de_session_lan_join *j) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000ull;
    de_session_lan_join_state s = DE_SESSION_LAN_JOIN_PENDING;
    while ((s = de_session_lan_join_poll(j)) == DE_SESSION_LAN_JOIN_PENDING &&
           de_time_now_ns() < end) {
        de_session_udp_poll(m->udp);
        lan_step(f, NULL);
    }
    return s;
}

TEST(session_lan, auth_mitm_relay) {
    lan_fx f;
    lan_open(&f, 2, true);
    mitm m;
    mitm_open(&m);

    /* The victim found the relay (it can advertise "Test host" too) and types the right code. */
    de_session_lan_join *j = join_to(m.address, "Ana", lan_code(&f));
    ASSERT_EQ(mitm_wait(&f, &m, j, 1), DE_SESSION_LAN_JOIN_PENDING);
    ASSERT_EQ(m.got, 1u);
    de_session_lan_request vr;
    ASSERT_EQ(de_session_lan_request_decode(m.last, m.last_len, &vr), DE_OK);
    EXPECT_EQ(vr.version, 2u);

    /* Toward the host: the relay's own request, with its own share for the host address. */
    de_session_udp_client *up = raw_conn(&f, f.address);
    u8 sid[DE_SESSION_LAN_SID_BYTES], share[32], req[DE_SESSION_LAN_REQUEST_MAX];
    random32(share);
    memcpy(sid, share, sizeof sid);
    random32(share);
    u32 n = 0;
    ASSERT_EQ(de_session_lan_request_encode_auth(f.address, "Ana", sid, share, req, sizeof req, &n),
              DE_OK);
    ASSERT_EQ(de_session_udp_client_send(up, req, n), DE_OK);
    u8 hm[64];
    ASSERT_EQ(wait_msg(&f, up, hm, sizeof hm), 33u);
    EXPECT_EQ(hm[0], 0xC2); /* CHALLENGE */

    /* Toward the victim: a CHALLENGE with the relay's own share. */
    u8 ch[33];
    ch[0] = 0xC2;
    random32(ch + 1);
    ASSERT_EQ(m.t.send(m.t.user, m.conn, ch, sizeof ch), DE_OK);
    ASSERT_EQ(mitm_wait(&f, &m, j, 2), DE_SESSION_LAN_JOIN_PENDING);
    ASSERT_EQ(m.got, 2u);
    ASSERT_EQ(m.last_len, 33u);
    EXPECT_EQ(m.last[0], 0x42); /* the victim's CONFIRM */

    /* The victim's CONFIRM, relayed to the host, does not match the host's keys. */
    ASSERT_EQ(de_session_udp_client_send(up, m.last, m.last_len), DE_OK);
    ASSERT_EQ(wait_msg(&f, up, hm, sizeof hm), 5u);
    EXPECT_EQ(hm[0], 0xC1);
    EXPECT_EQ(hm[1], (u8)DE_SESSION_LAN_REFUSED_BAD_CODE);
    EXPECT_EQ(de_session_lan_host_failed_attempts(f.lan), 1u);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 0u);
    de_session_udp_client_destroy(up);

    /* A sealed reply under any key but the victim's fails the join. */
    u8 sealed[1 + 24 + 16 + 64];
    memset(sealed, 0x5A, sizeof sealed);
    sealed[0] = 0xC3;
    ASSERT_EQ(m.t.send(m.t.user, m.conn, sealed, sizeof sealed), DE_OK);
    EXPECT_EQ(mitm_finish(&f, &m, j), DE_SESSION_LAN_JOIN_FAILED);
    EXPECT_FALSE(de_session_lan_join_authenticated(j));
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);

    de_session_udp_destroy(m.udp);
    lan_close(&f);
}

TEST(session_lan, auth_downgrade) {
    lan_fx f;
    lan_open(&f, 2, true);
    mitm m;
    mitm_open(&m);
    /* The relay answers an authenticating join with a clear TICKET_REPLY (the opt-out form). */
    de_session_lan_join *j = join_to(m.address, "Ana", lan_code(&f));
    ASSERT_EQ(mitm_wait(&f, &m, j, 1), DE_SESSION_LAN_JOIN_PENDING);
    static const char reply[] = "\xC0{\"ticket\":\"x\"}";
    ASSERT_EQ(m.t.send(m.t.user, m.conn, reply, sizeof reply - 1u), DE_OK);
    EXPECT_EQ(mitm_finish(&f, &m, j), DE_SESSION_LAN_JOIN_FAILED);
    de_session_lan_join_destroy(j);

    /* A second CHALLENGE after CONFIRM fails it too. */
    j = join_to(m.address, "Ana", lan_code(&f));
    const u32 base = m.got;
    ASSERT_EQ(mitm_wait(&f, &m, j, base + 1), DE_SESSION_LAN_JOIN_PENDING);
    u8 ch[33];
    ch[0] = 0xC2;
    random32(ch + 1);
    ASSERT_EQ(m.t.send(m.t.user, m.conn, ch, sizeof ch), DE_OK);
    ASSERT_EQ(mitm_wait(&f, &m, j, base + 2), DE_SESSION_LAN_JOIN_PENDING);
    ASSERT_EQ(m.t.send(m.t.user, m.conn, ch, sizeof ch), DE_OK);
    EXPECT_EQ(mitm_finish(&f, &m, j), DE_SESSION_LAN_JOIN_FAILED);
    de_session_lan_join_destroy(j);

    /* A low-order share (all zero) in CHALLENGE fails without sending CONFIRM. */
    j = join_to(m.address, "Ana", lan_code(&f));
    const u32 base2 = m.got;
    ASSERT_EQ(mitm_wait(&f, &m, j, base2 + 1), DE_SESSION_LAN_JOIN_PENDING);
    memset(ch + 1, 0, 32);
    ASSERT_EQ(m.t.send(m.t.user, m.conn, ch, sizeof ch), DE_OK);
    EXPECT_EQ(mitm_finish(&f, &m, j), DE_SESSION_LAN_JOIN_FAILED);
    EXPECT_EQ(m.got, base2 + 1);
    de_session_lan_join_destroy(j);

    de_session_udp_destroy(m.udp);
    lan_close(&f);
}

TEST(session_lan, auth_opt_out) {
    /* A default host refuses the unauthenticated request. */
    lan_fx f;
    lan_open(&f, 2, true);
    de_session_lan_join *j = NULL;
    de_session_lan_join_desc jd = {.host_address = f.address, .skip_host_auth = true};
    ASSERT_EQ(de_session_lan_join_create(&jd, &j), DE_OK);
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_REFUSED);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_AUTH_REQUIRED);
    de_session_lan_join_destroy(j);

    /* A join needs a code of exactly six digits unless it opts out. */
    const char *bad[] = {NULL, "", "12345", "1234567", "12345a", " 12345"};
    jd.skip_host_auth = false;
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        jd.code = bad[i];
        EXPECT_EQ(de_session_lan_join_create(&jd, &j), DE_ERR_INVALID_ARGUMENT);
        EXPECT_TRUE(j == NULL);
    }
    de_error_clear();
    lan_close(&f);

    /* With both opt-outs, the old clear ticket works; the authenticated join still works. */
    lan_open_ex(&f, 3, true, 0, true);
    jd = (de_session_lan_join_desc){.host_address = f.address, .skip_host_auth = true};
    ASSERT_EQ(de_session_lan_join_create(&jd, &j), DE_OK);
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_FALSE(de_session_lan_join_authenticated(j));
    de_session_lan_join_destroy(j);
    j = join_to(f.address, "Ana", lan_code(&f));
    ASSERT_EQ(run_join(&f, j), DE_SESSION_LAN_JOIN_READY);
    EXPECT_TRUE(de_session_lan_join_authenticated(j));
    de_session_lan_join_destroy(j);
    EXPECT_EQ(de_session_lan_host_tickets_issued(f.lan), 2u);
    lan_close(&f);
}

#else

TEST(session_lan, unsupported_without_net) {
    de_session_lan_host *l = NULL;
    de_session_transport t;
    EXPECT_EQ(de_session_lan_host_create(NULL, &l, &t), DE_ERR_UNSUPPORTED);
    de_session_lan_join *j = NULL;
    EXPECT_EQ(de_session_lan_join_create(NULL, &j), DE_ERR_UNSUPPORTED);
    const de_session_lan_join_desc jd = {.host_address = "127.0.0.1:1", .code = "123456"};
    EXPECT_EQ(de_session_lan_join_create(&jd, &j), DE_ERR_UNSUPPORTED);
    char code[DE_SESSION_LAN_CODE_DIGITS + 1];
    EXPECT_FALSE(de_session_lan_host_code(l, code));
    EXPECT_EQ(de_session_lan_host_new_code(l), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_session_lan_host_failed_attempts(l), 0u);
    EXPECT_FALSE(de_session_lan_join_authenticated(j));
    de_error_clear();
}

#endif
