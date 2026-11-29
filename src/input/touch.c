/* touch.c: touchscreen touches, pointer emulation and gestures (DENG-887).
 *
 * de__touch_event() applies one DE_RAW_TOUCH event from de__input_apply(): it adds, moves or ends
 * a touch in de__touch_state.touches (oldest first) and, with pointer emulation on, sends the
 * primary touch to the mouse as synthetic DE_RAW_MOUSE_MOVE / DE_RAW_MOUSE_BUTTON events through
 * de__input_apply(), so the mouse state, frame_events (action bindings, rebinding) and the
 * last-used device see a normal left-button mouse.
 *
 * de__touch_update() runs once per frame after the events: it adds the frame time to the hold
 * times and recognizes tap, long press, two-finger pan and pinch. All times are frame times (the
 * sum of `dt`), never the wall clock, so a replay of the same events and frame times gives the
 * same gestures. The module is built as deterministic code: only + - * / and de_dsqrt
 * (check_determinism_src).
 *
 * Touches that end in a frame are listed in that frame (phase ENDED or CANCELED) and removed by
 * de__touch_clear_frame() at the start of the next one. Nothing is allocated: the state is part
 * of struct de_input. */
#include "input_internal.h"

#include <dengine/de_math.h>

#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
#define DE__TOUCH_POINTER_DEFAULT true
#else
#define DE__TOUCH_POINTER_DEFAULT false
#endif

/* Below this start distance (points) between two fingers, pinch is not recognized. */
#define DE__TOUCH_MIN_PINCH_PT 1.0f

static f32 len2d(de_vec2 v) {
    return de_dsqrt(v.x * v.x + v.y * v.y);
}
static de_vec2 sub2(de_vec2 a, de_vec2 b) {
    return (de_vec2){a.x - b.x, a.y - b.y};
}
static f32 absf(f32 v) {
    return v < 0.0f ? -v : v;
}
static f32 nonneg(f32 v) {
    return v > 0.0f ? v : 0.0f;
}

de_gesture_config de_gesture_config_default(void) {
    de_gesture_config c;
    c.tap_slop_pt = 10.0f;
    c.tap_max_s = 0.35f;
    c.double_tap_s = 0.3f;
    c.double_tap_slop_pt = 40.0f;
    c.long_press_s = 0.5f;
    c.pan_slop_pt = 10.0f;
    c.pinch_slop_pt = 10.0f;
    return c;
}

void de__touch_init(de_input *in, de_input_touch_pointer pointer) {
    de__touch_state *ts = &in->touch;
    memset(ts, 0, sizeof *ts);
    ts->pointer_emulation = pointer == DE_INPUT_TOUCH_POINTER_ON
                                ? true
                                : (pointer == DE_INPUT_TOUCH_POINTER_OFF ? false
                                                                         : DE__TOUCH_POINTER_DEFAULT);
    ts->cfg = de_gesture_config_default();
}

/* ---------- Pointer emulation ---------- */

static void synth_move(de_input *in, const de__input_event *src, de_vec2 to, de_vec2 d) {
    de__input_event m;
    memset(&m, 0, sizeof m);
    m.kind = DE_RAW_MOUSE_MOVE;
    m.window = src ? src->window : in->focus_window;
    m.device = DE_INPUT_TOUCH_MOUSE_DEVICE;
    m.time_ns = src ? src->time_ns : 0;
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
    b.window = src ? src->window : in->focus_window;
    b.device = DE_INPUT_TOUCH_MOUSE_DEVICE;
    b.time_ns = src ? src->time_ns : 0;
    b.mouse_button.x = at.x;
    b.mouse_button.y = at.y;
    b.mouse_button.button = (u8)DE_MOUSE_LEFT;
    b.mouse_button.down = down;
    b.mouse_button.clicks = 1;
    de__input_apply(in, &b);
}

static const de__touch *find_primary_live(const de__touch_state *ts) {
    for (u32 i = 0; i < ts->count; ++i)
        if (ts->touches[i].live && ts->touches[i].pub.primary)
            return &ts->touches[i];
    return NULL;
}

void de_touch_set_pointer_emulation(de_input *in, bool on) {
    if (in == NULL)
        return;
    de__touch_state *ts = &in->touch;
    if (!on && ts->pointer_down) {
        const de__touch *p = find_primary_live(ts);
        synth_button(in, NULL, p ? p->pub.position_pt : in->mouse_pos, false);
        ts->pointer_down = false;
    }
    ts->pointer_emulation = on;
}

bool de_touch_pointer_emulation(const de_input *in) {
    return in != NULL && in->touch.pointer_emulation;
}

/* ---------- Events ---------- */

static u32 find_live(const de__touch_state *ts, u32 device, u64 id) {
    for (u32 i = 0; i < ts->count; ++i) {
        const de__touch *t = &ts->touches[i];
        if (t->live && t->pub.device == device && t->pub.id == id)
            return i;
    }
    return DE_INPUT_MAX_TOUCHES;
}

static u32 live_count(const de__touch_state *ts) {
    u32 n = 0;
    for (u32 i = 0; i < ts->count; ++i)
        n += ts->touches[i].live ? 1u : 0u;
    return n;
}

/* Sets the three positions of `t` from the raw event. */
static void set_position(de_touch *t, const de_raw_touch *r) {
    t->position_norm = (de_vec2){r->x, r->y};
    if (r->window_w > 0.0f && r->window_h > 0.0f) {
        const f32 density = r->pixel_density > 0.0f ? r->pixel_density : 1.0f;
        t->position_pt = (de_vec2){r->x * r->window_w, r->y * r->window_h};
        t->position = (de_vec2){t->position_pt.x * density, t->position_pt.y * density};
    } else {
        /* No window size (an event without a window): points and pixels fall back to normalized. */
        t->position_pt = t->position_norm;
        t->position = t->position_norm;
    }
    t->pressure = r->pressure;
}

static void touch_down(de_input *in, const de__input_event *ev) {
    de__touch_state *ts = &in->touch;
    if (ts->count >= DE_INPUT_MAX_TOUCHES) {
        ts->dropped_total++;
        return;
    }
    const bool first = live_count(ts) == 0;
    if (first) {
        /* A new session: the screen was empty. */
        ts->session_max = 0;
        ts->session_canceled = false;
        ts->long_press_done = false;
    }
    de__touch *t = &ts->touches[ts->count++];
    memset(t, 0, sizeof *t);
    t->live = true;
    t->pub.id = ev->touch.finger;
    t->pub.device = ev->device;
    t->pub.window = ev->window;
    t->pub.phase = DE_INPUT_TOUCH_BEGAN;
    t->pub.began = true;
    set_position(&t->pub, &ev->touch);
    t->pub.start_pt = t->pub.position_pt;
    t->pub.primary = first && !ts->has_primary;
    if (t->pub.primary)
        ts->has_primary = true;
    const u32 n = live_count(ts);
    if (n > ts->session_max)
        ts->session_max = n;

    if (t->pub.primary && ts->pointer_emulation) {
        synth_move(in, ev, t->pub.position_pt, (de_vec2){0.0f, 0.0f});
        synth_button(in, ev, t->pub.position_pt, true);
        ts->pointer_down = true;
    }
}

static void touch_move(de_input *in, de__touch *t, const de__input_event *ev) {
    const de_vec2 old_px = t->pub.position, old_pt = t->pub.position_pt;
    set_position(&t->pub, &ev->touch);
    t->pub.window = ev->window;
    const de_vec2 d_pt = sub2(t->pub.position_pt, old_pt);
    const de_vec2 d_px = sub2(t->pub.position, old_px);
    t->pub.delta.x += d_px.x;
    t->pub.delta.y += d_px.y;
    t->pub.delta_pt.x += d_pt.x;
    t->pub.delta_pt.y += d_pt.y;
    const f32 travel = len2d(sub2(t->pub.position_pt, t->pub.start_pt));
    if (travel > t->travel_pt)
        t->travel_pt = travel;
    if ((d_pt.x != 0.0f || d_pt.y != 0.0f) && t->pub.phase == DE_INPUT_TOUCH_STATIONARY)
        t->pub.phase = DE_INPUT_TOUCH_MOVED;
    if (t->pub.primary && in->touch.pointer_down && (d_pt.x != 0.0f || d_pt.y != 0.0f))
        synth_move(in, ev, t->pub.position_pt, d_pt);
}

static void touch_end(de_input *in, de__touch *t, const de__input_event *ev, bool cancel) {
    de__touch_state *ts = &in->touch;
    touch_move(in, t, ev); /* the up position */
    t->live = false;
    t->pub.phase = cancel ? DE_INPUT_TOUCH_CANCELED : DE_INPUT_TOUCH_ENDED;
    if (cancel)
        ts->session_canceled = true;
    /* A tap needs a one-finger session that nothing canceled and that had no long press; decide
     * that now, because the next finger may start a new session in this same frame. */
    t->tap_candidate =
        !cancel && ts->session_max == 1 && !ts->session_canceled && !ts->long_press_done;
    if (t->pub.primary) {
        ts->has_primary = false;
        if (ts->pointer_down) {
            synth_button(in, ev, t->pub.position_pt, false);
            ts->pointer_down = false;
        }
    }
}

void de__touch_event(de_input *in, const de__input_event *ev) {
    de__touch_state *ts = &in->touch;
    const u32 i = find_live(ts, ev->device, ev->touch.finger);
    switch ((de_touch_phase)ev->touch.phase) {
    case DE_TOUCH_DOWN:
        if (i < DE_INPUT_MAX_TOUCHES)
            touch_move(in, &ts->touches[i], ev); /* a repeated down: treat it as a move */
        else
            touch_down(in, ev);
        break;
    case DE_TOUCH_MOVE:
        if (i < DE_INPUT_MAX_TOUCHES)
            touch_move(in, &ts->touches[i], ev);
        break;
    case DE_TOUCH_UP:
    case DE_TOUCH_CANCEL:
        if (i < DE_INPUT_MAX_TOUCHES)
            touch_end(in, &ts->touches[i], ev, ev->touch.phase == DE_TOUCH_CANCEL);
        break;
    default:
        break;
    }
}

void de__touch_clear_frame(de_input *in) {
    de__touch_state *ts = &in->touch;
    u32 n = 0;
    for (u32 i = 0; i < ts->count; ++i) {
        de__touch t = ts->touches[i];
        if (!t.live)
            continue;
        t.pub.began = false;
        t.pub.phase = DE_INPUT_TOUCH_STATIONARY;
        t.pub.delta = (de_vec2){0.0f, 0.0f};
        t.pub.delta_pt = (de_vec2){0.0f, 0.0f};
        ts->touches[n++] = t;
    }
    ts->count = n;
    ts->gesture_count = 0;
}

void de__touch_cancel_all(de_input *in) {
    de__touch_state *ts = &in->touch;
    bool any = false;
    for (u32 i = 0; i < ts->count; ++i) {
        de__touch *t = &ts->touches[i];
        if (!t->live)
            continue;
        t->live = false;
        t->pub.phase = DE_INPUT_TOUCH_CANCELED;
        t->tap_candidate = false;
        any = true;
    }
    if (any)
        ts->session_canceled = true;
    ts->has_primary = false;
    ts->pointer_down = false; /* de__input_release_all() already released the mouse */
}

/* ---------- Gestures ---------- */

static de_gesture *emit(de__touch_state *ts, de_gesture_kind kind, de_gesture_phase phase,
                        de_window window, de_vec2 pos, u32 touches) {
    if (ts->gesture_count >= DE_INPUT_MAX_GESTURES) {
        ts->gestures_dropped_total++;
        return NULL;
    }
    de_gesture *g = &ts->gestures[ts->gesture_count++];
    memset(g, 0, sizeof *g);
    g->kind = kind;
    g->phase = phase;
    g->window = window;
    g->position = pos;
    g->scale = 1.0f;
    g->scale_delta = 1.0f;
    g->touches = touches;
    return g;
}

static const de__touch *find_listed(const de__touch_state *ts, u32 device, u64 id) {
    /* The live touch first: an ended touch with the same id may be listed in the same frame. */
    const de__touch *ended = NULL;
    for (u32 i = 0; i < ts->count; ++i) {
        const de__touch *t = &ts->touches[i];
        if (t->pub.device == device && t->pub.id == id) {
            if (t->live)
                return t;
            ended = t;
        }
    }
    return ended;
}

static void taps(de__touch_state *ts) {
    for (u32 i = 0; i < ts->count; ++i) {
        const de__touch *t = &ts->touches[i];
        if (t->pub.phase != DE_INPUT_TOUCH_ENDED || !t->tap_candidate)
            continue;
        if (t->travel_pt > ts->cfg.tap_slop_pt || t->pub.held_seconds > ts->cfg.tap_max_s)
            continue;
        const de_vec2 pos = t->pub.position_pt;
        u32 n = 1;
        if (ts->last_taps > 0 && ts->clock - ts->last_tap_time <= (f64)ts->cfg.double_tap_s &&
            len2d(sub2(pos, ts->last_tap_pos)) <= ts->cfg.double_tap_slop_pt)
            n = ts->last_taps + 1;
        de_gesture *g = emit(ts, DE_GESTURE_TAP, DE_GESTURE_ENDED, t->pub.window, pos, 1);
        if (g)
            g->taps = n;
        ts->last_taps = n;
        ts->last_tap_time = ts->clock;
        ts->last_tap_pos = pos;
    }
}

static void long_press(de__touch_state *ts) {
    if (ts->long_press) {
        const de__touch *t = find_listed(ts, ts->lp_device, ts->lp_id);
        de_gesture_phase ph;
        if (t == NULL || ts->session_max > 1 || t->pub.phase == DE_INPUT_TOUCH_CANCELED)
            ph = DE_GESTURE_CANCELED;
        else if (t->pub.phase == DE_INPUT_TOUCH_ENDED)
            ph = DE_GESTURE_ENDED;
        else if (t->pub.delta_pt.x != 0.0f || t->pub.delta_pt.y != 0.0f)
            ph = DE_GESTURE_CHANGED;
        else
            return;
        const de_vec2 pos = t ? t->pub.position_pt : ts->long_press_pos;
        de_gesture *g = emit(ts, DE_GESTURE_LONG_PRESS, ph, t ? t->pub.window : (de_window){0},
                             pos, 1);
        if (g) {
            g->delta = sub2(pos, ts->long_press_pos);
            g->translation = t ? sub2(pos, t->pub.start_pt) : (de_vec2){0.0f, 0.0f};
        }
        ts->long_press_pos = pos;
        if (ph != DE_GESTURE_CHANGED)
            ts->long_press = false;
        return;
    }
    if (ts->long_press_done || ts->session_max != 1 || ts->session_canceled)
        return;
    for (u32 i = 0; i < ts->count; ++i) {
        const de__touch *t = &ts->touches[i];
        if (!t->live || t->travel_pt > ts->cfg.tap_slop_pt ||
            t->pub.held_seconds < ts->cfg.long_press_s)
            continue;
        de_gesture *g = emit(ts, DE_GESTURE_LONG_PRESS, DE_GESTURE_BEGAN, t->pub.window,
                             t->pub.position_pt, 1);
        if (g)
            g->translation = sub2(t->pub.position_pt, t->pub.start_pt);
        ts->long_press = true;
        ts->long_press_done = true;
        ts->lp_device = t->pub.device;
        ts->lp_id = t->pub.id;
        ts->long_press_pos = t->pub.position_pt;
        return;
    }
}

static void pair_end(de__touch_state *ts, de_window window, bool cancel) {
    de__touch_pair *p = &ts->pair;
    const de_gesture_phase ph = cancel ? DE_GESTURE_CANCELED : DE_GESTURE_ENDED;
    if (p->pan) {
        de_gesture *g = emit(ts, DE_GESTURE_PAN, ph, window, p->pan_prev, 2);
        if (g)
            g->translation = sub2(p->pan_prev, p->c0);
    }
    if (p->pinch) {
        de_gesture *g = emit(ts, DE_GESTURE_PINCH, ph, window, p->pan_prev, 2);
        if (g)
            g->scale = p->d_prev / p->d0;
    }
    memset(p, 0, sizeof *p);
}

static void two_finger(de__touch_state *ts) {
    de__touch_pair *p = &ts->pair;
    if (p->active) {
        const de__touch *a = find_listed(ts, p->device[0], p->id[0]);
        const de__touch *b = find_listed(ts, p->device[1], p->id[1]);
        if (a == NULL || b == NULL || !a->live || !b->live) {
            const bool cancel = (a == NULL || a->pub.phase == DE_INPUT_TOUCH_CANCELED) ||
                                (b == NULL || b->pub.phase == DE_INPUT_TOUCH_CANCELED);
            pair_end(ts, a ? a->pub.window : (b ? b->pub.window : (de_window){0}), cancel);
        } else {
            const de_vec2 c = {(a->pub.position_pt.x + b->pub.position_pt.x) * 0.5f,
                               (a->pub.position_pt.y + b->pub.position_pt.y) * 0.5f};
            const f32 d = len2d(sub2(a->pub.position_pt, b->pub.position_pt));
            const de_window w = a->pub.window;
            /* The midpoint seen by both gestures (pan_prev) moves with every event. */
            if (!p->pan ? len2d(sub2(c, p->c0)) >= ts->cfg.pan_slop_pt
                        : (c.x != p->pan_prev.x || c.y != p->pan_prev.y)) {
                de_gesture *g =
                    emit(ts, DE_GESTURE_PAN, p->pan ? DE_GESTURE_CHANGED : DE_GESTURE_BEGAN, w, c,
                         2);
                if (g) {
                    g->delta = sub2(c, p->pan_prev);
                    g->translation = sub2(c, p->c0);
                }
                p->pan = true;
                p->pan_prev = c;
            }
            if (p->d0 >= DE__TOUCH_MIN_PINCH_PT &&
                (!p->pinch ? absf(d - p->d0) >= ts->cfg.pinch_slop_pt : d != p->d_prev)) {
                de_gesture *g = emit(ts, DE_GESTURE_PINCH,
                                     p->pinch ? DE_GESTURE_CHANGED : DE_GESTURE_BEGAN, w, c, 2);
                if (g) {
                    g->scale = d / p->d0;
                    g->scale_delta = p->d_prev > 0.0f ? d / p->d_prev : 1.0f;
                    g->translation = sub2(c, p->c0);
                }
                p->pinch = true;
                p->d_prev = d;
            }
            if (!p->pan)
                p->pan_prev = c; /* keeps pair_end's position current before the pan begins */
            return;
        }
    }
    /* Form a pair from the two oldest live touches. */
    const de__touch *a = NULL, *b = NULL;
    for (u32 i = 0; i < ts->count && !b; ++i) {
        const de__touch *t = &ts->touches[i];
        if (!t->live)
            continue;
        if (!a)
            a = t;
        else
            b = t;
    }
    if (!b)
        return;
    p->active = true;
    p->device[0] = a->pub.device;
    p->id[0] = a->pub.id;
    p->device[1] = b->pub.device;
    p->id[1] = b->pub.id;
    p->c0 = (de_vec2){(a->pub.position_pt.x + b->pub.position_pt.x) * 0.5f,
                      (a->pub.position_pt.y + b->pub.position_pt.y) * 0.5f};
    p->pan_prev = p->c0;
    p->d0 = len2d(sub2(a->pub.position_pt, b->pub.position_pt));
    p->d_prev = p->d0;
}

void de__touch_update(de_input *in, f32 dt) {
    de__touch_state *ts = &in->touch;
    const f32 step = nonneg(dt);
    ts->clock += (f64)step;
    for (u32 i = 0; i < ts->count; ++i)
        if (!ts->touches[i].pub.began)
            ts->touches[i].pub.held_seconds += step;
    taps(ts);
    long_press(ts);
    two_finger(ts);
}

/* ---------- Queries ---------- */

u32 de_touch_count(const de_input *in) {
    return in != NULL ? in->touch.count : 0u;
}

bool de_touch_at(const de_input *in, u32 index, de_touch *out) {
    if (out == NULL)
        return false;
    if (in == NULL || index >= in->touch.count) {
        memset(out, 0, sizeof *out);
        return false;
    }
    *out = in->touch.touches[index].pub;
    return true;
}

bool de_touch_find(const de_input *in, u32 device, u64 id, de_touch *out) {
    if (out == NULL)
        return false;
    const de__touch *t = in != NULL ? find_listed(&in->touch, device, id) : NULL;
    if (t == NULL) {
        memset(out, 0, sizeof *out);
        return false;
    }
    *out = t->pub;
    return true;
}

bool de_touch_primary(const de_input *in, de_touch *out) {
    if (out == NULL)
        return false;
    if (in != NULL) {
        /* A live primary wins over one that ended this frame. */
        const de__touch *ended = NULL;
        for (u32 i = 0; i < in->touch.count; ++i) {
            const de__touch *t = &in->touch.touches[i];
            if (!t->pub.primary)
                continue;
            if (t->live) {
                *out = t->pub;
                return true;
            }
            ended = t;
        }
        if (ended) {
            *out = ended->pub;
            return true;
        }
    }
    memset(out, 0, sizeof *out);
    return false;
}

de_gesture_config de_gesture_config_get(const de_input *in) {
    return in != NULL ? in->touch.cfg : de_gesture_config_default();
}

void de_gesture_config_set(de_input *in, const de_gesture_config *cfg) {
    if (in == NULL || cfg == NULL)
        return;
    de_gesture_config c = *cfg;
    c.tap_slop_pt = nonneg(c.tap_slop_pt);
    c.tap_max_s = nonneg(c.tap_max_s);
    c.double_tap_s = nonneg(c.double_tap_s);
    c.double_tap_slop_pt = nonneg(c.double_tap_slop_pt);
    c.long_press_s = nonneg(c.long_press_s);
    c.pan_slop_pt = nonneg(c.pan_slop_pt);
    c.pinch_slop_pt = nonneg(c.pinch_slop_pt);
    in->touch.cfg = c;
}

u32 de_gestures(const de_input *in, const de_gesture **out) {
    if (in == NULL) {
        if (out)
            *out = NULL;
        return 0;
    }
    if (out)
        *out = in->touch.gestures;
    return in->touch.gesture_count;
}
