/* DeUiFloatingPanel (DENG-1153): a root panel the player drags by its title bar, docks to the
 * safe-area edges, collapses to the title bar and moves with the arrow keys. A resizable panel
 * (DENG-1159) also takes a resize grip drag and Shift with the arrow keys. It reads the shared
 * pointer route (mouse, touch and injected pointers) and the focus system, so it runs headless.
 * Positions are UI (output) pixels: the panel does not depend on the render scale (DENG-1140). */
#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include <math.h>
#define SNAP_DEFAULT 16.f /* reference pixels */
#define STEP_DEFAULT 16.f /* reference pixels per arrow key */
#define DRAG_SLOP 4.f     /* reference pixels before a press becomes a drag */
#define MIN_SIZE_DEFAULT 48.f /* reference pixels */
#define DOCK_MASK 15u
#define COLLAPSED_BIT 16u

static void tag_panel(de_ui *ui, de_entity e) {
    if (!de_entity_has(ui->world, e, ui->style->widget))
        de_ui__advanced_tag(ui, e, DE_UI_WIDGET_PANEL);
}
static de_vec4 safe_bounds(const de_ui *ui) {
    return (de_vec4){(f32)ui->safe.left, (f32)ui->safe.top,
                     fmaxf(0, (f32)ui->width - ui->safe.left - ui->safe.right),
                     fmaxf(0, (f32)ui->height - ui->safe.top - ui->safe.bottom)};
}
static bool same_bounds(de_vec4 a, de_vec4 b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}
static de_vec2 node_size(const de_ui *ui, de_entity e) {
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    return n ? (de_vec2){n->computed_rect.z, n->computed_rect.w} : (de_vec2){0, 0};
}
static f32 clampf(f32 v, f32 lo, f32 hi) {
    return hi < lo ? lo : v < lo ? lo : v > hi ? hi : v;
}
static f32 ui_scale(const de_ui *ui) {
    return ui->scale > 0 ? ui->scale : 1;
}
/* One axis of a chosen size (UI pixels) after the min and max size and `room`, the space the
 * safe area leaves. The safe area wins over the minimum, so the panel always fits. */
static f32 fit_axis(f32 want, f32 min_ref, f32 max_ref, f32 scale, f32 room) {
    f32 lo = (min_ref > 0 ? min_ref : MIN_SIZE_DEFAULT) * scale;
    f32 hi = max_ref > 0 ? max_ref * scale : INFINITY;
    return fminf(clampf(want, lo, hi), fmaxf(room, 0));
}
/* The panel's size this frame (UI pixels): the fitted chosen size on each axis a resizable panel
 * owns, else the last laid-out size. A collapsed panel's height is always its laid-out height. */
static de_vec2 panel_size(const de_ui *ui, de_entity panel, const DeUiFloatingPanel *fp,
                          const de_ui_panel_state *s, de_vec4 b) {
    de_vec2 size = node_size(ui, panel);
    if (!fp || !s || !fp->resizable)
        return size;
    f32 scale = ui_scale(ui);
    if (s->wanted.x > 0)
        size.x = fit_axis(s->wanted.x * scale, fp->min_size.x, fp->max_size.x, scale, b.z);
    if (s->wanted.y > 0 && !fp->collapsed)
        size.y = fit_axis(s->wanted.y * scale, fp->min_size.y, fp->max_size.y, scale, b.w);
    return size;
}
/* Give the panel's width or height to the resize (`active`), or give the authored value back. */
static void own_axis(de_ui_len *len, de_ui_len *authored, bool *own, bool active, f32 px,
                     f32 scale) {
    if (active) {
        if (!*own) {
            *authored = *len;
            *own = true;
        }
        de_ui_len value = {DE_UI_PX, px / scale};
        if (len->unit != value.unit || len->value != value.value)
            *len = value;
    } else if (*own) {
        *len = *authored;
        *own = false;
    }
}
/* Attach the docked edges, then keep the panel inside the bounds. */
static void place(de_ui_panel_state *s, de_vec2 size, de_vec4 b) {
    if (s->dock & DE_UI_DOCK_LEFT)
        s->position.x = b.x;
    else if (s->dock & DE_UI_DOCK_RIGHT)
        s->position.x = b.x + b.z - size.x;
    if (s->dock & DE_UI_DOCK_TOP)
        s->position.y = b.y;
    else if (s->dock & DE_UI_DOCK_BOTTOM)
        s->position.y = b.y + b.w - size.y;
    s->position.x = clampf(s->position.x, b.x, b.x + b.z - size.x);
    s->position.y = clampf(s->position.y, b.y, b.y + b.w - size.y);
}
static void remember(de_ui_panel_state *s, de_vec4 b) {
    s->normalized.x = b.z > 0 ? (s->position.x - b.x) / b.z : 0;
    s->normalized.y = b.w > 0 ? (s->position.y - b.y) / b.w : 0;
}
static void recall(de_ui_panel_state *s, de_vec4 b) {
    s->position.x = b.x + s->normalized.x * b.z;
    s->position.y = b.y + s->normalized.y * b.w;
}
/* The edges within `distance` pixels of the clamped position. */
static u32 near_edges(const de_ui_panel_state *s, de_vec2 size, de_vec4 b, f32 distance) {
    u32 dock = 0;
    if (s->position.x - b.x < distance)
        dock |= DE_UI_DOCK_LEFT;
    else if (b.x + b.z - (s->position.x + size.x) < distance)
        dock |= DE_UI_DOCK_RIGHT;
    if (s->position.y - b.y < distance)
        dock |= DE_UI_DOCK_TOP;
    else if (b.y + b.w - (s->position.y + size.y) < distance)
        dock |= DE_UI_DOCK_BOTTOM;
    return dock;
}
/* Move to `to` (UI pixels): clamp, dock to the edges within `snap` pixels, and remember. */
static void move_to(de_ui *ui, de_entity panel, de_ui_panel_state *s, de_vec2 to, f32 snap) {
    de_vec4 b = safe_bounds(ui);
    de_vec2 size = panel_size(
        ui, panel, de_entity_get_const(ui->world, panel, ui->advanced->floating_panel), s, b);
    s->bounds = b;
    s->position = to;
    s->dock = 0;
    place(s, size, b);
    s->dock = near_edges(s, size, b, fmaxf(snap, .5f));
    place(s, size, b);
    remember(s, b);
}
/* Resize one axis to `want` (UI pixels). Normally the near (left or top) edge stays put and the
 * far edge moves: a docked far edge stays docked only while it stays on the safe-area edge, and a
 * far edge that ends within `snap` pixels of it docks there. With `keep_far` (the keyboard), a
 * docked far edge stays put and the near edge moves instead. Returns the new size. */
static f32 resize_axis(f32 *pos, u32 *dock, u32 near, u32 far, f32 cur, f32 want, f32 min_ref,
                       f32 max_ref, f32 scale, f32 start, f32 length, f32 snap, bool keep_far) {
    if (keep_far && (*dock & far)) {
        f32 end = *pos + cur;
        f32 size = fit_axis(want, min_ref, max_ref, scale, end - start);
        *pos = end - size;
        return size;
    }
    f32 room = start + length - *pos;
    f32 size = fit_axis(want, min_ref, max_ref, scale, room);
    if (!(*dock & near) && room - size < fmaxf(snap, .5f) &&
        fit_axis(room, min_ref, max_ref, scale, room) >= room - .5f) {
        size = room;
        *dock |= far;
    } else {
        *dock &= ~far;
    }
    return size;
}
/* Resize the panel to `to` (UI pixels) on the axes `x` and `y`, and remember the size. */
static void resize_to(de_ui *ui, de_entity panel, const DeUiFloatingPanel *fp, de_ui_panel_state *s,
                      de_vec2 to, f32 snap, bool x, bool y, bool keep_far) {
    de_vec4 b = safe_bounds(ui);
    f32 scale = ui_scale(ui);
    de_vec2 size = panel_size(ui, panel, fp, s, b);
    s->bounds = b;
    if (x)
        s->wanted.x = fmaxf(1.f, resize_axis(&s->position.x, &s->dock, DE_UI_DOCK_LEFT,
                                             DE_UI_DOCK_RIGHT, size.x, to.x, fp->min_size.x,
                                             fp->max_size.x, scale, b.x, b.z, snap, keep_far)) /
                      scale;
    if (y)
        s->wanted.y = fmaxf(1.f, resize_axis(&s->position.y, &s->dock, DE_UI_DOCK_TOP,
                                             DE_UI_DOCK_BOTTOM, size.y, to.y, fp->min_size.y,
                                             fp->max_size.y, scale, b.y, b.w, snap, keep_far)) /
                      scale;
    place(s, panel_size(ui, panel, fp, s, b), b);
    remember(s, b);
}
static void send(de_ui *ui, de_entity panel) {
    const DeUiFloatingPanel *fp = de_entity_get_const(ui->world, panel, ui->advanced->floating_panel);
    const de_ui_panel_state *s = de_entity_get_const(ui->world, panel, ui->advanced->panel_state);
    if (!fp || !s)
        return;
    u32 value = (s->dock & DOCK_MASK) | (fp->collapsed ? COLLAPSED_BIT : 0);
    de_ui__widget_event(ui, DE_UI_EV_PANEL_RECT, panel, (de_name){0}, (f32)value);
}
/* True when a press on `e` may drag: a plain panel, text or image node, not a widget. */
static bool plain_node(de_ui *ui, de_entity e) {
    const DeUiWidgetType *tag = de_entity_get_const(ui->world, e, ui->style->widget);
    return !tag || tag->type == DE_UI_WIDGET_PANEL || tag->type == DE_UI_WIDGET_TEXT ||
           tag->type == DE_UI_WIDGET_IMAGE;
}
static de_entity panel_of(const de_ui *ui, de_entity e);
/* The resizable panel whose resize grip is or holds the plain node `e`, or null. */
static de_entity grip_owner(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->floating_panel.id || !e.bits || !plain_node(ui, e))
        return (de_entity){0};
    de_entity panel = panel_of(ui, e);
    const DeUiFloatingPanel *fp =
        panel.bits ? de_entity_get_const(ui->world, panel, a->floating_panel) : NULL;
    if (!fp || !fp->resizable || !fp->resize_grip.bits ||
        !de_entity_has(ui->world, panel, a->panel_state))
        return (de_entity){0};
    for (u32 depth = 0; e.bits && e.bits != panel.bits && depth < ui->capacity; ++depth) {
        if (e.bits == fp->resize_grip.bits)
            return panel;
        e = de_entity_parent(ui->world, e);
    }
    return (de_entity){0};
}
/* The panel whose title bar is `e`, or the panel whose title bar holds the plain node `e`. */
static de_entity title_owner(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->panel_part.id || !e.bits || !plain_node(ui, e))
        return (de_entity){0};
    for (u32 depth = 0; e.bits && depth < ui->capacity; ++depth) {
        const de_ui_panel_part *part = de_entity_get_const(ui->world, e, a->panel_part);
        if (part && !part->hidden && de_entity_alive(ui->world, part->owner)) {
            const DeUiFloatingPanel *fp =
                de_entity_get_const(ui->world, part->owner, a->floating_panel);
            if (fp && fp->title_bar.bits == e.bits &&
                de_entity_has(ui->world, part->owner, a->panel_state))
                return part->owner;
        }
        if (de_entity_has(ui->world, e, a->floating_panel))
            break;
        e = de_entity_parent(ui->world, e);
    }
    return (de_entity){0};
}
static void collapse(de_ui *ui, de_entity panel, de_entity title, bool collapsed) {
    de_ui_advanced *a = ui->advanced;
    for (de_entity c = de_entity_children_first(ui->world, panel); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        if (c.bits == title.bits)
            continue;
        const DeUiNode *n = de_entity_get_const(ui->world, c, ui->ids.node);
        const de_ui_panel_part *part = de_entity_get_const(ui->world, c, a->panel_part);
        if (!n)
            continue;
        if (collapsed && !part && n->display != DE_UI_NONE) {
            u32 display = (u32)n->display;
            de_ui_panel_part *p = de_entity_add(ui->world, c, a->panel_part);
            DeUiNode *node = de_entity_get(ui->world, c, ui->ids.node);
            if (!p || !node)
                continue;
            *p = (de_ui_panel_part){.owner = panel, .display = display, .hidden = true};
            node->display = DE_UI_NONE;
        } else if (!collapsed && part && part->hidden && part->owner.bits == panel.bits) {
            de_ui_display display = (de_ui_display)part->display;
            DeUiNode *node = de_entity_get(ui->world, c, ui->ids.node);
            if (node)
                node->display = display;
            de_entity_remove(ui->world, c, a->panel_part);
        }
    }
    DeUiNode *node = de_entity_get(ui->world, panel, ui->ids.node);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, a->panel_state);
    if (!node || !s)
        return;
    if (collapsed) {
        s->height = node->height;
        s->min_height = node->min_height;
        node->height = (de_ui_len){DE_UI_AUTO, 0};
        node->min_height = (de_ui_len){DE_UI_AUTO, 0};
    } else {
        node->height = s->height;
        node->min_height = s->min_height;
    }
    s->collapsed = collapsed;
}
void de_ui__panel_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    const DeUiFloatingPanel *fp = de_entity_get_const(ui->world, e, a->floating_panel);
    if (!fp || !de_entity_has(ui->world, e, ui->ids.node))
        return;
    de_entity title = fp->title_bar, grip = fp->resize_grip;
    tag_panel(ui, e);
    if (!de_entity_has(ui->world, e, ui->ids.anchor))
        (void)de_entity_add(ui->world, e, ui->ids.anchor);
    if (!de_entity_has(ui->world, e, a->panel_state))
        (void)de_entity_add(ui->world, e, a->panel_state);
    if (title.bits && de_entity_alive(ui->world, title) &&
        de_entity_has(ui->world, title, ui->ids.node)) {
        tag_panel(ui, title);
        if (ui->widgets->focusable.id && !de_entity_has(ui->world, title, ui->widgets->focusable))
            (void)de_entity_add(ui->world, title, ui->widgets->focusable);
        if (!de_entity_has(ui->world, title, a->panel_part)) {
            de_ui_panel_part *part = de_entity_add(ui->world, title, a->panel_part);
            if (part)
                part->owner = e;
        }
    }
    if (grip.bits && de_entity_alive(ui->world, grip) &&
        de_entity_has(ui->world, grip, ui->ids.node))
        tag_panel(ui, grip);
    fp = de_entity_get_const(ui->world, e, a->floating_panel);
    const de_ui_panel_state *old = de_entity_get_const(ui->world, e, a->panel_state);
    if (!fp || !old)
        return;
    if (fp->collapsed != old->collapsed)
        collapse(ui, e, title, fp->collapsed);
    fp = de_entity_get_const(ui->world, e, a->floating_panel);
    if (!fp)
        return;
    de_ui_panel_state *s = de_entity_get(ui->world, e, a->panel_state);
    DeUiAnchor *anchor = de_entity_get(ui->world, e, ui->ids.anchor);
    if (!s || !anchor)
        return;
    f32 scale = ui->scale > 0 ? ui->scale : 1;
    de_vec4 b = safe_bounds(ui);
    /* DENG-1355: a panel is a root, and roots mirror inside the viewport under RTL. The panel
     * state stays physical (drags, docks, arrow keys); only the authored and written anchor
     * offsets are logical. */
    bool flip = de_ui_resolved_direction(ui) == DE_UI_DIRECTION_RTL, first = !s->placed;
    if (!s->placed) {
        /* Start where the authored anchor put the panel, else at the safe-area origin. */
        s->position = (de_vec2){b.x + anchor->offset_min.x * scale,
                                b.y + anchor->offset_min.y * scale};
        s->placed = true;
        s->bounds = b;
        remember(s, b);
    } else if (!same_bounds(b, s->bounds)) {
        /* Viewport, orientation or safe area changed: keep the relative position. */
        if (!s->dragging)
            recall(s, b);
        s->bounds = b;
    }
    de_vec2 size = panel_size(ui, e, fp, s, b);
    if (first && flip) {
        s->position.x = (f32)ui->width - s->position.x - size.x;
        remember(s, b);
    }
    DeUiNode *node = de_entity_get(ui->world, e, ui->ids.node);
    if (node) {
        own_axis(&node->width, &s->authored_width, &s->own_width,
                 fp->resizable && s->wanted.x > 0, size.x, scale);
        /* While collapsed, the collapse owns the height; the next prepare after it takes over. */
        if (!fp->collapsed)
            own_axis(&node->height, &s->authored_height, &s->own_height,
                     fp->resizable && s->wanted.y > 0, size.y, scale);
    }
    place(s, size, b);
    f32 left = flip ? (f32)ui->width - s->position.x - size.x : s->position.x;
    de_vec2 offset = {left / scale, s->position.y / scale};
    if (anchor->anchor_min.x != 0 || anchor->anchor_min.y != 0 || anchor->anchor_max.x != 0 ||
        anchor->anchor_max.y != 0 || anchor->offset_min.x != offset.x ||
        anchor->offset_min.y != offset.y || anchor->offset_max.x != offset.x ||
        anchor->offset_max.y != offset.y)
        /* Equal min and max offsets: the layout keeps the panel's preferred size. */
        *anchor = (DeUiAnchor){.offset_min = offset, .offset_max = offset};
}
/* A drag on a resize grip: the press point stays on the panel's far corner. */
static bool grip_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase) {
    de_entity panel = grip_owner(ui, e);
    if (!panel.bits)
        return false;
    de_ui_advanced *a = ui->advanced;
    const DeUiFloatingPanel *fp = de_entity_get_const(ui->world, panel, a->floating_panel);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, a->panel_state);
    if (!fp || !s)
        return false;
    if (phase == DE_UI__DRAG_BEGIN) {
        s->resizing = true;
        s->moved = false;
        s->press_at = position;
        s->grab_size = panel_size(ui, panel, fp, s, safe_bounds(ui));
        s->grab_wanted = s->wanted;
        s->grab_dock = s->dock;
        return false;
    }
    if (!s->resizing)
        return false;
    if (phase == DE_UI__DRAG_CANCEL) {
        s->resizing = false;
        if (s->moved) {
            s->wanted = s->grab_wanted;
            s->dock = s->grab_dock;
        }
        return false;
    }
    f32 dx = position.x - s->press_at.x, dy = position.y - s->press_at.y;
    if (!s->moved && dx * dx + dy * dy >= DRAG_SLOP * DRAG_SLOP * ui->scale * ui->scale)
        s->moved = true;
    bool moved = s->moved;
    if (moved) {
        f32 snap = fp->snap_distance != 0 ? fp->snap_distance : SNAP_DEFAULT;
        resize_to(ui, panel, fp, s, (de_vec2){s->grab_size.x + dx, s->grab_size.y + dy},
                  snap * ui->scale, true, !fp->collapsed, false);
    }
    if (phase == DE_UI__DRAG_END) {
        s->resizing = false;
        if (moved)
            send(ui, panel);
    }
    return moved;
}
bool de_ui__panel_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase) {
    de_entity panel = title_owner(ui, e);
    if (!panel.bits)
        return grip_drag(ui, e, position, phase);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, ui->advanced->panel_state);
    if (!s)
        return false;
    if (phase == DE_UI__DRAG_BEGIN) {
        s->dragging = true;
        s->moved = false;
        s->press_at = position;
        s->grab = (de_vec2){position.x - s->position.x, position.y - s->position.y};
        return false;
    }
    if (!s->dragging)
        return false;
    if (phase == DE_UI__DRAG_CANCEL) {
        s->dragging = false;
        return false;
    }
    f32 dx = position.x - s->press_at.x, dy = position.y - s->press_at.y;
    if (!s->moved && dx * dx + dy * dy >= DRAG_SLOP * DRAG_SLOP * ui->scale * ui->scale)
        s->moved = true;
    bool moved = s->moved;
    if (moved) {
        const DeUiFloatingPanel *fp =
            de_entity_get_const(ui->world, panel, ui->advanced->floating_panel);
        f32 snap = fp && fp->snap_distance != 0 ? fp->snap_distance : SNAP_DEFAULT;
        move_to(ui, panel, s,
                (de_vec2){position.x - s->grab.x, position.y - s->grab.y}, snap * ui->scale);
    }
    if (phase == DE_UI__DRAG_END) {
        s->dragging = false;
        if (moved)
            send(ui, panel);
    }
    return moved;
}
/* The floating panel that is `e` or holds it, or null. */
static de_entity panel_of(const de_ui *ui, de_entity e) {
    const de_ui_advanced *a = ui->advanced;
    if (!a || !a->floating_panel.id)
        return (de_entity){0};
    for (u32 depth = 0; e.bits && depth < ui->capacity; ++depth) {
        if (de_entity_has(ui->world, e, a->floating_panel))
            return e;
        e = de_entity_parent(ui->world, e);
    }
    return (de_entity){0};
}
/* Put `panel` above every other raised panel. Raising the top panel again changes nothing, so
 * the order of the others stays stable. */
static bool raise(de_ui *ui, de_entity panel) {
    de_ui_advanced *a = ui->advanced;
    if (!de_entity_has(ui->world, panel, a->panel_state))
        (void)de_entity_add(ui->world, panel, a->panel_state);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, a->panel_state);
    if (!s)
        return false;
    if (s->stack == a->panel_stack && s->stack)
        return true;
    if (a->panel_stack >= UINT32_MAX - 2) /* the top two values are the overlay and popup bands */
        return true; /* 4 billion raises: keep the last order rather than wrap */
    s->stack = ++a->panel_stack;
    return true;
}
bool de_ui__panel_raise_at(de_ui *ui, de_entity e) {
    de_entity panel = panel_of(ui, e);
    return panel.bits && raise(ui, panel);
}
bool de_ui__overlay_root(const de_ui *ui, de_entity root) {
    const de_ui_advanced *a = ui->advanced;
    if (!a || !a->overlay_state.id)
        return false;
    const de_ui_overlay_state *s = de_entity_get_const(ui->world, root, a->overlay_state);
    return s && s->above;
}
bool de_ui_overlay_root_set(de_ui *ui, de_entity root, bool above) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->overlay_state.id ||
        !de_entity_alive(ui->world, root) || !de_entity_has(ui->world, root, ui->ids.node) ||
        de_entity_parent(ui->world, root).bits)
        return false;
    de_ui_advanced *a = ui->advanced;
    if (!above) {
        if (de_entity_has(ui->world, root, a->overlay_state))
            de_entity_remove(ui->world, root, a->overlay_state);
        return true;
    }
    if (!de_entity_has(ui->world, root, a->overlay_state) &&
        !de_entity_add(ui->world, root, a->overlay_state))
        return false;
    de_ui_overlay_state *s = de_entity_get(ui->world, root, a->overlay_state);
    if (!s)
        return false;
    s->above = true;
    return true;
}
bool de_ui_overlay_root_get(const de_ui *ui, de_entity root) {
    return ui && ui->world && ui->advanced && de_entity_alive(ui->world, root) &&
           de_ui__overlay_root(ui, root);
}
u32 de_ui__panel_layer(const de_ui *ui, de_entity root) {
    const de_ui_advanced *a = ui->advanced;
    if (de_ui__overlay_root(ui, root))
        return UINT32_MAX - 1; /* above every raised panel, below the popup band */
    if (!a || !a->panel_state.id)
        return 0;
    const de_ui_panel_state *s = de_entity_get_const(ui->world, root, a->panel_state);
    return s && de_entity_has(ui->world, root, a->floating_panel) ? s->stack : 0;
}
bool de_ui_floating_panel_raise(de_ui *ui, de_entity panel) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->floating_panel.id ||
        !de_entity_alive(ui->world, panel) ||
        !de_entity_has(ui->world, panel, ui->advanced->floating_panel))
        return false;
    return raise(ui, panel);
}
void de_ui__panel_release_map(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->panel_map_owner.bits)
        return;
    if (ui->desc.input)
        de_action_map_pop(ui->desc.input, a->panel_map);
    a->panel_map_owner = (de_entity){0};
}
void de_ui__panel_frame(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    de_input *in = ui->desc.input;
    /* Focus entering a panel (Tab, arrows, a call) raises it; staying in it does not. */
    de_entity held = panel_of(ui, de_ui_focused(ui));
    if (held.bits != a->panel_focus.bits) {
        a->panel_focus = held;
        if (held.bits)
            (void)raise(ui, held);
    }
    if (!in || !a->panel_map.id || !a->panel_part.id)
        return;
    de_entity title = de_ui_focused(ui), panel = {0};
    const de_ui_panel_part *part =
        title.bits ? de_entity_get_const(ui->world, title, a->panel_part) : NULL;
    if (part && !part->hidden && de_entity_alive(ui->world, part->owner) &&
        de_ui__widget_enabled(ui, title)) {
        const DeUiFloatingPanel *fp = de_entity_get_const(ui->world, part->owner, a->floating_panel);
        if (fp && fp->title_bar.bits == title.bits &&
            de_entity_has(ui->world, part->owner, a->panel_state))
            panel = part->owner;
    }
    if (!panel.bits) {
        de_ui__panel_release_map(ui);
        return;
    }
    /* While the title bar has focus, "ui.panel" takes its keys away from focus navigation. */
    if (a->panel_map_owner.bits != title.bits) {
        de_ui__panel_release_map(ui);
        de_action_map_push(in, a->panel_map);
        a->panel_map_owner = title;
    }
    DeUiFloatingPanel *fp = de_entity_get(ui->world, panel, a->floating_panel);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, a->panel_state);
    if (!fp || !s)
        return;
    f32 step = (fp->key_step > 0 ? fp->key_step : STEP_DEFAULT) * ui->scale;
    de_vec2 delta = {0, 0};
    if (de_key_pressed(in, DE_KEY_LEFT))
        delta.x -= step;
    if (de_key_pressed(in, DE_KEY_RIGHT))
        delta.x += step;
    if (de_key_pressed(in, DE_KEY_UP))
        delta.y -= step;
    if (de_key_pressed(in, DE_KEY_DOWN))
        delta.y += step;
    bool changed = false;
    bool shift = de_key_down(in, DE_KEY_LSHIFT) || de_key_down(in, DE_KEY_RSHIFT);
    if (shift && fp->resizable && fp->collapsed)
        delta.y = 0; /* a collapsed panel keeps its height */
    if (shift && fp->resizable) {
        /* Shift resizes. A docked right or bottom edge stays docked; the other edge moves. */
        if ((delta.x != 0 || delta.y != 0) && !s->dragging && !s->resizing) {
            de_vec2 size = panel_size(ui, panel, fp, s, safe_bounds(ui));
            resize_to(ui, panel, fp, s, (de_vec2){size.x + delta.x, size.y + delta.y}, 0,
                      delta.x != 0, delta.y != 0, true);
            changed = true;
        }
    } else if ((delta.x != 0 || delta.y != 0) && !s->dragging && !s->resizing) {
        /* Keys dock only at the edge itself, so a key press can always leave an edge. */
        move_to(ui, panel, s, (de_vec2){s->position.x + delta.x, s->position.y + delta.y}, 0);
        changed = true;
    }
    if (de_key_pressed(in, DE_KEY_RETURN) || de_key_pressed(in, DE_KEY_SPACE)) {
        fp->collapsed = !fp->collapsed;
        changed = true;
    }
    if (changed)
        send(ui, panel);
}
bool de_ui_floating_panel_get(const de_ui *ui, de_entity panel, de_ui_panel_rect *out) {
    if (!out || !ui || !ui->world || !ui->advanced || !ui->advanced->floating_panel.id)
        return false;
    const DeUiFloatingPanel *fp =
        de_entity_get_const(ui->world, panel, ui->advanced->floating_panel);
    if (!fp)
        return false;
    const de_ui_panel_state *s = de_entity_get_const(ui->world, panel, ui->advanced->panel_state);
    de_vec4 b = s && s->placed ? s->bounds : safe_bounds(ui);
    de_vec2 position = s && s->placed ? s->position : (de_vec2){b.x, b.y};
    de_vec2 size = node_size(ui, panel);
    if (s && fp->resizable) {
        /* The chosen size, also while collapsed; 0 on an axis the content still sizes. */
        f32 scale = ui_scale(ui);
        if (s->wanted.x > 0)
            size.x = fit_axis(s->wanted.x * scale, fp->min_size.x, fp->max_size.x, scale, b.z);
        if (s->wanted.y > 0)
            size.y = fit_axis(s->wanted.y * scale, fp->min_size.y, fp->max_size.y, scale, b.w);
        else if (fp->collapsed)
            size.y = 0;
    }
    *out = (de_ui_panel_rect){
        .rect = {b.z > 0 ? (position.x - b.x) / b.z : 0, b.w > 0 ? (position.y - b.y) / b.w : 0,
                 b.z > 0 ? size.x / b.z : 0, b.w > 0 ? size.y / b.w : 0},
        .dock = s ? s->dock & DOCK_MASK : 0,
        .collapsed = fp->collapsed};
    return true;
}
bool de_ui_floating_panel_set(de_ui *ui, de_entity panel, const de_ui_panel_rect *state) {
    if (!state || !ui || !ui->world || !ui->advanced || !ui->advanced->floating_panel.id ||
        !isfinite(state->rect.x) || !isfinite(state->rect.y))
        return false;
    de_ui_advanced *a = ui->advanced;
    if (!de_entity_has(ui->world, panel, a->floating_panel))
        return false;
    if (!de_entity_has(ui->world, panel, a->panel_state))
        (void)de_entity_add(ui->world, panel, a->panel_state);
    DeUiFloatingPanel *fp = de_entity_get(ui->world, panel, a->floating_panel);
    de_ui_panel_state *s = de_entity_get(ui->world, panel, a->panel_state);
    if (!fp || !s)
        return false;
    fp->collapsed = state->collapsed;
    de_vec4 b = safe_bounds(ui);
    s->bounds = b;
    s->normalized = (de_vec2){state->rect.x, state->rect.y};
    s->dock = state->dock & DOCK_MASK;
    if (fp->resizable) {
        /* Fractions of this safe area, kept as reference pixels so the size follows the scale. */
        f32 scale = ui_scale(ui);
        de_vec4 r = state->rect;
        s->wanted.x = isfinite(r.z) && r.z > 0 ? r.z * b.z / scale : 0;
        s->wanted.y = isfinite(r.w) && r.w > 0 ? r.w * b.w / scale : 0;
    }
    s->dragging = s->moved = s->resizing = false;
    s->placed = true;
    recall(s, b);
    return true;
}
