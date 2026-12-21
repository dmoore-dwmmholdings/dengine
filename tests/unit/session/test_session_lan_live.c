/* Opt-in check of LAN discovery through the OS DNS-SD service on this machine (DENG-944,
 * PFL-R89.AC2). It sends real multicast DNS, so it is skipped unless DE_LAN_LIVE=1:
 *
 *   DE_LAN_LIVE=1 ctest --preset dev -L lan_live --output-on-failure
 *
 * Two DNS-SD backends stand for two devices: a LAN host advertises "_dengine-lan._udp" on one and a
 * browser on the other finds it. Each test prints the time to discovery and fails above 3 s, the
 * PFL-R89.AC2 budget. The host binds 127.0.0.1 only (no firewall prompt); the check on two
 * devices is docs/testing/lan-discovery.md.
 *
 * advertise_then_browse   the host is up first; the browser's found_after_ms
 * browse_then_advertise   the browser is up first; time from host create to FOUND */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_mdns.h>
#include <dengine/de_platform.h>
#include <dengine/de_session_lan.h>

#include "de_test.h"

#define BUDGET_MS 3000u
#define WAIT_MS 10000u

static bool live_enabled(void) {
#if defined(_MSC_VER)
    char *e = NULL;
    size_t n = 0;
    if (_dupenv_s(&e, &n, "DE_LAN_LIVE") != 0)
        return false;
    const bool on = e && strcmp(e, "1") == 0;
    free(e);
    return on;
#else
    const char *e = getenv("DE_LAN_LIVE");
    return e && strcmp(e, "1") == 0;
#endif
}

#if DE_HAS_NET

typedef struct live_fx {
    de_mdns_backend host_dev, join_dev;
    de_session_lan_host *lan;
    char name[DE_MDNS_NAME_MAX + 1];
} live_fx;

/* Opens both backends. false = skip (no DNS-SD here). */
static bool live_open(live_fx *f) {
    memset(f, 0, sizeof *f);
    if (de_mdns_system_create(NULL, &f->host_dev) != DE_OK) {
        de_error_clear();
        return false;
    }
    if (de_mdns_system_create(NULL, &f->join_dev) != DE_OK) {
        de_error_clear();
        de_mdns_backend_destroy(&f->host_dev);
        return false;
    }
    snprintf(f->name, sizeof f->name, "dengine-live-%08llx",
             (unsigned long long)(de_time_now_ns() & 0xffffffffu));
    return true;
}

static de_result live_host(live_fx *f) {
    de_session_lan_host_desc ld = {.mdns = f->host_dev,
                                   .name = f->name,
                                   .bind_address = "127.0.0.1:0",
                                   .advert = {.game_version = 1, .seats_open = 1,
                                              .seats_total = 2}};
    memcpy(ld.advert.game, "live-check", sizeof "live-check");
    de_session_transport t;
    return de_session_lan_host_create(&ld, &f->lan, &t);
}

/* Polls both devices until the browser lists our host or WAIT_MS passes. */
static bool live_wait(live_fx *f, de_session_lan_browser *b, de_session_lan_host_info *out) {
    const u64 end = de_time_now_ns() + (u64)WAIT_MS * 1000000u;
    while (de_time_now_ns() < end) {
        f->host_dev.poll(f->host_dev.user);
        de_session_lan_browser_poll(b);
        for (u32 i = 0; i < de_session_lan_browser_count(b); ++i)
            if (de_session_lan_browser_get(b, i, out) && strcmp(out->name, f->name) == 0)
                return true;
        de_sleep_ns(1000000u);
    }
    return false;
}

static void live_close(live_fx *f) {
    de_session_lan_host_destroy(f->lan);
    de_mdns_backend_destroy(&f->join_dev);
    de_mdns_backend_destroy(&f->host_dev);
}

TEST(session_lan_live, advertise_then_browse) {
    if (!live_enabled())
        SKIP("set DE_LAN_LIVE=1 to send real mDNS");
    live_fx f;
    if (!live_open(&f))
        SKIP("no DNS-SD service on this machine");
    ASSERT_EQ(live_host(&f), DE_OK);
    /* Let the registration finish, as a host that has been up for a while. */
    const u64 settle = de_time_now_ns() + 500u * 1000000u;
    while (de_time_now_ns() < settle) {
        f.host_dev.poll(f.host_dev.user);
        de_sleep_ns(5000000u);
    }
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = f.join_dev, .game = "live-check"};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    de_session_lan_host_info hi;
    const bool found = live_wait(&f, b, &hi);
    EXPECT_TRUE(found);
    if (found) {
        de_session_lan_advert a;
        ASSERT_TRUE(de_session_lan_host_advert(f.lan, &a));
        EXPECT_EQ(hi.advert.session_id, a.session_id);
        printf("LAN_DISCOVERY advertise_then_browse found_after_ms=%u address=%s\n",
               hi.found_after_ms, hi.address);
        EXPECT_LE(hi.found_after_ms, BUDGET_MS);
    }
    de_session_lan_browser_destroy(b);
    live_close(&f);
}

TEST(session_lan_live, browse_then_advertise) {
    if (!live_enabled())
        SKIP("set DE_LAN_LIVE=1 to send real mDNS");
    live_fx f;
    if (!live_open(&f))
        SKIP("no DNS-SD service on this machine");
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = f.join_dev, .game = "live-check"};
    ASSERT_EQ(de_session_lan_browser_create(&bd, &b), DE_OK);
    const u64 t0 = de_time_now_ns();
    ASSERT_EQ(live_host(&f), DE_OK);
    de_session_lan_host_info hi;
    const bool found = live_wait(&f, b, &hi);
    const u64 ms = (de_time_now_ns() - t0) / 1000000u;
    EXPECT_TRUE(found);
    if (found) {
        printf("LAN_DISCOVERY browse_then_advertise ms=%llu address=%s\n",
               (unsigned long long)ms, hi.address);
        EXPECT_LE(ms, (u64)BUDGET_MS);
    }
    de_session_lan_browser_destroy(b);
    live_close(&f);
}

#else

TEST(session_lan_live, needs_net) {
    (void)live_enabled();
    SKIP("built without the net module");
}

#endif
