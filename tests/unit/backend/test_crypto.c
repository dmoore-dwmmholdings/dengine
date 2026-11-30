/* The backend's crypto helpers (src/backend/crypto.c, DENG-939, DBE-R2): SHA-256 (FIPS 180-4
 * vectors), HMAC-SHA-256 (RFC 4231), base64url and RSASSA-PKCS1-v1_5 / SHA-256 verification
 * against a signature made by the openssl CLI. */
#include <stdlib.h>
#include <string.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

static void hex_of(const u8 *p, size_t n, char *out) {
    static const char h[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = h[p[i] >> 4];
        out[2 * i + 1] = h[p[i] & 15];
    }
    out[2 * n] = 0;
}

static void sha_hex(const void *p, size_t n, char out[65]) {
    u8 d[32];
    de__sha256(p, n, d);
    hex_of(d, 32, out);
}

TEST(backend_crypto, sha256_vectors) {
    char h[65];
    sha_hex("", 0, h);
    EXPECT_STREQ(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha_hex("abc", 3, h);
    EXPECT_STREQ(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha_hex(two, strlen(two), h);
    EXPECT_STREQ(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* One million 'a', fed in uneven pieces to exercise the block buffer. */
    char *a = malloc(1000000);
    ASSERT_TRUE(a != NULL);
    memset(a, 'a', 1000000);
    de__sha256_ctx s;
    de__sha256_init(&s);
    size_t off = 0, step = 1;
    while (off < 1000000) {
        const size_t n = off + step > 1000000 ? 1000000 - off : step;
        de__sha256_update(&s, a + off, n);
        off += n;
        step = step * 7 % 131 + 1;
    }
    u8 d[32];
    de__sha256_final(&s, d);
    hex_of(d, 32, h);
    free(a);
    EXPECT_STREQ(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(backend_crypto, hmac_rfc4231) {
    u8 key[131], mac[32];
    char h[65];
    memset(key, 0x0b, 20);
    de__hmac_sha256(key, 20, "Hi There", 8, mac);
    hex_of(mac, 32, h);
    EXPECT_STREQ(h, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    const char *m2 = "what do ya want for nothing?";
    de__hmac_sha256("Jefe", 4, m2, strlen(m2), mac);
    hex_of(mac, 32, h);
    EXPECT_STREQ(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    memset(key, 0xaa, sizeof key);
    const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    de__hmac_sha256(key, sizeof key, m6, strlen(m6), mac);
    hex_of(mac, 32, h);
    EXPECT_STREQ(h, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    EXPECT_TRUE(de__ct_equal("abcd", "abcd", 4));
    EXPECT_FALSE(de__ct_equal("abcd", "abce", 4));
}

TEST(backend_crypto, base64url) {
    u8 buf[64];
    char text[96];
    for (size_t n = 0; n <= 40; ++n) {
        for (size_t i = 0; i < n; ++i)
            buf[i] = (u8)(i * 37 + 250);
        const size_t len = de__b64url_encode(buf, n, text);
        EXPECT_EQ(len, de__b64url_encoded_len(n));
        EXPECT_EQ(strlen(text), len);
        u8 back[64];
        size_t back_len = 0;
        ASSERT_TRUE(de__b64url_decode((de_str){text, len}, back, sizeof back, &back_len));
        ASSERT_EQ(back_len, n);
        EXPECT_MEMEQ(back, buf, n);
    }
    de__b64url_encode("\xfb\xff", 2, text);
    EXPECT_STREQ(text, "-_8");
    size_t n = 0;
    EXPECT_FALSE(de__b64url_decode(DE_STR("-_8="), buf, sizeof buf, &n)); /* padding */
    EXPECT_FALSE(de__b64url_decode(DE_STR("+/8"), buf, sizeof buf, &n));  /* std alphabet */
    EXPECT_FALSE(de__b64url_decode(DE_STR("-_9"), buf, sizeof buf, &n));  /* trailing bits */
    EXPECT_FALSE(de__b64url_decode(DE_STR("A"), buf, sizeof buf, &n));    /* impossible length */
    EXPECT_FALSE(de__b64url_decode(DE_STR("AAAAAA"), buf, 2, &n));        /* over the cap */
}

TEST(backend_crypto, rsa_verifies_openssl_signature) {
    const at_rsa *k = at_rsa_key();
    const char *jwt = BT_OPENSSL_JWT;
    const char *last = strrchr(jwt, '.');
    ASSERT_TRUE(last != NULL);
    u8 hash[32], sig[512];
    size_t sig_len = 0;
    de__sha256(jwt, (size_t)(last - jwt), hash);
    ASSERT_TRUE(de__b64url_decode(de_str_from_cstr(last + 1), sig, sizeof sig, &sig_len));
    ASSERT_EQ(sig_len, (size_t)256);
    const u8 e[3] = {1, 0, 1};
    EXPECT_TRUE(de__rsa_pkcs1_sha256_verify(k->n, 256, e, 3, sig, sig_len, hash));

    /* A flipped bit in the signature, the hash or the exponent fails. */
    sig[100] ^= 1;
    EXPECT_FALSE(de__rsa_pkcs1_sha256_verify(k->n, 256, e, 3, sig, sig_len, hash));
    sig[100] ^= 1;
    hash[0] ^= 0x80;
    EXPECT_FALSE(de__rsa_pkcs1_sha256_verify(k->n, 256, e, 3, sig, sig_len, hash));
    hash[0] ^= 0x80;
    const u8 e3[1] = {3};
    EXPECT_FALSE(de__rsa_pkcs1_sha256_verify(k->n, 256, e3, 1, sig, sig_len, hash));
    /* Wrong lengths. */
    EXPECT_FALSE(de__rsa_pkcs1_sha256_verify(k->n, 256, e, 3, sig, 255, hash));
    EXPECT_FALSE(de__rsa_pkcs1_sha256_verify(k->n + 128, 128, e, 3, sig, 128, hash));
}

TEST(backend_crypto, rsa_sign_round_trip) {
    /* at_rs256_sign uses de__rsa_modexp with the private exponent; verify must accept it, and
     * it must match the openssl signature byte for byte (PKCS#1 v1.5 is deterministic). */
    const char *jwt = BT_OPENSSL_JWT;
    const char *last = strrchr(jwt, '.');
    char sig_b64[400];
    ASSERT_TRUE(at_rs256_sign((de_str){jwt, (size_t)(last - jwt)}, sig_b64));
    EXPECT_STREQ(sig_b64, last + 1);

    const at_rsa *k = at_rsa_key();
    u8 out[256], base[256];
    memset(base, 0, sizeof base);
    base[255] = 2;
    const u8 e[3] = {1, 0, 1};
    EXPECT_TRUE(de__rsa_modexp(k->n, 256, e, 3, base, out));
    /* base >= modulus and an even modulus are refused. */
    EXPECT_FALSE(de__rsa_modexp(k->n, 256, e, 3, k->n, out));
    u8 even[256];
    memcpy(even, k->n, 256);
    even[255] &= 0xfe;
    EXPECT_FALSE(de__rsa_modexp(even, 256, e, 3, base, out));
}

TEST(backend_crypto, random_fills) {
    u8 a[32] = {0}, b[32] = {0};
    ASSERT_EQ(de__backend_random(a, sizeof a), DE_OK);
    ASSERT_EQ(de__backend_random(b, sizeof b), DE_OK);
    EXPECT_FALSE(memcmp(a, b, sizeof a) == 0);
}
