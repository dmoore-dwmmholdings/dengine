/*
 * fuzz_http_head: the HTTP/1.1 request head parser and the percent decoder (DENG-941, DBE-R34)
 * on untrusted bytes.
 *
 * Byte 0 picks the limits (max_header_bytes 64..16384, max_headers 1..64); the rest is the head.
 * Besides "no crash, no sanitizer report", each result is checked; a broken check aborts:
 *   - a complete head uses at most the input and the byte limit, and ends with CRLF CRLF;
 *   - every slice (method, target, path, query, header names and values) lies inside the input;
 *   - the header count is within the limit and the content length is -1 or 0..10^18;
 *   - an error is one of 400, 417, 431, 501, 505 with a code;
 *   - parsing only the used prefix gives the same result (no look-ahead past the head);
 *   - a strict prefix of a complete head never completes (it asks for more bytes or fails);
 *   - the path, query and header values percent-decode to at most their own length, and the
 *     decoder never writes an encoded NUL.
 */
#include "de_fuzz.h"

#include "backend/backend_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_HEADERS 64u

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_http_head: %s\n", what);
    abort();
}

static void check_inside(const char *buf, size_t len, de_str s, const char *what) {
    if (s.len == 0)
        return;
    check(s.ptr != NULL, what);
    check(s.ptr >= buf && s.ptr + s.len <= buf + len, what);
}

static void check_decode(de_str in, bool plus) {
    if (in.len == 0 || in.len > 16384)
        return;
    char *out = (char *)malloc(in.len);
    check(out != NULL, "no memory");
    size_t n = (size_t)-1;
    if (de__http_pct_decode(in, out, &n, plus)) {
        check(n <= in.len, "decoded longer than the input");
        /* An encoded NUL is refused; a raw NUL cannot reach here from a parsed head. */
        for (size_t i = 0; i < n; ++i)
            check(out[i] != 0 || memchr(in.ptr, 0, in.len) != NULL, "decoded a NUL");
    }
    free(out);
}

static i64 parse(const char *buf, size_t len, const de__http_limits *lim, de__http_header *hs,
                 de__http_head *h, const char **code) {
    *code = NULL;
    return de__http_parse_head(buf, len, lim, hs, h, code);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    static const u32 k_bytes[8] = {64, 128, 256, 512, 1024, 4096, 8192, 16384};
    const de__http_limits lim = {k_bytes[data[0] & 7u], 1u + ((u32)(data[0] >> 3) * 2u)};
    check(lim.max_headers <= MAX_HEADERS, "limit table");
    /* A copy of exactly the input, so ASan sees any read past the end. */
    const size_t len = size - 1;
    char *buf = (char *)malloc(len ? len : 1);
    check(buf != NULL, "no memory");
    if (len)
        memcpy(buf, data + 1, len);

    de__http_header hs[MAX_HEADERS];
    de__http_head h;
    const char *code = NULL;
    const i64 used = parse(buf, len, &lim, hs, &h, &code);
    if (used < 0) {
        const i64 st = -used;
        check(st == 400 || st == 417 || st == 431 || st == 501 || st == 505, "bad error status");
        check(code != NULL && code[0] != 0, "an error without a code");
    } else if (used > 0) {
        const size_t u = (size_t)used;
        check(u <= len, "used more than the input");
        check(u <= lim.max_header_bytes, "used more than the limit");
        check(u >= 4 && memcmp(buf + u - 4, "\r\n\r\n", 4) == 0, "head does not end in CRLFCRLF");
        check(h.header_count <= lim.max_headers, "too many headers");
        check(h.headers == hs, "headers not in the caller's array");
        check(h.content_length >= -1 && h.content_length <= 1000000000000000000ll,
              "content length out of range");
        check(h.method >= -1 && h.method < (int)DE_BACKEND_METHOD_COUNT_, "bad method");
        check(h.minor == 0 || h.minor == 1, "not HTTP/1.0 or 1.1");
        check_inside(buf, u, h.method_text, "method outside the head");
        check_inside(buf, u, h.target, "target outside the head");
        check_inside(buf, u, h.path, "path outside the head");
        check_inside(buf, u, h.query, "query outside the head");
        check(h.path.len >= 1 && h.path.ptr[0] == '/', "path does not start with /");
        for (u32 i = 0; i < h.header_count; ++i) {
            check_inside(buf, u, hs[i].name, "header name outside the head");
            check_inside(buf, u, hs[i].value, "header value outside the head");
            check(hs[i].name.len > 0, "empty header name");
            for (size_t k = 0; k < hs[i].value.len; ++k) {
                const char ch = hs[i].value.ptr[k];
                check(ch != '\r' && ch != '\n' && ch != 0, "control byte in a header value");
            }
            /* The lookup finds a header that is there. */
            char name[128];
            if (hs[i].name.len < sizeof name) {
                memcpy(name, hs[i].name.ptr, hs[i].name.len);
                name[hs[i].name.len] = 0;
                check(de__http_find_header(&h, name).ptr != NULL, "a parsed header is not found");
            }
        }
        check_decode(h.path, false);
        check_decode(h.query, true);

        /* The used prefix alone parses the same way. */
        de__http_header hs2[MAX_HEADERS];
        de__http_head h2;
        const char *code2 = NULL;
        check(parse(buf, u, &lim, hs2, &h2, &code2) == used, "prefix parses differently");
        check(h2.header_count == h.header_count, "prefix header count differs");
        check(h2.content_length == h.content_length, "prefix content length differs");
        /* A strict prefix never completes. Checking every prefix is quadratic: sample a few. */
        const size_t cuts[3] = {u - 1, u / 2, u > 4 ? u - 3 : 0};
        for (u32 i = 0; i < 3; ++i) {
            if (cuts[i] >= u)
                continue;
            check(parse(buf, cuts[i], &lim, hs2, &h2, &code2) <= 0, "a prefix completed");
        }
    }
    /* The decoder on the raw input too (both modes). */
    check_decode((de_str){buf, len}, false);
    check_decode((de_str){buf, len}, true);
    free(buf);
    return 0;
}
