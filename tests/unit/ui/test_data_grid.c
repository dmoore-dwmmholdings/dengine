/* DENG-933: the virtualized data grid (PFL-R86.AC1; serves PFL-R19.AC3 bulk edit and PFL-R20.AC2
 * CSV errors by row and column). Headless: synthetic mouse, touch, keyboard and text input. */
#include "ui_test_util.h"
#include "style_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/widgets/widgets_internal.h"
#include "ui/render/draw_list.h"
#include "../input/input_test_util.h"
#include <math.h>
#include <stdio.h>
#define NONE_ROW 0xFFFFFFFFu
#define EXPECT_F32_EQ(a, b) EXPECT_TRUE((a) == (b))
#define EXPECT_NEAR(a, b, eps) EXPECT_TRUE(fabsf((f32)(a) - (f32)(b)) <= (eps))

/* ---------- A source over a table of generated values ---------- */

typedef struct grid_data {
    u32 cell_calls, header_calls, commits, rejects;
    u32 error_row, error_column; /* reported with DE_UI_GRID_CELL_ERROR */
    bool reject;
    u32 last_row, last_column;
    char last_text[64];
} grid_data;
static u32 cell_cb(void *user, u32 row, u32 column, char *text, u32 capacity) {
    grid_data *d = user;
    ++d->cell_calls;
    snprintf(text, capacity, "r%uc%u", row, column);
    return row == d->error_row && column == d->error_column ? DE_UI_GRID_CELL_ERROR : 0;
}
static void header_cb(void *user, u32 column, char *text, u32 capacity) {
    ++((grid_data *)user)->header_calls;
    snprintf(text, capacity, "Col %u", column);
}
static de_result commit_cb(void *user, u32 row, u32 column, de_str text) {
    grid_data *d = user;
    if (d->reject) {
        ++d->rejects;
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "rejected by the test");
    }
    ++d->commits;
    d->last_row = row;
    d->last_column = column;
    size_t n = text.len < sizeof d->last_text - 1 ? text.len : sizeof d->last_text - 1;
    memcpy(d->last_text, text.ptr, n);
    d->last_text[n] = '\0';
    return DE_OK;
}

/* ---------- Fixture: a 400 x 300 grid at scale 1 (28 px header and rows, 3 columns) ---------- */

typedef struct grid_fx {
    ui_fx base;
    de_input *input;
    de_entity grid;
    de_event_reader reader;
    grid_data data;
} grid_fx;
static DeUiDataGrid *grid_edit(grid_fx *f) {
    return de_entity_get(f->base.world, f->grid, f->base.ui->advanced->data_grid);
}
static const de_ui_grid_state *state(grid_fx *f) {
    return de_entity_get_const(f->base.world, f->grid, f->base.ui->advanced->grid_state);
}
static void grid_fx_init(grid_fx *f, u32 rows) {
    ui_fx_setup(&f->base);
    f->base.ui->desc.reference_height = 400;
    de_ui_set_viewport(f->base.ui, 400, 400, (de_window_insets){0});
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    f->base.ui->desc.input = f->input;
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->grid = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->grid);
    n->width = (de_ui_len){DE_UI_PX, 400};
    n->height = (de_ui_len){DE_UI_PX, 300};
    DeUiDataGrid *g = de_entity_add(f->base.world, f->grid, f->base.ui->advanced->data_grid);
    ASSERT_TRUE(g);
    g->row_count = rows;
    g->column_count = 3;
    g->column_ids[0] = de_name_from("name");
    g->column_ids[1] = de_name_from("set");
    g->column_ids[2] = de_name_from("qty");
    g->column_flags[0] = DE_UI_GRID_COLUMN_SORTABLE | DE_UI_GRID_COLUMN_EDITABLE;
    g->column_flags[1] = DE_UI_GRID_COLUMN_EDITABLE;
    g->select = DE_UI_GRID_SELECT_ROWS | DE_UI_GRID_SELECT_MULTI;
    f->data = (grid_data){.error_row = NONE_ROW, .error_column = NONE_ROW};
    de_ui_data_grid_source src = {cell_cb, header_cb, commit_cb, &f->data};
    ASSERT_EQ(de_ui_data_grid_set_source(f->base.ui, f->grid, &src), DE_OK);
    ui_frame(&f->base);
    ui_frame(&f->base);
    f->reader = de_event_reader_create(f->base.world, f->base.ui->event);
}
static void grid_fx_setup(grid_fx *f) { grid_fx_init(f, 5000); }
static void grid_fx_teardown(grid_fx *f) {
    ui_fx_teardown(&f->base);
    de_input_destroy(f->input);
}
static void frame(grid_fx *f) {
    input_test_frame(f->input);
    ASSERT_EQ(de_world_run_schedule(f->base.world, DE_SCHEDULE_PRE_UPDATE, INPUT_TEST_DT, 0),
              DE_OK);
    ui_frame(&f->base);
}
/* The centre of cell (visible row, column) and of a header cell. */
static de_vec2 cell_at(grid_fx *f, u32 row, u32 column) {
    de_vec4 b = ui_rect(&f->base, state(f)->body);
    const DeUiScroll *v =
        de_entity_get_const(f->base.world, state(f)->body, f->base.ui->advanced->scroll);
    f32 w = state(f)->widths[0];
    return (de_vec2){b.x + w * ((f32)column + .5f), b.y + 28.f * ((f32)row + .5f) - v->offset.y};
}
static de_vec2 header_at(grid_fx *f, u32 column, f32 u) {
    de_vec4 h = ui_rect(&f->base, state(f)->header);
    f32 w = state(f)->widths[0];
    return (de_vec2){h.x + w * ((f32)column + u), h.y + h.w * .5f};
}
static void mouse_button(grid_fx *f, bool down, de_vec2 p) {
    de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
    event.mouse_button.button = DE_MOUSE_LEFT;
    event.mouse_button.down = down;
    event.mouse_button.x = p.x;
    event.mouse_button.y = p.y;
    event.mouse_button.clicks = 1;
    de__input_inject(f->input, &event);
}
static void click(grid_fx *f, de_vec2 p, de_key mod) {
    if (mod)
        input_test_key(f->input, mod, true);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    mouse_button(f, true, p);
    frame(f);
    mouse_button(f, false, p);
    frame(f);
    if (mod) {
        input_test_key(f->input, mod, false);
        frame(f);
    }
}
static void key(grid_fx *f, de_key k, de_key mod) {
    if (mod)
        input_test_key(f->input, mod, true);
    input_test_key(f->input, k, true);
    frame(f);
    input_test_key(f->input, k, false);
    if (mod)
        input_test_key(f->input, mod, false);
    frame(f);
}
static bool inject(grid_fx *f, de_ui_pointer_kind kind, de_ui_pointer_phase phase, de_vec2 p) {
    de_ui_pointer_input in = {.kind = kind, .phase = phase, .position = p, .pressure = 1};
    return de_ui_pointer_inject(f->base.ui, &in);
}
typedef struct seen {
    u32 select, sort, changed;
    f32 value;
    de_name action;
} seen;
static seen drain(grid_fx *f) {
    seen s = {0};
    const de_ui_event *ev;
    while ((ev = de_event_next(f->base.world, &f->reader))) {
        if (ev->target.bits != f->grid.bits)
            continue;
        if (ev->kind == DE_UI_EV_SELECT)
            ++s.select;
        else if (ev->kind == DE_UI_EV_SORT)
            ++s.sort, s.value = ev->value, s.action = ev->action;
        else if (ev->kind == DE_UI_EV_CHANGED)
            ++s.changed, s.value = ev->value, s.action = ev->action;
    }
    return s;
}
static u32 pooled_rows(grid_fx *f) {
    return (u32)de_entity_children_count(f->base.world, state(f)->body);
}
static bool cell_text_is(grid_fx *f, u32 row, u32 column, const char *want) {
    for (de_entity r = de_entity_children_first(f->base.world, state(f)->body); r.bits;
         r = de_entity_children_next(f->base.world, r)) {
        const de_ui_grid_row *gr =
            de_entity_get_const(f->base.world, r, f->base.ui->advanced->grid_row);
        if (!gr || !gr->bound || gr->row != row)
            continue;
        for (de_entity c = de_entity_children_first(f->base.world, r); c.bits;
             c = de_entity_children_next(f->base.world, c)) {
            const de_ui_grid_part *p =
                de_entity_get_const(f->base.world, c, f->base.ui->advanced->grid_part);
            const DeUiText *t = de_entity_get_const(f->base.world, c, f->base.ui->ids.text);
            if (p && t && p->kind == DE_UI__GRID_CELL && p->column == column)
                return strcmp(t->text, want) == 0;
        }
    }
    return false;
}
static const de_ui_grid_part *cell_part(grid_fx *f, u32 row, u32 column) {
    for (de_entity r = de_entity_children_first(f->base.world, state(f)->body); r.bits;
         r = de_entity_children_next(f->base.world, r)) {
        const de_ui_grid_row *gr =
            de_entity_get_const(f->base.world, r, f->base.ui->advanced->grid_row);
        if (!gr || !gr->bound || gr->row != row)
            continue;
        for (de_entity c = de_entity_children_first(f->base.world, r); c.bits;
             c = de_entity_children_next(f->base.world, c)) {
            const de_ui_grid_part *p =
                de_entity_get_const(f->base.world, c, f->base.ui->advanced->grid_part);
            if (p && p->kind == DE_UI__GRID_CELL && p->column == column)
                return p;
        }
    }
    return NULL;
}
static void type_into(grid_fx *f, de_entity field, const char *text) {
    de_str now = de_ui_text_input_get(f->base.ui, field);
    de_ui_text_edit sel = {.kind = DE_UI_TEXT_SELECT, .caret = (u32)now.len, .anchor = 0};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, field, &sel));
    de_ui_text_edit rep = {.kind = DE_UI_TEXT_REPLACE, .text = de_str_from_cstr(text)};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, field, &rep));
}
static void scroll_to(grid_fx *f, f32 y) {
    de_ui_scroll_offset(f->base.ui, state(f)->body, (de_vec2){0, y});
    ui_frame(&f->base);
}

/* ---------- Virtualization (PFL-R86.AC1) ---------- */

static void check_virtualized(u32 rows, u32 *calls_per_step) {
    grid_fx fx = {0}, *f = &fx;
    grid_fx_init(f, rows);
    /* 300 - 28 header = 272 px body: 10 visible rows, pooled as at most 12. */
    EXPECT_LE(pooled_rows(f), 12u);
    EXPECT_GE(pooled_rows(f), 10u);
    EXPECT_TRUE(cell_text_is(f, 0, 0, "r0c0"));
    EXPECT_EQ(f->data.header_calls, 3u);
    /* Scroll to the middle, settle, then step one row: only the newly visible row is read. */
    scroll_to(f, 28.f * (f32)(rows / 2));
    ui_frame(&f->base);
    u32 before = f->data.cell_calls;
    scroll_to(f, 28.f * (f32)(rows / 2 + 1));
    *calls_per_step = f->data.cell_calls - before;
    EXPECT_LE(pooled_rows(f), 12u);
    /* Still frames read nothing and allocate nothing. */
    u32 idle = f->data.cell_calls;
    u64 a0 = 0, a1 = 0;
    for (u32 i = 0; i < 4; ++i)
        ui_frame(&f->base);
    for (u32 i = 0; i < DE_MEM_TAG_BUILTIN_COUNT_; ++i)
        a0 += de_mem_stats_for_tag(i).alloc_count;
    for (u32 i = 0; i < 100; ++i)
        ui_frame(&f->base);
    for (u32 i = 0; i < DE_MEM_TAG_BUILTIN_COUNT_; ++i)
        a1 += de_mem_stats_for_tag(i).alloc_count;
    EXPECT_EQ(a1, a0);
    EXPECT_EQ(f->data.cell_calls, idle);
    /* The last row is reachable and bound. */
    scroll_to(f, 28.f * (f32)rows);
    ui_frame(&f->base);
    char want[32];
    snprintf(want, sizeof want, "r%uc1", rows - 1);
    EXPECT_TRUE(cell_text_is(f, rows - 1, 1, want));
    EXPECT_LE(pooled_rows(f), 12u);
    grid_fx_teardown(f);
}
TEST(ui_data_grid, only_visible_rows_are_built_for_5k_and_100k) {
    u32 small = 0, large = 0;
    check_virtualized(5000, &small);
    check_virtualized(100000, &large);
    EXPECT_EQ(small, 3u); /* one row of three cells */
    EXPECT_EQ(large, small);
}
TEST_F(ui_data_grid, header_text_widths_and_invalidate, grid_fx) {
    const de_ui_grid_state *s = state(f);
    EXPECT_F32_EQ(s->widths[0], 130.f); /* (400 - 10 px gutter) / 3 */
    de_entity h = de_entity_children_first(f->base.world, s->header);
    const DeUiText *t = de_entity_get_const(f->base.world, h, f->base.ui->ids.text);
    ASSERT_TRUE(t);
    EXPECT_STREQ(t->text, "Col 0");
    grid_edit(f)->column_widths[2] = 50;
    ui_frame(&f->base);
    ui_frame(&f->base);
    EXPECT_F32_EQ(state(f)->widths[2], 50.f);
    EXPECT_F32_EQ(state(f)->widths[0], 170.f);
    EXPECT_F32_EQ(ui_rect(&f->base, de_entity_children_first(f->base.world, s->header)).z, 170.f);
    u32 before = f->data.cell_calls;
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    ui_frame(&f->base);
    EXPECT_EQ(f->data.cell_calls - before, pooled_rows(f) * 3u);
    /* Fewer columns rebuild the pool. */
    grid_edit(f)->column_count = 2;
    ui_frame(&f->base);
    ui_frame(&f->base);
    EXPECT_EQ(de_entity_children_count(f->base.world, state(f)->header), 2u);
    EXPECT_TRUE(cell_text_is(f, 0, 1, "r0c1"));
    EXPECT_FALSE(cell_text_is(f, 0, 2, "r0c2"));
}

/* ---------- Mouse selection ---------- */

TEST_F(ui_data_grid, click_shift_and_ctrl_select_rows, grid_fx) {
    click(f, cell_at(f, 2, 1), 0);
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, f->grid.bits);
    de_ui_data_grid_cell c;
    ASSERT_TRUE(de_ui_data_grid_cursor(f->base.ui, f->grid, &c));
    EXPECT_EQ(c.row, 2u);
    EXPECT_EQ(c.column, 1u);
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 2));
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 1u);
    EXPECT_GE(drain(f).select, 1u);
    click(f, cell_at(f, 5, 0), DE_KEY_LSHIFT);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 4u); /* 2..5 */
    click(f, cell_at(f, 8, 0), DE_KEY_LCTRL);
    click(f, cell_at(f, 3, 0), DE_KEY_LCTRL);
    de_ui_data_grid_range r[4];
    ASSERT_EQ(de_ui_data_grid_selected_ranges(f->base.ui, f->grid, r, 4), 3u);
    EXPECT_EQ(r[0].first, 2u);
    EXPECT_EQ(r[0].count, 1u);
    EXPECT_EQ(r[1].first, 4u);
    EXPECT_EQ(r[1].count, 2u);
    EXPECT_EQ(r[2].first, 8u);
    /* A plain click on the gutter (scroll bar) does not change the selection. */
    drain(f);
    de_vec4 b = ui_rect(&f->base, state(f)->body);
    click(f, (de_vec2){b.x + b.z - 3, b.y + 5}, 0);
    EXPECT_EQ(drain(f).select, 0u);
}
TEST_F(ui_data_grid, mouse_drag_selects_a_range, grid_fx) {
    de_vec2 a = cell_at(f, 1, 0), b = cell_at(f, 6, 0);
    input_test_mouse_move(f->input, a.x, a.y, 0, 0);
    mouse_button(f, true, a);
    frame(f);
    input_test_mouse_move(f->input, b.x, b.y, 0, b.y - a.y);
    frame(f);
    mouse_button(f, false, b);
    frame(f);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 6u);
    de_ui_data_grid_cell c;
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 6u);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
}

/* ---------- Header: sort hooks and column selection ---------- */

TEST_F(ui_data_grid, header_click_sends_sort_and_shows_state, grid_fx) {
    click(f, header_at(f, 0, .5f), 0);
    seen s = drain(f);
    EXPECT_EQ(s.sort, 1u);
    EXPECT_F32_EQ(s.value, 0.f);
    EXPECT_EQ(s.action.hash, de_name_from("name").hash);
    click(f, header_at(f, 1, .5f), 0); /* not sortable */
    EXPECT_EQ(drain(f).sort, 0u);
    DeUiDataGrid *g = grid_edit(f);
    EXPECT_EQ(de_ui_data_grid_next_sort(g, 0), DE_UI_GRID_SORT_ASCENDING);
    g->sort_column = 0;
    g->sort = DE_UI_GRID_SORT_ASCENDING;
    EXPECT_EQ(de_ui_data_grid_next_sort(g, 0), DE_UI_GRID_SORT_DESCENDING);
    EXPECT_EQ(de_ui_data_grid_next_sort(g, 1), DE_UI_GRID_SORT_ASCENDING);
    ui_frame(&f->base); /* draws the sort mark without error */
}
TEST_F(ui_data_grid, column_selection, grid_fx) {
    grid_edit(f)->select |= DE_UI_GRID_SELECT_COLUMNS;
    ui_frame(&f->base);
    click(f, cell_at(f, 0, 0), 0);
    click(f, header_at(f, 1, .5f), 0);
    EXPECT_TRUE(de_ui_data_grid_column_selected(f->base.ui, f->grid, 1));
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 0u); /* exclusive */
    click(f, header_at(f, 2, .5f), DE_KEY_LSHIFT);
    EXPECT_EQ(de_ui_data_grid_selected_columns(f->base.ui, f->grid), 0x6u);
    click(f, header_at(f, 0, .2f), DE_KEY_LCTRL); /* left part of a sortable column selects */
    EXPECT_EQ(de_ui_data_grid_selected_columns(f->base.ui, f->grid), 0x7u);
    drain(f);
    click(f, header_at(f, 0, .95f), 0); /* the right 24 px sort */
    seen s = drain(f);
    EXPECT_EQ(s.sort, 1u);
    EXPECT_EQ(de_ui_data_grid_selected_columns(f->base.ui, f->grid), 0x7u);
    ASSERT_EQ(de_ui_data_grid_select_columns(f->base.ui, f->grid, 0, 1, DE_UI_GRID_REMOVE), DE_OK);
    EXPECT_EQ(de_ui_data_grid_selected_columns(f->base.ui, f->grid), 0x6u);
}

/* DENG-1355: under RTL the columns run right to left, and the sort zone and its arrow sit at
 * the column's left (end) edge. */
TEST_F(ui_data_grid, rtl_columns_and_sort_zone_mirror, grid_fx) {
    de_ui_set_direction(f->base.ui, DE_UI_DIRECTION_RTL);
    grid_edit(f)->select |= DE_UI_GRID_SELECT_COLUMNS;
    frame(f);
    frame(f);
    EXPECT_TRUE(de_ui_node_is_mirrored(f->base.ui, f->grid));
    de_vec4 h = ui_rect(&f->base, state(f)->header);
    f32 w = state(f)->widths[0];
    drain(f);
    /* Logical u maps to the physical x mirrored inside the header. */
    de_vec2 p = header_at(f, 1, .5f);
    p.x = 2 * h.x + h.z - p.x;
    click(f, p, 0);
    EXPECT_TRUE(de_ui_data_grid_column_selected(f->base.ui, f->grid, 1));
    p = header_at(f, 0, .95f); /* the end 24 px: physically the column's left side */
    p.x = 2 * h.x + h.z - p.x;
    EXPECT_TRUE(p.x > h.x + h.z - w && p.x < h.x + h.z - w + 24);
    click(f, p, 0);
    EXPECT_EQ(drain(f).sort, 1u);
    DeUiDataGrid *g = grid_edit(f);
    g->sort_column = 0;
    g->sort = DE_UI_GRID_SORT_ASCENDING;
    frame(f);
    /* The arrow's bars are centred 12 px in from the column's left edge. */
    const struct de_ui_render *r = f->base.ui->render;
    bool near_left = false;
    for (u32 i = 0; i < r->build.count; ++i) {
        de_vec4 q = r->build.commands[i].gpu.rect;
        f32 cx = q.x + q.z * .5f;
        if (q.w < 4 && q.z < 14 && q.y >= h.y && q.y < h.y + h.w &&
            fabsf(cx - (h.x + h.z - w + 12)) < 1)
            near_left = true;
    }
    EXPECT_TRUE(near_left);
}

/* ---------- Keyboard ---------- */

TEST_F(ui_data_grid, keyboard_moves_cursor_and_extends, grid_fx) {
    click(f, cell_at(f, 0, 0), 0);
    frame(f);
    key(f, DE_KEY_DOWN, 0);
    key(f, DE_KEY_DOWN, 0);
    key(f, DE_KEY_RIGHT, 0);
    de_ui_data_grid_cell c;
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 2u);
    EXPECT_EQ(c.column, 1u);
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, f->grid.bits); /* arrows did not move focus */
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 2));
    key(f, DE_KEY_DOWN, DE_KEY_LSHIFT);
    key(f, DE_KEY_DOWN, DE_KEY_LSHIFT);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 3u); /* 2..4 */
    key(f, DE_KEY_PAGEDOWN, 0);
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 13u); /* 4 + a page of 9 rows */
    EXPECT_TRUE(cell_text_is(f, 13, 0, "r13c0")); /* scrolled into view */
    key(f, DE_KEY_END, DE_KEY_LCTRL);
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 4999u);
    EXPECT_TRUE(cell_text_is(f, 4999, 0, "r4999c0"));
    key(f, DE_KEY_HOME, DE_KEY_LCTRL);
    key(f, DE_KEY_END, 0);
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 0u);
    EXPECT_EQ(c.column, 2u);
    key(f, DE_KEY_A, DE_KEY_LCTRL);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 5000u);
    key(f, DE_KEY_SPACE, 0); /* toggle row 0 off */
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 4999u);
    EXPECT_GE(drain(f).select, 1u);
}

/* ---------- Editing ---------- */

static de_entity editor(grid_fx *f) {
    const de_ui_grid_state *s = state(f);
    return s->edit_live ? s->editor : (de_entity){0};
}
TEST_F(ui_data_grid, return_edits_and_commits, grid_fx) {
    click(f, cell_at(f, 3, 1), 0);
    frame(f);
    key(f, DE_KEY_RETURN, 0);
    de_ui_data_grid_cell c;
    ASSERT_TRUE(de_ui_data_grid_editing(f->base.ui, f->grid, &c));
    EXPECT_EQ(c.row, 3u);
    EXPECT_EQ(c.column, 1u);
    de_entity ed = editor(f);
    ASSERT_TRUE(ed.bits);
    de_str seed = de_ui_text_input_get(f->base.ui, ed);
    EXPECT_TRUE(seed.len == 4 && !memcmp(seed.ptr, "r3c1", 4));
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, ed.bits);
    type_into(f, ed, "Alpha");
    frame(f);
    key(f, DE_KEY_RETURN, 0);
    EXPECT_EQ(f->data.commits, 1u);
    EXPECT_STREQ(f->data.last_text, "Alpha");
    EXPECT_EQ(f->data.last_row, 3u);
    EXPECT_EQ(f->data.last_column, 1u);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, f->grid.bits);
    seen s = drain(f);
    EXPECT_EQ(s.changed, 1u);
    EXPECT_F32_EQ(s.value, 3.f);
    EXPECT_EQ(s.action.hash, de_name_from("set").hash);
    /* The grid takes keys again after the edit. */
    frame(f);
    key(f, DE_KEY_DOWN, 0);
    de_ui_data_grid_cursor(f->base.ui, f->grid, &c);
    EXPECT_EQ(c.row, 4u);
}
/* DENG-965: a typed printable character opens the editor on the cursor cell, replacing its text. */
TEST_F(ui_data_grid, typing_opens_the_editor_with_the_typed_text, grid_fx) {
    click(f, cell_at(f, 2, 1), 0);
    frame(f);
    input_test_text(f->input, "Q");
    frame(f);
    frame(f);
    de_ui_data_grid_cell c;
    ASSERT_TRUE(de_ui_data_grid_editing(f->base.ui, f->grid, &c));
    EXPECT_EQ(c.row, 2u);
    EXPECT_EQ(c.column, 1u);
    de_entity ed = editor(f);
    ASSERT_TRUE(ed.bits);
    de_str now = de_ui_text_input_get(f->base.ui, ed);
    EXPECT_TRUE(now.len == 1 && now.ptr[0] == 'Q');
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, ed.bits);
    type_into(f, ed, "Qux");
    frame(f);
    key(f, DE_KEY_RETURN, 0);
    EXPECT_EQ(f->data.commits, 1u);
    EXPECT_STREQ(f->data.last_text, "Qux");
    EXPECT_EQ(f->data.last_row, 2u);
    EXPECT_EQ(f->data.last_column, 1u);
}
TEST_F(ui_data_grid, typing_does_not_edit_read_only_or_uneditable_or_shortcut_keys, grid_fx) {
    /* Column 2 is not editable. */
    click(f, cell_at(f, 1, 2), 0);
    frame(f);
    input_test_text(f->input, "x");
    frame(f);
    frame(f);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    /* A read-only grid ignores typing. */
    click(f, cell_at(f, 1, 0), 0);
    grid_edit(f)->read_only = true;
    frame(f);
    input_test_text(f->input, "x");
    frame(f);
    frame(f);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    grid_edit(f)->read_only = false;
    /* Space is the selection key and a Ctrl chord is a shortcut: neither opens the editor. */
    input_test_text(f->input, " ");
    frame(f);
    frame(f);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    input_test_key(f->input, DE_KEY_LCTRL, true);
    input_test_text(f->input, "c");
    frame(f);
    input_test_key(f->input, DE_KEY_LCTRL, false);
    frame(f);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
}
/* DENG-967: the grid colours come from the data_grid classes in default_style.toml. */
TEST_F(ui_data_grid, default_style_sets_every_grid_class_and_a_sheet_overrides_it, grid_fx) {
    de_ui *ui = f->base.ui;
    const char *classes[] = {"ui_grid_header", "ui_grid_cell",  "ui_grid_selected",
                             "ui_grid_cursor", "ui_grid_error", "ui_grid_editor"};
    for (u32 i = 0; i < 6; ++i) {
        de_vec4 bg = {9, 9, 9, 9}, line = {9, 9, 9, 9};
        EXPECT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, classes[i], &bg, &line,
                                              NULL));
        EXPECT_TRUE(bg.x != 9.f || line.x != 9.f); /* the built-in sheet set one of them */
    }
    de_vec4 cursor = {0}, untouched = {5, 5, 5, 5};
    ASSERT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_cursor", &untouched,
                                          &cursor, NULL));
    EXPECT_F32_EQ(untouched.x, 5.f); /* background not set by the cursor class */
    EXPECT_TRUE(cursor.w > .9f);
    ASSERT_EQ(style_install(ui, "[style.\"data_grid.ui_grid_cursor\"]\nborder_color = \"#ff0000\"\n"),
              DE_OK);
    ASSERT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_cursor", NULL,
                                          &cursor, NULL));
    EXPECT_F32_EQ(cursor.x, 1.f);
    EXPECT_F32_EQ(cursor.y, 0.f);
    /* A class the sheet does not set leaves the caller's fallback. */
    EXPECT_FALSE(de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_error", &untouched,
                                           NULL, NULL));
    EXPECT_F32_EQ(untouched.x, 5.f);
    ui_frame(&f->base); /* the grid still draws from the sheet */
}
TEST_F(ui_data_grid, rejected_commit_keeps_editor_and_escape_cancels, grid_fx) {
    f->data.reject = true;
    ASSERT_EQ(de_ui_data_grid_begin_edit(f->base.ui, f->grid, (de_ui_data_grid_cell){1, 0}), DE_OK);
    frame(f);
    frame(f);
    de_entity ed = editor(f);
    ASSERT_TRUE(ed.bits);
    type_into(f, ed, "bad");
    frame(f);
    key(f, DE_KEY_RETURN, 0);
    EXPECT_EQ(f->data.rejects, 1u);
    EXPECT_TRUE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    EXPECT_TRUE(state(f)->edit_error);
    EXPECT_EQ(editor(f).bits, ed.bits);
    key(f, DE_KEY_ESCAPE, 0);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    EXPECT_EQ(f->data.rejects, 1u); /* Escape does not commit */
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, f->grid.bits);
    EXPECT_FALSE(de_entity_alive(f->base.world, ed));
    EXPECT_EQ(drain(f).changed, 0u);
}
TEST_F(ui_data_grid, double_click_edits_on_release, grid_fx) {
    de_vec2 p = cell_at(f, 4, 0);
    click(f, p, 0);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    click(f, p, 0);
    frame(f);
    de_ui_data_grid_cell c;
    ASSERT_TRUE(de_ui_data_grid_editing(f->base.ui, f->grid, &c));
    EXPECT_EQ(c.row, 4u);
    de_entity ed = editor(f);
    ASSERT_TRUE(ed.bits);
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, ed.bits);
    /* Clicking another cell commits the open edit (the blur path). */
    type_into(f, ed, "Beta");
    frame(f);
    click(f, cell_at(f, 7, 2), 0);
    EXPECT_EQ(f->data.commits, 1u);
    EXPECT_STREQ(f->data.last_text, "Beta");
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
}
/* DENG-1350: moving focus with code (de_ui_set_focus) commits the open cell edit like a click. */
TEST_F(ui_data_grid, set_focus_elsewhere_commits_the_open_edit, grid_fx) {
    de_ui *ui = f->base.ui;
    de_entity other = ui_node(&f->base, de_entity_parent(f->base.world, f->grid));
    de_entity_add(f->base.world, other, ui->widgets->focusable);
    frame(f);
    ASSERT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){2, 0}), DE_OK);
    frame(f);
    frame(f);
    ASSERT_TRUE(editor(f).bits);
    type_into(f, editor(f), "Delta");
    de_ui_set_focus(ui, other);
    frame(f);
    frame(f);
    EXPECT_EQ(f->data.commits, 1u);
    EXPECT_STREQ(f->data.last_text, "Delta");
    EXPECT_EQ(f->data.last_row, 2u);
    EXPECT_FALSE(de_ui_data_grid_editing(ui, f->grid, NULL));
    EXPECT_EQ(de_ui_focused(ui).bits, other.bits);
    /* With no input device the text input never sees the blur; the grid still does. */
    ASSERT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){3, 1}), DE_OK);
    frame(f);
    frame(f);
    ASSERT_TRUE(editor(f).bits);
    type_into(f, editor(f), "Eps");
    de_input *saved = ui->desc.input;
    ui->desc.input = NULL;
    de_ui_set_focus(ui, DE_ENTITY_NULL);
    ui_frame(&f->base);
    ui_frame(&f->base);
    ui->desc.input = saved;
    EXPECT_EQ(f->data.commits, 2u);
    EXPECT_STREQ(f->data.last_text, "Eps");
    EXPECT_FALSE(de_ui_data_grid_editing(ui, f->grid, NULL));
}
/* DENG-1350: a column title loc id with no translation falls back to the header text. */
TEST_F(ui_data_grid, untranslated_title_falls_back_to_header_text, grid_fx) {
    de_ui *ui = f->base.ui;
    de_text_system *text = NULL;
    ASSERT_EQ(de_text_create(NULL, NULL, &text), DE_OK);
    ui->desc.text = text;
    grid_edit(f)->column_titles[0] = de_name_from("grid.missing_title");
    de_ui_data_grid_invalidate(ui, f->grid);
    frame(f);
    frame(f);
    de_entity h = de_entity_children_first(f->base.world, state(f)->header);
    const DeUiText *t = de_entity_get_const(f->base.world, h, ui->ids.text);
    ASSERT_TRUE(t);
    EXPECT_FALSE(t->loc_id.hash);
    de_str shown = de_ui__text_content(ui, t);
    EXPECT_TRUE(de_str_eq(shown, DE_STR("Col 0")));
    ui->desc.text = NULL;
    de_text_destroy(text);
}
TEST_F(ui_data_grid, edit_rules_and_scroll_away_commits, grid_fx) {
    de_ui *ui = f->base.ui;
    EXPECT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){0, 2}),
              DE_ERR_UNSUPPORTED);
    de_error_clear();
    EXPECT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){5000, 0}),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    grid_edit(f)->read_only = true;
    EXPECT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){0, 0}),
              DE_ERR_UNSUPPORTED);
    de_error_clear();
    grid_edit(f)->read_only = false;
    ASSERT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){0, 0}), DE_OK);
    frame(f);
    frame(f);
    ASSERT_TRUE(editor(f).bits);
    type_into(f, editor(f), "Gamma");
    scroll_to(f, 28.f * 200);
    frame(f);
    EXPECT_EQ(f->data.commits, 1u);
    EXPECT_STREQ(f->data.last_text, "Gamma");
    EXPECT_FALSE(de_ui_data_grid_editing(ui, f->grid, NULL));
    /* cancel_edit closes without a commit. */
    ASSERT_EQ(de_ui_data_grid_begin_edit(ui, f->grid, (de_ui_data_grid_cell){205, 1}), DE_OK);
    frame(f);
    frame(f);
    EXPECT_TRUE(editor(f).bits);
    de_ui_data_grid_cancel_edit(ui, f->grid);
    frame(f);
    EXPECT_FALSE(de_ui_data_grid_editing(ui, f->grid, NULL));
    EXPECT_EQ(f->data.commits, 1u);
}

/* ---------- Touch ---------- */

TEST_F(ui_data_grid, touch_tap_selects_and_drag_pans, grid_fx) {
    de_vec2 p = cell_at(f, 2, 0);
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, p));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, p);
    ui_frame(&f->base);
    EXPECT_TRUE(de_ui_data_grid_row_selected(f->base.ui, f->grid, 2));
    /* A drag pans the body and selects nothing new. */
    de_vec2 q = cell_at(f, 8, 0), r = {q.x, q.y - 140};
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, q));
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, r));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, r);
    ui_frame(&f->base);
    ui_frame(&f->base);
    const DeUiScroll *v =
        de_entity_get_const(f->base.world, state(f)->body, f->base.ui->advanced->scroll);
    EXPECT_F32_EQ(v->offset.y, 140.f);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 1u);
    EXPECT_TRUE(cell_text_is(f, 5, 0, "r5c0"));
    /* touch_toggle: taps add and remove rows. */
    grid_edit(f)->touch_toggle = true;
    ui_frame(&f->base);
    de_vec2 t = cell_at(f, 7, 1);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, t);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, t);
    ui_frame(&f->base);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 2u);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, t);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, t);
    ui_frame(&f->base);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 1u);
    EXPECT_FALSE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
    /* A cancelled touch does nothing. */
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, t);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_CANCEL, t);
    ui_frame(&f->base);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 1u);
    /* Without touch_toggle a double tap edits. */
    grid_edit(f)->touch_toggle = false;
    ui_frame(&f->base);
    for (u32 i = 0; i < 2; ++i) {
        inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, t);
        inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, t);
        ui_frame(&f->base);
    }
    ui_frame(&f->base);
    EXPECT_TRUE(de_ui_data_grid_editing(f->base.ui, f->grid, NULL));
}

/* ---------- Error flags and selection limits ---------- */

TEST_F(ui_data_grid, cell_error_flag_by_row_and_column, grid_fx) {
    f->data.error_row = 3;
    f->data.error_column = 2;
    de_ui_data_grid_invalidate(f->base.ui, f->grid);
    ui_frame(&f->base);
    const de_ui_grid_part *p = cell_part(f, 3, 2);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->flags, (u32)DE_UI_GRID_CELL_ERROR);
    p = cell_part(f, 3, 1);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->flags, 0u);
}
TEST_F(ui_data_grid, range_limit_and_api_edges, grid_fx) {
    de_ui *ui = f->base.ui;
    for (u32 i = 0; i < DE_UI_GRID_RANGE_MAX; ++i)
        ASSERT_EQ(de_ui_data_grid_select_rows(ui, f->grid, i * 2, 1, DE_UI_GRID_ADD), DE_OK);
    EXPECT_EQ(de_ui_data_grid_selected_ranges(ui, f->grid, NULL, 0), DE_UI_GRID_RANGE_MAX);
    EXPECT_EQ(de_ui_data_grid_select_rows(ui, f->grid, 1000, 1, DE_UI_GRID_ADD),
              DE_ERR_OUT_OF_MEMORY);
    de_error_clear();
    EXPECT_EQ(de_ui_data_grid_selected_row_count(ui, f->grid), DE_UI_GRID_RANGE_MAX);
    /* Filling a gap merges two ranges; toggling splits one. */
    ASSERT_EQ(de_ui_data_grid_select_rows(ui, f->grid, 1, 1, DE_UI_GRID_ADD), DE_OK);
    EXPECT_EQ(de_ui_data_grid_selected_ranges(ui, f->grid, NULL, 0), DE_UI_GRID_RANGE_MAX - 1);
    ASSERT_EQ(de_ui_data_grid_select_rows(ui, f->grid, 10, 100, DE_UI_GRID_SET), DE_OK);
    ASSERT_EQ(de_ui_data_grid_select_rows(ui, f->grid, 50, 1, DE_UI_GRID_TOGGLE), DE_OK);
    EXPECT_EQ(de_ui_data_grid_selected_ranges(ui, f->grid, NULL, 0), 2u);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(ui, f->grid), 99u);
    ASSERT_EQ(de_ui_data_grid_select_rows(ui, f->grid, 4990, 100, DE_UI_GRID_SET), DE_OK);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(ui, f->grid), 10u); /* clamped */
    /* Shrinking row_count trims the selection and the cursor. */
    ASSERT_EQ(de_ui_data_grid_set_cursor(ui, f->grid, (de_ui_data_grid_cell){4995, 9}), DE_OK);
    grid_edit(f)->row_count = 4993;
    ui_frame(&f->base);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(ui, f->grid), 3u);
    de_ui_data_grid_cell c;
    de_ui_data_grid_cursor(ui, f->grid, &c);
    EXPECT_EQ(c.row, 4992u);
    EXPECT_EQ(c.column, 2u);
    de_ui_data_grid_clear_selection(ui, f->grid);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(ui, f->grid), 0u);
    /* Not a grid. */
    de_entity other = ui_node(&f->base, (de_entity){0});
    EXPECT_EQ(de_ui_data_grid_set_source(ui, other, NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_FALSE(de_ui_data_grid_cursor(ui, other, &c));
    EXPECT_FALSE(de_ui_data_grid_row_selected(ui, other, 0));
    /* No rows. */
    grid_edit(f)->row_count = 0;
    ui_frame(&f->base);
    EXPECT_FALSE(de_ui_data_grid_cursor(ui, f->grid, &c));
    EXPECT_EQ(pooled_rows(f), 0u);
}

/* ---------- Horizontal scroll (DENG-963, PFL-R19.AC3) ---------- */

/* Eight 120 px columns (960 px) in the 400 px grid: the body shows 390 px beside its scrollbar. */
static void wide(grid_fx *f) {
    DeUiDataGrid *g = grid_edit(f);
    g->column_count = 8;
    for (u32 i = 0; i < 8; ++i) {
        g->column_ids[i] = de_name_from(i ? "wide" : "name");
        g->column_widths[i] = 120;
    }
    frame(f);
    frame(f);
    frame(f);
}
#define WIDE_MAX (960.f - 390.f)
static de_vec4 part_rect(grid_fx *f, de_entity parent, u32 kind, u32 column) {
    for (de_entity c = de_entity_children_first(f->base.world, parent); c.bits;
         c = de_entity_children_next(f->base.world, c)) {
        const de_ui_grid_part *p =
            de_entity_get_const(f->base.world, c, f->base.ui->advanced->grid_part);
        if (p && p->kind == kind && p->column == column)
            return ui_rect(&f->base, c);
    }
    return (de_vec4){0};
}
/* The bound row with the lowest index (row 0 until the body scrolls down). */
static de_entity first_row(grid_fx *f) {
    de_entity best = {0};
    u32 best_row = UINT32_MAX;
    for (de_entity r = de_entity_children_first(f->base.world, state(f)->body); r.bits;
         r = de_entity_children_next(f->base.world, r)) {
        const de_ui_grid_row *gr =
            de_entity_get_const(f->base.world, r, f->base.ui->advanced->grid_row);
        if (gr && gr->bound && gr->row < best_row) {
            best = r;
            best_row = gr->row;
        }
    }
    return best;
}
/* Header cell and first-row cell of `column` start at the same x. */
static void expect_aligned(grid_fx *f, u32 column, f32 x) {
    de_vec4 h = part_rect(f, state(f)->header, DE_UI__GRID_HEADER_CELL, column);
    de_vec4 c = part_rect(f, first_row(f), DE_UI__GRID_CELL, column);
    EXPECT_NEAR(h.x, x, .5f);
    EXPECT_NEAR(c.x, x, .5f);
    EXPECT_NEAR(h.z, c.z, .5f);
}
static void wheel(grid_fx *f, de_vec2 at, f32 dx, f32 dy, bool shift) {
    input_test_mouse_move(f->input, at.x, at.y, 0, 0);
    if (shift)
        input_test_key(f->input, DE_KEY_LSHIFT, true);
    /* The wheel event carries the pointer position, as a platform wheel event does. */
    de__input_event event = input_test_event(DE_RAW_MOUSE_WHEEL);
    event.mouse_wheel.x = at.x;
    event.mouse_wheel.y = at.y;
    event.mouse_wheel.dx = dx;
    event.mouse_wheel.dy = dy;
    de__input_inject(f->input, &event);
    frame(f);
    if (shift)
        input_test_key(f->input, DE_KEY_LSHIFT, false);
    frame(f);
}
static f32 body_y(grid_fx *f) {
    const DeUiScroll *scroll =
        de_entity_get_const(f->base.world, state(f)->body, f->base.ui->advanced->scroll);
    return scroll->offset.y;
}

TEST_F(ui_data_grid, fitting_columns_add_no_horizontal_scroll, grid_fx) {
    EXPECT_FALSE(state(f)->hscroll);
    EXPECT_EQ(state(f)->hbar.bits, 0u);
    const DeUiNode *h = de_entity_get_const(f->base.world, state(f)->header, f->base.ui->ids.node);
    EXPECT_EQ((u32)h->padding[3].unit, (u32)DE_UI_AUTO);
    const DeUiNode *r = de_entity_get_const(f->base.world, first_row(f), f->base.ui->ids.node);
    EXPECT_FALSE(r->clip);
    /* Auto columns share the body width: 3 x 130 = 390. */
    EXPECT_F32_EQ(state(f)->widths[0], 130.f);
    wheel(f, cell_at(f, 1, 1), -3, 0, false);
    EXPECT_F32_EQ(state(f)->scroll_x, 0.f);
}

TEST_F(ui_data_grid, wide_columns_scroll_header_and_body_together, grid_fx) {
    wide(f);
    ASSERT_TRUE(state(f)->hscroll);
    de_vec4 b = ui_rect(&f->base, state(f)->body), bar = ui_rect(&f->base, state(f)->hbar);
    EXPECT_NEAR(bar.w, 10.f, .5f);
    EXPECT_NEAR(bar.y, b.y + b.w, .5f);
    const DeUiNode *r = de_entity_get_const(f->base.world, first_row(f), f->base.ui->ids.node);
    EXPECT_TRUE(r->clip);
    expect_aligned(f, 0, b.x);
    /* A horizontal wheel delta. */
    de_vec2 at = {b.x + 100, b.y + 50};
    wheel(f, at, -2, 0, false);
    EXPECT_F32_EQ(state(f)->scroll_x, 80.f);
    expect_aligned(f, 0, b.x - 80);
    expect_aligned(f, 3, b.x - 80 + 360);
    /* Shift turns the vertical wheel sideways; the body does not scroll down. */
    wheel(f, at, 0, -1, true);
    EXPECT_F32_EQ(state(f)->scroll_x, 120.f);
    EXPECT_F32_EQ(body_y(f), 0.f);
    expect_aligned(f, 1, b.x);
    /* Over the header too, and clamped at the end. */
    de_vec4 h = ui_rect(&f->base, state(f)->header);
    wheel(f, (de_vec2){h.x + 50, h.y + 5}, -100, 0, false);
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX);
    expect_aligned(f, 7, b.x + 390 - 120);
    /* A plain wheel still scrolls the rows. */
    wheel(f, at, 0, -1, false);
    EXPECT_TRUE(body_y(f) >= 40.f); /* 40 px plus the wheel's inertia */
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX);
    /* Hit tests follow the scroll: a click selects the column drawn under the pointer. */
    de_vec4 c6 = part_rect(f, first_row(f), DE_UI__GRID_CELL, 6);
    click(f, (de_vec2){c6.x + 10, at.y}, 0);
    de_ui_data_grid_cell cur;
    ASSERT_TRUE(de_ui_data_grid_cursor(f->base.ui, f->grid, &cur));
    EXPECT_EQ(cur.column, 6u);
    /* Narrow the columns again: the scroll resets and the bar hides. */
    for (u32 i = 0; i < 8; ++i)
        grid_edit(f)->column_widths[i] = 40;
    frame(f);
    frame(f);
    EXPECT_FALSE(state(f)->hscroll);
    EXPECT_F32_EQ(state(f)->scroll_x, 0.f);
    EXPECT_F32_EQ(ui_rect(&f->base, state(f)->hbar).z, 0.f);
    r = de_entity_get_const(f->base.world, first_row(f), f->base.ui->ids.node);
    EXPECT_FALSE(r->clip);
    expect_aligned(f, 0, b.x);
}

TEST_F(ui_data_grid, scrollbar_thumb_drags_and_track_pages, grid_fx) {
    wide(f);
    de_vec4 bar = ui_rect(&f->base, state(f)->hbar);
    f32 track = bar.z - 10, size = track * 390.f / 960.f, travel = track - size;
    /* The track right of the thumb pages one view. */
    click(f, (de_vec2){bar.x + track - 4, bar.y + 5}, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, 390.f);
    click(f, (de_vec2){bar.x + 4, bar.y + 5}, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, 0.f);
    /* Dragging the thumb by half its travel scrolls half way. */
    de_vec2 p = {bar.x + size * .5f, bar.y + 5}, q = {p.x + travel * .5f, p.y};
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    mouse_button(f, true, p);
    frame(f);
    input_test_mouse_move(f->input, q.x, q.y, q.x - p.x, 0);
    frame(f);
    mouse_button(f, false, q);
    frame(f);
    EXPECT_NEAR(state(f)->scroll_x, WIDE_MAX * .5f, 1.f);
    /* The draw list has a thumb quad where the thumb is. */
    f32 pos = state(f)->scroll_x / WIDE_MAX * travel;
    const struct de_ui_render *r = f->base.ui->render;
    bool thumb = false;
    for (u32 i = 0; i < r->build.count; ++i) {
        de_vec4 g = r->build.commands[i].gpu.rect;
        if (fabsf(g.y - bar.y) < .5f && fabsf(g.x - (bar.x + pos)) < 1 && fabsf(g.z - size) < 1)
            thumb = true;
    }
    EXPECT_TRUE(thumb);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 0u);
}

TEST_F(ui_data_grid, keyboard_cursor_scrolls_its_column_into_view, grid_fx) {
    wide(f);
    click(f, cell_at(f, 0, 0), 0);
    for (u32 i = 0; i < 3; ++i)
        key(f, DE_KEY_RIGHT, 0);
    /* Column 3 ends at 480: it scrolls just far enough to show it. */
    EXPECT_F32_EQ(state(f)->scroll_x, 480.f - 390.f);
    key(f, DE_KEY_END, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX);
    key(f, DE_KEY_LEFT, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX); /* column 6 is already in view */
    key(f, DE_KEY_HOME, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, 0.f);
}

TEST_F(ui_data_grid, touch_drag_pans_both_axes, grid_fx) {
    wide(f);
    de_vec4 b = ui_rect(&f->base, state(f)->body);
    de_vec2 p = {b.x + 300, b.y + 200}, q = {p.x - 150, p.y - 56};
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, p));
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, q));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, q);
    ui_frame(&f->base);
    ui_frame(&f->base);
    EXPECT_F32_EQ(state(f)->scroll_x, 150.f);
    EXPECT_F32_EQ(body_y(f), 56.f);
    EXPECT_EQ(de_ui_data_grid_selected_row_count(f->base.ui, f->grid), 0u);
    expect_aligned(f, 0, b.x - 150);
}

/* Under RTL the first column is at the right; a larger scroll shows columns further left. */
TEST_F(ui_data_grid, rtl_horizontal_scroll_mirrors, grid_fx) {
    de_ui_set_direction(f->base.ui, DE_UI_DIRECTION_RTL);
    wide(f);
    ASSERT_TRUE(state(f)->hscroll);
    de_vec4 b = ui_rect(&f->base, state(f)->body), h = ui_rect(&f->base, state(f)->header);
    de_vec4 c0 = part_rect(f, first_row(f), DE_UI__GRID_CELL, 0);
    EXPECT_NEAR(c0.x + c0.z, b.x + b.z, .5f);
    /* A wheel delta to the left (dx > 0) moves the content right. */
    de_vec2 at = {b.x + 200, b.y + 50};
    wheel(f, at, 3, 0, false);
    EXPECT_F32_EQ(state(f)->scroll_x, 120.f);
    c0 = part_rect(f, first_row(f), DE_UI__GRID_CELL, 0);
    de_vec4 h0 = part_rect(f, state(f)->header, DE_UI__GRID_HEADER_CELL, 0);
    EXPECT_NEAR(c0.x + c0.z, b.x + b.z + 120, .5f);
    EXPECT_NEAR(h0.x + h0.z, h.x + h.z + 120, .5f);
    /* The thumb sits at the right end at 0 and moves left. */
    de_vec4 bar = ui_rect(&f->base, state(f)->hbar);
    f32 track = bar.z - 10, size = track * 390.f / 960.f, travel = track - size;
    f32 thumb_x = bar.x + bar.z - 120.f / WIDE_MAX * travel - size;
    const struct de_ui_render *r = f->base.ui->render;
    bool thumb = false;
    for (u32 i = 0; i < r->build.count; ++i) {
        de_vec4 g = r->build.commands[i].gpu.rect;
        if (fabsf(g.y - bar.y) < .5f && fabsf(g.x - thumb_x) < 1 && fabsf(g.z - size) < 1)
            thumb = true;
    }
    EXPECT_TRUE(thumb);
    /* Hit test: click column 2 where it is drawn. */
    de_vec4 c2 = part_rect(f, first_row(f), DE_UI__GRID_CELL, 2);
    click(f, (de_vec2){c2.x + 10, c2.y + 10}, 0);
    de_ui_data_grid_cell cur;
    ASSERT_TRUE(de_ui_data_grid_cursor(f->base.ui, f->grid, &cur));
    EXPECT_EQ(cur.column, 2u);
    /* Keyboard: End reveals the last column at the left edge, beside the scrollbar. */
    key(f, DE_KEY_END, 0);
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX);
    de_vec4 c7 = part_rect(f, first_row(f), DE_UI__GRID_CELL, 7);
    EXPECT_NEAR(c7.x, b.x + 10, .5f);
    /* A touch drag to the left shows the start again. */
    de_vec2 p = {b.x + 200, b.y + 200}, q = {p.x - 400, p.y};
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, p);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, q);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, q);
    ui_frame(&f->base);
    EXPECT_F32_EQ(state(f)->scroll_x, WIDE_MAX - 400);
}
