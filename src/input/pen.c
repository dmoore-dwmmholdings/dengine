/* pen.c: pen state, hover, tilt and pointer emulation (DENG-961).
 *
 * de__pen_event() applies one DE_RAW_PEN event from de__input_apply(): it updates the pen's state
 * (axis events carry one changed axis; the rest is kept), appends a de_pen_event with the phase
 * and the state after it, and, with pointer emulation on, sends the pen to the mouse as synthetic
 * DE_RAW_MOUSE_MOVE / DE_RAW_MOUSE_BUTTON events from DE_INPUT_PEN_MOUSE_DEVICE. The platform
 * turns SDL's own pen-to-mouse events off, so the pen never moves the mouse twice.
 *
 * One pen is tracked (the one that sent the last event). Altitude and azimuth are derived from
 * the tilt with the deterministic math functions, so the module stays deterministic code. */
#include "input_internal.h"

#include <dengine/de_math.h>

#include <string.h>

#define DE__PEN_MAX_TILT 89.99f

static f32 clampf(f32 v, f32 lo, f32 hi) {
    if (v != v)
        return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

void de__pen_init(de_input *in) {
    memset(&in->pen, 0, sizeof in->pen);
    in->pen.emulation = true;
    in->pen.cur.altitude = DE_PI * 0.5f;
}

/* Altitude and azimuth from the two tilts (the W3C pointer events conversion). */
static void derive_angles(de_pen *p) {
    const f32 rad = DE_PI / 180.0f;
    const f32 tx = de_dtan(clampf(p->tilt_x, -DE__PEN_MAX_TILT, DE__PEN_MAX_TILT) * rad);
    const f32 ty = de_dtan(clampf(p->tilt_y, -DE__PEN_MAX_TILT, DE__PEN_MAX_TILT) * rad);
    const f32 r = de_dsqrt(tx * tx + ty * ty);
    if (r <= 0.0f) {
        p->altitude = DE_PI * 0.5f;
        p->azimuth = 0.0f;
        return;
    }
    p->altitude = DE_PI * 0.5f - de_datan(r);
    f32 az = de_datan2(ty, tx);
    if (az < 0.0f)
        az += DE_TAU;
    p->azimuth = az;
}

/* ---------- Pointer emulation ---------- */

static void synth_move(de_input *in, const de__input_event *src, de_vec2 to, de_vec2 d) {
    de__input_event m;
    memset(&m, 0, sizeof m);
    m.kind = DE_RAW_MOUSE_MOVE;
    m.window = src->window;
    m.device = DE_INPUT_PEN_MOUSE_DEVICE;
    m.time_ns = src->time_ns;
    m.mouse_move.x = to.x;
    m.mouse_move.y = to.y;
    m.mouse_move.dx = d.x;
    m.mouse_move.dy = d.y;
    de__input_apply(in, &m);
}

static void synth_button(de_input *in, const de__input_event *src, de_vec2 at, bool down) {
    de__input_event b;
    memset(&b, 0, sizeof b);
    b.kind = DE_RAW_MOUSE_BUTTON;
    b.window = src->window;
    b.device = DE_INPUT_PEN_MOUSE_DEVICE;
    b.time_ns = src->time_ns;
    b.mouse_button.x = at.x;
    b.mouse_button.y = at.y;
    b.mouse_button.button = (u8)DE_MOUSE_LEFT;
    b.mouse_button.down = down;
    b.mouse_button.clicks = 1;
    de__input_apply(in, &b);
}

static void release_mouse(de_input *in, const de__input_event *src) {
    de__pen_state *ps = &in->pen;
    if (ps->mouse_down) {
        synth_button(in, src, ps->cur.position_pt, false);
        ps->mouse_down = false;
    }
}

void de_pen_set_pointer_emulation(de_input *in, bool on) {
    if (in == NULL)
        return;
    if (!on && in->pen.mouse_down) {
        de__input_event src;
        memset(&src, 0, sizeof src);
        src.window = in->pen.cur.window;
        release_mouse(in, &src);
    }
    in->pen.emulation = on;
}

bool de_pen_pointer_emulation(const de_input *in) {
    return in != NULL && in->pen.emulation;
}

/* ---------- Events ---------- */

static void push(de_input *in, de_pen_phase phase) {
    de__pen_state *ps = &in->pen;
    if (ps->count >= DE_INPUT_MAX_PEN_EVENTS) {
        ps->dropped++;
        return;
    }
    ps->events[ps->count].phase = phase;
    ps->events[ps->count].pen = ps->cur;
    ps->count++;
}

/* A move or hover-move; an event at the same place as a move just before it (an axis event that
 * follows its motion) replaces it instead of listing a duplicate sample. */
static void push_move(de_input *in) {
    de__pen_state *ps = &in->pen;
    const de_pen_phase phase = ps->cur.down ? DE_PEN_MOVE : DE_PEN_HOVER_MOVE;
    if (ps->count > 0 && ps->count < DE_INPUT_MAX_PEN_EVENTS) {
        de_pen_event *last = &ps->events[ps->count - 1];
        if (last->phase == phase && last->pen.position_pt.x == ps->cur.position_pt.x &&
            last->pen.position_pt.y == ps->cur.position_pt.y) {
            last->pen = ps->cur;
            return;
        }
    }
    push(in, phase);
}

static void enter(de_input *in, const de__input_event *ev) {
    de__pen_state *ps = &in->pen;
    if (ps->cur.in_range)
        return;
    ps->cur.in_range = true;
    push(in, DE_PEN_HOVER_ENTER);
    if (ps->emulation)
        synth_move(in, ev, ps->cur.position_pt, (de_vec2){0.0f, 0.0f});
}

static void set_position(de_input *in, const de_raw_pen *r) {
    de__pen_state *ps = &in->pen;
    ps->density = r->pixel_density > 0.0f ? r->pixel_density : 1.0f;
    ps->cur.position_pt = (de_vec2){r->x, r->y};
    ps->cur.position = (de_vec2){r->x * ps->density, r->y * ps->density};
}

static void set_flags(de__pen_state *ps, u32 flags) {
    ps->cur.eraser = (flags & DE_PEN_FLAG_ERASER) != 0;
    ps->cur.buttons = (flags >> 1) & 7u;
}

static void emulate_move(de_input *in, const de__input_event *ev, de_vec2 old_pt) {
    de__pen_state *ps = &in->pen;
    const de_vec2 d = {ps->cur.position_pt.x - old_pt.x, ps->cur.position_pt.y - old_pt.y};
    if (ps->emulation && (d.x != 0.0f || d.y != 0.0f))
        synth_move(in, ev, ps->cur.position_pt, d);
}

void de__pen_event(de_input *in, const de__input_event *ev) {
    de__pen_state *ps = &in->pen;
    const de_raw_pen *r = &ev->pen;
    de_pen *p = &ps->cur;
    const de_vec2 old_pt = p->position_pt;

    if (!ps->seen || p->device != ev->device) {
        /* A first pen, or another pen: start from a clean state (a pen that was down is gone). */
        if (ps->seen && p->down)
            release_mouse(in, ev);
        memset(p, 0, sizeof *p);
        p->altitude = DE_PI * 0.5f;
        ps->seen = true;
        ps->pressure_seen = false;
        ps->raw_pressure = 0.0f;
        p->device = ev->device;
    }
    p->window = ev->window;

    switch ((de_raw_pen_kind)r->kind) {
    case DE_PEN_RAW_PROXIMITY_IN:
        set_flags(ps, r->flags);
        enter(in, ev);
        break;
    case DE_PEN_RAW_PROXIMITY_OUT:
        if (p->down) {
            p->down = false;
            p->pressure = 0.0f;
            push(in, DE_PEN_CANCEL);
            release_mouse(in, ev);
        }
        if (p->in_range) {
            p->in_range = false;
            p->distance = 0.0f;
            push(in, DE_PEN_HOVER_LEAVE);
        }
        break;
    case DE_PEN_RAW_DOWN:
        set_position(in, r);
        set_flags(ps, r->flags);
        if (!p->in_range) {
            p->in_range = true;
            push(in, DE_PEN_HOVER_ENTER);
            if (ps->emulation)
                synth_move(in, ev, p->position_pt, (de_vec2){0.0f, 0.0f});
        } else {
            emulate_move(in, ev, old_pt);
        }
        if (p->down)
            break; /* a repeated down */
        p->down = true;
        p->distance = 0.0f;
        p->pressure = ps->pressure_seen ? ps->raw_pressure : 1.0f; /* 1: no pressure sensing */
        push(in, DE_PEN_DOWN);
        if (ps->emulation) {
            synth_button(in, ev, p->position_pt, true);
            ps->mouse_down = true;
        }
        break;
    case DE_PEN_RAW_UP:
        set_position(in, r);
        set_flags(ps, r->flags);
        if (!p->down) {
            break;
        }
        emulate_move(in, ev, old_pt);
        p->down = false;
        p->pressure = 0.0f;
        push(in, DE_PEN_UP);
        release_mouse(in, ev);
        break;
    case DE_PEN_RAW_MOTION:
    case DE_PEN_RAW_AXIS:
    case DE_PEN_RAW_BUTTON:
        set_position(in, r);
        set_flags(ps, r->flags);
        if (r->kind == DE_PEN_RAW_AXIS) {
            switch ((de_raw_pen_axis)r->axis) {
            case DE_PEN_AXIS_PRESSURE:
                ps->pressure_seen = true;
                ps->raw_pressure = clampf(r->value, 0.0f, 1.0f);
                p->pressure = p->down ? clampf(r->value, 0.0f, 1.0f) : 0.0f;
                break;
            case DE_PEN_AXIS_XTILT:
                p->tilt_x = clampf(r->value, -90.0f, 90.0f);
                derive_angles(p);
                break;
            case DE_PEN_AXIS_YTILT:
                p->tilt_y = clampf(r->value, -90.0f, 90.0f);
                derive_angles(p);
                break;
            case DE_PEN_AXIS_DISTANCE:
                p->distance = p->down ? 0.0f : clampf(r->value, 0.0f, 1.0f);
                break;
            case DE_PEN_AXIS_ROTATION:
                p->rotation = clampf(r->value, -360.0f, 360.0f);
                break;
            }
        }
        if (!p->in_range) {
            p->in_range = true;
            push(in, DE_PEN_HOVER_ENTER);
            if (ps->emulation)
                synth_move(in, ev, p->position_pt, (de_vec2){0.0f, 0.0f});
        } else {
            emulate_move(in, ev, old_pt);
        }
        push_move(in);
        break;
    }
}

void de__pen_clear_frame(de_input *in) {
    in->pen.count = 0;
    in->pen.dropped = 0;
}

void de__pen_cancel_all(de_input *in) {
    de__pen_state *ps = &in->pen;
    if (ps->cur.down) {
        ps->cur.down = false;
        ps->cur.pressure = 0.0f;
        push(in, DE_PEN_CANCEL);
    }
    ps->mouse_down = false; /* de__input_release_all() already released the mouse */
}

/* ---------- Queries ---------- */

bool de_pen_get(const de_input *in, de_pen *out) {
    if (in == NULL) {
        if (out)
            memset(out, 0, sizeof *out);
        return false;
    }
    if (out)
        *out = in->pen.cur;
    return in->pen.cur.in_range;
}

u32 de_pen_events(const de_input *in, const de_pen_event **out) {
    if (out)
        *out = in ? in->pen.events : NULL;
    return in ? in->pen.count : 0u;
}

u32 de_pen_events_dropped(const de_input *in) {
    return in ? in->pen.dropped : 0u;
}
