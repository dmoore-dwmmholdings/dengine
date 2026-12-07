/*
 * test_startup_trace.c: startup phase marks (src/host/startup_trace.c, DENG-1322).
 */
#include "de_test.h"

#include "host/startup_trace.h"

#include <string.h>

TEST(startup_trace, marks_are_ordered_and_bounded) {
    de__startup_reset();
    EXPECT_EQ(de__startup_mark_count(), 0u);
    de__startup_mark("a");
    de__startup_mark("b");
    EXPECT_EQ(de__startup_mark_count(), 2u);
    EXPECT_STREQ(de__startup_mark_name(0), "a");
    EXPECT_TRUE(de__startup_mark_ns(1) >= de__startup_mark_ns(0));
    EXPECT_STREQ(de__startup_mark_name(7), "");
    EXPECT_EQ(de__startup_mark_ns(7), 0ull);
    for (int i = 0; i < 100; ++i)
        de__startup_mark("x");
    EXPECT_EQ(de__startup_mark_count(), 24u); /* the table is full: later marks are dropped */
}

TEST(startup_trace, report_marks_first_frame_once) {
    de__startup_reset();
    de__startup_report(0.0f); /* no marks yet: nothing to report */
    EXPECT_EQ(de__startup_mark_count(), 0u);
    de__startup_mark("a");
    de__startup_report(1.0f);
    EXPECT_EQ(de__startup_mark_count(), 2u);
    EXPECT_STREQ(de__startup_mark_name(1), "first_frame");
    de__startup_report(1.0f); /* once per process */
    EXPECT_EQ(de__startup_mark_count(), 2u);
    de__startup_reset();
}
