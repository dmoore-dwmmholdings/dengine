/* test_ducker.c: sidechain ducking and the bus mix order (DENG-109). Null backend, pumped by hand.
 * The key bus is muted in the tests that read the output: the key is taken before the fader, so
 * the master then holds only the ducked bus. */
#include "fx_test_util.h"

#include "de_alloc_guard.h"

#include <math.h>

#define G        0.70710678f /* equal-power pan of a mono source, per channel */
#define KEY_FULL 1.41421356f /* a mono source that is 0 dBFS per channel after the pan */
#define MUSIC    0.5f

typedef struct rig {
    de_audio *a;
    de_bus music, key;
    de_effect duck;
    test_source music_src, key_src;
} rig;

static void param(de_audio *a, de_effect e, const char *name, f32 v) {
    de_audio_effect_param(a, e, de_name_from(name), v);
}

/* Music bus with a ducker keyed by the key bus. `key_first`: the key bus is created before the
 * music bus. The key bus is muted. */
static void rig_make(rig *r, bool key_first, u32 key_len, u64 key_at) {
    memset(r, 0, sizeof *r);
    r->a = test_audio_manual(8, 0);
    const de_bus m = de_audio_master(r->a);
    if (key_first) {
        r->key = de_audio_bus_create(r->a, "key", m);
        r->music = de_audio_bus_create(r->a, "music", m);
    } else {
        r->music = de_audio_bus_create(r->a, "music", m);
        r->key = de_audio_bus_create(r->a, "key", m);
    }
    ASSERT_TRUE(r->music.id && r->key.id);
    r->duck = de_audio_effect_add(r->a, r->music, DE_FX_DUCKER);
    ASSERT_TRUE(DE_HANDLE_VALID(r->duck));
    de_audio_ducker_sidechain(r->a, r->duck, r->key);
    de_audio_bus_mute(r->a, r->key, true);
    test_src_init(&r->music_src, TSRC_CONST, MUSIC, 0, 1);
    test_src_init(&r->key_src, TSRC_CONST, KEY_FULL, key_len, 1);
    de_play_desc d;
    memset(&d, 0, sizeof d);
    d.bus = r->music;
    ASSERT_NE(de__voice_play_source(r->a, &r->music_src.base, &d).id, 0u);
    d.bus = r->key;
    d.start_at_sample = key_at;
    ASSERT_NE(de__voice_play_source(r->a, &r->key_src.base, &d).id, 0u);
}

static f32 db_at(const f32 *out, u32 frame) {
    return (f32)fx_db((f64)out[2 * frame] / (f64)(MUSIC * G));
}

TEST(audio_ducker, depth_attack_hold_release) {
    rig r;
    const u32 key_at = 4800, key_len = 9600; /* 100 ms of key at 0 dBFS, then silence */
    rig_make(&r, false, key_len, key_at);
    param(r.a, r.duck, "depth_db", -12);
    param(r.a, r.duck, "attack_ms", 10);
    param(r.a, r.duck, "hold_ms", 50);
    param(r.a, r.duck, "release_ms", 40);
    static f32 out[2 * 48000];
    de__audio_null_pump(r.a, 48000, out);
    EXPECT_FLOAT_EQ(db_at(out, key_at - 1), 0.f, 0.05); /* before the key: no reduction */
    /* attack_ms x 5 after the key starts: -12 dB, +-0.5. */
    EXPECT_FLOAT_EQ(db_at(out, key_at + 5 * 480), -12.f, 0.5);
    EXPECT_FLOAT_EQ(db_at(out, key_at + key_len - 1), -12.f, 0.5);
    /* Held: the key is gone, the duck holds for hold_ms. */
    EXPECT_FLOAT_EQ(db_at(out, key_at + key_len + 2000), -12.f, 0.5);
    /* hold_ms + release_ms x 5 of silence: back to 0 dB, +-0.5. */
    EXPECT_FLOAT_EQ(db_at(out, key_at + key_len + 2400 + 5 * 1920), 0.f, 0.5);
    /* Monotonic recovery: the release has started and is not finished 1 release constant in. */
    const f32 one_tc = db_at(out, key_at + key_len + 2400 + 1920);
    EXPECT_TRUE(one_tc < -3.f && one_tc > -6.f);
    de_audio_destroy(r.a);
}

TEST(audio_ducker, threshold_and_depth) {
    rig r;
    rig_make(&r, false, 0, 0); /* an endless key at 0 dBFS */
    param(r.a, r.duck, "depth_db", -24);
    param(r.a, r.duck, "threshold_db", -3.f); /* the key peak is 0 dBFS: above */
    static f32 out[2 * 24000];
    de__audio_null_pump(r.a, 24000, out);
    EXPECT_FLOAT_EQ(db_at(out, 23999), -24.f, 0.5);
    param(r.a, r.duck, "threshold_db", -0.5f); /* just under the 0 dBFS peak: still ducks */
    param(r.a, r.duck, "depth_db", -6);
    de__audio_null_pump(r.a, 24000, out);
    EXPECT_FLOAT_EQ(db_at(out, 23999), -6.f, 0.5);
    de_audio_destroy(r.a);
    /* A key below the threshold does not duck. */
    rig_make(&r, false, 0, 0);
    param(r.a, r.duck, "threshold_db", -3.f);
    r.key_src.value = KEY_FULL * 0.25f; /* -12 dBFS */
    de__audio_null_pump(r.a, 24000, out);
    EXPECT_FLOAT_EQ(db_at(out, 23999), 0.f, 0.05);
    de_audio_destroy(r.a);
}

/* The key is read after its effects and from the same block, whichever bus was created first. */
TEST(audio_ducker, key_bus_is_processed_first_and_post_effects) {
    for (u32 key_first = 0; key_first < 2; ++key_first) {
        rig r;
        const u32 key_at = 1000; /* inside a block */
        rig_make(&r, key_first != 0, 0, key_at);
        param(r.a, r.duck, "attack_ms", 0.1f); /* 4.8 samples */
        param(r.a, r.duck, "depth_db", -12);
        param(r.a, r.duck, "release_ms", 20);
        static f32 out[2 * 24000];
        de__audio_null_pump(r.a, 4096, out);
        /* Within 80 frames of the key's first sample the duck is complete: the envelope is the
         * one of this block, not of the next one. */
        EXPECT_FLOAT_EQ(db_at(out, key_at + 80), -12.f, 0.5);
        EXPECT_FLOAT_EQ(db_at(out, key_at - 20), 0.f, 0.05);
        /* Structural: the key bus comes before the ducked bus in the mix order. */
        u32 at_key = 99, at_music = 99;
        for (u32 i = 0; i < r.a->bus_order_count; ++i) {
            at_key = r.a->bus_order[i] == r.key.id - 1 ? i : at_key;
            at_music = r.a->bus_order[i] == r.music.id - 1 ? i : at_music;
        }
        EXPECT_TRUE(at_key < at_music);
        /* A -60 dB EQ on the key bus makes the key silent after its effects: no ducking. */
        const de_effect eq = de_audio_effect_add(r.a, r.key, DE_FX_EQ);
        ASSERT_TRUE(DE_HANDLE_VALID(eq));
        param(r.a, eq, "gain_db", -60);
        de__audio_null_pump(r.a, 24000, out);
        EXPECT_FLOAT_EQ(db_at(out, 23999), 0.f, 0.5);
        de_audio_destroy(r.a);
    }
}

TEST(audio_ducker, cycle_is_rejected_and_the_order_stays) {
    de_audio *a = test_audio_manual(4, 0);
    const de_bus m = de_audio_master(a);
    const de_bus ba = de_audio_bus_create(a, "a", m), bb = de_audio_bus_create(a, "b", m);
    const de_effect on_a = de_audio_effect_add(a, ba, DE_FX_DUCKER);
    const de_effect on_b = de_audio_effect_add(a, bb, DE_FX_DUCKER);
    ASSERT_TRUE(DE_HANDLE_VALID(on_a) && DE_HANDLE_VALID(on_b));
    de_audio_ducker_sidechain(a, on_b, ba); /* a ducks b: a before b */
    f32 out[2 * 256];
    de__audio_null_pump(a, 256, out);
    u8 before[64];
    const u32 n = a->bus_order_count;
    memcpy(before, a->bus_order, sizeof before);
    de_error_clear();
    de_audio_ducker_sidechain(a, on_a, bb); /* b ducks a: a cycle */
    ASSERT_TRUE(de_error_last() != NULL);
    EXPECT_EQ(de_error_last()->result, DE_ERR_INVALID_ARGUMENT);
    de__audio_null_pump(a, 256, out);
    EXPECT_EQ(a->bus_order_count, n);
    EXPECT_TRUE(memcmp(before, a->bus_order, n) == 0);
    /* The same bus as its own key, and a parent as the key of its child. */
    de_error_clear();
    de_audio_ducker_sidechain(a, on_a, ba);
    EXPECT_TRUE(de_error_last() != NULL);
    const de_bus child = de_audio_bus_create(a, "child", ba);
    const de_effect on_child = de_audio_effect_add(a, child, DE_FX_DUCKER);
    de_error_clear();
    de_audio_ducker_sidechain(a, on_child, ba); /* the parent as key: parent before child */
    EXPECT_TRUE(de_error_last() != NULL);
    de_error_clear();
    de_audio_ducker_sidechain(a, on_child, m); /* the master too */
    EXPECT_TRUE(de_error_last() != NULL);
    /* A ducker may be keyed by its own child, and the key may be cleared. */
    const de_effect on_a2 = de_audio_effect_add(a, ba, DE_FX_DUCKER);
    de_error_clear();
    de_audio_ducker_sidechain(a, on_a2, child);
    EXPECT_TRUE(de_error_last() == NULL);
    de_audio_ducker_sidechain(a, on_b, (de_bus){0});
    de_audio_ducker_sidechain(a, on_a, bb); /* now no cycle: b is no longer keyed by a */
    EXPECT_TRUE(de_error_last() == NULL);
    /* Not a ducker, stale, or a bad bus. */
    const de_effect eq = de_audio_effect_add(a, ba, DE_FX_EQ);
    de_error_clear();
    de_audio_ducker_sidechain(a, eq, bb);
    EXPECT_TRUE(de_error_last() != NULL);
    de_error_clear();
    de_audio_ducker_sidechain(a, on_b, (de_bus){99});
    EXPECT_TRUE(de_error_last() != NULL);
    de_audio_destroy(a);
}

/* Reference: the S25 order of DENG-1223, deepest first, then the higher id first. */
static void s25_order(u32 count, const u8 *parent, u8 *out) {
    u32 depth[64], n = 0;
    for (u32 id = count; id-- > 0;) {
        u32 d = 0;
        for (u32 p = id; p != 0 && d < 64; p = parent[p])
            ++d;
        depth[id] = d;
        u32 at = n++;
        while (at > 0 && depth[out[at - 1]] < d) {
            out[at] = out[at - 1];
            --at;
        }
        out[at] = (u8)id;
    }
}

TEST(audio_ducker, order_without_sidechains_is_the_s25_order) {
    u32 seed = 12345u;
    for (u32 round = 0; round < 200; ++round) {
        u8 parent[64] = {0}, want[64], got[64];
        seed = seed * 1664525u + 1013904223u;
        const u32 count = 2 + (seed >> 16) % 63;
        for (u32 id = 1; id < count; ++id) {
            seed = seed * 1664525u + 1013904223u;
            /* Any earlier or later bus, no loops: re-parenting breaks "parents have lower ids". */
            parent[id] = (u8)((seed >> 16) % id);
            if ((seed >> 8) % 4 == 0 && id > 2)
                parent[id] = (u8)(1 + (seed >> 20) % (id - 1));
        }
        s25_order(count, parent, want);
        ASSERT_TRUE(de__bus_order_compute(count, parent, NULL, NULL, 0, got));
        EXPECT_TRUE(memcmp(want, got, count) == 0);
    }
    /* A loop in the tree, and an edge out of range or on itself, are refused. */
    u8 loop[64] = {0, 2, 1}, out[64];
    EXPECT_FALSE(de__bus_order_compute(3, loop, NULL, NULL, 0, out));
    const u8 key = 1, host = 1;
    u8 flat[64] = {0};
    EXPECT_FALSE(de__bus_order_compute(3, flat, &key, &host, 1, out));
}

TEST(audio_ducker, order_respects_keys_and_the_tree) {
    u8 parent[64] = {0, 0, 0, 1, 0}; /* 3 is a child of 1; 2 and 4 are children of the master */
    u8 out[64];
    const u8 key[1] = {4}, host[1] = {3};
    ASSERT_TRUE(de__bus_order_compute(5, parent, key, host, 1, out));
    u32 pos[5];
    for (u32 i = 0; i < 5; ++i)
        pos[out[i]] = i;
    EXPECT_TRUE(pos[4] < pos[3]); /* key before the ducked bus */
    EXPECT_TRUE(pos[3] < pos[1] && pos[1] < pos[0] && pos[2] < pos[0]); /* the tree */
}

TEST(audio_ducker, no_allocation_or_lock_on_the_audio_thread) {
    rig r;
    rig_make(&r, true, 0, 0);
    static f32 out[2 * 4800];
    de__audio_null_pump(r.a, 4800, out); /* warm up */
    const u64 hits0 = de__rt_guard_hits();
    de_alloc_guard g;
    memset(&g, 0, sizeof g);
    de_alloc_guard_begin(&g);
    for (u32 b = 0; b < 40; ++b) {
        param(r.a, r.duck, "depth_db", -6.f - (f32)(b % 10));
        param(r.a, r.duck, "threshold_db", -40.f + (f32)(b % 7));
        de_audio_effect_bypass(r.a, r.duck, b % 8 == 7);
        de__audio_null_pump(r.a, 4800, out);
    }
    de_alloc_guard_end(&g);
    DE_ALLOC_GUARD_ASSERT_ZERO(&g);
    EXPECT_EQ(de__rt_guard_hits(), hits0);
    for (u32 i = 0; i < 2 * 4800; ++i)
        ASSERT_TRUE(isfinite(out[i]));
    de_audio_destroy(r.a);
}
