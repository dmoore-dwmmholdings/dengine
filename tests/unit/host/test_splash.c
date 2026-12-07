#include "de_test.h"
#include "host/splash.h"
#include "host/host_internal.h"
#include <string.h>

TEST(splash, reveal_hold_and_fade_are_bounded) {
    de__splash_sample start = de__splash_at(0, false);
    EXPECT_TRUE(start.alpha == 0.f);
    EXPECT_TRUE(start.text_alpha == 0.f);
    EXPECT_FALSE(start.done);
    de__splash_sample hold = de__splash_at(2100000000ull, false);
    EXPECT_TRUE(hold.alpha == 1.f);
    EXPECT_TRUE(hold.reveal > .69f && hold.reveal < .71f);
    EXPECT_TRUE(hold.text_alpha == 1.f);
    EXPECT_FALSE(hold.done);
    de__splash_sample end = de__splash_at(DE__SPLASH_DURATION_NS, false);
    EXPECT_TRUE(end.done);
    EXPECT_TRUE(end.alpha == 0.f);
    EXPECT_TRUE(end.background == 0.f);
    f32 previous = 0;
    for (u64 t = 0; t <= 300000000ull; t += 1000000ull) {
        de__splash_sample s = de__splash_at(t, false);
        EXPECT_TRUE(s.alpha >= previous && s.alpha <= 1);
        previous = s.alpha;
        EXPECT_TRUE(s.text_alpha >= 0 && s.text_alpha <= 1);
    }
    previous = 1;
    for (u64 t = 2550000000ull; t <= DE__SPLASH_DURATION_NS; t += 1000000ull) {
        de__splash_sample s = de__splash_at(t, false);
        EXPECT_TRUE(s.alpha <= previous && s.alpha >= 0);
        previous = s.alpha;
    }
    EXPECT_TRUE(de__splash_at(UINT64_MAX, false).done);
}
/* DENG-979: wordmark follows the logo closely; the shine is a bounded monotonic sweep. */
TEST(splash, wordmark_starts_with_logo_and_shine_is_monotonic) {
    u64 logo_start_ns = 0, limit_ns = logo_start_ns + 150000000ull;
    EXPECT_TRUE(de__splash_at(logo_start_ns, false).text_alpha == 0.f);
    EXPECT_TRUE(de__splash_at(limit_ns, false).text_alpha > 0.f);
    EXPECT_TRUE(de__splash_at(limit_ns, false).alpha > 0.f);
    f32 prev_text = 0, prev_shine = 0;
    for (u64 t = 0; t <= DE__SPLASH_DURATION_NS; t += 1000000ull) {
        de__splash_sample s = de__splash_at(t, false);
        EXPECT_TRUE(s.shine >= 0.f && s.shine <= 1.f);
        EXPECT_TRUE(s.shine >= prev_shine);
        prev_shine = s.shine;
        if (t < 2550000000ull) {
            EXPECT_TRUE(s.text_alpha >= prev_text && s.text_alpha <= 1.f);
            prev_text = s.text_alpha;
        }
    }
    EXPECT_TRUE(de__splash_at(0, false).shine == 0.f);
    EXPECT_TRUE(de__splash_at(1860000000ull, false).shine == 1.f);
    EXPECT_TRUE(de__splash_at(1000000000ull, false).shine > 0.f &&
                de__splash_at(1000000000ull, false).shine < 1.f);
}
TEST(splash, still_mode_has_no_reveal_motion) {
    de__splash_sample s = de__splash_at(0, true);
    EXPECT_TRUE(s.alpha == 1.f);
    EXPECT_TRUE(s.reveal == .64f);
    EXPECT_TRUE(s.settle == 1.f);
    EXPECT_TRUE(s.text_alpha == 1.f);
    EXPECT_FALSE(s.done);
    EXPECT_TRUE(de__splash_at(650000000ull, true).done);
}
TEST(splash, windowless_and_automation_policy) {
    de__host host;
    memset(&host, 0, sizeof host);
    de_engine engine;
    memset(&engine, 0, sizeof engine);
    EXPECT_FALSE(de__splash_enabled(&host));
    host.engine = &engine;
    EXPECT_FALSE(de__splash_enabled(&host));
    engine.window.id = 1;
    EXPECT_TRUE(de__splash_enabled(&host));
    host.desc.skip_splash = true;
    EXPECT_FALSE(de__splash_enabled(&host));
    host.desc.skip_splash = false;
    /* DENG-1340: [window] skip_splash in game.toml; --splash still wins. */
    host.config.window_skip_splash = true;
    EXPECT_FALSE(de__splash_enabled(&host));
    char *splash_arg[] = {"game", "--splash"};
    host.desc.argv = splash_arg;
    host.desc.argc = 2;
    EXPECT_TRUE(de__splash_enabled(&host));
    host.desc.argv = NULL;
    host.desc.argc = 0;
    host.config.window_skip_splash = false;
    EXPECT_TRUE(de__splash_enabled(&host));
    host.desc.headless = true;
    EXPECT_FALSE(de__splash_enabled(&host));
    host.desc.headless = false;
    host.desc.offscreen = true;
    EXPECT_FALSE(de__splash_enabled(&host));
    host.desc.offscreen = false;
    char *args[] = {"game", "--frames=1", "--splash", "--no-splash"};
    host.desc.argv = args;
    host.desc.argc = 2;
    EXPECT_FALSE(de__splash_enabled(&host));
    host.desc.argc = 3;
    EXPECT_TRUE(de__splash_enabled(&host));
    host.desc.argc = 4;
    EXPECT_FALSE(de__splash_enabled(&host));
    host.desc.argv = NULL;
    host.desc.argc = 0;
    host.loop_max_frames = 1;
    EXPECT_FALSE(de__splash_enabled(&host));
}

TEST(splash, close_only_stops_its_own_window_or_global_quit) {
    de_app_event event = {.kind = DE_EV_WINDOW_CLOSE, .window = {2}};
    EXPECT_FALSE(de__splash_quit_event(&event, (de_window){1}));
    EXPECT_TRUE(de__splash_quit_event(&event, (de_window){2}));
    event.kind = DE_EV_WINDOW_RESIZED;
    EXPECT_FALSE(de__splash_quit_event(&event, (de_window){2}));
    event.kind = DE_EV_QUIT;
    EXPECT_TRUE(de__splash_quit_event(&event, (de_window){1}));
    EXPECT_FALSE(de__splash_quit_event(NULL, (de_window){1}));
}
