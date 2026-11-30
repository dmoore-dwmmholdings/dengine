#include "shape_cache_bench.h"

TEST_F(shape_cache_strict, performance_budget_strict, runtime_fx) {
    u64 cold = 0, hit = 0;
    ASSERT_TRUE(shape_cache_bench_run(f, &cold, &hit));
    EXPECT_LT(cold, SHAPE_CACHE_STRICT_COLD_NS);
    EXPECT_LT(hit, SHAPE_CACHE_STRICT_HIT_NS);
}
