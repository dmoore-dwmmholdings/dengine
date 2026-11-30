/* Helpers for the backend auth tests (DENG-939). */
#include "auth_test_support.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static at_rsa g_key;
static bool g_key_ready;

static void unhex(const char *h, u8 *out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned v = 0;
        for (int j = 0; j < 2; ++j) {
            const char c = h[2 * i + (size_t)j];
            v = v * 16u + (unsigned)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
        }
        out[i] = (u8)v;
    }
}

const at_rsa *at_rsa_key(void) {
    if (!g_key_ready) {
        unhex(BT_RSA_N_HEX, g_key.n, 256);
        unhex(BT_RSA_D_HEX, g_key.d, 256);
        g_key_ready = true;
    }
    return &g_key;
}

bool at_rs256_sign(de_str signing_input, char *out) {
    static const u8 digest_info[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                       0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
    const at_rsa *k = at_rsa_key();
    u8 em[256], sig[256];
    em[0] = 0;
    em[1] = 1;
    const size_t ps = 256 - 3 - 19 - 32;
    memset(em + 2, 0xff, ps);
    em[2 + ps] = 0;
    memcpy(em + 3 + ps, digest_info, 19);
    de__sha256(signing_input.ptr, signing_input.len, em + 3 + ps + 19);
    if (!de__rsa_modexp(k->n, 256, k->d, 256, em, sig))
        return false;
    de__b64url_encode(sig, 256, out);
    return true;
}

bool at_make_jwt(const char *header_json, const char *payload_json, char *out, size_t cap) {
    const size_t hl = strlen(header_json), pl = strlen(payload_json);
    if (de__b64url_encoded_len(hl) + de__b64url_encoded_len(pl) + 2 + 345 > cap)
        return false;
    size_t o = de__b64url_encode(header_json, hl, out);
    out[o++] = '.';
    o += de__b64url_encode(payload_json, pl, out + o);
    char sig[400];
    if (!at_rs256_sign((de_str){out, o}, sig))
        return false;
    out[o++] = '.';
    memcpy(out + o, sig, strlen(sig) + 1);
    return true;
}

void at_jwks(const char *kid, char *out, size_t cap) {
    snprintf(out, cap,
             "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"%s\",\"use\":\"sig\",\"alg\":\"RS256\","
             "\"n\":\"%s\",\"e\":\"AQAB\"}]}",
             kid, BT_RSA_N_B64);
}

bool at_request(de_backend_server *srv, const char *method, const char *path, const char *bearer,
                const char *json, bt_resp *r) {
    const size_t cap = 65536;
    char *req = malloc(cap);
    if (!req)
        return false;
    int n = snprintf(req, cap, "%s %s HTTP/1.1\r\nHost: x\r\n", method, path);
    if (bearer)
        n += snprintf(req + n, cap - (size_t)n, "Authorization: Bearer %s\r\n", bearer);
    if (json)
        n += snprintf(req + n, cap - (size_t)n,
                      "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
                      strlen(json), json);
    else
        n += snprintf(req + n, cap - (size_t)n, "Content-Length: 0\r\n\r\n");
    const bool ok = n > 0 && (size_t)n < cap && bt_roundtrip(srv, req, r);
    free(req);
    return ok;
}

bool at_request_raw(de_backend_server *srv, const char *method, const char *path,
                    const char *bearer, const char *content_type, const void *data, size_t len,
                    bt_resp *r) {
    const size_t cap = 4096 + len;
    char *req = malloc(cap);
    if (!req)
        return false;
    int n = snprintf(req, cap, "%s %s HTTP/1.1\r\nHost: x\r\n", method, path);
    if (bearer)
        n += snprintf(req + n, cap - (size_t)n, "Authorization: Bearer %s\r\n", bearer);
    n += snprintf(req + n, cap - (size_t)n, "Content-Type: %s\r\nContent-Length: %zu\r\n\r\n",
                  content_type, len);
    bool ok = n > 0 && (size_t)n + len <= cap;
    if (ok && len)
        memcpy(req + n, data, len);
    bt_conn conn;
    ok = ok && bt_open(srv, &conn);
    if (ok) {
        ok = bt_send(srv, &conn, req, (size_t)n + len) && bt_read(srv, &conn, r, 5000);
        bt_close(&conn);
    }
    free(req);
    return ok;
}

static const char *find_key(const char *body, const char *key) {
    char pat[96];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(body, pat);
    return p ? p + strlen(pat) : NULL;
}

const char *at_str(const char *body, const char *key, char *out, size_t cap) {
    out[0] = 0;
    const char *p = find_key(body, key);
    if (!p || *p != '"')
        return out;
    const char *e = strchr(p + 1, '"');
    if (!e)
        return out;
    size_t n = (size_t)(e - p - 1);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, p + 1, n);
    out[n] = 0;
    return out;
}

i64 at_int(const char *body, const char *key) {
    const char *p = find_key(body, key);
    if (!p || !((*p >= '0' && *p <= '9') || *p == '-'))
        return -1;
    return (i64)strtoll(p, NULL, 10);
}
