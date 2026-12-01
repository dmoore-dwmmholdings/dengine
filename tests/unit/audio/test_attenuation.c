/* DENG-1224: distance attenuation of a DeAudioSource (src/audio/spatial/attenuation.c) and the
 * reflected audio components (src/audio/audio_reflect.c). */
#include "de_test.h"
#include "audio/spatial/spatial_internal.h"
#include <dengine/de_ecs.h>
#include <dengine/de_memory.h>
#include <dengine/de_reflect.h>
#include <math.h>
#include <string.h>

static DeAudioSource source(de_attenuation model) {
    DeAudioSource s;
    memset(&s, 0, sizeof s);
    s.volume = 1.0f;
    s.min_distance = 2.0f;
    s.max_distance = 10.0f;
    s.attenuation = model;
    for (u32 i = 0; i < DE_AUDIO_CURVE_POINTS; ++i) {
        const f32 t = (f32)i / (f32)(DE_AUDIO_CURVE_POINTS - 1);
        s.gain_curve[i] = 1.0f - t;
        s.lowpass_curve[i] = 1.0f - 0.5f * t;
        s.spread_curve[i] = t;
    }
    return s;
}

TEST(audio_attenuation, curve_sample) {
    const f32 pts[3] = {0.0f, 1.0f, 0.5f};
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, 0.0f), 0.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, 0.25f), 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, 0.5f), 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, 0.75f), 0.75f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, 2.0f), 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, -1.0f), 0.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 3, NAN), 0.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 1, 0.7f), 0.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_curve_sample(pts, 0, 0.7f), 0.0f, 1e-6);
}

TEST(audio_attenuation, models) {
    DeAudioSource s = source(DE_ATTEN_INVERSE);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 1.0f).gain, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 4.0f).gain, 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 20.0f).gain, 0.1f, 1e-6); /* keeps falling */
    s = source(DE_ATTEN_LINEAR);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 6.0f).gain, 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 12.0f).gain, 0.0f, 1e-6);
    s = source(DE_ATTEN_EXPONENTIAL);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 6.0f).gain, 0.25f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, -3.0f).gain, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, NAN).gain, 1.0f, 1e-6);
    const de__audio_atten lin = de__audio_attenuate(&s, 6.0f);
    EXPECT_FLOAT_EQ(lin.lowpass, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(lin.spread, 1.0f, 1e-6);
}

TEST(audio_attenuation, curve_model) {
    DeAudioSource s = source(DE_ATTEN_CURVE);
    de__audio_atten a = de__audio_attenuate(&s, 6.0f); /* t = 0.5 */
    EXPECT_FLOAT_EQ(a.gain, 0.5f, 1e-5);
    EXPECT_FLOAT_EQ(a.lowpass, 0.75f, 1e-5);
    EXPECT_FLOAT_EQ(a.spread, 0.5f, 1e-5);
    a = de__audio_attenuate(&s, 1.0f); /* inside min: the first points */
    EXPECT_FLOAT_EQ(a.gain, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(a.spread, 0.0f, 1e-6);
    a = de__audio_attenuate(&s, 50.0f); /* past max: the last points */
    EXPECT_FLOAT_EQ(a.gain, 0.0f, 1e-6);
    EXPECT_FLOAT_EQ(a.lowpass, 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(a.spread, 1.0f, 1e-6);
    s.gain_curve[3] = 7.0f; /* out-of-range points are clamped */
    const f32 t3 = 3.0f / 7.0f;
    EXPECT_FLOAT_EQ(de__audio_attenuate(&s, 2.0f + 8.0f * t3).gain, 1.0f, 1e-5);
    s.max_distance = s.min_distance; /* degenerate range */
    EXPECT_TRUE(isfinite(de__audio_attenuate(&s, 2.5f).gain));
}

static bool has_field(const de_type_registry *r, de_type_id t, const char *name, u32 size) {
    u32 n = 0;
    const de_field_info *f = de_type_fields(r, t, &n);
    for (u32 i = 0; i < n; ++i)
        if (strcmp(f[i].name, name) == 0)
            return f[i].size == size;
    return false;
}

TEST(audio_attenuation, components_reflected_with_defaults) {
    de_type_registry *types = NULL;
    ASSERT_EQ(de_type_registry_create(de_heap_allocator(), &types), DE_OK);
    de_world *w = NULL;
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = de_heap_allocator(), .types = types},
                              &w),
              DE_OK);
    ASSERT_EQ(de_audio_register_components(w), DE_OK);
    ASSERT_EQ(de_audio_register_components(w), DE_OK); /* idempotent */
    const de_component sc = de_component_find(w, "DeAudioSource");
    const de_component zc = de_component_find(w, "DeReverbZone");
    const de_component lc = de_component_find(w, "DeAudioListener");
    EXPECT_TRUE(DE_HANDLE_VALID(sc));
    EXPECT_TRUE(DE_HANDLE_VALID(zc));
    EXPECT_TRUE(DE_HANDLE_VALID(lc));
    const de_type_id st = de_type_find(types, "DeAudioSource");
    EXPECT_TRUE(has_field(types, st, "gain_curve", sizeof(f32) * DE_AUDIO_CURVE_POINTS));
    EXPECT_TRUE(has_field(types, st, "lowpass_curve", sizeof(f32) * DE_AUDIO_CURVE_POINTS));
    EXPECT_TRUE(has_field(types, st, "spread_curve", sizeof(f32) * DE_AUDIO_CURVE_POINTS));
    EXPECT_TRUE(has_field(types, de_type_find(types, "DeReverbZone"), "blend_distance",
                          sizeof(f32)));

    const de_entity e = de_entity_spawn(w);
    const DeAudioSource *s = de_entity_add(w, e, sc);
    ASSERT_TRUE(s != NULL);
    EXPECT_FLOAT_EQ(s->volume, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(s->min_distance, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(s->max_distance, 30.0f, 1e-6);
    EXPECT_EQ(s->attenuation, DE_ATTEN_INVERSE);
    EXPECT_FLOAT_EQ(s->gain_curve[0], 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(s->gain_curve[DE_AUDIO_CURVE_POINTS - 1], 0.0f, 1e-6);
    const DeReverbZone *z = de_entity_add(w, e, zc);
    ASSERT_TRUE(z != NULL);
    EXPECT_FLOAT_EQ(z->extent.x, 5.0f, 1e-6);
    EXPECT_FLOAT_EQ(z->blend_distance, 2.0f, 1e-6);
    const DeAudioListener *l = de_entity_add(w, e, lc);
    ASSERT_TRUE(l != NULL);
    EXPECT_TRUE(l->active);

    de_world_destroy(w);
    de_type_registry_destroy(types);
}
