#include "ui/widgets/widgets_internal.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include "ui/render/draw_list.h"
#include "ui/world/world_internal.h"
#include <math.h>
#include <string.h>
static bool contains(de_vec4 r, de_vec2 p) {
    return r.z > 0 && r.w > 0 && p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}
static de_entity activation_target(de_ui *ui, de_entity entity) {
    de_entity original = entity;
    for (u32 depth = 0; entity.bits && depth < ui->capacity; ++depth) {
        const DeUiWidgetType *tag = de_entity_get_const(ui->world, entity, ui->style->widget);
        if (tag && (u32)tag->type < DE_UI_WIDGET_TYPE_COUNT) {
            de_ui_widget_entry *entry = &ui->widgets->table.entries[tag->type];
            if (entry->submit || entry->increment || entry->decrement || entry->cancel)
                return entity;
        }
        entity = de_entity_parent(ui->world, entity);
    }
    return original;
}
de_entity de_ui__hit_test(de_ui *ui, de_entity root, de_vec2 position) {
    if (!ui || !ui->widgets || !ui->render || !isfinite(position.x) || !isfinite(position.y))
        return (de_entity){0};
    const de_ui_draw_node *nodes = NULL;
    const de_ui_inherited *inherited = NULL;
    u32 count = de_ui__draw_order(ui, &nodes, &inherited);
    for (u32 i = count; i > 0; --i) {
        const de_ui_draw_node *draw = &nodes[i - 1];
        de_entity root_entity = {0};
        de_vec4 root_rect = {0};
        bool world = false;
        if (!de_ui__root_info(ui, draw->root, &root_entity, &root_rect, &world))
            continue;
        if (root.bits ? root.bits != root_entity.bits : world)
            continue;
        de_vec2 point = position;
        if (root.bits) {
            point.x += root_rect.x;
            point.y += root_rect.y;
        }
        de_entity entity = ui->records[draw->index].entity;
        if (!de_ui__widget_enabled(ui, entity) ||
            de_entity_has(ui->world, entity, ui->widgets->pointer_ignore))
            continue;
        const DeUiWidgetType *tag = de_entity_get_const(ui->world, entity, ui->style->widget);
        const DeUiNode *node = de_entity_get_const(ui->world, entity, ui->ids.node);
        if (!tag || !node || !contains(node->computed_rect, point) ||
            !contains(inherited[draw->index].clip, point))
            continue;
        return activation_target(ui, entity);
    }
    return (de_entity){0};
}
static void interaction(de_ui *ui, de_entity entity, bool hovered, bool pressed) {
    if (!de_entity_alive(ui->world, entity))
        return;
    const DeUiInteractionState *old = de_entity_get_const(ui->world, entity, ui->ids.state);
    if (old && old->hovered == hovered && old->pressed == pressed)
        return;
    DeUiInteractionState *state = old ? de_entity_get(ui->world, entity, ui->ids.state)
                                      : de_entity_add(ui->world, entity, ui->ids.state);
    if (state) {
        state->hovered = hovered;
        state->pressed = pressed;
    }
}
void de_ui__pointer_route(de_ui *ui, de_entity root, de_vec2 position, bool pressed, bool released,
                          bool down) {
    if (!ui || !ui->widgets)
        return;
    de_ui_pointer_state *pointer = &ui->widgets->pointer;
    pointer->root = root;
    pointer->position = position;
    de_entity hit = de_ui__hit_test(ui, root, position);
    de_ui_pointer_drag_fn drag = ui->widgets->table.pointer_drag;
    if (pointer->captured.bits && !de_ui__widget_enabled(ui, pointer->captured)) {
        if (drag)
            (void)drag(ui, pointer->captured, position, DE_UI__DRAG_CANCEL);
        interaction(ui, pointer->captured, false, false);
        pointer->captured = (de_entity){0};
    }
    if (hit.bits != pointer->hovered.bits) {
        if (pointer->hovered.bits) {
            interaction(ui, pointer->hovered, false,
                        pointer->captured.bits == pointer->hovered.bits && down);
            de_ui__widget_event(ui, DE_UI_EV_HOVER, pointer->hovered, (de_name){0}, 0);
        }
        pointer->hovered = hit;
        if (hit.bits)
            de_ui__widget_event(ui, DE_UI_EV_HOVER, hit, (de_name){0}, 1);
    }
    bool began = false, dragged = false;
    if (pressed && !pointer->captured.bits && hit.bits) {
        pointer->captured = hit;
        began = true;
        (void)de_ui__panel_raise_at(ui, hit);
    }
    if (hit.bits)
        interaction(ui, hit, true, pointer->captured.bits == hit.bits && down);
    if (pointer->captured.bits) {
        interaction(ui, pointer->captured, hit.bits == pointer->captured.bits, down && !released);
        if (down || released) {
            de_vec2 physical = position;
            if (root.bits) {
                const DeUiNode *node = de_entity_get_const(ui->world, root, ui->ids.node);
                if (node) {
                    physical.x += node->computed_rect.x;
                    physical.y += node->computed_rect.y;
                }
            }
            de_entity captured = pointer->captured;
            if (de_entity_has(ui->world, captured, ui->widgets->slider))
                de_ui__slider_drag(ui, captured, physical);
            else if (drag) {
                /* A press and release in one route still begins before it ends. */
                if (began)
                    dragged = drag(ui, captured, physical, DE_UI__DRAG_BEGIN);
                else if (down && !released)
                    dragged = drag(ui, captured, physical, DE_UI__DRAG_MOVE);
                if (released)
                    dragged = drag(ui, captured, physical, DE_UI__DRAG_END) || dragged;
            }
        }
    }
    pointer->consumed = hit.bits || pointer->captured.bits;
    if (released && pointer->captured.bits) {
        de_entity captured = pointer->captured;
        pointer->captured = (de_entity){0};
        if (!dragged && hit.bits == captured.bits)
            (void)de_ui_activate(ui, captured);
    }
    pointer->down = down;
}
/* The release of a click and de_ui_activate() (DENG-1239) share this path. The accept key
 * (focus.c) calls the same widget submit action, and sends SUBMIT where a widget has none. */
bool de_ui_activate(de_ui *ui, de_entity e) {
    if (!ui || !ui->widgets || !de_ui__widget_enabled(ui, e))
        return false;
    const DeUiWidgetType *tag = de_entity_get_const(ui->world, e, ui->style->widget);
    de_ui_widget_action submit = tag && (u32)tag->type < DE_UI_WIDGET_TYPE_COUNT
                                     ? ui->widgets->table.entries[tag->type].submit
                                     : NULL;
    if (submit) {
        submit(ui, e);
        return true;
    }
    if (de_entity_has(ui->world, e, ui->widgets->slider))
        return false;
    de_ui__widget_event(ui, DE_UI_EV_CLICK, e, (de_name){0}, 0);
    return true;
}
bool de_ui_pointer_consumed(const de_ui *ui) {
    return ui && ui->widgets && ui->widgets->pointer.consumed;
}
void de_ui__pointer_cancel(de_ui *ui) {
    if (!ui || !ui->widgets)
        return;
    de_ui_pointer_state *pointer = &ui->widgets->pointer;
    de_entity captured = pointer->captured;
    pointer->captured = (de_entity){0};
    pointer->down = false;
    if (!captured.bits || !de_entity_alive(ui->world, captured))
        return;
    if (ui->widgets->table.pointer_drag)
        (void)ui->widgets->table.pointer_drag(ui, captured, pointer->position, DE_UI__DRAG_CANCEL);
    interaction(ui, captured, pointer->hovered.bits == captured.bits, false);
}
/* Window logical points to physical pixels, then world panels, then screen roots. */
static void route_window(de_ui *ui, de_vec2 point, bool pressed, bool released, bool down) {
    if (ui->desc.window.id) {
        u32 logical_w = 0, logical_h = 0, pixel_w = 0, pixel_h = 0;
        de_window_size_points(ui->desc.window, &logical_w, &logical_h);
        de_window_size_pixels(ui->desc.window, &pixel_w, &pixel_h);
        if (logical_w && logical_h) {
            point.x *= (f32)pixel_w / logical_w;
            point.y *= (f32)pixel_h / logical_h;
        }
    }
    if (de_ui__world_pointer(ui, point, pressed, released, down))
        return;
    point = de_ui__screen_pointer(ui, point);
    de_ui__pointer_route(ui, (de_entity){0}, point, pressed, released, down);
}
static bool inject_event(de_ui *ui, const de_ui_pointer_input *input);
/* The frame's native pen events, routed as PEN pointer events. */
static bool pen_route(de_ui *ui) {
    de_ui_pointer_state *pointer = &ui->widgets->pointer;
    const de_pen_event *events = NULL;
    const u32 count = de_pen_events(ui->desc.input, &events);
    if (count == 0 || pointer->pen_off)
        return false;
    for (u32 i = 0; i < count; ++i) {
        const de_pen *p = &events[i].pen;
        de_ui_pointer_input in;
        memset(&in, 0, sizeof in);
        in.kind = DE_UI_POINTER_PEN;
        in.position = p->position_pt;
        in.pressure = p->pressure;
        const de_ui_pen_info info = {.valid = true,
                                     .eraser = p->eraser,
                                     .buttons = p->buttons,
                                     .tilt_x = p->tilt_x,
                                     .tilt_y = p->tilt_y,
                                     .altitude = p->altitude,
                                     .azimuth = p->azimuth,
                                     .distance = p->distance};
        switch (events[i].phase) {
        case DE_PEN_HOVER_ENTER:
        case DE_PEN_HOVER_MOVE:
            in.phase = DE_UI_POINTER_MOVE;
            break;
        case DE_PEN_HOVER_LEAVE:
            in.phase = DE_UI_POINTER_LEAVE;
            break;
        case DE_PEN_DOWN: in.phase = DE_UI_POINTER_DOWN; break;
        case DE_PEN_MOVE: in.phase = DE_UI_POINTER_MOVE; break;
        case DE_PEN_UP: in.phase = DE_UI_POINTER_UP; break;
        case DE_PEN_CANCEL: in.phase = DE_UI_POINTER_CANCEL; break;
        }
        (void)inject_event(ui, &in);
        pointer->pen_info = info;
        pointer->pen_info.hover = events[i].phase == DE_PEN_HOVER_ENTER ||
                                  events[i].phase == DE_PEN_HOVER_MOVE;
        if (in.phase == DE_UI_POINTER_DOWN)
            pointer->pen_native = true;
        if (in.phase == DE_UI_POINTER_LEAVE) {
            pointer->pen_idle = true;
            pointer->pen_idle_pos = de_mouse_position(ui->desc.input);
        }
    }
    return true;
}
void de_ui__pointer_system(de_system_ctx *ctx) {
    de_ui_widgets *widgets = ctx->user;
    de_ui *ui = widgets->ui;
    if (ui->desc.input && pen_route(ui))
        return; /* The pen is active this frame: the emulated mouse is not routed again. */
    if (widgets->pointer.external) {
        /* An injected touch or pen owns the capture until its UP or CANCEL. */
        widgets->pointer.consumed = widgets->pointer.captured.bits != 0;
        return;
    }
    widgets->pointer.consumed = false;
    if (!ui->desc.input)
        return;
    if (widgets->pointer.pen_idle) {
        /* After a pen left range, its emulated mouse sits where it was: not a new hover. */
        const de_vec2 at = de_mouse_position(ui->desc.input);
        if (at.x == widgets->pointer.pen_idle_pos.x && at.y == widgets->pointer.pen_idle_pos.y &&
            !de_mouse_down(ui->desc.input, DE_MOUSE_LEFT) &&
            !de_mouse_released(ui->desc.input, DE_MOUSE_LEFT))
            return;
        widgets->pointer.pen_idle = false;
    }
    route_window(ui, de_mouse_position(ui->desc.input),
                 de_mouse_pressed(ui->desc.input, DE_MOUSE_LEFT),
                 de_mouse_released(ui->desc.input, DE_MOUSE_LEFT),
                 de_mouse_down(ui->desc.input, DE_MOUSE_LEFT));
}
bool de_ui_pointer_inject(de_ui *ui, const de_ui_pointer_input *input) {
    if (!ui || !ui->world || !ui->widgets || !input)
        return false;
    /* A host that injects the pen by hand owns it: the native route would route it twice. */
    if (input->kind == DE_UI_POINTER_PEN)
        ui->widgets->pointer.pen_off = true;
    return inject_event(ui, input);
}
static bool inject_event(de_ui *ui, const de_ui_pointer_input *input) {
    de_ui_pointer_state *pointer = &ui->widgets->pointer;
    pointer->last = *input;
    pointer->pen_info = (de_ui_pen_info){0}; /* the native route sets it after this call */
    if (input->phase != DE_UI_POINTER_LEAVE &&
        (!isfinite(input->position.x) || !isfinite(input->position.y)))
        return false;
    switch (input->phase) {
    case DE_UI_POINTER_LEAVE:
        if (pointer->captured.bits)
            return pointer->consumed; /* a held pointer does not leave */
        route_window(ui, (de_vec2){-1.0e7f, -1.0e7f}, false, false, false);
        pointer->consumed = false;
        return false;
    case DE_UI_POINTER_CANCEL: {
        bool held = pointer->captured.bits != 0;
        de_ui__pointer_cancel(ui);
        pointer->external = false;
        pointer->pen_native = false;
        pointer->consumed = held;
        return held;
    }
    case DE_UI_POINTER_DOWN:
        pointer->external = true;
        route_window(ui, input->position, true, false, true);
        break;
    case DE_UI_POINTER_UP:
        route_window(ui, input->position, false, pointer->external, false);
        pointer->external = false;
        pointer->pen_native = false;
        break;
    default:
        route_window(ui, input->position, false, false, pointer->external);
        break;
    }
    return pointer->consumed;
}
de_ui_pointer_input de_ui_pointer_last(const de_ui *ui) {
    return ui && ui->widgets ? ui->widgets->pointer.last : (de_ui_pointer_input){0};
}
void de_ui_set_pen_native(de_ui *ui, bool on) {
    if (!ui || !ui->widgets)
        return;
    de_ui_pointer_state *pointer = &ui->widgets->pointer;
    if (!on && pointer->pen_native && pointer->external) {
        de_ui__pointer_cancel(ui);
        pointer->external = false;
        pointer->pen_native = false;
        pointer->consumed = false;
    }
    pointer->pen_off = !on;
}
de_ui_pen_info de_ui_pen_last(const de_ui *ui) {
    return ui && ui->widgets ? ui->widgets->pointer.pen_info : (de_ui_pen_info){0};
}
bool de_ui_pen_native(const de_ui *ui) {
    return ui && ui->widgets && !ui->widgets->pointer.pen_off;
}
