#include "layout_internal.h"
#include <math.h>
#include <string.h>
f32 de_ui__length(de_ui_len length, f32 available, f32 scale, f32 automatic) {
    if (!isfinite(length.value))
        return automatic;
    if (length.unit == DE_UI_PX)
        return length.value * scale;
    if (length.unit == DE_UI_PERCENT)
        return isfinite(available) ? available * length.value * .01f : automatic;
    return automatic;
}
static f32 clamp_axis(f32 value, de_ui_len min, de_ui_len max, f32 available, f32 scale) {
    f32 lo = de_ui__length(min, available, scale, 0),
        hi = de_ui__length(max, available, scale, INFINITY);
    if (hi < lo)
        hi = lo;
    return fmaxf(0, fminf(fmaxf(value, lo), hi));
}
/* Shared by node measuring and de_ui_measure_text, so the editor sees the widget's size. */
static de_result build_text(de_ui *ui, de_str utf8, const de_text_style *source, de_text_align align,
                            f32 wrap, f32 scale, de_text_dir direction, de_text_layout **out) {
    de_text_style style = *source;
    style.size_px = (style.size_px > 0 ? style.size_px : 16) * scale;
    style.letter_spacing *= scale;
    de_text_layout_desc desc = {.utf8 = utf8,
                                .style = &style,
                                .max_width = wrap > 0 && isfinite(wrap) ? wrap : 0,
                                .align = align,
                                .direction = direction};
    return de_text_layout_build(ui->desc.text, &desc, ui->alloc, out);
}
/* LRU stamp for the measure caches (DENG-1399). On wrap every stamp is reset to 1, so the
 * order is lost once in four billion measures; only the eviction choice depends on it. */
static u32 measure_stamp(de_ui *ui) {
    if (ui->measure_clock == UINT32_MAX) {
        for (u32 r = 0; r < ui->record_count; ++r)
            for (u32 i = 0; i < DE_UI_MEASURE_SLOTS; ++i) {
                de_ui_record *record = &ui->records[r];
                if (record->measured[i].used)
                    record->measured[i].used = 1;
                if (record->text_sizes[i].used)
                    record->text_sizes[i].used = 1;
            }
        ui->measure_clock = 1;
    }
    return ++ui->measure_clock;
}
static de_vec2 measure_text_layout(de_ui *ui, const DeUiText *text, f32 wrap,
                                   de_text_dir direction) {
    ++ui->text_measure_calls;
    de_text_layout *layout = NULL;
    if (build_text(ui, de_ui__text_content(ui, text), &text->style, text->align, wrap, ui->scale,
                   direction, &layout) != DE_OK)
        return (de_vec2){0};
    de_vec2 size = de_text_layout_size(layout);
    /* Centered, end-aligned and justified lines make the layout as wide as the wrap width, which
     * made DE_UI_AUTO fill the row (DENG-1378). START in an RTL paragraph is the right edge, so
     * it does too. Content width is the widest visible line. */
    if ((text->align != DE_ALIGN_START || direction == DE_DIR_RTL) && wrap > 0 && isfinite(wrap) &&
        size.x > 0) {
        /* DENG-1399: most paragraphs fit the stack buffer; only longer ones allocate. */
        de_text_line stack[32];
        u32 count = de_text_layout_lines(layout, NULL, 0);
        de_text_line *lines = count <= sizeof stack / sizeof *stack
                                  ? stack
                                  : DE_ALLOC(ui->alloc, (u64)count * sizeof *lines,
                                             _Alignof(de_text_line), DE_MEM_UI);
        if (count && lines) {
            de_text_layout_lines(layout, lines, count);
            f32 widest = 0;
            for (u32 i = 0; i < count; ++i)
                widest = fmaxf(widest, lines[i].width);
            if (lines != stack)
                DE_FREE(ui->alloc, lines, (u64)count * sizeof *lines);
            if (widest > 0 && widest < size.x)
                size.x = widest;
        }
    }
    de_text_layout_free(layout);
    /* DENG-1438: layout rounds a rect to whole pixels, so an AUTO box around 59.02 px of text
     * would get 59 px and the text would wrap when measured again. Round the width up. */
    size.x = ceilf(size.x);
    return size;
}
de_vec2 de_ui__measure_text(de_ui *ui, de_entity entity, de_vec2 available) {
    const DeUiText *text = de_entity_get_const(ui->world, entity, ui->ids.text);
    if (!text || !ui->desc.text || !text->style.font.id)
        return (de_vec2){0};
    /* DENG-1389: measure in the direction the draw list lays the text out in (an RTL node's
     * paragraphs are RTL), or bidi run edges kern differently and an AUTO box wraps. The layout
     * pass resolves the record's direction before it measures (DENG-1388). */
    const u32 index = de_ui__find(ui, entity);
    const de_text_dir direction =
        index != DE_UI_NONE_INDEX && ui->records[index].rtl ? DE_DIR_RTL : DE_DIR_AUTO;
    /* DENG-1399: the size depends on the wrap width only, so reuse it across heights. A dirty
     * record's sizes are stale; de_ui__measure_assigned clears them before it calls us. */
    de_ui_record *record =
        index != DE_UI_NONE_INDEX && !ui->records[index].measure_dirty ? &ui->records[index] : NULL;
    if (!record)
        return measure_text_layout(ui, text, available.x, direction);
    /* DENG-1445: lines break greedily, where the next visible glyph passes the wrap width. Text
     * wrapped at W0 into lines no wider than S.x breaks at the same places, and so has the same
     * size, at any wrap width in [S.x, W0]. Nested squeezed rows measure a leaf at many such
     * widths; this shapes it once for all of them. */
    const bool wraps = available.x > 0 && isfinite(available.x);
    u32 slot = 0;
    for (u32 i = 0; i < DE_UI_MEASURE_SLOTS; ++i) {
        const f32 width = record->text_sizes[i].width;
        if (record->text_sizes[i].used &&
            (width == available.x ||
             (wraps && width > 0 && isfinite(width) && available.x <= width &&
              available.x >= record->text_sizes[i].size.x))) {
            record->text_sizes[i].used = measure_stamp(ui);
            return record->text_sizes[i].size;
        }
        const u32 used = record->text_sizes[i].used, oldest = record->text_sizes[slot].used;
        if (oldest && (!used || used < oldest))
            slot = i;
    }
    de_vec2 size = measure_text_layout(ui, text, available.x, direction);
    record->text_sizes[slot].width = available.x;
    record->text_sizes[slot].size = size;
    record->text_sizes[slot].used = measure_stamp(ui);
    return size;
}
de_result de_ui_measure_text(de_ui *ui, const de_ui_text_measure_desc *desc, de_text_line *lines,
                             u32 capacity, de_ui_text_metrics *out) {
    if (!ui || !desc || !desc->style || !out || (!lines && capacity))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_measure_text: NULL argument");
    if (!isfinite(desc->wrap_width) || desc->wrap_width < 0 || !isfinite(desc->box_height) ||
        desc->box_height < 0 || !isfinite(desc->scale))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_ui_measure_text: wrap_width, box_height or scale is not valid");
    if ((u32)desc->direction > DE_DIR_RTL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_measure_text: direction is not valid");
    if (!ui->desc.text)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_measure_text: the UI has no text system");
    /* ui->scale is zero until the first layout runs. */
    f32 scale = desc->scale > 0 ? desc->scale : ui->scale > 0 ? ui->scale : 1;
    de_text_layout *layout = NULL;
    DE_TRY(build_text(ui, desc->utf8, desc->style, desc->align, desc->wrap_width, scale,
                      desc->direction, &layout));
    de_vec2 size = de_text_layout_size(layout);
    u32 count = de_text_layout_lines(layout, lines, capacity);
    de_text_layout_free(layout);
    *out = (de_ui_text_metrics){
        .size = size,
        .line_height = count ? size.y / count : 0,
        .scale = scale,
        .line_count = count,
        .overflow_x = desc->wrap_width > 0 && size.x > desc->wrap_width + .001f,
        .overflow_y = desc->box_height > 0 && size.y > desc->box_height + .001f};
    return DE_OK;
}
de_vec2 de_ui__measure_image(de_ui *ui, de_entity entity, de_vec2 available) {
    (void)available;
#if DE_HAS_RENDER
    const DeUiImage *image = de_entity_get_const(ui->world, entity, ui->ids.image);
    if (image && ui->desc.renderer) {
        u32 width = 0, height = 0;
        if (de_render_texture_size(ui->desc.renderer, image->texture, &width, &height))
            return (de_vec2){width * fabsf(image->uv_rect.z - image->uv_rect.x) * ui->scale,
                             height * fabsf(image->uv_rect.w - image->uv_rect.y) * ui->scale};
    }
#else
    (void)ui;
    (void)entity;
#endif
    return (de_vec2){0};
}
static de_vec2 measure_node(de_ui_layout *layout, u32 index, de_vec2 available, de_vec2 assigned,
                            u32 axes, bool width_only);
/* A non-wrapping row squeezes its items when they do not fit, and a text item then wraps onto
 * more lines. Measure the container's height at the squeezed widths, as flex.c will lay it out
 * (DENG-1380). Returns the tallest outer child height, or a negative number when nothing is
 * squeezed. DENG-1445: the flex bases are widths only, so finding them does not squeeze the
 * children's own rows; each child's height is then measured once, at its squeezed width. */
static f32 squeezed_row_height(de_ui_layout *layout, u32 index, de_vec2 content) {
    de_ui *ui = layout->ui;
    de_ui_record *record = &ui->records[index];
    if (!isfinite(content.x) || content.x <= 0)
        return -1;
    u32 count = 0;
    f32 used = 0;
    for (u32 c = record->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
        de_ui_record *r = &ui->records[c];
        if (r->node.display == DE_UI_NONE || (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
            continue;
        used += de_ui__measure_width(layout, c, content) +
                de_ui__length(r->node.margin[1], content.x, ui->scale, 0) +
                de_ui__length(r->node.margin[3], content.x, ui->scale, 0);
        ++count;
    }
    if (count < 2)
        return -1;
    used += (count - 1) * record->node.gap * ui->scale;
    if (used <= content.x + .001f)
        return -1;
    f32 *main = DE_ALLOC(&layout->allocator, (u64)count * 2 * sizeof *main, _Alignof(f32), DE_MEM_UI);
    if (!main)
        return -1;
    f32 *minimum = main + count;
    bool *frozen = DE_ALLOC(&layout->allocator, count, _Alignof(bool), DE_MEM_UI);
    if (!frozen)
        return -1;
    u32 n = 0;
    for (u32 c = record->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
        de_ui_record *r = &ui->records[c];
        if (r->node.display == DE_UI_NONE || (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
            continue;
        main[n] = de_ui__measure_width(layout, c, content);
        minimum[n] = fmaxf(0, de_ui__length(r->node.min_width, content.x, ui->scale, 0));
        frozen[n++] = false;
    }
    f32 remaining = content.x - used;
    for (u32 iteration = 0; iteration < count && remaining < -.0001f; ++iteration) {
        f32 total = 0;
        u32 c = record->first_child, i = 0;
        for (; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
            de_ui_record *r = &ui->records[c];
            if (r->node.display == DE_UI_NONE ||
                (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
                continue;
            if (!frozen[i])
                total += fmaxf(0, r->node.shrink) * main[i];
            ++i;
        }
        if (total <= 0)
            break;
        f32 consumed = 0;
        bool clamped = false;
        i = 0;
        for (c = record->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
            de_ui_record *r = &ui->records[c];
            if (r->node.display == DE_UI_NONE ||
                (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
                continue;
            if (!frozen[i]) {
                f32 proposed = main[i] + remaining * fmaxf(0, r->node.shrink) * main[i] / total,
                    value = fmaxf(proposed, minimum[i]);
                consumed += value - main[i];
                main[i] = value;
                if (value != proposed) {
                    frozen[i] = true;
                    clamped = true;
                }
            }
            ++i;
        }
        remaining -= consumed;
        if (!clamped)
            break;
    }
    f32 tallest = 0;
    u32 i = 0;
    for (u32 c = record->first_child; c != DE_UI_NONE_INDEX; c = ui->records[c].next_sibling) {
        de_ui_record *r = &ui->records[c];
        if (r->node.display == DE_UI_NONE || (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
            continue;
        de_vec2 size = de_ui__measure_assigned(layout, c, content, (de_vec2){main[i++], 0}, 1u);
        f32 mt = de_ui__length(r->node.margin[0], content.y, ui->scale, 0),
            mb = de_ui__length(r->node.margin[2], content.y, ui->scale, 0);
        tallest = fmaxf(tallest, size.y + mt + mb);
    }
    return tallest;
}
de_vec2 de_ui__measure(de_ui_layout *layout, u32 index, de_vec2 available) {
    return measure_node(layout, index, available, (de_vec2){0}, 0, false);
}
f32 de_ui__measure_width(de_ui_layout *layout, u32 index, de_vec2 available) {
    return measure_node(layout, index, available, (de_vec2){0}, 0, true).x;
}
de_vec2 de_ui__measure_assigned(de_ui_layout *layout, u32 index, de_vec2 available,
                                de_vec2 assigned, u32 axes) {
    return measure_node(layout, index, available, assigned, axes, false);
}
/* With `width_only`, only the result's x is valid (DENG-1445). A width never depends on a
 * squeeze, which changes heights only, so a width-only measure skips it and measures its
 * children by width too, so the number of widths a node is measured at no longer doubles with
 * each squeezed row above it. A full result also answers a width-only lookup. */
static de_vec2 measure_node(de_ui_layout *layout, u32 index, de_vec2 available, de_vec2 assigned,
                            u32 axes, bool width_only) {
    de_ui *ui = layout->ui;
    de_ui_record *record = &ui->records[index];
    const DeUiNode *node = &record->node;
    if (node->display == DE_UI_NONE)
        return (de_vec2){0};
    /* A leaf has no rows to squeeze, so its full measure costs the same; keep one entry. */
    if (record->first_child == DE_UI_NONE_INDEX)
        width_only = false;
    /* Only the assigned axes take part in the key: the others are not read. */
    if (!(axes & 1u))
        assigned.x = 0;
    if (!(axes & 2u))
        assigned.y = 0;
    if (record->measure_dirty) {
        memset(record->measured, 0, sizeof record->measured);
        memset(record->text_sizes, 0, sizeof record->text_sizes);
        record->measure_dirty = false;
    } else
        for (u32 i = 0; i < DE_UI_MEASURE_SLOTS; ++i) {
            de_ui_measure_slot *slot = &record->measured[i];
            if (slot->used && slot->axes == axes && (width_only || !slot->width_only) &&
                slot->available.x == available.x &&
                slot->available.y == available.y && slot->assigned.x == assigned.x &&
                slot->assigned.y == assigned.y) {
                slot->used = measure_stamp(ui);
                if (!slot->width_only)
                    record->intrinsic = slot->result;
                return slot->result;
            }
        }
    ++ui->stats.nodes_measured;
    f32 top = de_ui__length(node->padding[0], available.y, ui->scale, 0),
        right = de_ui__length(node->padding[1], available.x, ui->scale, 0),
        bottom = de_ui__length(node->padding[2], available.y, ui->scale, 0),
        left = de_ui__length(node->padding[3], available.x, ui->scale, 0);
    f32 border = record->border_width * ui->scale;
    top += border;
    right += border;
    bottom += border;
    left += border;
    de_vec2 intrinsic = {0};
    /* A flex leaf without an intrinsic provider only needs padding/border and authored
     * constraints. Empty grids still measure their declared tracks. */
    if (node->display == DE_UI_FLEX && record->first_child == DE_UI_NONE_INDEX &&
        !record->measure_mask)
        goto dimensions;
    f32 width = de_ui__length(node->width, available.x, ui->scale, available.x),
        height = de_ui__length(node->height, available.y, ui->scale, available.y);
    width = clamp_axis(width, node->min_width, node->max_width, available.x, ui->scale);
    height = clamp_axis(height, node->min_height, node->max_height, available.y, ui->scale);
    if (axes & 1u)
        width = assigned.x;
    if (axes & 2u)
        height = assigned.y;
    de_vec2 content = {fmaxf(0, width - left - right), fmaxf(0, height - top - bottom)};
    for (u32 i = 0; i < ui->measure_count; ++i)
        if (record->measure_mask & (1u << i)) {
            de_vec2 size = ui->measures[i].measure(ui, record->entity, content);
            intrinsic.x = fmaxf(intrinsic.x, size.x);
            intrinsic.y = fmaxf(intrinsic.y, size.y);
        }
    de_vec2 children = {0};
    u32 count = 0;
    /* Wrapped flex: running line (main used, cross max), finished lines (widest, stacked). */
    bool wrapped = node->display == DE_UI_FLEX && node->wrap != DE_UI_NOWRAP;
    f32 wrap_extent = 0, line_main = 0, line_cross = 0, wrap_main_max = 0, wrap_cross = 0;
    u32 line_items = 0, line_total = 0;
    bool row = node->direction == DE_UI_ROW || node->direction == DE_UI_ROW_REVERSE;
    /* A squeezed row's height comes from its children at their squeezed widths, so the plain
     * measure of each child only has to give its width (DENG-1445). A column that wraps breaks
     * its lines by the children's heights, so it needs them in full. */
    f32 squeezed = -1;
    if (!width_only && row && !wrapped && node->display == DE_UI_FLEX)
        squeezed = squeezed_row_height(layout, index, content);
    const bool child_width_only = (width_only && !(wrapped && !row)) || squeezed >= 0;
    for (u32 child = record->first_child; child != DE_UI_NONE_INDEX;
         child = ui->records[child].next_sibling) {
        de_ui_record *r = &ui->records[child];
        if (r->node.display == DE_UI_NONE ||
            (r->component_mask & (DE_UI_HAS_ANCHOR | DE_UI_HAS_POPUP)))
            continue;
        de_vec2 size = measure_node(layout, child, content, (de_vec2){0}, 0, child_width_only);
        f32 mt = de_ui__length(r->node.margin[0], content.y, ui->scale, 0),
            mr = de_ui__length(r->node.margin[1], content.x, ui->scale, 0),
            mb = de_ui__length(r->node.margin[2], content.y, ui->scale, 0),
            ml = de_ui__length(r->node.margin[3], content.x, ui->scale, 0);
        if (wrapped) {
            f32 gap = node->gap * ui->scale, main = (row ? size.x + ml + mr : size.y + mt + mb),
                cross = (row ? size.y + mt + mb : size.x + ml + mr);
            wrap_extent = row ? content.x : content.y;
            if (line_items && line_main + gap + main > wrap_extent + .001f) {
                wrap_main_max = fmaxf(wrap_main_max, line_main);
                wrap_cross += line_cross;
                ++line_total;
                line_main = line_cross = 0;
                line_items = 0;
            }
            line_main += (line_items ? gap : 0) + main;
            line_cross = fmaxf(line_cross, cross);
            ++line_items;
        } else if (node->display == DE_UI_GRID) {
            children.x = fmaxf(children.x, size.x + ml + mr);
            children.y = fmaxf(children.y, size.y + mt + mb);
        } else if (row) {
            children.x += size.x + ml + mr;
            children.y = fmaxf(children.y, size.y + mt + mb);
        } else {
            children.y += size.y + mt + mb;
            children.x = fmaxf(children.x, size.x + ml + mr);
        }
        ++count;
    }
    if (wrapped) {
        if (line_items) {
            wrap_main_max = fmaxf(wrap_main_max, line_main);
            wrap_cross += line_cross;
            ++line_total;
        }
        if (line_total > 1)
            wrap_cross += (line_total - 1) * node->gap * ui->scale;
        children = row ? (de_vec2){wrap_main_max, wrap_cross} : (de_vec2){wrap_cross, wrap_main_max};
    } else if (node->display == DE_UI_GRID)
        children = de_ui__grid_measure(layout, index, content);
    else if (count > 1) {
        if (row)
            children.x += (count - 1) * node->gap * ui->scale;
        else
            children.y += (count - 1) * node->gap * ui->scale;
    }
    if (squeezed >= 0)
        children.y = squeezed;
    intrinsic.x = fmaxf(intrinsic.x, children.x);
    intrinsic.y = fmaxf(intrinsic.y, children.y);
dimensions:
    intrinsic.x = intrinsic.x + left + right;
    intrinsic.y = intrinsic.y + top + bottom;
    intrinsic.x = clamp_axis(de_ui__length(node->width, available.x, ui->scale, intrinsic.x),
                             node->min_width, node->max_width, available.x, ui->scale);
    intrinsic.y = clamp_axis(de_ui__length(node->height, available.y, ui->scale, intrinsic.y),
                             node->min_height, node->max_height, available.y, ui->scale);
    if (axes & 1u)
        intrinsic.x = assigned.x;
    if (axes & 2u)
        intrinsic.y = assigned.y;
    if (!width_only)
        record->intrinsic = intrinsic;
    /* Store in an empty slot, else evict the least recently used one. */
    de_ui_measure_slot *slot = &record->measured[0];
    for (u32 i = 1; i < DE_UI_MEASURE_SLOTS && slot->used; ++i)
        if (!record->measured[i].used || record->measured[i].used < slot->used)
            slot = &record->measured[i];
    *slot = (de_ui_measure_slot){.available = available,
                                 .assigned = assigned,
                                 .result = intrinsic,
                                 .axes = axes,
                                 .width_only = width_only,
                                 .used = measure_stamp(ui)};
    return intrinsic;
}
