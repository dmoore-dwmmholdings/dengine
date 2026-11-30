/* DENG-1002: the logic of examples/ime_test, which turns the per-frame IME composition and
 * committed text into marked-start, marked-update, marked-cancel and commit events (headless). */
#include "de_test.h"
#include "../../../examples/ime_test/ime_log.h"
#include <string.h>

#define KA "\xE3\x81\x82"             /* U+3042 */
#define KI "\xE3\x81\x84"             /* U+3044 */
#define NIHAO "\xE4\xBD\xA0\xE5\xA5\xBD" /* U+4F60 U+597D */

TEST(ime_log, composition_start_update_and_commit) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    EXPECT_EQ(ime_tracker_step(&t, "", -1, -1, "", 0, ev), 0u);
    ASSERT_EQ(ime_tracker_step(&t, KA, 1, 0, "", 0, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_MARKED_START);
    EXPECT_EQ(ev[0].bytes, 3u);
    EXPECT_EQ(ev[0].codepoints, 1u);
    EXPECT_EQ(ev[0].cursor, 1);
    /* No change, no event. */
    EXPECT_EQ(ime_tracker_step(&t, KA, 1, 0, "", 0, ev), 0u);
    ASSERT_EQ(ime_tracker_step(&t, KA KI, 2, 0, "", 0, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_MARKED_UPDATE);
    EXPECT_EQ(ev[0].codepoints, 2u);
    /* Only the selected clause changed. */
    ASSERT_EQ(ime_tracker_step(&t, KA KI, 0, 2, "", 0, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_MARKED_UPDATE);
    EXPECT_EQ(ev[0].length, 2);
    /* The IME accepts: the composition is gone and the text is committed in one frame. */
    ASSERT_EQ(ime_tracker_step(&t, "", -1, -1, KA KI, 6, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_COMMIT);
    EXPECT_EQ(ev[0].bytes, 6u);
    EXPECT_EQ(ev[0].codepoints, 2u);
    EXPECT_FALSE(t.composing);
    EXPECT_EQ(t.starts, 1u);
    EXPECT_EQ(t.updates, 2u);
    EXPECT_EQ(t.commits, 1u);
    EXPECT_EQ(t.cancels, 0u);
}

TEST(ime_log, escape_during_composition_is_a_cancel_with_the_discarded_text) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    ASSERT_EQ(ime_tracker_step(&t, NIHAO, 2, 0, NULL, 0, ev), 1u);
    ASSERT_EQ(ime_tracker_step(&t, "", -1, -1, NULL, 0, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_MARKED_CANCEL);
    EXPECT_STREQ(ev[0].text, NIHAO);
    EXPECT_EQ(ev[0].codepoints, 2u);
    EXPECT_EQ(t.cancels, 1u);
    /* Nothing more once it has ended. */
    EXPECT_EQ(ime_tracker_step(&t, "", -1, -1, NULL, 0, ev), 0u);
}

TEST(ime_log, plain_typing_is_a_commit_without_marked_text) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    ASSERT_EQ(ime_tracker_step(&t, "", -1, -1, "ab", 2, ev), 1u);
    EXPECT_EQ(ev[0].kind, IME_COMMIT);
    EXPECT_EQ(ev[0].codepoints, 2u);
    EXPECT_EQ(t.starts, 0u);
}

TEST(ime_log, commit_then_new_composition_in_the_same_frame_orders_commit_first) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    ASSERT_EQ(ime_tracker_step(&t, KA, 1, 0, NULL, 0, ev), 1u);
    /* The IME commits the first clause and the next one starts at once. */
    ASSERT_EQ(ime_tracker_step(&t, KI, 1, 0, KA, 3, ev), 2u);
    EXPECT_EQ(ev[0].kind, IME_COMMIT);
    EXPECT_EQ(ev[1].kind, IME_MARKED_UPDATE);
    EXPECT_TRUE(t.composing);
}

TEST(ime_log, long_text_is_cut_on_a_code_point_boundary) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    char big[200];
    size_t used = 0;
    for (int i = 0; i < 30; ++i) {
        size_t n = strlen(KA);
        ASSERT_TRUE(used + n < sizeof big);
        memcpy(big + used, KA, n); /* 90 bytes in all */
        used += n;
    }
    big[used] = '\0';
    ASSERT_EQ(ime_tracker_step(&t, big, 30, 0, NULL, 0, ev), 1u);
    EXPECT_EQ(ev[0].bytes, 90u);
    EXPECT_EQ(ev[0].codepoints, 30u);
    EXPECT_EQ(strlen(ev[0].text) % 3u, 0u);
    EXPECT_TRUE(strlen(ev[0].text) < IME_TEXT_MAX);
    /* The same long composition again is not a change. */
    EXPECT_EQ(ime_tracker_step(&t, big, 30, 0, NULL, 0, ev), 0u);
}

TEST(ime_log, format_lists_code_points_and_the_clause) {
    ime_tracker t = {0};
    ime_event ev[IME_STEP_MAX];
    char line[IME_LINE_MAX];
    ASSERT_EQ(ime_tracker_step(&t, NIHAO, 2, 0, NULL, 0, ev), 1u);
    (void)ime_event_format(&ev[0], line, sizeof line);
    EXPECT_STREQ(line, "marked-start 6B 2cp U+4F60 U+597D cursor=2 sel=0");
    ASSERT_EQ(ime_tracker_step(&t, "", -1, -1, NIHAO, 6, ev), 1u);
    (void)ime_event_format(&ev[0], line, sizeof line);
    EXPECT_STREQ(line, "commit 6B 2cp U+4F60 U+597D");
    /* A small buffer cuts the line and still ends it. */
    char small[8];
    size_t n = ime_event_format(&ev[0], small, sizeof small);
    EXPECT_EQ(n, 7u);
    EXPECT_EQ(small[7], '\0');
}

TEST(ime_log, ring_keeps_the_last_lines_numbered_oldest_first) {
    ime_ring r;
    ime_ring_clear(&r);
    char out[IME_RING_LINES * IME_LINE_MAX];
    EXPECT_EQ(ime_ring_join(&r, out, sizeof out), 0u);
    ime_ring_push(&r, "a");
    ime_ring_push(&r, "b");
    (void)ime_ring_join(&r, out, sizeof out);
    EXPECT_STREQ(out, "#1 a\n#2 b");
    for (int i = 0; i < IME_RING_LINES + 2; ++i)
        ime_ring_push(&r, "x");
    EXPECT_EQ(r.count, (uint32_t)IME_RING_LINES);
    EXPECT_EQ(r.total, (uint32_t)IME_RING_LINES + 4u);
    (void)ime_ring_join(&r, out, sizeof out);
    EXPECT_TRUE(strncmp(out, "#5 x\n#6 x", 9) == 0);
    /* A small buffer is cut and terminated. */
    char small[10];
    EXPECT_EQ(ime_ring_join(&r, small, sizeof small), 9u);
    EXPECT_EQ(small[9], '\0');
}
