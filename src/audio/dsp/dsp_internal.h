/*
 * dsp_internal.h: the bus effect interface (DENG-107; SPEC §14 "Mixer", "Graph"). Include as
 * "audio/dsp/dsp_internal.h". Stable after DENG-107: DENG-108 (reverb, convolution) and DENG-109
 * (ducker) plug into it by adding their vtable to the registry in effect_registry.c.
 *
 * An effect kind is a de__fx_vtable. Its state is one block of memory from the effect pool
 * (allocated at de_audio_create, never on the audio thread):
 *   - state_size(rate, max_block, channels): bytes of state for that configuration. Called at
 *     create for every registered kind; states of at most DE__FX_SMALL_STATE bytes go to the small
 *     slots, bigger ones to the large slots (de_audio_desc.max_effects, max_large_effects).
 *   - init(state, rate, max_block, channels): sets the defaults and clears the history. Runs on
 *     the game thread in de_audio_effect_add, before the mixer sees the state.
 *   - reset(state): clears the history (filters, envelopes, lines) and snaps every smoothed
 *     parameter to its target. May cost O(state size). Any thread that owns the state.
 *   - set_param(state, param, value): `param` is an index into `params`; the game thread maps the
 *     de_name to it (de__fx_param_find), so the audio thread never hashes a name. `value` is
 *     already clamped to the parameter's range. Audio thread.
 *   - process(state, interleaved, frames, channels): in place; frames <= max_block, channels <=
 *     the init value. Audio thread: no allocation, lock, syscall or wait.
 *   - latency(state): frames of delay the effect adds, or NULL for none. Audio thread.
 *
 * Every state starts with a de__fx_params (the smoothed parameter values). The mixer snaps it
 * (de__fx_params_snap) when parameters arrive before the effect has run once.
 *
 * Smoothing: continuous parameters move to their target with a one-pole of about 10 ms, stepped
 * once per DE__FX_CHUNK frames (dB levels, DE__FXP_DB, in the linear domain); effects interpolate
 * gains linearly inside the chunk, so a gain step makes no click. Discrete parameters
 * (DE__FXP_DISCRETE) apply at once.
 *
 * Denormals: the mixer thread runs with FTZ/DAZ (de_fp_env_init_thread), so decaying filters and
 * feedback lines cost the same as any other signal. No -ffast-math (SPEC §3.2).
 */
#ifndef DE_AUDIO_DSP_INTERNAL_H
#define DE_AUDIO_DSP_INTERNAL_H

#include <dengine/de_audio.h>

#include <stddef.h>

#define DE__FX_MAX_CHANNELS 8u
#define DE__FX_MAX_PARAMS   16u
#define DE__FX_CHUNK        16u    /* frames per parameter smoothing step */
#define DE__FX_SMOOTH_SEC   0.010f /* one-pole time constant of parameter smoothing */
#define DE__FX_SMALL_STATE  16384u /* larger states use the large slots */
#define DE__FX_KIND_COUNT   ((u32)DE_FX_DUCKER + 1u)

/* ---- Parameters ------------------------------------------------------------------------------ */

enum {
    DE__FXP_SMOOTH = 0,        /* one-pole toward the target, per chunk */
    DE__FXP_DISCRETE = 1u << 0, /* applies at once */
    DE__FXP_DB = 1u << 1        /* a level in dB: smoothed as a linear gain, so a step of tens of
                                   dB still moves the output by under 0.01 per frame */
};

typedef struct de__fx_param {
    const char *name; /* de_name_from(name) is what callers pass */
    f32 min, max, def;
    u32 flags;
} de__fx_param;

typedef struct de__fx_params {
    const de__fx_param *table;
    u32 count;
    bool dirty;   /* set by set/snap; effects recompute derived values and clear it */
    bool snapped; /* set by snap: effects restart their per-chunk ramps from the values
                     (de__fx_params_take_snap), so a value set before the first run is not
                     glided into */
    f32 k;      /* one-pole coefficient per chunk */
    f32 cur[DE__FX_MAX_PARAMS], target[DE__FX_MAX_PARAMS];
} de__fx_params;

/** Sets every parameter to its default (cur = target) and computes the chunk coefficient. */
void de__fx_params_init(de__fx_params *p, const de__fx_param *table, u32 count, u32 rate);
/** Clamps `value` into the range and sets the target (and the value, for a discrete one). */
void de__fx_params_set(de__fx_params *p, u32 index, f32 value);
/** Every value jumps to its target. */
void de__fx_params_snap(de__fx_params *p);
/** True once after a snap (and clears it): the effect sets the gains it ramps from to `cur`. */
static inline bool de__fx_params_take_snap(de__fx_params *p) {
    const bool s = p->snapped;
    p->snapped = false;
    return s;
}
/** One chunk of smoothing. True when a value moved or `dirty` was set (and clears `dirty`). */
bool de__fx_params_step(de__fx_params *p);

/* ---- Effect kinds ---------------------------------------------------------------------------- */

typedef struct de__fx_vtable {
    de_effect_kind kind;
    const char *name;
    const de__fx_param *params;
    u32 param_count;
    size_t (*state_size)(u32 sample_rate, u32 max_block, u32 channels);
    void (*init)(void *state, u32 sample_rate, u32 max_block, u32 channels);
    void (*reset)(void *state);
    void (*set_param)(void *state, u32 param, f32 value);
    void (*process)(void *state, f32 *interleaved, u32 frames, u32 channels);
    u32 (*latency)(const void *state); /* NULL: 0 */
} de__fx_vtable;

/** The vtable of `kind`, or NULL when the kind is not implemented (yet) or out of range. */
const de__fx_vtable *de__fx_lookup(de_effect_kind kind);
/** Index of the parameter called `name` in `vt->params`, or -1. Game thread (hashes names). */
i32 de__fx_param_find(const de__fx_vtable *vt, de_name name);

extern const de__fx_vtable de__fx_eq;
extern const de__fx_vtable de__fx_lowpass;
extern const de__fx_vtable de__fx_highpass;
extern const de__fx_vtable de__fx_compressor;
extern const de__fx_vtable de__fx_limiter;
extern const de__fx_vtable de__fx_delay;
extern const de__fx_vtable de__fx_ducker; /* DENG-109 */

/** DENG-109: gives a ducker the key bus's block for its next process call (NULL: no key). The
 * mixer calls it on the audio thread before every process call of a DE_FX_DUCKER. */
void de__fx_ducker_bind(void *state, const f32 *key);

/* ---- Biquad (RBJ Audio EQ Cookbook, transposed direct form II) ------------------------------- */

typedef enum de__biquad_type {
    DE__BQ_LOWPASS,
    DE__BQ_HIGHPASS,
    DE__BQ_BANDPASS, /* constant 0 dB peak gain */
    DE__BQ_PEAK,
    DE__BQ_LOWSHELF,
    DE__BQ_HIGHSHELF
} de__biquad_type;

typedef struct de__biquad {
    f32 b0, b1, b2, a1, a2; /* normalized: a0 = 1 */
} de__biquad;

typedef struct de__biquad_z {
    f32 z1, z2;
} de__biquad_z;

/** Designs `c`. `freq` is clamped to 1 Hz .. 0.49 * rate, `q` to 0.05 .. 50. `gain_db` is used by
 * the peak and shelf types. Computed in double. */
void de__biquad_design(de__biquad *c, de__biquad_type type, f64 rate, f64 freq, f64 q,
                       f64 gain_db);
/** Filters `frames` interleaved frames in place; `z` holds one state per channel. */
void de__biquad_run(const de__biquad *c, de__biquad_z *z, f32 *buf, u32 frames, u32 channels);
/** |H(e^jw)| of `c` at `freq` (analytic; for tests and tools). */
f64 de__biquad_magnitude(const de__biquad *c, f64 rate, f64 freq);

/* ---- Helpers --------------------------------------------------------------------------------- */

/** dB to linear gain. */
f32 de__fx_db_to_gain(f32 db);
/** Multiplies `frames` frames by a gain that moves linearly from `g0` (first frame) toward `g1`
 * (reached after the last frame). */
void de__fx_gain_ramp(f32 *buf, u32 frames, u32 channels, f32 g0, f32 g1);

#endif /* DE_AUDIO_DSP_INTERNAL_H */
