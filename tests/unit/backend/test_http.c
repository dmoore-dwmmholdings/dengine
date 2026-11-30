/* HTTP/1.1 request-head parser of the backend (DBE-R1: HTTP/1.1, size limits). */
#include <stdio.h>
#include <string.h>

#include "backend/backend_internal.h"

#include "de_test.h"

static de__http_header g_headers[64];

static i64 parse(const char *text, de__http_head *h, const char **code) {
    const de__http_limits lim = {1024, 16};
    return de__http_parse_head(text, strlen(text), &lim, g_headers, h, code);
}

TEST(backend_http, parses_a_request) {
    const char *t = "POST /v1/cards/decks?x=1&y=a%20b HTTP/1.1\r\nHost: h\r\n"
                    "Content-Length: 12\r\nContent-Type: application/json\r\n\r\nBODY";
    de__http_head h;
    const char *code = NULL;
    const i64 n = parse(t, &h, &code);
    ASSERT_EQ(n, (i64)(strlen(t) - 4));
    EXPECT_EQ(h.method, (int)DE_BACKEND_POST);
    EXPECT_TRUE(de_str_eq(h.path, DE_STR("/v1/cards/decks")));
    EXPECT_TRUE(de_str_eq(h.query, DE_STR("x=1&y=a%20b")));
    EXPECT_EQ(h.content_length, 12);
    EXPECT_TRUE(h.keep_alive);
    EXPECT_TRUE(de_str_eq(de__http_find_header(&h, "CONTENT-type"), DE_STR("application/json")));
}

TEST(backend_http, needs_more_bytes) {
    de__http_head h;
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: h\r\n", &h, NULL), 0);
}

TEST(backend_http, rejects_bad_heads) {
    de__http_head h;
    const char *code = NULL;
    EXPECT_EQ(parse("GET / HTTP/1.1\r\n\r\n", &h, &code), -400); /* no Host */
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", &h, &code), -400);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\n folded\r\n\r\n", &h, &code), -400);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost : a\r\n\r\n", &h, &code), -400);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\nContent-Length: +5\r\n\r\n", &h, &code), -400);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n",
                    &h, &code),
              -400);
    EXPECT_EQ(parse("GET / HTTP/2.0\r\nHost: a\r\n\r\n", &h, &code), -505);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n", &h, &code),
              -501);
    EXPECT_STREQ(code, "transfer_encoding_not_supported");
    EXPECT_EQ(parse("BREW / HTTP/1.1\r\nHost: a\r\n\r\n", &h, &code), -501);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nHost: a\r\nExpect: tea\r\n\r\n", &h, &code), -417);
    EXPECT_EQ(parse("GET http://x/ HTTP/1.1\r\nHost: a\r\n\r\n", &h, &code), -400);
    EXPECT_EQ(parse("GET / HTTP/1.1\nHost: a\n", &h, &code), -400); /* bare LF */
}

TEST(backend_http, header_limits) {
    char big[2048];
    memset(big, 'a', sizeof big);
    memcpy(big, "GET / HTTP/1.1\r\nX: ", 19);
    de__http_head h;
    const char *code = NULL;
    const de__http_limits lim = {1024, 16};
    EXPECT_EQ(de__http_parse_head(big, sizeof big, &lim, g_headers, &h, &code), -431);
    EXPECT_STREQ(code, "headers_too_large");
    char many[1024];
    size_t o = (size_t)snprintf(many, sizeof many, "GET / HTTP/1.1\r\nHost: h\r\n");
    for (int i = 0; i < 20; ++i)
        o += (size_t)snprintf(many + o, sizeof many - o, "X%d: v\r\n", i);
    o += (size_t)snprintf(many + o, sizeof many - o, "\r\n");
    EXPECT_EQ(de__http_parse_head(many, o, &lim, g_headers, &h, &code), -431);
}

TEST(backend_http, connection_rules) {
    de__http_head h;
    ASSERT_GT(parse("GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", &h, NULL), 0);
    EXPECT_FALSE(h.keep_alive);
    ASSERT_GT(parse("GET / HTTP/1.0\r\nHost: a\r\n\r\n", &h, NULL), 0);
    EXPECT_FALSE(h.keep_alive);
    ASSERT_GT(parse("GET / HTTP/1.0\r\nHost: a\r\nConnection: Keep-Alive\r\n\r\n", &h, NULL), 0);
    EXPECT_TRUE(h.keep_alive);
}

TEST(backend_http, percent_decoding) {
    char out[32];
    size_t n = 0;
    ASSERT_TRUE(de__http_pct_decode(DE_STR("a%20b+c%2F"), out, &n, true));
    EXPECT_MEMEQ(out, "a b c/", 6);
    EXPECT_EQ(n, (size_t)6);
    EXPECT_FALSE(de__http_pct_decode(DE_STR("%00"), out, &n, false));
    EXPECT_FALSE(de__http_pct_decode(DE_STR("%4"), out, &n, false));
    EXPECT_FALSE(de__http_pct_decode(DE_STR("%zz"), out, &n, false));
}
