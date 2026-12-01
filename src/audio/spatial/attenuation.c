/*
 * src/audio/spatial/attenuation.c: distance attenuation models and DE_ATTEN_CURVE sampling
 * (DENG-1224). See spatial_internal.h.
 */
#include "audio/spatial/spatial_internal.h"

#include <math.h>

static f32 clamp01(f32 v) {
    if (!(v > 0.0f)) /* NaN too */
        return 0.0f;
    return v < 1.0f ? v : 1.0f;
}

f32 de__audio_curve_sample(const f32 *pts, u32 n, f32 t) {
    if (pts == NULL || n == 0)
        return 0.0f;
    if (n == 1)
        return pts[0];
    const f32 x = clamp01(t) * (f32)(n - 1);
    u32 i = (u32)x;
    if (i >= n - 1)
        return pts[n - 1];
    const f32 f = x - (f32)i;
    return pts[i] + (pts[i + 1] - pts[i]) * f;
}

de__audio_atten de__audio_attenuate(const DeAudioSource *s, f32 distance) {
    de__audio_atten r = {1.0f, 1.0f, 1.0f};
    if (s == NULL)
        return r;
    f32 d = distance > 0.0f ? distance : 0.0f; /* NaN reads as 0 */
    f32 lo = s->min_distance > 0.0f ? s->min_distance : 0.0f;
    f32 hi = s->max_distance;
    if (!(hi > lo + 1e-6f))
        hi = lo + 1e-6f;
    const bool curve = s->attenuation == DE_ATTEN_CURVE;
    const u32 n = DE_AUDIO_CURVE_POINTS;
    if (d <= lo) {
        if (curve) {
            r.gain = s->gain_curve[0];
            r.lowpass = s->lowpass_curve[0];
            r.spread = s->spread_curve[0];
        }
        return r;
    }
    const f32 t = d >= hi ? 1.0f : (d - lo) / (hi - lo);
    switch (s->attenuation) {
    case DE_ATTEN_LINEAR:
        r.gain = 1.0f - t;
        break;
    case DE_ATTEN_EXPONENTIAL:
        r.gain = (1.0f - t) * (1.0f - t);
        break;
    case DE_ATTEN_CURVE:
        r.gain = de__audio_curve_sample(s->gain_curve, n, t);
        r.lowpass = de__audio_curve_sample(s->lowpass_curve, n, t);
        r.spread = de__audio_curve_sample(s->spread_curve, n, t);
        break;
    case DE_ATTEN_INVERSE:
    default:
        r.gain = (lo > 1e-3f ? lo : 1e-3f) / d;
        break;
    }
    r.gain = clamp01(r.gain);
    r.lowpass = clamp01(r.lowpass);
    r.spread = clamp01(r.spread);
    return r;
}
