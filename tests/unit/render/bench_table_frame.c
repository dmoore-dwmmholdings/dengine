/*
 * bench_table_frame.c (DENG-1167): the whole renderer frame of a card-table scene at 1280 x 768,
 * an approximation of Playfoil's 3D table view (PFL-167): one plane that covers the view, about
 * 100 small card meshes on it in four seats and a centre pile, lit by one shadow-casting key
 * light, with the settings of Playfoil's table scene (tf_settings: render scale 2, shadows High).
 * Not modelled: the HDRI environment, Playfoil's card finish material model and textures, and the
 * de_ui overlay.
 *
 * A perf note, never a gate: CTest perf.render_table_frame (labels perf;bench;render;gpu) fails
 * only when a frame fails. It prints, for the frames it times:
 *   - the frame time (start to start; the loop is GPU-bound, so this is the GPU throughput),
 *   - de_render_stats.gpu_ms and the per-pass breakdown: the passes plus the time between
 *     passes (gpu_gap_ms) add up to gpu_ms; gpu_ms plus the time between graphs (gpu_idle_ms)
 *     is gpu_frame_ms, the first graph's start to the last graph's end,
 *   - the same frame time with r.rg_gpu_timers 0 (what the timers themselves cost).
 * By hand, with the load average next to it (Metal only):
 *     uptime; build/<preset>/tests/unit/render/bench_table_frame
 */
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_ecs.h>
#include <dengine/de_reflect.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_render.h>

#include "gpu/gpu_backend.h"
#include "render/components_internal.h"
#include "render/formats/de_cooked_material.h"
#include "render/formats/de_cooked_mesh.h"
#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/loaders/render_assets.h"
#include "render/materials/brdf_luts.h"
#include "render/materials/material_models.h"
#include "render/passes/vis/gbuffer.h"
#include "render/passes/vis/vis_stages.h"
#include "render/renderer_internal.h"
#include "render/views_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/world/render_world.h"
#if DE_HAS_GPU_VULKAN
#include "gpu/vulkan/vk_internal.h"
#endif
#if defined(_WIN32) && DE_HAS_GPU_D3D12
#include "gpu/d3d12/d3d12_internal.h"
#endif
#include "render_d3d12_test.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lighting_fixture.h"

#define TF_WIDTH   1280u
#define TF_HEIGHT  768u
#define TF_CARDS   100u
#define TF_SEATS   4u
#define TF_WARM    30u
#define TF_FRAMES  120u

typedef struct tfx {
    de_tracking_allocator tracking;
    de_allocator alloc;
    de_gpu_device *dev;
    de_renderer *r;
    de_type_registry *types;
    de_world *ecs;
    world scene;
    bool scene_live;
    de__rw_view camera;
} tfx;

static void tfx_setup(tfx *f) {
    memset(f, 0, sizeof *f);
    f->alloc = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
    memset(g_mesh, 0, sizeof g_mesh);
    memset(g_mat, 0, sizeof g_mat);
    g_mesh_count = g_mat_count = 0;
}

static void tfx_teardown(tfx *f) {
    if (f->dev)
        de_gpu_wait_idle(f->dev);
    if (f->r) {
        if (f->r->render_world)
            f->r->render_world->current = f->r->render_world->last = NULL;
        de_renderer_destroy(f->r);
    }
    if (f->scene_live)
        world_free(&f->scene);
    for (u32 i = 0; i < g_mesh_count; ++i)
        mesh_free(&g_mesh[i], f->dev);
    g_mesh_count = g_mat_count = 0;
    if (f->ecs)
        de_world_destroy(f->ecs);
    if (f->types)
        de_type_registry_destroy(f->types);
    if (f->dev)
        de_gpu_device_destroy(f->dev);
    EXPECT_EQ(de_tracking_allocator_stats(&f->tracking).bytes_live, 0u);
}

/* Playfoil's table scene (src/finish/pf_card_scene.c pf_card_scene_begin, a window scene with
 * the default pf.window_aa ss2 and PFL-145 shadows): Base tier, High preset, render scale 2
 * box-filtered down with no upscaler and no AA, reflections, GI and AO off, shadows High. */
static void tf_settings(tfx *f, f32 render_scale) {
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = render_scale;
    s.aa = DE_AA_NONE;
    s.dynamic_res_target_ms = 0;
    s.reflections = s.gi = s.shadows = s.ao = DE_QUALITY_OFF;
    s.shadows = DE_QUALITY_HIGH;
    de_renderer_set_settings(f->r, &s);
}

/* The renderer on `backend`, its offscreen target resized to TF_WIDTH x TF_HEIGHT, the GPU scene
 * on the fixture's fake meshes and materials, and Playfoil's settings. */
static void tf_open(tfx *f, de_gpu_backend backend) {
    de_fp_env_init_thread();
    if (!backend_built(backend))
        SKIP("backend not built");
#if defined(__APPLE__)
    setenv("MTL_DEBUG_LAYER", "0", 1); /* a perf run: no validation layer */
#endif
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = backend,
                                                   .allocator = &f->alloc,
                                                   .pipeline_cache_dir = ""},
                             &f->dev) != DE_OK)
        SKIP("no usable GPU");
    if (!de_gpu_get_caps(f->dev)->base_tier_ok)
        SKIP("GPU below Base tier");
    printf("device: \"%s\" (%s)\n", de_gpu_get_caps(f->dev)->device_name,
           de_gpu_backend_name(backend));
    ASSERT_EQ(de_type_registry_create(&f->alloc, &f->types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = &f->alloc, .types = f->types}, &f->ecs),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->dev,
                                                     .allocator = &f->alloc,
                                                     .types = f->types,
                                                     .frames_in_flight = 2},
                                 &f->r),
              DE_OK);
    de_renderer_attach(f->r, f->ecs);
    (void)de_cvar_set(de_cvar_find("r.pipelined"), "0");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "1");
    /* Playfoil's output size (its window), not the renderer's default offscreen size. */
    de_gpu_texture_destroy(f->dev, f->r->offscreen);
    f->r->offscreen = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = DE__RENDER_OFFSCREEN_FORMAT,
                                       .width = TF_WIDTH,
                                       .height = TF_HEIGHT,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_COPY_SRC,
                                       .name = "bench offscreen target"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->r->offscreen));
    tf_settings(f, 2.0f);
    de__gpu_scene_destroy(f->r->gpu_scene);
    ASSERT_EQ(
        de__gpu_scene_create(&(de__gpu_scene_desc){.device = f->dev,
                                                   .allocator = &f->alloc,
                                                   .resolver = {.mesh = fake_mesh,
                                                                .material = fake_material,
                                                                .texture_bindless = fake_texture},
                                                   .staging_bytes = 16u << 20,
                                                   .views_in_view_graphs = true,
                                                   .initial_capacity[DE__GS_VIEWS] = DE__VIEW_MAX},
                             &f->r->gpu_scene),
        DE_OK);
}

static u32 tf_mesh_plane(tfx *f, u32 cols, u32 rows, f32 size) {
    ASSERT_TRUE(g_mesh_count < MAX_MESHES);
    mesh_plane(&g_mesh[g_mesh_count], f->dev, cols, rows, size);
    return ++g_mesh_count;
}

/* The table: a felt plane over the whole view, TF_CARDS cards in four seat rows and a centre
 * pile, and the key light. The camera looks down at the table from a seat. */
static void tf_scene(tfx *f) {
    world_init(&f->scene, TF_CARDS + 1u);
    f->scene_live = true;
    const u32 table = tf_mesh_plane(f, 4, 4, 2.5f); /* 10 m x 10 m */
    const u32 card = tf_mesh_plane(f, 1, 1, 0.09f);
    const u32 felt = material_add(0.25f, 0.9f, 0.0f, 0.5f);
    g_mat[felt - 1].standard.base_color = (de_vec4){0.08f, 0.35f, 0.15f, 1.0f};
    const u32 face = material_add(0.85f, 0.6f, 0.0f, 0.5f);
    world_set(&f->scene, 0, table, at(0, 0, 0), felt);
    for (u32 i = 0; i < TF_CARDS; ++i) {
        const u32 seat = i % (TF_SEATS + 1u), k = i / (TF_SEATS + 1u);
        const f32 ang = (f32)seat * 1.5707963f;
        f32 x = -0.45f + 0.09f * (f32)(k % 10u), y = -0.55f - 0.14f * (f32)(k / 10u);
        if (seat == TF_SEATS) { /* the centre pile */
            x = -0.2f + 0.1f * (f32)(k % 5u);
            y = -0.1f + 0.14f * (f32)(k / 5u);
        }
        const f32 c = cosf(ang), sn = sinf(ang);
        de_affine xf = trs((de_vec3){c * x - sn * y, sn * x + c * y, 0.002f + 0.0005f * (f32)k},
                           (de_vec3){0, 0, 1}, ang, 1.0f);
        world_set(&f->scene, 1u + i, card, xf, face);
    }
    /* The key light: from above the table's far left (pf_card_scene.c), casting shadows. */
    const DeLight key = {.kind = DE_LIGHT_DIRECTIONAL,
                         .color = {1.0f, 0.96f, 0.9f},
                         .intensity = 3.0f,
                         .cast_shadows = true,
                         .source_radius = 0.035f};
    world_light(&f->scene, 0, &key, trs((de_vec3){0}, (de_vec3){1, 0.3f, 0}, 0.45f, 1));
    for (u32 i = 0; i < f->scene.f.instances.count; ++i)
        f->scene.f.instances.flags[i] |= (u8)DE__RW_INST_CAST_SHADOWS;
    /* A seat's view of the table, steep enough that the felt fills the frame. */
    const de_vec3 eye = {0, -1.6f, 1.5f}, target = {0, 0.1f, 0};
    const de_mat4 view = de_m4_look_at(eye, target, (de_vec3){0, 0, 1});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera = (de__rw_view){
        .entity = 100,
        .camera = {.near_z = 0.05f, .fov_y = 0.9f, .exposure_ev100 = 0.0f}};
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
    f->scene.f.views = &f->camera;
    f->scene.f.view_count = 1;
}

static void tf_frame(tfx *f) {
    world_begin(&f->scene);
    f->r->render_world->last = &f->scene.f;
    f->r->render_world->current = &f->scene.f;
    de__renderer_kick_prepare(f->r);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
}

static int cmp_f64(const void *a, const void *b) {
    const f64 x = *(const f64 *)a, y = *(const f64 *)b;
    return x < y ? -1 : x > y;
}

/* Runs TF_FRAMES frames after TF_WARM and prints frame p50 / mean and the GPU mean; with
 * `breakdown`, also the last frame's passes (every one) and the gaps. */
static void tf_measure(tfx *f, const char *what, bool breakdown) {
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    f64 ms[TF_FRAMES], gpu = 0.0, sum = 0.0, wait = 0.0;
    u64 last = de_time_now_ns();
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const u64 now = de_time_now_ns();
        ms[i] = (f64)(now - last) * 1e-6;
        last = now;
        sum += ms[i];
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        wait += st->frame_wait_ms;
    }
    qsort(ms, TF_FRAMES, sizeof ms[0], cmp_f64);
    printf("perf note: %s: %u x %u, %u frames: frame p50 %.2f ms, mean %.2f ms, p95 %.2f ms; "
           "gpu mean %.2f ms; fence wait mean %.2f ms\n",
           what, TF_WIDTH, TF_HEIGHT, TF_FRAMES, ms[TF_FRAMES / 2], sum / TF_FRAMES,
           ms[TF_FRAMES * 95 / 100], gpu / TF_FRAMES, wait / TF_FRAMES);
    if (!breakdown)
        return;
    const de_render_stats *st = de_renderer_stats(f->r);
    f64 passes = 0.0;
    for (u32 i = 0; i < st->pass_count; ++i) {
        passes += st->pass_gpu_ms[i];
        printf("  %-36s %7.3f ms\n", st->pass_names[i], (double)st->pass_gpu_ms[i]);
    }
    printf("  %-36s %7.3f ms\n", "(passes)", passes);
    printf("  %-36s %7.3f ms\n", "(gaps between passes)", (double)st->gpu_gap_ms);
    printf("  %-36s %7.3f ms\n", "(idle between graphs)", (double)st->gpu_idle_ms);
    printf("  %-36s %7.3f ms  (passes + gaps = %.3f ms)\n", "(gpu_ms)", (double)st->gpu_ms,
           passes + st->gpu_gap_ms);
    printf("  %-36s %7.3f ms  (gpu_ms + idle = %.3f ms)\n", "(gpu_frame_ms)",
           (double)st->gpu_frame_ms, (double)(st->gpu_ms + st->gpu_idle_ms));
}

TEST_F(table_frame, perf_1280x768_metal, tfx) {
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_measure(f, "table, scale 2, timers on", true);
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 2, timers off", false);
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "1");
    tf_settings(f, 1.0f);
    tf_measure(f, "table, scale 1, timers on", true);
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 1, timers off", false);
}
