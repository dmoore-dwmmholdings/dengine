#include "stylesheet_internal.h"
#include "core/de_bitset.h"
#if defined(DE_UI_BINDING)
#include "ui/binding/binding_internal.h"
#endif
#include <math.h>
#include <string.h>
static const char *const widget_names[] = {"panel",   "button",   "toggle", "slider", "text",
                                           "image",   "progress", "input",  "scroll", "dropdown",
                                           "tooltip", "list",     "tabs",   "tree",   "canvas",
                                           "color_picker", "data_grid", "node_graph"};
static u32 state_bits(const DeUiInteractionState *s) {
    return s ? (s->hovered ? 1u : 0u) | (s->focused ? 2u : 0u) | (s->pressed ? 4u : 0u) |
                   (s->disabled ? 8u : 0u)
             : 0u;
}
static void collect(const de_query_chunk *chunk, void *user) {
    de_ui_style_system *state = user;
    for (u32 i = 0; i < chunk->count && state->entity_count < state->ui->capacity; ++i)
        state->entities[state->entity_count++] = chunk->entities[i];
}
static de_ui_style_cache *cached(de_ui_style_system *state, de_entity entity, bool create) {
    if (!create && !state->cache_used)
        return NULL;
    u64 h = entity.bits;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    u32 mask = state->ui->hash_capacity - 1, index = (u32)h & mask;
    de_ui_style_cache *reuse = NULL;
    for (u32 i = 0; i <= mask; ++i, index = (index + 1) & mask) {
        de_ui_style_cache *cache = &state->cache[index];
        if (cache->entity.bits == entity.bits)
            return cache;
        if (!cache->entity.bits) {
            if (!create)
                return NULL;
            if (!reuse) {
                reuse = cache;
                ++state->cache_used;
            }
            break;
        }
        /* A dead entity's slot is reusable, but the live entry may sit further along the chain. */
        if (!reuse && create && !de_entity_alive(state->ui->world, cache->entity))
            reuse = cache;
    }
    if (!reuse)
        return NULL;
    memset(reuse, 0, sizeof *reuse);
    reuse->entity = entity;
    return reuse;
}
void de_ui__style_tween_sample(de_ui_style_system *state, de_entity entity, de_component component,
                               u32 offset, f32 value) {
    de_ui_style_cache *cache = cached(state, entity, false);
    if (!cache)
        return;
    u8 *dst = NULL;
    if (component.id == state->ui->ids.style.id && offset + sizeof value <= sizeof(DeUiStyle))
        dst = (u8 *)&cache->applied_style + offset;
    else if (component.id == state->ui->ids.node.id && offset + sizeof value <= sizeof(DeUiNode))
        dst = (u8 *)&cache->applied_node + offset;
    else if (component.id == state->ui->ids.text.id && offset >= offsetof(DeUiText, style) &&
             offset + sizeof value <= offsetof(DeUiText, style) + sizeof(de_text_style))
        dst = (u8 *)&cache->applied_text + offset - offsetof(DeUiText, style);
    if (dst)
        memcpy(dst, &value, sizeof value);
}
static u32 property_size(const de_ui_style_property *p) {
    return p->kind == DE_UI_PROP_COLOR || p->kind == DE_UI_PROP_VEC4 ? sizeof(de_vec4)
           : p->kind == DE_UI_PROP_LENGTH                            ? sizeof(de_ui_len)
           : p->kind == DE_UI_PROP_EDGES                             ? sizeof(de_ui_len) * 4
                                                                     : sizeof(f32);
}
static u8 *target(const de_ui_style_property *p, DeUiNode *node, DeUiStyle *style,
                  de_text_style *text) {
    return (p->target == DE_UI_TARGET_NODE    ? (u8 *)node
            : p->target == DE_UI_TARGET_STYLE ? (u8 *)style
                                              : (u8 *)text) +
           p->offset;
}
static void restore_authored(de_ui_style_cache *cache, DeUiNode *node, DeUiStyle *style,
                             de_text_style *text, u32 mask) {
    /* A pin made after rules applied: the node's current value is the explicit one. */
    const u32 pinned = cache->pinned_mask;
    for (u32 pending = cache->applied_mask | mask | pinned; pending; pending &= pending - 1u) {
        const u32 p = de__bitset_ctz64(pending);
        const de_ui_style_property *property = &de_ui__style_properties[p];
        u32 bytes = property_size(property);
        u8 *current = target(property, node, style, text),
           *base = target(property, &cache->authored_node, &cache->authored_style,
                          &cache->authored_text),
           *applied =
               target(property, &cache->applied_node, &cache->applied_style, &cache->applied_text);
        if ((pinned & (1u << p)) || !(cache->applied_mask & (1u << p)) ||
            memcmp(current, applied, bytes))
            memcpy(base, current, bytes);
        memcpy(current, base, bytes);
    }
}
static void apply_value(de_ui *ui, const de_ui_style_property *p, const de_ui_style_value *value,
                        DeUiNode *node, DeUiStyle *style, de_text_style *text) {
    u8 *dst = target(p, node, style, text);
    switch (p->kind) {
    case DE_UI_PROP_LENGTH: {
        de_ui_len l = {value->unit, value->number[0]};
        memcpy(dst, &l, sizeof l);
        break;
    }
    case DE_UI_PROP_EDGES:
        for (u32 i = 0; i < 4; ++i) {
            de_ui_len l = {DE_UI_PX, value->number[i]};
            memcpy(dst + i * sizeof l, &l, sizeof l);
        }
        break;
    case DE_UI_PROP_ASSET: {
        u32 handle = 0;
        if (ui->desc.assets)
            handle = p->target == DE_UI_TARGET_TEXT
                         ? de_asset_font(ui->desc.assets, value->asset).id
                         : de_asset_texture(ui->desc.assets, value->asset).id;
        memcpy(dst, &handle, sizeof handle);
        break;
    }
    case DE_UI_PROP_COLOR:
    case DE_UI_PROP_VEC4:
        memcpy(dst, value->number, sizeof(de_vec4));
        break;
    default:
        memcpy(dst, value->number, sizeof(f32));
        break;
    }
}
static void transition(de_ui_style_system *state, de_entity entity, const de_ui_style_property *p,
                       const void *from, const void *to, f32 seconds, de_ui_easing easing) {
    de_ui *ui = state->ui;
    de_component component = p->target == DE_UI_TARGET_STYLE  ? ui->ids.style
                             : p->target == DE_UI_TARGET_NODE ? ui->ids.node
                                                              : ui->ids.text;
    u32 base = p->offset + (p->target == DE_UI_TARGET_TEXT ? offsetof(DeUiText, style) : 0);
    if (!de_entity_has(ui->world, entity, component))
        return;
    u32 count = p->kind == DE_UI_PROP_COLOR || p->kind == DE_UI_PROP_VEC4 ? 4
                : p->kind == DE_UI_PROP_EDGES                             ? 4
                                                                          : 1;
    if (p->kind == DE_UI_PROP_ASSET)
        return;
    if (p->kind == DE_UI_PROP_LENGTH &&
        ((const de_ui_len *)from)->unit != ((const de_ui_len *)to)->unit)
        return;
    for (u32 i = 0; i < count; ++i) {
        u32 sub = p->kind == DE_UI_PROP_LENGTH  ? offsetof(de_ui_len, value)
                  : p->kind == DE_UI_PROP_EDGES ? i * sizeof(de_ui_len) + offsetof(de_ui_len, value)
                                                : i * sizeof(f32);
        f32 a, b;
        memcpy(&a, (const u8 *)from + sub, sizeof a);
        memcpy(&b, (const u8 *)to + sub, sizeof b);
        if (a == b)
            continue;
        u8 *dst = de_entity_get(ui->world, entity, component);
        memcpy(dst + base + sub, &a, sizeof a);
        (void)de_ui__tween_field(state, entity, component, base + sub, b, seconds, easing, true);
    }
}
/* A small direct-mapped memo keyed by (widget, class, state, revision) serves mixed trees,
 * where a one-entry memo missed on almost every node. It is fixed-size, so there are no
 * per-frame allocations, and it never shares authored values, bindings, component handles or
 * tween ownership. */
static const de_ui_style_cascade *cascade_for(de_ui_style_system *state, u32 type,
                                              de_name class_name, u32 bits) {
    u32 key = type * 0x9e3779b1u ^ (u32)class_name.hash * 0x85ebca6bu ^ bits * 0xc2b2ae35u;
    key ^= key >> 15;
    de_ui_style_cascade *result = &state->cascades[key % DE_UI_STYLE_CASCADES];
    if (result->revision == state->revision && result->widget == type &&
        result->class_name.hash == class_name.hash && result->state == bits)
        return result;
    const de_name widget_name =
        de_name_from(widget_names[type < DE_UI_STYLE_COUNT(widget_names) ? type : 0]);
    memset(result, 0, sizeof *result);
    result->revision = state->revision;
    result->widget = type;
    result->class_name = class_name;
    result->state = bits;
    result->easing = DE_UI_EASE_LINEAR;
    i32 best[24];
    for (u32 i = 0; i < DE_UI_STYLE_COUNT(best); ++i)
        best[i] = -1;
    i32 motion_specificity = -1;
    for (u32 s = 0; s < state->sheet_count; ++s) {
        de_ui_style_sheet_slot *slot = &state->sheets[s];
        for (u32 r = 0; r < slot->sheet->rule_count; ++r) {
            de_ui_style_rule *rule = &slot->sheet->rules[r];
            ++state->cascade_rules_visited;
            if ((rule->widget.hash && rule->widget.hash != widget_name.hash) ||
                (rule->class_name.hash && rule->class_name.hash != class_name.hash) ||
                (rule->state && (bits & rule->state) != rule->state))
                continue;
            result->matches = true;
            de_ui_compiled_rule *compiled = &slot->compiled[r];
            for (u32 pending = compiled->mask; pending; pending &= pending - 1u) {
                const u32 p = de__bitset_ctz64(pending);
                if ((i32)rule->specificity >= best[p]) {
                    result->mask |= 1u << p;
                    best[p] = (i32)rule->specificity;
                    result->winning[p] = compiled->values[p];
                }
            }
            if ((compiled->has_transition || compiled->has_easing) &&
                (i32)rule->specificity >= motion_specificity) {
                motion_specificity = (i32)rule->specificity;
                if (compiled->has_transition)
                    result->duration = compiled->transition;
                if (compiled->has_easing)
                    result->easing = compiled->easing;
            }
        }
    }
    return result;
}
static void resolve(de_ui_style_system *state, de_entity entity) {
    de_ui *ui = state->ui;
    const DeUiNode *current_node = de_entity_get_const(ui->world, entity, ui->ids.node);
    if (!current_node)
        return;
    const DeUiWidgetType *widget = de_entity_get_const(ui->world, entity, state->widget);
    u32 type = widget ? (u32)widget->type : DE_UI_WIDGET_PANEL;
    const DeUiInteractionState *interaction = de_entity_get_const(ui->world, entity, ui->ids.state);
    u32 bits = state_bits(interaction);
#if defined(DE_UI_NAVIGATION)
    /* Logical focus remains available to editors while mouse mode suppresses only its ring.
     * Keep explicitly authored focus states working when navigation owns no focused entity. */
    if (de_ui_focused(ui).bits == entity.bits && !de_ui_focus_visible(ui))
        bits &= ~2u;
#endif
    /* DENG-1406: the unchanged check comes first, so a steady frame never runs the cascade.
     * It compares every input of cascade_for (widget, class, state bits, sheet/theme revision)
     * plus the binding revision. Pins and tweens reset cache->revision, so they miss here. */
    u64 binding_revision = 0;
    bool binding_known = false;
    de_ui_style_cache *cache = cached(state, entity, false);
    if (cache) {
#if defined(DE_UI_BINDING)
        binding_revision = de_ui__binding_style(ui, entity, NULL);
#endif
        binding_known = true;
        if (cache->initialized && cache->class_name.hash == current_node->style_class.hash &&
            cache->widget == type && cache->state == bits && cache->revision == state->revision &&
            cache->binding_revision == binding_revision)
            return;
    }
    const de_ui_style_cascade *cascade = cascade_for(state, type, current_node->style_class, bits);
    /* Untouched nodes with no matching rules need no authored/applied snapshot. Existing
     * caches must still resolve when their last matching rule disappears. */
    cache = cached(state, entity, cascade->matches);
    if (!cache)
        return;
    if (!binding_known) {
#if defined(DE_UI_BINDING)
        binding_revision = de_ui__binding_style(ui, entity, NULL);
#endif
    }
    /* A restyle replaces prior automatic motion, including properties that no longer have
     * a winning rule or now have zero duration. Explicit API tweens keep their ownership. */
    for (u32 t = 0; state->active_tweens && t < DE_UI_STYLE_TWEENS; ++t)
        if (state->tweens[t].active && state->tweens[t].stylesheet &&
            state->tweens[t].entity.bits == entity.bits)
            state->tweens[t].active = false;
    ++state->entities_restyled;
    DeUiNode node = *current_node;
    DeUiStyle style = {.opacity = 1, .text_color = {1, 1, 1, 1}};
    const DeUiStyle *current_style = de_entity_get_const(ui->world, entity, ui->ids.style);
    if (current_style)
        style = *current_style;
    de_text_style text = {0};
    const DeUiText *current_text = de_entity_get_const(ui->world, entity, ui->ids.text);
    if (current_text)
        text = current_text->style;
    DeUiNode before_node = node;
    DeUiStyle before_style = style;
    de_text_style before_text = text;
    if (!cache->initialized) {
        cache->authored_node = node;
        cache->authored_style = style;
        cache->authored_text = text;
    }
    const u32 pinned = cache->pinned_mask;
    const u32 cascade_mask = cascade->mask & ~pinned;
    u32 mask = cascade_mask;
    /* Bindings can override style fields outside the stylesheet mask. Preserve their
     * authored baseline, including the frame where a binding is removed. */
    if (binding_revision)
        mask = ((1u << de_ui__style_property_count) - 1) & ~pinned;
    if (cache->initialized)
        restore_authored(cache, &node, &style, &text, mask);
    cache->applied_mask = mask;
    for (u32 pending = cascade_mask; pending; pending &= pending - 1u) {
        const u32 p = de__bitset_ctz64(pending);
        apply_value(ui, &de_ui__style_properties[p], &cascade->winning[p], &node, &style, &text);
    }
#if defined(DE_UI_BINDING)
    (void)de_ui__binding_style(ui, entity, &style);
#endif
    if (memcmp(&node, &before_node, sizeof node))
        *(DeUiNode *)de_entity_get(ui->world, entity, ui->ids.node) = node;
    /* Absent style already means these defaults. Avoid moving neutral panels to a new
     * archetype just to publish an identical value (the common large-tree case). */
    const DeUiStyle default_style = {.opacity = 1, .text_color = {1, 1, 1, 1}};
    if (!current_style && memcmp(&style, &default_style, sizeof style)) {
        DeUiStyle *dst = de_entity_add(ui->world, entity, ui->ids.style);
        if (dst)
            *dst = style;
    } else if (current_style && memcmp(&style, &before_style, sizeof style))
        *(DeUiStyle *)de_entity_get(ui->world, entity, ui->ids.style) = style;
    if (current_text && memcmp(&text, &before_text, sizeof text)) {
        DeUiText *dst = de_entity_get(ui->world, entity, ui->ids.text);
        dst->style = text;
    }
    if (cache->initialized && cascade->duration > 0)
        for (u32 p = 0; p < de_ui__style_property_count; ++p) {
            const de_ui_style_property *property = &de_ui__style_properties[p];
            transition(state, entity, property,
                       target(property, &before_node, &before_style, &before_text),
                       target(property, &node, &style, &text), cascade->duration, cascade->easing);
        }
    cache->initialized = true;
    cache->class_name = node.style_class;
    cache->widget = type;
    cache->state = bits;
    cache->revision = state->revision;
    cache->binding_revision = binding_revision;
    /* Only controlled fields participate in the next authored-vs-applied comparison.
     * Newly controlled fields capture their current authored value in restore_authored(),
     * so copying unrelated node/layout/text bytes here just dirties the large cache. */
    for (u32 pending = mask; pending; pending &= pending - 1u) {
        const u32 p = de__bitset_ctz64(pending);
        const de_ui_style_property *property = &de_ui__style_properties[p];
        memcpy(target(property, &cache->applied_node, &cache->applied_style, &cache->applied_text),
               target(property, &node, &style, &text), property_size(property));
    }
}
bool de_ui__style_class_colors(de_ui *ui, u32 widget, const char *class_name, de_vec4 *background,
                               de_vec4 *border_color, de_vec4 *text_color) {
    if (!ui || !ui->style || !class_name)
        return false;
    const de_ui_style_cascade *cascade =
        cascade_for(ui->style, widget, de_name_from(class_name), 0);
    DeUiNode node = {0};
    DeUiStyle style = {.opacity = 1, .text_color = {1, 1, 1, 1}};
    de_text_style text = {0};
    bool any = false;
    for (u32 pending = cascade->mask; pending; pending &= pending - 1u) {
        const u32 p = de__bitset_ctz64(pending);
        const de_ui_style_property *property = &de_ui__style_properties[p];
        if (property->target != DE_UI_TARGET_STYLE || property->kind != DE_UI_PROP_COLOR)
            continue;
        de_vec4 *out = !strcmp(property->name, "background")     ? background
                       : !strcmp(property->name, "border_color") ? border_color
                       : !strcmp(property->name, "text_color")   ? text_color
                                                                 : NULL;
        if (!out)
            continue;
        apply_value(ui, property, &cascade->winning[p], &node, &style, &text);
        memcpy(out, target(property, &node, &style, &text), sizeof *out);
        any = true;
    }
    return any;
}
/* DENG-1350: like de_ui__style_class_colors, but only rules that name `class_name` count. A bare
 * widget rule (for example the sheet's "scroll" surface) is left out, so a part that has its own
 * default colour keeps it until a sheet styles the class. Rules with a state are left out. */
bool de_ui__style_class_colors_only(de_ui *ui, u32 widget, const char *class_name,
                                    de_vec4 *background, de_vec4 *border_color,
                                    de_vec4 *text_color) {
    if (!ui || !ui->style || !class_name)
        return false;
    de_ui_style_system *state = ui->style;
    const de_name cls = de_name_from(class_name);
    const de_name widget_name =
        de_name_from(widget_names[widget < DE_UI_STYLE_COUNT(widget_names) ? widget : 0]);
    static const char *const names[] = {"background", "border_color", "text_color"};
    de_vec4 *outs[] = {background, border_color, text_color};
    i32 best[3] = {-1, -1, -1};
    bool any = false;
    DeUiNode node = {0};
    DeUiStyle style = {.opacity = 1, .text_color = {1, 1, 1, 1}};
    de_text_style text = {0};
    for (u32 sh = 0; sh < state->sheet_count; ++sh) {
        const de_ui_style_sheet_slot *slot = &state->sheets[sh];
        for (u32 r = 0; r < slot->sheet->rule_count; ++r) {
            const de_ui_style_rule *rule = &slot->sheet->rules[r];
            if (rule->class_name.hash != cls.hash || rule->state ||
                (rule->widget.hash && rule->widget.hash != widget_name.hash))
                continue;
            for (u32 pending = slot->compiled[r].mask; pending; pending &= pending - 1u) {
                const u32 p = de__bitset_ctz64(pending);
                const de_ui_style_property *property = &de_ui__style_properties[p];
                if (property->target != DE_UI_TARGET_STYLE || property->kind != DE_UI_PROP_COLOR)
                    continue;
                for (u32 k = 0; k < 3; ++k) {
                    if (!outs[k] || strcmp(property->name, names[k]) ||
                        (i32)rule->specificity < best[k])
                        continue;
                    best[k] = (i32)rule->specificity;
                    apply_value(ui, property, &slot->compiled[r].values[p], &node, &style, &text);
                    memcpy(outs[k], target(property, &node, &style, &text), sizeof *outs[k]);
                    any = true;
                }
            }
        }
    }
    return any;
}
static bool property_index(const char *name, u32 *out) {
    for (u32 p = 0; name && p < de_ui__style_property_count; ++p)
        if (!strcmp(de_ui__style_properties[p].name, name)) {
            *out = p;
            return true;
        }
    return false;
}
de_result de_ui_pin_style(de_ui *ui, de_entity e, const char *property, bool pinned) {
    u32 p;
    if (!ui || !ui->style || !property_index(property, &p) || !de_entity_alive(ui->world, e))
        return DE_ERR_INVALID_ARGUMENT;
    de_ui_style_cache *cache = cached(ui->style, e, pinned);
    if (!cache)
        return pinned ? DE_ERR_OUT_OF_MEMORY : DE_OK;
    const u32 bit = 1u << p;
    if (!!(cache->pinned_mask & bit) == pinned)
        return DE_OK;
    cache->pinned_mask = pinned ? cache->pinned_mask | bit : cache->pinned_mask & ~bit;
    cache->revision = 0; /* Force a restyle next tick. */
    return DE_OK;
}
de_result de_ui_set_background(de_ui *ui, de_entity e, de_vec4 color) {
    if (!ui || !ui->style || !de_entity_alive(ui->world, e))
        return DE_ERR_INVALID_ARGUMENT;
    DeUiStyle *style = de_entity_get(ui->world, e, ui->ids.style);
    if (!style)
        style = de_entity_add(ui->world, e, ui->ids.style);
    if (!style)
        return DE_ERR_OUT_OF_MEMORY;
    style->background = color;
    return de_ui_pin_style(ui, e, "background", true);
}
void de_ui__style_tick(de_system_ctx *ctx) {
    de_ui_style_system *state = ctx->user;
    state->entities_restyled = 0;
    state->cascade_rules_visited = 0;
    de_ui__sheets_refresh(state);
    state->entity_count = 0;
    if (state->sheet_count)
        de_query_each(state->ui->world, ctx->queries[0], collect, state);
    for (u32 i = 0; i < state->entity_count; ++i)
        resolve(state, state->entities[i]);
    de_ui__tweens_tick(state, ctx->dt);
}
de_ui_style_stats de_ui_get_style_stats(const de_ui *ui) {
    return ui && ui->style
               ? (de_ui_style_stats){ui->style->entities_restyled, ui->style->active_tweens,
                                   ui->style->cascade_rules_visited}
               : (de_ui_style_stats){0};
}
de_result de_ui__style_init(de_ui *ui) {
    de_ui_style_system *state = DE_NEW(ui->alloc, de_ui_style_system, DE_MEM_UI);
    if (!state)
        return DE_ERR_OUT_OF_MEMORY;
    memset(state, 0, sizeof *state);
    state->ui = ui;
    ui->style = state;
    state->cache = DE_ALLOC(ui->alloc, (u64)ui->hash_capacity * sizeof *state->cache,
                            _Alignof(de_ui_style_cache), DE_MEM_UI);
    state->entities = DE_ALLOC(ui->alloc, (u64)ui->capacity * sizeof *state->entities,
                               _Alignof(de_entity), DE_MEM_UI);
    state->tweens = DE_ALLOC(ui->alloc, (u64)DE_UI_STYLE_TWEENS * sizeof *state->tweens,
                             _Alignof(de_ui_property_tween), DE_MEM_UI);
    if (!state->cache || !state->entities || !state->tweens)
        return DE_ERR_OUT_OF_MEMORY;
    memset(state->cache, 0, (size_t)ui->hash_capacity * sizeof *state->cache);
    memset(state->tweens, 0, (size_t)DE_UI_STYLE_TWEENS * sizeof *state->tweens);
    state->revision = 1;
    return de_ui__style_asset_register(ui->desc.assets);
}
void de_ui__style_detach(de_ui *ui) {
    if (!ui->style)
        return;
    if (ui->world && ui->style->system.id)
        de_system_remove(ui->world, ui->style->system);
    ui->style->system = (de_system){0};
    if (ui->style->cache)
        memset(ui->style->cache, 0, (size_t)ui->hash_capacity * sizeof *ui->style->cache);
    ui->style->cache_used = 0;
    if (ui->style->tweens)
        memset(ui->style->tweens, 0, (size_t)DE_UI_STYLE_TWEENS * sizeof *ui->style->tweens);
}
void de_ui__style_shutdown(de_ui *ui) {
    de_ui_style_system *state = ui->style;
    if (!state)
        return;
    de_ui__style_detach(ui);
    de_ui__sheets_shutdown(state);
    if (state->cache)
        DE_FREE(ui->alloc, state->cache, (u64)ui->hash_capacity * sizeof *state->cache);
    if (state->entities)
        DE_FREE(ui->alloc, state->entities, (u64)ui->capacity * sizeof *state->entities);
    if (state->tweens)
        DE_FREE(ui->alloc, state->tweens, (u64)DE_UI_STYLE_TWEENS * sizeof *state->tweens);
    DE_FREE(ui->alloc, state, sizeof *state);
    ui->style = NULL;
}
void de_ui__style_attach(de_ui *ui) {
    de_type_registry *types = de_world_types(ui->world);
    static const de_enum_value values[] = {
        {"panel", DE_UI_WIDGET_PANEL},       {"button", DE_UI_WIDGET_BUTTON},
        {"toggle", DE_UI_WIDGET_TOGGLE},     {"slider", DE_UI_WIDGET_SLIDER},
        {"text", DE_UI_WIDGET_TEXT},         {"image", DE_UI_WIDGET_IMAGE},
        {"progress", DE_UI_WIDGET_PROGRESS}, {"input", DE_UI_WIDGET_INPUT},
        {"scroll", DE_UI_WIDGET_SCROLL},     {"dropdown", DE_UI_WIDGET_DROPDOWN},
        {"tooltip", DE_UI_WIDGET_TOOLTIP},   {"list", DE_UI_WIDGET_LIST},
        {"tabs", DE_UI_WIDGET_TABS},         {"tree", DE_UI_WIDGET_TREE},
        {"canvas", DE_UI_WIDGET_CANVAS},     {"color_picker", DE_UI_WIDGET_COLOR_PICKER},
        {"data_grid", DE_UI_WIDGET_DATA_GRID},
        {"node_graph", DE_UI_WIDGET_NODE_GRAPH}};
    if (!de_type_find(types, "de_ui_widget_type").id &&
        de_enum_register(types, "de_ui_widget_type", values, DE_UI_STYLE_COUNT(values), false) !=
            DE_OK)
        return;
    static const de_field_info fields[] = {
        DE_FIELD_EX(DeUiWidgetType, type, DE_FK_ENUM, DE_FIELD_SERIALIZE | DE_FIELD_SNAPSHOT,
                    {0, 17, NULL, "Widget selector tag", "de_ui_widget_type", 0})};
    de_type_id id = de_type_find(types, "DeUiWidgetType");
    if (!id.id && de_type_register_ex(types,
                                      &(de_type_desc){.name = "DeUiWidgetType",
                                                      .size = sizeof(DeUiWidgetType),
                                                      .align = _Alignof(DeUiWidgetType),
                                                      .version = 1,
                                                      .is_pod = true,
                                                      .fields = fields,
                                                      .field_count = 1},
                                      &id, NULL) != DE_OK)
        return;
    ui->style->widget = de_component_register(ui->world, id, DE_COMP_SERIALIZE | DE_COMP_SNAPSHOT);
    de_query_term term = {ui->ids.node, DE_READ};
    de_query_desc query = {.terms = &term, .term_count = 1};
    const char *before[] = {DE_UI_LAYOUT_SYSTEM};
    ui->style->system = de_system_add(
        ui->world, &(de_system_desc){.name = DE_UI_STYLE_SYSTEM,
                                     .schedule = DE_SCHEDULE_POST_UPDATE,
                                     .fn = de_ui__style_tick,
                                     .user = ui->style,
                                     .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE,
                                     .queries = &query,
                                     .query_count = 1,
                                     .before = before,
                                     .before_count = 1});
}
