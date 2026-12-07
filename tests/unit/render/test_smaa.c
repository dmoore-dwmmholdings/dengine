/*
 * test_smaa.c: a cheap smoke test of SMAA 1x (DENG-1118) on Metal, Vulkan and D3D12. The three passes
 * (src/render/post/smaa.h, shaders/post/smaa.slang) run on a synthetic image with one shallow
 * staircase edge; the test checks that the edge is softened (some pixels end up strictly
 * between the two colours) and that flat areas away from it are unchanged. DENG-1303: it runs
 * every preset (low, medium, high, ultra): their edge results differ, the default (zero) is high,
 * and the thresholds pick which low-contrast edges are found. No goldens.
 * SKIPs per backend without a device (D3D12, Vulkan and iPhone are unverified on the Mac host).
 */
#include "de_test.h"
#include "render/post/smaa.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64u
#define H 64u
#define PITCH 512u /* W texels of RGBA16F, a multiple of 256 */

/* The staircase: bright below the line y = 20 + x / 5 (steps 5 pixels long), dark above. */
static bool bright(u32 x, u32 y) {
    return (f32)y >= 20.0f + (f32)(x / 5u);
}

static f32 half_to_f32(u16 h) {
    const u32 e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    f32 v;
    if (e == 0)
        v = ldexpf((f32)m, -24);
    else if (e == 31)
        v = m ? NAN : INFINITY;
    else
        v = ldexpf((f32)(m | 0x400u), (int)e - 25);
    return (h & 0x8000u) ? -v : v;
}

static u16 f32_to_half(f32 f) { /* positive, normal range only: all this test needs */
    int ex;
    const f32 fr = frexpf(f, &ex);
    if (f == 0.0f)
        return 0;
    return (u16)(((u32)(ex + 14) << 10) | (u32)((fr * 2.0f - 1.0f) * 1024.0f + 0.5f));
}

static de_gpu_texture make_tex(de_gpu_device *d, de_gpu_format fmt, u32 usage, const char *name) {
    return de_gpu_texture_create(
        d, &(de_gpu_texture_desc){
               .width = W, .height = H, .format = fmt, .usage = usage, .name = name});
}

/* Runs the three passes at `quality` over the staircase (dark 0.3 grey, bright `hi`, so a lower
 * `hi` is a lower-contrast edge) and returns the red channel of the result in `out_px` (W x H).
 * False when a resource could not be made. */
static bool run_smaa(de_gpu_device *d, const de__smaa_gpu *gpu, de_smaa_quality quality, f32 hi,
                     f32 *out_px) {
    const u32 rw = DE_USAGE_STORAGE | DE_USAGE_SAMPLED;
    const de_gpu_texture color = make_tex(d, DE_FMT_RGBA16_FLOAT,
                                          DE_USAGE_SAMPLED | DE_USAGE_COPY_DST, "smaa.test.color");
    const de_gpu_texture edges = make_tex(d, DE__SMAA_INTERMEDIATE_FORMAT, rw, "smaa.test.edges");
    const de_gpu_texture weights =
        make_tex(d, DE__SMAA_INTERMEDIATE_FORMAT, rw, "smaa.test.weights");
    const de_gpu_texture out =
        make_tex(d, DE_FMT_RGBA16_FLOAT, rw | DE_USAGE_COPY_SRC, "smaa.test.out");
    const de_gpu_buffer up = de_gpu_buffer_create(
        d, &(de_gpu_buffer_desc){
               .size = (u64)PITCH * H, .usage = DE_USAGE_COPY_SRC, .memory = DE_MEM_UPLOAD});
    const de_gpu_buffer down = de_gpu_buffer_create(
        d, &(de_gpu_buffer_desc){
               .size = (u64)PITCH * H, .usage = DE_USAGE_COPY_DST, .memory = DE_MEM_READBACK});
    const de_gpu_fence fence = de_gpu_fence_create(d, 0);
    bool ok = color.id && edges.id && weights.id && out.id && up.id && down.id && fence.id;
    u16 *px = ok ? de_gpu_buffer_map(d, up) : NULL;
    de_gpu_cmd *cmd = px ? de_gpu_cmd_begin(d, DE_QUEUE_GRAPHICS, "smaa.test") : NULL;
    ok = ok && px && cmd;
    if (ok) {
        const u16 lo_h = f32_to_half(0.3f), hi_h = f32_to_half(hi);
        for (u32 y = 0; y < H; ++y)
            for (u32 x = 0; x < W; ++x) {
                const u16 v = bright(x, y) ? hi_h : lo_h;
                u16 *p = px + (size_t)y * (PITCH / 2) + (size_t)x * 4;
                p[0] = p[1] = p[2] = v;
                p[3] = 0x3c00u;
            }
        de_gpu_barrier b[4] = {
            {.texture = color, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST},
            {.texture = edges, .before = DE_ACCESS_NONE, .after = DE_ACCESS_SHADER_WRITE},
            {.texture = weights, .before = DE_ACCESS_NONE, .after = DE_ACCESS_SHADER_WRITE},
            {.texture = out, .before = DE_ACCESS_NONE, .after = DE_ACCESS_SHADER_WRITE}};
        de_gpu_cmd_barriers(cmd, b, 4);
        de_gpu_cmd_copy_buffer_to_texture(cmd, color, 0, 0, up, 0, PITCH);
        b[0] = (de_gpu_barrier){
            .texture = color, .before = DE_ACCESS_COPY_DST, .after = DE_ACCESS_SHADER_READ};
        de_gpu_cmd_barriers(cmd, b, 1);
        de__smaa_record(cmd, d, gpu, DE__SMAA_EDGES, color, (de_gpu_texture){0}, edges, W, H,
                        quality);
        b[0] = (de_gpu_barrier){
            .texture = edges, .before = DE_ACCESS_SHADER_WRITE, .after = DE_ACCESS_SHADER_READ};
        de_gpu_cmd_barriers(cmd, b, 1);
        de__smaa_record(cmd, d, gpu, DE__SMAA_WEIGHTS, edges, (de_gpu_texture){0}, weights, W, H,
                        quality);
        b[0] = (de_gpu_barrier){.texture = weights,
                                .before = DE_ACCESS_SHADER_WRITE,
                                .after = DE_ACCESS_SHADER_READ};
        de_gpu_cmd_barriers(cmd, b, 1);
        de__smaa_record(cmd, d, gpu, DE__SMAA_BLEND, color, weights, out, W, H, quality);
        b[0] = (de_gpu_barrier){
            .texture = out, .before = DE_ACCESS_SHADER_WRITE, .after = DE_ACCESS_COPY_SRC};
        de_gpu_cmd_barriers(cmd, b, 1);
        de_gpu_cmd_copy_texture_to_buffer(cmd, down, 0, PITCH, out, 0, 0);
        ok = de_gpu_queue_submit(d, DE_QUEUE_GRAPHICS,
                                 &(de_gpu_submit){.cmds = &cmd,
                                                  .cmd_count = 1,
                                                  .signal = fence,
                                                  .signal_value = 1}) == DE_OK &&
             de_gpu_fence_wait(d, fence, 1, 30ull * 1000000000ull) == DE_OK;
    }
    const u16 *res = ok ? de_gpu_buffer_map(d, down) : NULL;
    ok = ok && res;
    if (ok)
        for (u32 y = 0; y < H; ++y)
            for (u32 x = 0; x < W; ++x)
                out_px[y * W + x] = half_to_f32(res[(size_t)y * (PITCH / 2) + (size_t)x * 4]);
    if (fence.id)
        de_gpu_fence_destroy(d, fence);
    if (up.id)
        de_gpu_buffer_destroy(d, up);
    if (down.id)
        de_gpu_buffer_destroy(d, down);
    if (color.id)
        de_gpu_texture_destroy(d, color);
    if (edges.id)
        de_gpu_texture_destroy(d, edges);
    if (weights.id)
        de_gpu_texture_destroy(d, weights);
    if (out.id)
        de_gpu_texture_destroy(d, out);
    return ok;
}

/* Pixels that differ from the input colour of the staircase (the edge was blended there). */
static u32 count_blended(const f32 *px, f32 hi) {
    u32 n = 0;
    for (u32 i = 0; i < W * H; ++i) {
        const f32 v = px[i], lo = 0.3f;
        if (v > lo + 0.002f && v < hi - 0.002f)
            ++n;
    }
    return n;
}

static u32 count_differing(const f32 *a, const f32 *b) {
    u32 n = 0;
    for (u32 i = 0; i < W * H; ++i)
        if (a[i] != b[i])
            ++n;
    return n;
}

/* The smoke body, shared by every backend (DENG-1134). SKIPs when the backend has no device here. */
static void smaa_smoke(de_gpu_backend backend, const char *skip_reason) {
    de_gpu_device *d = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = backend, .pipeline_cache_dir = ""},
                             &d) != DE_OK) {
        de_error_clear();
        SKIP(skip_reason);
        return;
    }
    de__smaa_gpu gpu;
    char why[256] = "";
    const de_result made = de__smaa_gpu_create(d, NULL, &gpu, why, sizeof why);
    if (made != DE_OK)
        printf("smaa: %s\n", why);
    ASSERT_EQ(made, DE_OK);

    static f32 img[DE_SMAA_ULTRA + 1][W * H];
    const de_smaa_quality all[] = {DE_SMAA_LOW, DE_SMAA_MEDIUM, DE_SMAA_HIGH, DE_SMAA_ULTRA};

    /* High contrast (0.3 to 1.0): every preset softens the edge and leaves flat areas alone. */
    for (u32 i = 0; i < 4; ++i) {
        const de_smaa_quality q = all[i];
        ASSERT_TRUE(run_smaa(d, &gpu, q, 1.0f, img[q]));
        u32 softened = 0, flat_changed = 0;
        for (u32 y = 0; y < H; ++y)
            for (u32 x = 0; x < W; ++x) {
                const f32 v = img[q][y * W + x];
                const f32 boundary = 20.0f + (f32)(x / 5u);
                if (fabsf((f32)y - boundary) > 3.0f) {
                    const f32 want = bright(x, y) ? 1.0f : 0.3f;
                    if (fabsf(v - want) > 0.001f)
                        ++flat_changed;
                } else if (v > 0.32f && v < 0.98f) {
                    ++softened;
                }
            }
        printf("smaa: preset %u: %u softened edge pixels, %u changed flat pixels\n", (u32)q,
               softened, flat_changed);
        EXPECT_GT(softened, 20u);
        EXPECT_EQ(flat_changed, 0u);
    }

    /* The presets differ in their edge results: short search and no diagonal or corner handling
     * (low, medium) against the full search (high). */
    const u32 low_med = count_differing(img[DE_SMAA_LOW], img[DE_SMAA_MEDIUM]);
    const u32 med_high = count_differing(img[DE_SMAA_MEDIUM], img[DE_SMAA_HIGH]);
    const u32 low_high = count_differing(img[DE_SMAA_LOW], img[DE_SMAA_HIGH]);
    printf("smaa: differing pixels low/medium %u, medium/high %u, low/high %u\n", low_med,
           med_high, low_high);
    EXPECT_GT(low_med, 0u);
    EXPECT_GT(med_high, 0u);
    EXPECT_GT(low_high, 0u);

    /* The default (zero) is High. */
    static f32 def[W * H];
    ASSERT_TRUE(run_smaa(d, &gpu, (de_smaa_quality)0, 1.0f, def));
    EXPECT_EQ(count_differing(def, img[DE_SMAA_HIGH]), 0u);

    /* Thresholds: a 0.3 to 0.36 edge (luma step 0.052) is only above Ultra's 0.05; a 0.3 to 0.44
     * edge (0.116) is above the 0.1 of Medium and High but below Low's 0.15. */
    static f32 faint[4][W * H], mid[4][W * H];
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_TRUE(run_smaa(d, &gpu, all[i], 0.36f, faint[i]));
        ASSERT_TRUE(run_smaa(d, &gpu, all[i], 0.44f, mid[i]));
    }
    printf("smaa: faint edge blended pixels low %u med %u high %u ultra %u\n",
           count_blended(faint[0], 0.36f), count_blended(faint[1], 0.36f),
           count_blended(faint[2], 0.36f), count_blended(faint[3], 0.36f));
    EXPECT_EQ(count_blended(faint[0], 0.36f), 0u);
    EXPECT_EQ(count_blended(faint[1], 0.36f), 0u);
    EXPECT_EQ(count_blended(faint[2], 0.36f), 0u);
    EXPECT_GT(count_blended(faint[3], 0.36f), 0u);
    EXPECT_EQ(count_blended(mid[0], 0.44f), 0u);
    EXPECT_GT(count_blended(mid[1], 0.44f), 0u);
    EXPECT_GT(count_blended(mid[2], 0.44f), 0u);
    EXPECT_GT(count_blended(mid[3], 0.44f), 0u);

    de__smaa_gpu_destroy(d, &gpu);
    de_gpu_device_destroy(d);
}

TEST(smaa, metal_smoke) {
#if defined(__APPLE__)
    smaa_smoke(DE_GPU_METAL, "no Metal device");
#else
    SKIP("Metal only on Apple hosts");
#endif
}

/* Vulkan (SPIR-V) and D3D12 (DXIL): run where a device exists (a Vulkan loader with lavapipe or
 * MoltenVK; WARP on Windows). UNVERIFIED on the Mac dev host: there is no Vulkan loader or D3D12. */
TEST(smaa, vulkan_smoke) {
    smaa_smoke(DE_GPU_VULKAN, "no Vulkan device");
}

TEST(smaa, d3d12_smoke) {
#if defined(_WIN32)
    smaa_smoke(DE_GPU_D3D12, "no D3D12 device");
#else
    SKIP("D3D12 is Windows only");
#endif
}
