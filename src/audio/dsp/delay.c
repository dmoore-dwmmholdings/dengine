/* delay.c: DE_FX_DELAY, a feedback delay with optional damping and ping-pong (DENG-107). See
 * dsp_internal.h. One line of 2 s + 2 frames per channel; read with linear interpolation. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>
#include <string.h>

#define DE__PI_F 3.14159265f

enum { DLY_TIME, DLY_FEEDBACK, DLY_DAMPING, DLY_WET, DLY_DRY, DLY_PING_PONG, DLY_PARAMS };
static const de__fx_param delay_params[DLY_PARAMS] = {
    {"time_ms", 1.f, 2000.f, 250.f, DE__FXP_SMOOTH},
    {"feedback", 0.f, 0.99f, 0.3f, DE__FXP_SMOOTH},
    {"damping_hz", 0.f, 20000.f, 0.f, DE__FXP_DISCRETE},
    {"wet", 0.f, 1.f, 0.5f, DE__FXP_SMOOTH},
    {"dry", 0.f, 1.f, 1.f, DE__FXP_SMOOTH},
    {"ping_pong", 0.f, 1.f, 0.f, DE__FXP_DISCRETE},
};

typedef struct delay_state {
    de__fx_params p; /* first */
    u32 rate, channels;
    u32 len; /* frames per line */
    u32 w;   /* write position */
    f32 time, feedback, wet, dry; /* values at the end of the last chunk (time in frames) */
    f32 kd;                       /* damping one-pole coefficient, 0 = off */
    f32 lp[DE__FX_MAX_CHANNELS];
    /* Then: f32 line[channels][len]. */
} delay_state;

static u32 delay_len(u32 rate) {
    return 2u * rate + 2u;
}

static size_t delay_size(u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    return sizeof(delay_state) + sizeof(f32) * (size_t)delay_len(rate) * channels;
}

static f32 *delay_line(delay_state *s, u32 c) {
    return (f32 *)(void *)(s + 1) + (size_t)c * s->len;
}

static f32 delay_frames(const delay_state *s) {
    const f32 d = s->p.cur[DLY_TIME] * (f32)s->rate / 1000.f;
    return d < 1.f ? 1.f : d > (f32)(s->len - 2u) ? (f32)(s->len - 2u) : d;
}

static void delay_derive(delay_state *s) {
    const f32 fc = s->p.cur[DLY_DAMPING];
    s->kd = fc < 1.f ? 0.f
                     : 1.f - expf(-2.f * DE__PI_F * (fc < 20.f ? 20.f : fc) / (f32)s->rate);
}

static void delay_reset(void *state) {
    delay_state *s = (delay_state *)state;
    de__fx_params_snap(&s->p);
    memset(delay_line(s, 0), 0, sizeof(f32) * (size_t)s->len * s->channels);
    memset(s->lp, 0, sizeof s->lp);
    s->w = 0;
    s->time = delay_frames(s);
    s->feedback = s->p.cur[DLY_FEEDBACK];
    s->wet = s->p.cur[DLY_WET];
    s->dry = s->p.cur[DLY_DRY];
    delay_derive(s);
}

static void delay_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    delay_state *s = (delay_state *)state;
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, delay_params, DLY_PARAMS, rate);
    s->rate = rate;
    s->channels = channels < DE__FX_MAX_CHANNELS ? channels : DE__FX_MAX_CHANNELS;
    s->len = delay_len(rate);
    delay_reset(s);
}

static void delay_set(void *state, u32 param, f32 value) {
    if (param == DLY_PING_PONG)
        value = value >= 0.5f ? 1.f : 0.f;
    de__fx_params_set(&((delay_state *)state)->p, param, value);
}

/* Line `c` read `d` frames behind the write position (1 <= d <= len - 2). */
static f32 delay_read(delay_state *s, u32 c, f32 d) {
    const f32 *line = delay_line(s, c);
    const u32 di = (u32)d;
    const f32 fr = d - (f32)di;
    const u32 i0 = (s->w + s->len - di) % s->len, i1 = (i0 + s->len - 1u) % s->len;
    return line[i0] + (line[i1] - line[i0]) * fr;
}

static void delay_process(void *state, f32 *buf, u32 frames, u32 channels) {
    delay_state *s = (delay_state *)state;
    DE_ASSERT(channels <= s->channels);
    const u32 stride = channels;
    channels = channels < s->channels ? channels : s->channels;
    if (de__fx_params_take_snap(&s->p)) {
        s->time = delay_frames(s);
        s->feedback = s->p.cur[DLY_FEEDBACK];
        s->wet = s->p.cur[DLY_WET];
        s->dry = s->p.cur[DLY_DRY];
    }
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        f32 *p = buf + (size_t)off * stride;
        if (de__fx_params_step(&s->p))
            delay_derive(s);
        const f32 inv = 1.f / (f32)n;
        const f32 t1 = delay_frames(s), fb1 = s->p.cur[DLY_FEEDBACK], wet1 = s->p.cur[DLY_WET],
                  dry1 = s->p.cur[DLY_DRY];
        const f32 dt = (t1 - s->time) * inv, dfb = (fb1 - s->feedback) * inv,
                  dwet = (wet1 - s->wet) * inv, ddry = (dry1 - s->dry) * inv;
        const bool ping = s->p.cur[DLY_PING_PONG] != 0.f && channels >= 2;
        const f32 kd = s->kd;
        for (u32 f = 0; f < n; ++f) {
            const f32 k = (f32)(f + 1);
            const f32 d = s->time + dt * k, fb = s->feedback + dfb * k, wet = s->wet + dwet * k,
                      dry = s->dry + ddry * k;
            f32 *x = p + (size_t)f * stride;
            f32 r[DE__FX_MAX_CHANNELS], rf[DE__FX_MAX_CHANNELS]; /* rf: damped, fed back */
            for (u32 c = 0; c < channels; ++c) {
                r[c] = rf[c] = delay_read(s, c, d);
                if (kd > 0.f) {
                    s->lp[c] += kd * (r[c] - s->lp[c]);
                    rf[c] = s->lp[c];
                }
            }
            for (u32 c = 0; c < channels; ++c) {
                f32 in;
                if (ping && c < 2) /* mono input into the left line; the lines feed each other */
                    in = c == 0 ? 0.5f * (x[0] + x[1]) + fb * rf[1] : fb * rf[0];
                else
                    in = x[c] + fb * rf[c];
                delay_line(s, c)[s->w] = in;
                x[c] = dry * x[c] + wet * r[c];
            }
            s->w = s->w + 1u == s->len ? 0u : s->w + 1u;
        }
        s->time = t1;
        s->feedback = fb1;
        s->wet = wet1;
        s->dry = dry1;
    }
}

const de__fx_vtable de__fx_delay = {DE_FX_DELAY, "delay",     delay_params, DLY_PARAMS,
                                    delay_size,  delay_init,  delay_reset,  delay_set,
                                    delay_process, NULL};
