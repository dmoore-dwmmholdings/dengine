/*
 * test_texture_api.c: the public cooked-texture API (include/dengine/de_texture.h; DENG-901):
 * de_texture_parse agrees with the internal DTEX parser, the subresources and the upload size
 * match the blob layout, bad input fails with DE_ERR_PARSE or DE_ERR_INVALID_ARGUMENT, and the
 * de_gpu_texture_desc it fills is accepted by the null backend.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* setenv in loader_test_util.h under -std=c11 */
#endif
#include "de_test.h"

#include <dengine/de_texture.h>

#include "loader_test_util.h"

TEST(texture_api, parse_matches_the_blob) {
    lt_blob b = lt_dtex(DE_TEX_2D, DE_FMT_ASTC_4X4_SRGB, 100, 60, 1, 7,
                        DE_COOKED_TEXTURE_USAGE_COLOR, 1, false);
    ASSERT_TRUE(b.data != NULL);
    de_texture_info t;
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    EXPECT_EQ(t.dim, DE_TEX_2D);
    EXPECT_EQ(t.format, DE_FMT_ASTC_4X4_SRGB);
    EXPECT_EQ(t.width, 100u);
    EXPECT_EQ(t.height, 60u);
    EXPECT_EQ(t.layer_count, 1u);
    EXPECT_EQ(t.mip_count, 7u);
    EXPECT_TRUE((t.flags & DE_TEXTURE_FLAG_SRGB) != 0u);
    EXPECT_EQ(t.usage, DE_TEXTURE_USAGE_COLOR);
    EXPECT_EQ(t.block_width, 4u);
    EXPECT_EQ(t.block_height, 4u);
    EXPECT_EQ(t.block_bytes, 16u);
    EXPECT_EQ(t.size, b.size);
    EXPECT_TRUE(t.data == b.data);

    u64 packed = 0;
    for (u32 m = 0; m < t.mip_count; ++m) {
        de_texture_subresource sr;
        ASSERT_EQ(de_texture_subresource_get(&t, 0, m, &sr), DE_OK);
        const de_cooked_texture_subresource want = lt_dtex_sub(&b, m);
        EXPECT_EQ(sr.offset, want.offset);
        EXPECT_EQ(sr.size, want.size);
        EXPECT_EQ(sr.row_pitch, want.row_pitch);
        EXPECT_EQ(sr.row_count, want.row_count);
        EXPECT_TRUE(sr.data == b.data + want.offset);
        EXPECT_EQ(sr.offset % DE_TEXTURE_SUBRESOURCE_ALIGN, 0u);
        EXPECT_EQ(sr.row_pitch % DE_TEXTURE_ROW_ALIGN, 0u);
        EXPECT_EQ(sr.width, m < 32u && (100u >> m) != 0u ? 100u >> m : 1u);
        EXPECT_EQ(sr.height, m < 32u && (60u >> m) != 0u ? 60u >> m : 1u);
        packed = lt_align(packed, DE_TEXTURE_SUBRESOURCE_ALIGN) + sr.size;
    }
    EXPECT_EQ(de_texture_upload_size(&t), lt_align(packed, DE_TEXTURE_SUBRESOURCE_ALIGN));
    lt_free(&b);
}

TEST(texture_api, array_layers_and_cubes) {
    lt_blob b = lt_dtex(DE_TEX_CUBE, DE_FMT_RGBA8_UNORM, 16, 16, 6, 5,
                        DE_COOKED_TEXTURE_USAGE_MASK, 2, false);
    ASSERT_TRUE(b.data != NULL);
    de_texture_info t;
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    EXPECT_EQ(t.dim, DE_TEX_CUBE);
    EXPECT_EQ(t.layer_count, 6u);
    EXPECT_TRUE((t.flags & DE_TEXTURE_FLAG_CUBE) != 0u);
    EXPECT_EQ(t.usage, DE_TEXTURE_USAGE_MASK);
    for (u32 layer = 0; layer < 6u; ++layer)
        for (u32 m = 0; m < 5u; ++m) {
            de_texture_subresource sr;
            ASSERT_EQ(de_texture_subresource_get(&t, layer, m, &sr), DE_OK);
            EXPECT_EQ(sr.offset, lt_dtex_sub(&b, layer * 5u + m).offset);
        }
    de_texture_subresource sr;
    EXPECT_EQ(de_texture_subresource_get(&t, 6, 0, &sr), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_texture_subresource_get(&t, 0, 5, &sr), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(sr.data == NULL);
    lt_free(&b);
}

TEST(texture_api, bad_input_fails) {
    de_texture_info t;
    EXPECT_EQ(de_texture_parse(NULL, 64, &t), DE_ERR_INVALID_ARGUMENT);
    lt_blob b = lt_dtex(DE_TEX_2D, DE_FMT_RGBA8_UNORM, 8, 8, 1, 1, DE_COOKED_TEXTURE_USAGE_COLOR,
                        3, false);
    ASSERT_TRUE(b.data != NULL);
    EXPECT_EQ(de_texture_parse(b.data, b.size, NULL), DE_ERR_INVALID_ARGUMENT);
    /* Truncated: the payload no longer fits. */
    EXPECT_EQ(de_texture_parse(b.data, b.size - 1u, &t), DE_ERR_PARSE);
    EXPECT_EQ(t.width, 0u); /* zeroed on failure */
    EXPECT_TRUE(t.data == NULL);
    EXPECT_TRUE(de_error_last() != NULL);
    /* Wrong magic. */
    b.data[0] = 'X';
    EXPECT_EQ(de_texture_parse(b.data, b.size, &t), DE_ERR_PARSE);
    b.data[0] = 'D';
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    /* NULL arguments of the other functions. */
    de_texture_subresource sr;
    EXPECT_EQ(de_texture_subresource_get(NULL, 0, 0, &sr), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_texture_subresource_get(&t, 0, 0, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_texture_upload_size(NULL), 0u);
    de_texture_info zero;
    memset(&zero, 0, sizeof zero);
    EXPECT_EQ(de_texture_upload_size(&zero), 0u);
    de_gpu_texture_desc td = {.width = 7};
    de_texture_gpu_desc(NULL, DE_USAGE_SAMPLED, "x", &td);
    EXPECT_EQ(td.width, 7u); /* untouched */
    lt_free(&b);
}

TEST(texture_api, gpu_desc_creates_on_null_backend) {
    lt_blob b = lt_dtex(DE_TEX_2D_ARRAY, DE_FMT_BC7_UNORM, 64, 32, 3, 4,
                        DE_COOKED_TEXTURE_USAGE_COLOR, 4, false);
    ASSERT_TRUE(b.data != NULL);
    de_texture_info t;
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    de_gpu_texture_desc td;
    de_texture_gpu_desc(&t, DE_USAGE_SAMPLED | DE_USAGE_COPY_DST, "texture_api", &td);
    EXPECT_EQ(td.dim, DE_TEX_2D_ARRAY);
    EXPECT_EQ(td.format, DE_FMT_BC7_UNORM);
    EXPECT_EQ(td.width, 64u);
    EXPECT_EQ(td.height, 32u);
    EXPECT_EQ(td.depth_or_layers, 3u);
    EXPECT_EQ(td.mip_count, 4u);
    EXPECT_EQ(td.sample_count, 1u);
    EXPECT_EQ(td.usage, (u32)(DE_USAGE_SAMPLED | DE_USAGE_COPY_DST));
    EXPECT_STREQ(td.name, "texture_api");
    EXPECT_FALSE(td.transient);

    char why[256];
    de_gpu_device *d = lt_device(DE_GPU_NULL, de_heap_allocator(), why, sizeof why);
    if (d == NULL) {
        lt_free(&b);
        SKIP(why);
        return;
    }
    de_gpu_texture tex = de_gpu_texture_create(d, &td);
    EXPECT_TRUE(DE_HANDLE_VALID(tex));
    if (DE_HANDLE_VALID(tex))
        de_gpu_texture_destroy(d, tex);
    de_gpu_device_destroy(d);
    lt_free(&b);
}

/* DENG-1266: the per-texture sampler override: inheritance, clamping, bad words. */
TEST(texture_api, sampler_override_inherits_and_clamps) {
    lt_blob b = lt_dtex(DE_TEX_2D, DE_FMT_RGBA8_UNORM, 16, 16, 1, 1, DE_COOKED_TEXTURE_USAGE_COLOR,
                        1, false);
    ASSERT_TRUE(b.data != NULL);
    de_texture_info t;
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    EXPECT_EQ(t.max_aniso, 0u); /* default: inherit, no bias */
    EXPECT_FLOAT_EQ(t.mip_bias, 0.0f, 0.0);
    de_gpu_sampler_desc s;
    de_texture_sampler_desc(&t, 8.0f, &s);
    EXPECT_FLOAT_EQ(s.max_aniso, 8.0f, 0.0); /* inherits the renderer's */
    EXPECT_FLOAT_EQ(s.mip_bias, 0.0f, 0.0);
    EXPECT_EQ(s.min, DE_FILTER_LINEAR);

    /* aniso 4, bias -0.5 (-16 / 32). */
    de_cooked_put_u32(b.data + 44, de_cooked_texture_sampler_word(4, -16));
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    EXPECT_EQ(t.max_aniso, 4u);
    EXPECT_FLOAT_EQ(t.mip_bias, -0.5f, 0.0);
    de_texture_sampler_desc(&t, 16.0f, &s);
    EXPECT_FLOAT_EQ(s.max_aniso, 4.0f, 0.0);
    EXPECT_FLOAT_EQ(s.mip_bias, -0.5f, 0.0);
    de_texture_sampler_desc(&t, 2.0f, &s); /* clamped to the renderer maximum */
    EXPECT_FLOAT_EQ(s.max_aniso, 2.0f, 0.0);
    de_texture_sampler_desc(&t, NAN, &s); /* a bad renderer value: 1 */
    EXPECT_FLOAT_EQ(s.max_aniso, 1.0f, 0.0);

    /* The writer clamps; the parser rejects what the writer cannot make. */
    de_cooked_put_u32(b.data + 44, de_cooked_texture_sampler_word(99, 1000));
    ASSERT_EQ(de_texture_parse(b.data, b.size, &t), DE_OK);
    EXPECT_EQ(t.max_aniso, 16u);
    EXPECT_FLOAT_EQ(t.mip_bias, 2.0f, 0.0);
    de_cooked_put_u32(b.data + 44, 17u);
    EXPECT_EQ(de_texture_parse(b.data, b.size, &t), DE_ERR_PARSE);
    de_cooked_put_u32(b.data + 44, 0x10000u);
    EXPECT_EQ(de_texture_parse(b.data, b.size, &t), DE_ERR_PARSE);
    de_cooked_put_u32(b.data + 44, 100u << 8); /* bias +100 units: over +2.0 */
    EXPECT_EQ(de_texture_parse(b.data, b.size, &t), DE_ERR_PARSE);
    lt_free(&b);
}
