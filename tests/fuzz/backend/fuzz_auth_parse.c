/*
 * fuzz_auth_parse: the backend's authentication parsers (DENG-939, DBE-R2) on untrusted bytes.
 *
 * The first byte selects the parser; the rest is the input:
 *   0  de__auth_parse_jwks         (an Apple JWKS document)
 *   1  de__auth_verify_apple       (an Apple identity token, against one fixed 2048-bit key)
 *   2  de__auth_parse_steam_reply  (a Steam Web API AuthenticateUserTicket reply)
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
    fprintf(stderr, "fuzz_auth_parse: %s\n", what);
    abort();
}

static de__apple_key g_keys[DE__APPLE_KEYS_MAX];

static void fuzz_jwks(de__barena *ar, de_str in) {
    u32 count = 0xffffffffu;
    const de_result r = de__auth_parse_jwks(ar, in, g_keys, DE__APPLE_KEYS_MAX, &count);
    if (r != DE_OK) {
        check(r == DE_ERR_PARSE, "jwks failure is not DE_ERR_PARSE");
        de_error_clear();
        return;
    }
    check(count <= DE__APPLE_KEYS_MAX, "jwks count over the cap");
    for (u32 i = 0; i < count; ++i) {
        check(g_keys[i].n_len >= DE__RSA_MIN_BYTES && g_keys[i].n_len <= DE__RSA_MAX_BYTES,
              "jwks kept a modulus of a bad size");
        check(g_keys[i].e_len >= 1 && g_keys[i].e_len <= sizeof g_keys[i].e,
              "jwks kept a bad exponent");
        check(memchr(g_keys[i].kid, 0, sizeof g_keys[i].kid) != NULL, "jwks kid not terminated");
    }
}

static void fuzz_apple(de__barena *ar, de_str in) {
    static de__apple_key key;
    if (key.n_len == 0) {
        snprintf(key.kid, sizeof key.kid, "TESTKID1");
        for (u32 i = 0; i < 256; ++i)
            key.n[i] = (u8)(0xc5 ^ (i * 29));
        key.n[0] |= 0x80;
        key.n[255] |= 1;
        key.n_len = 256;
        key.e[0] = 1;
        key.e[1] = 0;
        key.e[2] = 1;
        key.e_len = 3;
    }
    static const char *const aud[] = {"com.example.game"};
    de__apple_check chk = {&key, 1, aud, 1, 1700000000, {NULL, 0}};
    de__apple_claims claims;
    memset(&claims, 0, sizeof claims);
    const char *reason = de__auth_verify_apple(ar, in, &chk, &claims);
    /* No signature can verify against this key without its private half. */
    check(reason != NULL, "a fuzzed token verified");
    check(strlen(reason) > 0, "empty reason");
}

static void fuzz_steam(de__barena *ar, de_str in) {
    char id[24];
    memset(id, 'x', sizeof id);
    bool banned = false;
    const char *reason = de__auth_parse_steam_reply(ar, in, id, &banned);
    if (reason != NULL)
        return;
    const char *end = memchr(id, 0, sizeof id);
    check(end != NULL, "steamid not terminated");
    const size_t n = (size_t)(end - id);
    check(n > 0 && n <= 20, "steamid length");
    u64 v = 0; /* fits a u64 (a SteamID64) */
    for (size_t i = 0; i < n; ++i) {
        check(id[i] >= '0' && id[i] <= '9', "steamid not digits");
        const u64 d = (u64)(id[i] - '0');
        check(v <= (UINT64_MAX - d) / 10u, "steamid over UINT64_MAX");
        v = v * 10u + d;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    de__barena ar;
    de__barena_init(&ar, de_heap_allocator(), 1u << 22, de__backend_tag());
    const de_str in = {(const char *)data + 1, size - 1};
    switch (data[0] % 3) {
    case 0: fuzz_jwks(&ar, in); break;
    case 1: fuzz_apple(&ar, in); break;
    default: fuzz_steam(&ar, in); break;
    }
    de__barena_reset(&ar);
    de_error_clear();
    return 0;
}
