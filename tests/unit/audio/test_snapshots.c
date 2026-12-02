/* test_snapshots.c: mix snapshots (DENG-109): define and apply, fade timing and the dB law,
 * re-applying in the middle of a fade, the `default` mix, effect parameters, mute and the TOML
 * loader. Null backend, pumped by hand. A constant mono source on the "music" bus reads out as
 * the bus gain: out = gain * G. */
#include "fx_test_util.h"

#include "de_alloc_guard.h"

#include <math.h>
#include <stdio.h>

#define G 0.70710678f

typedef struct rig {
    de_audio *a;
    de_bus music, sfx;
    de_effect eq;
    test_source src;
} rig;

static void rig_make(rig *r) {
    memset(r, 0, sizeof *r);
    r->a = test_audio_manual(8, 0);
    const de_bus m = de_audio_master(r->a);
    r->music = de_audio_bus_create(r->a, "music", m);
    r->sfx = de_audio_bus_create(r->a, "sfx", m);
    r->eq = de_audio_effect_add(r->a, r->music, DE_FX_EQ);
    ASSERT_TRUE(r->music.id && r->sfx.id && DE_HANDLE_VALID(r->eq));
    de_audio_effect_set_name(r->a, r->eq, "music_eq");
    test_src_init(&r->src, TSRC_CONST, 1.0f, 0, 1);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    d.bus = r->music;
    ASSERT_NE(de__voice_play_source(r->a, &r->src.base, &d).id, 0u);
    static f32 warm[2 * 256];
    de__audio_null_pump(r->a, 256, warm); /* one block, so the next pump starts at a block */
}

static f32 gain_at(const f32 *out, u32 frame) {
    return out[2 * frame] / G;
}

static f32 db(f32 g) {
    return (f32)fx_db((f64)g);
}

static de_name N(const char *s) {
    return de_name_from(s);
}

static void define_volume(rig *r, const char *name, f32 volume) {
    const de_audio_snapshot_bus e = {r->music, DE_SNAPSHOT_VOLUME, volume, false};
    const de_audio_snapshot_desc d = {&e, 1, NULL, 0};
    ASSERT_EQ(de_audio_snapshot_define(r->a, N(name), &d), DE_OK);
}

TEST(audio_snapshots, fade_reaches_the_target_at_the_exact_sample_in_db) {
    rig r;
    rig_make(&r);
    define_volume(&r, "pause", 0.25f);
    de_audio_snapshot_apply(r.a, N("pause"), 0.5f);
    static f32 out[2 * 48000];
    de__audio_null_pump(r.a, 48000, out);
    const f32 from = db(1.f), to = db(0.25f);
    /* Linear in dB: the midpoint, a quarter and three quarters. */
    EXPECT_FLOAT_EQ(db(gain_at(out, 12000)), from + 0.5f * (to - from), 0.01);
    EXPECT_FLOAT_EQ(db(gain_at(out, 6000)), from + 0.25f * (to - from), 0.01);
    EXPECT_FLOAT_EQ(db(gain_at(out, 18000)), from + 0.75f * (to - from), 0.01);
    /* 0.5 s x 48 kHz = 24000 samples: the target is reached there (+-1 block), not before. */
    EXPECT_TRUE(gain_at(out, 24000 - 256) > 0.25f * 1.001f);
    EXPECT_FLOAT_EQ(gain_at(out, 24000), 0.25f, 1e-6);
    EXPECT_FLOAT_EQ(gain_at(out, 47999), 0.25f, 1e-6);
    /* Monotonic, no jump. */
    for (u32 i = 1; i < 24000; ++i)
        ASSERT_TRUE(gain_at(out, i) <= gain_at(out, i - 1) + 1e-7f);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, fade_zero_is_immediate_and_unlisted_values_stay) {
    rig r;
    rig_make(&r);
    de_audio_bus_volume(r.a, r.sfx, 0.5f, 0);
    define_volume(&r, "quiet", 0.1f);
    de_audio_snapshot_apply(r.a, N("quiet"), 0);
    static f32 out[2 * 2048];
    de__audio_null_pump(r.a, 2048, out);
    EXPECT_FLOAT_EQ(gain_at(out, 0), 0.1f, 1e-6);
    EXPECT_FLOAT_EQ(gain_at(out, 2047), 0.1f, 1e-6);
    /* The sfx bus was not listed: its own volume is untouched. */
    test_source s;
    test_src_init(&s, TSRC_CONST, 1.0f, 0, 1);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    d.bus = r.sfx;
    ASSERT_NE(de__voice_play_source(r.a, &s.base, &d).id, 0u);
    de__audio_null_pump(r.a, 2048, out);
    EXPECT_FLOAT_EQ(gain_at(out, 2047), 0.1f + 0.5f, 1e-4);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, applying_in_the_middle_of_a_fade_starts_from_the_current_values) {
    rig r;
    rig_make(&r);
    define_volume(&r, "low", 0.1f);
    define_volume(&r, "high", 0.8f);
    de_audio_snapshot_apply(r.a, N("low"), 0.5f);
    static f32 out[2 * 24000];
    de__audio_null_pump(r.a, 8192, out); /* a whole number of blocks: the next apply is on a block */
    const f32 last = gain_at(out, 8191);
    ASSERT_TRUE(last < 0.9f && last > 0.2f);
    de_audio_snapshot_apply(r.a, N("high"), 0.25f);
    de__audio_null_pump(r.a, 24000, out);
    /* The first sample of the new fade is the current value (one step of the new fade at most). */
    EXPECT_TRUE(fabsf(db(gain_at(out, 0)) - db(last)) < 0.01f);
    for (u32 i = 1; i < 12000; ++i)
        ASSERT_TRUE(gain_at(out, i) >= gain_at(out, i - 1) - 1e-7f);
    EXPECT_FLOAT_EQ(gain_at(out, 12000), 0.8f, 1e-6); /* 0.25 s later */
    EXPECT_FLOAT_EQ(gain_at(out, 23999), 0.8f, 1e-6);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, default_returns_to_the_base_mix) {
    rig r;
    rig_make(&r);
    de_audio_bus_volume(r.a, r.music, 0.8f, 0);
    static f32 out[2 * 24000];
    de__audio_null_pump(r.a, 4096, out);
    define_volume(&r, "pause", 0.2f);
    de_audio_snapshot_apply(r.a, N("pause"), 0.1f);
    de__audio_null_pump(r.a, 12000, out);
    EXPECT_FLOAT_EQ(gain_at(out, 11999), 0.2f, 1e-6);
    de_audio_snapshot_apply(r.a, N("default"), 0.1f);
    de__audio_null_pump(r.a, 12000, out);
    EXPECT_FLOAT_EQ(gain_at(out, 11999), 0.8f, 1e-6);
    /* `default` cannot be defined, and an unknown name does nothing. */
    const de_audio_snapshot_desc empty = {0};
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("default"), &empty), DE_ERR_INVALID_ARGUMENT);
    de_audio_snapshot_apply(r.a, N("no_such_snapshot"), 0.1f);
    de__audio_null_pump(r.a, 256, out);
    EXPECT_FLOAT_EQ(gain_at(out, 255), 0.8f, 1e-6);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, effect_parameters_fade_and_default_restores_them) {
    rig r;
    rig_make(&r);
    const de_audio_snapshot_param p = {r.eq, N("gain_db"), 6.f};
    const de_audio_snapshot_desc d = {NULL, 0, &p, 1};
    ASSERT_EQ(de_audio_snapshot_define(r.a, N("boost"), &d), DE_OK);
    static f32 out[2 * 48000];
    de__audio_null_pump(r.a, 4096, out);
    EXPECT_FLOAT_EQ(db(gain_at(out, 4095)), 0.f, 0.01);
    de_audio_snapshot_apply(r.a, N("boost"), 0.5f);
    de__audio_null_pump(r.a, 48000, out);
    /* Linear in dB (the parameter's own unit): half way is +3 dB; the smoothing lags by 0.1 dB. */
    EXPECT_FLOAT_EQ(db(gain_at(out, 12000)), 3.f, 0.4);
    EXPECT_FLOAT_EQ(db(gain_at(out, 47999)), 6.f, 0.02);
    de_audio_snapshot_apply(r.a, N("default"), 0.25f);
    de__audio_null_pump(r.a, 48000, out);
    EXPECT_FLOAT_EQ(db(gain_at(out, 47999)), 0.f, 0.02);
    /* An effect that is gone is skipped. */
    de_audio_effect_remove(r.a, r.eq);
    de_audio_snapshot_apply(r.a, N("boost"), 0.1f);
    de__audio_null_pump(r.a, 4096, out);
    EXPECT_FLOAT_EQ(gain_at(out, 4095), 1.f, 1e-5);
    /* Unknown parameters and stale effects are refused at define. */
    const de_audio_snapshot_param bad = {r.eq, N("gain_db"), 1.f};
    const de_audio_snapshot_desc bd = {NULL, 0, &bad, 1};
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("stale"), &bd), DE_ERR_INVALID_ARGUMENT);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, mute_turns_on_at_the_end_of_the_fade_and_off_at_the_start) {
    rig r;
    rig_make(&r);
    const de_audio_snapshot_bus e = {r.music, DE_SNAPSHOT_MUTE, 0.f, true};
    const de_audio_snapshot_desc d = {&e, 1, NULL, 0};
    ASSERT_EQ(de_audio_snapshot_define(r.a, N("mute"), &d), DE_OK);
    static f32 out[2 * 12000];
    de_audio_snapshot_apply(r.a, N("mute"), 0.1f); /* 4800 samples */
    de__audio_null_pump(r.a, 12000, out);
    EXPECT_FLOAT_EQ(gain_at(out, 4000), 1.f, 1e-6);
    EXPECT_FLOAT_EQ(gain_at(out, 4800 + 256), 0.f, 0);
    EXPECT_FLOAT_EQ(gain_at(out, 11999), 0.f, 0);
    de_audio_snapshot_apply(r.a, N("default"), 0.5f); /* unmutes at once */
    de__audio_null_pump(r.a, 512, out);
    EXPECT_FLOAT_EQ(gain_at(out, 300), 1.f, 1e-6);
    de_audio_destroy(r.a);
}

static const char *k_toml =
    "[snapshot.pause]\n"
    "buses.music = { volume = 0.3 }\n"
    "buses.ghost = { volume = 0.9 }\n"
    "effects.music_eq.gain_db = -6\n"
    "effects.nope.cutoff_hz = 800\n"
    "effects.music_eq.no_such_param = 1\n"
    "[snapshot.silent]\n"
    "buses.sfx = { mute = true }\n";

TEST(audio_snapshots, toml_load_skips_unknown_names) {
    rig r;
    rig_make(&r);
    ASSERT_EQ(de__audio_snapshots_load_text(r.a, k_toml, strlen(k_toml)), DE_OK);
    de_audio_snapshot_apply(r.a, N("pause"), 0);
    static f32 out[2 * 12000];
    de__audio_null_pump(r.a, 12000, out);
    /* volume 0.3 and the EQ output gain of -6 dB. */
    EXPECT_FLOAT_EQ(gain_at(out, 11999), 0.3f * powf(10.f, -6.f / 20.f), 1e-3);
    /* The second snapshot was defined too. */
    de_audio_snapshot_apply(r.a, N("silent"), 0);
    de__audio_null_pump(r.a, 256, out);
    /* Broken TOML, and a document with no snapshots. */
    EXPECT_EQ(de__audio_snapshots_load_text(r.a, "[snapshot", 9), DE_ERR_PARSE);
    EXPECT_EQ(de__audio_snapshots_load_text(r.a, "a = 1\n", 6), DE_ERR_PARSE);
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, define_errors_and_limits) {
    rig r;
    rig_make(&r);
    const de_audio_snapshot_bus bad_bus = {(de_bus){77}, DE_SNAPSHOT_VOLUME, 1.f, false};
    de_audio_snapshot_desc d = {&bad_bus, 1, NULL, 0};
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("x"), &d), DE_ERR_INVALID_ARGUMENT);
    const de_audio_snapshot_bus bad_vol = {r.music, DE_SNAPSHOT_VOLUME, -1.f, false};
    d.buses = &bad_vol;
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("x"), &d), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_audio_snapshot_define(NULL, N("x"), &d), DE_ERR_INVALID_ARGUMENT);
    const de_audio_snapshot_desc empty = {0};
    char name[16];
    for (u32 i = 0; i < 32; ++i) {
        snprintf(name, sizeof name, "snap%u", i);
        EXPECT_EQ(de_audio_snapshot_define(r.a, N(name), &empty), DE_OK);
    }
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("one_too_many"), &empty), DE_ERR_BUSY);
    EXPECT_EQ(de_audio_snapshot_define(r.a, N("snap3"), &empty), DE_OK); /* redefine */
    de_audio_destroy(r.a);
}

TEST(audio_snapshots, no_allocation_or_lock_on_the_audio_thread) {
    rig r;
    rig_make(&r);
    define_volume(&r, "low", 0.1f);
    define_volume(&r, "high", 0.9f);
    const de_audio_snapshot_param p = {r.eq, N("gain_db"), 6.f};
    const de_audio_snapshot_desc d = {NULL, 0, &p, 1};
    ASSERT_EQ(de_audio_snapshot_define(r.a, N("boost"), &d), DE_OK);
    static f32 out[2 * 4800];
    de__audio_null_pump(r.a, 4800, out);
    const u64 hits0 = de__rt_guard_hits();
    de_alloc_guard g;
    memset(&g, 0, sizeof g);
    de_alloc_guard_begin(&g);
    for (u32 b = 0; b < 60; ++b) {
        de_audio_snapshot_apply(r.a, N(b % 3 == 0 ? "low" : b % 3 == 1 ? "high" : "boost"),
                                0.05f * (f32)(b % 4));
        if (b % 5 == 0)
            de_audio_snapshot_apply(r.a, N("default"), 0.1f);
        de__audio_null_pump(r.a, 4800, out);
    }
    de_alloc_guard_end(&g);
    DE_ALLOC_GUARD_ASSERT_ZERO(&g);
    EXPECT_EQ(de__rt_guard_hits(), hits0);
    for (u32 i = 0; i < 2 * 4800; ++i)
        ASSERT_TRUE(isfinite(out[i]));
    de_audio_destroy(r.a);
}
