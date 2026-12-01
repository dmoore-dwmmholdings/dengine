/*
 * bench_table_frame.c (DENG-1167, matched in DENG-1172): the whole renderer frame of Playfoil's
 * 3D play table at 1280 x 768 (playfoil_play_table_sample_3d at Playfoil ac03f20, mid-game with
 * 4 seats): the felt (sheen), the clear-coated wood rim, about 100 cards (clear-coated faces,
 * layered glossy and metallic backs) in four seats and a centre pile, the room floor, one
 * shadow-casting key light and the studio environment at intensity 2.5, with the settings of
 * Playfoil's table scene (tf_settings: render scale 2, then 1; shadows High). At engine 4eeedad5
 * it gives lighting.deferred 3.7 ms and vis.resolve 6.5 ms at scale 1 on an M-series Mac, against
 * 4.0 ms and 7.0 ms in the game (GPU frame 13.0 against 14.2 ms).
 * Not modelled: textures (the fixture's fallback stands in), the HDRI's detail (tf_env is a
 * constant-face cube with the same intensity) and the game's own passes (de_ui overlay and
 * others: 93 passes here, 97 in the game).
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
#include "render/materials/layered_material.h"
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
    de_gpu_texture env;       /* DENG-1172: the environment cube (tf_env) */
    de__ibl_environment ibl;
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
    if (f->dev && DE_HANDLE_VALID(f->env))
        de_gpu_texture_destroy(f->dev, f->env);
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

/* DENG-1172: the environment of Playfoil's card scene (pf_card_scene.c spawn_stage: the studio
 * HDRI, intensity 2.5), as a synthetic RGBA16F cube of constant faces (TF_ENV_FACE, TF_ENV_MIPS)
 * with matching SH9. Lighting samples it like a cooked HDRI; only the radiance differs. */
#define TF_ENV_FACE 256u
#define TF_ENV_MIPS 9u

static u16 tf_half(f32 v) {
    u32 x;
    memcpy(&x, &v, 4);
    const u32 sign = (x >> 16) & 0x8000u;
    const i32 e = (i32)((x >> 23) & 0xffu) - 127 + 15;
    const u32 m = x & 0x7fffffu;
    if (e <= 0)
        return (u16)sign;
    if (e >= 31)
        return (u16)(sign | 0x7c00u);
    return (u16)(sign | ((u32)e << 10) | (m >> 13));
}

static void tf_env(tfx *f) {
    /* +X -X +Y -Y +Z (up) -Z: a brighter sky above, a dim floor below. */
    static const f32 k_face[6] = {0.6f, 0.5f, 0.55f, 0.55f, 1.2f, 0.12f};
    f->env = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.dim = DE_TEX_CUBE,
                                       .format = DE_FMT_RGBA16_FLOAT,
                                       .width = TF_ENV_FACE,
                                       .height = TF_ENV_FACE,
                                       .depth_or_layers = 6,
                                       .mip_count = TF_ENV_MIPS,
                                       .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST |
                                                DE_USAGE_COPY_SRC,
                                       .name = "bench environment"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->env));
    u64 off[TF_ENV_MIPS][6], total = 0;
    u32 pitch[TF_ENV_MIPS];
    for (u32 m = 0; m < TF_ENV_MIPS; ++m) {
        const u32 sz = TF_ENV_FACE >> m;
        pitch[m] = (u32)align_up((u64)sz * 8u, 256u);
        for (u32 k = 0; k < 6; ++k) {
            off[m][k] = total;
            total = align_up(total + (u64)pitch[m] * sz, 512u);
        }
    }
    const de_gpu_buffer up = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = total,
                                      .usage = DE_USAGE_COPY_SRC,
                                      .memory = DE_MEM_UPLOAD,
                                      .name = "bench environment upload"});
    ASSERT_TRUE(DE_HANDLE_VALID(up));
    u8 *map = (u8 *)de_gpu_buffer_map(f->dev, up);
    ASSERT_TRUE(map != NULL);
    for (u32 m = 0; m < TF_ENV_MIPS; ++m) {
        const u32 sz = TF_ENV_FACE >> m;
        for (u32 k = 0; k < 6; ++k)
            for (u32 y = 0; y < sz; ++y)
                for (u32 x = 0; x < sz; ++x) {
                    u16 *t = (u16 *)(void *)(map + off[m][k] + (u64)y * pitch[m] + 8u * x);
                    t[0] = tf_half(k_face[k]);
                    t[1] = tf_half(k_face[k] * 0.97f);
                    t[2] = tf_half(k_face[k] * 0.92f);
                    t[3] = tf_half(1.0f);
                }
    }
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench environment upload");
    de_gpu_barrier b = {.texture = f->env, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST};
    de_gpu_cmd_barriers(cmd, &b, 1);
    for (u32 m = 0; m < TF_ENV_MIPS; ++m)
        for (u32 k = 0; k < 6; ++k)
            de_gpu_cmd_copy_buffer_to_texture(cmd, f->env, m, k, up, off[m][k], pitch[m]);
    b.before = DE_ACCESS_COPY_DST;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &b, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    de_gpu_buffer_destroy(f->dev, up);
    memset(&f->ibl, 0, sizeof f->ibl);
    f->ibl.valid = true;
    f->ibl.cube = f->env;
    f->ibl.format = DE_FMT_RGBA16_FLOAT;
    f->ibl.face_size = TF_ENV_FACE;
    f->ibl.mip_count = TF_ENV_MIPS;
    f->ibl.mip_per_roughness = (f32)(TF_ENV_MIPS - 1u);
    f32 mean = 0.0f;
    for (u32 k = 0; k < 6; ++k)
        mean += k_face[k] / 6.0f;
    for (u32 c = 0; c < 3; ++c)
        f->ibl.sh9[0][c] = 3.14159265f * mean * (c == 0 ? 1.0f : c == 1 ? 0.97f : 0.92f) /
                           0.2820948f;
    f->ibl.sh9[2][0] = f->ibl.sh9[2][1] = f->ibl.sh9[2][2] = 0.9f; /* brighter above (+Z) */
    f->ibl.intensity = 2.5f;
}

/* A plane instance of `mesh` scaled to `sx` x `sy` (non-uniform) at `p`. */
static de_affine tf_box(de_vec3 p, f32 sx, f32 sy) {
    return de_affine_from_trs(p, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                              (de_vec3){sx, sy, 1.0f});
}

/* DENG-1172: Playfoil's 3D play table (playfoil_play_table_sample_3d, Playfoil ac03f20:
 * src/play/pf_play_table.c, src/finish/pf_card_scene.c and the assets/table and assets/finish
 * materials), mid-game with 4 seats. The materials carry the parameters of the reference, with
 * the fixture's texture fallback in place of the textures:
 *   - felt: base (0.0044, 0.0436, 0.0272), roughness 0.92, sheen (0.10, 0.22, 0.18) at 0.6,
 *   - wood rim: roughness 0.55, clear coat 0.7 at 0.18,
 *   - card faces: white, roughness 0.5, clear coat 0.35 at 0.25 (the play table's printed card),
 *   - card backs: the "layered" model, glossy (multiply) then metallic (mix) regions,
 *   - the room's floor under the table: (0.016, 0.013, 0.011), roughness 0.95.
 * Every mesh casts shadows; one shadow-casting key light (intensity 3, source radius 0.035) and
 * the studio environment (tf_env). The camera looks down at the table from a seat. */
static void tf_scene(tfx *f) {
    world_init(&f->scene, TF_CARDS + 3u);
    f->scene_live = true;
    const u32 plane = tf_mesh_plane(f, 4, 4, 0.25f); /* 1 m x 1 m, scaled per instance */
    const u32 card = tf_mesh_plane(f, 1, 1, 0.09f);
    const u32 felt = material_add(0.0f, 0.92f, 0.0f, 0.5f);
    de_standard_material *m = &g_mat[felt - 1].standard;
    m->base_color = (de_vec4){0.004401f, 0.043599f, 0.027212f, 1.0f};
    m->sheen_color = (de_vec3){0.10f, 0.22f, 0.18f};
    m->sheen_roughness = 0.6f;
    const u32 wood = material_add(0.0f, 0.55f, 0.0f, 0.5f);
    m = &g_mat[wood - 1].standard;
    m->base_color = (de_vec4){0.30f, 0.14f, 0.06f, 1.0f};
    m->clearcoat = 0.7f;
    m->clearcoat_roughness = 0.18f;
    const u32 floor_m = material_add(0.0f, 0.95f, 0.0f, 0.5f);
    g_mat[floor_m - 1].standard.base_color = (de_vec4){0.016f, 0.013f, 0.011f, 1.0f};
    const u32 face = material_add(1.0f, 0.5f, 0.0f, 0.5f);
    m = &g_mat[face - 1].standard;
    m->clearcoat = 0.35f;
    m->clearcoat_roughness = 0.25f;
    const u32 back = material_add(1.0f, 0.5f, 0.0f, 0.5f);
    {
        de_render_material *rm = &g_mat[back - 1];
        rm->standard.base_color = (de_vec4){0.20f, 0.05f, 0.08f, 1.0f};
        de_layered_material l = de_layered_material_default();
        l.layer_count = 2;
        l.layers[0].color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
        l.layers[0].blend = DE_LAYER_BLEND_MULTIPLY;
        l.layers[0].roughness = 0.08f;
        l.layers[0].specular = 0.5f;
        l.layers[0].coat_roughness = 0.03f;
        l.layers[1].color = (de_vec4){1.0f, 0.76f, 0.34f, 1.0f};
        l.layers[1].blend = DE_LAYER_BLEND_MIX;
        l.layers[1].roughness = 0.3f;
        l.layers[1].metallic = 0.25f;
        l.layers[1].specular = 1.0f;
        l.layers[1].coat_roughness = 0.04f;
        rm->layered = true;
        rm->layers = l;
        const de_material_model lm = de_material_model_layered(f->r);
        ASSERT_TRUE(DE_HANDLE_VALID(lm));
        rm->model = de_material_model_id(lm);
        rm->model_hash = de_cooked_material_model_hash(DE__LAYERED_MODEL_NAME);
    }
    world_set(&f->scene, 0, plane, tf_box((de_vec3){0, 0.4f, -0.75f}, 60.0f, 60.0f), floor_m);
    world_set(&f->scene, 1, plane, tf_box((de_vec3){0, 0.05f, -0.004f}, 2.9f, 1.9f), wood);
    world_set(&f->scene, 2, plane, tf_box((de_vec3){0, 0.05f, 0.0f}, 2.6f, 1.6f), felt);
    for (u32 i = 0; i < TF_CARDS; ++i) {
        const u32 seat = i % (TF_SEATS + 1u), k = i / (TF_SEATS + 1u);
        const f32 ang = (f32)seat * 1.5707963f;
        f32 x = -0.45f + 0.09f * (f32)(k % 10u), y = -0.55f - 0.14f * (f32)(k / 10u);
        if (seat == TF_SEATS) { /* the centre: community, deck and muck */
            x = -0.2f + 0.1f * (f32)(k % 5u);
            y = -0.1f + 0.14f * (f32)(k / 5u);
        }
        const f32 c = cosf(ang), sn = sinf(ang);
        de_affine xf = trs((de_vec3){c * x - sn * y, sn * x + c * y, 0.002f + 0.0005f * (f32)k},
                           (de_vec3){0, 0, 1}, ang, 1.0f);
        /* Face up: your hand (seat 0) and the community row; the rest show their backs. */
        const bool up = seat == 0u || (seat == TF_SEATS && k < 5u);
        world_set(&f->scene, 3u + i, card, xf, up ? face : back);
    }
    /* The key light (pf_card_scene.c, shadows on): travelling along (0.32, 0.86, -0.40), Z up.
     * A light shines along its transform's -Z, so rotate -Z onto that direction. */
    const DeLight key = {.kind = DE_LIGHT_DIRECTIONAL,
                         .color = {1.0f, 0.96f, 0.9f},
                         .intensity = 3.0f,
                         .cast_shadows = true,
                         .source_radius = 0.035f};
    const de_vec3 towards = de_v3_normalize((de_vec3){0.32f, 0.86f, -0.40f});
    world_light(&f->scene, 0, &key,
                trs((de_vec3){0}, de_v3_normalize((de_vec3){towards.y, -towards.x, 0.0f}),
                    acosf(-towards.z), 1));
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
    /* After prepare, which resets the environment from the render world's (none here). */
    if (f->ibl.valid)
        de__lighting_set_environment(de__views_lighting(f->r), &f->ibl);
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
    /* DENG-1184: one indirect dispatch per material model that may have tiles. */
    printf("  vis.resolve dispatches: %u\n", de__vis_resolve_dispatches(de__views_vis(f->r)));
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

/* DENG-1172: per-target output hashes. A view stage after the lighting slot copies the HDR
 * lighting target (and the split diffuse / specular targets, when the frame has them) into a
 * readback buffer; the offscreen output is copied after the frame. Equal FNV-1a hashes before and
 * after a lighting change mean identical output. Armed for one frame by tf_hash only. */
enum { TF_HASH_LIGHTING, TF_HASH_DIFFUSE, TF_HASH_SPECULAR, TF_HASH_TARGETS };

typedef struct tf_hash_item {
    de_rg_resource r;
    u64 off;
    u32 pitch, w, h;
    bool live;
} tf_hash_item;

static struct {
    de_gpu_device *dev;
    de_gpu_buffer rb;
    u64 rb_size;
    bool armed;
    tf_hash_item it[TF_HASH_TARGETS];
} g_th;

static u64 tf_fnv(const u8 *m, u64 off, u32 pitch, u32 row_bytes, u32 h) {
    u64 x = 1469598103934665603ull;
    for (u32 y = 0; y < h; ++y)
        for (u32 i = 0; i < row_bytes; ++i)
            x = (x ^ m[off + (u64)y * pitch + i]) * 1099511628211ull;
    return x;
}

static void tf_hash_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    (void)user;
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
        if (g_th.it[i].live)
            de_gpu_cmd_copy_texture_to_buffer(cmd, g_th.rb, g_th.it[i].off, g_th.it[i].pitch,
                                              de_rg_texture(pass, g_th.it[i].r), 0, 0);
}

static void tf_hash_stage(de__view_frame *vf, void *user) {
    (void)user;
    if (!g_th.armed)
        return;
    de__lighting_context *lc = de__lighting_frame_context(de__views_lighting(vf->renderer),
                                                          vf->view, vf->graph, vf->frame_index);
    if (lc == NULL || !lc->lit)
        return;
    const de_rg_resource src[TF_HASH_TARGETS] = {lc->target, lc->diffuse, lc->specular};
    u64 at = 0;
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i) {
        tf_hash_item *it = &g_th.it[i];
        it->live = src[i].id != 0;
        it->r = src[i];
        it->w = lc->width;
        it->h = lc->height;
        it->pitch = (lc->width * 8u + 255u) & ~255u; /* RGBA16F */
        it->off = at;
        if (it->live)
            at += (u64)it->pitch * it->h;
    }
    if (at > g_th.rb_size) {
        if (DE_HANDLE_VALID(g_th.rb))
            de_gpu_buffer_destroy(g_th.dev, g_th.rb);
        g_th.rb = de_gpu_buffer_create(g_th.dev, &(de_gpu_buffer_desc){.size = at,
                                                                       .usage = DE_USAGE_COPY_DST,
                                                                       .memory = DE_MEM_READBACK,
                                                                       .name = "bench hash"});
        g_th.rb_size = DE_HANDLE_VALID(g_th.rb) ? at : 0;
    }
    if (!DE_HANDLE_VALID(g_th.rb))
        return;
    de_rg_pass *p = de_rg_add_pass(vf->graph, "bench.hash", DE_QUEUE_GRAPHICS, tf_hash_execute, NULL);
    de_rg_pass_side_effect(p);
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
        if (g_th.it[i].live)
            de_rg_read(p, g_th.it[i].r, DE_ACCESS_COPY_SRC);
    de_rg_write(p, de_rg_import_buffer(vf->graph, g_th.rb, DE_ACCESS_NONE), DE_ACCESS_COPY_DST);
}

/* One more frame with the hash stage armed; prints the lighting targets' and the output's hashes. */
static void tf_hash(tfx *f, const char *what) {
    memset(g_th.it, 0, sizeof g_th.it);
    g_th.armed = true;
    tf_frame(f);
    g_th.armed = false;
    de_gpu_wait_idle(f->dev);
    static const char *const names[TF_HASH_TARGETS] = {"lighting", "diffuse", "specular"};
    printf("perf note: %s output hashes:", what);
    if (DE_HANDLE_VALID(g_th.rb)) {
        const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, g_th.rb);
        for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
            if (m != NULL && g_th.it[i].live)
                printf(" %s %016llx", names[i],
                       (unsigned long long)tf_fnv(m, g_th.it[i].off, g_th.it[i].pitch,
                                                  g_th.it[i].w * 8u, g_th.it[i].h));
    }
    /* The offscreen output (RGBA8, left in DE__RENDER_OFFSCREEN_FINAL_ACCESS = COPY_SRC). */
    const u32 pitch = (TF_WIDTH * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TF_HEIGHT,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench output hash"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench output hash");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    if (m != NULL)
        printf(" output %016llx", (unsigned long long)tf_fnv(m, 0, pitch, TF_WIDTH * 4u, TF_HEIGHT));
    printf("\n");
    de_gpu_buffer_destroy(f->dev, out);
}

TEST_F(table_frame, perf_1280x768_metal, tfx) {
    tf_open(f, DE_GPU_METAL);
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_measure(f, "table, scale 2, timers on", true);
    tf_hash(f, "table, scale 2");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 2, timers off", false);
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "1");
    tf_settings(f, 1.0f);
    tf_measure(f, "table, scale 1, timers on", true);
    tf_hash(f, "table, scale 1");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 1, timers off", false);
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}
