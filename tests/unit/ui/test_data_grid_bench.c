/* DENG-933 opt-in bench (label bench, Release/Shipping only): UI frame time of a data grid that
 * scrolls one row per frame, for 5,000 and 100,000 rows (PFL-R86.AC1 asks 60 fps on an A14; this
 * measures the desktop host, the device timing is a follow-up). Prints mean and max per frame. */
#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include <stdio.h>

static u32 bench_cell(void *user, u32 row, u32 column, char *text, u32 capacity) {
    (void)user;
    snprintf(text, capacity, "Card %u / field %u", row, column);
    return 0;
}

typedef struct bench_result {
    f64 mean_ms, max_ms;
} bench_result;
static bench_result run(u32 rows, u32 frames) {
    ui_fx fx = {0}, *f = &fx;
    ui_fx_setup(f);
    f->ui->desc.reference_height = 1080;
    de_ui_set_viewport(f->ui, 1920, 1080, (de_window_insets){0});
    de_entity root = ui_node(f, (de_entity){0});
    de_entity grid = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, grid);
    n->width = (de_ui_len){DE_UI_PERCENT, 100};
    n->height = (de_ui_len){DE_UI_PX, 1080};
    DeUiDataGrid *g = de_entity_add(f->world, grid, f->ui->advanced->data_grid);
    g->row_count = rows;
    g->column_count = 8;
    g->select = DE_UI_GRID_SELECT_ROWS | DE_UI_GRID_SELECT_MULTI;
    de_ui_data_grid_source src = {.cell = bench_cell};
    de_ui_data_grid_set_source(f->ui, grid, &src);
    (void)de_ui_data_grid_select_rows(f->ui, grid, 0, rows / 2, DE_UI_GRID_SET);
    for (u32 i = 0; i < 4; ++i)
        ui_frame(f);
    const de_ui_grid_state *s = de_entity_get_const(f->world, grid, f->ui->advanced->grid_state);
    de_entity body = s->body;
    bench_result r = {0};
    f64 total = 0;
    for (u32 i = 0; i < frames; ++i) {
        de_ui_scroll_offset(f->ui, body, (de_vec2){0, 28.f * (f32)i * 1.5f});
        u64 t0 = de_time_now_ns();
        ui_frame(f);
        f64 ms = (f64)(de_time_now_ns() - t0) / 1e6;
        total += ms;
        if (ms > r.max_ms)
            r.max_ms = ms;
    }
    r.mean_ms = total / frames;
    ui_fx_teardown(f);
    return r;
}
TEST(ui_data_grid_bench, scroll_frame_time_5k_and_100k) {
    bench_result small = run(5000, 600), large = run(100000, 600);
    printf("data grid 1920x1080, 8 columns, ~1.5 rows scrolled per frame:\n"
           "  5,000 rows:   mean %.3f ms, max %.3f ms\n"
           "  100,000 rows: mean %.3f ms, max %.3f ms\n",
           small.mean_ms, small.max_ms, large.mean_ms, large.max_ms);
    /* A 60 fps frame is 16.7 ms; the UI pass should take a small part of it. */
    EXPECT_TRUE(small.mean_ms < 4.0);
    EXPECT_TRUE(large.mean_ms < 4.0);
    /* Independent of the row count (generous for timer noise). */
    EXPECT_TRUE(large.mean_ms < small.mean_ms * 2 + .25);
}
