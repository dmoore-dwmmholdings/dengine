#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include <math.h>
static f32 clamp(f32 x, f32 hi) {
    return isfinite(x) ? fmaxf(0, fminf(x, fmaxf(0, hi))) : 0;
}
static bool inside(de_vec4 r, de_vec2 p) {
    return p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}
/* DENG-1355: under RTL the content and the offset mirror (a larger x offset shows content further
 * left) and the vertical bar is on the left. */
static bool mirrored(const de_ui *ui, de_entity e) {
    return de_ui_node_is_mirrored(ui, e);
}
static de_vec2 limit(de_ui *ui, de_entity e) {
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    const de_ui_scroll_state *s = de_entity_get_const(ui->world, e, ui->advanced->scroll_state);
    const DeUiScroll *v = de_entity_get_const(ui->world, e, ui->advanced->scroll);
    if (!n || !s || !v)
        return (de_vec2){0};
    return (de_vec2){
        v->horizontal
            ? fmaxf(0, s->extent.x - n->computed_rect.z + (v->vertical ? 10 * ui->scale : 0))
            : 0,
        v->vertical
            ? fmaxf(0, s->extent.y - n->computed_rect.w + (v->horizontal ? 10 * ui->scale : 0))
            : 0};
}
void de_ui_scroll_offset(de_ui *ui, de_entity e, de_vec2 offset) {
    if (!ui || !ui->world || !ui->advanced)
        return;
    const DeUiScroll *old = de_entity_get_const(ui->world, e, ui->advanced->scroll);
    if (!old)
        return;
    de_vec2 max = limit(ui, e);
    offset.x = clamp(offset.x, max.x);
    offset.y = clamp(offset.y, max.y);
    if (old->offset.x == offset.x && old->offset.y == offset.y)
        return;
    DeUiScroll *v = de_entity_get(ui->world, e, ui->advanced->scroll);
    v->offset = offset;
    de_ui__dirty(ui, de_ui__find(ui, e));
}
void de_ui__scroll_content(de_ui *ui, de_entity e, de_vec4 *content) {
    if (!ui->advanced)
        return;
    const DeUiScroll *v = de_entity_get_const(ui->world, e, ui->advanced->scroll);
    if (!v)
        return;
    content->x -= v->offset.x;
    content->y -= v->offset.y;
    if (v->vertical)
        content->z = fmaxf(0, content->z - 10 * ui->scale);
    if (v->horizontal)
        content->w = fmaxf(0, content->w - 10 * ui->scale);
}
void de_ui__scroll_prepare(de_ui *ui, de_entity e, f32 dt) {
    de_ui_advanced *a = ui->advanced;
    if (!de_entity_has(ui->world, e, a->scroll_state))
        de_entity_add(ui->world, e, a->scroll_state);
    de_ui__advanced_tag(ui, e, DE_UI_WIDGET_SCROLL);
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    n->clip = true;
    const DeUiScroll *v = de_entity_get_const(ui->world, e, a->scroll);
    de_vec2 offset = v->offset, extent = {0};
    const DeUiList *list = de_entity_get_const(ui->world, e, a->list);
    const bool mirror = mirrored(ui, e);
    if (list) {
        extent.y = (f32)list->item_count * fmaxf(1, list->item_height) * ui->scale;
        /* DENG-1381: variable row heights come from the grid's prefix sum. */
        const de_ui_list_state *rows = de_entity_get_const(ui->world, e, a->list_state);
        if (rows && rows->tops && rows->tops_rows == list->item_count)
            extent.y = rows->tops[rows->tops_rows] * ui->scale;
    } else
        for (de_entity c = de_entity_children_first(ui->world, e); c.bits;
             c = de_entity_children_next(ui->world, c)) {
            const DeUiNode *child = de_entity_get_const(ui->world, c, ui->ids.node);
            if (!child || child->display == DE_UI_NONE)
                continue;
            extent.x = fmaxf(extent.x, mirror ? n->computed_rect.x + n->computed_rect.z -
                                                    child->computed_rect.x + offset.x
                                              : child->computed_rect.x + child->computed_rect.z -
                                                    n->computed_rect.x + offset.x);
            extent.y = fmaxf(extent.y, child->computed_rect.y + child->computed_rect.w -
                                           n->computed_rect.y + offset.y);
            if (child->shrink != 0) {
                DeUiNode *w = de_entity_get(ui->world, c, ui->ids.node);
                w->shrink = 0;
            }
        }
    de_ui_scroll_state *s = de_entity_get(ui->world, e, a->scroll_state);
    s->extent = extent;
    if (dt > 0 && (fabsf(s->velocity.x) > .1f || fabsf(s->velocity.y) > .1f) && !s->dragging) {
        offset.x += s->velocity.x * dt;
        offset.y += s->velocity.y * dt;
        f32 decay = expf(-12 * dt);
        s->velocity.x *= decay;
        s->velocity.y *= decay;
    }
    de_ui_scroll_offset(ui, e, offset);
}
static de_vec4 bar(de_ui *ui, de_entity e, bool vertical) {
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    const DeUiScroll *v = de_entity_get_const(ui->world, e, ui->advanced->scroll);
    const de_ui_scroll_state *s = de_entity_get_const(ui->world, e, ui->advanced->scroll_state);
    de_vec4 r = n->computed_rect;
    f32 gutter = 10 * ui->scale;
    f32 view = vertical ? r.w : r.z, extent = vertical ? s->extent.y : s->extent.x,
        offset = vertical ? v->offset.y : v->offset.x;
    f32 track = fmaxf(0, view - (vertical ? v->horizontal : v->vertical) * gutter),
        size = fminf(track, fmaxf(16 * ui->scale, track * view / fmaxf(view, extent)));
    f32 max = vertical ? limit(ui, e).y : limit(ui, e).x,
        pos = max > 0 ? offset / max * (track - size) : 0;
    const bool mirror = mirrored(ui, e);
    return vertical ? (de_vec4){mirror ? r.x : r.x + r.z - gutter, r.y + pos, gutter, size}
                    : (de_vec4){mirror ? r.x + r.z - pos - size : r.x + pos, r.y + r.w - gutter,
                                size, gutter};
}
void de_ui__scroll_frame(de_ui *ui, de_entity e, f32 dt) {
    de_input *in = ui->desc.input;
    if (!in || !de_ui__widget_enabled(ui, e))
        return;
    de_ui_advanced *a = ui->advanced;
    const DeUiScroll *v = de_entity_get_const(ui->world, e, a->scroll);
    if (!v || !de_entity_has(ui->world, e, a->scroll_state))
        return;
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    de_vec2 p = ui->widgets->pointer.position, offset = v->offset;
    de_ui_scroll_state *s = de_entity_get(ui->world, e, a->scroll_state);
    const f32 sign = mirrored(ui, e) ? -1.f : 1.f;
    if (inside(n->computed_rect, p)) {
        de_vec2 wheel = de_mouse_wheel(in);
        /* DENG-963: Shift turns a vertical wheel into a horizontal one, as in browsers. */
        if (wheel.x == 0 && (de_key_down(in, DE_KEY_LSHIFT) || de_key_down(in, DE_KEY_RSHIFT)))
            wheel = (de_vec2){wheel.y, 0};
        wheel.x *= sign;
        offset.x -= wheel.x * 40 * ui->scale;
        offset.y -= wheel.y * 40 * ui->scale;
        if (wheel.x || wheel.y) {
            s->velocity = (de_vec2){-wheel.x * 80 * ui->scale, -wheel.y * 80 * ui->scale};
            ui->widgets->pointer.consumed = true;
        }
    }
    if (de_mouse_pressed(in, DE_MOUSE_LEFT)) {
        if (v->vertical && inside(bar(ui, e, true), p))
            s->dragging = 1;
        else if (v->horizontal && inside(bar(ui, e, false), p))
            s->dragging = 2;
        if (s->dragging) {
            s->drag_start = s->dragging == 1 ? p.y : p.x;
            s->offset_start = s->dragging == 1 ? offset.y : offset.x;
            s->velocity = (de_vec2){0};
        }
    }
    if (s->dragging && de_mouse_down(in, DE_MOUSE_LEFT)) {
        bool vertical = s->dragging == 1;
        de_vec4 b = bar(ui, e, vertical);
        f32 view = vertical ? n->computed_rect.w : n->computed_rect.z, knob = vertical ? b.w : b.z,
            max = vertical ? limit(ui, e).y : limit(ui, e).x;
        f32 value = s->offset_start + (vertical ? p.y - s->drag_start
                                                : (p.x - s->drag_start) * sign) *
                                          max / fmaxf(1, view - knob);
        if (vertical)
            offset.y = value;
        else
            offset.x = value;
        ui->widgets->pointer.consumed = true;
    }
    if (!de_mouse_down(in, DE_MOUSE_LEFT))
        s->dragging = 0;
    de_ui_scroll_offset(ui, e, offset);
    (void)dt;
}
/* DENG-1351: "scroll.ui_scroll_track" and "scroll.ui_scroll_thumb" background override these
 * defaults. */
void de_ui__scroll_colors(de_ui *ui, de_vec4 *track, de_vec4 *thumb) {
    *track = (de_vec4){.08f, .1f, .15f, 1};
    *thumb = (de_vec4){.35f, .42f, .55f, 1};
    (void)de_ui__style_class_colors_only(ui, DE_UI_WIDGET_SCROLL, "ui_scroll_track", track, NULL,
                                         NULL);
    (void)de_ui__style_class_colors_only(ui, DE_UI_WIDGET_SCROLL, "ui_scroll_thumb", thumb, NULL,
                                         NULL);
}
void de_ui__scroll_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    const DeUiScroll *v = de_entity_get_const(ui->world, e, ui->advanced->scroll);
    if (!v || !de_entity_has(ui->world, e, ui->advanced->scroll_state))
        return;
    de_vec4 track, thumb;
    de_ui__scroll_colors(ui, &track, &thumb);
    f32 g = 10 * ui->scale;
    if (v->vertical) {
        de_ui__emit_rect(em, (de_vec4){mirrored(ui, e) ? r.x : r.x + r.z - g, r.y, g, r.w}, track,
                         (de_vec4){0}, 0, 0);
        de_ui__emit_rect(em, bar(ui, e, true), thumb, (de_vec4){0}, 0, 3 * ui->scale);
    }
    if (v->horizontal) {
        de_ui__emit_rect(em, (de_vec4){r.x, r.y + r.w - g, r.z, g}, track, (de_vec4){0}, 0, 0);
        de_ui__emit_rect(em, bar(ui, e, false), thumb, (de_vec4){0}, 0, 3 * ui->scale);
    }
}
void de_ui__scroll_into_view(de_ui *ui, de_entity container, de_entity child) {
    const DeUiNode *c = de_entity_get_const(ui->world, container, ui->ids.node),
                   *n = de_entity_get_const(ui->world, child, ui->ids.node);
    const DeUiScroll *v = de_entity_get_const(ui->world, container, ui->advanced->scroll);
    if (!c || !n || !v)
        return;
    de_vec2 p = v->offset;
    const bool mirror = mirrored(ui, container);
    const f32 gutter = v->vertical ? 10 * ui->scale : 0;
    f32 left = c->computed_rect.x + (mirror ? gutter : 0),
        right = c->computed_rect.x + c->computed_rect.z - (mirror ? 0 : gutter),
        bottom = c->computed_rect.y + c->computed_rect.w - (v->horizontal ? 10 * ui->scale : 0);
    /* The offset moves content left under LTR and right under RTL. */
    const f32 sign = mirror ? -1.f : 1.f;
    if (n->computed_rect.x < left)
        p.x += (n->computed_rect.x - left) * sign;
    else if (n->computed_rect.x + n->computed_rect.z > right)
        p.x += (n->computed_rect.x + n->computed_rect.z - right) * sign;
    if (n->computed_rect.y < c->computed_rect.y)
        p.y += n->computed_rect.y - c->computed_rect.y;
    else if (n->computed_rect.y + n->computed_rect.w > bottom)
        p.y += n->computed_rect.y + n->computed_rect.w - bottom;
    de_ui_scroll_offset(ui, container, p);
}

void de_ui_scroll_to(de_ui *ui, de_entity container, de_entity child) {
    if (!ui || !ui->world || !ui->advanced)
        return;
    de_ui__scroll_into_view(ui, container, child);
}
