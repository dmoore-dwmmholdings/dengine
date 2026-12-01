/*
 * test_smaa.c: a cheap smoke test of SMAA 1x (DENG-1118) on Metal, Vulkan and D3D12. The three passes
 * (src/render/post/smaa.h, shaders/post/smaa.slang) run on a synthetic image with one shallow
 * staircase edge; the test checks only that the edge is softened (some pixels end up strictly
 * between the two colours) and that flat areas away from it are unchanged. No goldens.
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

/* The staircase: white below the line y = 20 + x / 5 (steps 5 pixels long), black above. */
static bool white(u32 x, u32 y) {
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

static de_gpu_texture make_tex(de_gpu_device *d, de_gpu_format fmt, u32 usage, const char *name) {
    return de_gpu_texture_create(
        d, &(de_gpu_texture_desc){
               .width = W, .height = H, .format = fmt, .usage = usage, .name = name});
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
    ASSERT_TRUE(color.id && edges.id && weights.id && out.id && up.id && down.id && fence.id);

    u16 *px = de_gpu_buffer_map(d, up);
    ASSERT_TRUE(px != NULL);
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) {
            const u16 v = white(x, y) ? 0x3c00u : 0x0000u; /* 1.0 or 0.0 */
            u16 *p = px + (size_t)y * (PITCH / 2) + (size_t)x * 4;
            p[0] = p[1] = p[2] = v;
            p[3] = 0x3c00u;
        }

    de_gpu_cmd *cmd = de_gpu_cmd_begin(d, DE_QUEUE_GRAPHICS, "smaa.test");
    ASSERT_TRUE(cmd != NULL);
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
    de__smaa_record(cmd, d, &gpu, DE__SMAA_EDGES, color, (de_gpu_texture){0}, edges, W, H);
    b[0] = (de_gpu_barrier){
        .texture = edges, .before = DE_ACCESS_SHADER_WRITE, .after = DE_ACCESS_SHADER_READ};
    de_gpu_cmd_barriers(cmd, b, 1);
    de__smaa_record(cmd, d, &gpu, DE__SMAA_WEIGHTS, edges, (de_gpu_texture){0}, weights, W, H);
    b[0] = (de_gpu_barrier){
        .texture = weights, .before = DE_ACCESS_SHADER_WRITE, .after = DE_ACCESS_SHADER_READ};
    de_gpu_cmd_barriers(cmd, b, 1);
    de__smaa_record(cmd, d, &gpu, DE__SMAA_BLEND, color, weights, out, W, H);
    b[0] = (de_gpu_barrier){
        .texture = out, .before = DE_ACCESS_SHADER_WRITE, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, b, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, down, 0, PITCH, out, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(d, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd,
                                                   .cmd_count = 1,
                                                   .signal = fence,
                                                   .signal_value = 1}),
              DE_OK);
    ASSERT_EQ(de_gpu_fence_wait(d, fence, 1, 30ull * 1000000000ull), DE_OK);

    const u16 *res = de_gpu_buffer_map(d, down);
    ASSERT_TRUE(res != NULL);
    u32 softened = 0, flat_changed = 0;
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) {
            const f32 v = half_to_f32(res[(size_t)y * (PITCH / 2) + (size_t)x * 4]);
            const f32 boundary = 20.0f + (f32)(x / 5u);
            if (fabsf((f32)y - boundary) > 3.0f) {
                /* Flat: exactly the input colour. */
                if (v != (white(x, y) ? 1.0f : 0.0f))
                    ++flat_changed;
            } else if (v > 0.02f && v < 0.98f) {
                ++softened;
            }
        }
    printf("smaa: %u softened edge pixels, %u changed flat pixels\n", softened, flat_changed);
    EXPECT_GT(softened, 20u);
    EXPECT_EQ(flat_changed, 0u);

    de_gpu_fence_destroy(d, fence);
    de_gpu_buffer_destroy(d, up);
    de_gpu_buffer_destroy(d, down);
    de_gpu_texture_destroy(d, color);
    de_gpu_texture_destroy(d, edges);
    de_gpu_texture_destroy(d, weights);
    de_gpu_texture_destroy(d, out);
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
