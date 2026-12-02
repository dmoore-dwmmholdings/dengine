/* biquad.c: RBJ Audio EQ Cookbook biquads (DENG-107). See dsp_internal.h. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>

#define DE__PI 3.14159265358979323846

void de__biquad_design(de__biquad *c, de__biquad_type type, f64 rate, f64 freq, f64 q,
                       f64 gain_db) {
    const f64 fmax = 0.49 * rate;
    freq = freq < 1.0 ? 1.0 : freq > fmax ? fmax : freq;
    q = q < 0.05 ? 0.05 : q > 50.0 ? 50.0 : q;
    const f64 w = 2.0 * DE__PI * freq / rate, cw = cos(w), sw = sin(w);
    const f64 alpha = sw / (2.0 * q), A = pow(10.0, gain_db / 40.0);
    f64 b0, b1, b2, a0, a1, a2;
    switch (type) {
    case DE__BQ_LOWPASS:
        b0 = (1.0 - cw) * 0.5;
        b1 = 1.0 - cw;
        b2 = b0;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cw;
        a2 = 1.0 - alpha;
        break;
    case DE__BQ_HIGHPASS:
        b0 = (1.0 + cw) * 0.5;
        b1 = -(1.0 + cw);
        b2 = b0;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cw;
        a2 = 1.0 - alpha;
        break;
    case DE__BQ_BANDPASS:
        b0 = alpha;
        b1 = 0.0;
        b2 = -alpha;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cw;
        a2 = 1.0 - alpha;
        break;
    case DE__BQ_PEAK:
        b0 = 1.0 + alpha * A;
        b1 = -2.0 * cw;
        b2 = 1.0 - alpha * A;
        a0 = 1.0 + alpha / A;
        a1 = -2.0 * cw;
        a2 = 1.0 - alpha / A;
        break;
    case DE__BQ_LOWSHELF: {
        const f64 s = 2.0 * sqrt(A) * alpha;
        b0 = A * ((A + 1.0) - (A - 1.0) * cw + s);
        b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cw);
        b2 = A * ((A + 1.0) - (A - 1.0) * cw - s);
        a0 = (A + 1.0) + (A - 1.0) * cw + s;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cw);
        a2 = (A + 1.0) + (A - 1.0) * cw - s;
        break;
    }
    case DE__BQ_HIGHSHELF:
    default: {
        const f64 s = 2.0 * sqrt(A) * alpha;
        b0 = A * ((A + 1.0) + (A - 1.0) * cw + s);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw);
        b2 = A * ((A + 1.0) + (A - 1.0) * cw - s);
        a0 = (A + 1.0) - (A - 1.0) * cw + s;
        a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw);
        a2 = (A + 1.0) - (A - 1.0) * cw - s;
        break;
    }
    }
    c->b0 = (f32)(b0 / a0);
    c->b1 = (f32)(b1 / a0);
    c->b2 = (f32)(b2 / a0);
    c->a1 = (f32)(a1 / a0);
    c->a2 = (f32)(a2 / a0);
}

void de__biquad_run(const de__biquad *c, de__biquad_z *z, f32 *buf, u32 frames, u32 channels) {
    const f32 b0 = c->b0, b1 = c->b1, b2 = c->b2, a1 = c->a1, a2 = c->a2;
    for (u32 ch = 0; ch < channels; ++ch) {
        f32 z1 = z[ch].z1, z2 = z[ch].z2;
        f32 *p = buf + ch;
        for (u32 f = 0; f < frames; ++f, p += channels) {
            const f32 x = *p, y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            *p = y;
        }
        z[ch].z1 = z1;
        z[ch].z2 = z2;
    }
}

f64 de__biquad_magnitude(const de__biquad *c, f64 rate, f64 freq) {
    const f64 w = 2.0 * DE__PI * freq / rate;
    const f64 c1 = cos(w), s1 = sin(w), c2 = cos(2.0 * w), s2 = sin(2.0 * w);
    /* H = (b0 + b1 z^-1 + b2 z^-2) / (1 + a1 z^-1 + a2 z^-2), z^-k = cos kw - j sin kw */
    const f64 nr = c->b0 + c->b1 * c1 + c->b2 * c2, ni = -(c->b1 * s1 + c->b2 * s2);
    const f64 dr = 1.0 + c->a1 * c1 + c->a2 * c2, di = -(c->a1 * s1 + c->a2 * s2);
    return sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
}
