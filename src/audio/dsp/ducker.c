/* ducker.c: DE_FX_DUCKER, sidechain ducking (DENG-109). See dsp_internal.h.
 *
 * The mixer hands the effect the key bus's block (de__fx_ducker_bind) before every process call.
 * A peak detector with a 2 ms decay follows the key. While it is at or above the threshold (and
 * for `hold_ms` after it fell below), the duck amount (0 to 1) moves toward 1 with the attack time
 * constant; otherwise toward 0 with the release one. The host gain is 10^(depth_db * amount / 20),
 * computed once per DE__FX_CHUNK frames and interpolated linearly inside the chunk. Gain
 * reduction is therefore exponential in dB-amount: 5 time constants reach 99.3% of the depth. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>
#include <string.h>

enum { DK_THRESHOLD, DK_DEPTH, DK_ATTACK, DK_HOLD, DK_RELEASE, DK_PARAMS };
static const de__fx_param ducker_params[DK_PARAMS] = {
    {"threshold_db", -80.f, 0.f, -30.f, DE__FXP_DISCRETE},
    {"depth_db", -60.f, 0.f, -12.f, DE__FXP_DISCRETE},
    {"attack_ms", 0.1f, 1000.f, 10.f, DE__FXP_DISCRETE},
    {"hold_ms", 0.f, 2000.f, 50.f, DE__FXP_DISCRETE},
    {"release_ms", 1.f, 5000.f, 250.f, DE__FXP_DISCRETE},
};

#define DUCKER_PEAK_DECAY_SEC 0.002f

typedef struct ducker_state {
    de__fx_params p; /* first */
    u32 rate;
    const f32 *key;  /* the key bus's block, or NULL (set by the mixer per call) */
    f32 threshold;   /* linear */
    f32 ka, kr, kd;  /* per-frame coefficients: attack, release, peak decay */
    u32 hold_frames;
    u32 hold_left;
    f32 env;    /* key peak */
    f32 amount; /* 0 .. 1 */
    f32 gain;   /* gain at the end of the last chunk */
} ducker_state;

static size_t ducker_size(u32 rate, u32 max_block, u32 channels) {
    (void)rate;
    (void)max_block;
    (void)channels;
    return sizeof(ducker_state);
}

static f32 one_pole(f32 ms, u32 rate) {
    return 1.f - expf(-1000.f / (ms * (f32)rate));
}

static void ducker_derive(ducker_state *s) {
    s->threshold = de__fx_db_to_gain(s->p.cur[DK_THRESHOLD]);
    s->ka = one_pole(s->p.cur[DK_ATTACK], s->rate);
    s->kr = one_pole(s->p.cur[DK_RELEASE], s->rate);
    s->hold_frames = (u32)(s->p.cur[DK_HOLD] * 0.001f * (f32)s->rate + 0.5f);
}

static void ducker_reset(void *state) {
    ducker_state *s = (ducker_state *)state;
    de__fx_params_snap(&s->p);
    s->hold_left = 0;
    s->env = 0.f;
    s->amount = 0.f;
    s->gain = 1.f;
    ducker_derive(s);
}

static void ducker_init(void *state, u32 rate, u32 max_block, u32 channels) {
    (void)max_block;
    (void)channels;
    ducker_state *s = (ducker_state *)state;
    memset(s, 0, sizeof *s);
    de__fx_params_init(&s->p, ducker_params, DK_PARAMS, rate);
    s->rate = rate;
    s->kd = 1.f - expf(-1.f / (DUCKER_PEAK_DECAY_SEC * (f32)rate));
    ducker_reset(s);
}

static void ducker_set(void *state, u32 param, f32 value) {
    de__fx_params_set(&((ducker_state *)state)->p, param, value);
}

void de__fx_ducker_bind(void *state, const f32 *key) {
    ((ducker_state *)state)->key = key;
}

static void ducker_process(void *state, f32 *buf, u32 frames, u32 channels) {
    ducker_state *s = (ducker_state *)state;
    const f32 *key = s->key;
    const f32 decay = 1.f - s->kd;
    for (u32 off = 0; off < frames; off += DE__FX_CHUNK) {
        const u32 n = frames - off < DE__FX_CHUNK ? frames - off : DE__FX_CHUNK;
        if (de__fx_params_step(&s->p))
            ducker_derive(s);
        for (u32 f = off; f < off + n; ++f) {
            f32 peak = 0.f;
            if (key != NULL)
                for (u32 c = 0; c < channels; ++c) {
                    const f32 v = fabsf(key[(size_t)f * channels + c]);
                    peak = v > peak ? v : peak;
                }
            s->env = peak > s->env ? peak : s->env * decay;
            bool duck;
            if (s->env >= s->threshold && s->env > 0.f) {
                s->hold_left = s->hold_frames;
                duck = true;
            } else if (s->hold_left > 0) {
                --s->hold_left;
                duck = true;
            } else {
                duck = false;
            }
            if (duck)
                s->amount += (1.f - s->amount) * s->ka;
            else
                s->amount -= s->amount * s->kr;
        }
        if (s->amount < 1e-6f)
            s->amount = 0.f;
        const f32 g1 = s->amount == 0.f ? 1.f : de__fx_db_to_gain(s->p.cur[DK_DEPTH] * s->amount);
        de__fx_gain_ramp(buf + (size_t)off * channels, n, channels, s->gain, g1);
        s->gain = g1;
    }
}

const de__fx_vtable de__fx_ducker = {DE_FX_DUCKER,  "ducker",       ducker_params, DK_PARAMS,
                                     ducker_size,   ducker_init,    ducker_reset,  ducker_set,
                                     ducker_process, NULL};
