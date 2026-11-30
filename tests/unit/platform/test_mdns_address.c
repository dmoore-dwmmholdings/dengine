/* Tests for the address choice and format shared by the DNS-SD backends (DENG-1111). They use no
 * system API and send nothing. */
#include "de_test.h"

#include <dengine/de_net.h>

#include "platform/mdns_internal.h"

#include <string.h>

static de__mdns_ip v4(u8 a, u8 b, u8 c, u8 d) {
    de__mdns_ip ip = {.family = 4};
    ip.addr[0] = a, ip.addr[1] = b, ip.addr[2] = c, ip.addr[3] = d;
    return ip;
}

static de__mdns_ip v6(const u8 head[], u32 head_n, u8 last, u32 scope) {
    de__mdns_ip ip = {.family = 6, .scope = scope};
    for (u32 i = 0; i < head_n; i++)
        ip.addr[i] = head[i];
    ip.addr[15] = last;
    return ip;
}

static const u8 k_ll[] = {0xfe, 0x80};
static const u8 k_glob[] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1};
static const u8 k_ula[] = {0xfd, 0x12, 0x34, 0x56};

TEST(mdns_address, ipv4_is_preferred) {
    de__mdns_ip c[3] = {v6(k_glob, sizeof k_glob, 5, 0), v4(192, 168, 1, 20),
                        v6(k_ll, sizeof k_ll, 1, 4)};
    de__mdns_ip best;
    ASSERT_TRUE(de__mdns_pick_address(c, 3, &best));
    EXPECT_EQ(best.family, 4);
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_format_address(&best, 7777, s, sizeof s));
    EXPECT_STREQ(s, "192.168.1.20:7777");
    /* A routable IPv4 beats an IPv4 link-local one. */
    de__mdns_ip d[2] = {v4(169, 254, 3, 4), v4(10, 0, 0, 2)};
    ASSERT_TRUE(de__mdns_pick_address(d, 2, &best));
    EXPECT_EQ(best.addr[0], 10);
}

TEST(mdns_address, global_and_ula_beat_link_local) {
    de__mdns_ip c[3] = {v6(k_ll, sizeof k_ll, 1, 4), v6(k_glob, sizeof k_glob, 5, 0),
                        v6(k_ula, sizeof k_ula, 9, 0)};
    de__mdns_ip best;
    ASSERT_TRUE(de__mdns_pick_address(c, 3, &best));
    EXPECT_EQ(best.addr[0], 0x20); /* the first of the best rank */
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_format_address(&best, 9, s, sizeof s));
    EXPECT_STREQ(s, "[2001:db8:0:1::5]:9");
    ASSERT_TRUE(de__mdns_pick_address(c + 2, 1, &best));
    ASSERT_TRUE(de__mdns_format_address(&best, 9, s, sizeof s));
    EXPECT_STREQ(s, "[fd12:3456::9]:9");
}

TEST(mdns_address, link_local_carries_its_scope) {
    de__mdns_ip c[1] = {v6(k_ll, sizeof k_ll, 1, 12)};
    de__mdns_ip best;
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_pick_address(c, 1, &best));
    ASSERT_TRUE(de__mdns_format_address(&best, 7777, s, sizeof s));
    EXPECT_STREQ(s, "[fe80::1%12]:7777");
    /* Without a scope a link-local address cannot be reached: it is not used. */
    c[0].scope = 0;
    EXPECT_FALSE(de__mdns_pick_address(c, 1, &best));
}

TEST(mdns_address, unusable_addresses_are_skipped) {
    de__mdns_ip c[6] = {v4(127, 0, 0, 1),
                        v4(0, 0, 0, 0),
                        v4(224, 0, 0, 251),
                        v6(NULL, 0, 1, 0),
                        v6(NULL, 0, 0, 0),
                        v6((const u8[]){0xff, 0x02}, 2, 0xfb, 0)};
    de__mdns_ip best;
    EXPECT_FALSE(de__mdns_pick_address(c, 6, &best));
    de__mdns_ip mapped = v6((const u8[]){0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 1, 2, 3}, 15, 4, 0);
    EXPECT_FALSE(de__mdns_pick_address(&mapped, 1, &best));
    EXPECT_FALSE(de__mdns_pick_address(NULL, 0, &best));
    char tiny[8];
    de__mdns_ip ok = v4(10, 0, 0, 1);
    EXPECT_FALSE(de__mdns_format_address(&ok, 1, tiny, sizeof tiny));
}

/* The text must parse as a de_net_address with the same address, port and scope. */
TEST(mdns_address, format_round_trips_through_the_parser) {
    const de__mdns_ip cases[] = {
        v4(192, 168, 1, 20),           v6(k_ll, sizeof k_ll, 1, 4),
        v6(k_ll, sizeof k_ll, 0xff, 1), v6(k_glob, sizeof k_glob, 5, 0),
        v6(k_ula, sizeof k_ula, 9, 0),
    };
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char s[DE_MDNS_ADDRESS_MAX];
        ASSERT_TRUE(de__mdns_format_address(&cases[i], 40001, s, sizeof s));
        de_net_address a;
        ASSERT_EQ(de_net_address_parse(s, &a), DE_OK);
        EXPECT_EQ(a.port, 40001);
        if (cases[i].family == 4) {
            EXPECT_EQ(a.family, DE_NET_FAMILY_IPV4);
            EXPECT_EQ(memcmp(a.addr, cases[i].addr, 4), 0);
        } else {
            EXPECT_EQ(a.family, DE_NET_FAMILY_IPV6);
            EXPECT_EQ(memcmp(a.addr, cases[i].addr, 16), 0);
            EXPECT_EQ(a.scope_id, cases[i].scope);
        }
    }
}
