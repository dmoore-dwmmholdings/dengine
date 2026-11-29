/* Tests for platform init, windows, displays and the event pump (DENG-245).
 *
 * Each test starts the platform with video. When no video driver can start (a CI box without a
 * display server), de_platform_init() returns DE_ERR_UNSUPPORTED and the test is skipped. A
 * DE_HEADLESS build has no SDL: there the tests check the stubs instead. */
#include "de_test.h"

#include <dengine/de_platform.h>

#include "../core/test_counting_alloc.h"

#include <stdio.h>
#include <string.h>

#if !defined(DE_HEADLESS)
#include "platform/sdl/sdl_internal.h"
#endif
#if defined(__APPLE__) && !defined(DE_HEADLESS)
#include "window_cocoa.h"
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TEST_WINDOW_ASAN 1
#endif
#endif
#if defined(__APPLE__) && defined(TEST_WINDOW_ASAN)
/* macOS 26: the first display cycle of an NSWindow lays out AppKit's SwiftUI titlebar views,
 * which load vector images through CoreGraphics' PDF lexer. That calls strndup() on a buffer
 * with no NUL inside the bound, which is valid C, but ASan's strict_string_checks=1 (the CI
 * sanitizer presets) reports it as a heap-buffer-overflow. Suppress only interceptor reports
 * whose caller is in CoreGraphics; engine and SDL code are still checked. */
const char *__asan_default_suppressions(void);
const char *__asan_default_suppressions(void) {
    return "interceptor_via_lib:CoreGraphics\n";
}
#endif

typedef struct plat_fx {
    test_counting_alloc alloc;
    bool up;
} plat_fx;

static void plat_fx_setup(plat_fx *f) {
    test_counting_init(&f->alloc);
    de_platform_desc d = {0};
    d.app_name = "dengine test_window";
    d.app_org = "DEngine";
    d.allocator = &f->alloc.iface;
    de_result r = de_platform_init(&d);
    if (r == DE_ERR_UNSUPPORTED)
        SKIP("no video driver");
    ASSERT_EQ(r, DE_OK);
    f->up = true;
    if (de_platform_headless())
        SKIP("headless build: no windows");
}

static void plat_fx_teardown(plat_fx *f) {
    if (!f->up)
        return;
    de_platform_shutdown();
    /* Every block the platform took from its allocator is back. */
    EXPECT_EQ(f->alloc.live_blocks, 0u);
    EXPECT_EQ(f->alloc.size_errors, 0u);
}

static de_window open_hidden(u32 w, u32 h, bool high_dpi) {
    de_window_desc d = {0};
    d.title = "test_window";
    d.width = w;
    d.height = h;
    d.display_index = -1;
    d.high_dpi = high_dpi;
    d.hidden = true;
    de_window win = {0};
    de_result r = de_window_create(&d, &win);
    ASSERT_EQ(r, DE_OK);
    ASSERT_TRUE(DE_HANDLE_VALID(win));
    return win;
}

/* ---------- init ---------- */

TEST(window, init_twice_and_headless_flag) {
    de_platform_desc d = {0};
    d.flags = DE_PLATFORM_HEADLESS;
    ASSERT_EQ(de_platform_init(&d), DE_OK);
    EXPECT_TRUE(de_platform_headless());
    EXPECT_EQ(de_platform_init(&d), DE_ERR_BUSY);

    /* Headless: no displays, no windows, but the pump works. */
    de_window w = {0};
    EXPECT_EQ(de_window_create(NULL, &w), DE_ERR_UNSUPPORTED);
    EXPECT_FALSE(DE_HANDLE_VALID(w));
    EXPECT_EQ(de_display_count(), 0u);
    de_display_info info;
    EXPECT_EQ(de_display_info_get(0, &info), DE_ERR_UNSUPPORTED);
    de_app_event ev[4];
    EXPECT_EQ(de_platform_pump(ev, 4), 0u);
    de_platform_shutdown();
    de_platform_shutdown(); /* a second shutdown does nothing */

    EXPECT_TRUE(de_platform_headless()); /* not initialised */
    EXPECT_EQ(de_platform_pump(ev, 4), 0u);
}

/* ---------- windows ---------- */

TEST_F(window, create_destroy_hidden, plat_fx) {
    (void)f;
    for (int i = 0; i < 100; i++) {
        de_window w = open_hidden(320, 240, (i & 1) != 0);
        u32 pw = 0, ph = 0;
        de_window_size_pixels(w, &pw, &ph);
        EXPECT_GT(pw, 0u);
        EXPECT_GT(ph, 0u);
        de_window_destroy(w);
        /* Window events of a destroyed window are dropped, not reported with a stale handle. */
        de_app_event ev[16];
        while (de_platform_pump(ev, 16) == 16) {
        }
    }
}

TEST_F(window, stale_handle, plat_fx) {
    (void)f;
    de_window a = open_hidden(320, 240, false);
    de_window_destroy(a);

    /* Every call rejects or ignores the stale handle. */
    u32 pw = 1, ph = 1;
    de_window_size_pixels(a, &pw, &ph);
    EXPECT_EQ(pw, 0u);
    EXPECT_EQ(ph, 0u);
    EXPECT_EQ(de_window_set_mode(a, DE_WINDOW_BORDERLESS), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_window_get_mode(a), DE_WINDOW_WINDOWED);
    de_window_set_title(a, "stale");
    de_display_info info = de_window_display(a);
    EXPECT_EQ(info.width, 0u);
    de_window_destroy(a); /* double destroy is ignored */

    /* The slot is reused with a new generation: the old handle stays stale. */
    de_window b = open_hidden(320, 240, false);
    EXPECT_NE(a.id, b.id);
    de_window_size_pixels(a, &pw, &ph);
    EXPECT_EQ(pw, 0u);
    de_window_size_pixels(b, &pw, &ph);
    EXPECT_GT(pw, 0u);

    /* Zero and made-up handles are rejected too. */
    de_window zero = {0}, junk = {0xFFFFFFFFu};
    EXPECT_EQ(de_window_set_mode(zero, DE_WINDOW_WINDOWED), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_window_set_mode(junk, DE_WINDOW_WINDOWED), DE_ERR_INVALID_ARGUMENT);
    de_window_destroy(junk);
    de_window_destroy(b);
}

TEST_F(window, window_limit, plat_fx) {
    (void)f;
    de_window w[DE_WINDOW_MAX];
    for (u32 i = 0; i < DE_WINDOW_MAX; i++)
        w[i] = open_hidden(64, 64, false);
    de_window extra = {0};
    de_window_desc d = {0};
    d.hidden = true;
    EXPECT_EQ(de_window_create(&d, &extra), DE_ERR_BUSY);
    EXPECT_EQ(de_window_create(&d, NULL), DE_ERR_INVALID_ARGUMENT);
    d.display_index = 1000;
    de_window_destroy(w[0]);
    EXPECT_EQ(de_window_create(&d, &extra), DE_ERR_INVALID_ARGUMENT);
    /* The rest are closed by de_platform_shutdown() in the teardown. */
}

#if defined(__APPLE__) && !defined(DE_HEADLESS)
static void expect_cocoa_backing(de_window window, u32 width, u32 height) {
    de_native_window native = de_window_native(window);
    ASSERT_TRUE(native.sdl_window != NULL);
    de_test_window_cocoa_bounds bounds = {0};
    ASSERT_TRUE(de_test_window_cocoa_backing(native.sdl_window, &bounds));
    u32 points_w = 0, points_h = 0, pixels_w = 0, pixels_h = 0;
    de_window_size_points(window, &points_w, &points_h);
    de_window_size_pixels(window, &pixels_w, &pixels_h);
    EXPECT_EQ(points_w, width);
    EXPECT_EQ(points_h, height);
    EXPECT_FLOAT_EQ(bounds.points_width, (f64)width, 1e-6);
    EXPECT_FLOAT_EQ(bounds.points_height, (f64)height, 1e-6);
    EXPECT_EQ(pixels_w, (u32)(bounds.pixels_width + 0.5));
    EXPECT_EQ(pixels_h, (u32)(bounds.pixels_height + 0.5));
    SDL_DisplayID display = SDL_GetDisplayForWindow(native.sdl_window);
    ASSERT_TRUE(display != 0);
    de_display_info info = de_window_display(window);
    EXPECT_FLOAT_EQ(info.content_scale, SDL_GetDisplayContentScale(display), 1e-6);
    printf("  AppKit %ux%u points -> %.0fx%.0f backing pixels, display content scale %.2f\n", width,
           height, bounds.pixels_width, bounds.pixels_height, (double)info.content_scale);
}
#endif

TEST_F(window, size_pixels_dpi, plat_fx) {
    (void)f;
    de_window lo = open_hidden(640, 360, false);
    de_window hi = open_hidden(640, 360, true);
    u32 lw = 0, lh = 0, hw = 0, hh = 0;
    de_window_size_pixels(lo, &lw, &lh);
    de_window_size_pixels(hi, &hw, &hh);
    de_display_info disp = de_window_display(hi);
    printf("  display content_scale %.2f; window 640x360: %ux%u px, high_dpi %ux%u px\n",
           (double)disp.content_scale, lw, lh, hw, hh);
    /* With high_dpi the pixel size is the logical size times the window's pixel density. */
    EXPECT_GE(hw, 640u);
    EXPECT_GE(hh, 360u);
    EXPECT_EQ((u64)hw * 360u, (u64)hh * 640u); /* same aspect: one density for both axes */
#if defined(__APPLE__) && !defined(DE_HEADLESS)
    /* macOS: without high_dpi the OS scales a 1x backbuffer; with it the pixel size is
     * measured from the actual view's backing store, separately from display UI scale. */
    EXPECT_EQ(lw, 640u);
    EXPECT_EQ(lh, 360u);
    const char *driver = SDL_GetCurrentVideoDriver();
    ASSERT_TRUE(driver != NULL);
    if (strcmp(driver, "cocoa") == 0) {
        expect_cocoa_backing(hi, 640, 360);
    } else {
        /* Dummy/offscreen backends have no AppKit view. Preserve the pixel-query
         * contract against their backend instead of guessing from display UI scale. */
        int pixels_w = 0, pixels_h = 0;
        ASSERT_TRUE(
            SDL_GetWindowSizeInPixels(de__platform_sdl_window_get(hi), &pixels_w, &pixels_h));
        EXPECT_EQ(hw, (u32)pixels_w);
        EXPECT_EQ(hh, (u32)pixels_h);
    }
#endif
    de_window_destroy(lo);
    de_window_destroy(hi);
}

#if defined(__APPLE__) && !defined(DE_HEADLESS)
TEST_F(window, cocoa_backing_on_each_display, plat_fx) {
    (void)f;
    const char *driver = SDL_GetCurrentVideoDriver();
    ASSERT_TRUE(driver != NULL);
    if (strcmp(driver, "cocoa") != 0)
        SKIP("AppKit backing coordinates require the Cocoa video driver");
    de__platform_sdl_state *state = de__platform_sdl_get();
    ASSERT_GT(state->display_count, 0u);
    for (u32 i = 0; i < state->display_count; ++i) {
        de_window_desc desc = {
            .width = 321, .height = 197, .display_index = (i32)i, .high_dpi = true, .hidden = true};
        de_window window = {0};
        ASSERT_EQ(de_window_create(&desc, &window), DE_OK);
        de_native_window native = de_window_native(window);
        EXPECT_EQ(SDL_GetDisplayForWindow(native.sdl_window), state->displays[i]);
        expect_cocoa_backing(window, 321, 197);
        de_window_destroy(window);
    }
}
#endif

TEST_F(window, set_mode_roundtrip, plat_fx) {
    (void)f;
    de_window w = open_hidden(640, 360, false);
    EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_WINDOWED);
    ASSERT_EQ(de_window_set_mode(w, DE_WINDOW_BORDERLESS), DE_OK);
    EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_BORDERLESS);
    de_result r = de_window_set_mode(w, DE_WINDOW_FULLSCREEN);
    if (r == DE_ERR_NOT_FOUND) {
        /* A video driver without fullscreen modes (offscreen, dummy). */
        EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_BORDERLESS);
    } else {
        ASSERT_EQ(r, DE_OK);
        EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_FULLSCREEN);
    }
    ASSERT_EQ(de_window_set_mode(w, DE_WINDOW_WINDOWED), DE_OK);
    EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_WINDOWED);
    EXPECT_EQ(de_window_set_mode(w, (de_window_mode)7), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_WINDOWED);
    de_window_set_title(w, "renamed \xC3\xA9");
    de_window_destroy(w);

    /* A window created in a fullscreen mode reports it. */
    de_window_desc d = {0};
    d.hidden = true;
    d.display_index = -1;
    d.mode = DE_WINDOW_BORDERLESS;
    ASSERT_EQ(de_window_create(&d, &w), DE_OK);
    EXPECT_EQ(de_window_get_mode(w), DE_WINDOW_BORDERLESS);
    de_window_destroy(w);
}

/* ---------- displays ---------- */

TEST_F(window, display_enumeration, plat_fx) {
    (void)f;
    u32 n = de_display_count();
    ASSERT_GE(n, 1u);
    u32 primaries = 0;
    for (u32 i = 0; i < n; i++) {
        de_display_info d;
        ASSERT_EQ(de_display_info_get(i, &d), DE_OK);
        printf("  display %u \"%s\": %ux%u @ %u Hz, scale %.2f, primary %d, hdr %d, SDR white "
               "%.0f nits, max %.0f nits, headroom %.2f\n",
               i, d.name, d.width, d.height, d.refresh_hz, (double)d.content_scale, d.primary,
               d.hdr_capable, (double)d.sdr_white_nits, (double)d.max_nits, (double)d.hdr_headroom);
        EXPECT_GT(d.width, 0u);
        EXPECT_GT(d.height, 0u);
        EXPECT_LE(d.refresh_hz, 1000u);
        EXPECT_TRUE(d.content_scale > 0.0f && d.content_scale <= 8.0f);
        EXPECT_TRUE(d.sdr_white_nits >= 80.0f);
        if (!d.hdr_capable)
            EXPECT_FLOAT_EQ(d.hdr_headroom, 1.0, 1e-6);
        primaries += d.primary;

        u32 count = de_display_modes(i, NULL, 0);
        de_display_mode modes[256];
        u32 got = de_display_modes(i, modes, 256);
        EXPECT_EQ(got, count);
        for (u32 m = 0; m < got && m < 256; m++) {
            EXPECT_GT(modes[m].width, 0u);
            EXPECT_GT(modes[m].height, 0u);
            EXPECT_TRUE(modes[m].pixel_density >= 1.0f);
        }
        if (got > 0)
            printf("  display %u: %u modes, best %ux%u @ %.2f Hz (density %.1f)\n", i, got,
                   modes[0].width, modes[0].height, (double)modes[0].refresh_hz,
                   (double)modes[0].pixel_density);
    }
    EXPECT_EQ(primaries, 1u);

    de_display_info bad;
    EXPECT_EQ(de_display_info_get(n, &bad), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_display_info_get(0, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_display_modes(n, NULL, 0), 0u);

    /* A window's display carries the window's SDR white level and HDR headroom. */
    de_window w = open_hidden(320, 240, true);
    de_display_info wd = de_window_display(w);
    printf("  window display \"%s\": hdr %d, SDR white %.0f nits, max %.0f nits, headroom %.2f\n",
           wd.name, wd.hdr_capable, (double)wd.sdr_white_nits, (double)wd.max_nits,
           (double)wd.hdr_headroom);
    EXPECT_GT(wd.width, 0u);
    EXPECT_TRUE(wd.hdr_headroom >= 1.0f);
    EXPECT_FLOAT_EQ(wd.max_nits, (double)(wd.sdr_white_nits * wd.hdr_headroom), 1e-3);
    de_window_destroy(w);
}

/* ---------- event pump ---------- */

#if !defined(DE_HEADLESS)

/* Pumps until the queue is quiet, then empties the raw input ring: startup produces display,
 * focus and device-added (keyboard, mouse) events. */
static void drain(void) {
    de_app_event ev[64];
    for (int i = 0; i < 100 && de_platform_pump(ev, 64) != 0; i++) {
    }
    de_raw_input_event in[64];
    while (de_platform_input_events(in, 64) != 0) {
    }
}

TEST_F(window, pump_quit_event, plat_fx) {
    (void)f;
    drain();

    /* Nothing queued: returns 0 at once, every time. */
    de_app_event ev[8];
    u64 t0 = de_time_now_ns();
    for (int i = 0; i < 10; i++)
        EXPECT_EQ(de_platform_pump(ev, 8), 0u);
    u64 dt = de_time_now_ns() - t0;
    EXPECT_LT(dt, 500u * 1000u * 1000u); /* never blocks (10 pumps well under 0.5 s) */

    SDL_Event q;
    SDL_zero(q);
    q.type = SDL_EVENT_QUIT;
    ASSERT_TRUE(SDL_PushEvent(&q));
    u32 n = de_platform_pump(ev, 8);
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_QUIT);
    EXPECT_FALSE(DE_HANDLE_VALID(ev[0].window));
    EXPECT_EQ(de_platform_pump(ev, 8), 0u);
}

TEST_F(window, pump_window_and_app_events, plat_fx) {
    (void)f;
    de_window w = open_hidden(320, 240, false);
    drain();
    SDL_Window *sw = de__platform_sdl_window_get(w);
    ASSERT_TRUE(sw != NULL);
    SDL_WindowID id = SDL_GetWindowID(sw);

    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_DROP_FILE;
    e.drop.windowID = id;
    e.drop.data = "/tmp/dropped file.txt";
    ASSERT_TRUE(SDL_PushEvent(&e));
    SDL_zero(e);
    e.type = SDL_EVENT_LOW_MEMORY;
    ASSERT_TRUE(SDL_PushEvent(&e));
    SDL_zero(e);
    e.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    e.window.windowID = id;
    ASSERT_TRUE(SDL_PushEvent(&e));
    /* An input event goes through the input hook to the raw input ring, not to the app events
     * (test_devices.c covers the translation itself). */
    SDL_zero(e);
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.windowID = id;
    e.key.scancode = SDL_SCANCODE_A;
    e.key.down = true;
    ASSERT_TRUE(SDL_PushEvent(&e));

    de_app_event ev[8];
    u32 n = de_platform_pump(ev, 8);
    ASSERT_EQ(n, 3u);
    EXPECT_EQ(ev[0].kind, DE_EV_DROP_FILE);
    EXPECT_EQ(ev[0].window.id, w.id);
    EXPECT_STREQ(ev[0].path, "/tmp/dropped file.txt");
    EXPECT_EQ(ev[1].kind, DE_EV_LOW_MEMORY);
    EXPECT_EQ(ev[2].kind, DE_EV_WINDOW_CLOSE);
    EXPECT_EQ(ev[2].window.id, w.id);

    de_raw_input_event in[4];
    u32 ni = de_platform_input_events(in, 4);
    ASSERT_EQ(ni, 1u);
    EXPECT_EQ(in[0].kind, DE_RAW_KEY);
    EXPECT_EQ(in[0].window.id, w.id);
    EXPECT_EQ(in[0].key.code, (u16)SDL_SCANCODE_A);
    EXPECT_TRUE(in[0].key.down);
    EXPECT_EQ(de_platform_input_events(in, 4), 0u);

    /* A full `events` array leaves the rest queued, in order. */
    for (int i = 0; i < 3; i++) {
        SDL_zero(e);
        e.type = SDL_EVENT_LOW_MEMORY;
        ASSERT_TRUE(SDL_PushEvent(&e));
    }
    SDL_zero(e);
    e.type = SDL_EVENT_QUIT;
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(de_platform_pump(ev, 2), 2u);
    EXPECT_EQ(de_platform_pump(ev, 8), 2u);
    EXPECT_EQ(ev[0].kind, DE_EV_LOW_MEMORY);
    EXPECT_EQ(ev[1].kind, DE_EV_QUIT);
    de_window_destroy(w);
}

/* DENG-886: SDL's mobile lifecycle events become DE_EV_APP_BACKGROUND / DE_EV_APP_TERMINATING.
 * UIKit sends them on iOS; pushed here so the mapping is checked on every platform. */
TEST_F(window, pump_app_lifecycle_events, plat_fx) {
    (void)f;
    drain();
    static const Uint32 k_types[] = {SDL_EVENT_WILL_ENTER_BACKGROUND,
                                     SDL_EVENT_DID_ENTER_BACKGROUND,
                                     SDL_EVENT_WILL_ENTER_FOREGROUND,
                                     SDL_EVENT_DID_ENTER_FOREGROUND, SDL_EVENT_TERMINATING};
    for (u32 i = 0; i < (u32)(sizeof k_types / sizeof k_types[0]); i++) {
        SDL_Event e;
        SDL_zero(e);
        e.type = k_types[i];
        ASSERT_TRUE(SDL_PushEvent(&e));
    }
    de_app_event ev[8];
    u32 n = de_platform_pump(ev, 8);
    ASSERT_EQ(n, 3u); /* the "did enter background" and "will enter foreground" halves drop */
    EXPECT_EQ(ev[0].kind, DE_EV_APP_BACKGROUND);
    EXPECT_EQ(ev[0].a, 1u);
    EXPECT_EQ(ev[1].kind, DE_EV_APP_BACKGROUND);
    EXPECT_EQ(ev[1].a, 0u);
    EXPECT_EQ(ev[2].kind, DE_EV_APP_TERMINATING);
    EXPECT_EQ(ev[0].window.id, 0u);
}

/* DENG-886: the app-event callback sees lifecycle events synchronously, from the OS callback
 * (SDL's event watch), and the pump does not return the events it handled. */
static de_app_event g_cb_events[8];
static u32 g_cb_count;
static bool g_cb_handle;
static bool record_app_event(const de_app_event *ev, void *user) {
    *(u32 *)user += 1;
    if (g_cb_count < 8)
        g_cb_events[g_cb_count++] = *ev;
    return g_cb_handle;
}

TEST_F(window, app_event_callback, plat_fx) {
    (void)f;
    drain();
    u32 calls = 0;
    g_cb_count = 0;
    g_cb_handle = true;
    de_platform_set_app_event_callback(record_app_event, &calls);
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(calls, 1u); /* before any pump */
    e.type = SDL_EVENT_LOW_MEMORY;
    ASSERT_TRUE(SDL_PushEvent(&e));
    ASSERT_EQ(g_cb_count, 2u);
    EXPECT_EQ(g_cb_events[0].kind, DE_EV_APP_BACKGROUND);
    EXPECT_EQ(g_cb_events[0].a, 1u);
    EXPECT_EQ(g_cb_events[1].kind, DE_EV_LOW_MEMORY);
    de_app_event ev[8];
    EXPECT_EQ(de_platform_pump(ev, 8), 0u); /* handled: not returned again */

    /* A callback that declines leaves the event to the pump. */
    g_cb_handle = false;
    e.type = SDL_EVENT_DID_ENTER_FOREGROUND;
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(calls, 3u);
    ASSERT_EQ(de_platform_pump(ev, 8), 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_APP_BACKGROUND);
    EXPECT_EQ(ev[0].a, 0u);

    /* Without a callback, nothing is called. */
    de_platform_set_app_event_callback(NULL, NULL);
    e.type = SDL_EVENT_TERMINATING;
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(calls, 3u);
    ASSERT_EQ(de_platform_pump(ev, 8), 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_APP_TERMINATING);
}

static u32 g_hook_calls;
static void count_hook(const SDL_Event *ev, void *user) {
    (void)ev;
    *(u32 *)user += 1;
}

TEST_F(window, input_hook_routing, plat_fx) {
    (void)f;
    drain();
    de_raw_input_event raw[4];
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_MOUSE_MOTION;

    /* An installed hook replaces DENG-246's translator: it sees the event, the raw ring does
     * not. */
    g_hook_calls = 0;
    de__platform_sdl_set_input_hook(count_hook, &g_hook_calls);
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(de_platform_pump(NULL, 0), 0u);
    EXPECT_EQ(g_hook_calls, 1u);
    EXPECT_EQ(de_platform_input_events(raw, 4), 0u);

    /* Without a hook the event is discarded; nothing keeps an SDL_Event for later. */
    de__platform_sdl_set_input_hook(NULL, NULL);
    u64 dropped0 = de_platform_input_dropped();
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(de_platform_pump(NULL, 0), 0u);
    EXPECT_EQ(g_hook_calls, 1u);
    EXPECT_EQ(de_platform_input_events(raw, 4), 0u);
    EXPECT_EQ(de_platform_input_dropped(), dropped0);

    /* Put the translator back: input reaches the raw ring again. */
    de__platform_sdl_set_input_hook(de__platform_sdl_devices_route, de__platform_sdl_get());
    ASSERT_TRUE(SDL_PushEvent(&e));
    EXPECT_EQ(de_platform_pump(NULL, 0), 0u);
    ASSERT_EQ(de_platform_input_events(raw, 4), 1u);
    EXPECT_EQ(raw[0].kind, DE_RAW_MOUSE_MOVE);
}

/* ---------- safe area, orientation, system UI (DENG-888) ---------- */

/* SDL's UIKit backend calls this internal function from safeAreaInsetsDidChange. SDL is linked
 * statically, so the test calls it to fake a notch on desktop. */
extern bool SDL_SetWindowSafeAreaInsets(SDL_Window *window, int left, int right, int top,
                                        int bottom);

TEST_F(window, safe_area_points_pixels_event, plat_fx) {
    (void)f;
    de_window w = open_hidden(400, 300, true);
    drain();
    /* A desktop window starts with no insets. */
    de_window_insets z = de_window_safe_area(w), zp = de_window_safe_area_points(w);
    EXPECT_EQ(z.left + z.top + z.right + z.bottom, 0u);
    EXPECT_EQ(zp.left + zp.top + zp.right + zp.bottom, 0u);

    SDL_Window *sw = de__platform_sdl_window_get(w);
    ASSERT_TRUE(sw != NULL);
    ASSERT_TRUE(SDL_SetWindowSafeAreaInsets(sw, 10, 20, 30, 40));
    de_app_event ev[8];
    u32 n = de_platform_pump(ev, 8);
    bool seen = false;
    for (u32 i = 0; i < n; i++)
        if (ev[i].kind == DE_EV_WINDOW_SAFE_AREA && ev[i].window.id == w.id)
            seen = true;
    EXPECT_TRUE(seen);

    de_window_insets p = de_window_safe_area_points(w);
    EXPECT_EQ(p.left, 10u);
    EXPECT_EQ(p.right, 20u);
    EXPECT_EQ(p.top, 30u);
    EXPECT_EQ(p.bottom, 40u);
    /* Pixels are the points scaled by the window's pixel density (rounded). */
    u32 ww = 0, wh = 0, pw = 0, ph = 0;
    de_window_size_points(w, &ww, &wh);
    de_window_size_pixels(w, &pw, &ph);
    ASSERT_TRUE(ww > 0 && wh > 0);
    de_window_insets px = de_window_safe_area(w);
    EXPECT_EQ(px.left, (10u * pw + ww / 2u) / ww);
    EXPECT_EQ(px.right, (20u * pw + ww / 2u) / ww);
    EXPECT_EQ(px.top, (30u * ph + wh / 2u) / wh);
    EXPECT_EQ(px.bottom, (40u * ph + wh / 2u) / wh);
    printf("safe area: points %u,%u,%u,%u pixels %u,%u,%u,%u (window %ux%u pt, %ux%u px)\n",
           p.left, p.top, p.right, p.bottom, px.left, px.top, px.right, px.bottom, ww, wh, pw,
           ph);

    /* Back to none: another event, zero insets. */
    ASSERT_TRUE(SDL_SetWindowSafeAreaInsets(sw, 0, 0, 0, 0));
    n = de_platform_pump(ev, 8);
    seen = false;
    for (u32 i = 0; i < n; i++)
        if (ev[i].kind == DE_EV_WINDOW_SAFE_AREA)
            seen = true;
    EXPECT_TRUE(seen);
    p = de_window_safe_area_points(w);
    EXPECT_EQ(p.left + p.top + p.right + p.bottom, 0u);

    /* A stale handle has none. */
    de_window_destroy(w);
    p = de_window_safe_area_points(w);
    EXPECT_EQ(p.left + p.top + p.right + p.bottom, 0u);
}

static de_orientation g_orient = DE_ORIENTATION_UNKNOWN;
static u32 g_orient_calls;
static de_orientation fake_orientation(SDL_Window *win, void *user) {
    (void)win;
    (void)user;
    g_orient_calls++;
    return g_orient;
}

static u32 count_kind(const de_app_event *ev, u32 n, de_app_event_kind kind) {
    u32 c = 0;
    for (u32 i = 0; i < n; i++)
        c += ev[i].kind == kind ? 1u : 0u;
    return c;
}

TEST_F(window, orientation_events_and_lock, plat_fx) {
    (void)f;
    g_orient = DE_ORIENTATION_PORTRAIT;
    de__platform_sdl_set_orientation_hook(fake_orientation, NULL);

    /* Bad bits in the desc are refused. */
    de_window_desc d = {0};
    d.title = "test_window";
    d.width = 320;
    d.height = 240;
    d.display_index = -1;
    d.hidden = true;
    d.orientations = 1u << 7;
    de_window bad = {0};
    EXPECT_EQ(de_window_create(&d, &bad), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();

    d.orientations = DE_ORIENTATIONS_PORTRAIT;
    de_window w = {0};
    ASSERT_EQ(de_window_create(&d, &w), DE_OK);
    drain();
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_PORTRAIT);
    EXPECT_EQ(de_window_orientation(w), DE_ORIENTATION_PORTRAIT);

    /* No change: no event. */
    de_app_event ev[8];
    EXPECT_EQ(de_platform_pump(ev, 8), 0u);

    /* A rotation: the resize comes first, then the orientation event (new in a, old in b). */
    SDL_Window *sw = de__platform_sdl_window_get(w);
    ASSERT_TRUE(sw != NULL);
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    e.window.windowID = SDL_GetWindowID(sw);
    e.window.data1 = 480;
    e.window.data2 = 320;
    ASSERT_TRUE(SDL_PushEvent(&e));
    g_orient = DE_ORIENTATION_LANDSCAPE_LEFT;
    u32 n = de_platform_pump(ev, 8);
    ASSERT_GE(n, 2u);
    EXPECT_EQ(ev[n - 1].kind, DE_EV_WINDOW_ORIENTATION);
    EXPECT_EQ(ev[n - 1].window.id, w.id);
    EXPECT_EQ(ev[n - 1].a, (u32)DE_ORIENTATION_LANDSCAPE_LEFT);
    EXPECT_EQ(ev[n - 1].b, (u32)DE_ORIENTATION_PORTRAIT);
    EXPECT_EQ(count_kind(ev, n, DE_EV_WINDOW_RESIZED), 1u);
    EXPECT_EQ(count_kind(ev, n, DE_EV_WINDOW_ORIENTATION), 1u);
    /* Reported once. */
    EXPECT_EQ(de_platform_pump(ev, 8), 0u);

    /* A full array: the orientation event waits for the next pump. */
    for (int i = 0; i < 2; i++) {
        SDL_zero(e);
        e.type = SDL_EVENT_LOW_MEMORY;
        ASSERT_TRUE(SDL_PushEvent(&e));
    }
    g_orient = DE_ORIENTATION_LANDSCAPE_RIGHT;
    EXPECT_EQ(de_platform_pump(ev, 2), 2u);
    EXPECT_EQ(count_kind(ev, 2, DE_EV_WINDOW_ORIENTATION), 0u);
    n = de_platform_pump(ev, 8);
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_WINDOW_ORIENTATION);
    EXPECT_EQ(ev[0].a, (u32)DE_ORIENTATION_LANDSCAPE_RIGHT);
    EXPECT_EQ(ev[0].b, (u32)DE_ORIENTATION_LANDSCAPE_LEFT);

    /* A pump that takes no events records the change without one. */
    g_orient = DE_ORIENTATION_PORTRAIT;
    EXPECT_EQ(de_platform_pump(NULL, 0), 0u);
    EXPECT_EQ(de_platform_pump(ev, 8), 0u);

    /* Setting the mask: bad bits refused, the old mask kept. */
    EXPECT_EQ(de_window_set_orientations(w, 1u << 9), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_PORTRAIT);
    EXPECT_EQ(de_window_set_orientations(w, DE_ORIENTATIONS_ALL), DE_OK);
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_ALL);

    /* Lock: the mask becomes the current orientation; unlock restores it. */
    EXPECT_FALSE(de_window_orientation_locked(w));
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_OK);
    EXPECT_TRUE(de_window_orientation_locked(w));
    EXPECT_EQ(de_window_get_orientations(w), DE_ORIENTATION_BIT(DE_ORIENTATION_PORTRAIT));
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_OK); /* already locked */
    EXPECT_EQ(de_window_lock_orientation(w, false), DE_OK);
    EXPECT_FALSE(de_window_orientation_locked(w));
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_ALL);
    /* A new mask clears a lock. */
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_OK);
    EXPECT_EQ(de_window_set_orientations(w, DE_ORIENTATIONS_LANDSCAPE), DE_OK);
    EXPECT_FALSE(de_window_orientation_locked(w));
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_LANDSCAPE);
    EXPECT_EQ(de_window_lock_orientation(w, false), DE_OK);
    EXPECT_EQ(de_window_get_orientations(w), (u32)DE_ORIENTATIONS_LANDSCAPE);

    /* No hook on desktop: the orientation is unknown, a lock is unsupported, no events. */
    de__platform_sdl_set_orientation_hook(NULL, NULL);
    EXPECT_EQ(de_window_orientation(w), DE_ORIENTATION_UNKNOWN);
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_ERR_UNSUPPORTED);
    de_error_clear();
    EXPECT_FALSE(de_window_orientation_locked(w));
    n = de_platform_pump(ev, 8); /* portrait -> unknown is reported once */
    EXPECT_EQ(count_kind(ev, n, DE_EV_WINDOW_ORIENTATION), 1u);
    EXPECT_EQ(de_platform_pump(ev, 8), 0u);

    /* Stale handles. */
    de_window_destroy(w);
    EXPECT_EQ(de_window_orientation(w), DE_ORIENTATION_UNKNOWN);
    EXPECT_EQ(de_window_get_orientations(w), 0u);
    EXPECT_EQ(de_window_set_orientations(w, DE_ORIENTATIONS_ALL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_FALSE(de_window_orientation_locked(w));
}

TEST_F(window, home_indicator_and_status_bar, plat_fx) {
    (void)f;
    de_window w = open_hidden(320, 240, false);
    static const de_home_indicator k_modes[] = {DE_HOME_INDICATOR_SHOWN,
                                                DE_HOME_INDICATOR_AUTO_HIDE,
                                                DE_HOME_INDICATOR_DEFER_GESTURES,
                                                DE_HOME_INDICATOR_DEFAULT};
    for (u32 i = 0; i < 4; i++)
        EXPECT_EQ(de_window_set_home_indicator(w, k_modes[i]), DE_OK);
    EXPECT_EQ(de_window_set_home_indicator(w, (de_home_indicator)99), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    /* Desktop: the status bar setting is stored and has no effect. */
    EXPECT_EQ(de_window_set_status_bar(w, true), DE_OK);
    EXPECT_EQ(de_window_set_status_bar(w, false), DE_OK);
    de_window_destroy(w);
    EXPECT_EQ(de_window_set_home_indicator(w, DE_HOME_INDICATOR_SHOWN), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_window_set_status_bar(w, true), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

#else /* DE_HEADLESS */

TEST(window, headless_build_stubs) {
    ASSERT_EQ(de_platform_init(NULL), DE_OK);
    EXPECT_TRUE(de_platform_headless());
    de_window w = {0};
    EXPECT_EQ(de_window_create(NULL, &w), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_window_set_mode(w, DE_WINDOW_WINDOWED), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_display_count(), 0u);
    EXPECT_EQ(de_display_modes(0, NULL, 0), 0u);
    /* DENG-888 stubs. */
    de_window_insets in = de_window_safe_area_points(w);
    EXPECT_EQ(in.left + in.top + in.right + in.bottom, 0u);
    EXPECT_EQ(de_window_orientation(w), DE_ORIENTATION_UNKNOWN);
    EXPECT_EQ(de_window_set_orientations(w, DE_ORIENTATIONS_ALL), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_window_get_orientations(w), 0u);
    EXPECT_EQ(de_window_lock_orientation(w, true), DE_ERR_UNSUPPORTED);
    EXPECT_FALSE(de_window_orientation_locked(w));
    EXPECT_EQ(de_window_set_home_indicator(w, DE_HOME_INDICATOR_SHOWN), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_window_set_status_bar(w, true), DE_ERR_UNSUPPORTED);
    de_error_clear();
    de_app_event ev[2];
    EXPECT_EQ(de_platform_pump(ev, 2), 0u);
    de_platform_shutdown();
}

#endif
