/* The HTTPS client against public hosts (DENG-943, PFL-R89.AC1). Opt-in: built only with
 * -DDE_TEST_INTERNET=ON and labelled `internet`, so the default ctest never needs the network.
 *
 * badssl.com serves deliberately broken certificates; each must fail with DE_HTTP_ERR_TLS. */
#define _CRT_SECURE_NO_WARNINGS
#include "de_test.h"

#include <dengine/de_http.h>
#include <dengine/de_platform.h>

#include <string.h>

typedef struct got {
    u32 calls;
    de_http_error error;
    u16 status;
} got;

static void on_done(void *user, const de_http_response *res) {
    got *g = user;
    g->calls++;
    g->error = res->error;
    g->status = res->status;
}

typedef struct net_fx {
    de_http_client *c;
} net_fx;

static void net_fx_setup(net_fx *f) {
    de_http_client_desc d = {.timeout_ms = 20000, .max_attempts = 2};
    de_result r = de_http_client_create(&d, &f->c);
    if (r == DE_ERR_UNSUPPORTED)
        SKIP("no HTTPS backend on this platform");
    ASSERT_EQ(r, DE_OK);
}

static void net_fx_teardown(net_fx *f) { de_http_client_destroy(f->c); }

static got get(de_http_client *c, const char *url) {
    got g = {0};
    de_http_request r = {.url = url};
    if (de_http_send(c, &r, on_done, &g, NULL) != DE_OK)
        return g;
    u64 end = de_time_now_ns() + 60000000000ull;
    while (g.calls == 0 && de_time_now_ns() < end) {
        de_http_poll(c);
        if (g.calls == 0)
            de_sleep_ns(5000000ull);
    }
    return g;
}

TEST_F(http_internet, valid_certificate_succeeds, net_fx) {
    got g = get(f->c, "https://example.com/");
    ASSERT_EQ(g.calls, 1u);
    EXPECT_EQ(g.error, DE_HTTP_OK);
    EXPECT_EQ(g.status, 200);
}

TEST_F(http_internet, broken_certificates_are_refused, net_fx) {
    const char *urls[] = {"https://expired.badssl.com/", "https://self-signed.badssl.com/",
                          "https://wrong.host.badssl.com/", "https://untrusted-root.badssl.com/"};
    for (size_t i = 0; i < sizeof urls / sizeof urls[0]; i++) {
        got g = get(f->c, urls[i]);
        ASSERT_EQ(g.calls, 1u);
        EXPECT_EQ(g.error, DE_HTTP_ERR_TLS);
        EXPECT_EQ(g.status, 0);
    }
}
