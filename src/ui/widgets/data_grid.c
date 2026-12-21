/* DeUiDataGrid (DENG-933): a virtualized table for PFL-R86.AC1 (5,000 rows at 60 fps), and for
 * Playfoil bulk edit (PFL-R19.AC3) and CSV errors by row and column (PFL-R20.AC2). The body is a
 * DeUiList, so only the visible rows (plus two) exist; each pooled row owns one cell node per
 * column and reads its text from the app's source only when it is bound to a new row. The grid
 * holds no data and does no sorting. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* strnlen under -std=c11 */
#endif
#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include <math.h>
#include <string.h>
#define DEFAULT_ROW_HEIGHT 28.f
#define GUTTER 10.f
#define CELL_PAD 6.f
/* DENG-1407: a wrapped grid with at most this many rows measures them all (cached per row); a
 * larger one measures the rows near the viewport and estimates the rest. */
#define GRID_EAGER_ROWS 256
#define CELL_VPAD 4.f /* DENG-1381: above and below the text of a wrapping cell */
#define MIN_AUTO_WIDTH 40.f
#define SORT_ZONE 24.f
#define DOUBLE_PRESS .45f
#define PAN_SLOP 8.f
#define NONE 0xFFFFFFFFu
enum { ZONE_NONE, ZONE_HEADER, ZONE_BODY, ZONE_HBAR };
enum { COMMIT_SUBMIT, COMMIT_BLUR, COMMIT_AWAY };

/* ---------- Access ---------- */
static de_ui_grid_state *state_of(de_ui *ui, de_entity e) {
    return de_entity_get(ui->world, e, ui->advanced->grid_state);
}
static const de_ui_grid_state *state_const(const de_ui *ui, de_entity e) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->grid_state.id)
        return NULL;
    return de_entity_get_const(ui->world, e, ui->advanced->grid_state);
}
static const DeUiDataGrid *grid_of(const de_ui *ui, de_entity e) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->data_grid.id)
        return NULL;
    return de_entity_get_const(ui->world, e, ui->advanced->data_grid);
}
static bool live(const de_ui *ui, de_entity e) {
    return grid_of(ui, e) && de_entity_alive(ui->world, e) && state_const(ui, e);
}
/* A grid that has not been prepared yet gets its state now, so API calls work before frame 1. */
static bool ensure(de_ui *ui, de_entity e) {
    if (!grid_of(ui, e) || !de_entity_alive(ui->world, e))
        return false;
    if (!de_entity_has(ui->world, e, ui->advanced->grid_state)) {
        de_ui_grid_state *s = de_entity_add(ui->world, e, ui->advanced->grid_state);
        if (!s)
            return false;
        s->built_columns = NONE;
        s->generation = 1;
    }
    return true;
}
static u32 column_count(const DeUiDataGrid *g) {
    return g->column_count < DE_UI_GRID_COLUMN_MAX ? g->column_count : DE_UI_GRID_COLUMN_MAX;
}
static f32 row_height(const DeUiDataGrid *g) {
    return isfinite(g->row_height) && g->row_height > 0 ? g->row_height : DEFAULT_ROW_HEIGHT;
}
static f32 header_height(const DeUiDataGrid *g) {
    return isfinite(g->header_height) && g->header_height > 0 ? g->header_height : row_height(g);
}
/* ---------- Row offsets (DENG-1381, wrap_cells) ----------
 * rows_y[i] is the top of row i in reference pixels, rows_y[row_count] the content height. It is
 * rebuilt in prepare only when its inputs change. A grid that does not wrap, or has no valid
 * table, uses fixed row_height arithmetic everywhere. */
typedef struct de_ui_grid_tops {
    de_entity owner;
    f32 *values;
    u32 capacity;
    /* DENG-1407: the last known height of each row in reference pixels, and whether it was
     * measured against the current inputs. An invalid height is a stale estimate. */
    f32 *heights;
    u8 *valid;
    u32 hcapacity;
} de_ui_grid_tops;
static bool var_rows(const de_ui_grid_state *s, const DeUiDataGrid *g) {
    return g->wrap_cells && s->rows_valid && s->rows_y && s->rows_count == g->row_count &&
           g->row_count;
}
/* Top of `row` and its height in physical pixels. */
static f32 row_top_px(const de_ui *ui, const de_ui_grid_state *s, const DeUiDataGrid *g, u32 row) {
    return var_rows(s, g) ? s->rows_y[row] * ui->scale : (f32)row * (row_height(g) * ui->scale);
}
static f32 row_px(const de_ui *ui, const de_ui_grid_state *s, const DeUiDataGrid *g, u32 row) {
    return var_rows(s, g) ? (s->rows_y[row + 1] - s->rows_y[row]) * ui->scale
                          : row_height(g) * ui->scale;
}
/* The row that contains reference offset `f` (>= 0, < rows_y[rows]): the largest i with
 * rows_y[i] <= f. */
static u32 row_for_offset(const f32 *y, u32 rows, f32 f) {
    u32 lo = 0, hi = rows;
    while (hi - lo > 1) {
        u32 mid = lo + (hi - lo) / 2;
        if (y[mid] <= f)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}
static de_ui_grid_tops *tops_slot(de_ui *ui, de_entity e, bool create) {
    de_ui_advanced *a = ui->advanced;
    for (u32 i = 0; i < a->grid_tops_count; ++i)
        if (a->grid_tops[i].owner.bits == e.bits)
            return &a->grid_tops[i];
    if (!create)
        return NULL;
    if (a->grid_tops_count == a->grid_tops_capacity) {
        u32 cap = a->grid_tops_capacity ? a->grid_tops_capacity * 2 : 4;
        de_ui_grid_tops *grown = DE_ALLOC(ui->alloc, (u64)cap * sizeof *grown,
                                          _Alignof(de_ui_grid_tops), DE_MEM_UI);
        if (!grown)
            return NULL;
        if (a->grid_tops_count)
            memcpy(grown, a->grid_tops, (size_t)a->grid_tops_count * sizeof *grown);
        if (a->grid_tops)
            DE_FREE(ui->alloc, a->grid_tops, (u64)a->grid_tops_capacity * sizeof *grown);
        a->grid_tops = (struct de_ui_grid_tops *)grown;
        a->grid_tops_capacity = cap;
    }
    de_ui_grid_tops *t = &a->grid_tops[a->grid_tops_count++];
    *t = (de_ui_grid_tops){.owner = e};
    return t;
}
static void tops_release(de_ui *ui, u32 index) {
    de_ui_advanced *a = ui->advanced;
    de_ui_grid_tops *t = &a->grid_tops[index];
    if (t->values)
        DE_FREE(ui->alloc, t->values, (u64)t->capacity * sizeof(f32));
    if (t->heights)
        DE_FREE(ui->alloc, t->heights, (u64)t->hcapacity * sizeof(f32));
    if (t->valid)
        DE_FREE(ui->alloc, t->valid, (u64)t->hcapacity);
    *t = a->grid_tops[--a->grid_tops_count];
}
void de_ui__grid_free_tops(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    while (a->grid_tops_count)
        tops_release(ui, a->grid_tops_count - 1);
    if (a->grid_tops)
        DE_FREE(ui->alloc, a->grid_tops, (u64)a->grid_tops_capacity * sizeof(de_ui_grid_tops));
    a->grid_tops = NULL;
    a->grid_tops_capacity = 0;
}
/* Buffers of grids that no longer exist are freed here, on the next prepare of any grid. */
static void tops_sweep(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    for (u32 i = a->grid_tops_count; i-- > 0;)
        if (!de_entity_alive(ui->world, a->grid_tops[i].owner))
            tops_release(ui, i);
}
static bool inside(de_vec4 r, de_vec2 p) {
    return r.z > 0 && r.w > 0 && p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}
static de_vec4 rect_of(de_ui *ui, de_entity e) {
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    return n ? n->computed_rect : (de_vec4){0};
}
static f32 scroll_y(de_ui *ui, de_entity body) {
    const DeUiScroll *v = de_entity_get_const(ui->world, body, ui->advanced->scroll);
    return v ? v->offset.y : 0;
}
static void modifiers(de_ui *ui, bool *shift, bool *ctrl) {
    de_input *in = ui->desc.input;
    *shift = in && (de_key_down(in, DE_KEY_LSHIFT) || de_key_down(in, DE_KEY_RSHIFT));
    *ctrl = in && (de_key_down(in, DE_KEY_LCTRL) || de_key_down(in, DE_KEY_RCTRL) ||
                   de_key_down(in, DE_KEY_LGUI) || de_key_down(in, DE_KEY_RGUI));
}
static void notify_select(de_ui *ui, de_entity e) {
    const de_ui_grid_state *s = state_const(ui, e);
    de_ui__widget_event(ui, DE_UI_EV_SELECT, e, (de_name){0}, s ? (f32)s->cursor_row : 0);
}

/* ---------- Row ranges: sorted, disjoint, never adjacent ---------- */
typedef struct grid_ranges {
    de_ui_data_grid_range r[DE_UI_GRID_RANGE_MAX];
    u32 n;
} grid_ranges;
static bool push(grid_ranges *o, u64 lo, u64 hi) {
    if (hi <= lo)
        return true;
    if (o->n) {
        de_ui_data_grid_range *last = &o->r[o->n - 1];
        u64 end = (u64)last->first + last->count;
        if (lo <= end) {
            if (hi > end)
                last->count = (u32)(hi - last->first);
            return true;
        }
    }
    if (o->n >= DE_UI_GRID_RANGE_MAX)
        return false;
    o->r[o->n++] = (de_ui_data_grid_range){(u32)lo, (u32)(hi - lo)};
    return true;
}
static bool merge(const grid_ranges *a, const grid_ranges *b, grid_ranges *o) {
    u32 i = 0, j = 0;
    o->n = 0;
    while (i < a->n || j < b->n) {
        const de_ui_data_grid_range *next =
            j >= b->n || (i < a->n && a->r[i].first <= b->r[j].first) ? &a->r[i++] : &b->r[j++];
        if (!push(o, next->first, (u64)next->first + next->count))
            return false;
    }
    return true;
}
static bool subtract(const grid_ranges *a, u64 lo, u64 hi, grid_ranges *o) {
    o->n = 0;
    for (u32 i = 0; i < a->n; ++i) {
        u64 first = a->r[i].first, end = first + a->r[i].count;
        if (end <= lo || first >= hi) {
            if (!push(o, first, end))
                return false;
            continue;
        }
        if (!push(o, first, lo > first ? lo : first) || !push(o, hi < end ? hi : end, end))
            return false;
    }
    return true;
}
/* The parts of [lo, hi) that `a` does not cover. */
static bool gaps(const grid_ranges *a, u64 lo, u64 hi, grid_ranges *o) {
    o->n = 0;
    u64 at = lo;
    for (u32 i = 0; i < a->n && at < hi; ++i) {
        u64 first = a->r[i].first, end = first + a->r[i].count;
        if (end <= at)
            continue;
        if (first > at && !push(o, at, first < hi ? first : hi))
            return false;
        if (end > at)
            at = end;
    }
    return at < hi ? push(o, at, hi) : true;
}
static bool range_op(const grid_ranges *cur, u64 lo, u64 hi, de_ui_grid_select_op op,
                     grid_ranges *out) {
    grid_ranges x = {0}, t = {0};
    switch (op) {
    case DE_UI_GRID_SET:
        out->n = 0;
        return push(out, lo, hi);
    case DE_UI_GRID_ADD:
        return push(&x, lo, hi) && merge(cur, &x, out);
    case DE_UI_GRID_REMOVE:
        return subtract(cur, lo, hi, out);
    case DE_UI_GRID_TOGGLE:
        return subtract(cur, lo, hi, &t) && gaps(cur, lo, hi, &x) && merge(&t, &x, out);
    }
    return false;
}
static bool ranges_contain(const de_ui_grid_state *s, u32 row) {
    u32 lo = 0, hi = s->range_count < DE_UI_GRID_RANGE_MAX ? s->range_count : 0;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        const de_ui_data_grid_range *r = &s->ranges[mid];
        if (row < r->first)
            hi = mid;
        else if ((u64)row >= (u64)r->first + r->count)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}
/* Apply `op` to the row selection. `base` (optional) replaces the current selection as input. */
static de_result rows_op(de_ui *ui, de_entity e, u64 lo, u64 hi, de_ui_grid_select_op op,
                         const grid_ranges *base, bool *changed) {
    const DeUiDataGrid *g = grid_of(ui, e);
    de_ui_grid_state *s = state_of(ui, e);
    u64 rows = g->row_count;
    hi = hi < rows ? hi : rows;
    lo = lo < hi ? lo : hi;
    grid_ranges cur, out = {0};
    if (base)
        cur = *base;
    else {
        cur.n = s->range_count;
        memcpy(cur.r, s->ranges, sizeof cur.r[0] * cur.n);
    }
    if (!range_op(&cur, lo, hi, op, &out))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY,
                       "data grid selection needs more than DE_UI_GRID_RANGE_MAX ranges");
    bool differs = out.n != s->range_count || s->columns_selected ||
                   (out.n && memcmp(out.r, s->ranges, sizeof out.r[0] * out.n));
    if (differs) {
        memcpy(s->ranges, out.r, sizeof out.r[0] * out.n);
        s->range_count = out.n;
        s->columns_selected = 0;
    }
    if (changed)
        *changed |= differs;
    return DE_OK;
}
static bool columns_op(de_ui *ui, de_entity e, u64 lo, u64 hi, de_ui_grid_select_op op) {
    const DeUiDataGrid *g = grid_of(ui, e);
    de_ui_grid_state *s = state_of(ui, e);
    u64 n = column_count(g);
    hi = hi < n ? hi : n;
    u32 mask = 0;
    for (u64 i = lo; i < hi; ++i)
        mask |= 1u << i;
    u32 cur = s->columns_selected, next = cur;
    switch (op) {
    case DE_UI_GRID_SET: next = mask; break;
    case DE_UI_GRID_ADD: next = cur | mask; break;
    case DE_UI_GRID_REMOVE: next = cur & ~mask; break;
    case DE_UI_GRID_TOGGLE: next = cur ^ mask; break;
    }
    bool differs = next != cur || s->range_count;
    s->columns_selected = next;
    s->range_count = 0;
    return differs;
}

/* ---------- Horizontal scroll (DENG-963) ----------
 * When the columns are wider than the body, the grid owns a horizontal offset. The header and every
 * row shift their cells by a negative start padding, so the header and the body move together, and
 * rows clip their cells. Under RTL the layout mirrors that padding with the row, so a larger offset
 * shows columns further left. A grid whose columns fit keeps the layout it had before. */
static f32 columns_px(const de_ui_grid_state *s, u32 n, f32 scale) {
    f32 w = 0;
    for (u32 i = 0; i < n; ++i)
        w += s->widths[i];
    return w * scale;
}
/* The width the cells show in: the body without its vertical scrollbar. */
static f32 view_px(de_ui *ui, const de_ui_grid_state *s) {
    return fmaxf(0, rect_of(ui, s->body).z - GUTTER * ui->scale);
}
static f32 max_scroll_x(de_ui *ui, de_entity e) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    if (!s || !g || !(ui->scale > 0) || !(rect_of(ui, s->body).z > 0))
        return 0;
    f32 over = columns_px(s, column_count(g), ui->scale) - view_px(ui, s);
    return over > .5f ? over : 0;
}
static void set_scroll_x(de_ui *ui, de_entity e, f32 x) {
    f32 max = max_scroll_x(ui, e);
    x = isfinite(x) ? fmaxf(0, fminf(x, max)) : 0;
    const de_ui_grid_state *s = state_const(ui, e);
    if (s && s->scroll_x != x)
        state_of(ui, e)->scroll_x = x;
}
static f32 dir_sign(de_ui *ui, de_entity e) {
    return de_ui_node_is_mirrored(ui, e) ? -1.f : 1.f;
}
/* Start padding `shift` (reference pixels, 0 = none) and clip on a header or row node. */
static void shift_node(de_ui *ui, de_entity c, f32 shift, bool clip, bool set_clip) {
    const DeUiNode *n = de_entity_get_const(ui->world, c, ui->ids.node);
    if (!n)
        return;
    const de_ui_len pad = n->padding[3];
    bool same = shift != 0 ? pad.unit == DE_UI_PX && pad.value == shift
                           : pad.unit == DE_UI_AUTO || (pad.unit == DE_UI_PX && pad.value == 0);
    if (same && (!set_clip || n->clip == clip))
        return;
    DeUiNode *w = de_entity_get(ui->world, c, ui->ids.node);
    if (!same)
        w->padding[3] = shift != 0 ? (de_ui_len){DE_UI_PX, shift} : (de_ui_len){DE_UI_AUTO, 0};
    if (set_clip)
        w->clip = clip;
}
static void apply_hscroll(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    f32 max = max_scroll_x(ui, e);
    const bool active = max > 0;
    const de_ui_grid_state *s = state_const(ui, e);
    if (!active && !s->hscroll)
        return; /* never overflowed, or already reset */
    set_scroll_x(ui, e, s->scroll_x);
    s = state_const(ui, e);
    if (active && !de_entity_alive(ui->world, s->hbar)) {
        de_entity bar = de_ui__advanced_node(ui, e, 0, GUTTER);
        if (bar.bits) {
            ((DeUiNode *)de_entity_get(ui->world, bar, ui->ids.node))->width =
                (de_ui_len){DE_UI_PERCENT, 100};
            de_ui_grid_part *p = de_entity_add(ui->world, bar, a->grid_part);
            if (p)
                *p = (de_ui_grid_part){.owner = e, .kind = DE_UI__GRID_HBAR};
            state_of(ui, e)->hbar = bar;
        }
        s = state_const(ui, e);
    }
    const de_entity header = s->header, body = s->body, hbar = s->hbar;
    const f32 shift = active && ui->scale > 0 ? -s->scroll_x / ui->scale : 0;
    shift_node(ui, header, shift, true, false);
    for (de_entity c = de_entity_children_first(ui->world, body); c.bits;
         c = de_entity_children_next(ui->world, c))
        if (de_entity_has(ui->world, c, a->grid_row))
            shift_node(ui, c, shift, active, true);
    const DeUiNode *bn = de_entity_get_const(ui->world, hbar, ui->ids.node);
    const de_ui_display display = active ? DE_UI_FLEX : DE_UI_NONE;
    if (bn && bn->display != display)
        ((DeUiNode *)de_entity_get(ui->world, hbar, ui->ids.node))->display = display;
    de_ui_grid_state *w = state_of(ui, e);
    w->hscroll = active;
    if (!active)
        w->scroll_x = 0;
}
/* The scrollbar thumb, and how far it can travel. The track leaves the corner under the vertical
 * scrollbar: on the right, or on the left under RTL. */
static de_vec4 hbar_thumb(de_ui *ui, de_entity e, f32 *travel) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    de_vec4 r = rect_of(ui, s->hbar);
    f32 gutter = GUTTER * ui->scale, track = fmaxf(0, r.z - gutter), view = view_px(ui, s),
        content = columns_px(s, column_count(g), ui->scale), max = max_scroll_x(ui, e);
    f32 size = fminf(track, fmaxf(16 * ui->scale, track * view / fmaxf(1, fmaxf(view, content))));
    f32 pos = max > 0 ? fminf(1, s->scroll_x / max) * (track - size) : 0;
    if (travel)
        *travel = track - size;
    f32 x = de_ui_node_is_mirrored(ui, e) ? r.x + r.z - pos - size : r.x + pos;
    return (de_vec4){x, r.y, size, r.w};
}
/* Bring `column` fully into view; a column wider than the view shows its start. */
static void reveal_column(de_ui *ui, de_entity e, u32 column) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    if (!s || !g || column >= column_count(g) || !(max_scroll_x(ui, e) > 0))
        return;
    f32 left = columns_px(s, column, ui->scale), w = s->widths[column] * ui->scale,
        view = view_px(ui, s), x = s->scroll_x;
    if (left < x)
        x = left;
    else if (left + w > x + view)
        x = fminf(left, left + w - view);
    set_scroll_x(ui, e, x);
}
/* Wheel and trackpad: a horizontal delta, or a vertical one with Shift held, over the grid. */
static void hscroll_wheel(de_ui *ui, de_entity e) {
    de_input *in = ui->desc.input;
    if (!(max_scroll_x(ui, e) > 0) || !inside(rect_of(ui, e), ui->widgets->pointer.position))
        return;
    de_vec2 wheel = de_mouse_wheel(in);
    bool shift, ctrl;
    modifiers(ui, &shift, &ctrl);
    f32 dx = wheel.x != 0 ? wheel.x : shift ? wheel.y : 0;
    if (dx != 0)
        set_scroll_x(ui, e, state_const(ui, e)->scroll_x - dx * dir_sign(ui, e) * 40 * ui->scale);
}

/* ---------- Cursor and scrolling ---------- */
static void reveal(de_ui *ui, de_entity e, u32 row) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    if (!s || !de_entity_alive(ui->world, s->body))
        return;
    de_entity body = s->body;
    const DeUiScroll *v = de_entity_get_const(ui->world, body, ui->advanced->scroll);
    f32 view = rect_of(ui, body).w;
    const bool var = var_rows(s, g) && row < g->row_count;
    f32 px = var ? row_px(ui, s, g, row) : row_height(g) * ui->scale;
    if (!v || !(px > 0) || !(view > 0))
        return;
    f32 top = row_top_px(ui, s, g, row), offset = v->offset.y;
    if (top < offset)
        offset = top;
    else if (top + px > offset + view)
        offset = var ? fminf(top, top + px - view) : top + px - view; /* a tall row shows its top */
    if (offset != v->offset.y)
        de_ui_scroll_offset(ui, body, (de_vec2){v->offset.x, offset});
}
static bool move_cursor(de_ui *ui, de_entity e, u32 row, u32 column) {
    const DeUiDataGrid *g = grid_of(ui, e);
    u32 rows = g->row_count, n = column_count(g);
    row = rows ? (row < rows ? row : rows - 1) : 0;
    column = n ? (column < n ? column : n - 1) : 0;
    de_ui_grid_state *s = state_of(ui, e);
    bool changed = s->cursor_row != row || s->cursor_column != column;
    s->cursor_row = row;
    s->cursor_column = column;
    reveal(ui, e, row);
    reveal_column(ui, e, column);
    return changed;
}

/* ---------- Editing ---------- */
static void close_edit(de_ui *ui, de_entity e, bool refocus) {
    de_ui_grid_state *s = state_of(ui, e);
    de_entity editor = s->editor;
    s->editor = (de_entity){0};
    s->edit_live = s->edit_pending = s->edit_error = s->edit_focused = false;
    s->edit_seed[0] = '\0';
    if (editor.bits && de_entity_alive(ui->world, editor)) {
        de_ui__input_cancel(ui, editor);
        if (de_ui_focused(ui).bits == editor.bits)
            de_ui_set_focus(ui, (de_entity){0});
        de_entity_despawn_recursive(ui->world, editor);
    }
    if (refocus)
        de_ui_set_focus(ui, e);
}
/* Offer the editor text to the source. A rejected Return keeps the editor open with an error
 * border; a rejected blur or scroll-away discards the text. */
/* DENG-1407: an edit changes the text of one row only; prepare re-measures just that row. */
static void mark_row_dirty(de_ui_grid_state *s, u32 row) {
    if (!s->dirty_any || row < s->dirty_lo)
        s->dirty_lo = row;
    if (!s->dirty_any || row > s->dirty_hi)
        s->dirty_hi = row;
    s->dirty_any = true;
}
static bool commit_edit(de_ui *ui, de_entity e, u32 mode) {
    const de_ui_grid_state *s = state_const(ui, e);
    if (!s->edit_live || !de_entity_alive(ui->world, s->editor)) {
        close_edit(ui, e, mode != COMMIT_BLUR);
        return false;
    }
    u32 row = s->edit_row, column = s->edit_column;
    de_ui_data_grid_source source = s->source;
    de_result result = DE_ERR_UNSUPPORTED;
    if (source.commit)
        result = source.commit(source.user, row, column, de_ui_text_input_get(ui, s->editor));
    if (!live(ui, e))
        return false;
    if (result != DE_OK) {
        de_error_clear();
        if (mode == COMMIT_SUBMIT && state_const(ui, e)->edit_live) {
            state_of(ui, e)->edit_error = true;
            return false;
        }
        close_edit(ui, e, mode == COMMIT_AWAY);
        return false;
    }
    close_edit(ui, e, mode != COMMIT_BLUR);
    state_of(ui, e)->generation++;
    mark_row_dirty(state_of(ui, e), row);
    const DeUiDataGrid *g = grid_of(ui, e);
    de_name id = column < DE_UI_GRID_COLUMN_MAX ? g->column_ids[column] : (de_name){0};
    de_ui__widget_event(ui, DE_UI_EV_CHANGED, e, id, (f32)row);
    return true;
}
static de_entity find_row(de_ui *ui, de_entity e, u32 row) {
    const de_ui_grid_state *s = state_const(ui, e);
    for (de_entity c = de_entity_children_first(ui->world, s->body); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_grid_row *r = de_entity_get_const(ui->world, c, ui->advanced->grid_row);
        if (r && r->bound && r->owner.bits == e.bits && r->row == row &&
            r->generation == s->generation)
            return c;
    }
    return (de_entity){0};
}
static de_entity find_cell(de_ui *ui, de_entity row, u32 column) {
    for (de_entity c = de_entity_children_first(ui->world, row); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_grid_part *p = de_entity_get_const(ui->world, c, ui->advanced->grid_part);
        if (p && p->kind == DE_UI__GRID_CELL && p->column == column)
            return c;
    }
    return (de_entity){0};
}
static de_text_style font_of(de_ui *ui, de_entity e) {
    const DeUiText *t = de_entity_get_const(ui->world, e, ui->ids.text);
    return t ? t->style : (de_text_style){0};
}
static void open_editor(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    const de_ui_grid_state *s = state_const(ui, e);
    u32 column = s->edit_column;
    de_entity row = find_row(ui, e, s->edit_row);
    de_entity cell = row.bits ? find_cell(ui, row, column) : (de_entity){0};
    if (!cell.bits)
        return; /* Not built yet (first frame, or still scrolling in): try next frame. */
    const DeUiText *ct = de_entity_get_const(ui->world, cell, ui->ids.text);
    char text[DE_UI_GRID_CELL_TEXT_MAX];
    size_t len = ct ? strnlen(ct->text, sizeof text - 1) : 0;
    if (len)
        memcpy(text, ct->text, len);
    text[len] = '\0';
    /* The edit map goes on top of the stack: take the grid map off first. */
    if (a->grid_map_owner.bits == e.bits) {
        if (ui->desc.input)
            de_action_map_pop(ui->desc.input, a->grid_map);
        a->grid_map_owner = (de_entity){0};
    }
    de_text_style font = font_of(ui, e);
    de_entity editor = de_ui__advanced_node(ui, cell, 0, 0);
    if (!editor.bits)
        return;
    DeUiAnchor *anchor = de_entity_add(ui->world, editor, ui->ids.anchor);
    if (anchor)
        *anchor = (DeUiAnchor){.anchor_max = {1, 1},
                               .offset_min = {-CELL_PAD, 0},
                               .offset_max = {CELL_PAD, 0}};
    de_ui_grid_part *part = de_entity_add(ui->world, editor, a->grid_part);
    if (part)
        *part = (de_ui_grid_part){.owner = e, .kind = DE_UI__GRID_EDITOR, .column = column};
    DeUiText *label = de_entity_add(ui->world, editor, ui->ids.text);
    if (label)
        *label = (DeUiText){.style = font};
    de_entity_add(ui->world, editor, a->input);
    de_entity_add(ui->world, editor, ui->widgets->focusable);
    de_ui_grid_state *seeded = state_of(ui, e);
    if (seeded->edit_seed[0]) {
        len = strnlen(seeded->edit_seed, sizeof seeded->edit_seed - 1);
        memcpy(text, seeded->edit_seed, len);
        text[len] = '\0';
        seeded->edit_seed[0] = '\0';
    }
    if (de_ui_text_input_set(ui, editor, (de_str){text, len}) != DE_OK)
        de_error_clear();
    de_ui__input_submit(ui, editor);
    de_ui_grid_state *w = state_of(ui, e);
    w->editor = editor;
    w->edit_live = true;
    w->edit_pending = false;
    w->edit_error = false;
}

/* ---------- Building ---------- */
static de_entity spawn_part(de_ui *ui, de_entity parent, de_entity owner, u32 kind, u32 column,
                            f32 width, const de_text_style *font) {
    de_entity c = de_ui__advanced_node(ui, parent, width, 0);
    if (!c.bits)
        return c;
    DeUiNode *n = de_entity_get(ui->world, c, ui->ids.node);
    n->height = (de_ui_len){DE_UI_PERCENT, 100};
    n->padding[1] = n->padding[3] = (de_ui_len){DE_UI_PX, CELL_PAD};
    n->clip = true;
    const DeUiDataGrid *owner_grid = grid_of(ui, owner);
    const bool wrap = kind == DE_UI__GRID_CELL && owner_grid && owner_grid->wrap_cells;
    if (wrap)
        n->padding[0] = n->padding[2] = (de_ui_len){DE_UI_PX, CELL_VPAD};
    de_ui_grid_part *p = de_entity_add(ui->world, c, ui->advanced->grid_part);
    if (p)
        *p = (de_ui_grid_part){.owner = owner, .kind = kind, .column = column};
    DeUiText *t = de_entity_add(ui->world, c, ui->ids.text);
    if (t)
        *t = (DeUiText){.style = *font,
                        /* Inside the padding, so the text wraps where the rows were measured. */
                        .valign = wrap ? DE_UI_VALIGN_TOP : DE_UI_VALIGN_DEFAULT};
    return c;
}
static void despawn_children(de_ui *ui, de_entity parent, de_entity item_owner) {
    for (de_entity c = de_entity_children_first(ui->world, parent); c.bits;) {
        de_entity next = de_entity_children_next(ui->world, c);
        const de_ui_item_state *item = de_entity_get_const(ui->world, c, ui->advanced->item);
        if (!item_owner.bits || (item && item->owner.bits == item_owner.bits))
            de_entity_despawn_recursive(ui->world, c);
        c = next;
    }
}
static void build(de_ui *ui, de_entity e, const DeUiDataGrid *g) {
    de_ui_advanced *a = ui->advanced;
    de_ui_grid_state *s = state_of(ui, e);
    de_entity old_header = s->header, old_body = s->body;
    if (old_header.bits && de_entity_alive(ui->world, old_header))
        de_entity_despawn_recursive(ui->world, old_header);
    if (old_body.bits && de_entity_alive(ui->world, old_body))
        de_entity_despawn_recursive(ui->world, old_body);
    /* The scrollbar stays after the body: it is spawned again on the next overflow. */
    if (s->hbar.bits && de_entity_alive(ui->world, s->hbar))
        de_entity_despawn_recursive(ui->world, s->hbar);
    s = state_of(ui, e);
    s->hbar = (de_entity){0};
    s->hscroll = false;
    s->scroll_x = 0;
    de_entity header = de_ui__advanced_node(ui, e, 0, header_height(g));
    if (!header.bits)
        return;
    DeUiNode *hn = de_entity_get(ui->world, header, ui->ids.node);
    hn->width = (de_ui_len){DE_UI_PERCENT, 100};
    hn->direction = DE_UI_ROW;
    hn->clip = true;
    de_entity body = de_ui__advanced_node(ui, e, 0, 0);
    if (!body.bits) {
        de_entity_despawn_recursive(ui->world, header);
        return;
    }
    DeUiNode *bn = de_entity_get(ui->world, body, ui->ids.node);
    bn->width = (de_ui_len){DE_UI_PERCENT, 100};
    bn->grow = 1;
    DeUiScroll *v = de_entity_add(ui->world, body, a->scroll);
    if (v)
        v->vertical = true;
    DeUiList *list = de_entity_add(ui->world, body, a->list);
    if (list) {
        list->item_count = g->row_count;
        list->item_height = row_height(g);
    }
    s = state_of(ui, e);
    s->header = header;
    s->body = body;
    s->built_columns = NONE;
}
/* DENG-1350: de_loc() answers "[[id]]" for an id with no translation. That is not a title: the
 * header then falls back to the source's header text or the id's string. */
static bool title_translated(de_ui *ui, de_name id) {
    if (!id.hash || !ui->desc.text)
        return false;
    de_str s = de_loc(ui->desc.text, id);
    /* Without DE_NAME_LOOKUP (Release, Shipping) a missing key resolves to an empty string. */
    if (!s.ptr || !s.len)
        return false;
    const char *name = de_name_str(id);
    if (name && s.len == strlen(name) + 4 && !memcmp(s.ptr, "[[", 2) &&
        !memcmp(s.ptr + 2, name, s.len - 4) && !memcmp(s.ptr + s.len - 2, "]]", 2))
        return false;
    return !(s.len >= 4 && !memcmp(s.ptr, "[[", 2) && !memcmp(s.ptr + s.len - 2, "]]", 2) &&
             !name);
}
static void header_text(de_ui *ui, de_entity e, const DeUiDataGrid *g) {
    const de_ui_grid_state *s = state_const(ui, e);
    de_ui_data_grid_source source = s->source;
    u32 n = column_count(g);
    for (de_entity c = de_entity_children_first(ui->world, s->header); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_grid_part *p = de_entity_get_const(ui->world, c, ui->advanced->grid_part);
        if (!p || p->kind != DE_UI__GRID_HEADER_CELL || p->column >= n)
            continue;
        u32 column = p->column;
        char text[DE_UI_GRID_CELL_TEXT_MAX] = {0};
        if (source.header)
            source.header(source.user, column, text, sizeof text);
        text[sizeof text - 1] = '\0';
        if (!text[0]) {
            const char *id = de_name_str(g->column_ids[column]);
            if (id) {
                size_t len = strnlen(id, sizeof text - 1);
                memcpy(text, id, len);
                text[len] = '\0';
            }
        }
        DeUiText *t = de_entity_get(ui->world, c, ui->ids.text);
        if (t) {
            t->loc_id = title_translated(ui, g->column_titles[column]) ? g->column_titles[column]
                                                                      : (de_name){0};
            memcpy(t->text, text, strlen(text) + 1);
        }
    }
}
static void build_columns(de_ui *ui, de_entity e, const DeUiDataGrid *g) {
    const de_ui_grid_state *s = state_const(ui, e);
    de_entity header = s->header, body = s->body;
    if (s->edit_live || s->edit_pending)
        close_edit(ui, e, false);
    despawn_children(ui, header, (de_entity){0});
    despawn_children(ui, body, body);
    de_text_style font = font_of(ui, e);
    u32 n = column_count(g);
    for (u32 i = 0; i < n; ++i)
        spawn_part(ui, header, e, DE_UI__GRID_HEADER_CELL, i, state_const(ui, e)->widths[i],
                   &font);
    de_ui_grid_state *w = state_of(ui, e);
    w->built_columns = n;
    w->header_generation = w->generation - 1;
}
/* Cut `text` (NUL within `cap`) so that it does not end inside a UTF-8 sequence. */
static size_t utf8_trim(const char *text, size_t cap) {
    size_t n = strnlen(text, cap - 1);
    size_t k = n;
    while (k > 0 && ((u8)text[k - 1] & 0xC0) == 0x80)
        --k;
    if (k == 0)
        return 0;
    u8 lead = (u8)text[k - 1];
    size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    return n - (k - 1) < need ? k - 1 : n;
}
static void bind_row(de_ui *ui, de_entity e, de_entity row, u32 index) {
    const de_ui_grid_state *s = state_const(ui, e);
    de_ui_data_grid_source source = s->source;
    for (de_entity c = de_entity_children_first(ui->world, row); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_grid_part *p = de_entity_get_const(ui->world, c, ui->advanced->grid_part);
        if (!p || p->kind != DE_UI__GRID_CELL)
            continue;
        char text[DE_UI_GRID_CELL_TEXT_MAX];
        text[0] = '\0';
        u32 flags = 0;
        if (source.cell) {
            flags = source.cell(source.user, index, p->column, text, sizeof text);
            text[sizeof text - 1] = '\0';
        }
        size_t len = utf8_trim(text, sizeof text);
        text[len] = '\0';
        const DeUiText *old = de_entity_get_const(ui->world, c, ui->ids.text);
        if (old && strncmp(old->text, text, sizeof old->text)) {
            DeUiText *t = de_entity_get(ui->world, c, ui->ids.text);
            memcpy(t->text, text, len + 1);
        }
        if (p->flags != flags) {
            de_ui_grid_part *w = de_entity_get(ui->world, c, ui->advanced->grid_part);
            w->flags = flags;
        }
    }
}
static void set_width(de_ui *ui, de_entity c, f32 width) {
    const DeUiNode *n = de_entity_get_const(ui->world, c, ui->ids.node);
    if (n && (n->width.unit != DE_UI_PX || n->width.value != width)) {
        DeUiNode *w = de_entity_get(ui->world, c, ui->ids.node);
        w->width = (de_ui_len){DE_UI_PX, width};
    }
}
static void apply_widths(de_ui *ui, de_entity parent) {
    for (de_entity c = de_entity_children_first(ui->world, parent); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_grid_part *p = de_entity_get_const(ui->world, c, ui->advanced->grid_part);
        if (p && p->column < DE_UI_GRID_COLUMN_MAX &&
            (p->kind == DE_UI__GRID_CELL || p->kind == DE_UI__GRID_HEADER_CELL)) {
            const de_ui_grid_part copy = *p;
            const de_ui_grid_state *s = state_const(ui, copy.owner);
            if (s)
                set_width(ui, c, s->widths[copy.column]);
        }
    }
}
static void clamp_selection(de_ui *ui, de_entity e, const DeUiDataGrid *g) {
    const de_ui_grid_state *s = state_const(ui, e);
    u32 rows = g->row_count, n = column_count(g);
    u32 mask = n >= 32 ? 0xFFFFFFFFu : (1u << n) - 1;
    bool trim = s->range_count &&
                (u64)s->ranges[s->range_count - 1].first + s->ranges[s->range_count - 1].count >
                    rows;
    bool fix = trim || (s->columns_selected & ~mask) || (rows && s->cursor_row >= rows) ||
               (!rows && s->cursor_row) || (n && s->cursor_column >= n) ||
               (!n && s->cursor_column) || s->anchor_row >= (rows ? rows : 1);
    if (!fix)
        return;
    de_ui_grid_state *w = state_of(ui, e);
    while (w->range_count && w->ranges[w->range_count - 1].first >= rows)
        --w->range_count;
    if (w->range_count) {
        de_ui_data_grid_range *last = &w->ranges[w->range_count - 1];
        if ((u64)last->first + last->count > rows)
            last->count = rows - last->first;
    }
    w->columns_selected &= mask;
    w->cursor_row = rows ? (w->cursor_row < rows ? w->cursor_row : rows - 1) : 0;
    w->cursor_column = n ? (w->cursor_column < n ? w->cursor_column : n - 1) : 0;
    if (w->anchor_row >= (rows ? rows : 1))
        w->anchor_row = w->cursor_row;
}
/* DENG-1381: rebuild the row offsets when wrap_cells is on and an input changed. */
static void drop_rows(de_ui *ui, de_entity e, de_entity body) {
    de_ui_grid_state *s = state_of(ui, e);
    s->rows_valid = false;
    de_ui_list_state *ls = de_entity_get(ui->world, body, ui->advanced->list_state);
    if (ls)
        ls->tops = NULL, ls->tops_rows = 0;
}
/* Height of one row in reference pixels: the tallest wrapped cell plus padding, never below
 * `rh`. `wrap` is the wrap width of each column in physical pixels. */
static f32 measure_row(de_ui *ui, const de_ui_data_grid_source *source, const de_text_style *font,
                       bool rtl, f32 scale, const f32 *wrap, u32 n, f32 rh, u32 r) {
    f32 h = rh;
    for (u32 c = 0; c < n && source->cell; ++c) {
        char text[DE_UI_GRID_CELL_TEXT_MAX];
        text[0] = '\0';
        source->cell(source->user, r, c, text, sizeof text);
        text[sizeof text - 1] = '\0';
        size_t len = utf8_trim(text, sizeof text);
        if (!len)
            continue;
        de_ui_text_metrics m = {0};
        de_ui_text_measure_desc d = {.utf8 = {text, len},
                                     .style = font,
                                     .wrap_width = wrap[c],
                                     .scale = scale,
                                     .direction = rtl ? DE_DIR_RTL : DE_DIR_AUTO};
        if (de_ui_measure_text(ui, &d, NULL, 0, &m) != DE_OK) {
            de_error_clear();
            continue;
        }
        h = fmaxf(h, m.size.y / scale + 2 * CELL_VPAD);
    }
    return h;
}
static void update_rows(de_ui *ui, de_entity e, const DeUiDataGrid *g, f32 rh) {
    de_ui_advanced *a = ui->advanced;
    de_ui_grid_state *s = state_of(ui, e);
    de_entity body = s->body;
    u32 rows = g->row_count, n = column_count(g);
    if (!de_entity_has(ui->world, body, a->list_state))
        de_entity_add(ui->world, body, a->list_state);
    tops_sweep(ui);
    s = state_of(ui, e);
    de_text_style font = font_of(ui, e);
    if (!g->wrap_cells || !rows || !n || !ui->desc.text || !(ui->scale > 0) || !font.font.id) {
        drop_rows(ui, e, body);
        return;
    }
    const f32 size = font.size_px, spacing = font.letter_spacing;
    /* DENG-1389: cells measure in the direction they are drawn in. */
    const bool rtl = de_ui_node_is_rtl(ui, e);
    const f32 scale = ui->scale;
    /* DENG-1407: the inputs that change what a row measures. A cell edit, set_source and
     * invalidate are not among them: they invalidate rows, not the whole table. */
    bool inputs_same = s->rows_valid && s->rows_rtl == rtl && s->rows_count == rows &&
                       s->rows_scale == scale && s->rows_min == rh &&
                       s->rows_font.id == font.font.id && s->rows_font_size == size &&
                       s->rows_letter_spacing == spacing &&
                       !memcmp(s->rows_widths, s->widths, sizeof s->widths);
    de_ui_grid_tops *slot = tops_slot(ui, e, true);
    if (!slot) {
        drop_rows(ui, e, body);
        return;
    }
    if (slot->capacity < rows + 1) {
        f32 *grown = DE_ALLOC(ui->alloc, (u64)(rows + 1) * sizeof(f32), _Alignof(f32), DE_MEM_UI);
        if (!grown) {
            drop_rows(ui, e, body);
            return;
        }
        if (slot->values)
            DE_FREE(ui->alloc, slot->values, (u64)slot->capacity * sizeof(f32));
        slot->values = grown;
        slot->capacity = rows + 1;
        inputs_same = false;
    }
    if (slot->hcapacity < rows) {
        f32 *h = DE_ALLOC(ui->alloc, (u64)rows * sizeof(f32), _Alignof(f32), DE_MEM_UI);
        u8 *v = DE_ALLOC(ui->alloc, (u64)rows, _Alignof(u8), DE_MEM_UI);
        if (!h || !v) {
            if (h)
                DE_FREE(ui->alloc, h, (u64)rows * sizeof(f32));
            if (v)
                DE_FREE(ui->alloc, v, (u64)rows);
            drop_rows(ui, e, body);
            return;
        }
        if (slot->heights)
            DE_FREE(ui->alloc, slot->heights, (u64)slot->hcapacity * sizeof(f32));
        if (slot->valid)
            DE_FREE(ui->alloc, slot->valid, (u64)slot->hcapacity);
        slot->heights = h;
        slot->valid = v;
        slot->hcapacity = rows;
        for (u32 r = 0; r < rows; ++r)
            h[r] = rh, v[r] = 0;
        inputs_same = false;
    }
    f32 *y = slot->values, *hs = slot->heights;
    u8 *ok = slot->valid;
    bool rebuild = !inputs_same;
    if (!inputs_same) {
        /* Every row needs measuring again; the old heights stay as estimates (never below
         * the minimum), so the extent does not collapse while the new ones come in. */
        for (u32 r = 0; r < rows; ++r) {
            ok[r] = 0;
            hs[r] = fmaxf(hs[r], rh);
        }
    } else if (s->content_epoch != s->rows_content_epoch) {
        memset(ok, 0, rows);
        rebuild = true;
    } else if (s->dirty_any) {
        for (u32 r = s->dirty_lo; r <= s->dirty_hi && r < rows; ++r)
            ok[r] = 0;
        rebuild = true;
    }
    {
        de_ui_grid_state *w = state_of(ui, e);
        w->dirty_any = false;
        w->rows_content_epoch = w->content_epoch;
    }
    const de_ui_data_grid_source source = s->source;
    f32 wrap[DE_UI_GRID_COLUMN_MAX];
    for (u32 c = 0; c < n; ++c)
        wrap[c] = fmaxf(1.f, s->widths[c] - 2 * CELL_PAD) * scale;
    /* Offsets from the heights as they stand: measured or estimated. */
#define BUILD_TOPS()                                                                             \
    do {                                                                                         \
        y[0] = 0;                                                                                \
        for (u32 r = 0; r < rows; ++r)                                                           \
            y[r + 1] = y[r] + ceilf(hs[r] * scale - .001f) / scale;                              \
    } while (0)
    const DeUiScroll *v = de_entity_get_const(ui->world, body, a->scroll);
    f32 offset = v ? fmaxf(0, v->offset.y) : 0;
    f32 view = rect_of(ui, body).w;
    if (!(view > 0))
        view = rect_of(ui, e).w;
    if (!(view > 0))
        view = 1024.f * scale;
    if (rebuild || !s->rows_valid)
        BUILD_TOPS();
    u32 first = 0, last = rows - 1;
    if (rows > GRID_EAGER_ROWS) {
        /* Rows in view plus a viewport above and below. */
        f32 lo = fmaxf(0, offset - view) / scale, hi = (offset + 2 * view) / scale;
        first = row_for_offset(y, rows, fminf(lo, y[rows] > 0 ? y[rows] - .01f : 0));
        last = row_for_offset(y, rows, fminf(hi, y[rows] > 0 ? y[rows] - .01f : 0));
    }
    bool need = false;
    for (u32 r = first; r <= last && !need; ++r)
        need = !ok[r];
    if (need || rebuild || !s->rows_valid) {
        u32 anchor = row_for_offset(y, rows, offset / scale);
        f32 within = offset / scale - y[anchor];
        const bool at_end = offset > 0 && offset + view >= y[rows] * scale - .5f;
        for (u32 r = first; r <= last; ++r)
            if (!ok[r]) {
                hs[r] = measure_row(ui, &source, &font, rtl, scale, wrap, n, rh, r);
                ok[r] = 1;
            }
        BUILD_TOPS();
        /* DENG-1407: keep the row at the top of the view where it was when rows above it
         * were measured, so the content does not jump under the user. */
        if (v && offset > 0) {
            /* A view at the end of the content stays at the end. */
            f32 target = at_end ? fmaxf(0, y[rows] * scale - view) : (y[anchor] + within) * scale;
            if (fabsf(target - offset) > .001f) {
                DeUiScroll *wv = de_entity_get(ui->world, body, a->scroll);
                wv->offset.y = target;
            }
        }
        s = state_of(ui, e);
        s->rows_y = y;
        s->rows_count = rows;
        s->rows_scale = scale;
        s->rows_min = rh;
        s->rows_font = font.font;
        s->rows_font_size = size;
        s->rows_letter_spacing = spacing;
        s->rows_rtl = rtl;
        memcpy(s->rows_widths, s->widths, sizeof s->widths);
        s->rows_valid = true;
    }
#undef BUILD_TOPS
    s = state_of(ui, e);
    de_ui_list_state *ls = de_entity_get(ui->world, body, a->list_state);
    ls->tops = s->rows_y;
    ls->tops_rows = rows;
}
void de_ui__grid_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_ui__advanced_tag(ui, e, DE_UI_WIDGET_DATA_GRID);
    if (!de_entity_has(ui->world, e, ui->widgets->focusable))
        de_entity_add(ui->world, e, ui->widgets->focusable);
    if (!ensure(ui, e))
        return;
    const DeUiNode *root = de_entity_get_const(ui->world, e, ui->ids.node);
    if (!root)
        return;
    if (root->direction != DE_UI_COLUMN || !root->clip) {
        DeUiNode *w = de_entity_get(ui->world, e, ui->ids.node);
        w->direction = DE_UI_COLUMN;
        w->clip = true;
    }
    DeUiDataGrid g = *grid_of(ui, e);
    u32 n = column_count(&g), rows = g.row_count;
    f32 rh = row_height(&g), hh = header_height(&g);
    const de_ui_grid_state *s = state_const(ui, e);
    if (!de_entity_alive(ui->world, s->header) || !de_entity_alive(ui->world, s->body))
        build(ui, e, &g);
    s = state_const(ui, e);
    if (!de_entity_alive(ui->world, s->body))
        return;
    de_entity header = s->header, body = s->body;
    /* Column widths in reference pixels: fixed widths first, the rest shared by the others. */
    f32 widths[DE_UI_GRID_COLUMN_MAX] = {0}, fixed = 0;
    u32 autos = 0;
    for (u32 i = 0; i < n; ++i) {
        f32 w = g.column_widths[i];
        if (isfinite(w) && w > 0)
            widths[i] = w, fixed += w;
        else
            ++autos;
    }
    /* DENG-963: auto columns share the body width (the grid's content box) once it is laid out. */
    f32 inner = rect_of(ui, body).z > 0 ? rect_of(ui, body).z : rect_of(ui, e).z;
    f32 avail = ui->scale > 0 ? inner / ui->scale - GUTTER : 0;
    f32 share = autos ? fmaxf(MIN_AUTO_WIDTH, (avail - fixed) / (f32)autos) : 0;
    for (u32 i = 0; i < n; ++i)
        if (!(isfinite(g.column_widths[i]) && g.column_widths[i] > 0))
            widths[i] = floorf(share);
    bool widths_changed = memcmp(s->widths, widths, sizeof widths) != 0;
    if (widths_changed)
        memcpy(state_of(ui, e)->widths, widths, sizeof widths);
    if (state_const(ui, e)->wrap_applied != g.wrap_cells)
        state_of(ui, e)->built_columns = NONE; /* cells are spawned with or without wrap padding */
    if (state_const(ui, e)->built_columns != n) {
        build_columns(ui, e, &g);
        state_of(ui, e)->wrap_applied = g.wrap_cells;
    }
    const DeUiNode *hn = de_entity_get_const(ui->world, header, ui->ids.node);
    if (hn && (hn->height.unit != DE_UI_PX || hn->height.value != hh)) {
        DeUiNode *w = de_entity_get(ui->world, header, ui->ids.node);
        w->height = (de_ui_len){DE_UI_PX, hh};
    }
    const DeUiList *list = de_entity_get_const(ui->world, body, a->list);
    if (list && (list->item_count != rows || list->item_height != rh)) {
        DeUiList *w = de_entity_get(ui->world, body, a->list);
        w->item_count = rows;
        w->item_height = rh;
    }
    clamp_selection(ui, e, &g);
    update_rows(ui, e, &g, rh);
    de_ui__scroll_prepare(ui, body, 0);
    de_ui__list_prepare(ui, body);
    s = state_const(ui, e);
    /* An edit whose row went out of range or scrolled out of the pool commits (or discards). */
    if (s->edit_live || s->edit_pending) {
        if (s->edit_row >= rows || s->edit_column >= n)
            close_edit(ui, e, s->edit_live);
        else if (s->edit_live && de_entity_alive(ui->world, s->editor)) {
            de_entity cell = de_entity_parent(ui->world, s->editor);
            de_entity row = cell.bits ? de_entity_parent(ui->world, cell) : (de_entity){0};
            const de_ui_item_state *item =
                row.bits ? de_entity_get_const(ui->world, row, a->item) : NULL;
            if (!item || item->index != s->edit_row)
                commit_edit(ui, e, COMMIT_AWAY);
        }
    }
    de_text_style font = font_of(ui, e);
    for (de_entity c = de_entity_children_first(ui->world, body); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_item_state *item = de_entity_get_const(ui->world, c, a->item);
        if (!item || item->owner.bits != body.bits || !item->bound)
            continue;
        u32 index = item->index;
        if (!de_entity_has(ui->world, c, a->grid_row)) {
            de_ui_grid_row *r = de_entity_add(ui->world, c, a->grid_row);
            if (!r)
                continue;
            *r = (de_ui_grid_row){.owner = e};
            ((DeUiNode *)de_entity_get(ui->world, c, ui->ids.node))->direction = DE_UI_ROW;
            for (u32 i = 0; i < n; ++i)
                spawn_part(ui, c, e, DE_UI__GRID_CELL, i, state_const(ui, e)->widths[i], &font);
        }
        const de_ui_grid_row *r = de_entity_get_const(ui->world, c, a->grid_row);
        u32 generation = state_const(ui, e)->generation;
        if (r->bound && r->row == index && r->generation == generation)
            continue;
        bind_row(ui, e, c, index);
        de_ui_grid_row *w = de_entity_get(ui->world, c, a->grid_row);
        w->row = index;
        w->generation = generation;
        w->bound = true;
    }
    s = state_const(ui, e);
    if (s->header_generation != s->generation) {
        header_text(ui, e, &g);
        de_ui_grid_state *w = state_of(ui, e);
        w->header_generation = w->generation;
    }
    if (widths_changed) {
        apply_widths(ui, header);
        for (de_entity c = de_entity_children_first(ui->world, body); c.bits;
             c = de_entity_children_next(ui->world, c))
            if (de_entity_has(ui->world, c, a->grid_row))
                apply_widths(ui, c);
    }
    apply_hscroll(ui, e);
    /* The editor lost its input: Escape cancels; anything else (a blur) commits. */
    s = state_const(ui, e);
    if (s->edit_live) {
        if (!de_entity_alive(ui->world, s->editor))
            state_of(ui, e)->edit_live = false;
        else if (de_ui_focused(ui).bits == s->editor.bits)
            state_of(ui, e)->edit_focused = true;
        /* DENG-1350: a focus change made in code (de_ui_set_focus) is a blur too, even when the
         * text input never sees it (no input device attached). */
        if (de_entity_alive(ui->world, s->editor) &&
            (a->active_input.bits != s->editor.bits ||
             (s->edit_focused && de_ui_focused(ui).bits != s->editor.bits))) {
            if (ui->desc.input && de_key_pressed(ui->desc.input, DE_KEY_ESCAPE))
                close_edit(ui, e, true);
            else
                commit_edit(ui, e, COMMIT_BLUR);
        }
    }
    if (state_const(ui, e)->edit_pending)
        open_editor(ui, e);
}
void de_ui__grid_event(de_ui *ui, const de_ui_event *event) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->grid_part.id || event->kind != DE_UI_EV_SUBMIT)
        return;
    const de_ui_grid_part *p = de_entity_get_const(ui->world, event->target, a->grid_part);
    if (!p || p->kind != DE_UI__GRID_EDITOR)
        return;
    de_entity e = p->owner;
    if (!live(ui, e))
        return;
    const de_ui_grid_state *s = state_const(ui, e);
    if (s->edit_live && s->editor.bits == event->target.bits)
        commit_edit(ui, e, COMMIT_SUBMIT);
}

/* ---------- Pointer ---------- */
static u32 column_at(const de_ui_grid_state *s, u32 n, f32 left, f32 x, f32 scale, f32 *right) {
    f32 at = left;
    for (u32 i = 0; i < n; ++i) {
        f32 w = s->widths[i] * scale;
        if (x >= at && x < at + w) {
            if (right)
                *right = at + w;
            return i;
        }
        at += w;
    }
    return NONE;
}
static u32 row_at(de_ui *ui, de_entity e, f32 y, bool clamp) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    f32 px = row_height(g) * ui->scale;
    if (!(px > 0) || !g->row_count)
        return NONE;
    if (var_rows(s, g)) {
        f32 r = (y - rect_of(ui, s->body).y + scroll_y(ui, s->body)) / ui->scale;
        if (!isfinite(r))
            return NONE;
        if (r < 0)
            return clamp ? 0 : NONE;
        if (r >= s->rows_y[g->row_count])
            return clamp ? g->row_count - 1 : NONE;
        return row_for_offset(s->rows_y, g->row_count, r);
    }
    f32 f = (y - rect_of(ui, s->body).y + scroll_y(ui, s->body)) / px;
    if (!isfinite(f))
        return NONE;
    if (f < 0)
        return clamp ? 0 : NONE;
    f64 row = floor((f64)f);
    if (row >= (f64)g->row_count)
        return clamp ? g->row_count - 1 : NONE;
    return (u32)row;
}
/* DENG-1355: a mirrored grid lays its columns out right to left. Column hit tests run on the
 * logical x, mirrored inside the header or body rect. */
static f32 logical_x(de_ui *ui, de_entity e, de_vec4 r, f32 x) {
    return de_ui_node_is_mirrored(ui, e) ? 2 * r.x + r.z - x : x;
}
static u32 locate(de_ui *ui, de_entity e, de_vec2 at, u32 *row, u32 *column, f32 *right) {
    const de_ui_grid_state *s = state_const(ui, e);
    const DeUiDataGrid *g = grid_of(ui, e);
    u32 n = column_count(g);
    *row = *column = NONE;
    de_vec4 h = rect_of(ui, s->header), b = rect_of(ui, s->body);
    /* DENG-963: columns start scroll_x before the logical start edge. */
    f32 sx = s->hscroll ? s->scroll_x : 0;
    if (inside(h, at)) {
        *column = column_at(s, n, h.x - sx, logical_x(ui, e, h, at.x), ui->scale, right);
        return ZONE_HEADER;
    }
    f32 bx = logical_x(ui, e, b, at.x);
    if (inside(b, at) && bx < b.x + b.z - GUTTER * ui->scale) {
        *row = row_at(ui, e, at.y, false);
        *column = column_at(s, n, b.x - sx, bx, ui->scale, right);
        return ZONE_BODY;
    }
    if (s->hscroll && inside(rect_of(ui, s->hbar), at))
        return ZONE_HBAR;
    return ZONE_NONE;
}
/* A press or tap on (row, column): cursor, then the row selection the modifiers ask for. */
static void press_select(de_ui *ui, de_entity e, u32 row, u32 column, bool shift, bool ctrl,
                         bool toggle) {
    u32 select = grid_of(ui, e)->select;
    bool changed = move_cursor(ui, e, row, column == NONE ? state_const(ui, e)->cursor_column
                                                          : column);
    if (select & DE_UI_GRID_SELECT_ROWS) {
        bool multi = (select & DE_UI_GRID_SELECT_MULTI) != 0;
        de_result r = DE_OK;
        u32 anchor = state_const(ui, e)->anchor_row;
        if (multi && shift) {
            u32 lo = anchor < row ? anchor : row, hi = anchor < row ? row : anchor;
            r = rows_op(ui, e, lo, (u64)hi + 1, ctrl ? DE_UI_GRID_ADD : DE_UI_GRID_SET, NULL,
                        &changed);
        } else {
            r = rows_op(ui, e, row, (u64)row + 1,
                        multi && (ctrl || toggle) ? DE_UI_GRID_TOGGLE : DE_UI_GRID_SET, NULL,
                        &changed);
            state_of(ui, e)->anchor_row = row;
        }
        if (r != DE_OK)
            de_error_clear();
    }
    if (changed)
        notify_select(ui, e);
}
static void header_click(de_ui *ui, de_entity e, u32 column, f32 x, f32 right) {
    const DeUiDataGrid *g = grid_of(ui, e);
    bool sortable = (g->column_flags[column] & DE_UI_GRID_COLUMN_SORTABLE) != 0;
    if ((g->select & DE_UI_GRID_SELECT_COLUMNS) &&
        (!sortable || x < right - SORT_ZONE * ui->scale)) {
        bool shift, ctrl, multi = (g->select & DE_UI_GRID_SELECT_MULTI) != 0;
        modifiers(ui, &shift, &ctrl);
        bool changed = move_cursor(ui, e, state_const(ui, e)->cursor_row, column);
        u32 anchor = state_const(ui, e)->column_anchor;
        if (multi && shift) {
            u32 lo = anchor < column ? anchor : column, hi = anchor < column ? column : anchor;
            changed |= columns_op(ui, e, lo, (u64)hi + 1, ctrl ? DE_UI_GRID_ADD : DE_UI_GRID_SET);
        } else {
            changed |= columns_op(ui, e, column, (u64)column + 1,
                                  multi && ctrl ? DE_UI_GRID_TOGGLE : DE_UI_GRID_SET);
            state_of(ui, e)->column_anchor = column;
        }
        if (changed)
            notify_select(ui, e);
        return;
    }
    if (sortable)
        de_ui__widget_event(ui, DE_UI_EV_SORT, e, g->column_ids[column], (f32)column);
}
static void drag_rows(de_ui *ui, de_entity e, f32 y) {
    const DeUiDataGrid *g = grid_of(ui, e);
    u32 select = g->select;
    if ((select & (DE_UI_GRID_SELECT_ROWS | DE_UI_GRID_SELECT_MULTI)) !=
        (DE_UI_GRID_SELECT_ROWS | DE_UI_GRID_SELECT_MULTI))
        return;
    u32 row = row_at(ui, e, y, true);
    const de_ui_grid_state *s = state_const(ui, e);
    if (row == NONE || row == s->drag_row)
        return;
    grid_ranges base = {0};
    if (s->press_add) {
        base.n = s->drag_base_count;
        memcpy(base.r, s->drag_base, sizeof base.r[0] * base.n);
    }
    u32 anchor = s->anchor_row, lo = anchor < row ? anchor : row, hi = anchor < row ? row : anchor;
    bool changed = false;
    if (rows_op(ui, e, lo, (u64)hi + 1, DE_UI_GRID_ADD, &base, &changed) != DE_OK)
        de_error_clear();
    changed |= move_cursor(ui, e, row, state_const(ui, e)->cursor_column);
    state_of(ui, e)->drag_row = row;
    if (changed)
        notify_select(ui, e);
}
bool de_ui__grid_drag(de_ui *ui, de_entity e, de_vec2 at, de_ui_drag_phase phase) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->data_grid.id || !de_entity_has(ui->world, e, a->data_grid))
        return false;
    /* Every phase is handled, so a release never reaches submit (which would begin an edit). */
    if (!live(ui, e) || !de_entity_alive(ui->world, state_const(ui, e)->body))
        return true;
    if (phase == DE_UI__DRAG_CANCEL) {
        state_of(ui, e)->press_zone = ZONE_NONE;
        return true;
    }
    if (!de_ui__widget_enabled(ui, e))
        return true;
    if (phase == DE_UI__DRAG_BEGIN) {
        u32 row, column;
        f32 right = 0;
        u32 zone = locate(ui, e, at, &row, &column, &right);
        de_ui_grid_state *s = state_of(ui, e);
        s->press_zone = zone;
        s->press_row = row;
        s->press_column = column;
        s->press_at = at;
        s->press_offset = scroll_y(ui, s->body);
        s->press_scroll_x = s->scroll_x;
        s->panned = s->press_double = s->press_thumb = false;
        s->press_touch =
            ui->widgets->pointer.external && ui->widgets->pointer.last.kind == DE_UI_POINTER_TOUCH;
        if (zone == ZONE_HBAR) {
            /* The thumb drags; the track pages one view toward the press. */
            de_vec4 thumb = hbar_thumb(ui, e, NULL);
            if (at.x >= thumb.x && at.x < thumb.x + thumb.z)
                s->press_thumb = true;
            else {
                bool after = (at.x >= thumb.x + thumb.z) == (dir_sign(ui, e) > 0);
                f32 page = view_px(ui, s);
                set_scroll_x(ui, e, s->scroll_x + (after ? page : -page));
            }
            return true;
        }
        if (zone != ZONE_BODY || row == NONE)
            return true;
        /* In touch select mode (touch_toggle) taps only toggle: no double-tap edit. */
        if (s->press_touch && grid_of(ui, e)->touch_toggle)
            s->last_valid = false;
        else if (s->last_valid && s->last_row == row && s->last_column == column &&
            a->time - s->last_time <= DOUBLE_PRESS) {
            s->press_double = true;
            s->last_valid = false;
        } else {
            s->last_valid = true;
            s->last_row = row;
            s->last_column = column;
            s->last_time = a->time;
        }
        if (s->press_touch)
            return true;
        bool shift, ctrl;
        modifiers(ui, &shift, &ctrl);
        s->press_add = ctrl;
        memcpy(s->drag_base, s->ranges, sizeof s->ranges[0] * s->range_count);
        s->drag_base_count = s->range_count;
        press_select(ui, e, row, column, shift, ctrl, false);
        state_of(ui, e)->drag_row = row;
        return true;
    }
    const de_ui_grid_state *s = state_const(ui, e);
    if (phase == DE_UI__DRAG_MOVE) {
        if (s->press_zone == ZONE_HBAR && s->press_thumb) {
            f32 travel = 0;
            (void)hbar_thumb(ui, e, &travel);
            f32 moved = (at.x - s->press_at.x) * dir_sign(ui, e);
            set_scroll_x(ui, e, s->press_scroll_x + moved * max_scroll_x(ui, e) / fmaxf(1, travel));
            return true;
        }
        if (s->press_zone != ZONE_BODY || s->press_row == NONE)
            return true;
        if (s->press_touch) {
            f32 dx = at.x - s->press_at.x, dy = at.y - s->press_at.y, slop = PAN_SLOP * ui->scale;
            if (!s->panned && (fabsf(dx) > slop || fabsf(dy) > slop))
                state_of(ui, e)->panned = true;
            s = state_const(ui, e);
            if (s->panned) {
                de_entity body = s->body;
                const DeUiScroll *v = de_entity_get_const(ui->world, body, a->scroll);
                if (v)
                    de_ui_scroll_offset(ui, body, (de_vec2){v->offset.x, s->press_offset - dy});
                /* DENG-963: the content follows the finger sideways too. */
                set_scroll_x(ui, e, state_const(ui, e)->press_scroll_x - dx * dir_sign(ui, e));
            }
        } else
            drag_rows(ui, e, at.y);
        return true;
    }
    /* DE_UI__DRAG_END */
    u32 zone = s->press_zone, row, column;
    f32 right = 0;
    u32 now = locate(ui, e, at, &row, &column, &right);
    s = state_const(ui, e);
    if (zone == ZONE_BODY && s->press_row != NONE) {
        bool same = now == ZONE_BODY && row == s->press_row && column == s->press_column;
        if (s->press_touch && !s->panned && same) {
            const DeUiDataGrid *g = grid_of(ui, e);
            press_select(ui, e, row, column, false, false,
                         g->touch_toggle && (g->select & DE_UI_GRID_SELECT_MULTI));
        }
        s = state_const(ui, e);
        if (s->panned)
            state_of(ui, e)->last_valid = false;
        else if (s->press_double && same && column != NONE) {
            if (de_ui_data_grid_begin_edit(ui, e, (de_ui_data_grid_cell){row, column}) != DE_OK)
                de_error_clear();
        }
    } else if (zone == ZONE_HEADER && now == ZONE_HEADER && column != NONE &&
               column == s->press_column)
        header_click(ui, e, column, logical_x(ui, e, rect_of(ui, s->header), at.x), right);
    state_of(ui, e)->press_zone = ZONE_NONE;
    return true;
}

/* ---------- Keyboard ---------- */
/* The row Page Up or Page Down moves `row` to. DENG-1381: with variable rows a page is the rows
 * that fill one view height; otherwise it is `page` rows. */
static u32 page_row(const de_ui *ui, const de_ui_grid_state *s, const DeUiDataGrid *g, u32 row,
                    f32 view, u32 page, bool down) {
    u32 rows = g->row_count;
    if (!var_rows(s, g) || row >= rows || !(ui->scale > 0)) {
        if (down)
            return rows - row > page ? row + page : rows - 1;
        return row > page ? row - page : 0;
    }
    f32 top = s->rows_y[row], span = view / ui->scale;
    if (down) {
        u32 to = top + span >= s->rows_y[rows] ? rows - 1 : row_for_offset(s->rows_y, rows, top + span);
        return to <= row && row + 1 < rows ? row + 1 : to;
    }
    u32 to = top - span <= 0 ? 0 : row_for_offset(s->rows_y, rows, top - span);
    return to >= row && row ? row - 1 : to;
}
void de_ui__grid_frame(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_input *in = ui->desc.input;
    if (!in || !live(ui, e) || !de_ui__widget_enabled(ui, e))
        return;
    hscroll_wheel(ui, e); /* DENG-963: the wheel needs the pointer over the grid, not focus */
    if (de_ui_focused(ui).bits != e.bits)
        return;
    const de_ui_grid_state *s = state_const(ui, e);
    if (s->edit_live || s->edit_pending)
        return;
    /* While the grid has focus, "ui.grid" takes its keys away from focus navigation. */
    if (a->grid_map.id && a->grid_map_owner.bits != e.bits) {
        if (a->grid_map_owner.bits)
            de_action_map_pop(in, a->grid_map);
        de_action_map_push(in, a->grid_map);
        a->grid_map_owner = e;
    }
    const DeUiDataGrid *g = grid_of(ui, e);
    u32 rows = g->row_count, n = column_count(g), select = g->select;
    if (!rows || !n)
        return;
    bool shift, ctrl, multi = (select & DE_UI_GRID_SELECT_MULTI) != 0,
                      by_rows = (select & DE_UI_GRID_SELECT_ROWS) != 0;
    modifiers(ui, &shift, &ctrl);
    u32 row = s->cursor_row, column = s->cursor_column;
    f32 px = row_height(g) * ui->scale, view = rect_of(ui, s->body).w;
    u32 page = px > 0 && view > px ? (u32)(view / px) : 1;
    bool moved = false, changed = false;
    if (de_key_pressed(in, DE_KEY_UP) && row)
        --row, moved = true;
    if (de_key_pressed(in, DE_KEY_DOWN) && row + 1 < rows)
        ++row, moved = true;
    if (de_key_pressed(in, DE_KEY_LEFT) && column)
        --column, moved = true;
    if (de_key_pressed(in, DE_KEY_RIGHT) && column + 1 < n)
        ++column, moved = true;
    if (de_key_pressed(in, DE_KEY_PAGEUP))
        row = page_row(ui, s, g, row, view, page, false), moved = true;
    if (de_key_pressed(in, DE_KEY_PAGEDOWN))
        row = page_row(ui, s, g, row, view, page, true), moved = true;
    if (de_key_pressed(in, DE_KEY_HOME)) {
        if (ctrl)
            row = 0;
        else
            column = 0;
        moved = true;
    }
    if (de_key_pressed(in, DE_KEY_END)) {
        if (ctrl)
            row = rows - 1;
        else
            column = n - 1;
        moved = true;
    }
    if (moved) {
        u32 old_row = s->cursor_row;
        changed |= move_cursor(ui, e, row, column);
        if (by_rows && row != old_row) {
            de_result r = DE_OK;
            if (shift && multi) {
                u32 anchor = state_const(ui, e)->anchor_row;
                u32 lo = anchor < row ? anchor : row, hi = anchor < row ? row : anchor;
                r = rows_op(ui, e, lo, (u64)hi + 1, DE_UI_GRID_SET, NULL, &changed);
            } else if (!ctrl || !multi) {
                r = rows_op(ui, e, row, (u64)row + 1, DE_UI_GRID_SET, NULL, &changed);
                state_of(ui, e)->anchor_row = row;
            }
            if (r != DE_OK)
                de_error_clear();
        }
    }
    s = state_const(ui, e);
    row = s->cursor_row;
    column = s->cursor_column;
    if (de_key_pressed(in, DE_KEY_SPACE)) {
        if (ctrl && (select & DE_UI_GRID_SELECT_COLUMNS)) {
            changed |= columns_op(ui, e, column, (u64)column + 1, DE_UI_GRID_SET);
            state_of(ui, e)->column_anchor = column;
        } else if (by_rows) {
            de_ui_grid_select_op op =
                shift || !multi ? DE_UI_GRID_SET : DE_UI_GRID_TOGGLE;
            if (rows_op(ui, e, row, (u64)row + 1, op, NULL, &changed) != DE_OK)
                de_error_clear();
            state_of(ui, e)->anchor_row = row;
        }
    }
    if (ctrl && de_key_pressed(in, DE_KEY_A) && by_rows && multi)
        (void)rows_op(ui, e, 0, rows, DE_UI_GRID_SET, NULL, &changed);
    if (changed)
        notify_select(ui, e);
    if (de_key_pressed(in, DE_KEY_RETURN) || de_key_pressed(in, DE_KEY_F2)) {
        if (de_ui_data_grid_begin_edit(ui, e, (de_ui_data_grid_cell){row, column}) != DE_OK)
            de_error_clear();
        return;
    }
    /* DENG-965: typing a printable character opens the editor with that text (as in a
     * spreadsheet). Space stays the selection key; Ctrl or Cmd chords are shortcuts. */
    de_text_input_state typed;
    de_text_input_get(in, &typed);
    const unsigned char *t = (const unsigned char *)typed.text;
    if (!ctrl && t && t[0] > ' ' && t[0] != 0x7f && typed.text_bytes < sizeof s->edit_seed) {
        if (de_ui_data_grid_begin_edit(ui, e, (de_ui_data_grid_cell){row, column}) != DE_OK)
            de_error_clear();
        else
            memcpy(state_of(ui, e)->edit_seed, typed.text, typed.text_bytes + 1u);
    }
}
void de_ui__grid_release_map(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->grid_map_owner.bits)
        return;
    de_entity e = a->grid_map_owner;
    const de_ui_grid_state *s = live(ui, e) ? state_const(ui, e) : NULL;
    if (s && de_ui_focused(ui).bits == e.bits && !s->edit_live && !s->edit_pending)
        return;
    if (ui->desc.input)
        de_action_map_pop(ui->desc.input, a->grid_map);
    a->grid_map_owner = (de_entity){0};
}
void de_ui__grid_submit(de_ui *ui, de_entity e) {
    const de_ui_grid_state *s = state_const(ui, e);
    if (!s)
        return;
    if (de_ui_data_grid_begin_edit(ui, e, (de_ui_data_grid_cell){s->cursor_row,
                                                                 s->cursor_column}) != DE_OK)
        de_error_clear();
}

/* ---------- Drawing: solid quads; the text comes from each cell's DeUiText ---------- */
void de_ui__grid_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    const de_ui_grid_part *part = de_entity_get_const(ui->world, e, ui->advanced->grid_part);
    if (!part || !live(ui, part->owner) || r.z <= 0 || r.w <= 0)
        return;
    de_entity owner = part->owner;
    const de_ui_grid_state *s = state_const(ui, owner);
    const DeUiDataGrid *g = grid_of(ui, owner);
    f32 sc = ui->scale;
    de_entity focus = de_ui_focused(ui);
    bool focused = focus.bits == owner.bits || (s->editor.bits && focus.bits == s->editor.bits);
    de_vec4 none = {0};
    /* Fallbacks match the pre-DENG-967 look; default_style.toml sets them (classes ui_grid_*). */
    de_vec4 select_fill = {.20f, .35f, .60f, .55f}, cursor = {.45f, .65f, 1, 1},
            error = {.9f, .3f, .3f, 1};
    de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_selected", &select_fill, NULL,
                              NULL);
    de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_cursor", NULL, &cursor, NULL);
    de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_error", NULL, &error, NULL);
    bool column_selected =
        part->column < DE_UI_GRID_COLUMN_MAX && (s->columns_selected >> part->column & 1u);
    switch (part->kind) {
    case DE_UI__GRID_HEADER_CELL: {
        de_vec4 fill = {.14f, .16f, .22f, 1}, line = {.25f, .28f, .35f, 1},
                arrow = {.8f, .85f, .95f, 1};
        de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_header", &fill, &line,
                                  &arrow);
        de_ui__emit_rect(em, r, fill, line, sc, 0);
        if (column_selected)
            de_ui__emit_rect(em, r, select_fill, none, 0, 0);
        if (part->column == g->sort_column && g->sort != DE_UI_GRID_SORT_NONE) {
            /* A small triangle from stacked bars: point up for ascending. It sits at the end
             * edge, which is the left edge under RTL (DENG-1355). */
            f32 step = 1.5f * sc, cy = r.y + r.w * .5f,
                cx = de_ui_node_is_mirrored(ui, e) ? r.x + 12 * sc : r.x + r.z - 12 * sc;
            for (u32 i = 0; i < 4; ++i) {
                u32 k = g->sort == DE_UI_GRID_SORT_ASCENDING ? i : 3 - i;
                f32 half = (f32)(k + 1) * step;
                de_ui__emit_rect(em,
                                 (de_vec4){cx - half, cy - 3 * step + (f32)i * step * 1.5f,
                                           2 * half, step * 1.5f},
                                 arrow, none, 0, 0);
            }
        }
        break;
    }
    case DE_UI__GRID_CELL: {
        de_entity row_e = de_entity_parent(ui->world, e);
        const de_ui_grid_row *row =
            row_e.bits ? de_entity_get_const(ui->world, row_e, ui->advanced->grid_row) : NULL;
        if (!row || !row->bound)
            break;
        de_vec4 fill = {0}, line = {0};
        if (de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_cell", &fill, &line,
                                      NULL) &&
            (fill.w > 0 || line.w > 0))
            de_ui__emit_rect(em, r, fill, line, line.w > 0 ? sc : 0, 0);
        if (column_selected || ranges_contain(s, row->row))
            de_ui__emit_rect(em, r, select_fill, none, 0, 0);
        if (part->flags & DE_UI_GRID_CELL_ERROR)
            de_ui__emit_rect(em, r, none, error, 1.5f * sc, 0);
        if (focused && row->row == s->cursor_row && part->column == s->cursor_column)
            de_ui__emit_rect(em, r, none, cursor, 1.5f * sc, 0);
        break;
    }
    case DE_UI__GRID_HBAR: {
        if (!s->hscroll)
            break;
        de_vec4 track, thumb;
        de_ui__scroll_colors(ui, &track, &thumb);
        de_ui__emit_rect(em, r, track, none, 0, 0);
        de_ui__emit_rect(em, hbar_thumb(ui, owner, NULL), thumb, none, 0, 3 * sc);
        break;
    }
    case DE_UI__GRID_EDITOR: {
        de_vec4 fill = {.06f, .07f, .1f, 1};
        de_ui__style_class_colors(ui, DE_UI_WIDGET_DATA_GRID, "ui_grid_editor", &fill, NULL, NULL);
        de_ui__emit_rect(em, r, fill, s->edit_error ? error : cursor, 1.5f * sc, 0);
        break;
    }
    default:
        break;
    }
}

/* ---------- Public API ---------- */
#define REQUIRE_GRID(ui, grid)                                                                   \
    do {                                                                                         \
        if (!ensure((ui), (grid)))                                                               \
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "not a live data grid");                     \
    } while (0)
de_result de_ui_data_grid_set_source(de_ui *ui, de_entity grid,
                                     const de_ui_data_grid_source *source) {
    REQUIRE_GRID(ui, grid);
    de_ui_grid_state *s = state_of(ui, grid);
    s->source = source ? *source : (de_ui_data_grid_source){0};
    s->generation++;
    s->content_epoch++;
    return DE_OK;
}
void de_ui_data_grid_invalidate(de_ui *ui, de_entity grid) {
    if (ensure(ui, grid)) {
        state_of(ui, grid)->generation++;
        state_of(ui, grid)->content_epoch++;
    }
}
f32 de_ui_data_grid_row_height(const de_ui *ui, de_entity grid, u32 row) {
    const de_ui_grid_state *s = state_const(ui, grid);
    const DeUiDataGrid *g = s ? grid_of(ui, grid) : NULL;
    if (!g || !de_entity_alive(ui->world, grid) || row >= g->row_count)
        return 0;
    if (!var_rows(s, g))
        return row_height(g);
    /* DENG-1407: a row outside the measured window is measured now (not cached), so the answer is
     * always the true height. */
    const de_ui_grid_tops *slot = NULL;
    const de_ui_advanced *a = ui->advanced;
    for (u32 i = 0; i < a->grid_tops_count; ++i)
        if (a->grid_tops[i].owner.bits == grid.bits)
            slot = &a->grid_tops[i];
    if (!slot || !slot->valid || row >= slot->hcapacity || slot->valid[row])
        return s->rows_y[row + 1] - s->rows_y[row];
    de_ui *mut = (de_ui *)ui;
    de_text_style font = font_of(mut, grid);
    u32 n = column_count(g);
    f32 wrap[DE_UI_GRID_COLUMN_MAX];
    for (u32 c = 0; c < n; ++c)
        wrap[c] = fmaxf(1.f, s->widths[c] - 2 * CELL_PAD) * ui->scale;
    f32 h = measure_row(mut, &s->source, &font, s->rows_rtl, ui->scale, wrap, n, row_height(g), row);
    return ceilf(h * ui->scale - .001f) / ui->scale;
}
bool de_ui_data_grid_cursor(const de_ui *ui, de_entity grid, de_ui_data_grid_cell *out) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    const DeUiDataGrid *g = s ? grid_of(ui, grid) : NULL;
    bool ok = g && g->row_count && column_count(g);
    if (out)
        *out = ok ? (de_ui_data_grid_cell){s->cursor_row < g->row_count ? s->cursor_row
                                                                        : g->row_count - 1,
                                           s->cursor_column < column_count(g)
                                               ? s->cursor_column
                                               : column_count(g) - 1}
                  : (de_ui_data_grid_cell){0};
    return ok;
}
de_result de_ui_data_grid_set_cursor(de_ui *ui, de_entity grid, de_ui_data_grid_cell cell) {
    REQUIRE_GRID(ui, grid);
    move_cursor(ui, grid, cell.row, cell.column);
    return DE_OK;
}
de_result de_ui_data_grid_select_rows(de_ui *ui, de_entity grid, u32 first, u32 count,
                                      de_ui_grid_select_op op) {
    REQUIRE_GRID(ui, grid);
    if ((u32)op > DE_UI_GRID_TOGGLE)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "unknown data grid selection op");
    bool changed = false;
    de_result r = rows_op(ui, grid, first, (u64)first + count, op, NULL, &changed);
    if (r == DE_OK && changed)
        notify_select(ui, grid);
    return r;
}
de_result de_ui_data_grid_select_columns(de_ui *ui, de_entity grid, u32 first, u32 count,
                                         de_ui_grid_select_op op) {
    REQUIRE_GRID(ui, grid);
    if ((u32)op > DE_UI_GRID_TOGGLE)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "unknown data grid selection op");
    if (columns_op(ui, grid, first, (u64)first + count, op))
        notify_select(ui, grid);
    return DE_OK;
}
void de_ui_data_grid_clear_selection(de_ui *ui, de_entity grid) {
    if (!live(ui, grid))
        return;
    de_ui_grid_state *s = state_of(ui, grid);
    bool changed = s->range_count || s->columns_selected;
    s->range_count = 0;
    s->columns_selected = 0;
    if (changed)
        notify_select(ui, grid);
}
bool de_ui_data_grid_row_selected(const de_ui *ui, de_entity grid, u32 row) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    return s && ranges_contain(s, row);
}
bool de_ui_data_grid_column_selected(const de_ui *ui, de_entity grid, u32 column) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    return s && column < DE_UI_GRID_COLUMN_MAX && (s->columns_selected >> column & 1u);
}
u32 de_ui_data_grid_selected_row_count(const de_ui *ui, de_entity grid) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    u32 total = 0;
    for (u32 i = 0; s && i < s->range_count; ++i)
        total += s->ranges[i].count;
    return total;
}
u32 de_ui_data_grid_selected_ranges(const de_ui *ui, de_entity grid, de_ui_data_grid_range *out,
                                    u32 capacity) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    if (!s)
        return 0;
    u32 n = s->range_count < capacity ? s->range_count : capacity;
    if (out && n)
        memcpy(out, s->ranges, sizeof out[0] * n);
    return s->range_count;
}
u32 de_ui_data_grid_selected_columns(const de_ui *ui, de_entity grid) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    return s ? s->columns_selected : 0;
}
de_result de_ui_data_grid_begin_edit(de_ui *ui, de_entity grid, de_ui_data_grid_cell cell) {
    REQUIRE_GRID(ui, grid);
    const DeUiDataGrid *g = grid_of(ui, grid);
    if (cell.row >= g->row_count || cell.column >= column_count(g))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "data grid cell out of range");
    const de_ui_grid_state *s = state_const(ui, grid);
    if (g->read_only || !(g->column_flags[cell.column] & DE_UI_GRID_COLUMN_EDITABLE) ||
        !s->source.commit)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "data grid cell is not editable");
    if ((s->edit_live || s->edit_pending) && s->edit_row == cell.row &&
        s->edit_column == cell.column)
        return DE_OK;
    /* Opening another editor commits the open one (a rejected value is discarded). */
    if (s->edit_live)
        commit_edit(ui, grid, COMMIT_BLUR);
    move_cursor(ui, grid, cell.row, cell.column);
    de_ui_grid_state *w = state_of(ui, grid);
    w->edit_row = cell.row;
    w->edit_column = cell.column;
    w->edit_pending = true;
    w->edit_error = false;
    return DE_OK;
}
bool de_ui_data_grid_editing(const de_ui *ui, de_entity grid, de_ui_data_grid_cell *out) {
    const de_ui_grid_state *s = live(ui, grid) ? state_const(ui, grid) : NULL;
    bool editing = s && (s->edit_live || s->edit_pending);
    if (out)
        *out = editing ? (de_ui_data_grid_cell){s->edit_row, s->edit_column}
                       : (de_ui_data_grid_cell){0};
    return editing;
}
void de_ui_data_grid_cancel_edit(de_ui *ui, de_entity grid) {
    if (!live(ui, grid))
        return;
    const de_ui_grid_state *s = state_const(ui, grid);
    if (s->edit_live || s->edit_pending)
        close_edit(ui, grid, s->edit_live && de_ui_focused(ui).bits == s->editor.bits);
}
de_ui_grid_sort de_ui_data_grid_next_sort(const DeUiDataGrid *grid, u32 column) {
    if (grid && grid->sort_column == column && grid->sort == DE_UI_GRID_SORT_ASCENDING)
        return DE_UI_GRID_SORT_DESCENDING;
    return DE_UI_GRID_SORT_ASCENDING;
}
