/* eq.c: DE_FX_EQ (4 bands), DE_FX_LOWPASS and DE_FX_HIGHPASS (DENG-107). See dsp_internal.h. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>
#include <string.h>

/* ---- DE_FX_EQ: band 0 low shelf, 1 and 2 peak, 3 high shelf, then the output gain. ---------- */

enum { EQ_GAIN, EQ_B0 }; /* band n: EQ_B0 + 3n gain_db, + 1 freq_hz, + 2 q */
#define EQ_BAND(n, f, q)                                                                           \
    {"b" #n "_gain_db", -24.f, 24.f, 0.f, DE__FXP_SMOOTH},                                         \
        {"b" #n "_freq_hz", 20.f, 20000.f, f, DE__FXP_SMOOTH}, {"b" #n "_q", 0.1f, 20.f, q,         \
                                                                DE__FXP_SMOOTH}
static const de__fx_param eq_params[] = {
    {"gain_db", -60.f, 24.f, 0.f, DE__FXP_DB},
    EQ_BAND(0, 100.f, 0.707f),
    EQ_BAND(1, 500.f, 1.f),
    EQ_BAND(2, 2000.f, 1.f),
    EQ_BAND(3, 8000.f, 0.707f),
};
#define EQ_PARAMS ((u32)(sizeof eq_params / sizeof eq_params[0]))

typedef struct eq_state {
    de__fx_params p; /* first */
    u32 rate, channels;
    f32 gain;
    de__biquad c[4];
    de__biquad_z z[4][DE__FX_MAX_CHANNELS];
} eq_state;

static const de__biquad_type eq_types[4] = {DE__BQ_LOWSHELF, DE__BQ_PEAK, DE__BQ_PEAK,
                                            DE__BQ_HIGHSHELF};

static void eq_design(eq_state *s) {
    for (u32 n = 0; n < 4; ++n) {
        const f32 *v = &s->p.cur[EQ_B0 + 3 * n];
        de__biquad_design(&s->c[n], eq_types[n], s->rate, v[1], v[2], v[0]);
    }
}

static size_t eq_size(u32 rate, u32 max_block, u32 channels) {
    (void)rate;
    (void)max_block;
    (void)channels;
    return sizeof(eq_state);
}

static void eq_reset(void *state) {
    eq_state *s = (eq_state *)state;
    de__fx_params_snap(&s->p);
    memset(s->z, 0, sizeof s->z);
    s->gain = de__fx_db_to_gain(s->p.cur[EQ_GAIN]);
    eq_design(s);
}

static void eq_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    eq_state *s = (eq_state *)state;
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, eq_params, EQ_PARAMS, rate);
    s->rate = rate;
    s->channels = channels < DE__FX_MAX_CHANNELS ? channels : DE__FX_MAX_CHANNELS;
    eq_reset(s);
}

static void eq_set(void *state, u32 param, f32 value) {
    de__fx_params_set(&((eq_state *)state)->p, param, value);
}

static void eq_process(void *state, f32 *buf, u32 frames, u32 channels) {
    eq_state *s = (eq_state *)state;
    channels = channels < s->channels ? channels : s->channels;
    if (de__fx_params_take_snap(&s->p))
        s->gain = de__fx_db_to_gain(s->p.cur[EQ_GAIN]);
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        f32 *p = buf + (size_t)off * channels;
        f32 g1 = s->gain;
        if (de__fx_params_step(&s->p)) {
            eq_design(s);
            g1 = de__fx_db_to_gain(s->p.cur[EQ_GAIN]);
        }
        for (u32 b = 0; b < 4; ++b) {
            /* A band at exactly 0 dB is bypassed: a flat EQ is bit-exact, and the f32
             * coefficients of a low shelf near DC do not leave a residual gain. It restarts from
             * silence; at a small gain the start transient is as small as the gain. */
            if (s->p.cur[EQ_B0 + 3 * b] == 0.f) {
                memset(s->z[b], 0, sizeof s->z[b]);
                continue;
            }
            de__biquad_run(&s->c[b], s->z[b], p, n, channels);
        }
        de__fx_gain_ramp(p, n, channels, s->gain, g1);
        s->gain = g1;
    }
}

const de__fx_vtable de__fx_eq = {DE_FX_EQ, "eq",     eq_params, EQ_PARAMS, eq_size, eq_init,
                                 eq_reset, eq_set,   eq_process, NULL};

/* ---- DE_FX_LOWPASS, DE_FX_HIGHPASS: 12 dB/oct (one SVF stage) or 24 dB/oct (two, Butterworth Qs
 * scaled by q / 0.7071). ------------------------------------------------------------------------ */

enum { PASS_CUTOFF, PASS_Q, PASS_SLOPE, PASS_GAIN, PASS_PARAMS };
static const de__fx_param lowpass_params[PASS_PARAMS] = {
    {"cutoff_hz", 10.f, 22000.f, 20000.f, DE__FXP_SMOOTH},
    {"q", 0.1f, 20.f, 0.707f, DE__FXP_SMOOTH},
    {"slope", 12.f, 24.f, 12.f, DE__FXP_DISCRETE},
    {"gain_db", -60.f, 24.f, 0.f, DE__FXP_DB},
};
static const de__fx_param highpass_params[PASS_PARAMS] = {
    {"cutoff_hz", 10.f, 22000.f, 20.f, DE__FXP_SMOOTH},
    {"q", 0.1f, 20.f, 0.707f, DE__FXP_SMOOTH},
    {"slope", 12.f, 24.f, 12.f, DE__FXP_DISCRETE},
    {"gain_db", -60.f, 24.f, 0.f, DE__FXP_DB},
};

/* Topology-preserving-transform state-variable filter (A. Simper, "Linear trapezoidal integrated
 * SVF"): the same response as the RBJ low-pass and high-pass biquads, and stable while the cutoff
 * moves fast, which a direct-form biquad at a high Q is not. */
typedef struct pass_svf {
    f32 k, a1, a2, a3; /* k = 1 / q */
} pass_svf;

typedef struct pass_z {
    f32 ic1, ic2;
} pass_z;

typedef struct pass_state {
    de__fx_params p; /* first */
    bool high;       /* high-pass */
    u32 rate, channels;
    bool steep; /* 24 dB/oct */
    f32 gain;
    pass_svf c[2];
    pass_z z[2][DE__FX_MAX_CHANNELS];
} pass_state;

static void svf_design(pass_svf *c, f64 rate, f64 fc, f64 q) {
    fc = fc < 1.0 ? 1.0 : fc > 0.49 * rate ? 0.49 * rate : fc;
    q = q < 0.05 ? 0.05 : q > 50.0 ? 50.0 : q;
    const f64 g = tan(3.14159265358979323846 * fc / rate), k = 1.0 / q;
    const f64 a1 = 1.0 / (1.0 + g * (g + k));
    c->k = (f32)k;
    c->a1 = (f32)a1;
    c->a2 = (f32)(g * a1);
    c->a3 = (f32)(g * g * a1);
}

static void svf_run(const pass_svf *c, pass_z *z, bool high, f32 *buf, u32 frames, u32 channels) {
    for (u32 ch = 0; ch < channels; ++ch) {
        f32 ic1 = z[ch].ic1, ic2 = z[ch].ic2;
        for (u32 f = 0; f < frames; ++f) {
            f32 *x = &buf[(size_t)f * channels + ch];
            const f32 v0 = *x, v3 = v0 - ic2;
            const f32 v1 = c->a1 * ic1 + c->a2 * v3;
            const f32 v2 = ic2 + c->a2 * ic1 + c->a3 * v3;
            ic1 = 2.f * v1 - ic1;
            ic2 = 2.f * v2 - ic2;
            *x = high ? v0 - c->k * v1 - v2 : v2;
        }
        z[ch].ic1 = ic1;
        z[ch].ic2 = ic2;
    }
}

static void pass_design(pass_state *s) {
    const bool steep = s->p.cur[PASS_SLOPE] >= 18.f;
    if (steep != s->steep) /* the second stage starts from silence */
        memset(s->z[1], 0, sizeof s->z[1]);
    s->steep = steep;
    const f64 fc = s->p.cur[PASS_CUTOFF], q = s->p.cur[PASS_Q];
    if (!steep) {
        svf_design(&s->c[0], s->rate, fc, q);
        return;
    }
    const f64 scale = q / 0.70710678;
    svf_design(&s->c[0], s->rate, fc, 0.54119610 * scale);
    svf_design(&s->c[1], s->rate, fc, 1.30656296 * scale);
}

static size_t pass_size(u32 rate, u32 max_block, u32 channels) {
    (void)rate;
    (void)max_block;
    (void)channels;
    return sizeof(pass_state);
}

static void pass_reset(void *state) {
    pass_state *s = (pass_state *)state;
    de__fx_params_snap(&s->p);
    memset(s->z, 0, sizeof s->z);
    s->gain = de__fx_db_to_gain(s->p.cur[PASS_GAIN]);
    pass_design(s);
}

static void pass_init(pass_state *s, bool high, const de__fx_param *params, u32 rate,
                      u32 channels) {
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, params, PASS_PARAMS, rate);
    s->high = high;
    s->rate = rate;
    s->channels = channels < DE__FX_MAX_CHANNELS ? channels : DE__FX_MAX_CHANNELS;
    pass_reset(s);
}

static void lowpass_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    pass_init((pass_state *)state, false, lowpass_params, rate, channels);
}

static void highpass_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    pass_init((pass_state *)state, true, highpass_params, rate, channels);
}

static void pass_set(void *state, u32 param, f32 value) {
    if (param == PASS_SLOPE) /* 12 or 24 */
        value = value >= 18.f ? 24.f : 12.f;
    de__fx_params_set(&((pass_state *)state)->p, param, value);
}

static void pass_process(void *state, f32 *buf, u32 frames, u32 channels) {
    pass_state *s = (pass_state *)state;
    channels = channels < s->channels ? channels : s->channels;
    if (de__fx_params_take_snap(&s->p))
        s->gain = de__fx_db_to_gain(s->p.cur[PASS_GAIN]);
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        f32 *p = buf + (size_t)off * channels;
        f32 g1 = s->gain;
        if (de__fx_params_step(&s->p)) {
            pass_design(s);
            g1 = de__fx_db_to_gain(s->p.cur[PASS_GAIN]);
        }
        svf_run(&s->c[0], s->z[0], s->high, p, n, channels);
        if (s->steep)
            svf_run(&s->c[1], s->z[1], s->high, p, n, channels);
        de__fx_gain_ramp(p, n, channels, s->gain, g1);
        s->gain = g1;
    }
}

const de__fx_vtable de__fx_lowpass = {DE_FX_LOWPASS, "lowpass",   lowpass_params, PASS_PARAMS,
                                      pass_size,     lowpass_init, pass_reset,    pass_set,
                                      pass_process,  NULL};
const de__fx_vtable de__fx_highpass = {DE_FX_HIGHPASS, "highpass",    highpass_params, PASS_PARAMS,
                                       pass_size,      highpass_init, pass_reset,      pass_set,
                                       pass_process,   NULL};
