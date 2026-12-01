/*
 * fuzz_ratelimit_parse: the rate-limit parsers (DENG-940, DBE-R35) on untrusted bytes.
 *
 * The first byte selects the parser; the rest is the input:
 *   0  de__rl_parse_config  (a tenant's JSON rate config)
 *   1  de__rl_client_ip     (an X-Forwarded-For value, from a trusted and an untrusted peer)
 *   2  de__bs_parse_ip      (one numeric address)
 *   3  de__bs_parse_net     (a trusted-proxy address or CIDR range; DENG-1021)
 * Besides "no crash, no sanitizer report", each result is checked; a broken check aborts.
 */
#include "de_fuzz.h"

#include "backend/backend_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_ratelimit_parse: %s\n", what);
    abort();
}

static void fuzz_config(de_str in) {
    de_backend_rate_config c;
    const char *reason = NULL;
    const de_result r = de__rl_parse_config(de_heap_allocator(), in, &c, &reason);
    check(reason != NULL, "no reason");
    if (r != DE_OK) {
        check(r == DE_ERR_PARSE || r == DE_ERR_INVALID_ARGUMENT, "unexpected parse result");
        check(reason[0] != '\0', "a failure without a reason");
        return;
    }
    for (u32 k = 0; k < DE_BACKEND_CLASS_COUNT_; ++k) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            check(c.rules[k][s].per_minute <= DE_BACKEND_RATE_MAX, "per_minute over the cap");
            check(c.rules[k][s].burst <= DE_BACKEND_RATE_MAX, "burst over the cap");
        }
    }
    de_backend_rate_config ceiling;
    de_backend_ratelimit_builtin_defaults(&ceiling);
    (void)de__rl_check_config(&c, &ceiling, &reason);
}

static bool is_v4_mapped(const u8 ip[16]) {
    static const u8 prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(ip, prefix, 12) == 0;
}

static void fuzz_client_ip(de_str in) {
    u8 peer[16], out[16];
    de__bs_net trusted[2];
    check(de__bs_parse_ip(DE_STR("10.0.0.1"), peer), "parse 10.0.0.1");
    check(de__bs_parse_net(DE_STR("10.0.0.0/8"), true, &trusted[0]), "parse 10.0.0.0/8");
    check(de__bs_parse_net(DE_STR("fd00::/8"), true, &trusted[1]), "parse fd00::/8");
    de__rl_client_ip(peer, in, trusted, 2, true, out);
    if (!is_v4_mapped(out)) {
        static const u8 zero[8] = {0};
        check(memcmp(out + 8, zero, 8) == 0, "IPv6 client not masked to /64");
    }
    /* An untrusted peer is the client whatever the header says. */
    u8 other[16];
    check(de__bs_parse_ip(DE_STR("198.51.100.7"), other), "parse 198.51.100.7");
    de__rl_client_ip(other, in, trusted, 2, false, out);
    check(memcmp(out, other, 16) == 0, "untrusted peer replaced by the header");
}

static void fuzz_ip(de_str in) {
    u8 a[16];
    if (!de__bs_parse_ip(in, a))
        return;
    check(memchr(in.ptr, '\0', in.len) == NULL, "accepted an address with a NUL");
}

static void fuzz_net(de_str in) {
    de__bs_net strict, lenient;
    const bool s = de__bs_parse_net(in, true, &strict);
    const bool l = de__bs_parse_net(in, false, &lenient);
    check(!s || l, "accepted strict but not lenient");
    if (!l)
        return;
    check(memchr(in.ptr, '\0', in.len) == NULL, "accepted a range with a NUL");
    check(lenient.bits <= 128u, "prefix over 128 bits");
    if (is_v4_mapped(lenient.addr) && memchr(in.ptr, ':', in.len) == NULL)
        check(lenient.bits >= 96u, "IPv4 prefix below the mapped /96");
    if (s)
        check(memcmp(&strict, &lenient, sizeof strict) == 0, "strict and lenient disagree");
    /* The network address is inside its own range, and every host bit is 0. */
    check(de__bs_net_contains(&lenient, lenient.addr), "range does not hold its own address");
    for (u32 b = lenient.bits; b < 128u; ++b)
        check((lenient.addr[b / 8u] & (0x80u >> (b % 8u))) == 0, "host bit left set");
    /* Flipping the last prefix bit leaves the range. */
    if (lenient.bits > 0) {
        u8 flip[16];
        memcpy(flip, lenient.addr, 16);
        const u32 b = lenient.bits - 1u;
        flip[b / 8u] ^= (u8)(0x80u >> (b % 8u));
        check(!de__bs_net_contains(&lenient, flip), "range holds an address past its prefix");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    const de_str in = {(const char *)data + 1, size - 1};
    switch (data[0] % 4) {
    case 0: fuzz_config(in); break;
    case 1: fuzz_client_ip(in); break;
    case 2: fuzz_ip(in); break;
    default: fuzz_net(in); break;
    }
    de_error_clear();
    return 0;
}
