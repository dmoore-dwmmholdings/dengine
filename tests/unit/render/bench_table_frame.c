/*
 * bench_table_frame.c (DENG-1167, matched in DENG-1172): the whole renderer frame of Playfoil's
 * 3D play table at 1280 x 768 (playfoil_play_table_sample_3d at Playfoil ac03f20, mid-game with
 * 4 seats): the felt (sheen), the clear-coated wood rim, about 100 cards (clear-coated faces,
 * layered glossy and metallic backs) in four seats and a centre pile, the room floor, one
 * shadow-casting key light and the studio environment at intensity 2.5, with the settings of
 * Playfoil's table scene (tf_settings: render scale 2, then 1; shadows High). At engine 4eeedad5
 * it gives lighting.deferred 3.7 ms and vis.resolve 6.5 ms at scale 1 on an M-series Mac, against
 * 4.0 ms and 7.0 ms in the game (GPU frame 13.0 against 14.2 ms).
 * DENG-1174 and DENG-1178 added the rest of the reference's content, all generated in code (no
 * binary assets): the studio environment (tf_env: a procedural studio of softboxes, the game's
 * cube format, SH9 projected from it), the material textures at the game's sizes and formats
 * (tf_tex: BC7 felt, wood and card back art, an RGBA8 back mask, RGBA8 runtime card faces),
 * two-sided cards (a face and a back per card, as the game's two submeshes), the game's
 * anisotropy 16, and stand-ins for the game's UI passes (tf_ui: panels, images, text and an
 * atlas upload at DE_HOOK_UI; 97 passes here, as in the game).
 * Not modelled: the exact game UI content and pass list (Playfoil's own overlay; tf_ui is a
 * stand-in of similar coverage), the GGX prefilter of the environment's mips (box-filtered here;
 * the cost is the same) and the game's card mesh density.
 * DENG-1203: on Metal a render pass's span used to start at its vertex stage, which can begin long
 * before the passes ahead of it end, so bench.ui.panels and bench.ui.images read 3.6-7.9 ms each
 * at scale 1 (the same value; the real cost is about 0.01-0.2 ms). It now starts at the pass's
 * fragment stage, and the passes plus the gaps add up to gpu_ms again.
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
 * DENG-1219: BENCH_WORLD_PANELS=1 also runs perf_world_panels_metal: the same frame plus 8 real
 * DeUiWorldPanel plates (Playfoil's diegetic HUD plates), timed in interleaved pairs with one
 * render pass per panel and with the batched passes. Off by default; the numbers above are
 * unchanged.
 * DENG-1218: BENCH_CARD_FINISHES=1 gives the face-up card faces Playfoil's four card finishes
 * (glossy, matte, holo and metallic, round robin; tf_scene), which widen the material mix the
 * lighting pass covers. Off by default; the scene, the numbers and the hashes above are unchanged.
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
} g_tfb = {TF_WIDTH, TF_HEIGHT, TF_CARDS, 0u, 2u, 0u, 2.0f, false, 0u};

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

static void tf_scene(tfx *f) {
    const u32 cards_n = g_tfb.cards;
    world_init(&f->scene, 2u * cards_n + 3u + g_tfb.chips);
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
           what, g_tfb.width, g_tfb.height, TF_FRAMES, ms[TF_FRAMES / 2], sum / TF_FRAMES,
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
static void tf_hash_get(tfx *f, const char *what, u64 hashes[TF_HASH_TARGETS + 1]) {
    memset(g_th.it, 0, sizeof g_th.it);
    memset(hashes, 0, (TF_HASH_TARGETS + 1) * sizeof hashes[0]);
    g_th.armed = true;
    tf_frame(f);
    g_th.armed = false;
    de_gpu_wait_idle(f->dev);
    static const char *const names[TF_HASH_TARGETS] = {"lighting", "diffuse", "specular"};
    printf("perf note: %s output hashes:", what);
    if (DE_HANDLE_VALID(g_th.rb)) {
        const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, g_th.rb);
        for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
            if (m != NULL && g_th.it[i].live) {
                hashes[i] = tf_fnv(m, g_th.it[i].off, g_th.it[i].pitch, g_th.it[i].w * 8u,
                                   g_th.it[i].h);
                printf(" %s %016llx", names[i], (unsigned long long)hashes[i]);
            }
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
    if (m != NULL) {
        hashes[TF_HASH_TARGETS] = tf_fnv(m, 0, pitch, TF_WIDTH * 4u, TF_HEIGHT);
        printf(" output %016llx", (unsigned long long)hashes[TF_HASH_TARGETS]);
    }
    printf("\n");
    de_gpu_buffer_destroy(f->dev, out);
}

static void tf_hash(tfx *f, const char *what) {
    u64 hashes[TF_HASH_TARGETS + 1];
    tf_hash_get(f, what, hashes);
}

/* Whether the last frame ran a pass called `name`. */
static bool tf_has_pass(tfx *f, const char *name) {
    const de_render_stats *st = de_renderer_stats(f->r);
    for (u32 p = 0; p < st->pass_count; ++p)
        if (strcmp(st->pass_names[p], name) == 0)
            return true;
    return false;
}

/* DENG-1219: 8 world panels, the HUD plates of Playfoil's seats: 0.36 x 0.12 m at 256 px/m,
 * translucent, depth-tested, tilted towards the seat camera, over the table. */
static void tf_world_panels(tfx *f) {
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->r, .reference_height = TF_HEIGHT,
                                         .max_nodes = 64},
                           &f->world_ui),
              DE_OK);
    de_ui_attach(f->world_ui, f->ecs);
    de_component panel = de_component_find(f->ecs, "DeUiWorldPanel");
    ASSERT_TRUE(panel.id);
    const de_quat tilt = de_quat_axis_angle((de_vec3){1, 0, 0}, 0.88f);
    for (u32 i = 0; i < 8; ++i) {
        de_entity e;
        ASSERT_EQ(de_entity_spawn_with(f->ecs, &f->world_ui->ids.node, 1, &e), DE_OK);
        *(DeUiWorldPanel *)de_entity_add(f->ecs, e, panel) = (DeUiWorldPanel){
            .size_m = {0.36f, 0.12f}, .pixels_per_meter = 256, .depth_test = true};
        *(DeUiStyle *)de_entity_add(f->ecs, e, f->world_ui->ids.style) =
            (DeUiStyle){.background = {0.08f, 0.1f, 0.14f, 0.72f}, .opacity = 1};
        DeTransform t = de_transform_identity();
        t.position = (de_dvec3){-0.95 + 0.27 * (f64)(i % 8), i & 1 ? 0.55 : -0.45, 0.2};
        t.rotation = tilt;
        *(DeTransform *)de_entity_add(f->ecs, e, f->world_ui->hierarchy.transform) = t;
    }
    for (u32 i = 0; i < 2; ++i)
        ASSERT_EQ(de_world_run_schedule(f->ecs, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
}

typedef struct tf_panel_run {
    f64 gpu, panels, gaps;
    u32 passes, draws;
} tf_panel_run;

/* TF_FRAMES frames after TF_WARM: means of gpu_ms, of the UI.WorldPanel passes and of the gaps. */
static tf_panel_run tf_measure_panels(tfx *f) {
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_panel_run run = {0};
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const de_render_stats *st = de_renderer_stats(f->r);
        run.gpu += st->gpu_ms;
        run.gaps += st->gpu_gap_ms;
        run.passes = 0;
        for (u32 p = 0; p < st->pass_count; ++p)
            if (strcmp(st->pass_names[p], "UI.WorldPanel") == 0) {
                run.panels += st->pass_gpu_ms[p];
                ++run.passes;
            }
    }
    run.gpu /= TF_FRAMES;
    run.panels /= TF_FRAMES;
    run.gaps /= TF_FRAMES;
    run.draws = de_ui_get_render_stats(f->world_ui).draw_calls;
    return run;
}

TEST_F(table_frame, perf_world_panels_metal, tfx) {
    const char *on = getenv("BENCH_WORLD_PANELS");
    if (!on || strcmp(on, "1") != 0)
        SKIP("BENCH_WORLD_PANELS=1 not set");
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tf_world_panels(f);
    tf_settings(f, 1.0f);
    enum { PAIRS = 7 };
    f64 gpu[2][PAIRS], panels[2][PAIRS], gaps[2][PAIRS];
    u32 passes[2] = {0, 0}, draws[2] = {0, 0};
    for (u32 k = 0; k < PAIRS; ++k)
        for (u32 j = 0; j < 2; ++j) {
            const u32 mode = (k & 1) ? 1u - j : j; /* 0 one pass per panel, 1 batched */
            ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, mode == 0));
            const tf_panel_run run = tf_measure_panels(f);
            gpu[mode][k] = run.gpu;
            panels[mode][k] = run.panels;
            gaps[mode][k] = run.gaps;
            passes[mode] = run.passes;
            draws[mode] = run.draws;
        }
    static const char *const name[2] = {"one pass per panel", "batched"};
    for (u32 mode = 0; mode < 2; ++mode) {
        qsort(gpu[mode], PAIRS, sizeof(f64), cmp_f64);
        qsort(panels[mode], PAIRS, sizeof(f64), cmp_f64);
        qsort(gaps[mode], PAIRS, sizeof(f64), cmp_f64);
        printf("perf note: 8 world panels, scale 1, %s: %u UI.WorldPanel passes, %u draws; "
               "medians of %u runs: gpu %.3f ms, UI.WorldPanel %.3f ms, gaps %.3f ms\n",
               name[mode], passes[mode], draws[mode], PAIRS, gpu[mode][PAIRS / 2],
               panels[mode][PAIRS / 2], gaps[mode][PAIRS / 2]);
    }
    for (u32 mode = 0; mode < 2; ++mode) {
        ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, mode == 0));
        tf_frame(f);
        tf_hash(f, name[mode]); /* twice: a steady hash makes the two modes comparable */
        tf_hash(f, name[mode]);
    }
    ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, false));
    EXPECT_EQ(draws[0], 8u);
    EXPECT_EQ(draws[1], 8u);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* ---- DENG-1276: GPU baseline matrix ----------------------------------------------------------
 * BENCH_BASELINE=1 runs ONE configuration (perf_baseline_metal) and prints a "BASELINE" line and
 * one "BASELINE.pass" line per pass (mean ms over TF_FRAMES). Knobs, all optional:
 *   BENCH_W, BENCH_H (output size, default 1280 x 768), BENCH_SCALE (render_scale, 2), BENCH_MSAA,
 *   BENCH_FIF (frames in flight, 2), BENCH_PIPELINED (r.pipelined, 0), BENCH_CARDS (100),
 *   BENCH_LIGHTS (extra point lights, 0), BENCH_SET ("key=int,..." over the render settings:
 *   tier, shadows, ao, reflections, gi, volumetrics, sss, upscaler, aa, rt_shadows, aniso),
 *   BENCH_CVARS ("name=value,..." engine cvars, for example r.rt.restir_di=1), BENCH_NOENV (1: no
 *   environment), BENCH_SET also takes disabled_passes (DE_RENDER_PASS_OFF_* mask) and
 *   render_path (DE_RENDER_PATH_*, DENG-1311).
 * Without BENCH_BASELINE the test skips, and perf_1280x768_metal skips when it is set. */
static u32 tfb_u32(const char *name, u32 def) {
    const char *v = getenv(name);
    return v && *v ? (u32)strtoul(v, NULL, 10) : def;
}

static bool tfb_on(void) {
    const char *v = getenv("BENCH_BASELINE");
    return v != NULL && strcmp(v, "1") == 0;
}

static void tfb_apply_set(de_render_settings *s, const char *list) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = 0;
        const int v = atoi(eq + 1);
        if (!strcmp(tok, "tier")) s->tier = (de_tier)v;
        else if (!strcmp(tok, "shadows")) s->shadows = (de_quality)v;
        else if (!strcmp(tok, "ao")) s->ao = (de_quality)v;
        else if (!strcmp(tok, "reflections")) s->reflections = (de_quality)v;
        else if (!strcmp(tok, "gi")) s->gi = (de_quality)v;
        else if (!strcmp(tok, "volumetrics")) s->volumetrics = (de_quality)v;
        else if (!strcmp(tok, "sss")) s->sss = (de_quality)v;
        else if (!strcmp(tok, "upscaler")) s->upscaler = (de_upscaler)v;
        else if (!strcmp(tok, "aa")) s->aa = (de_antialias)v;
        else if (!strcmp(tok, "rt_shadows")) s->rt_shadows = v != 0;
        else if (!strcmp(tok, "aniso")) s->max_anisotropy = (f32)v;
        else if (!strcmp(tok, "disabled_passes")) s->disabled_passes = (u32)v;
        else if (!strcmp(tok, "render_path")) s->render_path = (de_render_path)v;
        else if (!strcmp(tok, "simple")) *s = de_render_settings_preset_simple();
    }
}

static void tfb_apply_cvars(const char *list) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = 0;
        (void)de_cvar_set(de_cvar_find(tok), eq + 1);
    }
}

/* DENG-1280: BENCH_DYNRES_MS=16.6 runs the table scene with the dynamic-resolution controller on
 * (BENCH_W, BENCH_H, BENCH_SCALE (1) and BENCH_DYNRES_MIN (0.5) as above) for BENCH_DYNRES_FRAMES
 * frames (240) and prints "DYNRES frame= scale= gpu_ms=" every 10th frame and a "DYNRES summary"
 * line over the last 60: the scale range, and the GPU frame time p50 and p95 (ms). */
TEST_F(table_frame, perf_dynres_metal, tfx) {
    const char *tg = getenv("BENCH_DYNRES_MS");
    if (!tg || !*tg)
        SKIP("BENCH_DYNRES_MS not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = 0u;
    g_tfb.fif = 2u;
    g_tfb.extra_lights = 0u;
    g_tfb.pipelined = false;
    const char *sc = getenv("BENCH_SCALE");
    g_tfb.scale = sc && *sc ? (f32)atof(sc) : 1.0f;
    tf_open(f, DE_GPU_METAL);
    de_render_settings st = de_renderer_get_settings(f->r);
    st.dynamic_res_target_ms = (f32)atof(tg);
    const char *mn = getenv("BENCH_DYNRES_MIN");
    if (mn && *mn)
        st.dynamic_res_min_scale = (f32)atof(mn);
    de_renderer_set_settings(f->r, &st);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    const u32 frames = tfb_u32("BENCH_DYNRES_FRAMES", 240u);
    static f64 gpu[4096];
    static f32 scl[4096];
    const u32 n = frames < 4096u ? frames : 4096u;
    for (u32 i = 0; i < n; ++i) {
        tf_frame(f);
        const de_render_stats *rs = de_renderer_stats(f->r);
        gpu[i] = rs->gpu_ms;
        scl[i] = rs->dynamic_res_scale;
        if (i % 10u == 0u)
            printf("DYNRES frame=%u scale=%.4f gpu_ms=%.2f\n", i, (double)scl[i], gpu[i]);
    }
    const u32 tail = n < 60u ? n : 60u;
    f64 v[60];
    f32 lo = scl[n - 1], hi = scl[n - 1];
    for (u32 i = 0; i < tail; ++i) {
        v[i] = gpu[n - tail + i];
        if (scl[n - tail + i] < lo)
            lo = scl[n - tail + i];
        if (scl[n - tail + i] > hi)
            hi = scl[n - tail + i];
    }
    qsort(v, tail, sizeof v[0], cmp_f64);
    printf("DYNRES summary out=%ux%u target=%.1f scale_last60=[%.4f,%.4f] gpu_p50=%.2f gpu_p95=%.2f\n",
           g_tfb.width, g_tfb.height, atof(tg), (double)lo, (double)hi, v[tail / 2],
           v[(tail * 95u) / 100u]);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* DENG-1291 / DENG-1293: idle cost of the table scene. BENCH_IDLE=1 renders the scene still for
 * BENCH_IDLE_FRAMES frames (120) and prints the GPU ms per second and the scene upload bytes per
 * frame, first with the view running ("IDLE running"), then, when the renderer has render on
 * demand, with it on and the view paused ("IDLE paused"). Each line: gpu_ms_per_s= and
 * upload_bytes_per_frame= over the frames after the warm-up. */
static void tf_idle_run(tfx *f, const char *what, u32 frames) {
    f64 gpu = 0.0, up = 0.0;
    const u64 t0 = de_time_now_ns();
    for (u32 i = 0; i < frames; ++i) {
        tf_frame(f);
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        up += (f64)st->gpu_scene_upload_bytes;
    }
    const f64 secs = (f64)(de_time_now_ns() - t0) * 1e-9;
    printf("IDLE %s: frames=%u wall_s=%.2f gpu_ms_per_s=%.2f upload_bytes_per_frame=%.1f\n", what,
           frames, secs, gpu / secs, up / frames);
}

TEST_F(table_frame, perf_idle_metal, tfx) {
    if (tfb_u32("BENCH_IDLE", 0u) == 0u)
        SKIP("BENCH_IDLE=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = 0u;
    g_tfb.fif = 2u;
    g_tfb.extra_lights = 0u;
    g_tfb.pipelined = false;
    g_tfb.scale = 1.0f;
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    const u32 frames = tfb_u32("BENCH_IDLE_FRAMES", 120u);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_idle_run(f, "running", frames);
    /* Render on demand, view paused: one frame composites the pause, then nothing is drawn. */
    de_renderer_set_render_on_demand(f->r, true);
    de_view_set_paused(f->r, de_renderer_main_view(f->r), true);
    tf_frame(f);
    tf_frame(f);
    tf_idle_run(f, "paused", frames);
    printf("IDLE frames_skipped=%llu\n", (unsigned long long)de_renderer_stats(f->r)->frames_skipped);
    /* Resume: the frame renders again. */
    de_view_set_paused(f->r, de_renderer_main_view(f->r), false);
    tf_frame(f);
    ASSERT_TRUE(!de_renderer_stats(f->r)->frame_skipped);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

#define TFB_PASSES_MAX 256u
TEST_F(table_frame, perf_baseline_metal, tfx) {
    if (!tfb_on())
        SKIP("BENCH_BASELINE=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 0u);
    g_tfb.fif = tfb_u32("BENCH_FIF", 2u);
    g_tfb.extra_lights = tfb_u32("BENCH_LIGHTS", 0u);
    g_tfb.pipelined = tfb_u32("BENCH_PIPELINED", 0u) != 0u;
    const char *sc = getenv("BENCH_SCALE");
    g_tfb.scale = sc && *sc ? (f32)atof(sc) : 2.0f;
    tf_open(f, DE_GPU_METAL);
    if (getenv("BENCH_CVARS"))
        tfb_apply_cvars(getenv("BENCH_CVARS"));
    if (getenv("BENCH_SET")) {
        de_render_settings s = de_renderer_get_settings(f->r);
        tfb_apply_set(&s, getenv("BENCH_SET"));
        de_renderer_set_settings(f->r, &s);
    }
    tf_scene(f);
    if (tfb_u32("BENCH_NOENV", 0u) == 0u) /* BENCH_NOENV=1: no environment (no IBL lookups) */
        tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    static char names[TFB_PASSES_MAX][64];
    static f64 sum_ms[TFB_PASSES_MAX], min_ms[TFB_PASSES_MAX];
    u32 n = 0;
    static f64 gpu_ms[TF_FRAMES]; /* sorted for the p95 the DENG-1311 budget is stated in */
    f64 ms[TF_FRAMES], gpu = 0.0, total = 0.0, wait = 0.0, rec = 0.0, idle = 0.0, gap = 0.0;
    u64 last = de_time_now_ns();
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const u64 now = de_time_now_ns();
        ms[i] = (f64)(now - last) * 1e-6;
        last = now;
        total += ms[i];
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        gpu_ms[i] = st->gpu_ms;
        wait += st->frame_wait_ms;
        rec += st->cpu_record_ms;
        idle += st->gpu_idle_ms;
        gap += st->gpu_gap_ms;
        for (u32 p = 0; p < st->pass_count; ++p) {
            u32 k = 0;
            while (k < n && strcmp(names[k], st->pass_names[p]) != 0)
                ++k;
            if (k == n && n < TFB_PASSES_MAX) {
                snprintf(names[n], sizeof names[0], "%s", st->pass_names[p]);
                sum_ms[n] = 0.0;
                min_ms[n++] = 1e9;
            }
            if (k < n) {
                sum_ms[k] += (f64)st->pass_gpu_ms[p];
                /* DENG-1338: the minimum is the least contended sample when other apps share the GPU. */
                if ((f64)st->pass_gpu_ms[p] < min_ms[k])
                    min_ms[k] = (f64)st->pass_gpu_ms[p];
            }
        }
    }
    qsort(ms, TF_FRAMES, sizeof ms[0], cmp_f64);
    qsort(gpu_ms, TF_FRAMES, sizeof gpu_ms[0], cmp_f64);
    const u32 w = g_tfb.width, h = g_tfb.height;
    printf("BASELINE out=%ux%u scale=%.2f msaa_req=%u msaa_used=%u fif=%u pipelined=%u cards=%u "
           "lights=%u set=\"%s\" cvars=\"%s\" frame_p50=%.2f frame_mean=%.2f gpu_mean=%.2f "
           "gpu_p95=%.2f gpu_min=%.2f gap=%.2f idle=%.2f wait=%.2f record=%.2f passes=%u\n",
           w, h, (double)g_tfb.scale, g_tfb.msaa, de_renderer_msaa_samples(f->r), g_tfb.fif,
           g_tfb.pipelined, g_tfb.cards, 1u + g_tfb.extra_lights,
           getenv("BENCH_SET") ? getenv("BENCH_SET") : "",
           getenv("BENCH_CVARS") ? getenv("BENCH_CVARS") : "", ms[TF_FRAMES / 2],
           total / TF_FRAMES, gpu / TF_FRAMES, gpu_ms[(TF_FRAMES * 95u) / 100u], gpu_ms[0],
           gap / TF_FRAMES, idle / TF_FRAMES, wait / TF_FRAMES, rec / TF_FRAMES, n);
    for (u32 k = 0; k < n; ++k)
        printf("BASELINE.pass %-40s %.3f min=%.3f\n", names[k], sum_ms[k] / TF_FRAMES, min_ms[k]);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* DENG-1279: the table has clearcoat faces and sheen felt, so the resolve writes the pixels'
 * material slots and lighting reads the slots' compact records (r.lighting.material_slots 1, the
 * default). The lighting targets and the output must hash the same as with the vis-ID walk
 * (r.lighting.material_slots 0). Not a perf run: it needs no BENCH_ knob and skips on its own
 * where Metal is missing (tf_open). */
TEST_F(table_frame, material_slots_identical_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    /* Contact shadows jitter with the frame index: without shadows two frames hash the same. */
    de_render_settings st = de_renderer_get_settings(f->r);
    st.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &st);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    u64 on[TF_HASH_TARGETS + 1], off[TF_HASH_TARGETS + 1];
    tf_hash_get(f, "material slots on", on);
    tf_hash_get(f, "material slots on", on);
    EXPECT_TRUE(tf_has_pass(f, "lighting.material_records"));
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.lighting.material_slots"), "0"), DE_OK);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_hash_get(f, "material slots off", off);
    tf_hash_get(f, "material slots off", off);
    EXPECT_FALSE(tf_has_pass(f, "lighting.material_records"));
    EXPECT_NE(on[TF_HASH_LIGHTING], 0u);
    for (u32 i = 0; i < TF_HASH_TARGETS + 1; ++i)
        EXPECT_EQ(on[i], off[i]);
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* DENG-1311: the offscreen output (RGBA8, TF_WIDTH x TF_HEIGHT) read back into `dst`, packed. */
static void tf_read_output(tfx *f, u8 *dst) {
    const u32 pitch = (TF_WIDTH * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TF_HEIGHT,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench output read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench output read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < TF_HEIGHT; ++y)
        memcpy(dst + (u64)y * TF_WIDTH * 4u, m + (u64)y * pitch, TF_WIDTH * 4u);
    de_gpu_buffer_destroy(f->dev, out);
}

/* BENCH_FWD_DUMP=<dir>: the golden's two outputs as <dir>/<what>.ppm, to look at a failure. */
static void tf_dump_ppm(const char *what, const u8 *rgba) {
    const char *dir = getenv("BENCH_FWD_DUMP");
    if (dir == NULL || *dir == 0)
        return;
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", dir, what);
    FILE *fp = fopen(path, "wb");
    if (fp == NULL)
        return;
    fprintf(fp, "P6\n%u %u\n255\n", TF_WIDTH, TF_HEIGHT);
    for (u32 i = 0; i < TF_WIDTH * TF_HEIGHT; ++i)
        fwrite(rgba + i * 4u, 1, 3, fp);
    fclose(fp);
}

static void tf_set_path(tfx *f, de_render_path path) {
    de_render_settings st = de_renderer_get_settings(f->r);
    st.render_path = path;
    de_renderer_set_settings(f->r, &st);
}

/* DENG-1311: the forward path's golden against the deferred path. The forward frame is
 * deterministic (two frames hash the same), runs forward.opaque and none of the visibility-buffer
 * resolve, and its output stays close to the deferred output: the two paths share materials,
 * lights, shadows, sky, transparents and post, and differ only where the forward path drops
 * effects (contact shadows, SSS, the full material models) and in rasterisation details. */
TEST_F(table_frame, forward_matches_deferred_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    /* Contact shadows jitter with the frame index: without shadows two frames hash the same. */
    de_render_settings st = de_renderer_get_settings(f->r);
    st.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &st);
    static u8 deferred[TF_WIDTH * TF_HEIGHT * 4u], forward[TF_WIDTH * TF_HEIGHT * 4u];
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    tf_read_output(f, deferred);
    tf_set_path(f, DE_RENDER_PATH_FORWARD);
    EXPECT_EQ(de_renderer_get_settings(f->r).render_path, DE_RENDER_PATH_FORWARD);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    u64 a[TF_HASH_TARGETS + 1], b[TF_HASH_TARGETS + 1];
    tf_hash_get(f, "forward", a);
    tf_hash_get(f, "forward", b);
    EXPECT_TRUE(tf_has_pass(f, "forward.opaque"));
    EXPECT_TRUE(tf_has_pass(f, "forward.depth"));
    EXPECT_FALSE(tf_has_pass(f, "vis.resolve"));
    EXPECT_NE(a[TF_HASH_LIGHTING], 0u);
    for (u32 i = 0; i < TF_HASH_TARGETS + 1; ++i)
        EXPECT_EQ(a[i], b[i]);
    tf_read_output(f, forward);
    tf_dump_ppm("forward", forward);
    tf_dump_ppm("deferred", deferred);
    /* Mean absolute difference per channel (RGB, 0..255) and the share of pixels off by more
     * than 24 in any channel: the golden's tolerance. */
    u64 sum = 0, far = 0;
    for (u32 i = 0; i < TF_WIDTH * TF_HEIGHT; ++i) {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c) {
            const int d = (int)forward[i * 4u + c] - (int)deferred[i * 4u + c];
            const u32 ad = (u32)(d < 0 ? -d : d);
            sum += ad;
            worst = ad > worst ? ad : worst;
        }
        far += worst > 24u;
    }
    const f64 mean = (f64)sum / (3.0 * TF_WIDTH * TF_HEIGHT);
    const f64 share = (f64)far / (f64)(TF_WIDTH * TF_HEIGHT);
    printf("perf note: forward vs deferred output: mean abs diff %.3f / 255, %.4f of pixels off "
           "by more than 24\n",
           mean, share);
    EXPECT_TRUE(mean < TF_FWD_MEAN_MAX);
    EXPECT_TRUE(share < TF_FWD_FAR_MAX);
    /* Back to deferred: the view's graph goes back to the visibility buffer. The stats lag the
     * submitted frame by the frames in flight, so run a few frames before looking. */
    tf_set_path(f, DE_RENDER_PATH_DEFERRED);
    for (u32 i = 0; i < 4; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    EXPECT_FALSE(tf_has_pass(f, "forward.opaque"));
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* DENG-1344: the view depth (vis.depth) after the opaque passes, read back by a view stage at the
 * start of the transparent slot. Sky, fog, transparents, world panels, shadows and post all read
 * it, so a corrupt depth drops them out. */
static struct {
    de_gpu_device *dev;
    de_gpu_buffer rb;
    u64 rb_size;
    bool armed, live;
    de_rg_resource r;
    u32 pitch, w, h;
} g_td;

static void tf_depth_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    (void)user;
    de_gpu_cmd_copy_texture_to_buffer(cmd, g_td.rb, 0, g_td.pitch, de_rg_texture(pass, g_td.r), 0,
                                      0);
}

static void tf_depth_stage(de__view_frame *vf, void *user) {
    (void)user;
    if (!g_td.armed)
        return;
    de__vis_context *vc = de__vis_frame_context(de__views_vis(vf->renderer), vf->view, vf->graph,
                                                vf->frame_index);
    if (vc == NULL || vc->depth.id == 0)
        return;
    g_td.r = vc->depth;
    g_td.w = vc->depth_width;
    g_td.h = vc->depth_height;
    g_td.pitch = (g_td.w * 4u + 255u) & ~255u; /* D32 */
    const u64 size = (u64)g_td.pitch * g_td.h;
    if (size > g_td.rb_size) {
        if (DE_HANDLE_VALID(g_td.rb))
            de_gpu_buffer_destroy(g_td.dev, g_td.rb);
        g_td.rb = de_gpu_buffer_create(g_td.dev, &(de_gpu_buffer_desc){.size = size,
                                                                       .usage = DE_USAGE_COPY_DST,
                                                                       .memory = DE_MEM_READBACK,
                                                                       .name = "bench depth"});
        g_td.rb_size = DE_HANDLE_VALID(g_td.rb) ? size : 0;
    }
    if (!DE_HANDLE_VALID(g_td.rb))
        return;
    de_rg_pass *p =
        de_rg_add_pass(vf->graph, "bench.depth", DE_QUEUE_GRAPHICS, tf_depth_execute, NULL);
    de_rg_pass_side_effect(p);
    de_rg_read(p, g_td.r, DE_ACCESS_COPY_SRC);
    de_rg_write(p, de_rg_import_buffer(vf->graph, g_td.rb, DE_ACCESS_NONE), DE_ACCESS_COPY_DST);
    g_td.live = true;
}

/* One more frame with the depth stage armed; copies the depth into `out` (w * h floats). */
static void tf_depth_get(tfx *f, f32 *out, u32 *w, u32 *h) {
    g_td.live = false;
    g_td.armed = true;
    tf_frame(f);
    g_td.armed = false;
    de_gpu_wait_idle(f->dev);
    *w = *h = 0;
    ASSERT_TRUE(g_td.live);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, g_td.rb);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < g_td.h; ++y)
        memcpy(out + (u64)y * g_td.w, m + (u64)y * g_td.pitch, g_td.w * 4u);
    *w = g_td.w;
    *h = g_td.h;
}

/* DENG-1344: forward at MSAA 4 resolves its MSAA depth into vis.depth (DENG-1336) instead of
 * drawing a single-sample depth prepass. The resolved depth must match the deferred path's depth
 * (the same scene: cards, chips, felt, world panels, shadows on) everywhere but at silhouettes,
 * where the max-of-samples resolve and the single-sample raster legitimately differ. Before the
 * fix the MSAA depth shared heap bytes with post.tonemap (render-graph aliasing), and the
 * stale bytes came through the resolve as NaN or wrong depth in the top rows of vis.depth, so
 * world panels, cards and shadows dropped out there. */
TEST_F(table_frame, forward_depth_resolve_matches_deferred_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    g_tfb.width = TF_WIDTH;
    g_tfb.height = TF_HEIGHT;
    g_tfb.msaa = 4u;
    g_tfb.fif = 2u;
    g_tfb.scale = 1.0f;
    g_tfb.pipelined = false;
    tf_open(f, DE_GPU_METAL);
    if (f->r->msaa_samples < 4u) {
        g_tfb.msaa = 0u;
        g_tfb.scale = 2.0f;
        SKIP("MSAA 4 not available");
    }
    const bool resolve = de_gpu_get_caps(f->dev)->depth_resolve;
    g_td.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.depth",
                                      tf_depth_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tf_world_panels(f);
    de_render_settings st = de_renderer_get_settings(f->r);
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    st.dynamic_res_target_ms = 0;
    de_renderer_set_settings(f->r, &st);
    static f32 deferred[TF_WIDTH * TF_HEIGHT], forward[TF_WIDTH * TF_HEIGHT];
    u32 dw = 0, dh = 0, fw = 0, fh = 0;
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    tf_depth_get(f, deferred, &dw, &dh);
    tf_set_path(f, DE_RENDER_PATH_FORWARD);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "forward.opaque"));
    EXPECT_TRUE(tf_has_pass(f, "forward.depth_msaa"));
    EXPECT_EQ(tf_has_pass(f, "forward.depth"), !resolve);
    /* Several frames: a race or a stale alias shows in some frames only. */
    u64 worst_bad = 0, worst_holes = 0;
    for (u32 run = 0; run < 4u; ++run) {
        tf_depth_get(f, forward, &fw, &fh);
        ASSERT_EQ(fw, dw);
        ASSERT_EQ(fh, dh);
        ASSERT_TRUE(dw > 0 && dw <= TF_WIDTH && dh <= TF_HEIGHT);
        /* bad: differs by more than 2 % of the deferred depth (reverse-Z, 0 = far). holes: the
         * deferred depth has geometry and the forward depth reads far, or the other way round. */
        u64 bad = 0, holes = 0, geo = 0;
        for (u32 i = 0; i < dw * dh; ++i) {
            const f32 a = deferred[i], b = forward[i];
            const f32 d = a > b ? a - b : b - a;
            const f32 m = a > b ? a : b;
            geo += a > 0.0f;
            const bool nan = a != a || b != b;
            bad += nan || d > 0.02f * m + 1e-6f;
            holes += nan || (a > 0.0f) != (b > 0.0f);
        }
        const f64 n = (f64)dw * dh;
        printf("perf note: forward msaa4 depth (%s) vs deferred, frame %u: %.4f of pixels off, "
               "%.4f holes, geometry %.3f\n",
               resolve ? "resolve" : "prepass", run, (f64)bad / n, (f64)holes / n, (f64)geo / n);
        EXPECT_TRUE(geo > dw * dh / 4u);
        worst_bad = bad > worst_bad ? bad : worst_bad;
        worst_holes = holes > worst_holes ? holes : worst_holes;
    }
    /* Silhouettes only: well under 1 % of a 1280 x 768 frame. Blocky corruption is tens of %. */
    EXPECT_TRUE((f64)worst_bad < 0.01 * dw * dh);
    EXPECT_TRUE((f64)worst_holes < 0.005 * dw * dh);
    tf_set_path(f, DE_RENDER_PATH_DEFERRED);
    de__view_unregister_stage(f->r, tf_depth_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    de_gpu_wait_idle(f->dev);
    if (DE_HANDLE_VALID(g_td.rb))
        de_gpu_buffer_destroy(f->dev, g_td.rb);
    memset(&g_td, 0, sizeof g_td);
    g_tfb.msaa = 0u;
    g_tfb.scale = 2.0f;
}

/* DENG-1311: BENCH_FORWARD=1 measures the forward path against the deferred path in one process,
 * alternating them (A B, B A, ...) so load on a shared machine hits both alike. Output size
 * BENCH_W x BENCH_H (default 2560 x 1600), render scale 1, BENCH_MSAA samples (default 4).
 * Prints one RESULT line per path: the median over the runs of each run's GPU p95. */
/* Per-pass GPU time summed over a path's measured frames, for the top-5 breakdown. */
typedef struct tf_pass_sum {
    u32 count;
    char name[128][48]; /* above the deferred frame's 93 passes */
    f64 ms[128];
} tf_pass_sum;

static void tf_pass_add(tf_pass_sum *t, const de_render_stats *st) {
    for (u32 p = 0; p < st->pass_count; ++p) {
        u32 i = 0;
        while (i < t->count && strcmp(t->name[i], st->pass_names[p]) != 0)
            ++i;
        if (i == t->count) {
            if (t->count == 128u)
                continue;
            snprintf(t->name[i], sizeof t->name[i], "%s", st->pass_names[p]);
            t->ms[i] = 0.0;
            ++t->count;
        }
        t->ms[i] += st->pass_gpu_ms[p];
    }
}

static void tf_pass_top(const char *path, const tf_pass_sum *t, f64 frames, f64 gap, u32 passes,
                        u64 skipped) {
    bool used[128] = {false};
    /* BENCH_PASSES_TOP: how many passes to list (default 5; a large value lists them all). */
    const u32 top = tfb_u32("BENCH_PASSES_TOP", 5u);
    printf("PASSES path=%s passes=%u gap=%.2f skipped=%llu top%u:", path, passes, gap / frames,
           (unsigned long long)skipped, top);
    for (u32 k = 0; k < top && k < t->count; ++k) {
        u32 best = 0;
        f64 v = -1.0;
        for (u32 i = 0; i < t->count; ++i)
            if (!used[i] && t->ms[i] > v) {
                v = t->ms[i];
                best = i;
            }
        used[best] = true;
        printf(" %s=%.2f", t->name[best], v / frames);
    }
    printf("\n");
}

TEST_F(table_frame, perf_forward_metal, tfx) {
    const char *on = getenv("BENCH_FORWARD");
    if (!on || strcmp(on, "1") != 0)
        SKIP("BENCH_FORWARD=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", 2560u);
    g_tfb.height = tfb_u32("BENCH_H", 1600u);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 4u);
    g_tfb.scale = 1.0f;
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    enum { RUNS_MAX = 7 };
    /* BENCH_RUNS (1 to 7, default 7): fewer runs for a quick look; the RESULT is their median. */
    u32 RUNS = tfb_u32("BENCH_RUNS", RUNS_MAX);
    RUNS = RUNS < 1u ? 1u : RUNS > RUNS_MAX ? RUNS_MAX : RUNS;
    static f64 gpu[TF_FRAMES];
    f64 p95[2][RUNS_MAX], p50[2][RUNS_MAX], main_ms[2][RUNS_MAX];
    static const char *const main_pass[2] = {"lighting.deferred", "forward.opaque"};
    static tf_pass_sum sums[2];
    memset(sums, 0, sizeof sums);
    f64 gap[2] = {0.0, 0.0};
    u32 passes[2] = {0u, 0u};
    const u64 skipped0 = de_renderer_stats(f->r)->frames_skipped;
    for (u32 k = 0; k < RUNS; ++k)
        for (u32 j = 0; j < 2; ++j) {
            const u32 mode = (k & 1) ? 1u - j : j;
            tf_set_path(f, (de_render_path)mode);
            for (u32 i = 0; i < TF_WARM; ++i)
                tf_frame(f);
            main_ms[mode][k] = 0.0;
            for (u32 i = 0; i < TF_FRAMES; ++i) {
                tf_frame(f);
                const de_render_stats *st = de_renderer_stats(f->r);
                gpu[i] = st->gpu_ms;
                tf_pass_add(&sums[mode], st);
                gap[mode] += st->gpu_gap_ms;
                passes[mode] = st->pass_count;
                for (u32 p = 0; p < st->pass_count; ++p)
                    if (strcmp(st->pass_names[p], main_pass[mode]) == 0)
                        main_ms[mode][k] += st->pass_gpu_ms[p] / (f64)TF_FRAMES;
            }
            qsort(gpu, TF_FRAMES, sizeof gpu[0], cmp_f64);
            p95[mode][k] = gpu[(TF_FRAMES * 95u) / 100u];
            p50[mode][k] = gpu[TF_FRAMES / 2u];
        }
    static const char *const name[2] = {"deferred", "forward"};
    for (u32 mode = 0; mode < 2; ++mode) {
        qsort(p95[mode], RUNS, sizeof(f64), cmp_f64);
        qsort(p50[mode], RUNS, sizeof(f64), cmp_f64);
        qsort(main_ms[mode], RUNS, sizeof(f64), cmp_f64);
        printf("RESULT path=%s out=%ux%u scale=1 msaa=%u gpu_p95=%.2f gpu_p50=%.2f %s=%.2f "
               "(medians of %u alternating runs of %u frames)\n",
               name[mode], g_tfb.width, g_tfb.height, de_renderer_msaa_samples(f->r),
               p95[mode][RUNS / 2], p50[mode][RUNS / 2], main_pass[mode], main_ms[mode][RUNS / 2],
               RUNS, TF_FRAMES);
        tf_pass_top(name[mode], &sums[mode], (f64)(RUNS * TF_FRAMES), gap[mode], passes[mode],
                    de_renderer_stats(f->r)->frames_skipped - skipped0);
    }
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

TEST_F(table_frame, perf_1280x768_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    if (tf_card_finishes())
        printf("perf note: BENCH_CARD_FINISHES=1: face-up cards glossy, matte, holo and metallic "
               "(DENG-1218); the hashes below are not the default ones\n");
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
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
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* ---- DENG-1316: the card-table benchmark report (acceptance harness of DENG-1314) ----------------
 * The same table as above, configured as Playfoil runs it: the simple preset
 * (de_render_settings_preset_simple), r.render_path=forward set before the renderer is created
 * (as game.toml [cvars] does), render scale 1, no upscaler, MSAA 4x, 52 cards, 24 chips, one
 * shadow-casting directional light and the de_ui-style HUD of tf_ui. Three scripted workloads,
 * each with a warm-up then a sample (3 s and 10 s; BENCH_WARM_S, BENCH_SAMPLE_S):
 *   deck-browse    all 52 cards on the table, the camera sweeping over it
 *   table-deal     16 cards flying from the deck to the seats, looping
 *   close-up-tilt  one card filling the frame, the camera tilting over it
 * Cards a workload does not show are parked below the floor (culled), so "cards" is what is drawn.
 * Output (BENCH_REPORT=<dir>; default off): <dir>/benchmark.txt in the format of the Bevy port's
 * verification/final-benchmark/benchmark.txt, plus CPU, GPU and interval percentile lines;
 * <dir>/frames.csv (every sampled frame); <dir>/<workload>.png (the last sampled frame). The
 * offscreen target has no swapchain: "present interval" is the start-to-start frame interval and
 * the present mode reads "offscreen". BENCH_STARTUP=<file> appends the lines of
 * tools/diagnostics/startup_bench.sh (the host's startup trace, DENG-1322) to the header, and
 * tools/diagnostics/card_table_bench.sh runs both. BENCH_REPORT_SMOKE=1 is the 1 s CTest smoke:
 * 0.3 s warm-up, 1 s sample, checks the files exist and that every workload drew frames.
 * Load above about 8 makes the numbers UNVERIFIED (the header says so). */
#define TFR_FRAMES_MAX 40000u

typedef struct tfr_frame {
    f32 interval_ms, cpu_ms, gpu_ms;
} tfr_frame;

typedef struct tfr_stats {
    u32 frames, over_16, over_20;
    f64 p50, p95, p99, worst;
} tfr_stats;

static f64 tfr_env_f(const char *name, f64 def) {
    const char *v = getenv(name);
    return v && *v ? atof(v) : def;
}

static f64 tfr_load(void) {
    f64 l[3] = {0, 0, 0};
    return getloadavg(l, 1) >= 1 ? l[0] : -1.0;
}

static tfr_stats tfr_pct(const f32 *v, u32 n, f64 *scratch, f32 over_a, f32 over_b) {
    tfr_stats s = {.frames = n};
    if (n == 0u)
        return s;
    for (u32 i = 0; i < n; ++i) {
        scratch[i] = (f64)v[i];
        s.over_16 += v[i] > over_a;
        s.over_20 += v[i] > over_b;
    }
    qsort(scratch, n, sizeof scratch[0], cmp_f64);
    s.p50 = scratch[n / 2u];
    s.p95 = scratch[(u64)n * 95u / 100u];
    s.p99 = scratch[(u64)n * 99u / 100u];
    s.worst = scratch[n - 1u];
    return s;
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

static void tfr_png(tfx *f, const char *dir, const char *name) {
    const u32 w = g_tfb.width, h = g_tfb.height, pitch = (w * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * h,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench report read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench report read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    u8 *px = (u8 *)malloc((size_t)w * h * 4u);
    ASSERT_TRUE(px != NULL);
    for (u32 y = 0; y < h; ++y)
        memcpy(px + (size_t)y * w * 4u, m + (size_t)y * pitch, (size_t)w * 4u);
    de_gpu_buffer_destroy(f->dev, out);
    de_image_png png;
    ASSERT_EQ(de_image_encode_png(px, w, h, DE_IMAGE_PIXELS_RGBA8, NULL, &png), DE_OK);
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    FILE *fp = fopen(path, "wb");
    ASSERT_TRUE(fp != NULL);
    EXPECT_EQ(fwrite(png.data, 1, (size_t)png.size, fp), (size_t)png.size);
    fclose(fp);
    free(px);
    de_image_png_free(&png);
}

static tfr_frame g_tfr_fr[TFR_COUNT][TFR_FRAMES_MAX];
static u32 g_tfr_n[TFR_COUNT];

TEST_F(table_frame, report_card_table_metal, tfx) {
    const char *dir = getenv("BENCH_REPORT");
    if (!dir || !*dir)
        SKIP("BENCH_REPORT=<dir> not set");
    /* DENG-1348: opt-in: the gate runs only with DE_PERF_GATE=1 in the caller's environment. */
    if (tfr_env_f("BENCH_GATE_P95_MS", 0.0) > 0.0 &&
        !(getenv("DE_PERF_GATE") && strcmp(getenv("DE_PERF_GATE"), "1") == 0))
        SKIP("BENCH_GATE_P95_MS: set DE_PERF_GATE=1 to run the GPU p95 gate");
    const bool smoke = getenv("BENCH_REPORT_SMOKE") && *getenv("BENCH_REPORT_SMOKE") == '1';
    const f64 warm_s = tfr_env_f("BENCH_WARM_S", smoke ? 0.3 : 3.0);
    const f64 sample_s = tfr_env_f("BENCH_SAMPLE_S", smoke ? 1.0 : 10.0);
    g_tfb.width = tfb_u32("BENCH_W", 1280u);
    g_tfb.height = tfb_u32("BENCH_H", 800u);
    /* DENG-1348: BENCH_CARDS, BENCH_CHIPS and BENCH_LIGHTS (extra point lights) size the table;
     * the defaults are the DENG-1316 report's. */
    g_tfb.cards = tfb_u32("BENCH_CARDS", 52u);
    g_tfb.chips = tfb_u32("BENCH_CHIPS", 24u);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 4u);
    g_tfb.fif = 2u;
    g_tfb.extra_lights = tfb_u32("BENCH_LIGHTS", 0u);
    g_tfb.pipelined = false;
    g_tfb.scale = 1.0f;
    /* r.render_path=forward from the start, as game.toml [cvars] sets it for Playfoil. */
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path", (char *)"forward"};
    (void)de_cvar_apply_args(3, cv_args);
    const u64 t_start = de_time_now_ns();
    tf_open(f, DE_GPU_METAL);
    /* The simple preset; tf_open's Playfoil-table settings are replaced, the create-time path stays. */
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    de_renderer_set_settings(f->r, &st);
    if (getenv("BENCH_CVARS")) /* DENG-1348: engine cvars, as perf_render takes them */
        tfb_apply_cvars(getenv("BENCH_CVARS"));
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tfr_home_read(f);
    tfr_script(f, TFR_DECK, 0.0);
    tf_frame(f);
    const f64 startup_ms = (f64)(de_time_now_ns() - t_start) * 1e-6;
    st = de_renderer_get_settings(f->r);
    EXPECT_EQ((u32)st.render_path, (u32)DE_RENDER_PATH_FORWARD);
    /* r->msaa_samples, not de_renderer_msaa_samples: a forward-at-create renderer has no vis buffer
     * to ask, and the forward pass draws with r->msaa_samples. */
    EXPECT_EQ(f->r->msaa_samples, g_tfb.msaa);
    const f64 load = tfr_load();
    f64 *scratch = (f64 *)malloc(sizeof(f64) * TFR_FRAMES_MAX);
    ASSERT_TRUE(scratch != NULL);
    tfr_stats iv[TFR_COUNT], cpu[TFR_COUNT], gpu[TFR_COUNT];
    /* DENG-1348: the per-pass GPU breakdown of each workload. */
    static tf_pass_sum psum[TFR_COUNT];
    memset(psum, 0, sizeof psum);
    char png_dir[512];
    snprintf(png_dir, sizeof png_dir, "%s", dir);
    for (u32 w = 0; w < TFR_COUNT; ++w) {
        tfr_show(f, g_tfr_cards[w], w != TFR_CLOSE);
        f64 t0 = (f64)de_time_now_ns() * 1e-9, now = t0;
        while (now - t0 < warm_s) {
            tfr_script(f, w, now - t0);
            tf_frame(f);
            now = (f64)de_time_now_ns() * 1e-9;
        }
        t0 = now;
        u64 last = de_time_now_ns();
        g_tfr_n[w] = 0;
        while (now - t0 < sample_s && g_tfr_n[w] < TFR_FRAMES_MAX) {
            tfr_script(f, w, now - t0);
            tf_frame(f);
            const u64 n = de_time_now_ns();
            const de_render_stats *rs = de_renderer_stats(f->r);
            tf_pass_add(&psum[w], rs);
            g_tfr_fr[w][g_tfr_n[w]++] = (tfr_frame){(f32)((f64)(n - last) * 1e-6),
                                                    rs->cpu_record_ms, rs->gpu_ms};
            last = n;
            now = (f64)n * 1e-9;
        }
        ASSERT_TRUE(g_tfr_n[w] > 0u);
        /* DENG-1348: BENCH_STILL_S=<s> captures the workload at script time s (after the sample,
         * eight frames to settle the history), so two builds' captures compare pixel for pixel. */
        if (getenv("BENCH_STILL_S") != NULL) {
            const f64 still = atof(getenv("BENCH_STILL_S"));
            for (u32 k = 0; k < 8u; ++k) {
                tfr_script(f, w, still);
                tf_frame(f);
            }
        }
        tfr_png(f, png_dir, g_tfr_name[w]);
        f32 *v = (f32 *)malloc(sizeof(f32) * g_tfr_n[w]);
        ASSERT_TRUE(v != NULL);
        for (u32 k = 0; k < 3u; ++k) {
            for (u32 i = 0; i < g_tfr_n[w]; ++i)
                v[i] = k == 0u ? g_tfr_fr[w][i].interval_ms
                       : k == 1u ? g_tfr_fr[w][i].cpu_ms
                                 : g_tfr_fr[w][i].gpu_ms;
            const tfr_stats s = tfr_pct(v, g_tfr_n[w], scratch, 16.67f, 20.0f);
            if (k == 0u)
                iv[w] = s;
            else if (k == 1u)
                cpu[w] = s;
            else
                gpu[w] = s;
        }
        free(v);
    }
    free(scratch);
    char path[600];
    snprintf(path, sizeof path, "%s/benchmark.txt", dir);
    FILE *fp = fopen(path, "w");
    ASSERT_TRUE(fp != NULL);
    const de_gpu_caps *caps = de_gpu_get_caps(f->dev);
    fprintf(fp, "DEngine card-table bench | %s (Metal) | %u logical x %u logical | %u x %u drawable "
                "| scale %.2f | offscreen (no swapchain) | no display rate | %.0f ms startup "
                "(device, renderer, scene, first frame) | path forward, simple preset, MSAA %ux, "
                "no upscaler, skip_splash%s\n",
            caps->device_name, g_tfb.width, g_tfb.height, g_tfb.width, g_tfb.height,
            (double)g_tfb.scale, startup_ms, f->r->msaa_samples,
            load >= 8.0 ? " | UNVERIFIED (load average >= 8)" : "");
    const char *sf = getenv("BENCH_STARTUP");
    if (sf && *sf) {
        FILE *in = fopen(sf, "r");
        char line[1024];
        while (in && fgets(line, sizeof line, in))
            fprintf(fp, "startup: %s", line[strlen(line) - 1] == '\n' ? line : strcat(line, "\n"));
        if (in)
            fclose(in);
    }
    fprintf(fp, "\nWarm-up %.4g s, sample %.4g s per workload. Frame intervals are start to start "
                "of the frame loop (offscreen, GPU-bound); no presentation.\n",
            warm_s, sample_s);
    for (u32 w = 0; w < TFR_COUNT; ++w) {
        const f64 fps = iv[w].frames ? 1000.0 / (f64)(sample_s * 1000.0 / iv[w].frames) : 0.0;
        fprintf(fp, "%s: %u frames, %u peak rendered cards, %.1f FPS, p50 %.2f ms, p95 %.2f ms, "
                    "p99 %.2f ms, worst %.2f ms, >16.67 ms %u, >20 ms %u\n",
                g_tfr_name[w], iv[w].frames, g_tfr_cards[w], fps, iv[w].p50, iv[w].p95, iv[w].p99,
                iv[w].worst, iv[w].over_16, iv[w].over_20);
        fprintf(fp, "  cpu (render record): p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, worst %.2f ms\n",
                cpu[w].p50, cpu[w].p95, cpu[w].p99, cpu[w].worst);
        fprintf(fp, "  gpu: p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, worst %.2f ms, >16.67 ms %u, "
                    ">20 ms %u\n",
                gpu[w].p50, gpu[w].p95, gpu[w].p99, gpu[w].worst, gpu[w].over_16, gpu[w].over_20);
        fprintf(fp, "  passes (mean ms):");
        for (u32 i = 0; i < psum[w].count; ++i)
            if (psum[w].ms[i] / (f64)g_tfr_n[w] >= 0.05)
                fprintf(fp, " %s=%.2f", psum[w].name[i], psum[w].ms[i] / (f64)g_tfr_n[w]);
        fprintf(fp, "\n");
        printf("REPORT workload=%s %ux%u cards=%u chips=%u lights=%u load=%.2f gpu_p50=%.2f "
               "gpu_p95=%.2f\n",
               g_tfr_name[w], g_tfb.width, g_tfb.height, g_tfb.cards, g_tfb.chips,
               1u + g_tfb.extra_lights, load, gpu[w].p50, gpu[w].p95);
        tf_pass_top(g_tfr_name[w], &psum[w], (f64)g_tfr_n[w], 0.0, psum[w].count, 0u);
    }
    fclose(fp);
    snprintf(path, sizeof path, "%s/frames.csv", dir);
    fp = fopen(path, "w");
    ASSERT_TRUE(fp != NULL);
    fprintf(fp, "workload,frame_ms,cpu_ms,gpu_ms,visible_mesh_cards\n");
    for (u32 w = 0; w < TFR_COUNT; ++w)
        for (u32 i = 0; i < g_tfr_n[w]; ++i)
            fprintf(fp, "%s,%.3f,%.3f,%.3f,%u\n", g_tfr_name[w], (double)g_tfr_fr[w][i].interval_ms,
                    (double)g_tfr_fr[w][i].cpu_ms, (double)g_tfr_fr[w][i].gpu_ms, g_tfr_cards[w]);
    fclose(fp);
    printf("perf note: card-table report written to %s (startup %.0f ms, load %.1f)\n", dir,
           startup_ms, load);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    /* DENG-1348: the opt-in gate. With BENCH_GATE_P95_MS set, a workload whose GPU p95 is above it
     * fails; at a load average of 8 or more the gate cannot be trusted and the test skips. */
    const f64 gate = tfr_env_f("BENCH_GATE_P95_MS", 0.0);
    if (gate > 0.0) {
        if (load >= 8.0)
            SKIP("BENCH_GATE_P95_MS: load average >= 8, UNVERIFIED");
        for (u32 w = 0; w < TFR_COUNT; ++w) {
            if (gpu[w].p95 > gate)
                printf("GATE FAIL workload=%s gpu_p95=%.2f > %.2f ms\n", g_tfr_name[w], gpu[w].p95,
                       gate);
            EXPECT_TRUE(gpu[w].p95 <= gate);
        }
    }
}

/* ---- DENG-1320: a stack of near-coplanar cards keeps a stable draw order ------------------------
 * 20 unlit opaque cards (0.3 m, each its own colour) lie in a stack 0.05 mm apart (or coplanar),
 * rotated about the vertical, under a camera 0.5 m above that moves a little every frame, in the
 * forward path (the simple preset, scale 1, no upscaler) at MSAA 1 and 4. DeMeshRenderer.sort_key
 * (here the instance's sort_key array) decides which card shows on top where cards overlap:
 *   A: the keys run against the heights (the lowest card has the highest key, two keys apart:
 *      the bias of a key step, 2^-13 of the distance, is 0.06 mm here, more than the 0.05 mm gap),
 *   B: every card at the same height, a key per card.
 * Over 120 frames of each, every sample point away from a card edge shows the card with the
 * highest key among those covering it (compared to that card drawn alone), and two static frames
 * are byte-identical. Metal only, as the rest of this file. */
#define TFS_CARDS  20u
#define TFS_W      320u
#define TFS_H      240u
#define TFS_FRAMES 120u
#define TFS_HALF   0.15f
#define TFS_MARGIN 0.006f
#define TFS_HEIGHT 0.5f
#define TFS_FOV    0.9f

static void tfs_card_pose(u32 i, f32 *cx, f32 *cy, f32 *yaw) {
    *cx = 0.012f * cosf((f32)i * 1.3f);
    *cy = 0.012f * sinf((f32)i * 1.3f);
    *yaw = (f32)i * 0.31f;
}

static void tfs_place(tfx *f, u32 i, f32 z, i16 key, bool present) {
    f32 cx, cy, yaw;
    tfs_card_pose(i, &cx, &cy, &yaw);
    const de_affine xf = present ? trs((de_vec3){cx, cy, z}, (de_vec3){0, 0, 1}, yaw, 1.0f)
                                 : at(100.0f + (f32)i, 100.0f, 0.0f);
    tfr_move(f, i, xf);
    f->scene.f.instances.sort_key[i] = key;
}

static void tfs_camera(tfx *f, f32 ex, f32 ey, f32 ez) {
    const de_vec3 eye = {ex, ey, ez};
    const de_mat4 view = de_m4_look_at(eye, (de_vec3){ex, ey, 0.0f}, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

static void tfs_read(tfx *f, u8 *dst) {
    const u32 pitch = (TFS_W * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TFS_H,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "card stack read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "card stack read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < TFS_H; ++y)
        memcpy(dst + (u64)y * TFS_W * 4u, m + (u64)y * pitch, TFS_W * 4u);
    de_gpu_buffer_destroy(f->dev, out);
}

/* Checks one frame at camera (ex, ey): each sample point away from every card edge shows the card
 * with the highest key among those covering it. Returns the number of points checked. */
static u32 tfs_check(const u8 *img, const u32 ref[TFS_CARDS], const i16 key[TFS_CARDS], f32 ex,
                     f32 ey, u32 *bad) {
    const f32 hh = TFS_HEIGHT * tanf(TFS_FOV * 0.5f);
    u32 checked = 0;
    for (i32 gy = -8; gy <= 8; ++gy)
        for (i32 gx = -8; gx <= 8; ++gx) {
            const f32 x = 0.02f * (f32)gx, y = 0.02f * (f32)gy;
            i32 top = -1;
            bool ambiguous = false;
            for (u32 i = 0; i < TFS_CARDS; ++i) {
                f32 cx, cy, yaw;
                tfs_card_pose(i, &cx, &cy, &yaw);
                const f32 c = cosf(yaw), s = sinf(yaw);
                const f32 lx = c * (x - cx) + s * (y - cy), ly = -s * (x - cx) + c * (y - cy);
                const f32 inside = TFS_HALF - fmaxf(fabsf(lx), fabsf(ly));
                if (fabsf(inside) < TFS_MARGIN)
                    ambiguous = true;
                if (inside > 0 && (top < 0 || key[i] > key[top]))
                    top = (i32)i;
            }
            if (ambiguous || top < 0)
                continue;
            const f32 px = (f32)TFS_W * 0.5f + (x - ex) / hh * ((f32)TFS_H * 0.5f);
            const f32 py = (f32)TFS_H * 0.5f - (y - ey) / hh * ((f32)TFS_H * 0.5f);
            if (px < 2 || py < 2 || px > (f32)TFS_W - 3 || py > (f32)TFS_H - 3)
                continue;
            const u8 *p = img + ((u64)(u32)py * TFS_W + (u32)px) * 4u;
            u32 got;
            memcpy(&got, p, 4);
            checked++;
            if (got != ref[top] && (*bad)++ < 4u)
                printf("point %.2f,%.2f: got %08x want %08x (card %d)\n", (double)x, (double)y,
                       got, ref[top], top);
        }
    return checked;
}

/* The renderer, the 20 cards (parked at the origin) and the camera, forward path, scale 1. */
static void tfs_open_path(tfx *f, u32 msaa, bool deferred) {
    g_tfb.width = TFS_W;
    g_tfb.height = TFS_H;
    g_tfb.msaa = msaa;
    g_tfb.fif = 2u;
    g_tfb.scale = 1.0f;
    g_tfb.pipelined = false;
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path",
                       (char *)(deferred ? "deferred" : "forward")};
    (void)de_cvar_apply_args(3, cv_args);
    tf_open(f, DE_GPU_METAL);
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = deferred ? DE_RENDER_PATH_DEFERRED : DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    st.dynamic_res_target_ms = 0;
    de_renderer_set_settings(f->r, &st);
    world_init(&f->scene, TFS_CARDS + 4u);
    f->scene_live = true;
    const u32 quad = tf_mesh_plane(f, 1, 1, 0.3f);
    for (u32 i = 0; i < TFS_CARDS; ++i) {
        const u32 m = material_add(0.5f, 0.5f, 0.0f, 0.5f);
        g_mat[m - 1].standard.base_color = (de_vec4){0.15f + 0.04f * (f32)i, 0.9f - 0.04f * (f32)i,
                                                     0.2f + 0.05f * (f32)((i * 7u) % 10u), 1.0f};
        g_mat[m - 1].standard.unlit = true;
        g_mat[m - 1].standard.double_sided = true;
        world_set(&f->scene, i, quad, at(0, 0, 0), m);
    }
    f->camera = (de__rw_view){
        .entity = 100, .camera = {.near_z = 0.05f, .fov_y = TFS_FOV, .exposure_ev100 = 0.0f}};
    tfs_camera(f, 0, 0, TFS_HEIGHT);
    f->scene.f.views = &f->camera;
    f->scene.f.view_count = 1;
    EXPECT_EQ(f->r->msaa_samples, msaa);
}

static void tfs_open(tfx *f, u32 msaa) {
    tfs_open_path(f, msaa, false);
}

/* DENG-1345: the same stack on the deferred (vis-buffer) path; `deferred` picks it. */
static void tfs_run(tfx *f, u32 msaa, bool deferred) {
    tfs_open_path(f, msaa, deferred);

    static u8 img[TFS_W * TFS_H * 4u], img2[TFS_W * TFS_H * 4u];
    u32 ref[TFS_CARDS];
    i16 key[TFS_CARDS];
    /* Each card drawn alone gives its colour. */
    for (u32 c = 0; c < TFS_CARDS; ++c) {
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, 0, i == c);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        memcpy(&ref[c], img + ((u64)(TFS_H / 2u) * TFS_W + TFS_W / 2u) * 4u, 4);
        for (u32 k = 0; k < c; ++k)
            ASSERT_TRUE(ref[k] != ref[c]); /* every card is told apart */
    }
    for (u32 scenario = 0; scenario < 2u; ++scenario) {
        u32 checked = 0, bad = 0;
        for (u32 i = 0; i < TFS_CARDS; ++i) {
            key[i] = scenario == 0u ? (i16)(2u * (TFS_CARDS - 1u - i)) : (i16)i;
            tfs_place(f, i, scenario == 0u ? 0.00005f * (f32)i : 0.0f, key[i], true);
        }
        for (u32 n = 0; n < TFS_FRAMES; ++n) {
            const f32 t = (f32)n;
            const f32 ex = 0.01f * sinf(t * 0.37f), ey = 0.01f * cosf(t * 0.53f);
            tfs_camera(f, ex, ey, TFS_HEIGHT + 0.004f * sinf(t * 0.2f));
            tf_frame(f);
            tfs_read(f, img);
            checked += tfs_check(img, ref, key, ex, ey, &bad);
        }
        printf("card stack %s, MSAA %u: %u points over %u frames, %u wrong\n",
               scenario == 0u ? "A (keys against heights)" : "B (coplanar)", msaa, checked,
               TFS_FRAMES, bad);
        EXPECT_GT(checked, TFS_FRAMES * 50u);
        EXPECT_EQ(bad, 0u);
        /* Static: two identical frames match exactly. */
        tfs_camera(f, 0.004f, -0.003f, TFS_HEIGHT);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        tf_frame(f);
        tfs_read(f, img2);
        EXPECT_EQ(memcmp(img, img2, sizeof img), 0);
    }
    (void)de_cvar_set(de_cvar_find("r.render_path"), "deferred");
}

TEST_F(table_frame, forward_card_stack_order_msaa1_metal, tfx) {
    tfs_run(f, 1u, false);
}

TEST_F(table_frame, forward_card_stack_order_msaa4_metal, tfx) {
    tfs_run(f, 4u, false);
}

TEST_F(table_frame, forward_card_stack_order_deferred_msaa1_metal, tfx) {
    tfs_run(f, 1u, true);
}

TEST_F(table_frame, forward_card_stack_order_deferred_msaa4_metal, tfx) {
    tfs_run(f, 4u, true);
}

/* ---- DENG-1346: a world panel keyed above a keyed card stack stays on top ----------------------
 * The stack of scenario B (coplanar, key = card index, 0..19) with a small opaque DeUiWorldPanel
 * 0.5 mm above it. With key 0 the cards' depth bias (key x 2^-13 of the distance, 1.2 mm for key
 * 19 at 0.5 m) puts them over the panel; with DeUiWorldPanel.sort_key 40 the panel shows over the
 * whole stack. The camera looks at the panel at pitch 0, 30 and 60 degrees. The reference is the
 * panel alone under the same camera: the sample points inside the panel match it exactly, and two
 * static frames are byte-identical. Metal only, as the rest of this file. */
static void tfs_pitch_camera(tfx *f, f32 pitch) {
    const de_vec3 eye = {0.0f, -TFS_HEIGHT * sinf(pitch), TFS_HEIGHT * cosf(pitch)};
    const de_mat4 view = de_m4_look_at(eye, (de_vec3){0, 0, 0}, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

static de_entity tfs_panel(tfx *f, i16 key) {
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->r, .reference_height = TFS_H,
                                         .max_nodes = 16},
                           &f->world_ui),
              (de_result)DE_OK);
    de_ui_attach(f->world_ui, f->ecs);
    de_entity e = {0};
    ASSERT_EQ(de_entity_spawn_with(f->ecs, &f->world_ui->ids.node, 1, &e), DE_OK);
    *(DeUiWorldPanel *)de_entity_add(f->ecs, e, de_component_find(f->ecs, "DeUiWorldPanel")) =
        (DeUiWorldPanel){.size_m = {0.08f, 0.08f},
                         .pixels_per_meter = 256,
                         .depth_test = true,
                         .sort_key = key};
    *(DeUiStyle *)de_entity_add(f->ecs, e, f->world_ui->ids.style) =
        (DeUiStyle){.background = {1.0f, 0.0f, 1.0f, 1.0f}, .opacity = 1};
    DeTransform t = de_transform_identity();
    t.position = (de_dvec3){0, 0, 0.0005};
    *(DeTransform *)de_entity_add(f->ecs, e, f->world_ui->hierarchy.transform) = t;
    for (u32 i = 0; i < 2; ++i)
        ASSERT_EQ(de_world_run_schedule(f->ecs, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
    return e;
}

#define TFS_PANEL_PTS 9u
static void tfs_panel_points(const u8 *img, u32 out[TFS_PANEL_PTS]) {
    u32 n = 0;
    for (i32 dy = -1; dy <= 1; ++dy)
        for (i32 dx = -1; dx <= 1; ++dx)
            memcpy(&out[n++], img + (((i64)TFS_H / 2 + 6 * dy) * TFS_W + (i64)TFS_W / 2 + 6 * dx) * 4,
                   4);
}

static u32 tfs_panel_scenario(tfx *f, i16 key, const f32 pitch[3], bool expect_on_top) {
    static u8 img[TFS_W * TFS_H * 4u], img2[TFS_W * TFS_H * 4u];
    u32 wrong = 0;
    for (u32 pi = 0; pi < 3u; ++pi) {
        tfs_pitch_camera(f, pitch[pi]);
        /* The panel alone. */
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, (i16)i, false);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        u32 ref[TFS_PANEL_PTS], got[TFS_PANEL_PTS];
        tfs_panel_points(img, ref);
        /* The stack under it. */
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, (i16)i, true);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        tfs_panel_points(img, got);
        for (u32 k = 0; k < TFS_PANEL_PTS; ++k)
            wrong += got[k] != ref[k];
        tf_frame(f);
        tfs_read(f, img2);
        EXPECT_EQ(memcmp(img, img2, sizeof img), 0);
    }
    printf("panel key %d over the stack: %u of %u points are not the panel\n", (int)key, wrong,
           3u * TFS_PANEL_PTS);
    if (expect_on_top)
        EXPECT_EQ(wrong, 0u);
    return wrong;
}

static void tfs_panel_run(tfx *f, i16 key, bool expect_on_top) {
    tfs_open(f, 1u);
    (void)tfs_panel(f, key);
    const f32 pitch[3] = {0.0f, 0.5236f, 1.0472f};
    const u32 wrong = tfs_panel_scenario(f, key, pitch, expect_on_top);
    if (!expect_on_top) /* the control: without a key the cards do win, so the test can fail */
        EXPECT_TRUE(wrong > 0u);
    (void)de_cvar_set(de_cvar_find("r.render_path"), "deferred");
}

TEST_F(table_frame, forward_panel_key_over_card_stack_metal, tfx) {
    tfs_panel_run(f, 40, true);
}

TEST_F(table_frame, forward_panel_without_key_loses_to_card_stack_metal, tfx) {
    tfs_panel_run(f, 0, false);
}
