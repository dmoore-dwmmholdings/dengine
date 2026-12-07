/* Tests of the frame pacing statistics (DENG-1321). A fake clock: every timestamp is made up. */
#include "de_test.h"

#include <dengine/de_platform.h>

#include "platform/present_stats.h"

#include <stdlib.h>

#define MS 1000000ull

/* Present times of `frames` frames at `period_ns`, with `hitch_at` (0: none) delayed by `hitch_ns`. */
static u32 make_times(u64 *t, u32 frames, u64 period_ns, u32 hitch_at, u64 hitch_ns) {
    u64 now = 5000 * MS;
    for (u32 i = 0; i < frames; ++i) {
        now += period_ns + (i == hitch_at ? hitch_ns : 0);
        t[i] = now;
    }
    return frames;
}

TEST(present_stats, intervals_and_percentiles) {
    u64 t[1201], iv[1200];
    u32 n = make_times(t, 1201, 8333333ull, 0, 0);
    EXPECT_EQ(de__pace_intervals(t, n, iv), 1200u);
    de__pace_summary s;
    de__pace_summarize(iv, 1200, &s);
    EXPECT_EQ(s.count, 1200u);
    EXPECT_TRUE(s.p95_ms < 8.4);
    EXPECT_TRUE(s.p95_ms > 8.3);
    EXPECT_EQ(s.over_16_7, 0u);
    EXPECT_EQ(de__pace_display_hz(&s), 120u);
    EXPECT_EQ(de__pace_intervals(t, 1, iv), 0u);
}

TEST(present_stats, nearest_rank) {
    u64 v[100];
    for (u32 i = 0; i < 100; ++i)
        v[99 - i] = (u64)(i + 1) * MS; /* unsorted: 1..100 ms */
    de__pace_summary s;
    de__pace_summarize(v, 100, &s);
    EXPECT_EQ((u32)s.p50_ms, 50u);
    EXPECT_EQ((u32)s.p95_ms, 95u);
    EXPECT_EQ((u32)s.p99_ms, 99u);
    EXPECT_EQ((u32)s.max_ms, 100u);
    de__pace_summarize(v, 0, &s);
    EXPECT_EQ(s.count, 0u);
}

TEST(present_stats, verdict_120hz) {
    u64 t[1201], iv[1200], cpu[1200];
    u32 n = make_times(t, 1201, 8333333ull, 600, 10 * MS); /* one 18 ms frame */
    de__pace_intervals(t, n, iv);
    for (u32 i = 0; i < 1200; ++i)
        cpu[i] = 2 * MS;
    de__pace_summary p, c;
    de__pace_summarize(iv, 1200, &p);
    de__pace_summarize(cpu, 1200, &c);
    EXPECT_EQ(p.over_16_7, 1u);
    de__pace_verdict v = de__pace_check(&p, &c, 10000 * MS);
    EXPECT_EQ(v.display_hz, 120u);
    EXPECT_TRUE(v.present_ok); /* one hitch in 10 s is allowed */
    EXPECT_TRUE(v.cpu_ok);
    /* A 10 s sample with 2 hitches fails; so does a slow CPU frame. */
    p.over_16_7 = 2;
    EXPECT_FALSE(de__pace_check(&p, &c, 10000 * MS).present_ok);
    c.p95_ms = 3.0;
    EXPECT_FALSE(de__pace_check(&p, &c, 10000 * MS).cpu_ok);
}

TEST(present_stats, verdict_120hz_tail) {
    /* 6 % of frames at 9 ms: p95 reaches the limit. */
    u64 iv[1000];
    for (u32 i = 0; i < 1000; ++i)
        iv[i] = i % 16 == 0 ? 9 * MS : 8333333ull;
    de__pace_summary p, c = {.count = 1, .p95_ms = 1.0};
    de__pace_summarize(iv, 1000, &p);
    EXPECT_FALSE(de__pace_check(&p, &c, 8000 * MS).present_ok);
}

TEST(present_stats, verdict_60hz) {
    u64 t[601], iv[600];
    u32 n = make_times(t, 601, 16666667ull, 0, 0);
    de__pace_intervals(t, n, iv);
    de__pace_summary p, c = {.count = 1, .p95_ms = 1.0};
    de__pace_summarize(iv, 600, &p);
    de__pace_verdict v = de__pace_check(&p, &c, 10000 * MS);
    EXPECT_EQ(v.display_hz, 60u);
    EXPECT_TRUE(v.present_ok);
    n = make_times(t, 601, 16666667ull, 300, 2 * MS); /* p99 still 16.67; 1 % slow = 18.67 */
    de__pace_intervals(t, n, iv);
    for (u32 i = 0; i < 12; ++i)
        iv[i] = 18 * MS;
    de__pace_summarize(iv, 600, &p);
    EXPECT_FALSE(de__pace_check(&p, &c, 10000 * MS).present_ok);
}

TEST(present_stats, verdict_below_display_rate) {
    /* DENG-1348: a 120 Hz window running at 40 Hz (25 ms intervals) reported display_hz=0. */
    u64 t[401], iv[400];
    u32 n = make_times(t, 401, 25 * MS, 0, 0);
    de__pace_intervals(t, n, iv);
    de__pace_summary p, c = {.count = 1, .p95_ms = 1.0};
    de__pace_summarize(iv, 400, &p);
    EXPECT_EQ(de__pace_check(&p, &c, 10000 * MS).display_hz, 0u); /* inferred: unknown */
    de__pace_verdict v = de__pace_check_hz(&p, &c, 10000 * MS, 120);
    EXPECT_EQ(v.display_hz, 120u);
    EXPECT_EQ(v.paced_hz, 0u);
    EXPECT_FALSE(v.present_ok); /* misses the 120 Hz limits */
    EXPECT_TRUE(v.cpu_ok);
    /* A 120 Hz display paced down to 60 Hz keeps its real rate and the 120 Hz limits. */
    n = make_times(t, 401, 16666667ull, 0, 0);
    de__pace_intervals(t, n, iv);
    de__pace_summarize(iv, 400, &p);
    v = de__pace_check_hz(&p, &c, 10000 * MS, 120);
    EXPECT_EQ(v.display_hz, 120u);
    EXPECT_EQ(v.paced_hz, 60u);
    EXPECT_FALSE(v.present_ok);
    /* A 60 Hz display at 60 Hz passes; a 144 Hz display uses the 120 Hz limits. */
    EXPECT_TRUE(de__pace_check_hz(&p, &c, 10000 * MS, 60).present_ok);
    EXPECT_EQ(de__pace_check_hz(&p, &c, 10000 * MS, 144).display_hz, 144u);
    /* No presents (a backend that records none): no verdict on the interval. */
    de__pace_summary e = {0};
    EXPECT_FALSE(de__pace_check_hz(&e, &c, 0, 120).present_ok);
}

TEST(present_stats, ring) {
    u64 out[8];
    EXPECT_FALSE(de__present_ring_enabled());
    de__present_ring_push(1); /* disabled: dropped */
    de__present_ring_enable(true);
    EXPECT_EQ(de__present_ring_copy(out, 8), 0u);
    for (u64 i = 1; i <= 10; ++i)
        de__present_ring_push(i * 100);
    EXPECT_EQ(de__present_ring_copy(out, 8), 8u); /* the newest 8, oldest first */
    EXPECT_EQ(out[0], 300u);
    EXPECT_EQ(out[7], 1000u);
    for (u64 i = 0; i < DE__PRESENT_RING_CAP + 5; ++i)
        de__present_ring_push(i);
    u64 *big = malloc(DE__PRESENT_RING_CAP * sizeof *big);
    EXPECT_EQ(de__present_ring_copy(big, DE__PRESENT_RING_CAP), DE__PRESENT_RING_CAP);
    EXPECT_EQ(big[0], 5u);
    EXPECT_EQ(big[DE__PRESENT_RING_CAP - 1], (u64)DE__PRESENT_RING_CAP + 4u);
    free(big);
    de__present_ring_enable(false);
    de__present_ring_push(7);
    EXPECT_EQ(de__present_ring_copy(out, 8), 0u);
}
