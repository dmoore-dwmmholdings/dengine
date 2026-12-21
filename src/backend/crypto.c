/* crypto.c: the hashes, encodings and signature checks of de_backend auth (DENG-939, DBE-R2).
 *
 * SHA-256 (FIPS 180-4), HMAC-SHA-256 (RFC 2104), base64url without padding (RFC 4648 §5), OS
 * randomness, and RSASSA-PKCS1-v1_5 verification with SHA-256 (RFC 8017 §8.2.2), which is what
 * Apple's RS256 identity tokens need. Monocypher has no SHA-256 or RSA, and the net module (which
 * has a random source) is optional, so the backend carries these small pieces itself.
 *
 * The RSA code only verifies: every input (modulus, exponent, signature) is public, so it does not
 * try to be constant time. The test-only private-key use (de__rsa_modexp with the private
 * exponent, to sign test tokens) is not a production path. */

/* getentropy() is not POSIX: ask for the platform extensions (glibc >= 2.25, macOS 10.12). */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
/* rand_s (the UCRT wrapper around RtlGenRandom, a CSPRNG) is declared only with _CRT_RAND_S. */
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S
#endif

#include "backend_internal.h"

#include <stdlib.h>
#include <string.h>

#if defined(__ARM_FEATURE_SHA2)
#include <arm_neon.h>
#endif

#if defined(_WIN32)
/* rand_s is in <stdlib.h>. */
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/types.h>
#if TARGET_OS_IPHONE
#define DE__BENTROPY_ARC4RANDOM 1
#else
#include <sys/random.h>
#endif
#else
#include <unistd.h>
#endif

/* ---------- SHA-256 ---------- */

static const u32 k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

#if defined(__ARM_FEATURE_SHA2)
/* The ARMv8 SHA-256 instructions (every Apple arm64 target has them): the same compression
 * function as the portable rounds below, several times faster. */
static void sha256_block(u32 h[8], const u8 *p) {
    const uint32x4_t abcd0 = vld1q_u32(h), efgh0 = vld1q_u32(h + 4);
    uint32x4_t abcd = abcd0, efgh = efgh0, w[4];
    for (u32 i = 0; i < 4; ++i)
        w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16u * i)));
    for (u32 i = 0; i < 16; ++i) { /* four rounds each */
        const uint32x4_t wk = vaddq_u32(w[i & 3u], vld1q_u32(k_sha256_k + 4u * i));
        if (i < 12) /* the schedule words of rounds 4i+16 .. 4i+19 */
            w[i & 3u] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3u], w[(i + 1u) & 3u]),
                                        w[(i + 2u) & 3u], w[(i + 3u) & 3u]);
        const uint32x4_t prev = abcd;
        abcd = vsha256hq_u32(abcd, efgh, wk);
        efgh = vsha256h2q_u32(efgh, prev, wk);
    }
    vst1q_u32(h, vaddq_u32(abcd, abcd0));
    vst1q_u32(h + 4, vaddq_u32(efgh, efgh0));
}
#else
static u32 ror32(u32 x, u32 n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_block(u32 h[8], const u8 *p) {
    u32 w[64];
    for (u32 i = 0; i < 16; ++i)
        w[i] = ((u32)p[4 * i] << 24) | ((u32)p[4 * i + 1] << 16) | ((u32)p[4 * i + 2] << 8) |
               (u32)p[4 * i + 3];
    for (u32 i = 16; i < 64; ++i) {
        const u32 s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const u32 s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (u32 i = 0; i < 64; ++i) {
        const u32 s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        const u32 ch = (e & f) ^ (~e & g);
        const u32 t1 = hh + s1 + ch + k_sha256_k[i] + w[i];
        const u32 s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        const u32 mj = (a & b) ^ (a & c) ^ (b & c);
        const u32 t2 = s0 + mj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}
#endif

void de__sha256_init(de__sha256_ctx *s) {
    static const u32 iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(s->h, iv, sizeof iv);
    s->total = 0;
    s->fill = 0;
}

void de__sha256_update(de__sha256_ctx *s, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    s->total += (u64)n;
    if (s->fill) {
        size_t take = 64u - s->fill < n ? 64u - s->fill : n;
        memcpy(s->buf + s->fill, p, take);
        s->fill += (u32)take;
        p += take;
        n -= take;
        if (s->fill < 64u)
            return;
        sha256_block(s->h, s->buf);
        s->fill = 0;
    }
    while (n >= 64u) {
        sha256_block(s->h, p);
        p += 64;
        n -= 64;
    }
    if (n) {
        memcpy(s->buf, p, n);
        s->fill = (u32)n;
    }
}

void de__sha256_final(de__sha256_ctx *s, u8 out[32]) {
    const u64 bits = s->total * 8u;
    u8 pad = 0x80;
    de__sha256_update(s, &pad, 1);
    pad = 0;
    while (s->fill != 56u)
        de__sha256_update(s, &pad, 1);
    u8 len[8];
    for (u32 i = 0; i < 8; ++i)
        len[i] = (u8)(bits >> (56u - 8u * i));
    de__sha256_update(s, len, 8);
    for (u32 i = 0; i < 8; ++i) {
        out[4 * i] = (u8)(s->h[i] >> 24);
        out[4 * i + 1] = (u8)(s->h[i] >> 16);
        out[4 * i + 2] = (u8)(s->h[i] >> 8);
        out[4 * i + 3] = (u8)s->h[i];
    }
    memset(s, 0, sizeof *s);
}

void de__sha256(const void *data, size_t n, u8 out[32]) {
    de__sha256_ctx s;
    de__sha256_init(&s);
    de__sha256_update(&s, data, n);
    de__sha256_final(&s, out);
}

void de__hmac_sha256(const void *key, size_t key_len, const void *msg, size_t msg_len,
                     u8 out[32]) {
    u8 k[64];
    memset(k, 0, sizeof k);
    if (key_len > 64u)
        de__sha256(key, key_len, k);
    else if (key_len)
        memcpy(k, key, key_len);
    u8 pad[64];
    for (u32 i = 0; i < 64; ++i)
        pad[i] = (u8)(k[i] ^ 0x36u);
    de__sha256_ctx s;
    u8 inner[32];
    de__sha256_init(&s);
    de__sha256_update(&s, pad, 64);
    de__sha256_update(&s, msg, msg_len);
    de__sha256_final(&s, inner);
    for (u32 i = 0; i < 64; ++i)
        pad[i] = (u8)(k[i] ^ 0x5cu);
    de__sha256_init(&s);
    de__sha256_update(&s, pad, 64);
    de__sha256_update(&s, inner, 32);
    de__sha256_final(&s, out);
    memset(k, 0, sizeof k);
    memset(pad, 0, sizeof pad);
}

bool de__ct_equal(const void *a, const void *b, size_t n) {
    const volatile u8 *x = (const volatile u8 *)a;
    const volatile u8 *y = (const volatile u8 *)b;
    u8 d = 0;
    for (size_t i = 0; i < n; ++i)
        d |= (u8)(x[i] ^ y[i]);
    return d == 0;
}

/* ---------- base64url ---------- */

static const char k_b64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

size_t de__b64url_encoded_len(size_t n) {
    return (n / 3u) * 4u + (n % 3u ? n % 3u + 1u : 0u);
}

size_t de__b64url_encode(const void *data, size_t n, char *out) {
    const u8 *p = (const u8 *)data;
    size_t o = 0, i = 0;
    for (; i + 3u <= n; i += 3u) {
        const u32 v = ((u32)p[i] << 16) | ((u32)p[i + 1] << 8) | p[i + 2];
        out[o++] = k_b64url[(v >> 18) & 63u];
        out[o++] = k_b64url[(v >> 12) & 63u];
        out[o++] = k_b64url[(v >> 6) & 63u];
        out[o++] = k_b64url[v & 63u];
    }
    if (n - i == 1u) {
        const u32 v = (u32)p[i] << 16;
        out[o++] = k_b64url[(v >> 18) & 63u];
        out[o++] = k_b64url[(v >> 12) & 63u];
    } else if (n - i == 2u) {
        const u32 v = ((u32)p[i] << 16) | ((u32)p[i + 1] << 8);
        out[o++] = k_b64url[(v >> 18) & 63u];
        out[o++] = k_b64url[(v >> 12) & 63u];
        out[o++] = k_b64url[(v >> 6) & 63u];
    }
    out[o] = 0;
    return o;
}

static int b64url_val(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '-')
        return 62;
    if (c == '_')
        return 63;
    return -1;
}

bool de__b64url_decode(de_str in, u8 *out, size_t cap, size_t *out_len) {
    if (in.len % 4u == 1u)
        return false;
    const size_t need = (in.len / 4u) * 3u + (in.len % 4u ? in.len % 4u - 1u : 0u);
    if (need > cap)
        return false;
    size_t o = 0;
    u32 acc = 0, bits = 0;
    for (size_t i = 0; i < in.len; ++i) {
        const int v = b64url_val(in.ptr[i]);
        if (v < 0)
            return false;
        acc = (acc << 6) | (u32)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (u8)(acc >> bits);
            acc &= (1u << bits) - 1u;
        }
    }
    if (acc != 0) /* non-canonical: the unused low bits must be zero */
        return false;
    *out_len = o;
    return true;
}

/* ---------- OS randomness ---------- */

de_result de__backend_random(void *out, size_t bytes) {
    u8 *p = (u8 *)out;
    size_t done = 0;
#if defined(_WIN32)
    while (done < bytes) {
        unsigned int v = 0;
        if (rand_s(&v) != 0)
            break;
        size_t n = bytes - done < sizeof v ? bytes - done : sizeof v;
        memcpy(p + done, &v, n);
        v = 0;
        done += n;
    }
#elif defined(DE__BENTROPY_ARC4RANDOM)
    arc4random_buf(p, bytes);
    done = bytes;
#else
    while (done < bytes) {
        size_t n = bytes - done < 256u ? bytes - done : 256u;
        if (getentropy(p + done, n) != 0)
            break;
        done += n;
    }
#endif
    if (done < bytes) {
        memset(out, 0, bytes);
        return DE_FAIL(DE_ERR_INTERNAL, "backend: the OS random source failed");
    }
    return DE_OK;
}

/* ---------- RSA (big numbers in little-endian u32 limbs) ---------- */

#define BN_LIMBS (DE__RSA_MAX_BYTES / 4u)

static void bn_from_be(u32 *x, u32 len, const u8 *b, size_t blen) {
    memset(x, 0, (size_t)len * 4u);
    for (size_t i = 0; i < blen; ++i) {
        const size_t bit = (blen - 1u - i) * 8u;
        x[bit / 32u] |= (u32)b[i] << (bit % 32u);
    }
}

static void bn_to_be(const u32 *x, u8 *b, size_t blen) {
    for (size_t i = 0; i < blen; ++i) {
        const size_t bit = (blen - 1u - i) * 8u;
        b[i] = (u8)(x[bit / 32u] >> (bit % 32u));
    }
}

static int bn_cmp(const u32 *a, const u32 *b, u32 len) {
    for (u32 i = len; i-- > 0;) {
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

static void bn_sub(u32 *a, const u32 *b, u32 len) {
    u64 borrow = 0;
    for (u32 i = 0; i < len; ++i) {
        const u64 d = (u64)a[i] - b[i] - borrow;
        a[i] = (u32)d;
        borrow = (d >> 63) & 1u;
    }
}

/* r = a * b * 2^(-32 len) mod n (CIOS). a, b < n. r may alias a or b. */
static void mont_mul(u32 *r, const u32 *a, const u32 *b, const u32 *n, u32 len, u32 n0inv) {
    u32 t[BN_LIMBS + 2];
    memset(t, 0, sizeof(u32) * (len + 2u));
    for (u32 i = 0; i < len; ++i) {
        u64 c = 0;
        for (u32 j = 0; j < len; ++j) {
            c = (u64)t[j] + (u64)a[j] * b[i] + c;
            t[j] = (u32)c;
            c >>= 32;
        }
        c = (u64)t[len] + c;
        t[len] = (u32)c;
        t[len + 1] = (u32)(c >> 32);
        const u32 m = t[0] * n0inv;
        c = ((u64)t[0] + (u64)m * n[0]) >> 32;
        for (u32 j = 1; j < len; ++j) {
            c = (u64)t[j] + (u64)m * n[j] + c;
            t[j - 1] = (u32)c;
            c >>= 32;
        }
        c = (u64)t[len] + c;
        t[len - 1] = (u32)c;
        t[len] = t[len + 1] + (u32)(c >> 32);
        t[len + 1] = 0;
    }
    if (t[len] != 0 || bn_cmp(t, n, len) >= 0)
        bn_sub(t, n, len);
    memcpy(r, t, sizeof(u32) * len);
}

bool de__rsa_modexp(const u8 *mod, size_t mod_len, const u8 *exp, size_t exp_len, const u8 *base,
                    u8 *out) {
    if (mod_len == 0 || mod_len > DE__RSA_MAX_BYTES || exp_len == 0 ||
        exp_len > DE__RSA_MAX_BYTES || (mod[mod_len - 1] & 1u) == 0 || mod[0] == 0)
        return false;
    const u32 len = (u32)((mod_len + 3u) / 4u);
    u32 n[BN_LIMBS], x[BN_LIMBS], acc[BN_LIMBS], one[BN_LIMBS], r2[BN_LIMBS];
    bn_from_be(n, len, mod, mod_len);
    bn_from_be(x, len, base, mod_len);
    if (bn_cmp(x, n, len) >= 0)
        return false;
    /* -n^-1 mod 2^32 by Newton iteration (n is odd). */
    u32 inv = 1;
    for (u32 i = 0; i < 5; ++i)
        inv *= 2u - n[0] * inv;
    const u32 n0inv = (u32)(0u - inv);
    /* r2 = 2^(64 len) mod n, by doubling 1. */
    memset(r2, 0, sizeof(u32) * len);
    r2[0] = 1;
    for (u32 i = 0; i < 64u * len; ++i) {
        u32 carry = 0;
        for (u32 j = 0; j < len; ++j) {
            const u32 v = r2[j];
            r2[j] = (v << 1) | carry;
            carry = v >> 31;
        }
        if (carry || bn_cmp(r2, n, len) >= 0)
            bn_sub(r2, n, len);
    }
    memset(one, 0, sizeof(u32) * len);
    one[0] = 1;
    mont_mul(x, x, r2, n, len, n0inv);     /* x * R */
    mont_mul(acc, one, r2, n, len, n0inv); /* R mod n */
    bool started = false;
    for (size_t i = 0; i < exp_len; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            if (started)
                mont_mul(acc, acc, acc, n, len, n0inv);
            if ((exp[i] >> bit) & 1u) {
                mont_mul(acc, acc, x, n, len, n0inv);
                started = true;
            }
        }
    }
    mont_mul(acc, acc, one, n, len, n0inv); /* out of the Montgomery domain */
    bn_to_be(acc, out, mod_len);
    return true;
}

/* DER DigestInfo prefix for SHA-256 (RFC 8017 §9.2, note 1). */
static const u8 k_sha256_digest_info[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60,
                                            0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02,
                                            0x01, 0x05, 0x00, 0x04, 0x20};

bool de__rsa_pkcs1_sha256_verify(const u8 *mod, size_t mod_len, const u8 *exp, size_t exp_len,
                                 const u8 *sig, size_t sig_len, const u8 hash[32]) {
    /* Strip leading zero bytes of the modulus as JWKS encoders differ. */
    while (mod_len > 0 && mod[0] == 0) {
        mod++;
        mod_len--;
    }
    if (mod_len < DE__RSA_MIN_BYTES || mod_len > DE__RSA_MAX_BYTES || sig_len != mod_len)
        return false;
    u8 em[DE__RSA_MAX_BYTES];
    if (!de__rsa_modexp(mod, mod_len, exp, exp_len, sig, em))
        return false;
    /* EM = 0x00 0x01 PS(0xFF, >= 8) 0x00 DigestInfo H */
    const size_t tlen = sizeof k_sha256_digest_info + 32u;
    const size_t ps = mod_len - tlen - 3u;
    if (ps < 8u || em[0] != 0x00 || em[1] != 0x01)
        return false;
    for (size_t i = 0; i < ps; ++i) {
        if (em[2 + i] != 0xFF)
            return false;
    }
    if (em[2 + ps] != 0x00)
        return false;
    if (memcmp(em + 3 + ps, k_sha256_digest_info, sizeof k_sha256_digest_info) != 0)
        return false;
    return memcmp(em + 3 + ps + sizeof k_sha256_digest_info, hash, 32) == 0;
}
