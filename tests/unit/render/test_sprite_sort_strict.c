#include "de_test.h"
#include "sprite_sort_bench.h"

TEST(sprite_sort_strict, bench_fifty_thousand) {
    double ms = sprite_sort_bench_run();
    ASSERT_TRUE(ms >= 0.0);
    EXPECT_TRUE(ms < SPRITE_SORT_BENCH_STRICT_BUDGET_MS);
}
