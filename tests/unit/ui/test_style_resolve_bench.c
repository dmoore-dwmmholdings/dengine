#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include "style_test_util.h"
/* DENG-1406: per-frame style resolve of an unchanged mixed tree (~5k nodes, 200 rules).
 * Opt-in bench: label bench. Prints ms per steady frame. */
TEST_F(ui_style_resolve_bench, steady_mixed_tree_frame, ui_fx) {
    char *sheet = malloc(64 * 1024);
    ASSERT_TRUE(sheet != NULL);
    size_t n = 0;
    static const char *const widgets[] = {"panel", "button", "text", "toggle", "slider"};
    for (u32 i = 0; i < 200; ++i)
        n += (size_t)snprintf(sheet + n, 64 * 1024 - n, "[style.\"%s.c%u\"]\nopacity=0.%u\n",
                              widgets[i % 5], i / 5, 1 + i % 9);
    ASSERT_EQ(style_install(f->ui, sheet), DE_OK);
    free(sheet);
    de_entity root = ui_node(f, (de_entity){0});
    const de_ui_widget_type kinds[] = {DE_UI_WIDGET_PANEL, DE_UI_WIDGET_BUTTON, DE_UI_WIDGET_TEXT,
                                       DE_UI_WIDGET_TOGGLE, DE_UI_WIDGET_SLIDER};
    for (u32 i = 0; i < 5000; ++i) {
        de_entity e = ui_node(f, root);
        DeUiWidgetType *w = de_entity_add(f->world, e, f->ui->style->widget);
        w->type = kinds[i % 5];
        if (i % 3) {
            char cls[16];
            snprintf(cls, sizeof cls, "c%u", (i / 5) % 40);
            ui_node_edit(f, e)->style_class = de_name_from(cls);
        }
    }
    style_step(f, 0);
    style_step(f, 0);
    u64 start = de_time_now_ns();
    for (u32 i = 0; i < 20; ++i)
        style_step(f, 0);
    double ms = (de_time_now_ns() - start) / 20000000.;
    fprintf(stderr, "style resolve steady 5000nodes 200rules %.3f ms/frame, rule visits %u\n", ms,
            de_ui_get_style_stats(f->ui).cascade_rules_visited);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 0u);
}
