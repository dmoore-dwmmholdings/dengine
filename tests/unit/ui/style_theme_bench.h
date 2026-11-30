#ifndef DE_UI_STYLE_THEME_BENCH_H
#define DE_UI_STYLE_THEME_BENCH_H
#include "style_test_util.h"
/* Strict budget for a theme switch over 2000 styled nodes. Enforced only by
 * ui_style_strict (Release/Shipping). The default test uses the loaded budget:
 * an unoptimised Debug build takes ~1.07 ms on the macOS build host. */
#define STYLE_THEME_BENCH_STRICT_BUDGET_MS 1.0
#define STYLE_THEME_BENCH_LOADED_BUDGET_MS 5.0
/* Builds 2000 button nodes, switches theme, returns the switch step time in ms
 * (negative on setup failure). *restyled gets the entities_restyled counter. */
static inline double style_theme_bench_run(ui_fx *f, u32 *restyled) {
    if (style_install(f->ui, "[vars]\nprimary='#000'\n[theme.dark.vars]\nprimary='#fff'\n["
                             "style.button]\nbackground='$primary'") != DE_OK)
        return -1.0;
    de_entity root = ui_node(f, (de_entity){0});
    for (u32 i = 0; i < 2000; ++i)
        (void)style_button(f, root, NULL);
    style_step(f, 0);
    if (de_ui_set_theme(f->ui, "dark") != DE_OK)
        return -1.0;
    u64 start = de_time_now_ns();
    style_step(f, 0);
    double ms = (de_time_now_ns() - start) / 1000000.;
    fprintf(stderr, "theme switch2000nodes %.3fms\n", ms);
    *restyled = de_ui_get_style_stats(f->ui).entities_restyled;
    return ms;
}
#endif
