/* test_dsp_filters.c: DE_FX_EQ, DE_FX_LOWPASS, DE_FX_HIGHPASS and the biquads (DENG-107). */
#include "fx_test_util.h"

TEST(audio_fx_filters, biquad_analytic_responses) {
    de__biquad c;
    de__biquad_design(&c, DE__BQ_LOWPASS, FX_RATE, 1000, 0.70710678, 0);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 1000)), -3.01, 0.05);
    EXPECT_TRUE((fx_db(de__biquad_magnitude(&c, FX_RATE, 8000))) <= (-23.0));
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 20)), 0.0, 0.01);
    de__biquad_design(&c, DE__BQ_HIGHPASS, FX_RATE, 1000, 0.70710678, 0);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 1000)), -3.01, 0.05);
    EXPECT_TRUE((fx_db(de__biquad_magnitude(&c, FX_RATE, 125))) <= (-23.0));
    de__biquad_design(&c, DE__BQ_BANDPASS, FX_RATE, 1000, 2, 0);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 1000)), 0.0, 0.01);
    de__biquad_design(&c, DE__BQ_PEAK, FX_RATE, 2000, 1, 6);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 2000)), 6.0, 0.01);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 20)), 0.0, 0.05);
    de__biquad_design(&c, DE__BQ_LOWSHELF, FX_RATE, 100, 0.707, -12);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 10)), -12.0, 0.2);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 10000)), 0.0, 0.05);
    de__biquad_design(&c, DE__BQ_HIGHSHELF, FX_RATE, 8000, 0.707, 9);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 20000)), 9.0, 0.5);
    EXPECT_FLOAT_EQ(fx_db(de__biquad_magnitude(&c, FX_RATE, 100)), 0.0, 0.05);
}

/* Acceptance: a 1 kHz low-pass gives -3 dB +-0.5 at the cutoff and at most -23 dB at 8 kHz,
 * measured on the null backend output. */
static f64 null_backend_gain_db(f64 freq, bool filter) {
    de_audio *a = test_audio_manual(4, 0);
    de_bus master = de_audio_master(a);
    if (filter) {
        de_effect e = de_audio_effect_add(a, master, DE_FX_LOWPASS);
        EXPECT_TRUE(DE_HANDLE_VALID(e));
        de_audio_effect_param(a, e, de_name_from("cutoff_hz"), 1000);
    }
    sine_source s;
    sine_src_init(&s, freq, 0.5f);
    de_play_desc d = {0};
    d.bus = master;
    EXPECT_TRUE(de__voice_play_source(a, &s.base, &d).id != 0);
    static f32 out[2 * 12000];
    de__audio_null_pump(a, 24000, NULL);
    de__audio_null_pump(a, 12000, out);
    de_audio_destroy(a);
    return fx_db(fx_peak(out, 12000));
}

TEST(audio_fx_filters, lowpass_on_null_backend) {
    const f64 ref1k = null_backend_gain_db(1000, false), ref8k = null_backend_gain_db(8000, false);
    EXPECT_FLOAT_EQ(null_backend_gain_db(1000, true) - ref1k, -3.0, 0.5);
    EXPECT_TRUE((null_backend_gain_db(8000, true) - ref8k) <= (-23.0));
}

TEST(audio_fx_filters, lowpass_and_highpass_slopes) {
    fx_inst lp = fx_make(DE_FX_LOWPASS);
    fx_set(&lp, "cutoff_hz", 1000);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&lp, 100, 0.5f), 0.0, 0.1);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&lp, 1000, 0.5f), -3.0, 0.5);
    fx_set(&lp, "slope", 24);
    lp.vt->reset(lp.state);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&lp, 1000, 0.5f), -3.0, 0.5); /* Butterworth 4th order */
    EXPECT_TRUE((fx_sine_gain_db(&lp, 8000, 0.5f)) <= (-60.0));
    fx_free(&lp);

    fx_inst hp = fx_make(DE_FX_HIGHPASS);
    fx_set(&hp, "cutoff_hz", 1000);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&hp, 1000, 0.5f), -3.0, 0.5);
    EXPECT_TRUE((fx_sine_gain_db(&hp, 125, 0.5f)) <= (-23.0));
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&hp, 10000, 0.5f), 0.0, 0.1);
    fx_set(&hp, "gain_db", -6);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&hp, 10000, 0.5f), -6.0, 0.1);
    fx_free(&hp);
}

TEST(audio_fx_filters, eq_boost_and_cut_at_band_centres) {
    fx_inst eq = fx_make(DE_FX_EQ);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 1000, 0.25f), 0.0, 0.05); /* flat by default */
    fx_set(&eq, "b1_gain_db", 6);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 500, 0.25f), 6.0, 0.3);
    fx_set(&eq, "b1_gain_db", 0);
    fx_set(&eq, "b2_gain_db", -12);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 2000, 0.25f), -12.0, 0.3);
    fx_set(&eq, "b2_freq_hz", 4000);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 4000, 0.25f), -12.0, 0.3);
    fx_set(&eq, "b2_gain_db", 0);
    fx_set(&eq, "b0_gain_db", 9);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 30, 0.1f), 9.0, 0.5);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 5000, 0.1f), 0.0, 0.1);
    fx_set(&eq, "b0_gain_db", 0);
    fx_set(&eq, "gain_db", -20);
    EXPECT_FLOAT_EQ(fx_sine_gain_db(&eq, 1000, 0.5f), -20.0, 0.05);
    fx_free(&eq);
}

TEST(audio_fx_filters, stable_at_high_q_and_clamped_ranges) {
    fx_inst lp = fx_make(DE_FX_LOWPASS);
    fx_set(&lp, "q", 20);
    fx_set(&lp, "cutoff_hz", 21000); /* near Nyquist: clamped to 0.49 fs */
    static f32 buf[2 * FX_RATE];
    u32 x = 12345;
    for (u32 i = 0; i < 2 * FX_RATE; ++i) { /* white noise in [-1, 1) */
        x = x * 1664525u + 1013904223u;
        buf[i] = (f32)(x >> 8) / 8388608.f - 1.f;
    }
    fx_run(&lp, buf, FX_RATE);
    f32 peak = 0;
    for (u32 i = 0; i < 2 * FX_RATE; ++i) {
        ASSERT_TRUE(isfinite(buf[i]));
        peak = fabsf(buf[i]) > peak ? fabsf(buf[i]) : peak;
    }
    EXPECT_TRUE((peak) < (100.f));
    /* Jump the cutoff across the range every 1024 frames while noise runs: the output stays
     * bounded. */
    const i32 ci = de__fx_param_find(lp.vt, de_name_from("cutoff_hz"));
    ASSERT_TRUE(ci >= 0);
    peak = 0;
    for (u32 k = 0; k < 64; ++k) {
        lp.vt->set_param(lp.state, (u32)ci, k % 2 ? 10.f : 22000.f);
        for (u32 i = 0; i < 2 * 1024; ++i) {
            x = x * 1664525u + 1013904223u;
            buf[i] = (f32)(x >> 8) / 8388608.f - 1.f;
        }
        fx_run(&lp, buf, 1024);
        for (u32 i = 0; i < 2 * 1024; ++i) {
            ASSERT_TRUE(isfinite(buf[i]));
            peak = fabsf(buf[i]) > peak ? fabsf(buf[i]) : peak;
        }
    }
    EXPECT_TRUE(peak < 100.f);
    fx_free(&lp);
}
