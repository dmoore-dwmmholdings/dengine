#include "layout_internal.h"
#include <math.h>
typedef struct flex_item {
    u32 index;
    f32 main, cross, basis, before, after, cross_before, cross_after, minimum, maximum, grow,
        shrink;
    de_ui_align align;
    bool cross_auto, frozen;
} flex_item;
typedef struct flex_line {
    u32 first, count;
    f32 cross, offset;
} flex_line;
static f32 clamp(f32 value, f32 low, f32 high) {
    return fmaxf(low, fminf(value, fmaxf(low, high)));
}
void de_ui__flex(de_ui_layout *layout, u32 index, de_vec4 content) {
    de_ui *ui = layout->ui;
    de_ui_record *parent = &ui->records[index];
    DeUiNode *node = &parent->node;
    bool wrap = node->wrap != DE_UI_NOWRAP, wrap_reverse = node->wrap == DE_UI_WRAP_REVERSE;
    bool row = node->direction == DE_UI_ROW || node->direction == DE_UI_ROW_REVERSE,
         reverse = node->direction == DE_UI_ROW_REVERSE || node->direction == DE_UI_COLUMN_REVERSE;
    u32 capacity = 0;
    for (u32 c = parent->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling)
        ++capacity;
    if (!capacity)
        return;
    flex_item *items =
        DE_ALLOC(&layout->allocator, (u64)capacity * sizeof *items, _Alignof(flex_item), DE_MEM_UI);
    if (!items)
        return;
    flex_line *lines = DE_ALLOC(&layout->allocator, (u64)capacity * sizeof *lines,
                                _Alignof(flex_line), DE_MEM_UI);
    if (!lines)
        return;
    u32 count = 0;
    f32 extent = row ? content.z : content.w, cross_extent = row ? content.w : content.z,
        gap = node->gap * ui->scale;
    for (u32 c = parent->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
        de_ui_record *record = &ui->records[c];
        DeUiNode *child = &record->node;
        if (child->display == DE_UI_NONE) {
            de_ui__arrange(layout, c, (de_vec4){0}, false);
            continue;
        }
        if (record->component_mask & DE_UI_HAS_POPUP)
            continue;
        de_vec4 absolute;
        if (de_ui__absolute(layout, c, content, &absolute)) {
            de_ui__arrange(layout, c, absolute, false);
            continue;
        }
        /* DENG-1445: a row reads only the item's width here; its height is measured below at
         * the distributed width. A width-only measure does not squeeze nested rows. */
        de_vec2 preferred =
            row ? (de_vec2){de_ui__measure_width(layout, c, (de_vec2){content.z, content.w}), 0}
                : de_ui__measure(layout, c, (de_vec2){content.z, content.w});
        f32 margin[4];
        for (u32 edge = 0; edge < 4; ++edge)
            margin[edge] = de_ui__length(child->margin[edge], (edge & 1) ? content.z : content.w,
                                         ui->scale, 0);
        u32 before = row ? (reverse ? 1 : 3) : (reverse ? 2 : 0),
            after = row ? (reverse ? 3 : 1) : (reverse ? 0 : 2);
        flex_item item = {.index = c,
                          .main = row ? preferred.x : preferred.y,
                          .cross = row ? preferred.y : preferred.x,
                          .before = margin[before],
                          .after = margin[after],
                          .cross_before = margin[row ? (wrap_reverse ? 2 : 0) : (wrap_reverse ? 1 : 3)],
                          .cross_after = margin[row ? (wrap_reverse ? 0 : 2) : (wrap_reverse ? 3 : 1)],
                          .grow = fmaxf(0, child->grow),
                          .shrink = fmaxf(0, child->shrink),
                          .align = child->align_self == DE_UI_ALIGN_AUTO ? node->align_items
                                                                         : child->align_self,
                          .cross_auto = (row ? child->height : child->width).unit == DE_UI_AUTO};
        item.minimum = fmaxf(
            0, de_ui__length(row ? child->min_width : child->min_height, extent, ui->scale, 0));
        item.maximum =
            de_ui__length(row ? child->max_width : child->max_height, extent, ui->scale, INFINITY);
        item.main = clamp(item.main, item.minimum, item.maximum);
        item.basis = item.main;
        items[count++] = item;
    }
    if (!count)
        return;
    /* Break into lines at the hypothetical main sizes (CSS flex-wrap). */
    u32 line_count = 0;
    {
        f32 line_used = 0;
        for (u32 i = 0; i < count; ++i) {
            f32 outer = items[i].main + items[i].before + items[i].after;
            flex_line *line = line_count ? &lines[line_count - 1] : NULL;
            if (!line || (wrap && line_used + gap + outer > extent + .001f)) {
                lines[line_count++] = (flex_line){.first = i};
                line = &lines[line_count - 1];
                line_used = 0;
            }
            line_used += (line->count ? gap : 0) + outer;
            ++line->count;
        }
    }
    f32 cross_gap = gap;
    for (u32 l = 0; l < line_count; ++l) {
        flex_line *line = &lines[l];
        flex_item *li = items + line->first;
        u32 n = line->count;
        f32 used = (n - 1) * gap;
        for (u32 i = 0; i < n; ++i)
            used += li[i].main + li[i].before + li[i].after;
        f32 remaining = extent - used;
        bool growing = remaining >= 0;
        for (u32 iteration = 0; iteration < n && fabsf(remaining) > .0001f; ++iteration) {
            f32 total = 0;
            for (u32 i = 0; i < n; ++i)
                if (!li[i].frozen)
                    total += growing ? li[i].grow : li[i].shrink * li[i].basis;
            if (total <= 0)
                break;
            f32 consumed = 0;
            bool clamped = false;
            for (u32 i = 0; i < n; ++i) {
                flex_item *item = &li[i];
                if (item->frozen)
                    continue;
                f32 weight = growing ? item->grow : item->shrink * item->basis;
                f32 proposed = item->main + remaining * weight / total,
                    value = clamp(proposed, item->minimum, item->maximum);
                consumed += value - item->main;
                item->main = value;
                if (value != proposed) {
                    item->frozen = true;
                    clamped = true;
                }
            }
            remaining -= consumed;
            if (!clamped)
                break;
        }
        if (!wrap) {
            line->cross = cross_extent;
            continue;
        }
        /* The line's cross size is its tallest outer item at its resolved main size. */
        f32 tallest = 0;
        for (u32 i = 0; i < n; ++i) {
            flex_item *item = &li[i];
            DeUiNode *child = &ui->records[item->index].node;
            f32 cross_space = fmaxf(0, cross_extent - item->cross_before - item->cross_after);
            de_vec2 assigned =
                row ? (de_vec2){item->main, cross_space} : (de_vec2){cross_space, item->main};
            de_vec2 measured = de_ui__measure_assigned(
                layout, item->index, (de_vec2){content.z, content.w}, assigned, row ? 1u : 2u);
            f32 cross = row ? measured.y : measured.x;
            f32 cross_min = de_ui__length(row ? child->min_height : child->min_width, cross_extent,
                                          ui->scale, 0),
                cross_max = de_ui__length(row ? child->max_height : child->max_width, cross_extent,
                                          ui->scale, INFINITY);
            item->cross = clamp(cross, fmaxf(0, cross_min), cross_max);
            tallest = fmaxf(tallest, item->cross + item->cross_before + item->cross_after);
        }
        line->cross = tallest;
    }
    /* align-content: distribute the cross free space between lines. */
    f32 line_pen = 0;
    if (wrap) {
        f32 lines_total = (line_count - 1) * cross_gap;
        for (u32 l = 0; l < line_count; ++l)
            lines_total += lines[l].cross;
        f32 free = cross_extent - lines_total;
        switch (node->align_content) {
        case DE_UI_ALIGN_CENTER:
            line_pen = free * .5f;
            break;
        case DE_UI_ALIGN_END:
            line_pen = free;
            break;
        case DE_UI_ALIGN_SPACE_BETWEEN:
            if (free > 0 && line_count > 1)
                cross_gap += free / (line_count - 1);
            break;
        case DE_UI_ALIGN_SPACE_AROUND:
            if (free > 0) {
                f32 extra = free / line_count;
                cross_gap += extra;
                line_pen = extra * .5f;
            } else
                line_pen = free * .5f;
            break;
        case DE_UI_ALIGN_STRETCH:
            if (free > 0)
                for (u32 l = 0; l < line_count; ++l)
                    lines[l].cross += free / line_count;
            break;
        default:
            break;
        }
    }
    for (u32 l = 0; l < line_count; ++l) {
        flex_line *line = &lines[l];
        flex_item *li = items + line->first;
        u32 n = line->count;
        line->offset = line_pen;
        line_pen += line->cross + cross_gap;
        f32 line_gap = gap;
        f32 used = (n - 1) * gap;
        for (u32 i = 0; i < n; ++i)
            used += li[i].main + li[i].before + li[i].after;
        f32 free = fmaxf(0, extent - used), pen = 0;
        if (node->justify == DE_UI_ALIGN_CENTER)
            pen = free * .5f;
        else if (node->justify == DE_UI_ALIGN_END)
            pen = free;
        else if (node->justify == DE_UI_ALIGN_SPACE_BETWEEN && n > 1)
            line_gap += free / (n - 1);
        else if (node->justify == DE_UI_ALIGN_SPACE_AROUND) {
            f32 extra = free / n;
            line_gap += extra;
            pen = extra * .5f;
        }
        for (u32 i = 0; i < n; ++i) {
            flex_item *item = &li[i];
            DeUiNode *child = &ui->records[item->index].node;
            /* Re-measure text at its distributed width so AUTO height follows wrapping. */
            f32 cross_space = fmaxf(0, line->cross - item->cross_before - item->cross_after);
            de_vec2 assigned =
                row ? (de_vec2){item->main, cross_space} : (de_vec2){cross_space, item->main};
            u32 axes = row ? 1u : 2u;
            if (item->align == DE_UI_ALIGN_STRETCH && item->cross_auto)
                axes |= row ? 2u : 1u;
            de_vec2 measured = de_ui__measure_assigned(
                layout, item->index, (de_vec2){content.z, content.w}, assigned, axes);
            item->cross = row ? measured.y : measured.x;
            if (item->align == DE_UI_ALIGN_STRETCH && item->cross_auto)
                item->cross = cross_space;
            f32 cross_min = de_ui__length(row ? child->min_height : child->min_width,
                                          cross_extent, ui->scale, 0),
                cross_max = de_ui__length(row ? child->max_height : child->max_width,
                                          cross_extent, ui->scale, INFINITY);
            item->cross = clamp(item->cross, fmaxf(0, cross_min), cross_max);
            f32 cross = line->offset + item->cross_before, extra = cross_space - item->cross;
            if (item->align == DE_UI_ALIGN_CENTER)
                cross += extra * .5f;
            else if (item->align == DE_UI_ALIGN_END)
                cross += extra;
            if (wrap_reverse)
                cross = cross_extent - cross - item->cross;
            f32 main = reverse ? extent - pen - item->before - item->main : pen + item->before;
            de_vec4 rect =
                row ? (de_vec4){content.x + main, content.y + cross, item->main, item->cross}
                    : (de_vec4){content.x + cross, content.y + main, item->cross, item->main};
            de_ui__arrange(layout, item->index, rect, false);
            pen += item->before + item->main + item->after + line_gap;
        }
    }
}
