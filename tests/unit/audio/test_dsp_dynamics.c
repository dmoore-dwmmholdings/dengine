/* test_dsp_dynamics.c: DE_FX_COMPRESSOR and DE_FX_LIMITER (DENG-107). */
#include "fx_test_util.h"

#include <dengine/de_math.h>

static void fill_dc(f32 *buf, u32 frames, f32 v) {
    for (u32 i = 0; i < 2 * frames; ++i)
        buf[i] = v;
}

/* Output level (dB) of a DC input of `in_db` after 1 s. */
static f64 compressor_dc_out_db(f32 in_db) {
    fx_inst c = fx_make(DE_FX_COMPRESSOR);
    static f32 buf[2 * FX_RATE];
    const f32 v = (f32)pow(10.0, in_db / 20.0);
    fill_dc(buf, FX_RATE, v);
    fx_run(&c, buf, FX_RATE);
    fx_free(&c);
    return fx_db(buf[2 * (FX_RATE - 1)]);
}

TEST(audio_fx_dynamics, compressor_static_curve) {
    de_fp_env_init_thread();
    /* Defaults: threshold -20 dB, ratio 4, knee 6 dB, makeup 0. */
    EXPECT_FLOAT_EQ(compressor_dc_out_db(-40), -40.0, 0.05);
    EXPECT_FLOAT_EQ(compressor_dc_out_db(-23), -23.0, 0.05);
    EXPECT_FLOAT_EQ(compressor_dc_out_db(-20), -20.5625, 0.05);
    EXPECT_FLOAT_EQ(compressor_dc_out_db(-10), -17.5, 0.05);
    EXPECT_FLOAT_EQ(compressor_dc_out_db(0), -15.0, 0.05);
}

/* Gain reduction (dB, positive) at frame `at` of `buf` that was fed `v`. */
static f64 gr_at(const f32 *buf, u32 at, f32 v) {
    return fx_db(v) - fx_db(buf[2 * at]);
}

TEST(audio_fx_dynamics, compressor_attack_and_release_times) {
    de_fp_env_init_thread();
    static f32 buf[2 * FX_RATE];
    fx_inst c = fx_make(DE_FX_COMPRESSOR);
    fill_dc(buf, FX_RATE, 0.01f); /* below the knee: no reduction */
    fx_run(&c, buf, FX_RATE);
    fill_dc(buf, FX_RATE, 1.f); /* 0 dB: 15 dB of reduction when settled */
    fx_run(&c, buf, FX_RATE);
    const f64 at10 = gr_at(buf, 480, 1.f) / 15.0; /* 10 ms: one time constant */
    EXPECT_FLOAT_EQ(at10, 0.632, 0.05);
    EXPECT_FLOAT_EQ(gr_at(buf, FX_RATE - 1, 1.f), 15.0, 0.05);
    fx_free(&c);

    c = fx_make(DE_FX_COMPRESSOR);
    fx_set(&c, "attack_ms", 0.1f);
    fill_dc(buf, FX_RATE, 1.f);
    fx_run(&c, buf, FX_RATE);
    fill_dc(buf, FX_RATE, 0.01f);
    fx_run(&c, buf, FX_RATE);
    const f64 left = gr_at(buf, 4800, 0.01f) / 15.0; /* 100 ms: 37% of the reduction left */
    EXPECT_FLOAT_EQ(left, 0.368, 0.05);
    EXPECT_FLOAT_EQ(gr_at(buf, FX_RATE - 1, 0.01f), 0.0, 0.05);
    fx_free(&c);
}

TEST(audio_fx_dynamics, compressor_on_a_sine_peak_and_rms) {
    de_fp_env_init_thread();
    fx_inst c = fx_make(DE_FX_COMPRESSOR);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&c, 1000, 1.f), -15.0, 0.5);
    fx_free(&c);
    c = fx_make(DE_FX_COMPRESSOR);
    fx_set(&c, "rms", 1);
    /* RMS of a 0 dBFS sine is -3 dB, which maps to -15.75 dB RMS: peak -12.75 dB. */
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&c, 1000, 1.f), -12.75, 0.5);
    fx_free(&c);
    c = fx_make(DE_FX_COMPRESSOR);
    fx_set(&c, "makeup_db", 6);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&c, 1000, 0.01f), 6.0, 0.05);
    fx_free(&c);
}

TEST(audio_fx_dynamics, limiter_never_exceeds_the_ceiling) {
    de_fp_env_init_thread();
    static f32 buf[2 * FX_RATE];
    fx_inst l = fx_make(DE_FX_LIMITER);
    const f32 ceiling = (f32)pow(10.0, -1.0 / 20.0); /* default -1 dB */
    /* Quiet, then a square of amplitude 2 (period 100 frames), then bursts. */
    for (u32 i = 0; i < FX_RATE; ++i) {
        f32 v = i < 4800 ? 0.1f : ((i / 50) % 2 ? 2.f : -2.f);
        if (i > 24000 && (i / 997) % 3 == 0)
            v *= 4.f;
        buf[2 * i] = v;
        buf[2 * i + 1] = -0.5f * v;
    }
    fx_run(&l, buf, FX_RATE);
    for (u32 i = 0; i < 2 * FX_RATE; ++i)
        ASSERT_TRUE((fabsf(buf[i])) <= (ceiling * 1.0001f));
    /* Not just silenced: the square comes out near the ceiling. */
    EXPECT_TRUE((fx_peak(buf + 2 * 12000, 4800)) > (0.85f));
    fx_free(&l);
}

TEST(audio_fx_dynamics, limiter_latency_and_transparency) {
    de_fp_env_init_thread();
    fx_inst l = fx_make(DE_FX_LIMITER);
    ASSERT_TRUE(l.vt->latency != NULL);
    EXPECT_EQ(l.vt->latency(l.state), 240u); /* 5 ms at 48 kHz */
    fx_set(&l, "lookahead_ms", 2);
    EXPECT_EQ(l.vt->latency(l.state), 96u);
    static f32 in[2 * 9600], out[2 * 9600];
    fx_sine(in, 9600, 440, 0.5f, 0); /* below the ceiling */
    memcpy(out, in, sizeof in);
    fx_run(&l, out, 9600);
    for (u32 i = 96; i < 9600; ++i)
        ASSERT_FLOAT_EQ(out[2 * i], in[2 * (i - 96)], 1e-6);
    for (u32 i = 0; i < 96; ++i)
        ASSERT_FLOAT_EQ(out[2 * i], 0.0, 1e-9);
    fx_set(&l, "lookahead_ms", 0);
    EXPECT_EQ(l.vt->latency(l.state), 0u);
    fx_free(&l);
}
