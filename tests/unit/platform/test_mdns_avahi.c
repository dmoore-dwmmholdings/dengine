/* Tests for the Linux Avahi DNS-SD backend (DENG-1110) that need no avahi-daemon: missing
 * libraries and symbols give DE_ERR_UNSUPPORTED, and the address, TXT and error translations.
 * They never connect to a daemon and send nothing. */
#include "de_test.h"

#include "platform/mdns_avahi.h"

#include <string.h>

/* A library that loads everywhere but has no Avahi symbol. */
#if defined(__APPLE__)
#define DE_TEST_PLAIN_LIB "/usr/lib/libSystem.B.dylib"
#else
#define DE_TEST_PLAIN_LIB "libc.so.6"
#endif

static void expect_unsupported(const de__mdns_avahi_libs *libs, const char *in_message) {
    de_mdns_backend b;
    memset(&b, 0, sizeof b);
    de_error_clear();
    EXPECT_EQ(de__mdns_avahi_create(de_heap_allocator(), libs, &b), DE_ERR_UNSUPPORTED);
    EXPECT_TRUE(b.user == NULL && b.poll == NULL && b.destroy == NULL);
    const de_error *e = de_error_last();
    ASSERT_TRUE(e != NULL);
    EXPECT_EQ(e->result, DE_ERR_UNSUPPORTED);
    EXPECT_TRUE(strstr(e->message, in_message) != NULL);
}

TEST(mdns_avahi, missing_common_library_is_unsupported) {
    de__mdns_avahi_libs libs = {"libde-test-no-avahi-client.so.3", "libde-test-no-avahi-common.so.3"};
    expect_unsupported(&libs, "libde-test-no-avahi-common.so.3");
}

TEST(mdns_avahi, missing_client_library_is_unsupported) {
    de__mdns_avahi_libs libs = {"libde-test-no-avahi-client.so.3", DE_TEST_PLAIN_LIB};
    expect_unsupported(&libs, "libde-test-no-avahi-client.so.3");
}

TEST(mdns_avahi, missing_symbol_is_unsupported) {
    de__mdns_avahi_libs libs = {DE_TEST_PLAIN_LIB, DE_TEST_PLAIN_LIB};
    expect_unsupported(&libs, "avahi_simple_poll_new");
}

#if !defined(__linux__)
/* Off Linux the default names never resolve, so this is the real path de_mdns_system_create would
 * take on a Linux machine without Avahi. */
TEST(mdns_avahi, default_libraries_absent_off_linux) {
    expect_unsupported(NULL, DE__AVAHI_COMMON_LIB);
}
#endif

TEST(mdns_avahi, ipv4_address) {
    de__avahi_address a;
    memset(&a, 0, sizeof a);
    a.proto = DE__AVAHI_PROTO_INET;
    const u8 bytes[4] = {192, 168, 1, 20};
    memcpy(&a.data.ipv4, bytes, 4); /* network byte order, as Avahi stores it */
    de__mdns_ip ip;
    ASSERT_TRUE(de__mdns_avahi_ip(&a, 3, &ip));
    EXPECT_EQ(ip.family, 4);
    EXPECT_EQ(ip.scope, 0u); /* an IPv4 address has no scope */
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_format_address(&ip, 7777, s, sizeof s));
    EXPECT_STREQ(s, "192.168.1.20:7777");
}

TEST(mdns_avahi, ipv6_link_local_takes_the_interface_scope) {
    de__avahi_address a;
    memset(&a, 0, sizeof a);
    a.proto = DE__AVAHI_PROTO_INET6;
    a.data.ipv6[0] = 0xfe, a.data.ipv6[1] = 0x80, a.data.ipv6[15] = 1;
    de__mdns_ip ip;
    ASSERT_TRUE(de__mdns_avahi_ip(&a, 4, &ip));
    EXPECT_EQ(ip.family, 6);
    EXPECT_EQ(ip.scope, 4u);
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_format_address(&ip, 7777, s, sizeof s));
    EXPECT_STREQ(s, "[fe80::1%4]:7777");
    /* AVAHI_IF_UNSPEC (-1) gives no scope, so the address is not usable. */
    ASSERT_TRUE(de__mdns_avahi_ip(&a, DE__AVAHI_IF_UNSPEC, &ip));
    EXPECT_EQ(ip.scope, 0u);
    EXPECT_EQ(de__mdns_ip_rank(&ip), 0u);
}

TEST(mdns_avahi, ipv6_global_has_no_scope) {
    de__avahi_address a;
    memset(&a, 0, sizeof a);
    a.proto = DE__AVAHI_PROTO_INET6;
    a.data.ipv6[0] = 0x20, a.data.ipv6[1] = 0x01, a.data.ipv6[2] = 0x0d, a.data.ipv6[3] = 0xb8;
    a.data.ipv6[15] = 5;
    de__mdns_ip ip;
    ASSERT_TRUE(de__mdns_avahi_ip(&a, 4, &ip));
    EXPECT_EQ(ip.scope, 0u);
    char s[DE_MDNS_ADDRESS_MAX];
    ASSERT_TRUE(de__mdns_format_address(&ip, 9, s, sizeof s));
    EXPECT_STREQ(s, "[2001:db8::5]:9");
}

TEST(mdns_avahi, unknown_protocol_is_rejected) {
    de__avahi_address a;
    memset(&a, 0, sizeof a);
    a.proto = DE__AVAHI_PROTO_UNSPEC;
    de__mdns_ip ip;
    EXPECT_FALSE(de__mdns_avahi_ip(&a, 1, &ip));
    EXPECT_FALSE(de__mdns_avahi_ip(NULL, 1, &ip));
}

TEST(mdns_avahi, address_layout_matches_avahi) {
    /* AvahiAddress: an int protocol, then the address union at offset 4. */
    EXPECT_EQ(offsetof(de__avahi_address, data), (size_t)4);
    EXPECT_EQ(sizeof(de__avahi_address), (size_t)20);
}

TEST(mdns_avahi, txt_size) {
    EXPECT_EQ(de__mdns_avahi_txt_size(NULL), (size_t)0);
    /* Nodes as Avahi allocates them: the text follows the header. */
    union {
        de__avahi_strlst node;
        u8 raw[sizeof(de__avahi_strlst) + 16];
    } a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.node.size = 5; /* "v=1.2" */
    b.node.size = 0; /* an empty string still takes its length byte */
    a.node.next = &b.node;
    EXPECT_EQ(de__mdns_avahi_txt_size(&a.node), (size_t)7);
    b.node.size = 300; /* longer than a TXT string can be: counted as 255 */
    EXPECT_EQ(de__mdns_avahi_txt_size(&a.node), (size_t)(6 + 256));
}

TEST(mdns_avahi, error_kinds) {
    EXPECT_EQ(de__mdns_avahi_error_kind(DE__AVAHI_ERR_NO_MEMORY), DE_ERR_OUT_OF_MEMORY);
    EXPECT_EQ(de__mdns_avahi_error_kind(DE__AVAHI_ERR_INVALID_SERVICE_TYPE),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de__mdns_avahi_error_kind(DE__AVAHI_ERR_COLLISION), DE_ERR_ALREADY_EXISTS);
    EXPECT_EQ(de__mdns_avahi_error_kind(DE__AVAHI_ERR_TOO_MANY_ENTRIES), DE_ERR_BUSY);
    EXPECT_EQ(de__mdns_avahi_error_kind(-1), DE_ERR_NETWORK); /* AVAHI_ERR_FAILURE */
}
