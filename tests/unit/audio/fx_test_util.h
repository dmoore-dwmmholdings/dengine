/* fx_test_util.h: helpers of the bus effect tests (DENG-107). Runs one effect kind on a buffer
 * through its de__fx_vtable, outside the mixer, and a sine test source for the mixer. */
#ifndef DE_FX_TEST_UTIL_H
#define DE_FX_TEST_UTIL_H

#include "audio/dsp/dsp_internal.h"
#include "audio_test_util.h"

#include <math.h>
#include <stdlib.h>

#define FX_RATE 48000u
#define FX_PI   3.14159265358979323846

typedef struct fx_inst {
    const de__fx_vtable *vt;
    void *state;
} fx_inst;

static inline fx_inst fx_make(de_effect_kind kind) {
    fx_inst f;
    f.vt = de__fx_lookup(kind);
    ASSERT_TRUE(f.vt != NULL);
    f.state = malloc(f.vt->state_size(FX_RATE, 256, 2));
    ASSERT_TRUE(f.state != NULL);
    f.vt->init(f.state, FX_RATE, 256, 2);
    return f;
}

static inline void fx_free(fx_inst *f) {
    free(f->state);
    f->state = NULL;
}

/* Sets a parameter by name and snaps (no smoothing), like a parameter set before the first run. */
static inline void fx_set(fx_inst *f, const char *name, f32 value) {
    const i32 i = de__fx_param_find(f->vt, de_name_from(name));
    ASSERT_TRUE(i >= 0);
    f->vt->set_param(f->state, (u32)i, value);
    de__fx_params_snap((de__fx_params *)f->state);
}

/* Processes `frames` stereo frames in blocks of 256. */
static inline void fx_run(fx_inst *f, f32 *buf, u32 frames) {
    for (u32 off = 0; off < frames; off += 256) {
        const u32 n = frames - off < 256 ? frames - off : 256;
        f->vt->process(f->state, buf + (size_t)off * 2, n, 2);
    }
}

/* Fills `frames` stereo frames with a sine of `freq` and amplitude `amp`, starting at frame
 * `start`. */
static inline void fx_sine(f32 *buf, u32 frames, f64 freq, f32 amp, u64 start) {
    for (u32 i = 0; i < frames; ++i) {
        const f32 v = amp * (f32)sin(2.0 * FX_PI * freq * (f64)(start + i) / (f64)FX_RATE);
        buf[2 * i] = buf[2 * i + 1] = v;
    }
}

/* Largest |sample| of channel 0 over `frames` stereo frames. */
static inline f32 fx_peak(const f32 *buf, u32 frames) {
    f32 p = 0;
    for (u32 i = 0; i < frames; ++i)
        p = fabsf(buf[2 * i]) > p ? fabsf(buf[2 * i]) : p;
    return p;
}

static inline f64 fx_db(f64 x) {
    return 20.0 * log10(x > 1e-12 ? x : 1e-12);
}

/* Gain (dB) of the effect for a sine of `freq`: 1 s settles, then the peak of 0.25 s. */
static inline f64 fx_sine_gain_db(fx_inst *f, f64 freq, f32 amp) {
    static f32 buf[2 * FX_RATE];
    fx_sine(buf, FX_RATE, freq, amp, 0);
    fx_run(f, buf, FX_RATE);
    return fx_db(fx_peak(buf + 2 * (FX_RATE * 3 / 4), FX_RATE / 4)) - fx_db(amp);
}

/* ---- A sine source for the mixer (mono). -------------------------------------------------------- */

typedef struct sine_source {
    de__audio_source base; /* first */
    f64 freq;
    f32 amp;
    u64 pos;
} sine_source;

static inline u32 sine_src_read(de__audio_source *s, f32 *out, u32 frames, u32 channels) {
    sine_source *t = (sine_source *)s;
    for (u32 i = 0; i < frames; ++i) {
        const f32 v = t->amp * (f32)sin(2.0 * FX_PI * t->freq * (f64)(t->pos + i) / FX_RATE);
        for (u32 c = 0; c < channels; ++c)
            out[i * channels + c] = v;
    }
    t->pos += frames;
    return frames;
}

static inline bool sine_src_seek(de__audio_source *s, u64 frame) {
    ((sine_source *)s)->pos = frame;
    return true;
}

static inline void sine_src_close(de__audio_source *s) {
    (void)s;
}

static const de__audio_source_vtbl k_sine_src_vt = {sine_src_read, sine_src_seek,
                                                    sine_src_close};

static inline void sine_src_init(sine_source *t, f64 freq, f32 amp) {
    memset(t, 0, sizeof *t);
    t->base.vt = &k_sine_src_vt;
    t->base.channels = 1;
    t->base.rate = FX_RATE;
    t->base.flags = DE__SOURCE_SEEKABLE | DE__SOURCE_ENDLESS;
    t->freq = freq;
    t->amp = amp;
}

#endif /* DE_FX_TEST_UTIL_H */
