/* The joining side of LAN sessions (DENG-1439; DENG-1088, Disegno DBE-R16): what module
 * session_client builds, without the host (module backend). This test links de_session_client
 * only, so it builds and runs on the iOS simulator (tools/ios/run_sim_tests.sh), where the backend
 * module is off. The end-to-end join against a real host stays in test_session_lan.c.
 *
 * DNS-SD is the in-process fake of fake_mdns.c: no test sends multicast or binds port 5353.
 *
 * advert_codec, advert_decode_rejects   the public TXT record
 * request_codec, request_codec_auth     TICKET_REQUEST (versions 1 and 2)
 * advert_session_id                     DENG-944: the optional public `id` key
 * browser_found_lost_filter             browse list, game filter, bad adverts
 * browser_dedup_session_id              DENG-944: one entry per session across a DNS-SD rename
 * browser_found_after_ms                DENG-944: discovery time, kept across updates
 * join_create_rejects                   bad address, missing or malformed code, NULLs; an
 *                                       unauthenticated join needs no code
 * join_no_host_fails                    a join with nobody answering ends FAILED, hands out no
 *                                       client and is not authenticated
 * unsupported_without_net               the join without the net module */
#include <stdio.h>
#include <string.h>

#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session_lan.h>
#include <dengine/de_session_net.h>

#include "de_test.h"
#include "fake_mdns.h"

static de_session_lan_advert sample_advert(void) {
    de_session_lan_advert a = {.game_version = 7, .seats_open = 1, .seats_total = 2};
    memcpy(a.game, "count21", 8);
    return a;
}

/* ---- the advert codec ---- */

TEST(session_lan_client, advert_codec) {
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

TEST(session_lan_client, advert_decode_rejects) {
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

TEST(session_lan_client, request_codec) {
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

TEST(session_lan_client, advert_session_id) {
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

TEST(session_lan_client, browser_dedup_session_id) {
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

TEST(session_lan_client, browser_found_after_ms) {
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

TEST(session_lan_client, browser_found_lost_filter) {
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

TEST(session_lan_client, request_codec_auth) {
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
#if DE_HAS_NET

TEST(session_lan_client, join_create_rejects) {
    de_session_lan_join *j = NULL;
    EXPECT_EQ(de_session_lan_join_create(NULL, &j), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(j == NULL);
    const de_session_lan_join_desc ok = {.host_address = "127.0.0.1:7777", .code = "123456"};
    EXPECT_EQ(de_session_lan_join_create(&ok, NULL), DE_ERR_INVALID_ARGUMENT);
    static const char *const bad_address[] = {NULL, "", "127.0.0.1", "127.0.0.1:0",
                                              "127.0.0.1:65536", "host.local:7777", "1.2.3:4",
                                              "::1:7777"};
    for (u32 i = 0; i < sizeof bad_address / sizeof bad_address[0]; ++i) {
        de_session_lan_join_desc d = ok;
        d.host_address = bad_address[i];
        j = NULL;
        EXPECT_EQ(de_session_lan_join_create(&d, &j), DE_ERR_INVALID_ARGUMENT);
        EXPECT_TRUE(j == NULL);
    }
    static const char *const bad_code[] = {NULL, "", "12345", "1234567", "12a456", "12 456"};
    for (u32 i = 0; i < sizeof bad_code / sizeof bad_code[0]; ++i) {
        de_session_lan_join_desc d = ok;
        d.code = bad_code[i];
        j = NULL;
        EXPECT_EQ(de_session_lan_join_create(&d, &j), DE_ERR_INVALID_ARGUMENT);
        EXPECT_TRUE(j == NULL);
    }
    /* The unauthenticated join needs no code; a NULL player name is "". */
    de_session_lan_join_desc open = {.host_address = "127.0.0.1:7777", .skip_host_auth = true};
    ASSERT_EQ(de_session_lan_join_create(&open, &j), DE_OK);
    EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_NONE);
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_session_lan_join_destroy(j);
    de_session_lan_join_destroy(NULL);
    de_error_clear();
}

/* Nobody answers on the ticket port: the join ends FAILED (connect timeout, or the port
 * unreachable reply of the loopback interface) and hands out nothing. Port 9 (discard) on
 * 127.0.0.1: no DEngine host listens there, and nothing there completes a de_net handshake. */
TEST(session_lan_client, join_no_host_fails) {
    for (int auth = 0; auth < 2; ++auth) {
        const de_session_lan_join_desc d = {.host_address = "127.0.0.1:9",
                                            .player_name = "Ana",
                                            .code = auth ? "123456" : NULL,
                                            .skip_host_auth = !auth,
                                            .connect_timeout_ms = 300,
                                            .idle_timeout_ms = 300};
        de_session_lan_join *j = NULL;
        ASSERT_EQ(de_session_lan_join_create(&d, &j), DE_OK);
        de_session_lan_join_state st = DE_SESSION_LAN_JOIN_PENDING;
        const u64 end = de_time_now_ns() + 5000ull * 1000000ull;
        while ((st = de_session_lan_join_poll(j)) == DE_SESSION_LAN_JOIN_PENDING &&
               de_time_now_ns() < end)
            de_sleep_ns(5000000ull);
        EXPECT_EQ(st, DE_SESSION_LAN_JOIN_FAILED);
        EXPECT_EQ(de_session_lan_join_refusal(j), DE_SESSION_LAN_REFUSED_NONE);
        EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
        EXPECT_FALSE(de_session_lan_join_authenticated(j));
        /* Polling again stays FAILED. */
        EXPECT_EQ(de_session_lan_join_poll(j), DE_SESSION_LAN_JOIN_FAILED);
        de_session_lan_join_destroy(j);
    }
    de_error_clear();
}

#else

TEST(session_lan_client, unsupported_without_net) {
    de_session_lan_join *j = NULL;
    EXPECT_EQ(de_session_lan_join_create(NULL, &j), DE_ERR_UNSUPPORTED);
    const de_session_lan_join_desc jd = {.host_address = "127.0.0.1:1", .code = "123456"};
    EXPECT_EQ(de_session_lan_join_create(&jd, &j), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_session_lan_join_poll(j), DE_SESSION_LAN_JOIN_FAILED);
    EXPECT_FALSE(de_session_lan_join_authenticated(j));
    EXPECT_TRUE(de_session_lan_join_take_client(j) == NULL);
    de_error_clear();
}

#endif
