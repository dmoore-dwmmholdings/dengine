/*
 * dynres.h: the per-view dynamic-resolution controller (DENG-1280). Internal to de_render; include
 * as "render/dynres.h". Pure arithmetic: no GPU, no allocation, no clock.
 *
 * Every GPU frame time the view's graph reports goes in through de__dynres_update. The controller
 * filters it (an EMA plus a guard from the p90 of the last DE__DYNRES_WINDOW samples) and keeps a
 * scale in whole steps of 1/DE__DYNRES_STEPS between the minimum and the view's configured
 * render_scale:
 *   - over the target: it drops at once, by the steps a "time follows pixels" model asks for (at
 *     least one, at most DE__DYNRES_MAX_DROP);
 *   - under DE__DYNRES_UP_BAND of the target for DE__DYNRES_UP_HOLD frames: it rises one step, and
 *     only when the model says the frame is still under the target after the step (so a rise never
 *     causes the next drop: no oscillation at steady load).
 * After a change the filters are rescaled to the new size and the controller waits
 * DE__DYNRES_SETTLE frames, since the next timings still belong to the old size.
 * DENG-1292: de__dynres_seed starts (or moves) the controller at a given scale, and
 * de__dynres_hold freezes the scale where it is: the timings still feed the filters, but nothing
 * changes until the hold is released. Neither is a reset: the filters and the scale are kept.
 */
#ifndef DE_RENDER_DYNRES_H
#define DE_RENDER_DYNRES_H

#include <dengine/de_base.h>

#define DE__DYNRES_STEPS 32u    /**< scale step: 1/32 */
#define DE__DYNRES_WINDOW 16u   /**< samples of the p90 guard */
#define DE__DYNRES_MAX_DROP 4u  /**< steps per drop */
#define DE__DYNRES_SETTLE 4u    /**< frames to wait after a change */
#define DE__DYNRES_UP_HOLD 8u   /**< frames under the band before a rise */
#define DE__DYNRES_UP_BAND 0.85f /**< fraction of the target below which it may rise */

typedef struct de__dynres {
    bool active;          /**< has a scale (false: reset, the next update starts at `max_scale`) */
    u32 steps;            /**< current scale, in 1/DE__DYNRES_STEPS */
    f32 ema_ms;           /**< filtered frame time at the current scale */
    f32 ring[DE__DYNRES_WINDOW];
    u32 ring_n, ring_head;
    u32 wait;             /**< frames before the next change */
    u32 calm;             /**< consecutive frames under the rise band */
    u64 last_frame;       /**< the frame index of the last timing fed (de__dynres_feed) */
    bool hold;            /**< DENG-1292: the scale is frozen (de__dynres_hold); a reset clears it */
} de__dynres;

/** Forgets everything: the view renders at its own scale (the controller is off). */
void de__dynres_reset(de__dynres *d);

/** The scale to render at now, in [min_scale, max_scale], a multiple of 1/DE__DYNRES_STEPS (the
 * ends are the exact limits when they are not on a step). Starts at max_scale. */
f32 de__dynres_scale(de__dynres *d, f32 min_scale, f32 max_scale);

/** DENG-1292: puts the scale at `scale` (clamped to [min_scale, max_scale], rounded to a step; a
 * scale that is not above 0 or not finite is ignored). A controller that has not started starts
 * there instead of at max_scale. A running one moves there at once: its filters are rescaled to
 * the new size and it waits DE__DYNRES_SETTLE frames, as after any change. A hold stays on. */
void de__dynres_seed(de__dynres *d, f32 scale, f32 min_scale, f32 max_scale);

/** DENG-1292: freezes (true) or releases (false) the scale. While held, de__dynres_update feeds
 * the filters and changes nothing else. A controller that has not started starts at max_scale. */
void de__dynres_hold(de__dynres *d, bool on, f32 min_scale, f32 max_scale);

/** Feeds one measured GPU frame time (ms) taken at the scale de__dynres_scale returned. Ignores
 * non-positive and non-finite values. */
void de__dynres_update(de__dynres *d, f32 target_ms, f32 min_scale, f32 max_scale, f32 gpu_ms);

#endif
