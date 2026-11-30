/*
 * test_layered_material.c: the layered material's CPU side (DENG-935;
 * src/render/materials/layered_material.c, src/render/formats/de_cooked_material.h). Executable
 * test_render_layered, CTest names render_layered.layered.<test>. Pure: no device, no renderer.
 *
 *   validate_ranges        de_layered_material_validate: the defaults pass; every out-of-range
 *                          field, NaN and a bad count or blend fail with a reason
 *   f16_round_trip         de__layered_f16: exact for halves, round to nearest even, clamps
 *   pack_unpack            de__layered_pack then de__layered_unpack_layer gives every field back
 *                          within the packing's step (1/255, a half); the flag, the count, tilt
 *   pack_words_are_normal  every packed layer word is a normal float in [2, 4) (no NaN, no
 *                          denormal for a backend to flush), whatever the values
 *   standard_fallback      de__material_pack: a layered record whose model is not the registered
 *                          "layered" one packs as plain Standard (no flag, no layer words)
 *   dmat_v3_round_trip     the cooked layer section: put / parse gives the same section, a v3
 *                          header; a bad section, layers on v2 and a short blob fail
 */
#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_render.h>

#include "render/formats/de_cooked_material.h"
#include "render/loaders/render_assets.h"
#include "render/materials/layered_material.h"
#include "render/materials/material_instances.h"
#include "render/materials/material_params.h"
#include "render/scene/gpu_scene.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static de_layered_material two_layers(void) {
    de_layered_material m = de_layered_material_default();
    m.layer_count = 2;
    m.layers[0].color = (de_vec4){0.8f, 0.2f, 0.1f, 1.0f};
    m.layers[0].roughness = 0.3f;
    m.layers[0].metallic = 1.0f;
    m.layers[0].iridescence = 0.75f;
    m.layers[0].iridescence_ior = 1.8f;
    m.layers[0].thickness_min = 250.0f;
    m.layers[0].thickness_max = 650.0f;
    m.layers[0].pattern_scale = 4.0f;
    m.layers[1].color = (de_vec4){2.5f, 1.0f, 0.0f, 0.5f};
    m.layers[1].coat = 0.6f;
    m.layers[1].coat_roughness = 0.1f;
    m.layers[1].opacity = 0.4f;
    m.layers[1].blend = DE_LAYER_BLEND_SCREEN;
    m.tilt = (de_vec2){0.25f, -0.5f};
    m.view_weight = 0.5f;
    return m;
}

TEST(layered, validate_ranges) {
    char why[160];
    de_layered_material m = de_layered_material_default();
    EXPECT_EQ(m.layer_count, 0u);
    EXPECT_TRUE(de_layered_material_validate(&m, why, sizeof why));
    m = two_layers();
    EXPECT_TRUE(de_layered_material_validate(&m, why, sizeof why));
    EXPECT_FALSE(de_layered_material_validate(NULL, why, sizeof why));

    de_layered_material bad = m;
    bad.layer_count = 5;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[1].roughness = 1.5f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    EXPECT_TRUE(strstr(why, "layer 1") != NULL && strstr(why, "roughness") != NULL);
    bad = m;
    bad.layers[0].metallic = NAN;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[0].color.x = -0.1f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[0].color.x = 70000.0f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[0].thickness_min = 700.0f; /* above max */
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[0].iridescence_ior = 0.5f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[0].pattern_scale = 0.0f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.layers[1].blend = 4u;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.tilt.x = 1.5f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    bad = m;
    bad.view_weight = -0.1f;
    EXPECT_FALSE(de_layered_material_validate(&bad, why, sizeof why));
    /* Layers past the count are not checked. */
    bad = m;
    bad.layers[3].roughness = 9.0f;
    EXPECT_TRUE(de_layered_material_validate(&bad, why, sizeof why));
}

TEST(layered, f16_round_trip) {
    static const f32 exact[] = {0.0f, 1.0f, 0.5f, 2.0f, 65504.0f, 0.25f, 100.0f, 1024.0f};
    for (size_t i = 0; i < sizeof exact / sizeof exact[0]; ++i)
        EXPECT_FLOAT_EQ(de__layered_f16_to_f32(de__layered_f16(exact[i])), exact[i], 0.0);
    EXPECT_EQ(de__layered_f16(1.0f), 0x3C00u);
    EXPECT_EQ(de__layered_f16(65504.0f), 0x7BFFu);
    EXPECT_EQ(de__layered_f16(1e9f), 0x7BFFu); /* clamped, never infinity */
    /* 1 + 2^-11 is halfway between 1 and the next half: ties to even (1.0). */
    EXPECT_EQ(de__layered_f16(1.0f + 1.0f / 2048.0f), 0x3C00u);
    EXPECT_EQ(de__layered_f16(1.0f + 3.0f / 2048.0f), 0x3C02u);
    for (f32 v = 0.001f; v < 60000.0f; v *= 1.37f) {
        const f32 back = de__layered_f16_to_f32(de__layered_f16(v));
        EXPECT_TRUE(fabsf(back - v) <= v * (1.0f / 1024.0f) + 1e-7f);
    }
    EXPECT_EQ(de__layered_unorm8(0.0f), 0u);
    EXPECT_EQ(de__layered_unorm8(1.0f), 255u);
    EXPECT_EQ(de__layered_unorm8(0.5f), 128u);
    EXPECT_EQ(de__layered_unorm8(-1.0f), 0u);
    EXPECT_EQ(de__layered_unorm8(2.0f), 255u);
}

TEST(layered, pack_unpack) {
    const de_layered_material m = two_layers();
    de__material_params o;
    memset(&o, 0, sizeof o);
    o.flags = DE__MATERIAL_FLAG_READY | DE__MATERIAL_FLAG_UNLIT;
    o.features = 0xFFFFFFFFu;
    de__layered_pack(&m, &o);
    EXPECT_TRUE((o.flags & DE__MATERIAL_FLAG_LAYERED) != 0u);
    EXPECT_TRUE((o.flags & DE__MATERIAL_FLAG_READY) != 0u);
    EXPECT_EQ(o.flags & DE__MATERIAL_FLAG_UNLIT, 0u);
    EXPECT_EQ(o.features, DE__MATERIAL_FEATURE_FORWARD | DE__MATERIAL_FEATURE_DOUBLE_SIDED |
                              DE__MATERIAL_FEATURE_ALPHA_MASK);
    EXPECT_FLOAT_EQ(o.subsurface.v[0], 0.25f, 0.0);
    EXPECT_FLOAT_EQ(o.subsurface.v[1], -0.5f, 0.0);
    EXPECT_FLOAT_EQ(o.subsurface.v[2], 0.5f, 0.0);
    EXPECT_FLOAT_EQ(o.subsurface.v[3], 2.0f, 0.0);
    const f64 u8s = 0.5 / 255.0 + 1e-6;
    for (u32 i = 0; i < 2; ++i) {
        const de_material_layer *a = &m.layers[i];
        de_material_layer b;
        de__layered_unpack_layer(&o, i, &b);
        EXPECT_FLOAT_EQ(b.color.x, a->color.x, a->color.x / 1024.0 + 1e-6);
        EXPECT_FLOAT_EQ(b.color.y, a->color.y, a->color.y / 1024.0 + 1e-6);
        EXPECT_FLOAT_EQ(b.color.z, a->color.z, a->color.z / 1024.0 + 1e-6);
        EXPECT_FLOAT_EQ(b.color.w, a->color.w, u8s);
        EXPECT_FLOAT_EQ(b.roughness, a->roughness, u8s);
        EXPECT_FLOAT_EQ(b.metallic, a->metallic, u8s);
        EXPECT_FLOAT_EQ(b.specular, a->specular, u8s);
        EXPECT_FLOAT_EQ(b.coat, a->coat, u8s);
        EXPECT_FLOAT_EQ(b.coat_roughness, a->coat_roughness, u8s);
        EXPECT_FLOAT_EQ(b.opacity, a->opacity, u8s);
        EXPECT_FLOAT_EQ(b.iridescence, a->iridescence, u8s);
        EXPECT_FLOAT_EQ(b.iridescence_ior, a->iridescence_ior, 2.0 * u8s);
        EXPECT_FLOAT_EQ(b.thickness_min, a->thickness_min, a->thickness_min / 1024.0);
        EXPECT_FLOAT_EQ(b.thickness_max, a->thickness_max, a->thickness_max / 1024.0);
        EXPECT_FLOAT_EQ(b.pattern_scale, a->pattern_scale, a->pattern_scale / 1024.0);
        EXPECT_EQ(b.blend, a->blend);
    }
    /* Past the count: zero payload. */
    de_material_layer z;
    de__layered_unpack_layer(&o, 3, &z);
    EXPECT_FLOAT_EQ(z.roughness, 0.0f, 0.0);
    EXPECT_FLOAT_EQ(z.pattern_scale, 0.0f, 0.0);
}

TEST(layered, pack_words_are_normal) {
    srand(935);
    for (u32 trial = 0; trial < 200; ++trial) {
        de_layered_material m = de_layered_material_default();
        m.layer_count = 1u + (u32)rand() % 4u;
        for (u32 i = 0; i < m.layer_count; ++i) {
            de_material_layer *l = &m.layers[i];
            const f32 r = (f32)rand() / (f32)RAND_MAX;
            l->color = (de_vec4){r * 65504.0f, 1.0f - r, r * 1e-6f, r};
            l->roughness = l->metallic = l->specular = l->coat = l->coat_roughness = r;
            l->opacity = 1.0f - r;
            l->iridescence = r;
            l->iridescence_ior = 1.0f + 2.0f * r;
            l->blend = (u32)rand() % 4u;
        }
        ASSERT_TRUE(de_layered_material_validate(&m, NULL, 0));
        de__material_params o;
        memset(&o, 0, sizeof o);
        de__layered_pack(&m, &o);
        const f32 *rows[6] = {o.specular.v, o.clearcoat.v, o.sheen.v,
                              o.volume.v,   o.extra.v,     o.iridescence.v};
        for (u32 row = 0; row < 6; ++row)
            for (u32 k = 0; k < 4; ++k) {
                const f32 w = rows[row][k];
                EXPECT_TRUE(isnormal(w) && w >= 2.0f && w < 4.0f);
            }
    }
}

TEST(layered, standard_fallback) {
    de_render_material rec;
    memset(&rec, 0, sizeof rec);
    rec.standard.base_color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
    rec.standard.specular = 0.75f;
    rec.standard.anisotropy_rotation = 0.3f;
    rec.layered = true;
    rec.layers = two_layers();
    rec.model_hash = de_cooked_material_model_hash(DE__LAYERED_MODEL_NAME);
    de__material_params o;
    de__material_pack(&rec, NULL, NULL, NULL, &o); /* no registry: "layered" is not registered */
    EXPECT_EQ(o.flags & DE__MATERIAL_FLAG_LAYERED, 0u);
    EXPECT_EQ(o.model, (u32)DE__GS_MATERIAL_MODEL_STANDARD);
    EXPECT_FLOAT_EQ(o.subsurface.v[3], rec.standard.anisotropy_rotation, 0.0);
    EXPECT_FLOAT_EQ(o.specular.v[3], rec.standard.specular, 0.0);
}

TEST(layered, dmat_v3_round_trip) {
    de_cooked_material_layered c;
    const de_layered_material m = two_layers();
    de__layered_to_cooked(&m, &c);
    EXPECT_EQ(c.layer_count, 2u);
    de_layered_material back;
    de__layered_from_cooked(&c, &back);
    EXPECT_EQ(back.layer_count, 2u);
    EXPECT_FLOAT_EQ(back.layers[1].opacity, 0.4f, 0.0);
    EXPECT_EQ(back.layers[1].blend, (u32)DE_LAYER_BLEND_SCREEN);
    EXPECT_FLOAT_EQ(back.tilt.y, -0.5f, 0.0);

    /* A v3 blob: header, params, no textures, the section. */
    enum { N = DE_COOKED_MATERIAL_HEADER_SIZE + DE_COOKED_MATERIAL_PARAMS_SIZE +
               DE_COOKED_MATERIAL_LAYERED_SIZE };
    u8 blob[N];
    memset(blob, 0, sizeof blob);
    memcpy(blob, DE_COOKED_MATERIAL_MAGIC, 4);
    de_cooked_put_u32(blob + 4, DE_COOKED_MATERIAL_VERSION_LAYERED);
    de_cooked_put_u32(blob + 8, DE_COOKED_MAT_LAYERED);
    de_cooked_put_u32(blob + 16, DE_COOKED_MATERIAL_PARAMS_SIZE);
    de_cooked_put_u32(blob + 24, N);
    de_cooked_put_u32(blob + 28, de_cooked_material_model_hash("layered"));
    const de_cooked_material_params p = de_cooked_material_params_default();
    f32 f[DE_COOKED_MATERIAL_PARAM_FLOATS];
    memcpy(f, &p, sizeof f);
    for (u32 i = 0; i < DE_COOKED_MATERIAL_PARAM_FLOATS; ++i)
        de_cooked_put_f32(blob + DE_COOKED_MATERIAL_HEADER_SIZE + 4u * i, f[i]);
    const u32 at = DE_COOKED_MATERIAL_HEADER_SIZE + DE_COOKED_MATERIAL_PARAMS_SIZE;
    de_cooked_material_layered_put(blob + at, &c);
    de_cooked_material_view v;
    const char *why = NULL;
    ASSERT_TRUE(de_cooked_material_parse(blob, N, &v, &why));
    EXPECT_EQ(v.version, 3u);
    EXPECT_TRUE((v.flags & DE_COOKED_MAT_LAYERED) != 0u);
    EXPECT_EQ(memcmp(&v.layered, &c, sizeof c), 0);

    /* A bad section. */
    u8 bad[N];
    memcpy(bad, blob, N);
    de_cooked_put_f32(bad + at + 16u + 16u, 2.0f); /* layer 0 roughness */
    EXPECT_FALSE(de_cooked_material_parse(bad, N, &v, &why));
    EXPECT_STREQ(why, "bad layer section");
    /* Layers in a v2 material. */
    memcpy(bad, blob, N);
    de_cooked_put_u32(bad + 4, DE_COOKED_MATERIAL_VERSION);
    EXPECT_FALSE(de_cooked_material_parse(bad, N, &v, &why));
    /* The flag without the section's bytes. */
    EXPECT_FALSE(de_cooked_material_parse(blob, N - DE_COOKED_MATERIAL_LAYERED_SIZE, &v, &why));
    /* A plain v3 (no flag, no section) parses; its section is the default. */
    memcpy(bad, blob, N);
    de_cooked_put_u32(bad + 8, 0u);
    de_cooked_put_u32(bad + 24, at);
    ASSERT_TRUE(de_cooked_material_parse(bad, at, &v, &why));
    EXPECT_EQ(v.layered.layer_count, 0u);
}
