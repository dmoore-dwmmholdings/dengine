/*
 * fuzz_ratelimit_parse: the rate-limit parsers (DENG-940, DBE-R35) on untrusted bytes.
 *
 * The first byte selects the parser; the rest is the input:
 *   0  de__rl_parse_config  (a tenant's JSON rate config)
 *   1  de__rl_client_ip     (an X-Forwarded-For value, from a trusted and an untrusted peer)
 *   2  de__bs_parse_ip      (one numeric address)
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
    u8 peer[16], out[16], trusted[1][16];
    check(de__bs_parse_ip(DE_STR("10.0.0.1"), peer), "parse 10.0.0.1");
    memcpy(trusted[0], peer, 16);
    de__rl_client_ip(peer, in, (const u8(*)[16])trusted, 1, true, out);
    if (!is_v4_mapped(out)) {
        static const u8 zero[8] = {0};
        check(memcmp(out + 8, zero, 8) == 0, "IPv6 client not masked to /64");
    }
    /* An untrusted peer is the client whatever the header says. */
    u8 other[16];
    check(de__bs_parse_ip(DE_STR("198.51.100.7"), other), "parse 198.51.100.7");
    de__rl_client_ip(other, in, (const u8(*)[16])trusted, 1, false, out);
    check(memcmp(out, other, 16) == 0, "untrusted peer replaced by the header");
}

static void fuzz_ip(de_str in) {
    u8 a[16];
    if (!de__bs_parse_ip(in, a))
        return;
    check(memchr(in.ptr, '\0', in.len) == NULL, "accepted an address with a NUL");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    const de_str in = {(const char *)data + 1, size - 1};
    switch (data[0] % 3) {
    case 0: fuzz_config(in); break;
    case 1: fuzz_client_ip(in); break;
    default: fuzz_ip(in); break;
    }
    de_error_clear();
    return 0;
}
