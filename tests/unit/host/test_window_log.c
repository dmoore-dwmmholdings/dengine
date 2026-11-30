/* test_window_log.c: the drawable and safe-area log line formatter (DENG-1000). Headless. */
#include "de_test.h"

#include "host/window_log.h"

#include <string.h>

TEST(window_log, iphone_startup) {
    de__window_metrics m = {.pixels_w = 1320,
                            .pixels_h = 2868,
                            .points_w = 440,
                            .points_h = 956,
                            .display_scale = 1.0f,
                            .safe_pixels = {0, 177, 0, 102},
                            .safe_points = {0, 59, 0, 34}};
    char buf[256];
    size_t n = de__window_format_metrics(buf, sizeof buf, &m, "startup");
    EXPECT_STREQ(buf, "window: drawable 1320x2868 px, points 440x956, scale 3.00, display scale "
                      "1.00, safe px l0 t177 r0 b102, safe pt l0 t59 r0 b34 (startup)");
    EXPECT_EQ(n, strlen(buf));
}

TEST(window_log, no_reason_and_no_points) {
    de__window_metrics m = {.pixels_w = 800, .pixels_h = 600};
    char buf[256];
    de__window_format_metrics(buf, sizeof buf, &m, NULL);
    EXPECT_STREQ(buf, "window: drawable 800x600 px, points 0x0, scale 0.00, display scale 0.00, "
                      "safe px l0 t0 r0 b0, safe pt l0 t0 r0 b0");
}

TEST(window_log, truncates_and_terminates) {
    de__window_metrics m = {.pixels_w = 1, .pixels_h = 1, .points_w = 1, .points_h = 1};
    char buf[16];
    size_t n = de__window_format_metrics(buf, sizeof buf, &m, "resize");
    EXPECT_EQ(n, sizeof buf - 1);
    EXPECT_EQ(strlen(buf), sizeof buf - 1);
    EXPECT_EQ(de__window_format_metrics(buf, 0, &m, NULL), (size_t)0);
}

TEST(window_log, stale_window_reads_zero) {
    de__window_metrics m;
    de__window_read_metrics((de_window){0}, &m);
    EXPECT_EQ(m.pixels_w, 0u);
    EXPECT_EQ(m.points_w, 0u);
    EXPECT_EQ(m.safe_pixels.top, 0u);
}
