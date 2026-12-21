/* materials_scenes.c — the materials gallery golden scenes (DENG-307, SPEC §19.2, §23, §12.6,
 * §12.7). One of the three Milestone 1 reference scenes; S20 (DENG-278) reuses it, so the scene
 * names and tests/golden/materials/ stay where they are.
 *
 *   materials_gallery_ibl     every material layer (rows: metallic x roughness; IOR, specular
 *                             and emissive strength; clearcoat and sheen; anisotropy and
 *                             iridescence; transmission, volume, diffuse transmission,
 *                             subsurface, Unlit, alpha mask and blend) lit by a sky environment
 *   materials_gallery_lights  the same gallery lit by a sun, a point, a spot, a rect and a disk
 *                             light in physical units, no environment
 *   materials_furnace         white spheres (dielectric and metal, three roughnesses each) in a
 *                             uniform environment: an objective check in C that every sphere's
 *                             interior is the environment's radiance x exposure within 2 %
 *   materials_khr_samples     procedural stand-ins for five Khronos glTF sample models
 *                             (assets/LICENSES.md)
 *   materials_graph           a material graph asset (DENG-770: value noise between two
 *                             roughness parameters, a tint and a metal parameter), cooked into a
 *                             registered material model, next to the Standard material of its
 *                             mean parameters, under the sky
 *   materials_triplanar       a triplanar checker (a material graph) on a sphere without UVs
 *                             (DENG-771): the footprint comes from the world-position
 *                             derivatives, so the projections blend without mip seams
 *
 * Each scene runs the engine as a game does: a type registry, an ECS world, a task system, the
 * asset system in SOURCE mode over tests/golden/materials/assets/ (assets.toml; the importers
 * cook the glTF meshes, PNG and EXR textures, `.mat.toml` materials and `.scene.toml` scenes on
 * load, through a per-backend cook cache in the build tree), and the renderer on the harness's
 * device. The scene asset is instantiated (de_prefab_instantiate); its camera (entity 0x1, the
 * first root) is bound to a render-to-texture view of the harness target's size (RGBA8 sRGB, so
 * the bytes are the sRGB values the harness compares). The models load first (the scenes name
 * their meshes, sub-assets the asset system knows once a model is in), then the scene with its
 * materials, textures and environment. Frames run (r.pipelined 0; the kick also flushes the GPU
 * uploads the loads wait for) until the image settles: no pixel changes for three frames in a
 * row, also under Metal shader validation (DENG-430). The last image is copied into the harness
 * target.
 *
 * DENG-431 applies coat, sheen and film to the shared IBL path. The additional layer furnace
 * checks actual coat1, sheen1 and combined white spheres with the same 2 % energy limit.
 * Remaining gaps: rough transmission darkens (single scattering, DENG-301); transparents
 * draw LOD 0 (DENG-305).
 *
 * Golden determinism: fixed EV100 on each scene's DeCamera (no auto exposure), a fixed camera,
 * output.basic (DENG-304) as the output stage, no temporal effect. assets/gen_assets.py writes
 * every asset; docs/testing/golden.md has the references and thresholds.
 */
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "golden.h"
#include "../rt/rt_golden.h"

#include <dengine/de_asset.h>
#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_ecs.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>
#include <dengine/de_task.h>

#include "render/components_internal.h"
#include "render/pathtracer/pt_internal.h"
#include "render/renderer_internal.h"
#include "render/passes/vis/vis_stages.h"
#include "render/views_internal.h"
#include "render/world/render_world.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MG_LOAD_WAIT_NS  (300ull * 1000000000ull) /* the first run cooks every asset */
#define MG_FRAME_WAIT_NS (120ull * 1000000000ull)
#define MG_MIN_FRAMES    6u   /* frames before the image may count as settled */
#define MG_MAX_FRAMES    240u /* the image must settle before this */
#define MG_SETTLED       3u   /* consecutive frames in which no pixel changes */
/* Furnace: the environment's radiance (1 nit x intensity 1) times the exposure of EV100 0. */
#define MG_FURNACE_EXPECTED  (1.0 / 1.2)
#define MG_FURNACE_TOLERANCE 0.02
#define MG_FURNACE_ERODE     3 /* pixels from a sphere's silhouette that are not checked */

/* The runtime cooks sources on load (SOURCE mode) only with the importers: Debug and Dev builds
 * with the tools (DE_HAS_COOKER). */
#if defined(DE_HAS_COOKER) && DE_HAS_COOKER
#define MG_RUNTIME_COOKS 1
#else
#define MG_RUNTIME_COOKS 0
#endif

typedef struct mg_opts {
    const char *scene; /**< the scene asset */
    bool furnace;      /**< check the furnace in C */
    bool path_tracer;
    const char *extra_manifest;
    u32 samples;
    u32 rt_effect;
    bool base_fallback;
    bool layered; /**< register the layered model before the scene loads (DENG-1011) */
} mg_opts;

#if DE_GOLDEN_COOK && MG_RUNTIME_COOKS

/* The gallery's models (assets.toml): each scene names their meshes. */
#define MG_MODEL_COUNT 5u
static const char *const k_models[MG_MODEL_COUNT] = {"mesh/sphere", "mesh/card", "mesh/box",
                                                     "mesh/cylinder", "mesh/sphere_nouv"};

typedef struct mg {
    de_golden_ctx *ctx;
    bool rt_golden;
    void *rt_state;
    de_task_system *tasks;
    de_type_registry *types;
    de_world *world;
    de_asset_system *assets;
    de_renderer *r;
    de_gpu_texture target;
    de_gpu_buffer rb;
    de_gpu_fence fence;
    u64 fence_value;
    de_view view;
    de_load_handle scene_load;
    de_load_handle model_load[MG_MODEL_COUNT];
    u32 pitch;
    u8 *now, *prev;
    bool saved_refraction, refraction_changed;
} mg;

static void mg_cvar(const char *name, const char *value) {
    const de_cvar cv = de_cvar_find(name);
    if (DE_HANDLE_VALID(cv))
        (void)de_cvar_set(cv, value);
    de_error_clear();
}

static const char *mg_err(void) {
    const de_error *e = de_error_last();
    return e != NULL ? e->message : "?";
}

static const char *mg_backend_dir(de_gpu_backend b) {
    switch (b) {
    case DE_GPU_METAL:
        return "metal";
    case DE_GPU_VULKAN:
        return "vulkan";
    case DE_GPU_D3D12:
        return "d3d12";
    default:
        return "other";
    }
}

/* The mounts: the assets read-only as "galmat", the cook cache writable as "galcache" (CMake
 * makes the directory). */
static bool mg_mount(de_golden_ctx *ctx) {
    static bool mounted;
    if (mounted)
        return true;
    if (de_fs_mount("galmat", DE_GOLDEN_MATERIALS_ASSETS, 0, 0) != DE_OK) {
        de_golden_fail(ctx, "mounting %s: %s", DE_GOLDEN_MATERIALS_ASSETS, mg_err());
        return false;
    }
    if (de_fs_mount("galcache", DE_GOLDEN_MATERIALS_CACHE, DE_MOUNT_WRITABLE, 0) != DE_OK) {
        de_golden_fail(ctx, "mounting %s: %s", DE_GOLDEN_MATERIALS_CACHE, mg_err());
        return false;
    }
    mounted = true;
    return true;
}

/* One frame of the game loop: the asset update, PostUpdate, Extract and the kick (r.pipelined 0:
 * the frame is rendered and submitted at once). */
static bool mg_frame(mg *m) {
    de_asset_system_update(m->assets, NULL);
    de_result r = de_world_run_schedule(m->world, DE_SCHEDULE_POST_UPDATE,
                                        m->rt_golden ? 0.0f : 1.0f / 60.0f, 0.0f);
    if (r == DE_OK)
        r = de_world_run_schedule(m->world, DE_SCHEDULE_EXTRACT, m->rt_golden ? 0.0f : 1.0f / 60.0f,
                                  0.0f);
    if (r == DE_OK)
        r = de__render_extract_and_kick(m->r, m->world);
    if (r != DE_OK) {
        de_golden_fail(m->ctx, "frame: %s", mg_err());
        return false;
    }
    return true;
}

/* Reads the view's target into m->now on a submission of its own (queue order puts it after the
 * frame), and waits. The view leaves its target in DE_ACCESS_SHADER_READ; so does this. */
static bool mg_read(mg *m) {
    de_golden_ctx *ctx = m->ctx;
    de_gpu_cmd *c = de_gpu_cmd_begin(ctx->device, DE_QUEUE_GRAPHICS, "materials readback");
    if (c == NULL) {
        de_golden_fail(ctx, "readback command list: %s", mg_err());
        return false;
    }
    de_gpu_barrier b = {
        .texture = m->target, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(c, &b, 1);
    de_gpu_cmd_copy_texture_to_buffer(c, m->rb, 0, m->pitch, m->target, 0, 0);
    b.before = DE_ACCESS_COPY_SRC;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(c, &b, 1);
    const u64 v = ++m->fence_value;
    const de_gpu_submit s = {.cmds = &c, .cmd_count = 1, .signal = m->fence, .signal_value = v};
    if (de_gpu_queue_submit(ctx->device, DE_QUEUE_GRAPHICS, &s) != DE_OK ||
        de_gpu_fence_wait(ctx->device, m->fence, v, MG_FRAME_WAIT_NS) != DE_OK) {
        de_golden_fail(ctx, "readback: %s", mg_err());
        return false;
    }
    const u8 *src = (const u8 *)de_gpu_buffer_map(ctx->device, m->rb);
    if (src == NULL) {
        de_golden_fail(ctx, "readback map: %s", mg_err());
        return false;
    }
    memcpy(m->now, src, (size_t)m->pitch * ctx->height);
    return true;
}

/* Pixels of m->now that differ from m->prev by more than one code value in a channel. */
static u32 mg_changed(const mg *m) {
    u32 changed = 0;
    const size_t n = (size_t)m->pitch * m->ctx->height;
    for (size_t i = 0; i < n; i += 4) {
        bool moved = false;
        for (u32 c = 0; c < 3; ++c) {
            const int d = (int)m->now[i + c] - (int)m->prev[i + c];
            moved |= d > 1 || d < -1;
        }
        changed += moved ? 1u : 0u;
    }
    return changed;
}

static f64 mg_srgb_to_linear(u8 v) {
    const f64 c = (f64)v / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

/* The furnace: every pixel at least MG_FURNACE_ERODE pixels inside a sphere's silhouette (the
 * background is black) must be MG_FURNACE_EXPECTED within MG_FURNACE_TOLERANCE, per channel. */
static void mg_check_furnace(mg *m) {
    de_golden_ctx *ctx = m->ctx;
    const u32 w = ctx->width, h = ctx->height;
    u8 *cover = (u8 *)calloc((size_t)w * h, 1);
    if (cover == NULL) {
        de_golden_fail(ctx, "out of memory");
        return;
    }
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) {
            const u8 *p = m->now + (size_t)y * m->pitch + (size_t)x * 4u;
            cover[(size_t)y * w + x] = (p[0] | p[1] | p[2]) > 8u;
        }
    u32 checked = 0, bad = 0;
    f64 lo = 1e9, hi = -1e9;
    const i32 e = MG_FURNACE_ERODE;
    for (i32 y = e; y < (i32)h - e; ++y)
        for (i32 x = e; x < (i32)w - e; ++x) {
            bool inside = true;
            for (i32 dy = -e; dy <= e && inside; ++dy)
                for (i32 dx = -e; dx <= e && inside; ++dx)
                    inside = cover[(size_t)(y + dy) * w + (size_t)(x + dx)] != 0;
            if (!inside)
                continue;
            const u8 *p = m->now + (size_t)y * m->pitch + (size_t)x * 4u;
            checked++;
            bool ok = true;
            for (u32 c = 0; c < 3; ++c) {
                const f64 v = mg_srgb_to_linear(p[c]);
                lo = v < lo ? v : lo;
                hi = v > hi ? v : hi;
                ok &= fabs(v - MG_FURNACE_EXPECTED) <= MG_FURNACE_TOLERANCE * MG_FURNACE_EXPECTED;
            }
            if (!ok && bad++ < 4)
                printf("  furnace: pixel %d,%d = %u %u %u (linear %.4f %.4f %.4f), expected %.4f\n",
                       x, y, p[0], p[1], p[2], mg_srgb_to_linear(p[0]), mg_srgb_to_linear(p[1]),
                       mg_srgb_to_linear(p[2]), MG_FURNACE_EXPECTED);
        }
    free(cover);
    printf("  furnace: %u interior pixels, linear %.4f .. %.4f (expected %.4f +- %.0f %%), %u "
           "outside\n",
           checked, lo, hi, MG_FURNACE_EXPECTED, MG_FURNACE_TOLERANCE * 100.0, bad);
    if (checked < 1000u)
        de_golden_fail(ctx, "furnace: only %u interior sphere pixels", checked);
    else if (bad != 0)
        de_golden_fail(ctx,
                       "furnace: %u of %u interior pixels differ from %.4f by more than "
                       "%.0f %% (range %.4f .. %.4f)",
                       bad, checked, MG_FURNACE_EXPECTED, MG_FURNACE_TOLERANCE * 100.0, lo, hi);
}

/* Waits for load `h` (asset `what`), running frames (the asset update, and the kick that
 * flushes the renderer's uploads); fails the scene on an error or
 * when MG_LOAD_WAIT_NS have passed since `t0`. */
static bool mg_wait(mg *m, de_load_handle h, const char *what, u64 t0) {
    de_load_state st = DE_LOAD_PENDING;
    while (de_time_now_ns() - t0 < MG_LOAD_WAIT_NS) {
        st = de_asset_wait(m->assets, h, 20ull * 1000000ull);
        if (st == DE_LOAD_READY || st == DE_LOAD_FAILED || st == DE_LOAD_PARTIAL ||
            st == DE_LOAD_CANCELLED)
            break;
        if (!mg_frame(m)) /* the renderer's frames flush the GPU uploads loads wait for */
            return false;
    }
    if (st == DE_LOAD_READY)
        return true;
    de_load_info info;
    memset(&info, 0, sizeof info);
    (void)de_asset_status(m->assets, h, &info);
    de_golden_fail(m->ctx, "loading %s: %s", what,
                   info.first_error != DE_OK ? info.first_error_msg : "timed out");
    return false;
}

static void mg_close(mg *m) {
    if (m->rt_state) {
        de__golden_rt_finish(m->rt_state);
        m->rt_state = NULL;
    }
    if (m->r != NULL)
        de__render_world_wait_idle(m->r);
    if (m->refraction_changed)
        mg_cvar("r.refraction", m->saved_refraction ? "1" : "0");
    if (m->assets != NULL && DE_HANDLE_VALID(m->scene_load))
        de_asset_release(m->assets, m->scene_load);
    for (u32 i = 0; m->assets != NULL && i < MG_MODEL_COUNT; ++i)
        if (DE_HANDLE_VALID(m->model_load[i]))
            de_asset_release(m->assets, m->model_load[i]);
    /* The order of the engine's own teardown (the material instances test): the asset system,
     * then the renderer (waits for the GPU), then the world. */
    if (m->assets != NULL)
        de_asset_system_destroy(m->assets);
    if (m->r != NULL)
        de_renderer_destroy(m->r);
    if (m->world != NULL)
        de_world_destroy(m->world);
    if (m->types != NULL)
        de_type_registry_destroy(m->types);
    if (m->tasks != NULL)
        de_task_system_destroy(m->tasks);
    de_gpu_device *d = m->ctx->device;
    if (DE_HANDLE_VALID(m->fence))
        de_gpu_fence_destroy(d, m->fence);
    if (DE_HANDLE_VALID(m->rb))
        de_gpu_buffer_destroy(d, m->rb);
    if (DE_HANDLE_VALID(m->target))
        de_gpu_texture_destroy(d, m->target);
    free(m->now);
    free(m->prev);
    mg_cvar("r.pipelined", "1");
}

/* PT references must exercise actual primary geometry/materials, not an empty environment. */
static bool mg_pt_guides(mg *m) {
    de__pt_info info;
    if (!de__pt_get(m->r, m->view, &info))
        return false;
    u32 pitch = (m->ctx->width * 16 + 255u) & ~255u;
    u64 bytes = (u64)pitch * m->ctx->height;
    de_gpu_buffer rb =
        de_gpu_buffer_create(m->ctx->device, &(de_gpu_buffer_desc){.size = bytes * 3,
                                                                   .usage = DE_USAGE_COPY_DST,
                                                                   .memory = DE_MEM_READBACK});
    if (!rb.id)
        return false;
    de_gpu_cmd *cmd =
        de_gpu_cmd_begin(m->ctx->device, DE_QUEUE_GRAPHICS, "PT golden actual AOV coverage");
    de_gpu_texture guides[] = {info.depth, info.normal, info.material};
    for (u32 i = 0; i < 3; ++i) {
        de_gpu_barrier b = {
            .texture = guides[i], .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
        de_gpu_cmd_barriers(cmd, &b, 1);
        de_gpu_cmd_copy_texture_to_buffer(cmd, rb, i * bytes, pitch, guides[i], 0, 0);
        b.before = DE_ACCESS_COPY_SRC;
        b.after = DE_ACCESS_SHADER_READ;
        de_gpu_cmd_barriers(cmd, &b, 1);
    }
    de_result result = de_gpu_queue_submit(m->ctx->device, DE_QUEUE_GRAPHICS,
                                           &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1});
    de_gpu_wait_idle(m->ctx->device);
    const u8 *mapped = de_gpu_buffer_map(m->ctx->device, rb);
    u32 hit = 0, ids[64] = {0}, count = 0;
    float minimum[3] = {1, 1, 1}, maximum[3] = {-1, -1, -1};
    if (result == DE_OK && mapped)
        for (u32 y = 0; y < info.height; ++y)
            for (u32 x = 0; x < info.width; ++x) {
                const float *depth = (const float *)(mapped + (u64)y * pitch);
                if (!(depth[x] > 0))
                    continue;
                ++hit;
                const float *normal = (const float *)(mapped + bytes + (u64)y * pitch) + x * 4,
                            *material =
                                (const float *)(mapped + bytes * 2 + (u64)y * pitch) + x * 2;
                u32 id = (u32)material[0] | ((u32)material[1] << 16);
                bool seen = false;
                for (u32 i = 0; i < count; ++i)
                    seen |= ids[i] == id;
                if (!seen && count < 64)
                    ids[count++] = id;
                for (u32 c = 0; c < 3; ++c) {
                    minimum[c] = fminf(minimum[c], normal[c]);
                    maximum[c] = fmaxf(maximum[c], normal[c]);
                }
            }
    float span =
        fmaxf(maximum[0] - minimum[0], fmaxf(maximum[1] - minimum[1], maximum[2] - minimum[2]));
    printf(
        "  PT actual first-hit guides: %u geometry pixels, %u distinct materials, normal span %g\n",
        hit, count, span);
    de_gpu_buffer_destroy(m->ctx->device, rb);
    if (hit < info.width * info.height / 50 || count < 2 || span < .1f) {
        de_golden_fail(m->ctx, "PT reference lacks meaningful primary geometry/material coverage");
        return false;
    }
    return true;
}

static void mg_run(de_golden_ctx *ctx, const mg_opts *o) {
    if (o->rt_effect && !o->base_fallback &&
        (getenv("DE_RT_GOLDEN_FORCE_UNSUPPORTED") ||
         (getenv("CI") && (!getenv("DE_RT_GOLDEN_SELF_HOSTED") ||
                           strcmp(getenv("DE_RT_GOLDEN_SELF_HOSTED"), "1") != 0)) ||
         ctx->caps->raytracing != DE_RT_HARDWARE || !ctx->caps->ray_query)) {
        de_golden_skip(ctx, "RT goldens require hardware RT and explicit self-hosted CI opt-in");
        return;
    }
    if (o->path_tracer && !ctx->caps->rt_pipelines) {
        de_golden_skip(ctx, "RT pipelines unavailable");
        return;
    }
    if (!ctx->caps->base_tier_ok) {
        de_golden_skip(ctx, "below the Base tier (the renderer needs it): %s",
                       ctx->caps->base_tier_reason);
        return;
    }
    if (ctx->format != DE_FMT_RGBA8_UNORM || (ctx->width * 4u) % 256u != 0u) {
        de_golden_fail(ctx,
                       "scenes.toml: %s needs format rgba8 and a width that is a multiple "
                       "of 64",
                       o->scene);
        return;
    }
    if (!mg_mount(ctx))
        return;
    mg m;
    memset(&m, 0, sizeof m);
    m.ctx = ctx;
    m.rt_golden = o->rt_effect != 0;
    m.pitch = ctx->width * 4u;
    const size_t bytes = (size_t)m.pitch * ctx->height;
    m.now = (u8 *)calloc(bytes, 1);
    m.prev = (u8 *)calloc(bytes, 1);
    de_fp_env_init_thread();
    char cache[96];
    snprintf(cache, sizeof cache, "galcache:/%s", mg_backend_dir(ctx->backend));
    if (!de_path_exists(cache))
        (void)de_dir_create(cache);
    if (m.now == NULL || m.prev == NULL ||
        de_task_system_create(&(de_task_system_desc){.worker_count = 2}, &m.tasks) != DE_OK ||
        de_type_registry_create(NULL, &m.types) != DE_OK ||
        de_world_create(&(de_world_desc){.types = m.types, .tasks = m.tasks}, &m.world) != DE_OK ||
        de_asset_system_create(&(de_asset_system_desc){.tasks = m.tasks,
                                                       .io_threads = 1,
                                                       .cache_dir = cache,
                                                       .staging_ring_bytes = 32u << 20,
                                                       .types = m.types},
                               &m.assets) != DE_OK ||
        de_renderer_create(
            &(de_renderer_desc){.device = ctx->device, .assets = m.assets, .types = m.types},
            &m.r) != DE_OK) {
        de_golden_fail(ctx, "setting up the engine: %s", mg_err());
        mg_close(&m);
        return;
    }
    const de__vis_shared *vis = de__views_vis(m.r);
    if (vis == NULL || !vis->enabled) {
        de_golden_skip(ctx, "the vis frame is off in this build: %s",
                       vis != NULL ? vis->why : "no vis frame");
        mg_close(&m);
        return;
    }
    m.saved_refraction = de_cvar_bool(de_cvar_find("r.refraction"));
    m.refraction_changed = true;
    mg_cvar(
        "r.refraction",
        "0"); /* Historical S14 same-pixel transmission; S15 has independent physical references. */
    de_renderer_attach(m.r, m.world);
    mg_cvar("r.pipelined", "0");
    /* Vulkan: one command list per submission (CI's VVL 1.3.275 checks bindless accesses against
     * the layouts at the end of each list; DENG-235, DENG-427). */
    if (ctx->backend == DE_GPU_VULKAN)
        mg_cvar("r.rg_record_cost", "1048576");
    de_render_settings rs = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    rs.upscaler = DE_UPSCALE_NONE; /* Preserve the spatial material/IBL reference transform. */
    /* These S14 references isolate materials and IBL. Stochastic screen-space reflections
     * have independent CPU/G-buffer references and temporal tests in test_render_ssr. */
    rs.reflections = DE_QUALITY_OFF;
    rs.gi = DE_QUALITY_OFF;      /* S14 materials/IBL references; S15 validates GI independently. */
    rs.shadows = DE_QUALITY_OFF; /* Preserve S14 materials/IBL scope; CSM has S15 GPU references. */
    rs.ao = DE_QUALITY_OFF;      /* Preserve S14 scope; GTAO has independent S15 acceptance. */
    if (o->path_tracer) {
        rs.tier = DE_TIER_RT;
        rs.path_tracer = true;
        rs.path_max_bounces = 8;
        mg_cvar("r.pt.golden", "1");
        mg_cvar("r.pt.seed", "0");
        mg_cvar("r.pt.final_denoise", "0");
        mg_cvar("r.pt.max_samples", "0");
    }
    de_renderer_set_settings(m.r, &rs);

    m.target = de_gpu_texture_create(
        ctx->device, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_SRGB,
                                            .width = ctx->width,
                                            .height = ctx->height,
                                            .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                     DE_USAGE_COPY_SRC,
                                            .name = "materials gallery"});
    m.rb = de_gpu_buffer_create(ctx->device, &(de_gpu_buffer_desc){.size = (u64)bytes,
                                                                   .usage = DE_USAGE_COPY_DST,
                                                                   .memory = DE_MEM_READBACK,
                                                                   .name = "materials readback"});
    m.fence = de_gpu_fence_create(ctx->device, 0);
    if (DE_HANDLE_VALID(m.target))
        m.view = de_view_create(m.r, &(de_view_desc){.target = m.target, .name = "gallery"});
    if (!DE_HANDLE_VALID(m.target) || !DE_HANDLE_VALID(m.rb) || !DE_HANDLE_VALID(m.fence) ||
        !DE_HANDLE_VALID(m.view)) {
        de_golden_fail(ctx, "the gallery view: %s", mg_err());
        mg_close(&m);
        return;
    }

    /* Cooked layered materials render as Standard until the model is registered (DENG-1011). */
    if (o->layered && !DE_HANDLE_VALID(de_material_model_layered(m.r))) {
        de_golden_fail(ctx, "the layered model: %s", mg_err());
        mg_close(&m);
        return;
    }

    /* The scene: its meshes, materials, textures and environment load (and cook) as its
     * dependencies before it is READY. */
    if (de_asset_manifest_load(m.assets, "galmat:/assets.toml") != DE_OK) {
        de_golden_fail(ctx, "assets.toml: %s", mg_err());
        mg_close(&m);
        return;
    }
    /* The models first: their meshes are sub-assets (`<model>#<mesh>`), which the asset system
     * knows once the model is in, and the scenes name them. */
    const u64 t0 = de_time_now_ns();
    for (u32 i = 0; i < MG_MODEL_COUNT; ++i) {
        m.model_load[i] = de_asset_load(m.assets, de_asset_id_from(k_models[i]), 0);
        if (!mg_wait(&m, m.model_load[i], k_models[i], t0)) {
            mg_close(&m);
            return;
        }
    }
    if (o->extra_manifest && de_asset_manifest_load(m.assets, o->extra_manifest) != DE_OK) {
        de_golden_fail(ctx, "PT manifest: %s", mg_err());
        mg_close(&m);
        return;
    }
    const de_asset_id id = de_asset_id_from(o->scene);
    m.scene_load = de_asset_load(m.assets, id, 0);
    if (!mg_wait(&m, m.scene_load, o->scene, t0)) {
        mg_close(&m);
        return;
    }
    printf("  %s ready after %.1f s\n", o->scene, (f64)(de_time_now_ns() - t0) / 1e9);
    de_entity cam = DE_ENTITY_NULL;
    if (de_prefab_instantiate(m.assets, m.world, de_asset_scene(m.assets, id), DE_ENTITY_NULL,
                              &cam) != DE_OK) {
        de_golden_fail(ctx, "instantiating %s: %s", o->scene, mg_err());
        mg_close(&m);
        return;
    }
    const DeRenderComponents *ids = de__render_components(m.world);
    DeCamera *camera = ids != NULL && de_entity_alive(m.world, cam)
                           ? (DeCamera *)de_entity_get(m.world, cam, ids->camera)
                           : NULL;
    if (camera == NULL) {
        de_golden_fail(ctx, "%s: entity 0x1 (the first root) has no DeCamera", o->scene);
        mg_close(&m);
        return;
    }
    if (o->rt_effect) {
        de_view_destroy(m.r, m.view);
        m.view = de_view_create(
            m.r, &(de_view_desc){.target = m.target, .name = "RT golden fresh history"});
        if (!m.view.id) {
            de_golden_fail(ctx, "fresh RT view");
            mg_close(&m);
            return;
        }
        m.rt_state = de__golden_rt_prepare(ctx, m.r, m.view, o->rt_effect, o->base_fallback);
    }
    camera->view = m.view;
    /* Pre-S18 references use the original clamp transfer, independently of game defaults. */
    camera->tonemapper = de_tonemapper_builtin(m.r, DE_TM_NONE);

    /* Frames until the image settles: no pixel changes by more than one code value (light-list
     * order comes from atomics, so the last bit may flicker) for MG_SETTLED frames in a row. Before
     * DENG-430 textured surfaces flickered here under Metal shader validation. */
    if (o->rt_effect) {
        for (u32 sample = 0; sample < 32; ++sample) {
            de__golden_rt_sample(sample);
            if (!mg_frame(&m)) {
                mg_close(&m);
                return;
            }
        }
        de_gpu_wait_idle(ctx->device);
        if (!mg_read(&m)) {
            mg_close(&m);
            return;
        }
        u32 lit = 0, chromatic = 0;
        for (size_t i = 0; i < bytes; i += 4) {
            if (m.now[i] || m.now[i + 1] || m.now[i + 2])
                ++lit;
            if (m.now[i] != m.now[i + 1] || m.now[i + 1] != m.now[i + 2])
                ++chromatic;
        }
        printf("  RT golden fixed32 dt0: lit=%u chromatic=%u pixels=%u\n", lit, chromatic,
               ctx->width * ctx->height);
        if (lit < ctx->width * ctx->height / 10)
            de_golden_fail(ctx, "RT golden nonvacuity: fewer than 10%% lit pixels");
    } else if (o->path_tracer) {
        for (u32 sample = 0; sample < o->samples; ++sample)
            if (!mg_frame(&m)) {
                mg_close(&m);
                return;
            }
        de_gpu_wait_idle(ctx->device);
        if (de_renderer_path_samples(m.r, m.view) != o->samples) {
            de_golden_fail(ctx, "PT sample progression: %u expected %u",
                           de_renderer_path_samples(m.r, m.view), o->samples);
            mg_close(&m);
            return;
        }
        if (!mg_read(&m) || !mg_pt_guides(&m)) {
            mg_close(&m);
            return;
        }
        printf("  PT golden %s: %u actual samples, fixed seed0, exposure1, final denoise OFF\n",
               o->scene, o->samples);
    } else {
        u32 settled = 0, k = 0, changed = 0;
        for (; k < MG_MAX_FRAMES && settled < MG_SETTLED; ++k) {
            if (!mg_frame(&m) || !mg_read(&m)) {
                mg_close(&m);
                return;
            }
            changed = k > 0 ? mg_changed(&m) : ctx->width * ctx->height;
            settled = k >= MG_MIN_FRAMES && changed == 0u ? settled + 1u : 0u;
            u8 *t = m.prev;
            m.prev = m.now;
            m.now = t;
        }
        /* m.prev holds the last image. */
        u8 *last = m.prev;
        m.prev = m.now;
        m.now = last;
        printf("  %s settled after %u frames (%u pixels changed in the last one)\n", o->scene, k,
               changed);
        if (settled < MG_SETTLED) {
            de_golden_fail(ctx, "%s: the image did not settle in %u frames", o->scene,
                           MG_MAX_FRAMES);
            mg_close(&m);
            return;
        }
    }
    if (o->furnace)
        mg_check_furnace(&m);

    /* Into the harness target through an UPLOAD buffer the harness owns. */
    const de_gpu_buffer up =
        de_golden_upload_buffer(ctx, m.now, (u64)bytes, DE_USAGE_COPY_SRC, "materials pixels");
    if (DE_HANDLE_VALID(up)) {
        de_golden_target_barrier(ctx, DE_ACCESS_COPY_DST);
        de_gpu_cmd_copy_buffer_to_texture(ctx->cmd, ctx->target, 0, 0, up, 0, m.pitch);
    }
    mg_close(&m);
}

#else /* !(DE_GOLDEN_COOK && MG_RUNTIME_COOKS) */

static void mg_run(de_golden_ctx *ctx, const mg_opts *o) {
    (void)o;
    de_golden_skip(ctx, "this build's asset system cannot cook sources (Release and Shipping have "
                        "no importers; DE_HAS_COOKER): the gallery's assets are cooked on load");
}

#endif

DE_GOLDEN_SCENE(materials_gallery_ibl) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/gallery_ibl"});
}

DE_GOLDEN_SCENE(materials_gallery_lights) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/gallery_lights"});
}

DE_GOLDEN_SCENE(materials_furnace) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/furnace", .furnace = true});
}

/* DENG-1011: white metal spheres (top row Standard, bottom row the layered model: a black
 * dielectric base under one full white metal layer) in a uniform environment cooked at a
 * production size (256 px). Image-based specular is the only light on the metal, so every sphere
 * must render the furnace value; a sphere that loses its prefiltered specular, or a layer that
 * drops its metal, renders dark. */
DE_GOLDEN_SCENE(materials_metal_furnace) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/metal_furnace", .furnace = true, .layered = true});
}

DE_GOLDEN_SCENE(materials_khr_samples) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/khr_samples"});
}

DE_GOLDEN_SCENE(materials_graph) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/graph"});
}

DE_GOLDEN_SCENE(materials_triplanar) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/triplanar"});
}

DE_GOLDEN_SCENE(materials_layers_furnace) {
    mg_run(ctx, &(mg_opts){.scene = "scenes/layers_furnace", .furnace = true});
}

/* Shared original S14 asset loader, selected from the S17 scene registration without copying
 * assets. */
void de__golden_pathtracer_assets(de_golden_ctx *ctx, bool cornell) {
    if (cornell && de_fs_mount("ptref", DE_GOLDEN_PT_ASSETS, 0, 0) != DE_OK) {
        de_golden_fail(ctx, "PT assets mount failed");
        return;
    }
    mg_opts o = {.scene = cornell ? "pt/cornell" : "scenes/furnace",
                 .path_tracer = true,
                 .extra_manifest = cornell ? "ptref:/assets.toml" : NULL,
                 .samples = 4096};
    mg_run(ctx, &o);
#if DE_GOLDEN_COOK && MG_RUNTIME_COOKS
    mg_cvar("r.pt.golden", "0");
    mg_cvar("r.pt.final_denoise", "0");
#endif
}

void de__golden_rt_assets(de_golden_ctx *ctx, const char *scene, u32 effect, bool base) {
    static bool mounted;
    if (!mounted) {
        if (de_fs_mount("rtgold", DE_GOLDEN_RT_ASSETS, 0, 0) != DE_OK) {
            de_golden_fail(ctx, "RT asset mount");
            return;
        }
        mounted = true;
    }
    mg_run(ctx, &(mg_opts){.scene = scene,
                           .extra_manifest = "rtgold:/rt/assets/assets.toml",
                           .rt_effect = effect,
                           .base_fallback = base});
}
