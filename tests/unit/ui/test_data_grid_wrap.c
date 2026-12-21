/* DENG-1381: DeUiDataGrid.wrap_cells. Cell text wraps and each row is as tall as its tallest cell,
 * while the body stays virtualized. CPU only: layout and hit tests, no renderer. The fixture's
 * viewport is 400x400 at reference height 400 (scale 1). */
#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/widgets/widgets_internal.h"
#include <stdio.h>
#if defined(DE_UI_TEST_FONTS)
#include "../text/runtime_test_util.h"
#define LONG_TEXT "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda"
typedef struct wrap_data {
    u32 cell_calls, commits;
    bool edited; /* DENG-1407: the commit callback made row 4 long */
} wrap_data;
/* Column 0 is long in rows 2, 7, 12 ...; column 1 is long in rows 3, 10, 17 ...; the rest are short. */
static const char *cell_string(u32 row, u32 column, char *buffer, size_t n) {
    if ((column == 0 && row % 5 == 2) || (column == 1 && row % 7 == 3))
        return LONG_TEXT;
    snprintf(buffer, n, "r%u", row);
    return buffer;
}
static u32 cell_cb(void *user, u32 row, u32 column, char *text, u32 capacity) {
    wrap_data *d = user;
    ++d->cell_calls;
    char tmp[32];
    if (d->edited && row == 4 && column == 0) {
        snprintf(text, capacity, "%s", LONG_TEXT);
        return 0;
    }
    snprintf(text, capacity, "%s", cell_string(row, column, tmp, sizeof tmp));
    return 0;
}
static de_result commit_cb(void *user, u32 row, u32 column, de_str text) {
    wrap_data *d = user;
    (void)text;
    ++d->commits;
    d->edited = row == 4 && column == 0;
    return DE_OK;
}
typedef struct wrap_fx {
    ui_fx base;
    runtime_fx fonts;
    de_entity grid;
    wrap_data data;
} wrap_fx;
static DeUiDataGrid *grid_edit(wrap_fx *f) {
    return de_entity_get(f->base.world, f->grid, f->base.ui->advanced->data_grid);
}
static const de_ui_grid_state *state(wrap_fx *f) {
    return de_entity_get_const(f->base.world, f->grid, f->base.ui->advanced->grid_state);
}
static void grid_init(wrap_fx *f, u32 rows, bool wrap) {
    ui_fx_setup(&f->base);
    runtime_fx_setup(&f->fonts);
    f->base.ui->desc.text = f->fonts.t;
    f->base.ui->desc.reference_height = 400;
    de_ui_set_viewport(f->base.ui, 400, 400, (de_window_insets){0});
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->grid = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->grid);
    n->width = (de_ui_len){DE_UI_PX, 400};
    n->height = (de_ui_len){DE_UI_PX, 300};
    DeUiText *t = de_entity_add(f->base.world, f->grid, f->base.ui->ids.text);
    t->style.font = f->fonts.latin;
    t->style.size_px = 12;
    DeUiDataGrid *g = de_entity_add(f->base.world, f->grid, f->base.ui->advanced->data_grid);
    ASSERT_TRUE(g);
    g->row_count = rows;
    g->column_count = 2;
    g->column_ids[0] = de_name_from("a");
    g->column_ids[1] = de_name_from("b");
    g->column_widths[0] = g->column_widths[1] = 120;
    g->select = DE_UI_GRID_SELECT_ROWS;
    g->wrap_cells = wrap;
    de_ui_data_grid_source src = {.cell = cell_cb, .commit = commit_cb, .user = &f->data};
    ASSERT_EQ(de_ui_data_grid_set_source(f->base.ui, f->grid, &src), DE_OK);
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
}
static void wrap_fx_setup(wrap_fx *f) { grid_init(f, 100, true); }
static void wrap_fx_teardown(wrap_fx *f) {
    f->base.ui->desc.text = NULL;
    ui_fx_teardown(&f->base);
    runtime_fx_teardown(&f->fonts);
}
static f32 row_h(wrap_fx *f, u32 row) {
    return de_ui_data_grid_row_height(f->base.ui, f->grid, row);
}
static f32 top_of(wrap_fx *f, u32 row) {
    f32 y = 0;
    for (u32 i = 0; i < row; ++i)
        y += row_h(f, i);
    return y;
}
static f32 scroll_extent(wrap_fx *f) {
    const de_ui_scroll_state *s = de_entity_get_const(
        f->base.world, state(f)->body, f->base.ui->advanced->scroll_state);
    return s->extent.y;
}
static f32 scroll_offset(wrap_fx *f) {
    const DeUiScroll *s =
        de_entity_get_const(f->base.world, state(f)->body, f->base.ui->advanced->scroll);
    return s->offset.y;
}
/* Measure `text` the way the grid does: wrapped at the column width less the cell padding. */
static f32 measured(wrap_fx *f, const char *text, f32 column_width) {
    de_text_style style = {.font = f->fonts.latin, .size_px = 12};
    de_ui_text_metrics m = {0};
    ASSERT_EQ(de_ui_measure_text(f->base.ui,
                                 &(de_ui_text_measure_desc){.utf8 = {text, strlen(text)},
                                                            .style = &style,
                                                            .wrap_width = column_width - 12,
                                                            .scale = 1},
                                 NULL, 0, &m),
              DE_OK);
    return m.size.y;
}
static void tap(wrap_fx *f, de_vec2 p) {
    de_ui_pointer_input in = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_DOWN,
                              .position = p, .pressure = 1};
    EXPECT_TRUE(de_ui_pointer_inject(f->base.ui, &in));
    in.phase = DE_UI_POINTER_UP;
    de_ui_pointer_inject(f->base.ui, &in);
    ui_frame(&f->base);
}
#endif

TEST_F(ui_data_grid_wrap, rows_size_to_their_tallest_cell, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    f32 line = measured(f, "r0", 120);
    /* Rows 0, 1, 4: short text, the minimum height. */
    EXPECT_FLOAT_EQ(row_h(f, 0), 28, .001f);
    EXPECT_FLOAT_EQ(row_h(f, 4), 28, .001f);
    EXPECT_TRUE(line + 8 <= 28);
    /* Row 2 wraps in column 0, row 3 in column 1: each is the wrapped text plus 8 px. */
    f32 tall = measured(f, LONG_TEXT, 120) + 8;
    EXPECT_TRUE(tall > 28 + line);
    EXPECT_FLOAT_EQ(row_h(f, 2), ceilf(tall), .001f);
    EXPECT_FLOAT_EQ(row_h(f, 3), ceilf(tall), .001f);
    /* Out of range. */
    EXPECT_FLOAT_EQ(row_h(f, 100), 0, 0);
    /* The scroll extent is the sum of the row heights, not row_count * 28. */
    EXPECT_FLOAT_EQ(scroll_extent(f), top_of(f, 100), .01f);
    EXPECT_TRUE(scroll_extent(f) > 100 * 28);
    /* Only the visible rows exist: the pool stays small. */
    EXPECT_TRUE(de_entity_children_count(f->base.world, state(f)->body) <= 300 / 28 + 3);
    /* The laid out row nodes carry the measured heights. */
    de_entity body = state(f)->body;
    u32 checked = 0;
    for (de_entity c = de_entity_children_first(f->base.world, body); c.bits;
         c = de_entity_children_next(f->base.world, c)) {
        const de_ui_item_state *item =
            de_entity_get_const(f->base.world, c, f->base.ui->advanced->item);
        if (!item || !item->bound)
            continue;
        EXPECT_FLOAT_EQ(ui_rect(&f->base, c).w, row_h(f, item->index), .6f);
        ++checked;
    }
    EXPECT_TRUE(checked > 0);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_data_grid_wrap, offsets_change_only_with_data_widths_or_wrap_width, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    f32 before = row_h(f, 2), total = scroll_extent(f);
    u32 calls = f->data.cell_calls;
    for (u32 i = 0; i < 5; ++i)
        ui_frame(&f->base);
    /* Idle frames neither read the source for every row nor change the offsets. */
    EXPECT_EQ(f->data.cell_calls, calls);
    EXPECT_FLOAT_EQ(scroll_extent(f), total, 0);
    /* Narrower column: the long text wraps onto more lines. */
    grid_edit(f)->column_widths[0] = 70;
    for (u32 i = 0; i < 2; ++i)
        ui_frame(&f->base);
    EXPECT_TRUE(f->data.cell_calls > calls);
    EXPECT_TRUE(row_h(f, 2) > before);
    EXPECT_FLOAT_EQ(row_h(f, 2), ceilf(measured(f, LONG_TEXT, 70) + 8), .001f);
    EXPECT_FLOAT_EQ(scroll_extent(f), top_of(f, 100), .01f);
    EXPECT_TRUE(scroll_extent(f) > total);
    calls = f->data.cell_calls;
    ui_frame(&f->base);
    EXPECT_EQ(f->data.cell_calls, calls);
    /* Wider column: back to the original height. */
    grid_edit(f)->column_widths[0] = 120;
    for (u32 i = 0; i < 2; ++i)
        ui_frame(&f->base);
    EXPECT_FLOAT_EQ(row_h(f, 2), before, .001f);
    /* invalidate() reads the data again. */
    calls = f->data.cell_calls;
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    ui_frame(&f->base);
    EXPECT_TRUE(f->data.cell_calls >= calls + 100 * 2);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_data_grid_wrap, hit_testing_follows_variable_rows, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    de_vec4 b = ui_rect(&f->base, state(f)->body);
    f32 h2 = row_h(f, 2);
    ASSERT_TRUE(h2 > 56);
    /* A point 28 * 3 + 5 px down is inside the tall row 2, not row 3. */
    tap(f, (de_vec2){b.x + 20, b.y + 28 * 3 + 5});
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 2));
    EXPECT_FALSE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 3));
    /* The first pixel below row 2 is row 3; the last pixel of row 2 is row 2. */
    f32 edge = top_of(f, 3);
    tap(f, (de_vec2){b.x + 20, b.y + edge - .5f});
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 2));
    tap(f, (de_vec2){b.x + 20, b.y + edge + .5f});
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 3));
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 1u);
    /* Past the tall rows: row 5 starts at the sum of the heights above it. */
    ASSERT_TRUE(top_of(f, 5) + 28 < b.w);
    tap(f, (de_vec2){b.x + 20, b.y + top_of(f, 5) + 3});
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 5));
    /* The cursor follows the press. */
    de_ui_data_grid_cell cell;
    ASSERT_TRUE(de_ui_data_grid_cursor(f->base.ui, f->grid, &cell));
    EXPECT_EQ(cell.row, 5u);
    EXPECT_EQ(cell.column, 0u);
    tap(f, (de_vec2){b.x + 130, b.y + top_of(f, 3) + 3});
    ASSERT_TRUE(de_ui_data_grid_cursor(f->base.ui, f->grid, &cell));
    EXPECT_EQ(cell.row, 3u);
    EXPECT_EQ(cell.column, 1u);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_data_grid_wrap, scroll_to_row_and_visible_range, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    f32 view = ui_rect(&f->base, state(f)->body).w;
    ASSERT_TRUE(view > 0);
    ASSERT_EQ(de_ui_data_grid_set_cursor(f->base.ui, f->grid, (de_ui_data_grid_cell){60, 0}),
              DE_OK);
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
    f32 top = top_of(f, 60), bottom = top + row_h(f, 60), offset = scroll_offset(f);
    /* The row is in view, flush with the bottom edge (it was below the view). */
    EXPECT_TRUE(top >= offset - .01f);
    EXPECT_FLOAT_EQ(bottom, offset + view, .01f);
    /* The pooled rows are bound to the rows in view. */
    bool seen = false, first_ok = false;
    for (de_entity c = de_entity_children_first(f->base.world, state(f)->body); c.bits;
         c = de_entity_children_next(f->base.world, c)) {
        const de_ui_item_state *item =
            de_entity_get_const(f->base.world, c, f->base.ui->advanced->item);
        if (!item || !item->bound)
            continue;
        seen |= item->index == 60;
        first_ok |= top_of(f, item->index) <= offset + .01f &&
                    top_of(f, item->index) + row_h(f, item->index) >= offset - .01f;
    }
    EXPECT_TRUE(seen);
    EXPECT_TRUE(first_ok);
    /* Back to the top, and to the last row: the extent ends exactly at the content. */
    ASSERT_EQ(de_ui_data_grid_set_cursor(f->base.ui, f->grid, (de_ui_data_grid_cell){0, 0}),
              DE_OK);
    ui_frame(&f->base);
    EXPECT_FLOAT_EQ(scroll_offset(f), 0, 0);
    ASSERT_EQ(de_ui_data_grid_set_cursor(f->base.ui, f->grid, (de_ui_data_grid_cell){99, 0}),
              DE_OK);
    ui_frame(&f->base);
    EXPECT_FLOAT_EQ(scroll_offset(f), scroll_extent(f) - view, .01f);
    EXPECT_FLOAT_EQ(scroll_extent(f), top_of(f, 100), .01f);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_data_grid_wrap, default_path_is_unchanged, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    grid_edit(f)->wrap_cells = false;
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
    for (u32 r = 0; r < 100; ++r)
        EXPECT_FLOAT_EQ(row_h(f, r), 28, 0);
    EXPECT_FLOAT_EQ(scroll_extent(f), 100 * 28, 0);
    const de_ui_list_state *ls =
        de_entity_get_const(f->base.world, state(f)->body, f->base.ui->advanced->list_state);
    ASSERT_TRUE(ls);
    EXPECT_TRUE(ls->tops == NULL);
    /* Hit testing is plain 28 px arithmetic. */
    de_vec4 b = ui_rect(&f->base, state(f)->body);
    tap(f, (de_vec2){b.x + 20, b.y + 28 * 3 + 5});
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 3));
    /* Only the visible cells are read, not every row. */
    u32 calls = f->data.cell_calls;
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    ui_frame(&f->base);
    EXPECT_TRUE(f->data.cell_calls - calls < 40 * 2);
    /* A custom row_height is honoured. */
    grid_edit(f)->row_height = 40;
    ui_frame(&f->base);
    EXPECT_FLOAT_EQ(row_h(f, 7), 40, 0);
    EXPECT_FLOAT_EQ(scroll_extent(f), 100 * 40, 0);
    /* Switching wrap on and off again restores fixed rows. */
    grid_edit(f)->wrap_cells = true;
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
    EXPECT_TRUE(scroll_extent(f) > 100 * 40);
    grid_edit(f)->wrap_cells = false;
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
    EXPECT_FLOAT_EQ(scroll_extent(f), 100 * 40, 0);
#else
    SKIP("font cooker disabled");
#endif
}

/* DENG-1407: a large wrapped grid measures lazily. */
static void make_big_rows(wrap_fx *f, u32 rows) {
    grid_edit(f)->row_count = rows;
    grid_edit(f)->column_flags[0] = DE_UI_GRID_COLUMN_EDITABLE;
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    f->data.cell_calls = 0;
    for (u32 i = 0; i < 3; ++i)
        ui_frame(&f->base);
}
static void make_big(wrap_fx *f) { make_big_rows(f, 10000); }
static u32 bound_rows(wrap_fx *f, u32 *lowest, u32 *highest) {
    u32 count = 0;
    *lowest = 0xFFFFFFFFu, *highest = 0;
    for (de_entity c = de_entity_children_first(f->base.world, state(f)->body); c.bits;
         c = de_entity_children_next(f->base.world, c)) {
        const de_ui_item_state *item =
            de_entity_get_const(f->base.world, c, f->base.ui->advanced->item);
        if (!item || !item->bound)
            continue;
        if (item->index < *lowest)
            *lowest = item->index;
        if (item->index > *highest)
            *highest = item->index;
        EXPECT_FLOAT_EQ(ui_rect(&f->base, c).w, row_h(f, item->index), .6f);
        ++count;
    }
    return count;
}
TEST_F(ui_data_grid_wrap, large_grid_measures_lazily_and_stays_correct, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    make_big(f);
    /* The first layout read the window, not 10,000 rows x 2 columns. */
    EXPECT_TRUE(f->data.cell_calls < 400);
    u32 lo, hi;
    EXPECT_TRUE(bound_rows(f, &lo, &hi) > 0);
    /* Heights match a full measurement, for measured rows and for rows far away. */
    f32 tall = ceilf(measured(f, LONG_TEXT, 120) + 8);
    EXPECT_FLOAT_EQ(row_h(f, 2), tall, .001f);
    EXPECT_FLOAT_EQ(row_h(f, 7), tall, .001f);
    EXPECT_FLOAT_EQ(row_h(f, 5003), 28, .001f);
    EXPECT_FLOAT_EQ(row_h(f, 7002), tall, .001f);
    EXPECT_FLOAT_EQ(row_h(f, 10000), 0, 0);
    /* The extent never drops below the minimum-height content. */
    f32 extent = scroll_extent(f);
    EXPECT_TRUE(extent >= 10000 * 28);
    /* Jump far down: the rows in view are measured, the row at the top does not move, and the
     * extent only grows while more rows are measured. */
    ASSERT_EQ(de_ui_data_grid_set_cursor(f->base.ui, f->grid, (de_ui_data_grid_cell){6000, 0}),
              DE_OK);
    for (u32 i = 0; i < 4; ++i)
        ui_frame(&f->base);
    EXPECT_TRUE(bound_rows(f, &lo, &hi) > 0);
    EXPECT_TRUE(lo <= 6000 && hi >= 6000);
    EXPECT_TRUE(scroll_extent(f) >= extent);
    EXPECT_TRUE(f->data.cell_calls < 2000);
    /* The measured rows keep their heights when the view moves away and back. */
    f32 h6000 = row_h(f, 6002);
    EXPECT_FLOAT_EQ(h6000, tall, .001f);
    /* Back at the end, the offset ends flush with the last row. */
    ASSERT_EQ(de_ui_data_grid_set_cursor(f->base.ui, f->grid, (de_ui_data_grid_cell){9999, 0}),
              DE_OK);
    for (u32 i = 0; i < 4; ++i)
        ui_frame(&f->base);
    f32 view = ui_rect(&f->base, state(f)->body).w;
    EXPECT_FLOAT_EQ(scroll_offset(f), scroll_extent(f) - view, .5f);
    EXPECT_TRUE(bound_rows(f, &lo, &hi) > 0);
    EXPECT_EQ(hi, 9999u);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_data_grid_wrap, editing_one_row_remeasures_only_that_row, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    make_big(f);
    f32 before = row_h(f, 4), total = scroll_extent(f);
    EXPECT_FLOAT_EQ(before, 28, .001f);
    de_entity other = ui_node(&f->base, de_entity_parent(f->base.world, f->grid));
    de_entity_add(f->base.world, other, f->base.ui->widgets->focusable);
    ui_frame(&f->base);
    ASSERT_EQ(de_ui_data_grid_begin_edit(f->base.ui, f->grid, (de_ui_data_grid_cell){4, 0}),
              DE_OK);
    for (u32 i = 0; i < 2; ++i)
        ui_frame(&f->base);
    de_entity ed = state(f)->editor;
    ASSERT_TRUE(ed.bits);
    de_ui_text_edit sel = {.kind = DE_UI_TEXT_SELECT, .caret = 2, .anchor = 0};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, ed, &sel));
    de_ui_text_edit rep = {.kind = DE_UI_TEXT_REPLACE, .text = de_str_from_cstr("changed")};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, ed, &rep));
    ui_frame(&f->base);
    u32 calls = f->data.cell_calls;
    de_ui_set_focus(f->base.ui, other); /* blur commits the edit */
    ui_frame(&f->base);
    ui_frame(&f->base);
    ASSERT_EQ(f->data.commits, 1u);
    /* Row 4 grew; the visible rows were read again (about a screenful), not 10,000 rows. */
    EXPECT_TRUE(row_h(f, 4) > before);
    EXPECT_FLOAT_EQ(row_h(f, 4), ceilf(measured(f, LONG_TEXT, 120) + 8), .001f);
    EXPECT_TRUE(scroll_extent(f) > total);
    EXPECT_TRUE(f->data.cell_calls - calls < 300);
    /* Count the reads of one more frame after set_source-free idling: none. */
    calls = f->data.cell_calls;
    ui_frame(&f->base);
    EXPECT_EQ(f->data.cell_calls, calls);
    /* invalidate() re-measures the window, not the table. */
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    ui_frame(&f->base);
    EXPECT_TRUE(f->data.cell_calls - calls < 300);
    /* A width change re-measures the window only. */
    calls = f->data.cell_calls;
    grid_edit(f)->column_widths[0] = 90;
    ui_frame(&f->base);
    EXPECT_TRUE(f->data.cell_calls - calls < 300);
    EXPECT_FLOAT_EQ(row_h(f, 2), ceilf(measured(f, LONG_TEXT, 90) + 8), .001f);
#else
    SKIP("font cooker disabled");
#endif
}

/* DENG-1407 bench: frame time of a 50,000-row wrapped grid while its width changes every frame
 * (a window resize or a column drag). Before the fix every frame measured all 100,000 cells. */
TEST_F(ui_data_grid_wrap, resize_frame_time_50k_wrapped_rows, wrap_fx) {
#if defined(DE_UI_TEST_FONTS)
    grid_edit(f)->column_widths[0] = grid_edit(f)->column_widths[1] = 0; /* flexible */
    make_big_rows(f, 50000);
    const u32 frames = 20;
    f64 total = 0, worst = 0;
    for (u32 i = 0; i < frames; ++i) {
        ui_node_edit(&f->base, f->grid)->width = (de_ui_len){DE_UI_PX, 300.f + 5.f * (f32)i};
        u64 t0 = de_time_now_ns();
        ui_frame(&f->base);
        f64 ms = (f64)(de_time_now_ns() - t0) / 1e6;
        total += ms;
        if (ms > worst)
            worst = ms;
    }
    printf("wrapped data grid, 50,000 rows x 2 columns, width changes every frame:\n"
           "  mean %.3f ms, max %.3f ms per frame\n", total / frames, worst);
    /* Whole-table measuring took seconds per frame; the window takes a few milliseconds. */
    EXPECT_TRUE(total / frames < 100.0);
#else
    SKIP("font cooker disabled");
#endif
}
