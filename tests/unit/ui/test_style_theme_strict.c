#include "style_theme_bench.h"

TEST_F(ui_style_strict, theme_2000_node_strict_budget, ui_fx) {
    u32 restyled = 0;
    double ms = style_theme_bench_run(f, &restyled);
    ASSERT_TRUE(ms >= 0.0);
    EXPECT_EQ(restyled, 2000u);
    EXPECT_TRUE(ms <= STYLE_THEME_BENCH_STRICT_BUDGET_MS);
}
