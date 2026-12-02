/* test_bus_effects.c: bus effect chains on the mixer (DENG-107): order, add/remove/bypass while
 * rendering, the pool, parameter smoothing, errors, the zero-allocation mix, the delay taps and
 * denormal-free decay. Null backend, pumped by hand. */
#include "fx_test_util.h"

#include "de_alloc_guard.h"

#include <dengine/de_math.h>

#define G 0.70710678f /* equal-power pan of a mono source, per channel */

static de_audio *audio_with_pool(u32 max_effects, u32 max_large) {
    de_audio_desc d;
    memset(&d, 0, sizeof d);
    d.backend = DE_AUDIO_NULL;
    d.max_voices = 8;
    d.max_effects = max_effects;
    d.max_large_effects = max_large;
    de__audio_create_opts o = {.null_manual = true};
    de_audio *a = NULL;
    ASSERT_EQ(de__audio_create_ex(&d, &o, &a), DE_OK);
    return a;
}

static void param(de_audio *a, de_effect e, const char *name, f32 v) {
    de_audio_effect_param(a, e, de_name_from(name), v);
}

static f32 pump_last(de_audio *a, u32 frames) {
    static f32 out[2 * 48000];
    ASSERT_LE(frames, 48000u);
    de__audio_null_pump(a, frames, out);
    return out[2 * (frames - 1)];
}

TEST(audio_bus_effects, chain_order_is_insertion_order) {
    for (u32 order = 0; order < 2; ++order) {
        de_audio *a = test_audio_manual(4, 0);
        const de_bus m = de_audio_master(a);
        de_effect eq, lim;
        if (order == 0) {
            eq = de_audio_effect_add(a, m, DE_FX_EQ);
            lim = de_audio_effect_add(a, m, DE_FX_LIMITER);
        } else {
            lim = de_audio_effect_add(a, m, DE_FX_LIMITER);
            eq = de_audio_effect_add(a, m, DE_FX_EQ);
        }
        ASSERT_TRUE(DE_HANDLE_VALID(eq) && DE_HANDLE_VALID(lim));
        EXPECT_EQ(de_audio_effect_latency(a, lim), 240u);
        EXPECT_EQ(de_audio_effect_latency(a, eq), 0u);
        param(a, eq, "gain_db", 6);
        param(a, lim, "ceiling_db", -12);
        test_source s;
        test_src_init(&s, TSRC_CONST, 0.5f, 0, 1);
        ASSERT_NE(test_play(a, &s, 0, false).id, 0u);
        const f32 v = pump_last(a, 24000);
        /* EQ then limiter: capped at -12 dB. Limiter then EQ: -12 dB + 6 dB. */
        EXPECT_FLOAT_EQ(v, order == 0 ? 0.2512 : 0.5012, 0.002);
        de_audio_destroy(a);
    }
}

TEST(audio_bus_effects, add_bypass_remove_while_rendering) {
    de_audio *a = test_audio_manual(4, 0);
    const de_bus m = de_audio_master(a);
    test_source s;
    test_src_init(&s, TSRC_CONST, 1.f, 0, 1);
    ASSERT_NE(test_play(a, &s, 0, false).id, 0u);
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G, 1e-5);

    const de_effect e = de_audio_effect_add(a, m, DE_FX_EQ);
    ASSERT_TRUE(DE_HANDLE_VALID(e));
    param(a, e, "gain_db", -20);
    EXPECT_FLOAT_EQ(pump_last(a, 9600), G * 0.1f, 1e-4);
    de_audio_effect_bypass(a, e, true);
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G, 1e-5);
    de_audio_effect_bypass(a, e, false);
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G * 0.1f, 1e-4);
    de_audio_effect_remove(a, e);
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G, 1e-5);

    /* The handle is stale now: every call ignores it, and the slot serves a new effect. */
    param(a, e, "gain_db", -40);
    de_audio_effect_bypass(a, e, true);
    de_audio_effect_remove(a, e);
    EXPECT_EQ(de_audio_effect_latency(a, e), 0u);
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G, 1e-5);
    const de_effect e2 = de_audio_effect_add(a, m, DE_FX_EQ);
    ASSERT_TRUE(DE_HANDLE_VALID(e2));
    EXPECT_NE(e2.id, e.id);
    param(a, e, "gain_db", -40); /* stale: must not reach e2 */
    EXPECT_FLOAT_EQ(pump_last(a, 4800), G, 1e-5);

    /* Effects on a child bus run before the master's. */
    const de_bus sfx = de_audio_bus_create(a, "sfx", m);
    ASSERT_TRUE(DE_HANDLE_VALID(sfx));
    const de_effect hp = de_audio_effect_add(a, sfx, DE_FX_HIGHPASS); /* blocks DC */
    ASSERT_TRUE(DE_HANDLE_VALID(hp));
    test_source s2;
    test_src_init(&s2, TSRC_CONST, 1.f, 0, 1);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    d.bus = sfx;
    ASSERT_NE(de__voice_play_source(a, &s2.base, &d).id, 0u);
    EXPECT_FLOAT_EQ(pump_last(a, 24000), G, 1e-3); /* only the master voice is heard */
    de_audio_destroy(a);
}

TEST(audio_bus_effects, pool_exhaustion_and_errors) {
    de_audio *a = audio_with_pool(2, 1);
    const de_bus m = de_audio_master(a);
    const de_effect e1 = de_audio_effect_add(a, m, DE_FX_EQ);
    const de_effect e2 = de_audio_effect_add(a, m, DE_FX_COMPRESSOR);
    ASSERT_TRUE(DE_HANDLE_VALID(e1) && DE_HANDLE_VALID(e2));
    de_error_clear();
    const de_effect e3 = de_audio_effect_add(a, m, DE_FX_LOWPASS);
    EXPECT_FALSE(DE_HANDLE_VALID(e3));
    ASSERT_TRUE(de_error_last() != NULL);
    EXPECT_EQ(de_error_last()->result, DE_ERR_BUSY);
    /* The delay takes a large slot: one is free. */
    const de_effect big = de_audio_effect_add(a, m, DE_FX_DELAY);
    EXPECT_TRUE(DE_HANDLE_VALID(big));
    de_error_clear();
    EXPECT_FALSE(DE_HANDLE_VALID(de_audio_effect_add(a, m, DE_FX_DELAY)));
    EXPECT_EQ(de_error_last()->result, DE_ERR_BUSY);
    /* A removed effect frees its slot once the mixer has applied the remove. */
    de_audio_effect_remove(a, e1);
    pump_last(a, 256);
    EXPECT_TRUE(DE_HANDLE_VALID(de_audio_effect_add(a, m, DE_FX_LOWPASS)));

    de_error_clear();
    EXPECT_FALSE(DE_HANDLE_VALID(de_audio_effect_add(a, m, DE_FX_REVERB)));
    EXPECT_EQ(de_error_last()->result, DE_ERR_UNSUPPORTED);
    de_error_clear();
    de_bus bad;
    bad.id = 999;
    EXPECT_FALSE(DE_HANDLE_VALID(de_audio_effect_add(a, bad, DE_FX_EQ)));
    EXPECT_EQ(de_error_last()->result, DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    EXPECT_FALSE(DE_HANDLE_VALID(de_audio_effect_add(a, m, (de_effect_kind)77)));
    EXPECT_EQ(de_error_last()->result, DE_ERR_INVALID_ARGUMENT);
    de_audio_destroy(a);

    de_audio_desc d;
    memset(&d, 0, sizeof d);
    d.backend = DE_AUDIO_NULL;
    d.max_effects = 5000;
    de_audio *x = NULL;
    EXPECT_NE(de_audio_create(&d, &x), DE_OK);
}

TEST(audio_bus_effects, gain_step_is_smoothed) {
    de_audio *a = test_audio_manual(4, 0);
    const de_effect e = de_audio_effect_add(a, de_audio_master(a), DE_FX_EQ);
    test_source s;
    test_src_init(&s, TSRC_CONST, 1.f, 0, 1);
    ASSERT_NE(test_play(a, &s, 0, false).id, 0u);
    static f32 out[2 * 9600];
    de__audio_null_pump(a, 4800, out);
    f32 prev = out[2 * 4799];
    param(a, e, "gain_db", -40);
    de__audio_null_pump(a, 9600, out);
    f32 worst = 0;
    for (u32 i = 0; i < 9600; ++i) {
        const f32 j = fabsf(out[2 * i] - prev);
        worst = j > worst ? j : worst;
        prev = out[2 * i];
    }
    EXPECT_TRUE((worst) <= (0.01f));
    EXPECT_FLOAT_EQ(out[2 * 9599], G * 0.01f, 1e-4); /* reached the target */
    de_audio_destroy(a);
}

static void warn_sink(const de_log_record *record, void *user) {
    if (record->level == DE_LOG_WARN && strstr(record->message.ptr, "unknown effect parameter"))
        ++*(u32 *)user;
}

TEST(audio_bus_effects, unknown_parameter_warns) {
    u32 count = 0;
    de_log_init(&(de_log_desc){.no_console_sink = true});
    de_log_add_sink(warn_sink, &count);
    de_audio *a = test_audio_manual(4, 0);
    const de_effect e = de_audio_effect_add(a, de_audio_master(a), DE_FX_DELAY);
    param(a, e, "no_such_param", 1);
    param(a, e, "time_ms", 100); /* known: no warning */
    de_audio_destroy(a);
    de_log_flush();
    EXPECT_EQ(count, 1u);
    de_log_remove_sink(warn_sink, &count);
    de_log_shutdown();
}

TEST(audio_bus_effects, delay_taps) {
    de_audio *a = test_audio_manual(4, 0);
    const de_effect e = de_audio_effect_add(a, de_audio_master(a), DE_FX_DELAY);
    param(a, e, "dry", 0);
    param(a, e, "wet", 1);
    param(a, e, "feedback", 0.5f);
    param(a, e, "time_ms", 250);
    test_source s;
    test_src_init(&s, TSRC_CONST, 1.f, 1, 1); /* one-frame impulse */
    ASSERT_NE(test_play(a, &s, 0, false).id, 0u);
    static f32 out[2 * 40000];
    de__audio_null_pump(a, 40000, out);
    u32 first = 40000;
    for (u32 i = 0; i < 40000 && first == 40000; ++i)
        if (fabsf(out[2 * i]) > 1e-4f)
            first = i;
    ASSERT_LT(first, 40000u);
    ASSERT_LT(first + 12000, 40000u);
    EXPECT_FLOAT_EQ(out[2 * first], G, 1e-3);
    EXPECT_FLOAT_EQ(out[2 * (first + 12000)], 0.5f * G, 1e-3);
    EXPECT_FLOAT_EQ(out[2 * (first + 6000)], 0.0, 1e-5);
    de_audio_destroy(a);
}

static de_effect all_kinds[6];

static de_audio *chain_of_all(void) {
    de_audio *a = test_audio_manual(8, 0);
    const de_bus m = de_audio_master(a);
    const de_effect_kind k[6] = {DE_FX_EQ,         DE_FX_LOWPASS, DE_FX_HIGHPASS,
                                 DE_FX_COMPRESSOR, DE_FX_DELAY,   DE_FX_LIMITER};
    for (u32 i = 0; i < 6; ++i) {
        all_kinds[i] = de_audio_effect_add(a, m, k[i]);
        ASSERT_TRUE(DE_HANDLE_VALID(all_kinds[i]));
    }
    return a;
}

TEST(audio_bus_effects, ten_seconds_of_every_kind_allocate_nothing) {
    de_audio *a = chain_of_all();
    const de_name names[6] = {de_name_from("b1_gain_db"), de_name_from("cutoff_hz"),
                              de_name_from("cutoff_hz"),  de_name_from("threshold_db"),
                              de_name_from("time_ms"),    de_name_from("ceiling_db")};
    sine_source s;
    sine_src_init(&s, 220, 0.9f);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    ASSERT_NE(de__voice_play_source(a, &s.base, &d).id, 0u);
    static f32 out[2 * 4800];
    de__audio_null_pump(a, 4800, out); /* warm up */
    const u64 hits0 = de__rt_guard_hits();
    de_alloc_guard g;
    memset(&g, 0, sizeof g);
    de_alloc_guard_begin(&g);
    for (u32 b = 0; b < 100; ++b) { /* 100 x 100 ms */
        const f32 t = (f32)(b % 10) / 10.f;
        de_audio_effect_param(a, all_kinds[0], names[0], -12.f + 24.f * t);
        de_audio_effect_param(a, all_kinds[1], names[1], 2000.f + 15000.f * t);
        de_audio_effect_param(a, all_kinds[2], names[2], 20.f + 200.f * t);
        de_audio_effect_param(a, all_kinds[3], names[3], -30.f + 20.f * t);
        de_audio_effect_param(a, all_kinds[4], names[4], 50.f + 500.f * t);
        de_audio_effect_param(a, all_kinds[5], names[5], -6.f * t);
        de_audio_effect_bypass(a, all_kinds[b % 6], (b / 6) % 2 == 0);
        de__audio_null_pump(a, 4800, out);
    }
    de_alloc_guard_end(&g);
    DE_ALLOC_GUARD_ASSERT_ZERO(&g);
    EXPECT_EQ(de__rt_guard_hits(), hits0);
    for (u32 i = 0; i < 2 * 4800; ++i)
        ASSERT_TRUE(isfinite(out[i]) && fabsf(out[i]) <= 1.f);
    de_audio_destroy(a);
}

/* Time (ns) of the fastest of three pumps of `frames`. */
static u64 best_pump(de_audio *a, u32 frames) {
    static f32 out[2 * 48000];
    u64 best = ~0ull;
    for (u32 r = 0; r < 3; ++r) {
        const u64 t0 = de_time_now_ns();
        de__audio_null_pump(a, frames, out);
        const u64 t = de_time_now_ns() - t0;
        best = t < best ? t : best;
    }
    return best;
}

TEST(audio_bus_effects, decay_costs_no_more_than_signal) {
    de_fp_env_init_thread(); /* the mixer thread's FTZ/DAZ; the pump runs on this thread */
    de_audio *a = chain_of_all();
    de_audio_effect_param(a, all_kinds[4], de_name_from("feedback"), 0.9f);
    sine_source s;
    sine_src_init(&s, 220, 0.9f);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    const de_voice v = de__voice_play_source(a, &s.base, &d);
    ASSERT_NE(v.id, 0u);
    const u64 loud = best_pump(a, 24000);
    de_audio_stop(a, v, 0.f);
    static f32 out[2 * 48000];
    for (u32 i = 0; i < 6; ++i) /* 6 s: tails decay into the denormal range */
        de__audio_null_pump(a, 48000, out);
    const u64 tail = best_pump(a, 24000);
    EXPECT_LE(tail, 2 * loud + 2000000ull);
    de_audio_destroy(a);
}
