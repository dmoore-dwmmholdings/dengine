/* dynamics.c: DE_FX_COMPRESSOR and DE_FX_LIMITER (DENG-107). See dsp_internal.h. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>
#include <string.h>

static f32 lin_to_db(f32 x) {
    return 20.f * log10f(x > 1e-9f ? x : 1e-9f);
}

static f32 time_coef(f32 ms, u32 rate) {
    return (f32)exp(-1.0 / ((f64)ms * 0.001 * (f64)rate));
}

/* ---- DE_FX_COMPRESSOR: feed-forward, stereo-linked, soft knee (Giannoulis, Massberg and Reiss,
 * "Digital Dynamic Range Compressor Design", JAES 2012), smoothed decoupled peak detector in the
 * gain-reduction (dB) domain. ------------------------------------------------------------------ */

enum { CMP_THRESHOLD, CMP_RATIO, CMP_KNEE, CMP_ATTACK, CMP_RELEASE, CMP_MAKEUP, CMP_RMS,
       CMP_PARAMS };
static const de__fx_param compressor_params[CMP_PARAMS] = {
    {"threshold_db", -60.f, 0.f, -20.f, DE__FXP_SMOOTH},
    {"ratio", 1.f, 50.f, 4.f, DE__FXP_SMOOTH},
    {"knee_db", 0.f, 24.f, 6.f, DE__FXP_SMOOTH},
    {"attack_ms", 0.1f, 500.f, 10.f, DE__FXP_DISCRETE},
    {"release_ms", 1.f, 5000.f, 100.f, DE__FXP_DISCRETE},
    {"makeup_db", 0.f, 40.f, 0.f, DE__FXP_DB},
    {"rms", 0.f, 1.f, 0.f, DE__FXP_DISCRETE},
};

typedef struct compressor_state {
    de__fx_params p; /* first */
    u32 rate, channels;
    f32 a_attack, a_release, a_rms;
    f32 y1, yl; /* detector stages, dB of gain reduction */
    f32 ms;     /* RMS mean square */
    f32 makeup; /* linear, at the end of the last chunk */
} compressor_state;

static size_t compressor_size(u32 rate, u32 max_block, u32 channels) {
    (void)rate;
    (void)max_block;
    (void)channels;
    return sizeof(compressor_state);
}

static void compressor_coefs(compressor_state *s) {
    s->a_attack = time_coef(s->p.cur[CMP_ATTACK], s->rate);
    s->a_release = time_coef(s->p.cur[CMP_RELEASE], s->rate);
}

static void compressor_reset(void *state) {
    compressor_state *s = (compressor_state *)state;
    de__fx_params_snap(&s->p);
    s->y1 = s->yl = s->ms = 0.f;
    s->makeup = de__fx_db_to_gain(s->p.cur[CMP_MAKEUP]);
    compressor_coefs(s);
}

static void compressor_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    compressor_state *s = (compressor_state *)state;
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, compressor_params, CMP_PARAMS, rate);
    s->rate = rate;
    s->channels = channels;
    s->a_rms = time_coef(10.f, rate);
    compressor_reset(s);
}

static void compressor_set(void *state, u32 param, f32 value) {
    if (param == CMP_RMS)
        value = value >= 0.5f ? 1.f : 0.f;
    de__fx_params_set(&((compressor_state *)state)->p, param, value);
}

/* Static curve: output level (dB) for input level x (dB). */
static f32 compressor_curve(f32 x, f32 t, f32 r, f32 w) {
    const f32 d = x - t;
    if (2.f * d < -w)
        return x;
    if (w > 0.f && 2.f * (d < 0 ? -d : d) <= w) {
        const f32 e = d + 0.5f * w;
        return x + (1.f / r - 1.f) * e * e / (2.f * w);
    }
    return t + d / r;
}

static void compressor_process(void *state, f32 *buf, u32 frames, u32 channels) {
    compressor_state *s = (compressor_state *)state;
    const f32 inv_ch = 1.f / (f32)(channels ? channels : 1);
    if (de__fx_params_take_snap(&s->p))
        s->makeup = de__fx_db_to_gain(s->p.cur[CMP_MAKEUP]);
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        f32 *p = buf + (size_t)off * channels;
        if (de__fx_params_step(&s->p))
            compressor_coefs(s);
        const f32 t = s->p.cur[CMP_THRESHOLD], r = s->p.cur[CMP_RATIO], w = s->p.cur[CMP_KNEE];
        const bool rms = s->p.cur[CMP_RMS] != 0.f;
        const f32 aa = s->a_attack, ar = s->a_release;
        const f32 m0 = s->makeup, m1 = de__fx_db_to_gain(s->p.cur[CMP_MAKEUP]);
        const f32 mstep = (m1 - m0) / (f32)n;
        for (u32 f = 0; f < n; ++f) {
            f32 *x = p + (size_t)f * channels;
            f32 level_db;
            if (rms) {
                f32 sq = 0.f;
                for (u32 c = 0; c < channels; ++c)
                    sq += x[c] * x[c];
                s->ms = s->a_rms * s->ms + (1.f - s->a_rms) * sq * inv_ch;
                level_db = 10.f * log10f(s->ms > 1e-18f ? s->ms : 1e-18f);
            } else {
                f32 pk = 0.f;
                for (u32 c = 0; c < channels; ++c) {
                    const f32 m = x[c] < 0 ? -x[c] : x[c];
                    pk = m > pk ? m : pk;
                }
                level_db = lin_to_db(pk);
            }
            const f32 gr = level_db - compressor_curve(level_db, t, r, w); /* >= 0 */
            const f32 rel = ar * s->y1 + (1.f - ar) * gr;
            s->y1 = gr > rel ? gr : rel;
            s->yl = aa * s->yl + (1.f - aa) * s->y1;
            const f32 g = de__fx_db_to_gain(-s->yl) * (m0 + mstep * (f32)(f + 1));
            for (u32 c = 0; c < channels; ++c)
                x[c] *= g;
        }
        s->makeup = m1;
    }
}

const de__fx_vtable de__fx_compressor = {
    DE_FX_COMPRESSOR, "compressor",     compressor_params, CMP_PARAMS,         compressor_size,
    compressor_init,  compressor_reset, compressor_set,    compressor_process, NULL};

/* ---- DE_FX_LIMITER: lookahead peak limiter. The required gain min(1, ceiling / peak) goes
 * through a sliding minimum over L + 1 frames and a box average over L + 1 frames; the signal is
 * delayed by L frames, so the smoothed gain at each output frame is at most the gain that frame
 * needs. Release smooths rises only. A final clamp catches rounding. ----------------------------- */

enum { LIM_CEILING, LIM_LOOKAHEAD, LIM_RELEASE, LIM_PARAMS };
static const de__fx_param limiter_params[LIM_PARAMS] = {
    {"ceiling_db", -40.f, 0.f, -1.f, DE__FXP_DB},
    {"lookahead_ms", 0.f, 5.f, 5.f, DE__FXP_DISCRETE},
    {"release_ms", 1.f, 5000.f, 50.f, DE__FXP_DISCRETE},
};

typedef struct limiter_state {
    de__fx_params p; /* first */
    u32 rate, channels;
    u32 cap;      /* Lmax + 1: line, window and box size */
    u32 l;        /* current lookahead L, frames */
    u32 pos;      /* write position in line and box (mod cap) */
    u32 q_head, q_len; /* monotonic deque (increasing values) of (value, frame) */
    u32 frame;
    f32 env, a_release, ceiling;
    f64 box_sum;
    /* Then: f32 line[cap * channels]; f32 q_val[cap + 1]; u32 q_at[cap + 1]; f64 box[cap]. */
} limiter_state;

static u32 limiter_cap(u32 rate) {
    return (u32)((5.0 * (f64)rate) / 1000.0 + 0.5) + 1u;
}

static size_t limiter_size(u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    const size_t cap = limiter_cap(rate);
    return sizeof(limiter_state) + cap * 8u /* box */ + cap * channels * 4u +
           (cap + 1u) * 8u /* deque */;
}

/* The arrays after the header; box first for its 8-byte alignment. */
static f64 *lim_box(limiter_state *s) {
    return (f64 *)(void *)(s + 1);
}
static f32 *lim_line(limiter_state *s) {
    return (f32 *)(void *)(lim_box(s) + s->cap);
}
static f32 *lim_qval(limiter_state *s) {
    return lim_line(s) + (size_t)s->cap * s->channels;
}
static u32 *lim_qat(limiter_state *s) {
    return (u32 *)(void *)(lim_qval(s) + s->cap + 1u);
}

static u32 limiter_frames(const limiter_state *s) {
    const u32 l = (u32)((f64)s->p.cur[LIM_LOOKAHEAD] * (f64)s->rate / 1000.0 + 0.5);
    return l < s->cap ? l : s->cap - 1u;
}

/* Clears the history for lookahead L: gain 1 everywhere, a silent line. */
static void limiter_clear(limiter_state *s) {
    s->l = limiter_frames(s);
    memset(lim_line(s), 0, sizeof(f32) * s->cap * s->channels);
    f64 *box = lim_box(s);
    for (u32 i = 0; i < s->cap; ++i)
        box[i] = 1.0;
    s->box_sum = (f64)(s->l + 1u);
    s->pos = 0;
    s->q_head = s->q_len = 0;
    s->frame = 0;
    s->env = 1.f;
}

static void limiter_reset(void *state) {
    limiter_state *s = (limiter_state *)state;
    de__fx_params_snap(&s->p);
    s->ceiling = de__fx_db_to_gain(s->p.cur[LIM_CEILING]);
    s->a_release = time_coef(s->p.cur[LIM_RELEASE], s->rate);
    limiter_clear(s);
}

static void limiter_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    limiter_state *s = (limiter_state *)state;
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, limiter_params, LIM_PARAMS, rate);
    s->rate = rate;
    s->channels = channels;
    s->cap = limiter_cap(rate);
    limiter_reset(s);
}

static void limiter_set(void *state, u32 param, f32 value) {
    de__fx_params_set(&((limiter_state *)state)->p, param, value);
}

static u32 limiter_latency(const void *state) {
    return limiter_frames((const limiter_state *)state);
}

static void limiter_process(void *state, f32 *buf, u32 frames, u32 channels) {
    limiter_state *s = (limiter_state *)state;
    DE_ASSERT(channels <= s->channels);
    channels = channels < s->channels ? channels : s->channels;
    f64 *box = lim_box(s);
    f32 *line = lim_line(s), *qv = lim_qval(s);
    u32 *qa = lim_qat(s);
    if (de__fx_params_take_snap(&s->p))
        s->ceiling = de__fx_db_to_gain(s->p.cur[LIM_CEILING]);
    const u32 qcap = s->cap + 1u;
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        f32 *p = buf + (size_t)off * channels;
        if (de__fx_params_step(&s->p)) {
            s->a_release = time_coef(s->p.cur[LIM_RELEASE], s->rate);
            if (limiter_frames(s) != s->l)
                limiter_clear(s);
        }
        const f32 c0 = s->ceiling, c1 = de__fx_db_to_gain(s->p.cur[LIM_CEILING]);
        const f32 cstep = (c1 - c0) / (f32)n, ar = s->a_release;
        const u32 l = s->l, win = l + 1u;
        for (u32 f = 0; f < n; ++f) {
            f32 *x = p + (size_t)f * channels;
            const f32 ceil = c0 + cstep * (f32)(f + 1);
            f32 pk = 0.f;
            for (u32 c = 0; c < channels; ++c) {
                const f32 m = x[c] < 0 ? -x[c] : x[c];
                pk = m > pk ? m : pk;
            }
            const f32 req = pk > ceil ? ceil / pk : 1.f;
            /* Sliding minimum over the last `win` frames. */
            while (s->q_len > 0 && qv[(s->q_head + s->q_len - 1u) % qcap] >= req)
                --s->q_len;
            const u32 tail = (s->q_head + s->q_len) % qcap;
            qv[tail] = req;
            qa[tail] = s->frame;
            ++s->q_len;
            while (s->frame - qa[s->q_head] >= win) {
                s->q_head = (s->q_head + 1u) % qcap;
                --s->q_len;
            }
            const f32 hold = qv[s->q_head];
            /* Box average of the hold over `win` frames. */
            const u32 bi = s->frame % win;
            s->box_sum += (f64)hold - box[bi];
            box[bi] = hold;
            f32 avg = (f32)(s->box_sum / (f64)win);
            /* Falls at once (the average is already smooth), rises with the release. */
            s->env = avg < s->env ? avg : ar * s->env + (1.f - ar) * avg;
            /* Delay line of L frames. */
            f32 *slot = line + (size_t)s->pos * s->channels;
            const u32 rd = (s->pos + s->cap - l) % s->cap;
            const f32 *delayed = line + (size_t)rd * s->channels;
            for (u32 c = 0; c < channels; ++c) {
                const f32 in = x[c];
                slot[c] = in;
                f32 y = delayed[c] * s->env;
                y = y > ceil ? ceil : y < -ceil ? -ceil : y;
                x[c] = y;
            }
            s->pos = (s->pos + 1u) % s->cap;
            ++s->frame;
        }
        s->ceiling = c1;
    }
}

const de__fx_vtable de__fx_limiter = {DE_FX_LIMITER, "limiter",     limiter_params,
                                      LIM_PARAMS,    limiter_size,  limiter_init,
                                      limiter_reset, limiter_set,   limiter_process,
                                      limiter_latency};
