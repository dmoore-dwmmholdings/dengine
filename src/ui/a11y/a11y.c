/* DENG-1327: the accessibility tree of a de_ui. Platform-neutral: it maps UI nodes to
 * de_a11y_node (roles, labels, actions, value, focus) and hands the result to a platform bridge
 * (de_platform_a11y; VoiceOver on macOS) when one is attached. */
#include "a11y_internal.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include <string.h>
#include <xxhash.h>

#define NO_LABEL UINT32_MAX

static de_ui_a11y *state(const de_ui *ui) {
    return ui ? ui->a11y : NULL;
}

de_result de_ui__a11y_init(de_ui *ui) {
    de_ui_a11y *a = DE_NEW(ui->alloc, de_ui_a11y, DE_MEM_UI);
    if (!a)
        return DE_ERR_OUT_OF_MEMORY;
    memset(a, 0, sizeof *a);
    a->ui = ui;
    a->pixels_per_point = 1.f;
    ui->a11y = a;
    return DE_OK;
}

void de_ui__a11y_shutdown(de_ui *ui) {
    de_ui_a11y *a = state(ui);
    if (!a)
        return;
    de_platform_a11y_destroy(a->bridge);
    if (a->nodes)
        DE_FREE(ui->alloc, a->nodes, (u64)a->node_capacity * sizeof *a->nodes);
    if (a->label_offset)
        DE_FREE(ui->alloc, a->label_offset, (u64)a->node_capacity * sizeof *a->label_offset);
    if (a->hint_offset)
        DE_FREE(ui->alloc, a->hint_offset, (u64)a->node_capacity * sizeof *a->hint_offset);
    if (a->stack)
        DE_FREE(ui->alloc, a->stack, (u64)a->stack_capacity * sizeof *a->stack);
    if (a->chars)
        DE_FREE(ui->alloc, a->chars, a->chars_capacity);
    DE_FREE(ui->alloc, a, sizeof *a);
    ui->a11y = NULL;
}

static bool grow_nodes(de_ui_a11y *a, u32 want) {
    if (want <= a->node_capacity)
        return true;
    const de_allocator *al = a->ui->alloc;
    u32 cap = a->node_capacity ? a->node_capacity : 32;
    while (cap < want)
        cap *= 2;
    de_a11y_node *nodes = DE_ALLOC(al, (u64)cap * sizeof *nodes, _Alignof(de_a11y_node), DE_MEM_UI);
    u32 *offsets = DE_ALLOC(al, (u64)cap * sizeof *offsets, _Alignof(u32), DE_MEM_UI);
    u32 *hints = DE_ALLOC(al, (u64)cap * sizeof *hints, _Alignof(u32), DE_MEM_UI);
    if (!nodes || !offsets || !hints) {
        if (nodes)
            DE_FREE(al, nodes, (u64)cap * sizeof *nodes);
        if (offsets)
            DE_FREE(al, offsets, (u64)cap * sizeof *offsets);
        if (hints)
            DE_FREE(al, hints, (u64)cap * sizeof *hints);
        return false;
    }
    if (a->count) {
        memcpy(nodes, a->nodes, (size_t)a->count * sizeof *nodes);
        memcpy(offsets, a->label_offset, (size_t)a->count * sizeof *offsets);
        memcpy(hints, a->hint_offset, (size_t)a->count * sizeof *hints);
    }
    if (a->hint_offset)
        DE_FREE(al, a->hint_offset, (u64)a->node_capacity * sizeof *a->hint_offset);
    a->hint_offset = hints;
    if (a->nodes)
        DE_FREE(al, a->nodes, (u64)a->node_capacity * sizeof *a->nodes);
    if (a->label_offset)
        DE_FREE(al, a->label_offset, (u64)a->node_capacity * sizeof *a->label_offset);
    a->nodes = nodes;
    a->label_offset = offsets;
    a->node_capacity = cap;
    return true;
}
static bool grow_stack(de_ui_a11y *a, u32 want) {
    if (want <= a->stack_capacity)
        return true;
    u32 cap = a->stack_capacity ? a->stack_capacity : 32;
    while (cap < want)
        cap *= 2;
    de_ui_a11y_item *stack = DE_REALLOC(a->ui->alloc, a->stack,
                                        (u64)a->stack_capacity * sizeof *stack,
                                        (u64)cap * sizeof *stack, _Alignof(de_ui_a11y_item),
                                        DE_MEM_UI);
    if (!stack)
        return false;
    a->stack = stack;
    a->stack_capacity = cap;
    return true;
}
/* Appends `len` bytes and a NUL; returns the offset. Growing moves the buffer: node label
 * pointers are set only after the walk. */
static u32 add_chars(de_ui_a11y *a, const char *text, size_t len) {
    u64 need = (u64)a->chars_used + len + 1;
    if (need > a->chars_capacity) {
        u32 cap = a->chars_capacity ? a->chars_capacity : 512;
        while (cap < need)
            cap *= 2;
        char *chars = DE_REALLOC(a->ui->alloc, a->chars, a->chars_capacity, cap, 1, DE_MEM_UI);
        if (!chars)
            return NO_LABEL;
        a->chars = chars;
        a->chars_capacity = cap;
    }
    u32 at = a->chars_used;
    memcpy(a->chars + at, text, len);
    a->chars[at + len] = 0;
    a->chars_used = (u32)need;
    return at;
}

static bool has(const de_ui *ui, de_entity e, de_component c) {
    return c.id && de_entity_has(ui->world, e, c);
}
static de_ui_widget_type tag_of(const de_ui *ui, de_entity e, bool *found) {
    const DeUiWidgetType *tag = de_entity_get_const(ui->world, e, ui->style->widget);
    *found = tag != NULL;
    return tag ? tag->type : DE_UI_WIDGET_PANEL;
}
/* The role of a node, or -1 when it is not part of the tree. */
static int role_of(const de_ui *ui, de_entity e, const DeUiAccessible *acc, bool has_text) {
    if (acc && acc->role > DE_A11Y_ROLE_CHECKBOX)
        return DE_A11Y_ROLE_GROUP;
    if (acc && acc->role)
        return (int)acc->role;
    bool tagged;
    de_ui_widget_type tag = tag_of(ui, e, &tagged);
    if (has(ui, e, ui->widgets->button) || (tagged && tag == DE_UI_WIDGET_BUTTON))
        return DE_A11Y_ROLE_BUTTON;
    if (has(ui, e, ui->widgets->toggle) || (tagged && tag == DE_UI_WIDGET_TOGGLE))
        return DE_A11Y_ROLE_CHECKBOX;
    if (has(ui, e, ui->widgets->slider) || (tagged && tag == DE_UI_WIDGET_SLIDER))
        return DE_A11Y_ROLE_SLIDER;
    if (has(ui, e, ui->advanced->list) || (tagged && tag == DE_UI_WIDGET_LIST))
        return DE_A11Y_ROLE_LIST;
    if (has_text)
        return DE_A11Y_ROLE_TEXT;
    return acc && acc->label[0] ? DE_A11Y_ROLE_GROUP : -1;
}

static de_str own_text(de_ui *ui, de_entity e) {
    const DeUiText *text = de_entity_get_const(ui->world, e, ui->ids.text);
    if (de_ui__input_placeholder_shown(ui, e))
        return (de_str){0}; /* the placeholder is the hint, never the value (DENG-1347) */
    return text ? de_ui__text_content(ui, text) : (de_str){0};
}
/* First non-empty text in the subtree of record `index` (the node itself excluded). */
static de_str first_text(de_ui *ui, u32 index) {
    u32 root = index, at = ui->records[index].first_child;
    for (u32 steps = 0; at != DE_UI_NONE_INDEX && steps <= ui->record_count * 2u; ++steps) {
        const de_ui_record *r = &ui->records[at];
        if (r->alive && r->node.display != DE_UI_NONE) {
            de_str text = own_text(ui, r->entity);
            if (text.ptr && text.len)
                return text;
            if (r->first_child != DE_UI_NONE_INDEX) {
                at = r->first_child;
                continue;
            }
        }
        while (at != DE_UI_NONE_INDEX && ui->records[at].next_sibling == DE_UI_NONE_INDEX) {
            at = de_ui__find(ui, ui->records[at].parent);
            if (at == root)
                return (de_str){0};
        }
        if (at != DE_UI_NONE_INDEX)
            at = ui->records[at].next_sibling;
    }
    return (de_str){0};
}

static u64 mix(u64 h, u64 v) {
    return (h ^ v) * 0x100000001b3ull + (h >> 29);
}
static u64 mix_f(u64 h, f32 v) {
    u32 bits;
    memcpy(&bits, &v, sizeof bits);
    return mix(h, bits);
}

/* Emits record `index` into the tree when it has a role; returns its id, or 0. */
static bool emit(de_ui_a11y *a, u32 index, const de_ui_a11y_ctx *ctx, u64 focused, u64 *hash,
                 u64 *emitted_id, bool *suppress) {
    de_ui *ui = a->ui;
    const de_ui_record *r = &ui->records[index];
    de_entity e = r->entity;
    const DeUiAccessible *acc = de_entity_get_const(ui->world, e, a->accessible);
    de_str text = own_text(ui, e);
    bool has_text = text.ptr && text.len;
    if (ctx->suppress_text && has_text && !(acc && (acc->role || acc->label[0])))
        return false; /* consumed as the label of the control above */
    int role = role_of(ui, e, acc, has_text);
    de_str hint = de_ui__input_placeholder(ui, e);
    if (role < 0 && hint.len)
        role = DE_A11Y_ROLE_TEXT; /* an empty input with a placeholder still has a node */
    if (role < 0)
        return false;
    if (a->count >= a->node_capacity && !grow_nodes(a, a->count + 1))
        return false;
    de_a11y_node *n = &a->nodes[a->count];
    memset(n, 0, sizeof *n);
    n->id = e.bits;
    n->parent = ctx->parent;
    n->role = (de_a11y_role)role;
    bool disabled = ctx->disabled;
    if (role == DE_A11Y_ROLE_BUTTON) {
        const DeUiButton *b = de_entity_get_const(ui->world, e, ui->widgets->button);
        disabled = disabled || (b && b->disabled);
    }
    const DeUiInteractionState *st = de_entity_get_const(ui->world, e, ui->ids.state);
    disabled = disabled || (st && st->disabled);
    if (disabled)
        n->flags |= DE_A11Y_DISABLED;
    if (e.bits == focused)
        n->flags |= DE_A11Y_FOCUSED;
    switch (role) {
    case DE_A11Y_ROLE_BUTTON:
        n->actions = DE_A11Y_ACTION_PRESS;
        break;
    case DE_A11Y_ROLE_CHECKBOX: {
        n->actions = DE_A11Y_ACTION_PRESS;
        const DeUiToggle *t = de_entity_get_const(ui->world, e, ui->widgets->toggle);
        if (t && t->on)
            n->flags |= DE_A11Y_CHECKED;
        break;
    }
    case DE_A11Y_ROLE_SLIDER: {
        n->actions = DE_A11Y_ACTION_INCREMENT | DE_A11Y_ACTION_DECREMENT;
        const DeUiSlider *s = de_entity_get_const(ui->world, e, ui->widgets->slider);
        if (s) {
            n->flags |= DE_A11Y_HAS_VALUE;
            n->value = s->value;
            n->min = s->min;
            n->max = s->max;
        }
        break;
    }
    default:
        break;
    }
    n->x = r->node.computed_rect.x;
    n->y = r->node.computed_rect.y;
    n->w = r->node.computed_rect.z;
    n->h = r->node.computed_rect.w;
    /* Label: the explicit one, else the node's own text, else the first text below it. */
    const char *label = NULL;
    size_t length = 0;
    if (acc && acc->label[0]) {
        label = acc->label;
        length = strnlen(acc->label, sizeof acc->label);
    } else if (has_text) {
        label = text.ptr;
        length = text.len;
    } else if (role != DE_A11Y_ROLE_TEXT && role != DE_A11Y_ROLE_GROUP) {
        de_str below = first_text(ui, index);
        label = below.ptr;
        length = below.len;
    }
    u32 offset = NO_LABEL;
    if (label && length)
        offset = add_chars(a, label, length);
    a->label_offset[a->count] = offset;
    u32 hint_at = hint.len ? add_chars(a, hint.ptr, hint.len) : NO_LABEL;
    a->hint_offset[a->count] = hint_at;
    u64 h = *hash;
    h = mix(h, n->id);
    h = mix(h, n->parent);
    h = mix(h, (u64)n->role | (u64)n->actions << 8 | (u64)n->flags << 16);
    h = mix_f(h, n->x), h = mix_f(h, n->y), h = mix_f(h, n->w), h = mix_f(h, n->h);
    h = mix_f(h, n->value), h = mix_f(h, n->min), h = mix_f(h, n->max);
    if (offset != NO_LABEL)
        h = mix(h, XXH3_64bits(a->chars + offset, length));
    if (hint_at != NO_LABEL)
        h = mix(h, XXH3_64bits(a->chars + hint_at, hint.len) ^ 0x4849ull);
    *hash = h;
    ++a->count;
    *emitted_id = n->id;
    *suppress = role == DE_A11Y_ROLE_BUTTON || role == DE_A11Y_ROLE_CHECKBOX ||
                role == DE_A11Y_ROLE_SLIDER;
    (void)acc;
    return true;
}

static de_result build(de_ui_a11y *a, u64 *hash_out) {
    de_ui *ui = a->ui;
    a->count = 0;
    a->chars_used = 0;
    u64 focused = de_ui_focused(ui).bits, hash = mix(0xcbf29ce484222325ull, 0);
    if (!grow_stack(a, ui->record_count + 2))
        return DE_ERR_OUT_OF_MEMORY;
    for (u32 root = 0; root < ui->record_count; ++root) {
        const de_ui_record *rr = &ui->records[root];
        if (!rr->alive || de_ui__find(ui, rr->parent) != DE_UI_NONE_INDEX)
            continue;
        u32 top = 0;
        a->stack[top++] = (de_ui_a11y_item){root, {0, false, false}};
        while (top) {
            de_ui_a11y_item item = a->stack[--top];
            const de_ui_record *r = &ui->records[item.index];
            if (r->next_sibling != DE_UI_NONE_INDEX && item.index != root)
                a->stack[top++] = (de_ui_a11y_item){r->next_sibling, item.ctx};
            if (!r->alive || r->node.display == DE_UI_NONE)
                continue;
            const DeUiAccessible *acc = de_entity_get_const(ui->world, r->entity, a->accessible);
            if (acc && acc->hidden)
                continue;
            de_ui_a11y_ctx child = item.ctx;
            u64 id = 0;
            bool suppress = false;
            if (emit(a, item.index, &item.ctx, focused, &hash, &id, &suppress)) {
                child.parent = id;
                child.disabled = (a->nodes[a->count - 1].flags & DE_A11Y_DISABLED) != 0;
                child.suppress_text = child.suppress_text || suppress;
            }
            if (r->first_child != DE_UI_NONE_INDEX)
                a->stack[top++] = (de_ui_a11y_item){r->first_child, child};
        }
    }
    for (u32 i = 0; i < a->count; ++i)
        a->nodes[i].label =
            a->label_offset[i] == NO_LABEL ? NULL : a->chars + a->label_offset[i];
    for (u32 i = 0; i < a->count; ++i)
        a->nodes[i].hint = a->hint_offset[i] == NO_LABEL ? NULL : a->chars + a->hint_offset[i];
    *hash_out = mix(hash, a->count);
    return DE_OK;
}

static f32 window_scale(de_window w) {
    if (!w.id)
        return 1.f;
    u32 pw = 0, ph = 0, tw = 0, th = 0;
    de_window_size_pixels(w, &pw, &ph);
    de_window_size_points(w, &tw, &th);
    return pw && tw ? (f32)pw / (f32)tw : 1.f;
}

de_result de_ui_a11y_update(de_ui *ui, bool *changed) {
    de_ui_a11y *a = state(ui);
    if (changed)
        *changed = false;
    if (!a || !ui->world)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_a11y_update: no attached UI");
    u64 hash = 0;
    de_result r = build(a, &hash);
    if (r != DE_OK)
        return r;
    f32 scale = window_scale(a->window);
    hash = mix_f(hash, scale);
    bool differs = !a->built || hash != a->hash;
    a->hash = hash;
    a->built = true;
    a->pixels_per_point = scale;
    if (differs)
        a->bridge_dirty = true;
    if (a->bridge && a->bridge_dirty) {
        if (de_platform_a11y_set(a->bridge, a->nodes, a->count, scale) == DE_OK)
            a->bridge_dirty = false;
    }
    if (changed)
        *changed = differs;
    return DE_OK;
}

const de_a11y_node *de_ui_a11y_nodes(const de_ui *ui, u32 *count) {
    de_ui_a11y *a = state(ui);
    if (count)
        *count = a ? a->count : 0;
    return a && a->count ? a->nodes : NULL;
}

bool de_ui_a11y_action(void *user, u64 id, de_a11y_action action) {
    de_ui *ui = user;
    de_ui_a11y *a = state(ui);
    de_entity e = {id};
    if (!a || !ui->world || !de_entity_alive(ui->world, e))
        return false;
    const de_a11y_node *node = NULL;
    for (u32 i = 0; i < a->count; ++i)
        if (a->nodes[i].id == id)
            node = &a->nodes[i];
    if (!node || !(node->actions & action) || (node->flags & DE_A11Y_DISABLED))
        return false;
    de_ui_set_focus(ui, e); /* a no-op for a node that cannot take focus */
    if (action == DE_A11Y_ACTION_PRESS)
        return de_ui_activate(ui, e);
    if (node->role != DE_A11Y_ROLE_SLIDER)
        return false;
    if (action == DE_A11Y_ACTION_INCREMENT)
        de_ui__slider_increment(ui, e);
    else if (action == DE_A11Y_ACTION_DECREMENT)
        de_ui__slider_decrement(ui, e);
    else
        return false;
    return true;
}

static void system_fn(de_system_ctx *ctx) {
    (void)de_ui_a11y_update(ctx->user, NULL);
}

void de_ui__a11y_attach(de_ui *ui) {
    de_ui_a11y *a = state(ui);
    if (!a || !ui->world)
        return;
    static const de_field_info fields[] = {
        DE_FIELD(DeUiAccessible, role, DE_FK_U32, DE_FIELD_DEFAULT),
        DE_FIELD(DeUiAccessible, hidden, DE_FK_BOOL, DE_FIELD_DEFAULT),
        DE_FIELD_EX(DeUiAccessible, label, DE_FK_FIXED_ARRAY, DE_FIELD_DEFAULT,
                    {0, 0, NULL, NULL, "u8", 96})};
    a->accessible = de_ui__advanced_component(ui, "DeUiAccessible", sizeof(DeUiAccessible),
                                              _Alignof(DeUiAccessible), fields, 3, true);
    if (a->system.id || !a->enabled)
        return;
    const char *after[] = {DE_UI_LAYOUT_SYSTEM, "ui.focus"};
    a->system = de_system_add(ui->world, &(de_system_desc){.name = "ui.a11y",
                                                           .schedule = DE_SCHEDULE_POST_UPDATE,
                                                           .fn = system_fn,
                                                           .user = ui,
                                                           .flags = DE_SYSTEM_MAIN_THREAD |
                                                                    DE_SYSTEM_EXCLUSIVE,
                                                           .after = after,
                                                           .after_count = 2});
}

void de_ui__a11y_detach(de_ui *ui) {
    de_ui_a11y *a = state(ui);
    if (!a)
        return;
    if (a->system.id && ui->world)
        de_system_remove(ui->world, a->system);
    a->system = (de_system){0};
    a->built = false;
}

de_result de_ui_a11y_enable(de_ui *ui) {
    de_ui_a11y *a = state(ui);
    if (!a || !ui->world)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_a11y_enable: no attached UI");
    a->enabled = true;
    de_ui__a11y_attach(ui);
    return a->system.id ? DE_OK : DE_ERR_INTERNAL;
}

void de_ui_a11y_set_bridge(de_ui *ui, de_platform_a11y *bridge, de_window window) {
    de_ui_a11y *a = state(ui);
    if (!a)
        return;
    if (a->bridge != bridge)
        de_platform_a11y_destroy(a->bridge);
    a->bridge = bridge;
    a->window = window;
    a->bridge_dirty = true;
}

de_result de_ui_a11y_attach_window(de_ui *ui, de_window window) {
    de_ui_a11y *a = state(ui);
    if (!a || !ui->world)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_ui_a11y_attach_window: no attached UI");
    de_result r = de_ui_a11y_enable(ui);
    if (r != DE_OK)
        return r;
    de_platform_a11y *bridge = NULL;
    r = de_platform_a11y_create(window, de_ui_a11y_action, ui, &bridge);
    if (r == DE_OK)
        de_ui_a11y_set_bridge(ui, bridge, window);
    return r;
}
