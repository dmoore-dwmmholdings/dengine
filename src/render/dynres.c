/* dynres.c: the dynamic-resolution controller (DENG-1280); see dynres.h. */
#include "render/dynres.h"

#include <math.h>

#define STEP (1.0f / (f32)DE__DYNRES_STEPS)
#define EMA_ALPHA 0.25f
#define P90_WEIGHT 0.9f /* the guard: p90 of the window times this, against the EMA */
#define UP_MARGIN 0.97f /* a rise must predict a frame under this fraction of the target */

static u32 limit_lo(f32 min_scale) {
    /* The lowest step at or above min_scale. */
    return (u32)ceilf(min_scale * (f32)DE__DYNRES_STEPS - 1e-4f);
}

static u32 limit_hi(f32 max_scale) {
    /* The highest step at or below max_scale (at least the lowest step 1). */
    const u32 h = (u32)floorf(max_scale * (f32)DE__DYNRES_STEPS + 1e-4f);
    return h < 1u ? 1u : h;
}

void de__dynres_reset(de__dynres *d) {
    *d = (de__dynres){0};
}

static void limits(f32 min_scale, f32 max_scale, u32 *lo, u32 *hi) {
    *hi = limit_hi(max_scale);
    *lo = limit_lo(min_scale);
    if (*lo > *hi)
        *lo = *hi;
}

static void rescale(de__dynres *d, u32 from, u32 to);

void de__dynres_seed(de__dynres *d, f32 scale, f32 min_scale, f32 max_scale) {
    if (!(scale > 0.0f) || !isfinite(scale))
        return;
    u32 lo, hi;
    limits(min_scale, max_scale, &lo, &hi);
    u32 to = (u32)floorf(scale * (f32)DE__DYNRES_STEPS + 0.5f);
    if (to > hi)
        to = hi;
    if (to < lo)
        to = lo;
    if (!d->active) {
        d->active = true;
        d->steps = to;
        return;
    }
    if (to == d->steps)
        return;
    const u32 from = d->steps;
    d->steps = to;
    if (d->ring_n > 0 && from > 0)
        rescale(d, from, to);
    d->calm = 0;
    d->wait = DE__DYNRES_SETTLE;
}

void de__dynres_hold(de__dynres *d, bool on, f32 min_scale, f32 max_scale) {
    d->hold = on;
    if (on && !d->active) {
        u32 lo, hi;
        limits(min_scale, max_scale, &lo, &hi);
        d->active = true;
        d->steps = hi;
    }
    d->calm = 0;
}

f32 de__dynres_scale(de__dynres *d, f32 min_scale, f32 max_scale) {
    u32 lo, hi;
    limits(min_scale, max_scale, &lo, &hi);
    if (!d->active) {
        d->active = true;
        d->steps = hi;
    }
    if (d->steps > hi)
        d->steps = hi;
    if (d->steps < lo)
        d->steps = lo;
    /* At the top the scale is the configured one exactly (it need not sit on a step). */
    if (d->steps == hi)
        return max_scale;
    return (f32)d->steps * STEP;
}

static f32 p90(const de__dynres *d) {
    f32 v[DE__DYNRES_WINDOW];
    const u32 n = d->ring_n;
    for (u32 i = 0; i < n; ++i)
        v[i] = d->ring[i];
    for (u32 i = 1; i < n; ++i) { /* insertion sort */
        const f32 x = v[i];
        u32 j = i;
        while (j > 0 && v[j - 1] > x) {
            v[j] = v[j - 1];
            --j;
        }
        v[j] = x;
    }
    const u32 idx = (n * 9u) / 10u; /* n = 1: 0; n = 16: 14 */
    return v[idx >= n ? n - 1u : idx];
}

/* Rescales the filters after a move from `from` to `to` steps: time follows pixels. */
static void rescale(de__dynres *d, u32 from, u32 to) {
    const f32 k = ((f32)to / (f32)from) * ((f32)to / (f32)from);
    d->ema_ms *= k;
    for (u32 i = 0; i < d->ring_n; ++i)
        d->ring[i] *= k;
}

void de__dynres_update(de__dynres *d, f32 target_ms, f32 min_scale, f32 max_scale, f32 gpu_ms) {
    if (!(gpu_ms > 0.0f) || !isfinite(gpu_ms) || !(target_ms > 0.0f))
        return;
    u32 lo, hi;
    limits(min_scale, max_scale, &lo, &hi);
    if (!d->active) {
        d->active = true;
        d->steps = hi;
    }
    /* A limit moved (the settings changed): follow it, the filters are rescaled to it. */
    u32 clamped = d->steps > hi ? hi : (d->steps < lo ? lo : d->steps);
    if (clamped != d->steps) {
        if (d->ring_n > 0)
            rescale(d, d->steps, clamped);
        d->steps = clamped;
    }

    if (d->ring_n == 0) {
        d->ema_ms = gpu_ms;
    } else {
        d->ema_ms += EMA_ALPHA * (gpu_ms - d->ema_ms);
    }
    d->ring[d->ring_head] = gpu_ms;
    d->ring_head = (d->ring_head + 1u) % DE__DYNRES_WINDOW;
    if (d->ring_n < DE__DYNRES_WINDOW)
        ++d->ring_n;

    if (d->hold) { /* DENG-1292: frozen; the filters above keep following the timings */
        d->calm = 0;
        return;
    }
    if (d->wait > 0) {
        --d->wait;
        return;
    }
    f32 est = d->ema_ms;
    const f32 guard = P90_WEIGHT * p90(d);
    if (guard > est)
        est = guard;

    const f32 cur = (f32)d->steps;
    if (est > target_ms) {
        d->calm = 0;
        if (d->steps <= lo)
            return;
        /* Pixels needed: cur * sqrt(target / est), rounded down. */
        const f32 want = cur * sqrtf(target_ms * UP_MARGIN / est);
        u32 to = (u32)floorf(want);
        if (to >= d->steps)
            to = d->steps - 1u;
        if (d->steps - to > DE__DYNRES_MAX_DROP)
            to = d->steps - DE__DYNRES_MAX_DROP;
        if (to < lo)
            to = lo;
        const u32 from = d->steps;
        d->steps = to;
        rescale(d, from, to);
        d->wait = DE__DYNRES_SETTLE;
        return;
    }
    if (est < (DE__DYNRES_UP_BAND * target_ms) && d->steps < hi) {
        const f32 next = cur + 1.0f;
        const f32 predicted = est * (next / cur) * (next / cur);
        if (predicted <= target_ms * UP_MARGIN) {
            if (++d->calm >= DE__DYNRES_UP_HOLD) {
                const u32 from = d->steps;
                d->steps += 1u;
                rescale(d, from, d->steps);
                d->calm = 0;
                d->wait = DE__DYNRES_SETTLE;
            }
            return;
        }
    }
    d->calm = 0;
}
