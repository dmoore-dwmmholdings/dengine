/*
 * src/audio/spatial/spatial_internal.h: distance attenuation of a DeAudioSource (DENG-1224).
 *
 * The first piece of the S26 spatializer (DENG-110 owns the rest of src/audio/spatial: panner,
 * doppler, cones). Pure functions, any thread, no allocation; the editor's audio.voices topic
 * and the DIDE mock engine (mock-engine/src/audio.rs) use the same model.
 */
#ifndef DE_AUDIO_SPATIAL_INTERNAL_H
#define DE_AUDIO_SPATIAL_INTERNAL_H

#include <dengine/de_audio.h>

typedef struct de__audio_atten {
    f32 gain;    /* linear gain 0..1, before DeAudioSource.volume */
    f32 lowpass; /* low-pass cutoff as a fraction of open, 0..1 (1 = no filtering) */
    f32 spread;  /* stereo spread 0..1 (1 = full) */
} de__audio_atten;

/* The value of the curve `pts[0..n-1]` (points spaced evenly over 0..1) at `t`, interpolated
 * linearly. `t` is clamped to 0..1; NaN reads as 0. n == 0 gives 0, n == 1 gives pts[0]. */
f32 de__audio_curve_sample(const f32 *pts, u32 n, f32 t);

/*
 * The attenuation of `s` at `distance` metres from the listener. min_distance is clamped to at
 * least 0 and max_distance to more than min_distance. Inside min_distance everything is 1 (for
 * DE_ATTEN_CURVE: the curves' first points). With t = (d - min) / (max - min):
 * - DE_ATTEN_INVERSE: gain max(min, 1e-3) / d, which keeps falling past max_distance.
 * - DE_ATTEN_LINEAR: gain 1 - t, 0 from max_distance.
 * - DE_ATTEN_EXPONENTIAL: gain (1 - t)^2, 0 from max_distance.
 * - DE_ATTEN_CURVE: gain_curve, lowpass_curve and spread_curve sampled at t (held at the last
 *   point from max_distance). The other models leave lowpass and spread at 1.
 * NaN or negative distances read as 0. An unknown model reads as DE_ATTEN_INVERSE.
 */
de__audio_atten de__audio_attenuate(const DeAudioSource *s, f32 distance);

#endif /* DE_AUDIO_SPATIAL_INTERNAL_H */
