/* Helpers for the backend auth tests (DENG-939): a test-only RSA key that signs RS256 tokens like
 * Apple's, a JWKS for it, request helpers and a tiny JSON field reader for response bodies. */
#ifndef AUTH_TEST_SUPPORT_H
#define AUTH_TEST_SUPPORT_H

#include <dengine/de_backend.h>

#include "auth_test_key.h"
#include "backend_test_client.h"

typedef struct at_rsa {
    u8 n[256];
    u8 d[256];
} at_rsa;

const at_rsa *at_rsa_key(void);
/* base64url RS256 signature of `signing_input` with the test key; `out` holds 344 + 1 bytes. */
bool at_rs256_sign(de_str signing_input, char *out);
/* header.payload.signature from the two JSON texts. */
bool at_make_jwt(const char *header_json, const char *payload_json, char *out, size_t cap);
/* A JWKS holding the test key under `kid`. */
void at_jwks(const char *kid, char *out, size_t cap);

/* Sends `method path` with an optional Bearer token and JSON body. */
bool at_request(de_backend_server *srv, const char *method, const char *path, const char *bearer,
                const char *json, bt_resp *r);
/* Like at_request with a raw body of `len` bytes and `content_type` (may hold NUL bytes). */
bool at_request_raw(de_backend_server *srv, const char *method, const char *path,
                    const char *bearer, const char *content_type, const void *data, size_t len,
                    bt_resp *r);
/* The first string value of `"key":` in `body` (no escapes), or "" when absent. */
const char *at_str(const char *body, const char *key, char *out, size_t cap);
/* The first integer value of `"key":` in `body`, or -1. */
i64 at_int(const char *body, const char *key);

#endif
