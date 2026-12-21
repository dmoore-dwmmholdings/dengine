#include "ui_internal.h"
#include "layout/layout_internal.h"
#include "style/stylesheet_internal.h"
#include "widgets/widgets_internal.h"
#include "widgets/advanced_internal.h"
#include "world/world_internal.h"
#include "a11y/a11y_internal.h"
#if defined(DE_UI_NAVIGATION)
#include "input/focus_internal.h"
#endif
#if defined(DE_UI_BINDING)
#include "binding/binding_internal.h"
#endif
#include <math.h>
#include <string.h>
#include <xxhash.h>
enum { DE_UI_LAYOUT_CHANGE_QUERIES = 9 };
static u32 hash_entity(de_entity entity) {
    u64 v = entity.bits;
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    return (u32)v;
}
u32 de_ui__find(const de_ui *ui, de_entity entity) {
    if (!entity.bits)
        return DE_UI_NONE_INDEX;
    u32 mask = ui->hash_capacity - 1, slot = hash_entity(entity) & mask;
    for (u32 i = 0; i < ui->hash_capacity; ++i) {
        u32 value = ui->hash[slot];
        if (!value)
            return DE_UI_NONE_INDEX;
        if (ui->records[value - 1].entity.bits == entity.bits)
            return value - 1;
        slot = (slot + 1) & mask;
    }
    return DE_UI_NONE_INDEX;
}
/* DENG-1398: linear probing with backward-shift deletion, so the table never holds tombstones and a
 * miss always ends at the first empty slot. */
void de_ui__hash_insert(de_ui *ui, u32 index) {
    u32 mask = ui->hash_capacity - 1, slot = hash_entity(ui->records[index].entity) & mask;
    while (ui->hash[slot])
        slot = (slot + 1) & mask;
    ui->hash[slot] = index + 1;
    ui->records[index].hash_slot = slot;
}
void de_ui__hash_remove(de_ui *ui, u32 index) {
    u32 mask = ui->hash_capacity - 1, hole = ui->records[index].hash_slot, j = hole;
    for (;;) {
        j = (j + 1) & mask;
        u32 value = ui->hash[j];
        if (!value)
            break;
        u32 home = hash_entity(ui->records[value - 1].entity) & mask;
        /* The entry may move into the hole unless its home lies cyclically in (hole, j]. */
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            ui->hash[hole] = value;
            ui->records[value - 1].hash_slot = hole;
            hole = j;
        }
    }
    ui->hash[hole] = 0;
}
/* Slots visited by a lookup of `entity` (a hit or a miss), for tests. */
u32 de_ui__probe_length(const de_ui *ui, de_entity entity) {
    u32 mask = ui->hash_capacity - 1, slot = hash_entity(entity) & mask, n = 1;
    while (ui->hash[slot] && ui->records[ui->hash[slot] - 1].entity.bits != entity.bits &&
           n < ui->hash_capacity) {
        slot = (slot + 1) & mask;
        ++n;
    }
    return n;
}
static u32 insert_record(de_ui *ui, de_entity entity) {
    u32 index = ui->free_count ? ui->free_records[--ui->free_count] : ui->record_count++;
    if (index >= ui->capacity) {
        if (ui->record_count > ui->capacity)
            ui->record_count = ui->capacity;
        DE_FAIL(DE_ERR_OUT_OF_MEMORY, "UI node capacity exceeded");
        /* DENG-1272: the node is skipped, so nothing else says why it is not drawn. */
        ++ui->stats.dropped_nodes;
        if (!ui->capacity_logged) {
            ui->capacity_logged = true;
            DE_WARN(de_log_register_category("ui", DE_LOG_INFO),
                    "UI node capacity %u reached (de_ui_desc.max_nodes): further nodes, and any "
                    "world panel among them, are not laid out or drawn",
                    ui->capacity);
        }
        return DE_UI_NONE_INDEX;
    }
    de_ui_record *record = &ui->records[index];
    memset(record, 0, sizeof *record);
    record->entity = entity;
    record->alive = true;
    record->dirty = record->measure_dirty = true;
    record->first_child = record->next_sibling = DE_UI_NONE_INDEX;
    de_ui__hash_insert(ui, index);
    return index;
}
void de_ui__dirty(de_ui *ui, u32 index) {
    u32 steps = 0;
    while (index != DE_UI_NONE_INDEX && steps++ < ui->capacity) {
        de_ui_record *record = &ui->records[index];
        record->dirty = record->measure_dirty = true;
        index = de_ui__find(ui, record->parent);
    }
}
de_result de_ui__register_measure(de_ui *ui, de_component component, de_ui_measure_fn fn) {
    if (!ui || !component.id || !fn)
        return DE_ERR_INVALID_ARGUMENT;
    for (u32 i = 0; i < ui->measure_count; ++i)
        if (ui->measures[i].component.id == component.id) {
            ui->measures[i].measure = fn;
            return DE_OK;
        }
    if (ui->measure_count == DE_UI_MAX_MEASURES)
        return DE_ERR_OUT_OF_MEMORY;
    ui->measures[ui->measure_count++] = (de_ui_measure_entry){component, fn};
    return DE_OK;
}
de_str de_ui__text_content(de_ui *ui, const DeUiText *text) {
    if (text->loc_id.hash && ui->desc.text) {
        de_str translated = de_loc(ui->desc.text, text->loc_id);
        if (translated.ptr)
            return translated;
    }
    if (text->literal.ptr)
        return text->literal;
    const char *end = memchr(text->text, 0, sizeof text->text);
    if (!end) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "DeUiText.text must terminate within512bytes");
        return (de_str){0};
    }
    return (de_str){text->text, (size_t)(end - text->text)};
}
static void gather(const de_query_chunk *chunk, void *user) {
    de_ui *ui = user;
    const DeUiNode *nodes = chunk->columns[0];
    const DeUiStyle *styles = chunk->columns[5];
    const DeUiText *texts = chunk->columns[7];
    /* Optional columns describe one archetype slice, so presence is shared by every row. */
    u32 mask = 0;
    for (u32 component = 0; component < 7; ++component)
        if (chunk->columns[component + 1])
            mask |= 1u << component;
    u32 measure_mask = 0;
    for (u32 measure = 0; measure < ui->measure_count; ++measure)
        if (de_entity_has(ui->world, chunk->entities[0], ui->measures[measure].component))
            measure_mask |= 1u << measure;
    const bool has_direction =
        ui->ids.direction.id && de_entity_has(ui->world, chunk->entities[0], ui->ids.direction);
    for (u32 i = 0; i < chunk->count; ++i) {
        de_entity entity = chunk->entities[i];
        u32 index = de_ui__find(ui, entity);
        if (index == DE_UI_NONE_INDEX)
            index = insert_record(ui, entity);
        if (index == DE_UI_NONE_INDEX)
            continue;
        de_ui_record *record = &ui->records[index];
        record->seen = ui->frame;
        record->node = nodes[i];
        /* Color, opacity and other paint values do not change geometry. Border
         * width is the style input consumed by measure/arrange, including its
         * default zero when the style component is removed. */
        const DeUiStyle *style = styles ? &styles[i] : NULL;
        const f32 border_width = style ? style->border_width : 0;
        if (border_width != record->border_width) {
            record->border_width = border_width;
            record->dirty = record->measure_dirty = true;
        }
        if (mask != record->component_mask) {
            record->component_mask = mask;
            record->dirty = record->measure_dirty = true;
        }
        if (measure_mask != record->measure_mask) {
            record->measure_mask = measure_mask;
            record->dirty = record->measure_dirty = true;
        }
        de_entity parent = de_entity_parent(ui->world, entity);
        if (parent.bits != record->parent.bits) {
            de_ui__dirty(ui, de_ui__find(ui, record->parent));
            record->parent = parent;
            record->dirty = record->measure_dirty = true;
        }
        /* DENG-1355: a direction change lays the node (and so its subtree) out again. */
        u8 direction_bits = 0;
        if (has_direction) {
            const DeUiDirection *d = de_entity_get_const(ui->world, entity, ui->ids.direction);
            if (d)
                direction_bits = (u8)((d->direction <= DE_UI_DIRECTION_RTL ? d->direction : 0) |
                                      (d->no_mirror ? 4u : 0u) | (d->place_physical ? 8u : 0u));
        }
        if (direction_bits != record->direction_bits) {
            record->direction_bits = direction_bits;
            record->dirty = record->measure_dirty = true;
        }
        record->first_child = record->next_sibling = DE_UI_NONE_INDEX;
        const DeUiText *text = texts ? &texts[i] : NULL;
        if (text) {
            u64 locale_generation =
                text->loc_id.hash && ui->desc.text ? de_loc_generation(ui->desc.text) : 0;
            if (locale_generation != record->locale_generation) {
                record->locale_generation = locale_generation;
                record->dirty = record->measure_dirty = true;
            }
            de_str str = de_ui__text_content(ui, text);
            u64 hash = XXH3_64bits(str.ptr, str.len);
            de_font_metrics metrics = {0};
            if (ui->desc.text && text->style.font.id)
                (void)de_text_font_metrics(ui->desc.text, text->style.font,
                                           text->style.size_px > 0 ? text->style.size_px : 16,
                                           &metrics);
            if (hash != record->text_hash || metrics.generation != record->font_generation) {
                record->text_hash = hash;
                record->font_generation = metrics.generation;
                record->dirty = record->measure_dirty = true;
            }
        }
    }
}
static void changed(const de_query_chunk *chunk, void *user) {
    de_ui *ui = user;
    /* Ancestors are marked by the propagation pass that follows every change query. */
    for (u32 i = 0; i < chunk->count; ++i) {
        u32 index = de_ui__find(ui, chunk->entities[i]);
        if (index != DE_UI_NONE_INDEX)
            ui->records[index].dirty = ui->records[index].measure_dirty = true;
    }
}
/* Marks the ancestors of dirty record `index`. A walk stops at an ancestor that is already
 * dirty: in this index-ordered pass such an ancestor either was propagated already or will be
 * propagated when the pass reaches it, so its own ancestors end up marked either way. */
static void propagate(de_ui *ui, u32 index) {
    u32 steps = 0, parent = de_ui__find(ui, ui->records[index].parent);
    while (parent != DE_UI_NONE_INDEX && steps++ < ui->capacity) {
        de_ui_record *record = &ui->records[parent];
        if (record->dirty && record->measure_dirty)
            return;
        record->dirty = record->measure_dirty = true;
        parent = de_ui__find(ui, record->parent);
    }
}
/* DENG-1388: resolves rtl, keep and mirror for record `index` and its subtree from the parent's
 * values, as de_ui__arrange does, but for hidden subtrees too and before measuring. A node whose
 * values change is laid out and measured again (its text measures in the new direction). */
static void resolve_direction(de_ui *ui, u32 index, bool parent_rtl, bool parent_keep) {
    de_ui_record *record = &ui->records[index];
    const u8 authored = record->direction_bits & 3u;
    const bool no_mirror = (record->direction_bits & 4u) != 0;
    const bool rtl = authored == DE_UI_DIRECTION_INHERIT ? parent_rtl
                                                         : authored == DE_UI_DIRECTION_RTL;
    const bool keep = authored == DE_UI_DIRECTION_INHERIT ? parent_keep || no_mirror : no_mirror;
    if (rtl != record->rtl || keep != record->keep) {
        record->rtl = rtl;
        record->keep = keep;
        record->mirror = rtl && !keep;
        record->dirty = record->measure_dirty = true;
        propagate(ui, index);
    }
    for (u32 child = record->first_child; child != DE_UI_NONE_INDEX;
         child = ui->records[child].next_sibling)
        resolve_direction(ui, child, rtl, keep);
}
static void detach(de_ui *ui) {
    if (ui->world) {
#if defined(DE_UI_BINDING)
        de_ui__binding_detach(ui);
#endif
#if defined(DE_UI_NAVIGATION)
        de_ui__focus_detach(ui);
#endif
        de_ui__a11y_detach(ui);
        de_ui__advanced_detach(ui);
        de_ui__widgets_detach(ui);
        de_ui__style_detach(ui);
#if defined(DE_UI_RETAINED_RENDER)
        de_ui__render_shutdown(ui);
#endif
        if (ui->layout_system.id)
            de_system_remove(ui->world, ui->layout_system);
        if (ui->all_nodes.id)
            de_query_destroy(ui->world, ui->all_nodes);
        if (ui->resource.id)
            de_resource_remove(ui->world, ui->resource);
    }
    ui->world = NULL;
    ui->layout_system = (de_system){0};
    ui->all_nodes = (de_query){0};
    ui->resource = (de_resource_id){0};
    ui->measure_count = 0;
    ui->record_count = ui->free_count = 0;
    if (ui->hash)
        memset(ui->hash, 0, (size_t)ui->hash_capacity * sizeof *ui->hash);
}
de_result de_ui_create(const de_ui_desc *desc, de_ui **out) {
    if (!out)
        return DE_ERR_INVALID_ARGUMENT;
    *out = NULL;
    de_ui_desc d = desc ? *desc : (de_ui_desc){0};
    if (!d.allocator)
        d.allocator = de_heap_allocator();
    if (!isfinite(d.reference_height) || d.reference_height < 0)
        return DE_ERR_INVALID_ARGUMENT;
    if (d.reference_height == 0)
        d.reference_height = 1080;
    u32 capacity = d.max_nodes ? d.max_nodes : 65536;
    if (capacity > 1048576)
        return DE_ERR_INVALID_ARGUMENT;
    de_ui *ui = DE_NEW(d.allocator, de_ui, DE_MEM_UI);
    if (!ui)
        return DE_ERR_OUT_OF_MEMORY;
    memset(ui, 0, sizeof *ui);
    ui->alloc = d.allocator;
    ui->desc = d;
    ui->capacity = capacity;
    ui->hash_capacity = 16;
    while (ui->hash_capacity < capacity * 2)
        ui->hash_capacity *= 2;
    ui->records =
        DE_ALLOC(ui->alloc, (u64)capacity * sizeof *ui->records, _Alignof(de_ui_record), DE_MEM_UI);
    ui->hash =
        DE_ALLOC(ui->alloc, (u64)ui->hash_capacity * sizeof *ui->hash, _Alignof(u32), DE_MEM_UI);
    ui->free_records =
        DE_ALLOC(ui->alloc, (u64)capacity * sizeof *ui->free_records, _Alignof(u32), DE_MEM_UI);
    if (!ui->records || !ui->hash || !ui->free_records ||
        de_arena_create(&(de_arena_desc){.reserve_bytes = 128 * 1024 * 1024}, &ui->scratch) !=
            DE_OK) {
        de_ui_destroy(ui);
        return DE_ERR_OUT_OF_MEMORY;
    }
    memset(ui->records, 0, (size_t)capacity * sizeof *ui->records);
    memset(ui->hash, 0, (size_t)ui->hash_capacity * sizeof *ui->hash);
    ui->scale_cvar =
        de_cvar_register(&(de_cvar_desc){.name = "ui.scale",
                                         .type = DE_CVAR_FLOAT,
                                         .default_number = 1,
                                         .min = .1,
                                         .max = 4,
                                         .help = "Retained UI reference-pixel scale multiplier"});
    ui->width = 1920;
    ui->height = 1080;
    ui->viewport_dirty = true;
    de_result style_result = de_ui__style_init(ui);
    if (style_result != DE_OK) {
        de_ui_destroy(ui);
        return style_result;
    }
#if defined(DE_UI_RETAINED_RENDER)
    de_result render_result = de_ui__render_init(ui);
    if (render_result != DE_OK) {
        de_ui_destroy(ui);
        return render_result;
    }
#endif
    de_result widgets_result = de_ui__widgets_init(ui);
    if (widgets_result != DE_OK) {
        de_ui_destroy(ui);
        return widgets_result;
    }
    de_result advanced_result = de_ui__advanced_init(ui);
    if (advanced_result != DE_OK) {
        de_ui_destroy(ui);
        return advanced_result;
    }
#if defined(DE_UI_NAVIGATION)
    de_result focus_result = de_ui__focus_init(ui);
    if (focus_result != DE_OK) {
        de_ui_destroy(ui);
        return focus_result;
    }
#endif
    de_result a11y_result = de_ui__a11y_init(ui);
    if (a11y_result != DE_OK) {
        de_ui_destroy(ui);
        return a11y_result;
    }
#if defined(DE_UI_BINDING)
    de_result binding_result = de_ui__binding_init(ui);
    if (binding_result != DE_OK) {
        de_ui_destroy(ui);
        return binding_result;
    }
#endif
    *out = ui;
    return DE_OK;
}
void de_ui_destroy(de_ui *ui) {
    if (!ui)
        return;
#if defined(DE_UI_RETAINED_RENDER)
    if (!ui->world)
        de_ui__render_shutdown(ui);
#endif
#if defined(DE_UI_BINDING)
    de_ui__binding_shutdown(ui);
#endif
#if defined(DE_UI_NAVIGATION)
    de_ui__focus_shutdown(ui);
#endif
    de_ui__a11y_shutdown(ui);
    de_ui__advanced_shutdown(ui);
    de_ui__widgets_shutdown(ui);
    de_ui__style_shutdown(ui);
    detach(ui);
    if (ui->scratch)
        de_arena_destroy(ui->scratch);
    if (ui->records)
        DE_FREE(ui->alloc, ui->records, (u64)ui->capacity * sizeof *ui->records);
    if (ui->hash)
        DE_FREE(ui->alloc, ui->hash, (u64)ui->hash_capacity * sizeof *ui->hash);
    if (ui->free_records)
        DE_FREE(ui->alloc, ui->free_records, (u64)ui->capacity * sizeof *ui->free_records);
    DE_FREE(ui->alloc, ui, sizeof *ui);
}
void de_ui_attach(de_ui *ui, de_world *world) {
    if (!ui || ui->world == world)
        return;
    detach(ui);
    if (!world)
        return;
    de_type_id existing_type = de_type_find(de_world_types(world), "de_ui_resource");
    if (existing_type.id) {
        de_resource_id existing = de_resource_find(world, existing_type);
        const de_ui_resource *resource = existing.id ? de_resource_get(world, existing) : NULL;
        if (resource && resource->ui != ui) {
            DE_FAIL(DE_ERR_ALREADY_EXISTS, "world already has a retained UI system");
            return;
        }
    }
    ui->hierarchy = de_builtin_components(world);
    if (!ui->hierarchy.child_of.id)
        return;
    ui->world = world;
    if (de_ui__reflect(ui, world) != DE_OK) {
        detach(ui);
        return;
    }
    de_query_term term = {ui->ids.node, DE_READ};
    /* Keep optional columns in the component-mask order consumed by gather. */
    de_query_term terms[] = {term,
                             {ui->ids.anchor, DE_OPTIONAL_READ},
                             {ui->ids.grid, DE_OPTIONAL_READ},
                             {ui->ids.grid_item, DE_OPTIONAL_READ},
                             {ui->ids.popup, DE_OPTIONAL_READ},
                             {ui->ids.style, DE_OPTIONAL_READ},
                             {ui->ids.image, DE_OPTIONAL_READ},
                             {ui->ids.text, DE_OPTIONAL_READ}};
    de_query_desc all = {.terms = terms, .term_count = sizeof terms / sizeof terms[0]};
    ui->all_nodes = de_query_create(world, &all);
    de_component changes[] = {ui->ids.node,      ui->ids.anchor,         ui->ids.grid,
                              ui->ids.grid_item, ui->ids.popup,          ui->ids.image,
                              ui->ids.text,      ui->hierarchy.child_of, ui->hierarchy.children};
    de_query_desc queries[DE_UI_LAYOUT_CHANGE_QUERIES + 1];
    de_query_filter filters[DE_UI_LAYOUT_CHANGE_QUERIES];
    queries[0] = all;
    for (u32 i = 0; i < DE_UI_LAYOUT_CHANGE_QUERIES; ++i) {
        filters[i] = (de_query_filter){changes[i], DE_CHANGED};
        queries[i + 1] = (de_query_desc){
            .terms = &term, .term_count = 1, .filters = &filters[i], .filter_count = 1};
    }
    de_resource_access resource = {ui->resource, DE_WRITE};
    ui->layout_system =
        de_system_add(world, &(de_system_desc){.name = DE_UI_LAYOUT_SYSTEM,
                                               .schedule = DE_SCHEDULE_POST_UPDATE,
                                               .fn = de_ui__layout_system,
                                               .user = ui,
                                               .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE,
                                               .queries = queries,
                                               .query_count = DE_UI_LAYOUT_CHANGE_QUERIES + 1,
                                               .resources = &resource,
                                               .resource_count = 1});
    if (!ui->all_nodes.id || !ui->layout_system.id) {
        detach(ui);
        return;
    }
    (void)de_ui__register_measure(ui, ui->ids.text, de_ui__measure_text);
    (void)de_ui__register_measure(ui, ui->ids.image, de_ui__measure_image);
    de_ui__style_attach(ui);
#if defined(DE_UI_RETAINED_RENDER)
    de_result render_result = ui->render ? DE_OK : de_ui__render_init(ui);
    if (render_result == DE_OK)
        render_result = de_ui__render_attach(ui);
    if (render_result != DE_OK) {
        detach(ui);
        return;
    }
#endif
    de_ui__widgets_attach(ui);
    de_ui__advanced_attach(ui);
#if defined(DE_UI_NAVIGATION)
    de_ui__focus_attach(ui);
#endif
#if defined(DE_UI_BINDING)
    de_ui__binding_attach(ui);
#endif
    de_ui__a11y_attach(ui);
    ui->viewport_dirty = true;
}
void de_ui_set_viewport(de_ui *ui, u32 width, u32 height, de_window_insets safe) {
    if (!ui)
        return;
    if (width != ui->width || height != ui->height || memcmp(&safe, &ui->safe, sizeof safe))
        ui->viewport_dirty = true;
    ui->width = width;
    ui->height = height;
    ui->safe = safe;
    ui->viewport_override = true;
}
de_ui_layout_stats de_ui_get_layout_stats(const de_ui *ui) {
    return ui ? ui->stats : (de_ui_layout_stats){0};
}
/* One layout pass: gather the nodes through `all`, mark what the `changes` queries report, lay
 * out every root. A preview pass (ui->previewing) keeps the viewport, pixel-art flag and ui.scale
 * the preview set instead of reading the window, renderer and cvar. */
static void layout_pass(de_ui *ui, de_query all, const de_query *changes, u32 change_count) {
    ++ui->frame;
    memset(&ui->stats, 0, sizeof ui->stats);
    if (!ui->previewing && !ui->viewport_override && !ui->desc.pixel_art && !ui->desc.view.id) {
        de_window window = ui->desc.window;
        if (window.id) {
            u32 width = 0, height = 0;
            de_window_size_pixels(window, &width, &height);
            de_window_insets safe = de_window_safe_area(window);
            if (width != ui->width || height != ui->height || memcmp(&safe, &ui->safe, sizeof safe))
                ui->viewport_dirty = true;
            ui->width = width;
            ui->height = height;
            ui->safe = safe;
        }
#if DE_HAS_RENDER
        else if (ui->desc.renderer) {
            u32 width = 0, height = 0;
            de_renderer_output_size(ui->desc.renderer, &width, &height);
            if (width != ui->width || height != ui->height)
                ui->viewport_dirty = true;
            ui->width = width;
            ui->height = height;
        }
#endif
    }
    if (!ui->previewing)
        (void)de_ui__pixel_prepare(ui);
    const f32 ui_scale = ui->previewing && ui->preview_ui_scale > 0
                             ? ui->preview_ui_scale
                             : (f32)de_cvar_float(ui->scale_cvar);
    f32 scale = ui->desc.pixel_art ? fmaxf(1, roundf(ui_scale))
                                   : (f32)ui->height / ui->desc.reference_height * ui_scale;
    if (!isfinite(scale) || scale <= 0)
        scale = 1;
    if (scale != ui->scale)
        ui->viewport_dirty = true;
    ui->scale = scale;
    ui->stats.scale = scale;
    /* DENG-1355: a new root direction (de_ui_set_direction or a locale change) lays out all. */
    const bool default_rtl = de_ui_resolved_direction(ui) == DE_UI_DIRECTION_RTL;
    if (default_rtl != ui->default_rtl)
        ui->viewport_dirty = true;
    ui->default_rtl = default_rtl;
    de_query_each(ui->world, all, gather, ui);
    for (u32 i = 0; i < ui->record_count; ++i) {
        de_ui_record *r = &ui->records[i];
        if (!r->alive)
            continue;
        if (r->seen != ui->frame) {
            de_ui__dirty(ui, de_ui__find(ui, r->parent));
            de_ui__hash_remove(ui, i);
            r->alive = false;
            ui->free_records[ui->free_count++] = i;
            continue;
        }
        ++ui->stats.total_nodes;
        if (ui->viewport_dirty)
            r->dirty = r->measure_dirty = true;
#if DE_HAS_RENDER
        /* A runtime texture measures as zero until its first copy completes; re-measure when the
         * size becomes known or changes (DENG-1145). */
        if (r->measure_mask && ui->desc.renderer &&
            de_entity_has(ui->world, r->entity, ui->ids.image)) {
            const DeUiImage *im = de_entity_get_const(ui->world, r->entity, ui->ids.image);
            u32 w = 0, h = 0;
            if (im)
                (void)de_render_texture_size(ui->desc.renderer, im->texture, &w, &h);
            if (w != r->image_width || h != r->image_height) {
                r->image_width = w;
                r->image_height = h;
                r->dirty = r->measure_dirty = true;
            }
        }
#endif
        u32 last = DE_UI_NONE_INDEX;
        for (de_entity child = de_entity_children_first(ui->world, r->entity); child.bits;
             child = de_entity_children_next(ui->world, child)) {
            u32 index = de_ui__find(ui, child);
            if (index == DE_UI_NONE_INDEX || ui->records[index].seen != ui->frame)
                continue;
            if (last == DE_UI_NONE_INDEX)
                r->first_child = index;
            else
                ui->records[last].next_sibling = index;
            last = index;
        }
    }
    /* DENG-1388: directions are resolved before measuring. Roots, parentless popups and world
     * panels take the UI's direction. */
    for (u32 i = 0; i < ui->record_count; ++i)
        if (ui->records[i].alive && de_ui__find(ui, ui->records[i].parent) == DE_UI_NONE_INDEX)
            resolve_direction(ui, i, default_rtl, false);
    for (u32 i = 0; i < change_count; ++i)
        de_query_each(ui->world, changes[i], changed, ui);
    for (u32 i = 0; i < ui->record_count; ++i)
        if (ui->records[i].alive && ui->records[i].dirty) {
            ui->records[i].measure_dirty = true;
            propagate(ui, i);
        }
    de_arena *arena = de_frame_arena();
    if (!arena) {
        de_arena_reset(ui->scratch);
        arena = ui->scratch;
    }
    de_ui_layout layout = {.ui = ui, .allocator = de_arena_allocator(arena)};
    for (u32 i = 0; i < ui->record_count; ++i)
        if (ui->records[i].alive && ui->records[i].dirty)
            ++ui->stats.dirty_nodes;
    for (u32 i = 0; i < ui->record_count; ++i) {
        de_ui_record *r = &ui->records[i];
        if (!r->alive)
            continue;
        if (de_ui__find(ui, r->parent) == DE_UI_NONE_INDEX &&
            !(r->component_mask & DE_UI_HAS_POPUP)) {
            de_vec4 rect = {0, 0, (f32)ui->width, (f32)ui->height}, absolute;
            f32 previous_scale = ui->scale;
            bool world_root = de_ui__world_root_extent(ui, r->entity, &rect);
            layout.world_root = world_root;
            if (world_root)
                ui->scale = 1;
            /* Roots mirror inside the viewport; a world panel's extent is its own space. */
            layout.rtl = default_rtl;
            layout.keep = false;
            layout.flip = default_rtl && !world_root;
            layout.flip_box = rect;
            if (!world_root && de_ui__absolute(&layout, i, rect, &absolute))
                rect = absolute;
            de_ui__arrange(&layout, i, rect, ui->viewport_dirty);
            ui->scale = previous_scale;
            layout.world_root = false;
        }
    }
    de_ui__popups(&layout);
    ui->viewport_dirty = false;
}
/* ---- Layout direction (DENG-1355) ---- */
static bool ascii_ieq(const char *a, size_t n, const char *b) {
    for (size_t i = 0; i < n; ++i) {
        char c = a[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != b[i])
            return false;
    }
    return b[n] == 0;
}
static bool in_list(const char *s, size_t n, const char *const *list, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (ascii_ieq(s, n, list[i]))
            return true;
    return false;
}
bool de_ui_locale_is_rtl(const char *locale) {
    static const char *const languages[] = {"ar", "arc", "ckb", "dv", "fa", "he", "iw",
                                            "ks", "ps",  "sd",  "ug", "ur", "yi"};
    static const char *const scripts[] = {"arab", "hebr", "thaa", "syrc", "nkoo", "adlm"};
    if (!locale || !locale[0])
        return false;
    const char *language = locale;
    size_t language_len = 0, index = 0;
    int script = -1; /* -1 none, 0 LTR, 1 RTL */
    for (const char *p = locale; *p;) {
        const char *start = p;
        while (*p && *p != '-' && *p != '_')
            ++p;
        size_t n = (size_t)(p - start);
        if (index == 0)
            language_len = n;
        else if (n == 4 && script < 0)
            script = in_list(start, n, scripts, sizeof scripts / sizeof scripts[0]) ? 1 : 0;
        else if (n == 2 && ascii_ieq(start, n, "xb"))
            return true;
        ++index;
        if (*p)
            ++p;
    }
    if (script >= 0)
        return script == 1;
    return in_list(language, language_len, languages, sizeof languages / sizeof languages[0]);
}
void de_ui_set_direction(de_ui *ui, de_ui_layout_direction direction) {
    if (ui && (u32)direction <= DE_UI_DIRECTION_RTL)
        ui->direction = (u8)direction;
}
de_ui_layout_direction de_ui_get_direction(const de_ui *ui) {
    return ui ? (de_ui_layout_direction)ui->direction : DE_UI_DIRECTION_INHERIT;
}
de_ui_layout_direction de_ui_resolved_direction(const de_ui *ui) {
    if (!ui)
        return DE_UI_DIRECTION_LTR;
    if (ui->direction != DE_UI_DIRECTION_INHERIT)
        return (de_ui_layout_direction)ui->direction;
    if (!ui->desc.text)
        return DE_UI_DIRECTION_LTR;
    /* The chosen locale decides, not the published table set: that can lag a switch or fall
     * back to another locale (the en-XB RTL pseudo-locale has no table of its own). */
    de_loc_locale_state st;
    const char *locale = de_loc_locale(ui->desc.text);
    if (de_loc_get_locale_state(ui->desc.text, &st) == DE_OK) {
        if (st.previewing && st.preview[0])
            locale = st.preview;
        else if (st.selected[0])
            locale = st.selected;
    }
    return de_ui_locale_is_rtl(locale) ? DE_UI_DIRECTION_RTL : DE_UI_DIRECTION_LTR;
}
/* DENG-1388: the node's direction now, from the ECS rather than the last layout pass. Walking up,
 * `keep` collects no_mirror up to and including the nearest explicit LTR or RTL, which sets the
 * direction; without one the root takes de_ui_resolved_direction(). The same rule as
 * de_ui__arrange. Returns false for an entity that is not a UI node. */
static bool node_direction(const de_ui *ui, de_entity entity, bool *rtl, bool *keep) {
    *rtl = *keep = false;
    if (!ui || !ui->world || !ui->ids.node.id || !entity.bits ||
        !de_entity_has(ui->world, entity, ui->ids.node))
        return false;
    de_entity e = entity;
    for (u32 depth = 0; depth < 4096 && e.bits && de_entity_has(ui->world, e, ui->ids.node);
         ++depth) {
        const DeUiDirection *d = ui->ids.direction.id
                                     ? de_entity_get_const(ui->world, e, ui->ids.direction)
                                     : NULL;
        if (d) {
            *keep = *keep || d->no_mirror;
            if (d->direction == DE_UI_DIRECTION_LTR || d->direction == DE_UI_DIRECTION_RTL) {
                *rtl = d->direction == DE_UI_DIRECTION_RTL;
                return true;
            }
        }
        e = de_entity_parent(ui->world, e);
    }
    *rtl = de_ui_resolved_direction(ui) == DE_UI_DIRECTION_RTL;
    return true;
}
bool de_ui_node_is_rtl(const de_ui *ui, de_entity entity) {
    bool rtl, keep;
    return node_direction(ui, entity, &rtl, &keep) && rtl;
}
bool de_ui_node_is_mirrored(const de_ui *ui, de_entity entity) {
    bool rtl, keep;
    return node_direction(ui, entity, &rtl, &keep) && rtl && !keep;
}
void de_ui__layout_system(de_system_ctx *ctx) {
    de_ui *ui = ctx->user;
    layout_pass(ui, ctx->queries[0], ctx->queries + 1, DE_UI_LAYOUT_CHANGE_QUERIES);
}
/* The record after `index` in a pre-order walk of the subtree of `root`, or DE_UI_NONE_INDEX. */
static u32 preorder_next(const de_ui *ui, u32 index, u32 root) {
    if (ui->records[index].first_child != DE_UI_NONE_INDEX)
        return ui->records[index].first_child;
    for (u32 steps = 0; index != root && steps <= ui->capacity; ++steps) {
        if (ui->records[index].next_sibling != DE_UI_NONE_INDEX)
            return ui->records[index].next_sibling;
        index = de_ui__find(ui, ui->records[index].parent);
        if (index == DE_UI_NONE_INDEX)
            break;
    }
    return DE_UI_NONE_INDEX;
}
/* DENG-585: hidden when the node or an ancestor has display none (layout skips the subtree). */
static bool hidden(const de_ui *ui, u32 index) {
    for (u32 steps = 0; index != DE_UI_NONE_INDEX && steps <= ui->capacity; ++steps) {
        if (ui->records[index].node.display == DE_UI_NONE)
            return true;
        index = de_ui__find(ui, ui->records[index].parent);
    }
    return false;
}
/* DENG-1221: a world-panel root is laid out at scale 1, not the screen scale. */
static bool in_world_tree(de_ui *ui, u32 index) {
    for (u32 steps = 0; steps <= ui->capacity; ++steps) {
        const u32 parent = de_ui__find(ui, ui->records[index].parent);
        if (parent == DE_UI_NONE_INDEX)
            break;
        index = parent;
    }
    de_vec4 rect;
    return de_ui__world_root_extent(ui, ui->records[index].entity, &rect);
}
static de_result text_overflow(de_ui *ui, u32 index, de_ui_text_overflow *out, bool *overflows) {
    *overflows = false;
    const de_ui_record *record = &ui->records[index];
    const DeUiText *text = de_entity_get_const(ui->world, record->entity, ui->ids.text);
    if (!text || !text->style.font.id || hidden(ui, index))
        return DE_OK;
    const de_str content = de_ui__text_content(ui, text);
    if (!content.len)
        return DE_OK;
    /* The content box exactly as layout computes it for the node's children. */
    const DeUiNode *node = &record->node;
    const de_vec4 rect = node->computed_rect;
    const f32 screen_scale = ui->scale > 0 ? ui->scale : 1,
              scale = in_world_tree(ui, index) ? 1.f : screen_scale, border = record->border_width * scale;
    const f32 top = de_ui__length(node->padding[0], rect.w, scale, 0) + border,
              right = de_ui__length(node->padding[1], rect.z, scale, 0) + border,
              bottom = de_ui__length(node->padding[2], rect.w, scale, 0) + border,
              left = de_ui__length(node->padding[3], rect.z, scale, 0) + border;
    const de_vec2 box = {fmaxf(0, rect.z - left - right), fmaxf(0, rect.w - top - bottom)};
    de_ui_text_metrics m = {0};
    DE_TRY(de_ui_measure_text(ui,
                              &(de_ui_text_measure_desc){.utf8 = content,
                                                         .style = &text->style,
                                                         .align = text->align,
                                                         .wrap_width = box.x,
                                                         .scale = scale,
                                                         .direction = record->rtl ? DE_DIR_RTL
                                                                                  : DE_DIR_AUTO},
                              NULL, 0, &m));
    /* Node rects are rounded to whole pixels: half a pixel is not an overflow. */
    const bool x = m.size.x > box.x + .5f, y = m.size.y > box.y + .5f;
    if (!x && !y)
        return DE_OK;
    *out = (de_ui_text_overflow){record->entity, m.size, box, x, y};
    *overflows = true;
    return DE_OK;
}
de_result de_ui_find_text_overflow(de_ui *ui, de_entity root, de_ui_text_overflow *out,
                                   u32 capacity, u32 *count) {
    if (!ui || !count || (capacity && !out))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_find_text_overflow: NULL argument");
    *count = 0;
    if (!ui->desc.text)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_ui_find_text_overflow: the UI has no text system");
    if (!ui->world || !ui->records)
        return root.bits ? DE_FAIL(DE_ERR_NOT_FOUND, "de_ui_find_text_overflow: no layout yet")
                         : DE_OK;
    u32 first = DE_UI_NONE_INDEX;
    if (root.bits) {
        first = de_ui__find(ui, root);
        if (first == DE_UI_NONE_INDEX || !ui->records[first].alive)
            return DE_FAIL(DE_ERR_NOT_FOUND,
                           "de_ui_find_text_overflow: 0x%016llx is not a laid-out UI node",
                           (unsigned long long)root.bits);
    }
    u32 n = 0;
    for (u32 r = 0; r < ui->record_count; ++r) {
        u32 start = first;
        if (first == DE_UI_NONE_INDEX) {
            /* Every tree: start at each live record without a UI parent. */
            if (!ui->records[r].alive || de_ui__find(ui, ui->records[r].parent) != DE_UI_NONE_INDEX)
                continue;
            start = r;
        }
        for (u32 i = start, steps = 0; i != DE_UI_NONE_INDEX && steps < ui->capacity;
             i = preorder_next(ui, i, start), ++steps) {
            de_ui_text_overflow item;
            bool overflows = false;
            DE_TRY(text_overflow(ui, i, &item, &overflows));
            if (overflows) {
                if (n < capacity)
                    out[n] = item;
                ++n;
            }
        }
        if (first != DE_UI_NONE_INDEX)
            break;
    }
    *count = n;
    return DE_OK;
}
de_result de_ui_layout_preview(de_ui *ui, de_entity root, const de_ui_preview_viewport *viewport,
                               de_ui_preview_rect *out, u32 capacity, u32 *count, f32 *scale) {
    if (!ui || !viewport || !count || (capacity && !out))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_layout_preview: NULL argument");
    *count = 0;
    if (!ui->world || !ui->all_nodes.id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_layout_preview: the UI is not attached");
    if (!viewport->width || !viewport->height || !isfinite(viewport->ui_scale))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_ui_layout_preview: the viewport needs a width, a height and a finite "
                       "ui_scale");
    if (!root.bits || !de_entity_alive(ui->world, root) ||
        !de_entity_has(ui->world, root, ui->ids.node))
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_ui_layout_preview: 0x%016llx is not a UI node",
                       (unsigned long long)root.bits);
    const u32 width = ui->width, height = ui->height;
    const de_window_insets safe = ui->safe;
    const bool override = ui->viewport_override, pixel_art = ui->desc.pixel_art;
    ui->width = viewport->width;
    ui->height = viewport->height;
    ui->safe = viewport->safe;
    ui->viewport_override = true;
    ui->desc.pixel_art = viewport->pixel_art;
    ui->preview_ui_scale = viewport->ui_scale;
    ui->previewing = true;
    ui->viewport_dirty = true;
    layout_pass(ui, ui->all_nodes, NULL, 0);
    if (scale)
        *scale = ui->scale;
    u32 n = 0;
    const u32 first = de_ui__find(ui, root);
    for (u32 i = first; i != DE_UI_NONE_INDEX && n < ui->capacity; i = preorder_next(ui, i, first)) {
        if (n < capacity)
            out[n] = (de_ui_preview_rect){ui->records[i].entity, ui->records[i].node.computed_rect};
        ++n;
    }
    *count = n;
    /* Lay out again at the live viewport, so every computed_rect is what the frame left. */
    ui->width = width;
    ui->height = height;
    ui->safe = safe;
    ui->viewport_override = override;
    ui->desc.pixel_art = pixel_art;
    ui->preview_ui_scale = 0;
    ui->previewing = false;
    ui->viewport_dirty = true;
    layout_pass(ui, ui->all_nodes, NULL, 0);
    return DE_OK;
}
