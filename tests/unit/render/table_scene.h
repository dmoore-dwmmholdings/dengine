/*
 * table_scene.h (DENG-1321): the card-table scene of bench_table_frame (device and renderer set-up,
 * materials, textures, environment, UI stand-in passes, the frame call) and the scripted
 * workloads (deck-browse, table-deal, close-up-tilt), shared with bench_table_pacing.c. Moved
 * as it was: no rendering setting, scene content or script changed. Header-only (static), for
 * the two benches; include it after the standard headers.
 */
#ifndef DE_TEST_RENDER_TABLE_SCENE_H
#define DE_TEST_RENDER_TABLE_SCENE_H

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif

#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_ecs.h>
#include <dengine/de_reflect.h>
#include <dengine/de_gpu.h>
#include <dengine/de_image.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_render.h>
#include <dengine/de_ui.h>

#include "gpu/gpu_backend.h"
#include "render/components_internal.h"
#include "render/formats/de_cooked_env.h"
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
#include "ui/render/draw_list.h"
#include "ui/world/world_internal.h"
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
/* DENG-1311: the forward path golden's tolerance against the deferred output. */
#define TF_FWD_MEAN_MAX 1.5
#define TF_FWD_FAR_MAX  0.01
#define TF_TEX_MAX 12u
/* The ids tf_scene's textures get (tf_tex, in order). */
#define TF_TEX_FELT      1u
#define TF_TEX_WOOD      2u
#define TF_TEX_FACE0     3u
#define TF_TEX_BACK      6u
#define TF_TEX_BACK_MASK 7u

/* DENG-1276: BENCH_BASELINE knobs (tf_baseline_env); the defaults are the table above. */
static struct {
    u32 width, height, cards, msaa, fif, extra_lights;
    f32 scale;
    bool pipelined;
    u32 chips; /* DENG-1316: poker chips on the felt (the card-table report); 0 elsewhere */
    u32 fill_lights; /* DENG-1373: unshadowed fill directionals (Playfoil's rig has 2), 0..2 */
} g_tfb = {TF_WIDTH, TF_HEIGHT, TF_CARDS, 0u, 2u, 0u, 2.0f, false, 0u, 0u};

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
    de_gpu_texture tex[TF_TEX_MAX]; /* DENG-1174: material and UI textures (tf_tex) */
    u32 tex_count;
    /* DENG-1178: the UI stand-in passes (tf_ui) */
    de_gpu_pipeline ui_pipe;
    de_gpu_buffer ui_quads, ui_page_up;
    de_gpu_sampler ui_linear;
    u32 ui_page, ui_page_pitch, ui_w, ui_h;
    de_rg_resource ui_color, ui_page_res, ui_up_res;
    struct tf_ui_draw {
        struct tfx *f;
        u32 first, count;
    } ui_draw[3];
    de_ui *world_ui; /* DENG-1219: the world panels (BENCH_WORLD_PANELS=1 only) */
    /* DENG-1316: instances a workload moved since the last frame (tf_frame marks them dirty) */
    u32 moved[128], moved_count;
} tfx;

/* DENG-1174: the GPU scene's texture resolver. A de_texture id k (1-based) is tfx.tex[k - 1]. */
static u32 g_tf_bindless[TF_TEX_MAX], g_tf_tex_count;

static u32 tf_texture(void *user, de_texture t) {
    (void)user;
    return t.id >= 1u && t.id <= g_tf_tex_count ? g_tf_bindless[t.id - 1u] : 0u;
}

static void tfx_setup(tfx *f) {
    memset(f, 0, sizeof *f);
    f->alloc = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
    memset(g_mesh, 0, sizeof g_mesh);
    memset(g_mat, 0, sizeof g_mat);
    g_mesh_count = g_mat_count = 0;
    g_tf_tex_count = 0;
}

static void tf_ui_hook(de_rg *g, de_view v, void *user);
/* DENG-1321: the scene's own GPU objects, for a renderer and device the caller keeps (the
 * windowed pacing bench: the host owns them). The UI hook comes off first. */
static void tfx_release_scene(tfx *f) {
    if (f->r && f->r->render_world) {
        de__render_world_wait_idle(f->r);
        f->r->render_world->current = f->r->render_world->last = NULL;
    }
    if (f->r && DE_HANDLE_VALID(f->ui_pipe))
        (void)de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f);
    if (f->dev)
        de_gpu_wait_idle(f->dev);
    if (f->world_ui)
        de_ui_destroy(f->world_ui);
    f->world_ui = NULL;
    if (f->dev && DE_HANDLE_VALID(f->env))
        de_gpu_texture_destroy(f->dev, f->env);
    for (u32 i = 0; f->dev && i < f->tex_count; ++i)
        de_gpu_texture_destroy(f->dev, f->tex[i]);
    if (f->dev && DE_HANDLE_VALID(f->ui_pipe))
        de_gpu_pipeline_destroy(f->dev, f->ui_pipe);
    if (f->dev && DE_HANDLE_VALID(f->ui_quads))
        de_gpu_buffer_destroy(f->dev, f->ui_quads);
    if (f->dev && DE_HANDLE_VALID(f->ui_page_up))
        de_gpu_buffer_destroy(f->dev, f->ui_page_up);
    if (f->dev && DE_HANDLE_VALID(f->ui_linear))
        de_gpu_sampler_destroy(f->dev, f->ui_linear);
    if (f->scene_live)
        world_free(&f->scene);
    f->scene_live = false;
    for (u32 i = 0; i < g_mesh_count; ++i)
        mesh_free(&g_mesh[i], f->dev);
    g_mesh_count = g_mat_count = 0;
}

static void tfx_teardown(tfx *f) {
    if (f->dev)
        de_gpu_wait_idle(f->dev);
    if (f->world_ui)
        de_ui_destroy(f->world_ui);
    if (f->r) {
        if (f->r->render_world)
            f->r->render_world->current = f->r->render_world->last = NULL;
        de_renderer_destroy(f->r);
    }
    if (f->dev && DE_HANDLE_VALID(f->env))
        de_gpu_texture_destroy(f->dev, f->env);
    for (u32 i = 0; f->dev && i < f->tex_count; ++i)
        de_gpu_texture_destroy(f->dev, f->tex[i]);
    if (f->dev && DE_HANDLE_VALID(f->ui_pipe))
        de_gpu_pipeline_destroy(f->dev, f->ui_pipe);
    if (f->dev && DE_HANDLE_VALID(f->ui_quads))
        de_gpu_buffer_destroy(f->dev, f->ui_quads);
    if (f->dev && DE_HANDLE_VALID(f->ui_page_up))
        de_gpu_buffer_destroy(f->dev, f->ui_page_up);
    if (f->dev && DE_HANDLE_VALID(f->ui_linear))
        de_gpu_sampler_destroy(f->dev, f->ui_linear);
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
 * box-filtered down with no upscaler and no AA, anisotropy 16, reflections, GI and AO off,
 * shadows High. */
static void tf_settings(tfx *f, f32 render_scale) {
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = render_scale;
    s.aa = DE_AA_NONE;
    s.dynamic_res_target_ms = 0;
    s.max_anisotropy = 16.0f; /* DENG-1174: pf.anisotropy's default */
    s.reflections = s.gi = s.shadows = s.ao = DE_QUALITY_OFF;
    s.shadows = DE_QUALITY_HIGH;
    de_renderer_set_settings(f->r, &s);
}

/* The renderer on `backend`, its offscreen target resized to TF_WIDTH x TF_HEIGHT, the GPU scene
 * on the fixture's fake meshes and materials, and Playfoil's settings. */
static void tf_gpu_scene_bind(tfx *f);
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
                                                     .frames_in_flight = g_tfb.fif,
                                                     .msaa_samples = g_tfb.msaa},
                                 &f->r),
              DE_OK);
    de_renderer_attach(f->r, f->ecs);
    (void)de_cvar_set(de_cvar_find("r.pipelined"), g_tfb.pipelined ? "1" : "0");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "1");
    /* Playfoil's output size (its window), not the renderer's default offscreen size. */
    de_gpu_texture_destroy(f->dev, f->r->offscreen);
    f->r->offscreen = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = DE__RENDER_OFFSCREEN_FORMAT,
                                       .width = g_tfb.width,
                                       .height = g_tfb.height,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_COPY_SRC,
                                       .name = "bench offscreen target"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->r->offscreen));
    tf_settings(f, g_tfb.scale);
    tf_gpu_scene_bind(f);
}

/* The GPU scene on the fixture's fake meshes and materials (the end of tf_open; DENG-1321: the
 * windowed pacing bench calls it on the host's renderer). */
static void tf_gpu_scene_bind(tfx *f) {
    de__gpu_scene_destroy(f->r->gpu_scene);
    ASSERT_EQ(
        de__gpu_scene_create(&(de__gpu_scene_desc){.device = f->dev,
                                                   .allocator = &f->alloc,
                                                   .resolver = {.mesh = fake_mesh,
                                                                .material = fake_material,
                                                                .texture_bindless = tf_texture},
                                                   .staging_bytes = 16u << 20,
                                                   /* DENG-1348: the layered card backs pack as
                                                    * layered (the finish tier), as in the game. */
                                                   .material_models = f->r->material_models,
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

/* DENG-1172, DENG-1174: the environment of Playfoil's card scene (pf_card_scene.c spawn_stage:
 * assets/finish studio.exr, intensity 2.5; assets.toml cooks it to an RGBA16F cube of 256 a face,
 * full mips). Here a procedural studio in the same format: a warm floor, grey walls, a brighter
 * ceiling and four softboxes (the key above the light's direction, an overhead box, a rim strip
 * and a window), with the SH9 irradiance projected from mip 0 as the cooker does (env_sh.c).
 * The mips are box-filtered, not GGX-prefiltered: lighting samples them the same way. */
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

static f32 tf_sat(f32 v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

/* The studio's radiance along the unit direction `d` (engine axes, Z up). */
static void tf_studio(const f32 d[3], f32 rgb[3]) {
    static const struct {
        f32 dir[3], hw, hh, radiance, tint[3];
    } k_box[4] = {
        {{-0.32f, -0.86f, 0.40f}, 0.45f, 0.30f, 14.0f, {1.0f, 0.96f, 0.90f}}, /* key */
        {{0.0f, 0.0f, 1.0f}, 0.60f, 0.60f, 5.0f, {1.0f, 1.0f, 1.0f}},          /* overhead */
        {{0.90f, 0.20f, 0.25f}, 0.10f, 0.60f, 8.0f, {0.92f, 0.96f, 1.0f}},     /* rim strip */
        {{-0.95f, 0.30f, 0.10f}, 0.50f, 0.35f, 3.0f, {1.0f, 0.90f, 0.75f}},    /* window */
    };
    const f32 z = d[2];
    const f32 base = z < 0.0f ? 0.06f + 0.06f * (1.0f + z) : 0.30f + 0.30f * z;
    rgb[0] = base;
    rgb[1] = base * 0.96f;
    rgb[2] = base * (z < 0.0f ? 0.86f : 0.92f);
    for (u32 b = 0; b < 4; ++b) {
        const de_vec3 c = de_v3_normalize(
            (de_vec3){k_box[b].dir[0], k_box[b].dir[1], k_box[b].dir[2]});
        const f32 cosang = d[0] * c.x + d[1] * c.y + d[2] * c.z;
        if (cosang <= 0.05f)
            continue;
        const de_vec3 up = fabsf(c.z) > 0.9f ? (de_vec3){1, 0, 0} : (de_vec3){0, 0, 1};
        const de_vec3 t = de_v3_normalize(de_v3_cross(up, c)), bt = de_v3_cross(c, t);
        const f32 u = (d[0] * t.x + d[1] * t.y + d[2] * t.z) / cosang;
        const f32 v = (d[0] * bt.x + d[1] * bt.y + d[2] * bt.z) / cosang;
        const f32 soft = 0.04f;
        const f32 in = tf_sat((k_box[b].hw - fabsf(u)) / soft + 0.5f) *
                       tf_sat((k_box[b].hh - fabsf(v)) / soft + 0.5f);
        for (u32 ch = 0; ch < 3; ++ch)
            rgb[ch] += in * k_box[b].radiance * k_box[b].tint[ch];
    }
}

static void tf_env(tfx *f) {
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
    /* Mip 0 of every face in f32 RGB, its SH9 projection (texel solid angles, normalised to
     * 4 pi), then each mip box-filtered from the one above. */
    const u32 n0 = TF_ENV_FACE;
    f32 *lv = (f32 *)malloc((size_t)6u * n0 * n0 * 3u * sizeof(f32));
    ASSERT_TRUE(lv != NULL);
    f64 sh[9][3] = {{0}}, wsum = 0.0;
    for (u32 k = 0; k < 6; ++k)
        for (u32 y = 0; y < n0; ++y)
            for (u32 x = 0; x < n0; ++x) {
                const f32 sc = 2.0f * ((f32)x + 0.5f) / (f32)n0 - 1.0f;
                const f32 tc = 2.0f * ((f32)y + 0.5f) / (f32)n0 - 1.0f;
                f32 d[3], basis[9];
                de_cooked_env_face_direction(k, sc, tc, d);
                const f32 len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                d[0] /= len;
                d[1] /= len;
                d[2] /= len;
                f32 *rgb = lv + (((size_t)k * n0 + y) * n0 + x) * 3u;
                tf_studio(d, rgb);
                const f32 q = 1.0f + sc * sc + tc * tc;
                const f64 w = 1.0 / ((f64)q * sqrt((f64)q));
                de_cooked_env_sh9_basis(d[0], d[1], d[2], basis);
                for (u32 i = 0; i < 9; ++i)
                    for (u32 c = 0; c < 3; ++c)
                        sh[i][c] += w * basis[i] * rgb[c];
                wsum += w;
            }
    for (u32 m = 0; m < TF_ENV_MIPS; ++m) {
        const u32 sz = TF_ENV_FACE >> m;
        if (m > 0) /* in place: texel (x, y) of mip m from (2x, 2y)... of mip m - 1 */
            for (u32 k = 0; k < 6; ++k)
                for (u32 y = 0; y < sz; ++y)
                    for (u32 x = 0; x < sz; ++x)
                        for (u32 c = 0; c < 3; ++c) {
                            const size_t ps = 2u * sz, base = (size_t)k * n0 * n0;
                            const f32 *s0 = lv + (base + (size_t)(2u * y) * ps + 2u * x) * 3u;
                            const f32 *s1 = s0 + ps * 3u;
                            lv[(base + (size_t)y * sz + x) * 3u + c] =
                                0.25f * (s0[c] + s0[3u + c] + s1[c] + s1[3u + c]);
                        }
        for (u32 k = 0; k < 6; ++k)
            for (u32 y = 0; y < sz; ++y)
                for (u32 x = 0; x < sz; ++x) {
                    const f32 *rgb = lv + ((size_t)k * n0 * n0 + (size_t)y * sz + x) * 3u;
                    u16 *t = (u16 *)(void *)(map + off[m][k] + (u64)y * pitch[m] + 8u * x);
                    t[0] = tf_half(rgb[0]);
                    t[1] = tf_half(rgb[1]);
                    t[2] = tf_half(rgb[2]);
                    t[3] = tf_half(1.0f);
                }
    }
    free(lv);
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
    /* E_k = A_l L_k (de_cooked_env.h): A_0 = pi, A_1 = 2 pi / 3, A_2 = pi / 4. */
    static const f64 k_band[9] = {3.14159265358979, 2.09439510239320, 2.09439510239320,
                                  2.09439510239320, 0.78539816339745, 0.78539816339745,
                                  0.78539816339745, 0.78539816339745, 0.78539816339745};
    const f64 norm = 4.0 * 3.14159265358979 / wsum;
    for (u32 i = 0; i < 9; ++i)
        for (u32 c = 0; c < 3; ++c)
            f->ibl.sh9[i][c] = (f32)(k_band[i] * sh[i][c] * norm);
    f->ibl.intensity = 2.5f;
}

/* ---- DENG-1174: material textures, generated in code ----------------------------------------
 * At the reference's sizes and in the formats its cooker gives them (assets.toml, compression
 * "auto": BC7 for colour; the masks "none": RGBA8; the play table's card faces are runtime RGBA8
 * sRGB textures of 381 x 533, PT_FACE_PPM 6). Full mip chains, box-filtered. BC7 blocks are
 * mode 6 (one RGBA endpoint pair, 4-bit indices) fitted to each block's bounding box: the same
 * size and fetch cost as the cooker's blocks, at a lower quality that a perf bench does not see. */
typedef void (*tf_texel_fn)(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]);

static u32 tf_hash32(u32 x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static f32 tf_noise(u32 x, u32 y, u32 seed) {
    return (f32)(tf_hash32(x * 73856093u ^ y * 19349663u ^ seed * 83492791u) & 0xffffu) /
           65535.0f;
}

static u8 tf_u8(f32 v) {
    return (u8)(tf_sat(v) * 255.0f + 0.5f);
}

static void tf_bits(u8 *b, u32 *at, u32 v, u32 n) {
    for (u32 i = 0; i < n; ++i, ++*at)
        if ((v >> i) & 1u)
            b[*at >> 3] |= (u8)(1u << (*at & 7u));
}

/* One BC7 mode 6 block of the 4 x 4 texels `px` (RGBA8). */
static void tf_bc7_block(const u8 px[16][4], u8 out[16]) {
    u32 lo[4] = {255, 255, 255, 255}, hi[4] = {0, 0, 0, 0};
    for (u32 i = 0; i < 16; ++i)
        for (u32 c = 0; c < 4; ++c) {
            lo[c] = px[i][c] < lo[c] ? px[i][c] : lo[c];
            hi[c] = px[i][c] > hi[c] ? px[i][c] : hi[c];
        }
    /* Endpoints: 7 bits a channel plus a p-bit (0 for lo, 1 for hi). */
    u32 e0[4], e1[4], p0 = 0u, p1 = 1u;
    f32 axis[4], len2 = 0.0f;
    for (u32 c = 0; c < 4; ++c) {
        e0[c] = lo[c] >> 1;
        e1[c] = hi[c] >> 1;
        axis[c] = (f32)(((e1[c] << 1) | p1) - ((e0[c] << 1) | p0));
        len2 += axis[c] * axis[c];
    }
    u32 idx[16];
    for (u32 i = 0; i < 16; ++i) {
        f32 t = 0.0f;
        for (u32 c = 0; c < 4; ++c)
            t += ((f32)px[i][c] - (f32)((e0[c] << 1) | p0)) * axis[c];
        t = len2 > 0.0f ? t / len2 : 0.0f;
        idx[i] = (u32)(tf_sat(t) * 15.0f + 0.5f);
    }
    if (idx[0] & 8u) { /* the anchor index's top bit is implicit 0: swap the endpoints */
        for (u32 c = 0; c < 4; ++c) {
            const u32 t = e0[c];
            e0[c] = e1[c];
            e1[c] = t;
        }
        p0 = 1u;
        p1 = 0u;
        for (u32 i = 0; i < 16; ++i)
            idx[i] = 15u - idx[i];
    }
    memset(out, 0, 16);
    u32 at = 0;
    tf_bits(out, &at, 1u << 6, 7); /* mode 6 */
    for (u32 c = 0; c < 4; ++c) {
        tf_bits(out, &at, e0[c], 7);
        tf_bits(out, &at, e1[c], 7);
    }
    tf_bits(out, &at, p0, 1);
    tf_bits(out, &at, p1, 1);
    tf_bits(out, &at, idx[0], 3);
    for (u32 i = 1; i < 16; ++i)
        tf_bits(out, &at, idx[i], 4);
}

/* A texture of `w` x `h` in `fmt` (RGBA8 or BC7, UNORM or sRGB) with its full mip chain, texels
 * from `fn`; returns its de_texture id for tf_texture (1-based). */
static u32 tf_tex(tfx *f, const char *name, u32 w, u32 h, de_gpu_format fmt, tf_texel_fn fn,
                  u32 seed) {
    ASSERT_TRUE(f->tex_count < TF_TEX_MAX);
    const bool bc = fmt == DE_FMT_BC7_SRGB || fmt == DE_FMT_BC7_UNORM;
    u32 mips = 1;
    while (((w > h ? w : h) >> mips) != 0u)
        ++mips;
    u64 off[DE_GPU_MAX_MIPS], total = 0;
    u32 pitch[DE_GPU_MAX_MIPS];
    for (u32 m = 0; m < mips; ++m) {
        const u32 mw = w >> m ? w >> m : 1u, mh = h >> m ? h >> m : 1u;
        const u32 rows = bc ? (mh + 3u) / 4u : mh;
        pitch[m] = (u32)align_up(bc ? (u64)((mw + 3u) / 4u) * 16u : (u64)mw * 4u, 256u);
        off[m] = total;
        total = align_up(total + (u64)pitch[m] * rows, 512u);
    }
    const de_gpu_texture tex = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = fmt,
                                       .width = w,
                                       .height = h,
                                       .mip_count = mips,
                                       .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST,
                                       .name = name});
    ASSERT_TRUE(DE_HANDLE_VALID(tex));
    const de_gpu_buffer up = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = total,
                                      .usage = DE_USAGE_COPY_SRC,
                                      .memory = DE_MEM_UPLOAD,
                                      .name = "bench texture upload"});
    ASSERT_TRUE(DE_HANDLE_VALID(up));
    u8 *map = (u8 *)de_gpu_buffer_map(f->dev, up);
    ASSERT_TRUE(map != NULL);
    u8 *lv = (u8 *)malloc((size_t)w * h * 4u);
    ASSERT_TRUE(lv != NULL);
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x)
            fn(x, y, w, h, seed, lv + ((size_t)y * w + x) * 4u);
    u32 mw = w, mh = h;
    for (u32 m = 0; m < mips; ++m) {
        if (m > 0) { /* in place, 2 x 2 box (edge texels repeat on odd sizes) */
            const u32 pw = mw, ph = mh;
            mw = pw > 1u ? pw / 2u : 1u;
            mh = ph > 1u ? ph / 2u : 1u;
            for (u32 y = 0; y < mh; ++y)
                for (u32 x = 0; x < mw; ++x)
                    for (u32 c = 0; c < 4; ++c) {
                        const u32 x0 = 2u * x < pw ? 2u * x : pw - 1u;
                        const u32 x1 = x0 + 1u < pw ? x0 + 1u : x0;
                        const u32 y0 = 2u * y < ph ? 2u * y : ph - 1u;
                        const u32 y1 = y0 + 1u < ph ? y0 + 1u : y0;
                        const u32 s = lv[((size_t)y0 * pw + x0) * 4u + c] +
                                      lv[((size_t)y0 * pw + x1) * 4u + c] +
                                      lv[((size_t)y1 * pw + x0) * 4u + c] +
                                      lv[((size_t)y1 * pw + x1) * 4u + c];
                        lv[((size_t)y * mw + x) * 4u + c] = (u8)((s + 2u) / 4u);
                    }
        }
        u8 *dst = map + off[m];
        if (!bc) {
            for (u32 y = 0; y < mh; ++y)
                memcpy(dst + (u64)y * pitch[m], lv + (size_t)y * mw * 4u, (size_t)mw * 4u);
            continue;
        }
        for (u32 by = 0; by < (mh + 3u) / 4u; ++by)
            for (u32 bx = 0; bx < (mw + 3u) / 4u; ++bx) {
                u8 px[16][4];
                for (u32 i = 0; i < 16; ++i) {
                    u32 x = 4u * bx + (i & 3u), y = 4u * by + (i >> 2);
                    x = x < mw ? x : mw - 1u;
                    y = y < mh ? y : mh - 1u;
                    memcpy(px[i], lv + ((size_t)y * mw + x) * 4u, 4);
                }
                tf_bc7_block((const u8(*)[4])px, dst + (u64)by * pitch[m] + 16u * bx);
            }
    }
    free(lv);
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench texture upload");
    de_gpu_barrier b = {.texture = tex, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST};
    de_gpu_cmd_barriers(cmd, &b, 1);
    for (u32 m = 0; m < mips; ++m)
        de_gpu_cmd_copy_buffer_to_texture(cmd, tex, m, 0, up, off[m], pitch[m]);
    b.before = DE_ACCESS_COPY_DST;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &b, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    de_gpu_buffer_destroy(f->dev, up);
    f->tex[f->tex_count] = tex;
    g_tf_bindless[f->tex_count] = de_gpu_texture_bindless(f->dev, tex, 0, false);
    ASSERT_TRUE(g_tf_bindless[f->tex_count] != DE_GPU_BINDLESS_INVALID);
    g_tf_tex_count = ++f->tex_count;
    return f->tex_count;
}

/* felt.png (256 x 256): a light, fibrous grey that the felt's dark green base colour tints. */
static void tf_texel_felt(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    (void)w;
    (void)h;
    const f32 fibre = 0.5f * tf_noise(x, y, seed) + 0.5f * tf_noise(x / 3u, y, seed + 1u);
    const f32 v = 0.78f + 0.22f * fibre;
    out[0] = tf_u8(v * 0.97f);
    out[1] = tf_u8(v);
    out[2] = tf_u8(v * 0.98f);
    out[3] = 255;
}

/* wood.png (512 x 256): warm brown grain along x (the base colour is white). */
static void tf_texel_wood(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    (void)h;
    const f32 u = (f32)x / (f32)w, v = (f32)y;
    const f32 ring = 0.5f + 0.5f * sinf(v * 0.21f + 6.0f * sinf(u * 9.0f) +
                                        2.0f * tf_noise(x / 16u, y / 4u, seed));
    const f32 grain = 0.85f + 0.15f * tf_noise(x, y / 2u, seed + 7u);
    const f32 g = (0.70f + 0.30f * ring) * grain;
    out[0] = tf_u8(0.60f * g);
    out[1] = tf_u8(0.41f * g);
    out[2] = tf_u8(0.25f * g);
    out[3] = 255;
}

/* A play-table card face (381 x 533, RGBA8 sRGB): white paper, a printed frame, corner indices
 * and a coloured art panel; `seed` picks the card. */
static void tf_texel_face(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    const f32 u = ((f32)x + 0.5f) / (f32)w, v = ((f32)y + 0.5f) / (f32)h;
    f32 r = 0.95f, g = 0.94f, b = 0.91f;
    const bool frame = (u > 0.06f && u < 0.94f && v > 0.05f && v < 0.95f) &&
                       !(u > 0.075f && u < 0.925f && v > 0.065f && v < 0.935f);
    const bool art = u > 0.16f && u < 0.84f && v > 0.2f && v < 0.8f;
    const bool index = (u < 0.15f && v < 0.16f) || (u > 0.85f && v > 0.84f);
    const f32 hue = (f32)(tf_hash32(seed) & 0xffu) / 255.0f;
    if (frame) {
        r = 0.25f, g = 0.2f, b = 0.12f;
    } else if (art) {
        const f32 s = 0.5f + 0.5f * sinf(10.0f * u + 7.0f * v + 6.28f * hue);
        r = 0.3f + 0.6f * hue * s;
        g = 0.25f + 0.5f * (1.0f - hue) * s;
        b = 0.35f + 0.4f * s;
    } else if (index && tf_noise(x / 6u, y / 6u, seed) > 0.45f) {
        r = seed & 1u ? 0.75f : 0.08f, g = 0.06f, b = 0.08f;
    }
    out[0] = tf_u8(r);
    out[1] = tf_u8(g);
    out[2] = tf_u8(b);
    out[3] = 255;
}

/* card_back.png (1536 x 2144, BC7 sRGB): a deep red lattice in a white border. */
static f32 tf_lattice(u32 x, u32 y, u32 w, u32 h) {
    const f32 u = (f32)x / (f32)w * 24.0f, v = (f32)y / (f32)h * 33.0f;
    const f32 a = fabsf(fmodf(u + v, 2.0f) - 1.0f), c = fabsf(fmodf(u - v + 66.0f, 2.0f) - 1.0f);
    return tf_sat(1.0f - 12.0f * (a < c ? a : c));
}

static bool tf_back_border(u32 x, u32 y, u32 w, u32 h) {
    const u32 m = w / 18u;
    return x < m || y < m || x >= w - m || y >= h - m;
}

static void tf_texel_back(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    const f32 n = 0.9f + 0.1f * tf_noise(x / 2u, y / 2u, seed);
    if (tf_back_border(x, y, w, h)) {
        out[0] = out[1] = out[2] = tf_u8(0.93f * n);
    } else {
        const f32 l = tf_lattice(x, y, w, h);
        out[0] = tf_u8((0.45f + 0.35f * l) * n);
        out[1] = tf_u8((0.07f + 0.25f * l) * n);
        out[2] = tf_u8((0.11f + 0.2f * l) * n);
    }
    out[3] = 255;
}

/* card_back_mask.png (1536 x 2144, RGBA8 UNORM): R the glossy field (the lattice's red cells),
 * G the gold (the lattice lines and an oval emblem), as the "glossy" and "metallic" layers. */
static void tf_texel_back_mask(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    (void)seed;
    const f32 du = ((f32)x / (f32)w - 0.5f) * 2.0f, dv = ((f32)y / (f32)h - 0.5f) * 2.0f;
    const f32 oval = du * du / 0.25f + dv * dv / 0.12f;
    const bool border = tf_back_border(x, y, w, h);
    const f32 l = border ? 0.0f : tf_lattice(x, y, w, h);
    const f32 gold = oval < 1.0f && oval > 0.8f ? 1.0f : l;
    out[0] = border ? 0u : tf_u8(1.0f - gold);
    out[1] = tf_u8(gold);
    out[2] = 0;
    out[3] = 255;
}

/* A plane instance of `mesh` scaled to `sx` x `sy` (non-uniform) at `p`. */
static de_affine tf_box(de_vec3 p, f32 sx, f32 sy) {
    return de_affine_from_trs(p, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                              (de_vec3){sx, sy, 1.0f});
}

/* DENG-1172: Playfoil's 3D play table (playfoil_play_table_sample_3d, Playfoil ac03f20:
 * src/play/pf_play_table.c, src/finish/pf_card_scene.c and the assets/table and assets/finish
 * materials), mid-game with 4 seats. The materials carry the parameters of the reference and,
 * DENG-1174, textures of its sizes and formats (tf_tex):
 *   - felt: base (0.0044, 0.0436, 0.0272) x felt texture, roughness 0.92, sheen (0.10, 0.22,
 *     0.18) at 0.6,
 *   - wood rim: white x wood texture, roughness 0.55, clear coat 0.7 at 0.18,
 *   - card faces: white x face texture (3 cards), roughness 0.5, clear coat 0.35 at 0.25 (the
 *     play table's printed card),
 *   - card backs: white x back art, the "layered" model with the back mask: glossy (multiply)
 *     then metallic (mix) regions,
 *   - the room's floor under the table: (0.016, 0.013, 0.011), roughness 0.95.
 * Each card is two-sided, as the game's: the hidden side is a flipped quad just below. Every
 * mesh casts shadows; one shadow-casting key light (intensity 3, source radius 0.035) and
 * the studio environment (tf_env). The camera looks down at the table from a seat. */
/* DENG-1218: BENCH_CARD_FINISHES=1 (tf_scene). */
static bool tf_card_finishes(void) {
    const char *on = getenv("BENCH_CARD_FINISHES");
    return on != NULL && strcmp(on, "1") == 0;
}

/* DENG-1372: BENCH_CONTACT_SHADOWS=1 (tf_scene). */
static bool tf_contact_shadows(void) {
    const char *on = getenv("BENCH_CONTACT_SHADOWS");
    return on != NULL && strcmp(on, "1") == 0;
}

static void tf_scene(tfx *f) {
    const u32 cards_n = g_tfb.cards;
    /* DENG-1372: BENCH_CONTACT_SHADOWS=1 puts Playfoil's contact shadow under each card
     * (pf_table_light.c, playfoil/table/shadow): a blended quad 12% larger than the card, a lit
     * Standard material that is black with specular 0 and metallic 0, alpha 0.35, casting no
     * shadow. Off by default, so the other benches keep their instances. */
    const bool contacts = tf_contact_shadows();
    const u32 contact0 = 3u + 2u * cards_n + g_tfb.chips;
    world_init(&f->scene, contact0 + (contacts ? cards_n : 0u));
    f->scene_live = true;
    const u32 plane = tf_mesh_plane(f, 4, 4, 0.25f); /* 1 m x 1 m, scaled per instance */
    const u32 card = tf_mesh_plane(f, 1, 1, 0.09f);
    ASSERT_EQ(tf_tex(f, "felt", 256, 256, DE_FMT_BC7_SRGB, tf_texel_felt, 1u), TF_TEX_FELT);
    ASSERT_EQ(tf_tex(f, "wood", 512, 256, DE_FMT_BC7_SRGB, tf_texel_wood, 2u), TF_TEX_WOOD);
    for (u32 i = 0; i < 3u; ++i)
        ASSERT_EQ(tf_tex(f, "card face", 381, 533, DE_FMT_RGBA8_SRGB, tf_texel_face, 3u + i),
                  TF_TEX_FACE0 + i);
    ASSERT_EQ(tf_tex(f, "card back", 1536, 2144, DE_FMT_BC7_SRGB, tf_texel_back, 6u),
              TF_TEX_BACK);
    ASSERT_EQ(tf_tex(f, "card back mask", 1536, 2144, DE_FMT_RGBA8_UNORM, tf_texel_back_mask, 7u),
              TF_TEX_BACK_MASK);
    const u32 felt = material_add(0.0f, 0.92f, 0.0f, 0.5f);
    g_mat[felt - 1].textures[DE_COOKED_TEX_BASE_COLOR].id = TF_TEX_FELT;
    de_standard_material *m = &g_mat[felt - 1].standard;
    m->base_color = (de_vec4){0.004401f, 0.043599f, 0.027212f, 1.0f};
    m->sheen_color = (de_vec3){0.10f, 0.22f, 0.18f};
    m->sheen_roughness = 0.6f;
    const u32 wood = material_add(0.0f, 0.55f, 0.0f, 0.5f);
    m = &g_mat[wood - 1].standard;
    m->base_color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
    g_mat[wood - 1].textures[DE_COOKED_TEX_BASE_COLOR].id = TF_TEX_WOOD;
    m->clearcoat = 0.7f;
    m->clearcoat_roughness = 0.18f;
    const u32 floor_m = material_add(0.0f, 0.95f, 0.0f, 0.5f);
    g_mat[floor_m - 1].standard.base_color = (de_vec4){0.016f, 0.013f, 0.011f, 1.0f};
    u32 face[3];
    for (u32 i = 0; i < 3u; ++i) {
        face[i] = material_add(1.0f, 0.5f, 0.0f, 0.5f);
        m = &g_mat[face[i] - 1].standard;
        m->clearcoat = 0.35f;
        m->clearcoat_roughness = 0.25f;
        g_mat[face[i] - 1].textures[DE_COOKED_TEX_BASE_COLOR].id = TF_TEX_FACE0 + i;
    }
    /* DENG-1218: BENCH_CARD_FINISHES=1: the three face materials become the glossy, matte and
     * holo finishes and a fourth (after the back, so the default ids stay) the metallic one;
     * the face-up faces take them round robin. The Playfoil finish presets as Standard
     * parameters: glossy a hard clear coat, matte rough with no coat, holo an iridescent film
     * under a coat, metallic a brushed (anisotropic) metal under a coat. Each keeps a face
     * texture. The game's exact preset values are not modelled. */
    const bool finishes = tf_card_finishes();
    if (finishes) {
        m = &g_mat[face[0] - 1].standard; /* glossy */
        m->roughness = 0.15f;
        m->clearcoat = 1.0f;
        m->clearcoat_roughness = 0.04f;
        m = &g_mat[face[1] - 1].standard; /* matte */
        m->roughness = 0.85f;
        m->clearcoat = 0.0f;
        m->clearcoat_roughness = 0.0f;
        m = &g_mat[face[2] - 1].standard; /* holo */
        m->roughness = 0.25f;
        m->clearcoat = 0.6f;
        m->clearcoat_roughness = 0.05f;
        m->iridescence = 1.0f;
        m->iridescence_ior = 1.8f;
        m->iridescence_thickness_min = 250.0f;
        m->iridescence_thickness_max = 600.0f;
    }
    const u32 back = material_add(1.0f, 0.5f, 0.0f, 0.5f);
    {
        de_render_material *rm = &g_mat[back - 1];
        rm->standard.base_color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
        rm->textures[DE_COOKED_TEX_BASE_COLOR].id = TF_TEX_BACK;
        rm->textures[DE_COOKED_TEX_LAYER_MASK].id = TF_TEX_BACK_MASK;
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
    u32 finish[4] = {face[0], face[1], face[2], 0u};
    if (finishes) {
        finish[3] = material_add(1.0f, 0.3f, 1.0f, 0.5f); /* metallic */
        m = &g_mat[finish[3] - 1].standard;
        m->base_color = (de_vec4){0.95f, 0.93f, 0.88f, 1.0f};
        m->clearcoat = 0.5f;
        m->clearcoat_roughness = 0.05f;
        m->anisotropy = 0.6f;
        m->anisotropy_rotation = 0.0f;
        g_mat[finish[3] - 1].textures[DE_COOKED_TEX_BASE_COLOR].id = TF_TEX_FACE0;
    }
    u32 contact_m = 0;
    if (contacts) {
        contact_m = material_add(0.0f, 1.0f, 0.0f, 0.0f);
        g_mat[contact_m - 1].standard.base_color.w = 0.35f;
        g_mat[contact_m - 1].alpha_mode = DE_COOKED_ALPHA_BLEND;
        g_mat[contact_m - 1].standard.alpha_mode = DE_COOKED_ALPHA_BLEND;
    }
    world_set(&f->scene, 0, plane, tf_box((de_vec3){0, 0.4f, -0.75f}, 60.0f, 60.0f), floor_m);
    world_set(&f->scene, 1, plane, tf_box((de_vec3){0, 0.05f, -0.004f}, 2.9f, 1.9f), wood);
    world_set(&f->scene, 2, plane, tf_box((de_vec3){0, 0.05f, 0.0f}, 2.6f, 1.6f), felt);
    for (u32 i = 0; i < cards_n; ++i) {
        const u32 seat = i % (TF_SEATS + 1u), k = i / (TF_SEATS + 1u);
        const f32 ang = (f32)seat * 1.5707963f;
        f32 x = -0.45f + 0.09f * (f32)(k % 10u), y = -0.55f - 0.14f * (f32)(k / 10u);
        if (seat == TF_SEATS) { /* the centre: community, deck and muck */
            x = -0.2f + 0.1f * (f32)(k % 5u);
            y = -0.1f + 0.14f * (f32)(k / 5u);
        }
        const f32 c = cosf(ang), sn = sinf(ang);
        const de_vec3 at = {c * x - sn * y, sn * x + c * y, 0.002f + 0.0005f * (f32)k};
        const de_quat yaw = de_quat_axis_angle((de_vec3){0, 0, 1}, ang);
        const de_affine xf = de_affine_from_trs(at, yaw, (de_vec3){1, 1, 1});
        /* The hidden side: the same card turned over, just below. */
        const de_affine under = de_affine_from_trs(
            (de_vec3){at.x, at.y, at.z - 0.0003f},
            de_quat_mul(yaw, de_quat_axis_angle((de_vec3){1, 0, 0}, 3.14159265f)),
            (de_vec3){1, 1, 1});
        /* Face up: your hand (seat 0) and the community row; the rest show their backs. */
        const bool up = seat == 0u || (seat == TF_SEATS && k < 5u);
        const u32 fm = finishes ? finish[i % 4u] : face[i % 3u];
        world_set(&f->scene, 3u + 2u * i, card, xf, up ? fm : back);
        world_set(&f->scene, 4u + 2u * i, card, under, up ? back : fm);
        if (contacts)
            world_set(&f->scene, contact0 + i, card,
                      de_affine_from_trs((de_vec3){at.x, at.y, 0.001f}, yaw,
                                         (de_vec3){1.12f, 1.12f, 1}),
                      contact_m);
    }
    /* DENG-1316: chips, small flat squares in stacks by the centre pile (the report's card table;
     * none in the other benches, so their meshes, materials and ids are unchanged). */
    if (g_tfb.chips > 0u) {
        const u32 chip = tf_mesh_plane(f, 1, 1, 0.012f);
        const u32 chip_m = material_add(0.0f, 0.35f, 0.0f, 0.5f);
        m = &g_mat[chip_m - 1].standard;
        m->base_color = (de_vec4){0.55f, 0.04f, 0.04f, 1.0f};
        m->clearcoat = 0.6f;
        m->clearcoat_roughness = 0.1f;
        for (u32 j = 0; j < g_tfb.chips; ++j) {
            const u32 stack = j / 6u, level = j % 6u;
            const de_vec3 at = {0.45f + 0.06f * (f32)stack, -0.25f, 0.003f + 0.002f * (f32)level};
            world_set(&f->scene, 3u + 2u * cards_n + j, chip,
                      de_affine_from_trs(at, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                         (de_vec3){1, 1, 1}),
                      chip_m);
        }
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
    /* DENG-1276: BENCH_BASELINE extra point lights (Playfoil has 4 lights), no shadows. */
    for (u32 l = 0; l < g_tfb.extra_lights; ++l) {
        const DeLight pt = {.kind = DE_LIGHT_POINT,
                            .color = {1.0f, 0.9f, 0.8f},
                            .intensity = 400.0f,
                            .range = 3.0f,
                            .source_radius = 0.05f};
        const f32 a = 1.5707963f * (f32)l;
        world_light(&f->scene, 1u + l, &pt,
                    trs((de_vec3){1.2f * cosf(a), 1.0f * sinf(a), 0.8f}, (de_vec3){0, 0, 1}, 0, 1));
    }
    /* DENG-1373: BENCH_FILL_LIGHTS, the unshadowed fill directionals of Playfoil's table rig
     * (pf_card_scene.c), at most 2. */
    static const de_vec3 fill_dir[2] = {{-0.55f, 0.62f, 0.56f}, {0.10f, 0.38f, -0.92f}};
    static const de_vec3 fill_rgb[2] = {{0.72f, 0.82f, 1.0f}, {1.0f, 0.93f, 0.84f}};
    static const f32 fill_lux[2] = {1.2f, 1.4f};
    for (u32 l = 0; l < g_tfb.fill_lights && l < 2u; ++l) {
        const DeLight fill = {.kind = DE_LIGHT_DIRECTIONAL,
                              .color = {fill_rgb[l].x, fill_rgb[l].y, fill_rgb[l].z},
                              .intensity = fill_lux[l]};
        /* Playfoil's Y is up; this scene's Z is up. A light shines along its transform's -Z. */
        const de_vec3 d = de_v3_normalize((de_vec3){fill_dir[l].x, -fill_dir[l].z, -fill_dir[l].y});
        world_light(&f->scene, 1u + g_tfb.extra_lights + l, &fill,
                    trs((de_vec3){0}, de_v3_normalize((de_vec3){d.y, -d.x, 0.0f}), acosf(-d.z), 1));
    }
    for (u32 i = 0; i < f->scene.f.instances.count; ++i)
        if (!contacts || i < contact0)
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

/* ---- DENG-1178: stand-ins for the game's UI passes -------------------------------------------
 * The reference draws its HUD (seat plaques, chip counts, buttons, card thumbnails and text) with
 * the retained UI and screen text after the engine's UI composite: 4 passes the bench lacked
 * (97 against 93). tf_ui adds 4 of the same kind at DE_HOOK_UI with the engine's "ui" pipeline:
 * an atlas page upload (as text.atlas_dirty), the panels (rounded, bordered rects), the images
 * (card thumbnails) and the text (MTSDF glyphs with a shadow, as the game's labels). Their
 * content is a plausible HUD, not the game's exact layout. */
#define TF_UI_PANELS 17u
#define TF_UI_IMAGES 17u
#define TF_UI_GLYPHS 460u
#define TF_UI_PAGE   128u

typedef struct tf_ui_quad {
    de_vec4 rect, uv, color, border, params, outline, shadow, shadow_offset;
    u32 texture, sampler, kind, flags;
} tf_ui_quad;
_Static_assert(sizeof(tf_ui_quad) == 144, "the ui shader's stride (de_ui_gpu_quad)");

typedef struct tf_ui_push {
    u32 data, first;
    f32 width, height, white;
} tf_ui_push;

/* A 512 x 512 glyph atlas of 32 px cells: one signed-distance ring or bar per cell, the same
 * value in R, G and B (an MTSDF whose median is the distance), range 4 px. */
static void tf_texel_atlas(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    (void)w;
    (void)h;
    const u32 id = (x / 32u) + (y / 32u) * 16u + seed;
    const f32 px = (f32)(x % 32u) - 15.5f, py = (f32)(y % 32u) - 15.5f;
    const f32 r = 6.0f + (f32)(tf_hash32(id) % 6u);
    f32 d = 2.0f - fabsf(sqrtf(px * px + py * py) - r);
    if (tf_hash32(id) & 0x100u) /* a vertical bar instead */
        d = 2.5f - fabsf(px);
    const u8 v = tf_u8(0.5f + d / 8.0f);
    out[0] = out[1] = out[2] = v;
    out[3] = v;
}

static void tf_texel_page(u32 x, u32 y, u32 w, u32 h, u32 seed, u8 out[4]) {
    tf_texel_atlas(x, y, w, h, seed + 7u, out);
}

static void tf_ui_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const struct tf_ui_draw *d = user;
    tfx *f = d->f;
    de_gpu_attachment color = {
        .texture = de_rg_texture(pass, f->ui_color), .clear = false, .store = true};
    de_gpu_cmd_begin_render(cmd, &color, 1, NULL);
    de_gpu_cmd_set_pipeline(cmd, f->ui_pipe);
    de_gpu_cmd_viewport(cmd, 0, 0, (f32)f->ui_w, (f32)f->ui_h);
    de_gpu_cmd_scissor(cmd, 0, 0, f->ui_w, f->ui_h);
    tf_ui_push push = {.data = de_gpu_buffer_bindless(f->dev, f->ui_quads),
                       .first = d->first,
                       .width = (f32)f->ui_w,
                       .height = (f32)f->ui_h,
                       .white = 1.0f};
    de_gpu_cmd_push_constants(cmd, &push, sizeof push);
    de_gpu_cmd_draw(cmd, 6, d->count, 0, 0);
    de_gpu_cmd_end_render(cmd);
}

static void tf_ui_upload(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    tfx *f = user;
    (void)pass;
    de_gpu_cmd_copy_buffer_to_texture(cmd, f->tex[f->ui_page - 1u], 0, 0, f->ui_page_up, 0,
                                      f->ui_page_pitch);
}

static void tf_ui_hook(de_rg *g, de_view v, void *user) {
    tfx *f = user;
    de_render_hook_info info;
    if (!de_view_hook_info(f->r, v, &info) || info.color_format != DE_FMT_RGBA16_FLOAT ||
        !info.width || !info.height)
        return;
    f->ui_w = info.width;
    f->ui_h = info.height;
    f->ui_color = de_view_color(f->r, v);
    const de_rg_resource quads = de_rg_import_buffer(g, f->ui_quads, DE_ACCESS_SHADER_READ);
    f->ui_up_res = de_rg_import_buffer(g, f->ui_page_up, DE_ACCESS_COPY_SRC);
    f->ui_page_res = de_rg_import_texture(g, f->tex[f->ui_page - 1u], DE_ACCESS_SHADER_READ);
    de_rg_pass *up = de_rg_add_pass(g, "bench.ui.atlas_upload", DE_QUEUE_GRAPHICS, tf_ui_upload, f);
    if (up != NULL) {
        de_rg_read(up, f->ui_up_res, DE_ACCESS_COPY_SRC);
        de_rg_write(up, f->ui_page_res, DE_ACCESS_COPY_DST);
        de_rg_export(g, f->ui_page_res, DE_ACCESS_SHADER_READ);
    }
    static const char *const k_name[3] = {"bench.ui.panels", "bench.ui.images", "bench.ui.text"};
    for (u32 i = 0; i < 3; ++i) {
        de_rg_pass *p =
            de_rg_add_pass(g, k_name[i], DE_QUEUE_GRAPHICS, tf_ui_execute, &f->ui_draw[i]);
        if (p == NULL)
            continue;
        de_rg_read(p, f->ui_color, DE_ACCESS_RENDER_TARGET);
        de_rg_write(p, f->ui_color, DE_ACCESS_RENDER_TARGET);
        de_rg_read(p, quads, DE_ACCESS_SHADER_READ);
        if (i == 2u)
            de_rg_read(p, f->ui_page_res, DE_ACCESS_SHADER_READ);
    }
}

/* The UI's pipeline, textures and quads; `faces` the first card face's texture id, `back` and
 * `felt` the back's and the felt's. Then the hook (removed by the test's end). */
static void tf_ui(tfx *f, u32 faces, u32 back, u32 felt) {
    ASSERT_EQ(de_render_builtin_graphics_pipeline(
                  f->r, "ui", 0, "vs_main", "ps_main",
                  &(de_gpu_pipeline_desc){.kind = DE_PIPE_GRAPHICS,
                                          .color_count = 1,
                                          .color_formats = {DE_FMT_RGBA16_FLOAT},
                                          .blend = {DE_BLEND_PREMUL},
                                          .cull = DE_CULL_NONE,
                                          .name = "bench UI quads"},
                  &f->ui_pipe),
              DE_OK);
    f->ui_linear = de_gpu_sampler_create(f->dev, &(de_gpu_sampler_desc){.min = DE_FILTER_LINEAR,
                                                                        .mag = DE_FILTER_LINEAR,
                                                                        .mip = DE_FILTER_NEAREST,
                                                                        .u = DE_ADDR_CLAMP,
                                                                        .v = DE_ADDR_CLAMP,
                                                                        .w = DE_ADDR_CLAMP});
    ASSERT_TRUE(DE_HANDLE_VALID(f->ui_linear));
    const u32 sampler = de_gpu_sampler_bindless(f->dev, f->ui_linear);
    const u32 atlas = tf_tex(f, "bench UI glyph atlas", 512, 512, DE_FMT_RGBA8_UNORM,
                             tf_texel_atlas, 1u);
    f->ui_page = tf_tex(f, "bench UI glyph page", TF_UI_PAGE, TF_UI_PAGE, DE_FMT_RGBA8_UNORM,
                        tf_texel_page, 2u);
    /* The page's dirty upload, the same texels every frame. */
    f->ui_page_pitch = TF_UI_PAGE * 4u;
    f->ui_page_up = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)f->ui_page_pitch * TF_UI_PAGE,
                                      .usage = DE_USAGE_COPY_SRC,
                                      .memory = DE_MEM_UPLOAD,
                                      .name = "bench UI page upload"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->ui_page_up));
    u8 *pm = (u8 *)de_gpu_buffer_map(f->dev, f->ui_page_up);
    ASSERT_TRUE(pm != NULL);
    for (u32 y = 0; y < TF_UI_PAGE; ++y)
        for (u32 x = 0; x < TF_UI_PAGE; ++x)
            tf_texel_page(x, y, TF_UI_PAGE, TF_UI_PAGE, 2u,
                          pm + (u64)y * f->ui_page_pitch + 4u * x);
    const u32 total = TF_UI_PANELS + TF_UI_IMAGES + TF_UI_GLYPHS;
    f->ui_quads = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)total * sizeof(tf_ui_quad),
                                      .usage = DE_USAGE_STORAGE,
                                      .memory = DE_MEM_UPLOAD,
                                      .name = "bench UI quads"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->ui_quads));
    tf_ui_quad *q = (tf_ui_quad *)de_gpu_buffer_map(f->dev, f->ui_quads);
    ASSERT_TRUE(q != NULL);
    memset(q, 0, (size_t)total * sizeof *q);
    /* Panels: a top bar, 4 seat plaques, 4 chip counters, the pot, 6 buttons and a log. */
    static const f32 k_panel[TF_UI_PANELS][4] = {
        {0, 0, 1280, 44},     {40, 600, 260, 120},  {40, 260, 220, 96},   {530, 60, 220, 96},
        {1020, 260, 220, 96}, {310, 660, 90, 32},   {270, 300, 80, 28},   {760, 100, 80, 28},
        {930, 300, 80, 28},   {575, 330, 130, 36},  {860, 700, 120, 44},  {990, 700, 120, 44},
        {1120, 700, 120, 44}, {860, 650, 380, 40},  {12, 56, 200, 180},   {1180, 6, 32, 32},
        {1230, 6, 32, 32}};
    tf_ui_quad *o = q;
    for (u32 i = 0; i < TF_UI_PANELS; ++i, ++o) {
        o->rect = (de_vec4){k_panel[i][0], k_panel[i][1], k_panel[i][2], k_panel[i][3]};
        o->color = (de_vec4){0.02f, 0.03f, 0.04f, 0.72f};
        o->border = (de_vec4){0.75f, 0.62f, 0.3f, 1.0f};
        o->params = (de_vec4){i == 0u ? 0.0f : 8.0f, 1.5f, 0.0f, 0.0f};
        o->kind = 0u;
    }
    /* Images: the hand's 5 cards, the 5 community thumbnails, 4 backs, 2 felt swatches and
     * the deck. */
    for (u32 i = 0; i < TF_UI_IMAGES; ++i, ++o) {
        const u32 tex = i < 10u ? faces + i % 3u : (i < 14u || i == 16u ? back : felt);
        const f32 x = 60.0f + 44.0f * (f32)(i % 12u), y = i < 12u ? 610.0f : 270.0f;
        o->rect = (de_vec4){i >= 12u ? 270.0f + 190.0f * (f32)(i - 12u) : x, y, 38.0f, 53.0f};
        o->uv = (de_vec4){0.0f, 0.0f, 1.0f, 1.0f};
        o->color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
        o->texture = g_tf_bindless[tex - 1u];
        o->sampler = sampler;
        o->kind = 1u;
    }
    /* Text: labels across the panels, 10 x 16 px glyphs with a drop shadow; one in eight from
     * the dirty page. */
    for (u32 i = 0; i < TF_UI_GLYPHS; ++i, ++o) {
        const f32 *pnl = k_panel[i % TF_UI_PANELS];
        const u32 k = i / TF_UI_PANELS;
        const u32 cell = tf_hash32(i) % 256u;
        const bool page = (i & 7u) == 7u;
        o->rect = (de_vec4){pnl[0] + 6.0f + 10.0f * (f32)(k % 24u),
                            pnl[1] + 4.0f + 18.0f * (f32)(k / 24u), 10.0f, 16.0f};
        const f32 cw = page ? 32.0f / (f32)TF_UI_PAGE : 1.0f / 16.0f;
        const u32 cells = page ? TF_UI_PAGE / 32u : 16u;
        o->uv = (de_vec4){(f32)(cell % cells) * cw, (f32)((cell / cells) % cells) * cw,
                          (f32)(cell % cells) * cw + cw, (f32)((cell / cells) % cells) * cw + cw};
        o->color = (de_vec4){0.95f, 0.93f, 0.88f, 1.0f};
        o->params = (de_vec4){0.0f, 0.0f, 4.0f, 0.0f};
        o->shadow = (de_vec4){0.0f, 0.0f, 0.0f, 0.5f};
        o->shadow_offset = (de_vec4){1.0f, 1.0f, 0.0f, 0.0f};
        o->texture = g_tf_bindless[(page ? f->ui_page : atlas) - 1u];
        o->sampler = sampler;
        o->kind = 2u;
    }
    f->ui_draw[0] = (struct tf_ui_draw){f, 0u, TF_UI_PANELS};
    f->ui_draw[1] = (struct tf_ui_draw){f, TF_UI_PANELS, TF_UI_IMAGES};
    f->ui_draw[2] = (struct tf_ui_draw){f, TF_UI_PANELS + TF_UI_IMAGES, TF_UI_GLYPHS};
    de_render_add_hook(f->r, DE_HOOK_UI, tf_ui_hook, f);
}

static void tf_frame(tfx *f) {
    world_begin(&f->scene);
    /* DENG-1316: the instances a workload moved (tf_move) are the only dirty ones. */
    if (f->scene.f.dirty_instance_count == 0u) /* else every instance is already dirty */
        for (u32 i = 0; i < f->moved_count; ++i)
            f->scene.f.dirty_instances[f->scene.f.dirty_instance_count++] = f->moved[i];
    f->moved_count = 0;
    if (f->world_ui) {
        /* DENG-1219: publish the UI packet for this frame's Extract token (the scene frame). */
        f->r->render_world->filling = &f->scene.f;
        de_ui__extract_draw_list(&(de_system_ctx){.world = f->ecs, .user = f->world_ui});
        f->r->render_world->filling = NULL;
    }
    f->r->render_world->last = &f->scene.f;
    f->r->render_world->current = &f->scene.f;
    de__renderer_kick_prepare(f->r);
    /* After prepare, which resets the environment from the render world's (none here). */
    if (f->ibl.valid)
        de__lighting_set_environment(de__views_lighting(f->r), &f->ibl);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
}

static void tfr_camera(tfx *f, de_vec3 eye, de_vec3 target) {
    const de_mat4 view = de_m4_look_at(eye, target, (de_vec3){0, 0, 1});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

/* Moves instance `slot` to `xf` (keeps mesh, materials and flags; the bounds follow). */
static void tfr_move(tfx *f, u32 slot, de_affine xf) {
    de__rw_instances *in = &f->scene.f.instances;
    const de_render_mesh *m = &g_mesh[in->mesh[slot].id - 1u].rm;
    const de_aabb b = {{m->bounds_min[0], m->bounds_min[1], m->bounds_min[2]},
                       {m->bounds_max[0], m->bounds_max[1], m->bounds_max[2]}};
    in->prev_transform[slot] = in->transform[slot];
    in->transform[slot] = xf;
    in->bounds[slot] = de_aabb_transform(b, &xf);
    if (f->moved_count < (u32)(sizeof f->moved / sizeof f->moved[0]))
        f->moved[f->moved_count++] = slot;
}

/* Card `i` (slot 3 + 2i the top side, 4 + 2i the hidden one, as tf_scene lays them out). */
static void tfr_card(tfx *f, u32 i, de_vec3 at, f32 yaw, f32 tilt) {
    const de_quat q = de_quat_mul(de_quat_axis_angle((de_vec3){0, 0, 1}, yaw),
                                  de_quat_axis_angle((de_vec3){1, 0, 0}, tilt));
    tfr_move(f, 3u + 2u * i, de_affine_from_trs(at, q, (de_vec3){1, 1, 1}));
    const de_quat qb = de_quat_mul(q, de_quat_axis_angle((de_vec3){1, 0, 0}, 3.14159265f));
    tfr_move(f, 4u + 2u * i, de_affine_from_trs((de_vec3){at.x, at.y, at.z - 0.0003f}, qb,
                                                 (de_vec3){1, 1, 1}));
}

typedef struct tfr_home {
    de_vec3 at;
    f32 yaw;
} tfr_home;

static tfr_home g_tfr_home[TF_CARDS]; /* each card's place in tf_scene, read back before parking */

static void tfr_home_read(tfx *f) {
    for (u32 i = 0; i < g_tfb.cards; ++i) {
        const de_affine *t = &f->scene.f.instances.transform[3u + 2u * i];
        const de_vec3 p = de_affine_transform_point(t, (de_vec3){0, 0, 0});
        g_tfr_home[i].at = p;
        g_tfr_home[i].yaw = (f32)(i % (TF_SEATS + 1u)) * 1.5707963f;
    }
}

/* Parks the cards >= `shown` (and the chips when `chips` is false) below the floor, or puts them
 * back; a parked instance is frustum-culled, so it is not drawn. */
static void tfr_show(tfx *f, u32 shown, bool chips) {
    for (u32 i = 0; i < g_tfb.cards; ++i) {
        if (i < shown)
            tfr_card(f, i, g_tfr_home[i].at, g_tfr_home[i].yaw, 0.0f);
        else
            tfr_card(f, i, (de_vec3){0, 0, -40.0f}, 0.0f, 0.0f);
    }
    for (u32 j = 0; j < g_tfb.chips; ++j) {
        const u32 slot = 3u + 2u * g_tfb.cards + j;
        const u32 stack = j / 6u, level = j % 6u;
        const de_vec3 at = chips ? (de_vec3){0.45f + 0.06f * (f32)stack, -0.25f,
                                             0.003f + 0.002f * (f32)level}
                                 : (de_vec3){0, 0, -40.0f};
        tfr_move(f, slot, de_affine_from_trs(at, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                             (de_vec3){1, 1, 1}));
    }
}

enum { TFR_DECK, TFR_DEAL, TFR_CLOSE, TFR_COUNT };
static const char *const g_tfr_name[TFR_COUNT] = {"deck-browse", "table-deal", "close-up-tilt"};
static const u32 g_tfr_cards[TFR_COUNT] = {52u, 16u, 1u};

/* The scripted scene at `t` seconds into the workload. */
static void tfr_script(tfx *f, u32 w, f64 t) {
    const f32 ft = (f32)t;
    if (w == TFR_DECK) {
        const f32 a = 0.55f * sinf(ft * 0.7f);
        tfr_camera(f, (de_vec3){1.4f * sinf(a), -1.6f * cosf(a), 1.5f - 0.25f * sinf(ft * 0.5f)},
                   (de_vec3){0, 0.1f, 0});
    } else if (w == TFR_DEAL) {
        tfr_camera(f, (de_vec3){0, -1.6f, 1.5f}, (de_vec3){0, 0.1f, 0});
        for (u32 i = 0; i < 16u; ++i) {
            const f32 u = fmodf(ft * 0.8f - 0.06f * (f32)i, 1.2f), e = u < 0.0f ? 0.0f : u > 1.0f ? 1.0f : u;
            const f32 s = e * e * (3.0f - 2.0f * e);
            const tfr_home *h = &g_tfr_home[i];
            const de_vec3 at = {h->at.x * s, h->at.y * s, h->at.z + 0.35f * sinf(3.14159265f * s)};
            tfr_card(f, i, at, h->yaw + 6.2831853f * (1.0f - s), 0.0f);
        }
    } else {
        const f32 tilt = 0.45f * sinf(ft * 1.1f), yaw = 0.35f * sinf(ft * 0.7f);
        const de_vec3 c = g_tfr_home[0].at;
        tfr_camera(f, (de_vec3){c.x + 0.28f * sinf(yaw) * cosf(tilt), c.y - 0.28f * sinf(tilt),
                                c.z + 0.30f * cosf(tilt)},
                   c);
    }
}


#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#endif /* DE_TEST_RENDER_TABLE_SCENE_H */
