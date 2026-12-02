/*
 * test_views.c: views and the per-view frame pipeline (DENG-176; SPEC §12.4, §12.5, §12.9,
 * §20.1). Executable test_views, CTest names views.<test>.
 *
 * Null backend (every host): the main view and camera binding, split screen (two graph
 * instances), render to texture consumed in the same frame (order), independent render scales,
 * the compiled-graph cache in a steady frame (and no heap allocation), deferred release of a
 * destroyed view, hooks and registered stages in slot order then registration order, per-view
 * settings, the UI drawn in output pixels after scale and AA (DENG-1140). Metal (macOS; Metal
 * API validation on; SKIPs without a device or below the Base tier): split screen with a
 * half-resolution view and a render-to-texture inset, read back; a UI quad in output pixels at
 * render scale 1 and 2, with no AA, FXAA and SMAA, read back; views created and destroyed while
 * frames are in flight.
 *
 * Each test drives frames like the host loop (PostUpdate, Extract, de__render_extract_and_kick),
 * unpipelined, so the render side can be read between frames.
 */
#include "de_test.h"

#include "de_alloc_guard.h"

#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_ecs.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>

#include "gpu/gpu_backend.h"
#include "render/components_internal.h"
#include "render/graph/rg_internal.h"
#include "render/passes/vis/vis_stages.h"
#include "render/renderer_internal.h"
#include "render/views_internal.h"
#include "render/world/render_world.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "render/post/settings.h"

#define WAIT_NS ((u64)30 * 1000000000u)

/* ---- Fixture -------------------------------------------------------------------------------- */

typedef struct vfx {
    de_tracking_allocator track, dev_track;
    de_allocator alloc, dev_alloc;
    de_type_registry *types;
    de_world *w;
    de_gpu_device *d;
    de_renderer *r;
    DeRenderComponents ids;
    de_builtin_component_ids bi;
    char why[600];
} vfx;

static void set_cvar(const char *name, const char *value) {
    const de_cvar cv = de_cvar_find(name);
    if (DE_HANDLE_VALID(cv))
        (void)de_cvar_set(cv, value);
}

/* World + device + renderer (offscreen, 2 frames in flight) attached, unpipelined, Base High
 * settings (render_scale 1). SKIPs a Metal run without a usable device. */
static void start(vfx *f, de_gpu_backend b) {
    f->alloc = de_tracking_allocator_init(&f->track, NULL, DE_MEM_RENDER);
    f->dev_alloc = de_tracking_allocator_init(&f->dev_track, NULL, DE_MEM_RENDER);
    de_fp_env_init_thread();
#if defined(__APPLE__)
    if (b == DE_GPU_METAL)
        setenv("MTL_DEBUG_LAYER", "1", 0); /* Metal API validation, before the device */
#endif
    const de_result dr = de_gpu_device_create(&(de_gpu_device_desc){.backend = b,
                                                                    .debug_layer = b != DE_GPU_NULL,
                                                                    .allocator = &f->dev_alloc,
                                                                    .pipeline_cache_dir = ""},
                                              &f->d);
    if (dr != DE_OK) {
        snprintf(f->why, sizeof f->why, "no %s device", de_gpu_backend_name(b));
        SKIP(f->why);
    }
    const de_gpu_caps *caps = de_gpu_get_caps(f->d);
    if (!caps->base_tier_ok) {
        snprintf(f->why, sizeof f->why, "below the Base tier: %.400s", caps->base_tier_reason);
        SKIP(f->why);
    }
    ASSERT_EQ(de_type_registry_create(&f->alloc, &f->types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = &f->alloc, .types = f->types}, &f->w),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d,
                                                     .types = f->types,
                                                     .allocator = &f->alloc,
                                                     .frames_in_flight = 2},
                                 &f->r),
              DE_OK);
    de_renderer_attach(f->r, f->w);
    const DeRenderComponents *ids = de__render_components(f->w);
    ASSERT_TRUE(ids != NULL);
    f->ids = *ids;
    f->bi = de_builtin_components(f->w);
    set_cvar("r.pipelined", "0");
    const de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_renderer_set_settings(f->r, &s);
}

static void stop(vfx *f) {
    if (f->r != NULL)
        de_renderer_destroy(f->r);
    if (f->w != NULL)
        de_world_destroy(f->w);
    if (f->d != NULL)
        de_gpu_device_destroy(f->d);
    if (f->types != NULL)
        de_type_registry_destroy(f->types);
    f->r = NULL;
    f->w = NULL;
    f->d = NULL;
    f->types = NULL;
    set_cvar("r.pipelined", "1");
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).bytes_live, 0u);
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).blocks_live, 0u);
    EXPECT_EQ(de_tracking_allocator_stats(&f->dev_track).bytes_live, 0u);
}

static void vfx_setup(vfx *f) {
    (void)f;
}

static void vfx_teardown(vfx *f) {
    if (f->r != NULL || f->w != NULL || f->d != NULL)
        stop(f);
}

static de_result frame(vfx *f) {
    de_result r = de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60.0f, 0.0f);
    if (r == DE_OK)
        r = de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, 1.0f / 60.0f, 0.0f);
    if (r == DE_OK)
        r = de__render_extract_and_kick(f->r, f->w);
    return r;
}

static de_entity camera(vfx *f, de_view v, f64 x) {
    const de_component comps[2] = {f->bi.transform, f->ids.camera};
    de_entity e = DE_ENTITY_NULL;
    if (de_entity_spawn_with(f->w, comps, 2, &e) != DE_OK)
        return DE_ENTITY_NULL;
    de_transform t = de_transform_identity();
    t.position = (de_dvec3){x, 0.0, 2.0};
    *(DeTransform *)de_entity_get(f->w, e, f->bi.transform) = t;
    ((DeCamera *)de_entity_get(f->w, e, f->ids.camera))->view = v;
    return e;
}

static de_view view(vfx *f, const char *name, f32 x, f32 y, f32 w, f32 h, i32 order,
                    de_gpu_texture target) {
    return de_view_create(
        f->r,
        &(de_view_desc){.name = name, .viewport = {x, y, w, h}, .order = order, .target = target});
}

static de__view_info info(vfx *f, de_view v) {
    de__view_info i;
    memset(&i, 0, sizeof i);
    EXPECT_TRUE(de__view_info_get(f->r, v, &i));
    return i;
}

/* ---- Main view, cameras, settings ----------------------------------------------------------- */

TEST_F(views, default_main_view, vfx) {
    start(f, DE_GPU_NULL);
    const de_view mv = de_renderer_main_view(f->r);
    ASSERT_TRUE(DE_HANDLE_VALID(mv));
    /* No camera yet: the main view is skipped; the output graph still clears. */
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(info(f, mv).active);
    u32 n = de__views_last_order(f->r, NULL, 0);
    EXPECT_EQ(n, 0u);
    /* A camera with view zero renders through the main view, at the whole offscreen target. */
    (void)camera(f, (de_view){0}, 0.0);
    ASSERT_EQ(frame(f), DE_OK);
    de__view_info i = info(f, mv);
    EXPECT_TRUE(i.active);
    EXPECT_EQ(i.width, DE__RENDER_OFFSCREEN_WIDTH);
    EXPECT_EQ(i.height, DE__RENDER_OFFSCREEN_HEIGHT);
    EXPECT_EQ(i.viewport_px[2], DE__RENDER_OFFSCREEN_WIDTH);
    EXPECT_EQ(i.executed, 1u);
    /* A second view without a camera is skipped; a camera naming a stale view is ignored. */
    const de_view other = view(f, "other", 0, 0, 0, 0, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(other));
    (void)camera(f, (de_view){.id = 0x7777u}, 1.0);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(info(f, other).active);
    de_view order[4];
    n = de__views_last_order(f->r, order, 4);
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(order[0].id, mv.id);
    /* The main view stays. */
    de_view_destroy(f->r, mv);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(info(f, mv).active);
    EXPECT_EQ(info(f, mv).executed, 3u);
    /* Bad descs. */
    EXPECT_FALSE(DE_HANDLE_VALID(de_view_create(f->r, NULL)));
    EXPECT_FALSE(DE_HANDLE_VALID(view(f, "bad", 0.5f, 0, 0.6f, 1, 0, (de_gpu_texture){0})));
    EXPECT_FALSE(DE_HANDLE_VALID(view(f, "bad", 0, 0, -1, 1, 0, (de_gpu_texture){0})));
    const de_gpu_texture sampled_only = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 8,
                                     .height = 8,
                                     .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST});
    EXPECT_FALSE(DE_HANDLE_VALID(view(f, "bad", 0, 0, 0, 0, 0, sampled_only)));
    de_gpu_texture_destroy(f->d, sampled_only);
    EXPECT_FALSE(DE_HANDLE_VALID(de_view_create(NULL, &(de_view_desc){0})));
    /* The table holds DE__VIEW_MAX views. */
    de_view many[DE__VIEW_MAX];
    u32 made = 0;
    for (u32 k = 0; k < DE__VIEW_MAX; ++k) {
        many[k] = view(f, NULL, 0, 0, 0, 0, 0, (de_gpu_texture){0});
        if (DE_HANDLE_VALID(many[k]))
            ++made;
    }
    EXPECT_EQ(made, DE__VIEW_MAX - 2u); /* main and "other" hold two */
    for (u32 k = 0; k < DE__VIEW_MAX; ++k)
        de_view_destroy(f->r, many[k]);
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}

TEST_F(views, frame_limit_pause_and_resume, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 1)));
    const de_view inset = view(f, "limited", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(inset));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 0)));
    de_view_set_max_fps(f->r, inset, 1);
    ASSERT_EQ(frame(f), DE_OK);
    const u64 first = info(f, inset).executed;
    ASSERT_EQ(first, 1u);
    for (u32 i = 0; i < 3; ++i)
        ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first);
    EXPECT_TRUE(info(f, main).executed > first);
    de_view_set_max_fps(f->r, inset, 0);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first + 1);
    de_view_set_paused(f->r, inset, true);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first + 1);
    de_view_set_paused(f->r, inset, false);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first + 2);
    /* A changed cap must take effect immediately, even while the old deadline is far away. */
    de_view_set_max_fps(f->r, inset, 1);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first + 3);
    de_view_set_max_fps(f->r, inset, 120);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, inset).executed, first + 4);
    de_view_destroy(f->r, inset);
    de_view_set_paused(f->r, inset, false);
    de_view_set_max_fps(f->r, inset, 30);
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}

typedef struct display_observer {
    de_renderer *renderer;
    de_view view;
    de_view_display last;
    u32 hooks, post;
    u32 forced_lod;
} display_observer;
static void observe_display(de_rg *g, de_view v, void *user) {
    (void)g;
    display_observer *o = user;
    if (v.id != o->view.id)
        return;
    de_view_frame_info info;
    if (de_view_frame_info_get(o->renderer, v, &info)) {
        o->last = info.display;
        const de__vis_context *context =
            de__vis_frame_context(de__views_vis(o->renderer), v, g, info.frame_index);
        if (context)
            o->forced_lod = context->forced_lod;
        ++o->hooks;
    }
}
static void observe_post(de__view_frame *vf, void *user) {
    display_observer *o = user;
    if (vf->view.id == o->view.id)
        ++o->post;
}

TEST_F(views, display_policy_is_frozen_and_independent, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    const de_view inset = view(f, "display", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 1)));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 0)));
    display_observer o = {.renderer = f->r, .view = inset};
    de_render_add_hook(f->r, DE_HOOK_UI, observe_display, &o);
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_POST, 100, "test.post", observe_post, &o),
              DE_OK);
    de_view_display policy = {.mode = DE_VIEW_RENDER_DEPTH,
                              .disabled_features = DE_VIEW_HIDE_UI | DE_VIEW_DISABLE_POST_EFFECTS,
                              .force_mesh_lod = true,
                              .mesh_lod = 2};
    ASSERT_EQ(de_view_set_display(f->r, inset, &policy), DE_OK);
    policy.mode = DE_VIEW_RENDER_NORMALS; /* The setter copied it. */
    policy.mesh_lod = 5;
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, 1.0f / 60, 0), DE_OK);
    de_view_frame_info frozen, other;
    ASSERT_TRUE(de_renderer_extract_view_info(f->r, inset, &frozen));
    ASSERT_TRUE(de_renderer_extract_view_info(f->r, main, &other));
    EXPECT_EQ(frozen.display.mode, DE_VIEW_RENDER_DEPTH);
    EXPECT_TRUE(frozen.display.force_mesh_lod);
    EXPECT_EQ(frozen.display.mesh_lod, 2u);
    EXPECT_EQ(other.display.mode, DE_VIEW_RENDER_LIT);
    EXPECT_EQ(other.display.disabled_features, 0u);
    EXPECT_FALSE(other.display.force_mesh_lod);
    ASSERT_EQ(de_view_set_display(f->r, inset, &policy), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->w), DE_OK);
    EXPECT_EQ(o.last.mode, DE_VIEW_RENDER_DEPTH); /* This Extract frame owns the old policy. */
    EXPECT_EQ(o.last.mesh_lod, 2u);
    EXPECT_EQ(o.forced_lod, 3u);
    EXPECT_EQ(o.hooks, 1u); /* Hiding UI must not suppress the editor's output/readback hook. */
    EXPECT_EQ(o.post, 0u);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.last.mode, DE_VIEW_RENDER_NORMALS);
    EXPECT_EQ(o.last.mesh_lod, 5u);
    EXPECT_EQ(o.forced_lod, 6u);
    const de_view_display invalid = {.mode = DE_VIEW_RENDER_MODE_COUNT};
    EXPECT_EQ(de_view_set_display(f->r, inset, &invalid), DE_ERR_INVALID_ARGUMENT);
    const de_view_display bad_flags = {.disabled_features = 0x80000000u};
    EXPECT_EQ(de_view_set_display(f->r, inset, &bad_flags), DE_ERR_INVALID_ARGUMENT);
    const de_view_display bad_lod = {.force_mesh_lod = true, .mesh_lod = 8};
    EXPECT_EQ(de_view_set_display(f->r, inset, &bad_lod), DE_ERR_INVALID_ARGUMENT);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.last.mesh_lod, 5u); /* Invalid input preserves the accepted policy. */
    de_error_clear();
    ASSERT_EQ(de_view_set_display(f->r, inset, NULL), DE_OK);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.last.mode, DE_VIEW_RENDER_LIT);
    EXPECT_EQ(o.last.disabled_features, 0u);
    EXPECT_FALSE(o.last.force_mesh_lod);
    EXPECT_EQ(o.forced_lod, 0u);
    EXPECT_EQ(o.post, 1u);
    for (u32 mode = DE_VIEW_RENDER_WIREFRAME; mode <= DE_VIEW_RENDER_UV1; ++mode) {
        const de_view_display geometry = {.mode = (de_view_render_mode)mode};
        ASSERT_EQ(de_view_set_display(f->r, inset, &geometry), DE_OK);
        ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60, 0), DE_OK);
        ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, 1.0f / 60, 0), DE_OK);
        ASSERT_TRUE(de_renderer_extract_view_info(f->r, inset, &frozen));
        EXPECT_EQ(frozen.display.mode, (de_view_render_mode)mode);
        ASSERT_TRUE(de_renderer_extract_view_info(f->r, main, &other));
        EXPECT_EQ(other.display.mode, DE_VIEW_RENDER_LIT);
        ASSERT_EQ(de__render_extract_and_kick(f->r, f->w), DE_OK);
        EXPECT_EQ(o.last.mode, (de_view_render_mode)mode);
    }
    de_view_destroy(f->r, inset);
    EXPECT_EQ(de_view_set_display(f->r, inset, NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_render_remove_hook(f->r, DE_HOOK_UI, observe_display, &o);
    de__view_unregister_stage(f->r, observe_post, &o);
}

TEST_F(views, settings_per_view, vfx) {
    start(f, DE_GPU_NULL);
    const de_view mv = de_renderer_main_view(f->r);
    const de_view v = view(f, "pip", 0.75f, 0, 0.25f, 0.25f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(v));
    /* By default a view follows the renderer. */
    de_render_settings rs = de_renderer_get_settings(f->r);
    de_render_settings vs = de_view_get_settings(f->r, v);
    EXPECT_TRUE(de__render_settings_equal(&rs, &vs));
    /* Own settings, clamped; the renderer's tier caps it (the null device is Base anyway). */
    de_render_settings own = de_render_settings_preset(DE_TIER_RT, DE_QUALITY_LOW);
    own.render_scale = 5.0f;
    de_view_set_settings(f->r, v, &own);
    vs = de_view_get_settings(f->r, v);
    EXPECT_EQ(vs.tier, DE_TIER_BASE);
    EXPECT_FALSE(vs.rt_shadows);
    EXPECT_EQ(vs.shadows, DE_QUALITY_LOW);
    EXPECT_FLOAT_EQ(vs.render_scale, 1.0f, 1e-6);
    /* The render scale overrides the settings' one; 0 and NaN restore it. */
    de_view_set_render_scale(f->r, v, 0.5f);
    EXPECT_FLOAT_EQ(de_view_get_settings(f->r, v).render_scale, 0.5f, 1e-6);
    de_view_set_render_scale(f->r, v, 0.1f);
    EXPECT_FLOAT_EQ(de_view_get_settings(f->r, v).render_scale, 0.33f, 1e-6);
    de_view_set_render_scale(f->r, v, 0.0f);
    EXPECT_FLOAT_EQ(de_view_get_settings(f->r, v).render_scale, 1.0f, 1e-6);
    de_view_set_settings(f->r, v, NULL);
    vs = de_view_get_settings(f->r, v);
    rs = de_renderer_get_settings(f->r);
    EXPECT_TRUE(de__render_settings_equal(&rs, &vs));
    /* What the render side used. */
    de_view_set_render_scale(f->r, v, 0.5f);
    (void)camera(f, (de_view){0}, 0.0);
    (void)camera(f, v, 1.0);
    ASSERT_EQ(frame(f), DE_OK);
    const de__view_info i = info(f, v);
    EXPECT_FLOAT_EQ(i.settings.render_scale, 0.5f, 1e-6);
    EXPECT_EQ(i.viewport_px[0], 960u);
    EXPECT_EQ(i.viewport_px[2], 320u);
    EXPECT_EQ(i.viewport_px[3], 180u);
    EXPECT_EQ(i.width, 160u);
    EXPECT_EQ(i.height, 90u);
    EXPECT_FLOAT_EQ(info(f, mv).settings.render_scale, 1.0f, 1e-6);
    /* Stale handles are ignored. */
    de_view_destroy(f->r, v);
    de_view_set_render_scale(f->r, v, 0.5f);
    de_view_set_settings(f->r, v, &own);
    vs = de_view_get_settings(f->r, v); /* stale: the renderer's */
    EXPECT_TRUE(de__render_settings_equal(&rs, &vs));
    ASSERT_EQ(frame(f), DE_OK);
    de__view_info dead;
    EXPECT_FALSE(de__view_info_get(f->r, v, &dead));
    stop(f);
}

TEST(views, hidden_policy_large_copied_and_generation_safe) {
    de_tracking_allocator track;
    de_allocator alloc = de_tracking_allocator_init(&track, NULL, DE_MEM_RENDER);
    const u32 count = 1000000;
    u64 *input = DE_ALLOC(&alloc, (u64)count * sizeof(u64), 8, DE_MEM_RENDER);
    ASSERT_TRUE(input != NULL);
    for (u32 i = 0; i < count; ++i)
        input[i] = (UINT64_C(7) << 32) | (count - i);
    input[0] = 0;
    input[1] = input[2];
    const de__view_hidden *policy = NULL;
    ASSERT_EQ(de__view_hidden_create(&alloc, input, count, &policy), DE_OK);
    EXPECT_EQ(de__view_hidden_count(policy), count - 2);
    memset(input, 0, (size_t)count * sizeof(u64));
    EXPECT_TRUE(de__view_hidden_contains(policy, (UINT64_C(7) << 32) | 12345));
    EXPECT_FALSE(de__view_hidden_contains(policy, (UINT64_C(8) << 32) | 12345));
    EXPECT_FALSE(de__view_hidden_contains(policy, 0));
    const de__view_hidden *copy = de__view_hidden_retain(policy);
    de__view_hidden_release(policy);
    EXPECT_TRUE(de__view_hidden_contains(copy, (UINT64_C(7) << 32) | 1));
    de__view_hidden_release(copy);
    DE_FREE(&alloc, input, (u64)count * sizeof(u64));
    EXPECT_EQ(de_tracking_allocator_stats(&track).blocks_live, 0u);
}

typedef struct hidden_observer {
    de_view view;
    u32 count, other_count;
    bool found;
} hidden_observer;
static void observe_hidden(de__view_frame *vf, void *user) {
    hidden_observer *o = user;
    if (vf->view.id == o->view.id) {
        o->count = de__view_hidden_count(vf->hidden);
        o->found = de__view_hidden_contains(vf->hidden, 55);
    } else {
        o->other_count = de__view_hidden_count(vf->hidden);
    }
}
TEST_F(views, hidden_policy_frozen_independent_and_zero_alloc, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    const de_view inset = view(f, "filtered", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 1)));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 0)));
    hidden_observer observer = {.view = inset};
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_VISIBILITY, 10, "test.hidden",
                                      observe_hidden, &observer),
              DE_OK);
    const u64 ids[] = {55, 0, 55, UINT64_C(1) << 32};
    ASSERT_EQ(de_view_set_hidden(f->r, inset, ids, 4), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, 1.0f / 60, 0), DE_OK);
    ASSERT_EQ(de_view_set_hidden(f->r, inset, NULL, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->w), DE_OK);
    EXPECT_EQ(observer.count, 2u);
    EXPECT_TRUE(observer.found);
    EXPECT_EQ(observer.other_count, 0u);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(observer.count, 0u);
    EXPECT_EQ(de_view_set_hidden(f->r, inset, NULL, 1), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    ASSERT_EQ(de_view_set_hidden(f->r, inset, ids, 4), DE_OK);
    for (u32 i = 0; i < 8; ++i)
        ASSERT_EQ(frame(f), DE_OK);
    de_alloc_guard guard = {0};
    de_alloc_guard_begin(&guard);
    de_result result = DE_OK;
    for (u32 i = 0; i < 50 && result == DE_OK; ++i)
        result = frame(f);
    de_alloc_guard_end(&guard);
    ASSERT_EQ(result, DE_OK);
    DE_ALLOC_GUARD_ASSERT_ZERO(&guard);
    de_view_destroy(f->r, inset);
    EXPECT_EQ(de_view_set_hidden(f->r, inset, NULL, 0), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de__view_unregister_stage(f->r, observe_hidden, &observer);
}

typedef struct light_mask_observer {
    de_view selected;
    u32 mask, other_mask;
} light_mask_observer;
static void observe_light_mask(de__view_frame *vf, void *user) {
    light_mask_observer *o = user;
    if (vf->view.id == o->selected.id)
        o->mask = ~vf->excluded_light_mask;
    else
        o->other_mask = ~vf->excluded_light_mask;
}
TEST_F(views, light_masks_frozen_independent_generation_safe_and_zero_alloc, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    const de_view inset = view(f, "light isolation", 0, 0, .5f, .5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 0)));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 0)));
    light_mask_observer o = {.selected = inset};
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_VISIBILITY, 10, "test.light-mask",
                                      observe_light_mask, &o),
              DE_OK);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.mask, ~0u);
    EXPECT_EQ(o.other_mask, ~0u);
    ASSERT_EQ(de_view_set_light_mask(f->r, inset, 0x80000002u), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, .016f, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, .016f, 0), DE_OK);
    de_view_frame_info frozen;
    ASSERT_TRUE(de_renderer_extract_view_info(f->r, inset, &frozen));
    EXPECT_EQ(frozen.light_mask, 0x80000002u);
    ASSERT_EQ(de_view_set_light_mask(f->r, inset, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->w), DE_OK);
    EXPECT_EQ(o.mask, 0x80000002u);
    EXPECT_EQ(o.other_mask, ~0u);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.mask, 0u);
    for (u32 i = 0; i < 8; ++i)
        ASSERT_EQ(frame(f), DE_OK);
    de_alloc_guard guard = {0};
    de_alloc_guard_begin(&guard);
    de_result result = DE_OK;
    for (u32 i = 0; i < 25 && result == DE_OK; ++i)
        result = frame(f);
    de_alloc_guard_end(&guard);
    ASSERT_EQ(result, DE_OK);
    DE_ALLOC_GUARD_ASSERT_ZERO(&guard);
    de_view_destroy(f->r, inset);
    EXPECT_EQ(de_view_set_light_mask(f->r, inset, 1), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de_view next = view(f, "reused", 0, 0, .5f, .5f, 1, (de_gpu_texture){0});
    EXPECT_NE(next.id, inset.id);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, next, 0)));
    o.selected = next;
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(o.mask, ~0u);
    EXPECT_EQ(de_view_set_light_mask(NULL, next, 1), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
    de__view_unregister_stage(f->r, observe_light_mask, &o);
}

/* ---- Split screen, render scale, cache ------------------------------------------------------ */

TEST_F(views, split_screen_two_graphs, vfx) {
    start(f, DE_GPU_NULL);
    const de_view l = view(f, "left", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view r = view(f, "right", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    (void)camera(f, r, 1.0); /* spawned first: order decides, not the camera */
    (void)camera(f, l, 0.0);
    for (u32 k = 0; k < 3; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    de_view order[4];
    ASSERT_EQ(de__views_last_order(f->r, order, 4), 2u);
    EXPECT_EQ(order[0].id, l.id);
    EXPECT_EQ(order[1].id, r.id);
    const de__view_info il = info(f, l), ir = info(f, r);
    EXPECT_EQ(il.viewport_px[0], 0u);
    EXPECT_EQ(il.viewport_px[2], 640u);
    EXPECT_EQ(ir.viewport_px[0], 640u);
    EXPECT_EQ(ir.viewport_px[2], 640u);
    EXPECT_EQ(ir.viewport_px[3], 720u);
    /* Two graph instances. Each compiled twice: in its first frame its output is imported as
     * new (NONE), from then on in SHADER_READ; every later frame is a cache hit. */
    u64 cl = 0, cr = 0;
    de__view_graph_stats(f->r, l, &cl, NULL);
    de__view_graph_stats(f->r, r, &cr, NULL);
    EXPECT_EQ(cl, 2u);
    EXPECT_EQ(cr, 2u);
    /* The output graph composites both (one pass) and the stats name every pass of the frame
     * (published one frame late): two debug clears, then the output. */
    const de_render_stats *st = de_renderer_stats(f->r);
    ASSERT_EQ(st->pass_count, 3u);
    EXPECT_STREQ(st->pass_names[0], "view.debug_clear");
    EXPECT_STREQ(st->pass_names[1], "view.debug_clear");
    EXPECT_STREQ(st->pass_names[2], "output");
    /* Swap the orders: the next frame follows. */
    de_view_destroy(f->r, l);
    const de_view l2 = view(f, "left", 0, 0, 0.5f, 1, 2, (de_gpu_texture){0});
    (void)camera(f, l2, 2.0);
    ASSERT_EQ(frame(f), DE_OK);
    ASSERT_EQ(de__views_last_order(f->r, order, 4), 2u);
    EXPECT_EQ(order[0].id, r.id);
    EXPECT_EQ(order[1].id, l2.id);
    stop(f);
}

TEST_F(views, render_scale_independent, vfx) {
    start(f, DE_GPU_NULL);
    /* This fixture verifies the transient-free, spatial-only graph cache. */
    de_render_settings spatial = de_renderer_get_settings(f->r);
    spatial.upscaler = DE_UPSCALE_NONE;
    de_renderer_set_settings(f->r, &spatial);
    const de_view l = view(f, "left", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view r = view(f, "right", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    (void)camera(f, l, 0.0);
    (void)camera(f, r, 1.0);
    de_view_set_render_scale(f->r, r, 0.5f);
    ASSERT_EQ(frame(f), DE_OK);
    de__view_info il = info(f, l), ir = info(f, r);
    EXPECT_EQ(il.width, 640u);
    EXPECT_EQ(il.height, 720u);
    EXPECT_EQ(ir.width, 320u);
    EXPECT_EQ(ir.height, 360u);
    EXPECT_EQ(ir.viewport_px[2], 640u); /* composited back to its whole viewport */
    /* The renderer's scale applies to views without their own; the right one keeps 0.5. */
    de_render_settings s = de_renderer_get_settings(f->r);
    s.render_scale = 0.75f;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    il = info(f, l);
    ir = info(f, r);
    EXPECT_EQ(il.width, 480u);
    EXPECT_EQ(il.height, 540u);
    EXPECT_EQ(ir.width, 320u);
    /* DENG-1140: scale 1 -> 0.75 adds the internal colour transient and the output resolve
     * (the output stays at the viewport), so the graph recompiles for the new shape, once more
     * when the resolve composite becomes ready. After that, frames at this size reuse the plan. */
    u64 settled = 0, compiles = 0;
    ASSERT_EQ(frame(f), DE_OK);
    de__view_graph_stats(f->r, l, &settled, NULL);
    EXPECT_LE(settled, 3u);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(frame(f), DE_OK);
        de__view_graph_stats(f->r, l, &compiles, NULL);
        EXPECT_EQ(compiles, settled);
    }
    stop(f);
}

/* DENG-1113: render_scale above 1 supersamples, only without a temporal upscaler. */
TEST_F(views, render_scale_supersample, vfx) {
    start(f, DE_GPU_NULL);
    de_render_settings s = de_renderer_get_settings(f->r);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = 2.0f;
    de_renderer_set_settings(f->r, &s);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(f->r).render_scale, 2.0f, 0.0);
    const de_view l = view(f, "left", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view r = view(f, "right", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    (void)camera(f, l, 0.0);
    (void)camera(f, r, 1.0);
    de_view_set_render_scale(f->r, r, 1.5f);
    ASSERT_EQ(frame(f), DE_OK);
    de__view_info il = info(f, l), ir = info(f, r);
    EXPECT_EQ(il.width, 1280u);
    EXPECT_EQ(il.height, 1440u);
    EXPECT_EQ(il.viewport_px[2], 640u); /* box-filtered back to its viewport */
    EXPECT_EQ(ir.width, 960u);
    EXPECT_EQ(ir.height, 1080u);
    /* A per-view scale above the maximum is clamped to it. */
    de_view_set_render_scale(f->r, r, 8.0f);
    ASSERT_EQ(frame(f), DE_OK);
    ir = info(f, r);
    EXPECT_EQ(ir.width, 1280u);
    /* With a temporal upscaler the scale stops at 1. */
    s.upscaler = DE_UPSCALE_TAA;
    de_renderer_set_settings(f->r, &s);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(f->r).render_scale, 1.0f, 0.0);
    ASSERT_EQ(frame(f), DE_OK);
    il = info(f, l);
    EXPECT_EQ(il.width, 640u);
    EXPECT_EQ(il.height, 720u);
    stop(f);
}

/* DENG-1113: FXAA is opt-in; frames render with it on, with and without supersampling. */
TEST_F(views, fxaa_opt_in, vfx) {
    start(f, DE_GPU_NULL);
    de_render_settings s = de_renderer_get_settings(f->r);
    EXPECT_EQ(s.aa, DE_AA_NONE);
    const de_view l = view(f, "left", 0, 0, 1, 1, 0, (de_gpu_texture){0});
    (void)camera(f, l, 0.0);
    s.upscaler = DE_UPSCALE_NONE;
    s.aa = DE_AA_FXAA;
    de_renderer_set_settings(f->r, &s);
    EXPECT_EQ(de_renderer_get_settings(f->r).aa, DE_AA_FXAA);
    for (u32 k = 0; k < 3; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    s.render_scale = 2.0f;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, l).width, 2560u);
    /* An out-of-range value is off. */
    s.aa = (de_antialias)7;
    de_renderer_set_settings(f->r, &s);
    EXPECT_EQ(de_renderer_get_settings(f->r).aa, DE_AA_NONE);
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}

/* DENG-1118: SMAA 1x is opt-in like FXAA; frames render with it on, also supersampled, and
 * switching between FXAA and SMAA works. */
TEST_F(views, smaa_opt_in, vfx) {
    start(f, DE_GPU_NULL);
    de_render_settings s = de_renderer_get_settings(f->r);
    EXPECT_EQ(s.aa, DE_AA_NONE);
    const de_view l = view(f, "left", 0, 0, 1, 1, 0, (de_gpu_texture){0});
    (void)camera(f, l, 0.0);
    s.upscaler = DE_UPSCALE_NONE;
    s.aa = DE_AA_SMAA;
    de_renderer_set_settings(f->r, &s);
    EXPECT_EQ(de_renderer_get_settings(f->r).aa, DE_AA_SMAA);
    for (u32 k = 0; k < 3; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    s.aa = DE_AA_FXAA;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    s.aa = DE_AA_SMAA;
    s.render_scale = 2.0f;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, l).width, 2560u);
    /* A temporal upscaler turns it off without an error. */
    s.render_scale = 1.0f;
    s.upscaler = DE_UPSCALE_TAA;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}

TEST_F(views, graph_cache_steady_state, vfx) {
    start(f, DE_GPU_NULL);
    de_gpu_texture t = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 256,
                                     .height = 128,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED,
                                     .name = "monitor"});
    const de_view views3[3] = {
        view(f, "left", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0}),
        view(f, "right", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0}),
        view(f, "monitor", 0, 0, 0.5f, 0.5f, -1, t), /* a part of its target */
    };
    for (u32 k = 0; k < 3; ++k)
        (void)camera(f, views3[k], (f64)k);
    de_view_set_render_scale(f->r, views3[1], 0.5f);
    for (u32 k = 0; k < 5; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    u64 c0[3], h0[3];
    for (u32 k = 0; k < 3; ++k)
        de__view_graph_stats(f->r, views3[k], &c0[k], &h0[k]);
    const de__rg_stats out0 = de__rg_compile_stats(f->r->graph);
    /* 50 steady frames: every graph hits its cache every frame, and nothing is allocated. */
    de_alloc_guard guard = {0};
    const de_tracking_stats before = de_tracking_allocator_stats(&f->track);
    de_alloc_guard_begin(&guard);
    de_result res = DE_OK;
    for (u32 k = 0; k < 50 && res == DE_OK; ++k)
        res = frame(f);
    de_alloc_guard_end(&guard);
    ASSERT_EQ(res, DE_OK);
    DE_ALLOC_GUARD_ASSERT_ZERO(&guard);
    const de_tracking_stats after = de_tracking_allocator_stats(&f->track);
    EXPECT_EQ(after.alloc_count, before.alloc_count);
    for (u32 k = 0; k < 3; ++k) {
        u64 c = 0, h = 0;
        de__view_graph_stats(f->r, views3[k], &c, &h);
        EXPECT_EQ(c, c0[k]);
        EXPECT_EQ(h, h0[k] + 50u);
        EXPECT_LE(c, 2u); /* the first frame, then its output's steady import state */
    }
    const de__rg_stats out1 = de__rg_compile_stats(f->r->graph);
    EXPECT_EQ(out1.compiles, out0.compiles);
    EXPECT_EQ(out1.hits, out0.hits + 50u);
    de__view_info im = info(f, views3[2]);
    EXPECT_EQ(im.viewport_px[2], 128u);
    EXPECT_EQ(im.viewport_px[3], 64u);
    de_renderer_destroy(f->r); /* before the target it renders into */
    f->r = NULL;
    de_gpu_texture_destroy(f->d, t);
    stop(f);
}

/* ---- Render to texture ---------------------------------------------------------------------- */

typedef struct inset_hook {
    de_renderer *r;
    de_view consumer;
    de_gpu_texture tex;
    u32 calls;
    u32 drawn; /* frames whose consumer graph sampled the texture */
} inset_hook;

/* In the consumer view: the texture drawn into the top-left quarter of the view's colour. */
static void inset_fn(de_rg *g, de_view v, void *user) {
    inset_hook *h = (inset_hook *)user;
    ++h->calls;
    if (v.id != h->consumer.id)
        return;
    const de_rg_resource color = de_view_color(h->r, v);
    u32 w = 0, hh = 0;
    de_view_size(h->r, v, &w, &hh);
    if (!DE_HANDLE_VALID(color) || w == 0)
        return;
    const de_rg_resource src = de_rg_import_texture(g, h->tex, DE_ACCESS_SHADER_READ);
    de_rg_set_name(g, src, "monitor");
    const de__composite_item it = {.src = src, .rect = {0.0f, 0.0f, (f32)(w / 2u), (f32)(hh / 2u)}};
    if (de__composite_add(de__views_composite(h->r), g, g->arena, "test.inset", color,
                          DE__VIEW_OUTPUT_FORMAT, NULL, &it, 1) != NULL)
        ++h->drawn;
}

TEST_F(views, render_to_texture_same_frame, vfx) {
    start(f, DE_GPU_NULL);
    const de_gpu_texture t = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 256,
                                     .height = 256,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED,
                                     .name = "monitor"});
    ASSERT_TRUE(DE_HANDLE_VALID(t));
    const de_view mv = de_renderer_main_view(f->r);
    const de_view rtt = view(f, "monitor", 0, 0, 0, 0, -1, t);
    ASSERT_TRUE(DE_HANDLE_VALID(rtt));
    (void)camera(f, (de_view){0}, 0.0);
    (void)camera(f, rtt, 5.0);
    inset_hook h = {.r = f->r, .consumer = mv, .tex = t};
    de_render_add_hook(f->r, DE_HOOK_UI, inset_fn, &h);
    de__gpu_null_log_enable(f->d, true);
    ASSERT_EQ(frame(f), DE_OK);
    de__gpu_null_log_enable(f->d, false);
    /* The producer renders first, into its output, then composites that into its target. */
    de_view order[4];
    ASSERT_EQ(de__views_last_order(f->r, order, 4), 2u);
    EXPECT_EQ(order[0].id, rtt.id);
    EXPECT_EQ(order[1].id, mv.id);
    EXPECT_EQ(info(f, rtt).width, 256u);
    EXPECT_EQ(h.calls, 2u); /* once per view */
    EXPECT_EQ(h.drawn, 1u);
    /* In the command log: the target goes RENDER_TARGET -> SHADER_READ in the producer's
     * submission, before the consumer's submission samples it (no barrier needed there). */
    const u32 n = de__gpu_null_log_count(f->d);
    i32 rt_to_read = -1, consumer_marker = -1;
    for (u32 i = 0; i < n; ++i) {
        const de__gpu_null_entry *e = de__gpu_null_log_entry(f->d, i);
        if (e->op == DE__GPU_NULL_OP_BARRIERS) {
            const de_gpu_barrier *b = de__gpu_null_log_barriers(f->d, e);
            for (u32 k = 0; k < e->data_count; ++k)
                if (b[k].texture.id == t.id && b[k].before == DE_ACCESS_RENDER_TARGET &&
                    b[k].after == DE_ACCESS_SHADER_READ && rt_to_read < 0)
                    rt_to_read = (i32)i;
        }
        if (e->op == DE__GPU_NULL_OP_MARKER_PUSH && strcmp(e->text, "test.inset") == 0)
            consumer_marker = (i32)i;
    }
    EXPECT_GE(rt_to_read, 0);
    EXPECT_GT(consumer_marker, rt_to_read);
    /* A render-to-texture view at half scale is composited into its target. */
    de_view_set_render_scale(f->r, rtt, 0.5f);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, rtt).width, 128u);
    EXPECT_EQ(h.drawn, 2u);
    de_renderer_destroy(f->r);
    f->r = NULL;
    de_gpu_texture_destroy(f->d, t);
    stop(f);
}

/* ---- Deferred release ----------------------------------------------------------------------- */

TEST_F(views, destroy_deferred, vfx) {
    start(f, DE_GPU_NULL);
    const de_view v = view(f, "doomed", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    (void)camera(f, v, 0.0);
    for (u32 k = 0; k < 3; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    (void)de__gpu_collect(f->d);
    const u32 deferred_before = de__gpu_deferred_count(f->d);
    /* From here the GPU "has not finished" anything submitted (the RHI's queue timelines; the
     * frame fence is a user fence and still signals at submit on the null device). */
    de__gpu_null_set_manual_completion(f->d, true);
    ASSERT_EQ(frame(f), DE_OK);
    de_view_destroy(f->r, v);
    EXPECT_FALSE(DE_HANDLE_VALID(de_view_create(f->r, NULL))); /* (unrelated: refused) */
    ASSERT_EQ(frame(f), DE_OK);
    de__view_info dead;
    EXPECT_FALSE(de__view_info_get(f->r, v, &dead));
    /* The render side retired it once the frame fence passed its last frame; its output texture
     * and its graph's GPU objects wait in the RHI's deferred destruction while the queues still
     * have the frames that used them. */
    EXPECT_EQ(de__views_retired_count(f->r), 0u);
    (void)de__gpu_collect(f->d);
    EXPECT_GT(de__gpu_deferred_count(f->d), deferred_before);
    de__gpu_null_set_manual_completion(f->d, false); /* completes everything */
    (void)de__gpu_collect(f->d);
    EXPECT_EQ(de__gpu_deferred_count(f->d), 0u);
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}

/* ---- Hooks and stages ----------------------------------------------------------------------- */

#define MAX_CALLS 128u

typedef struct call_log {
    u32 count;
    u32 view[MAX_CALLS];
    char what[MAX_CALLS][24];
} call_log;

static call_log g_calls;

static void log_call(u32 view_id, const char *what) {
    if (g_calls.count < MAX_CALLS) {
        g_calls.view[g_calls.count] = view_id;
        snprintf(g_calls.what[g_calls.count], sizeof g_calls.what[0], "%s", what);
        ++g_calls.count;
    }
}

/* One object for register and unregister: identical string literals need not share storage. */
static char k_vis_a[] = "vis.a";

static void stage_fn(de__view_frame *vf, void *user) {
    log_call(vf->view.id, (const char *)user);
}

static void hook_fn(de_rg *g, de_view v, void *user) {
    (void)g;
    log_call(v.id, (const char *)user);
}

TEST_F(views, hooks_called_in_order, vfx) {
    start(f, DE_GPU_NULL);
    memset(&g_calls, 0, sizeof g_calls);
    de_renderer *r = f->r;
    /* Registered out of order on purpose. */
    ASSERT_EQ(
        de__view_register_stage(r, DE__VIEW_SLOT_OUTPUT, DE__VIEW_ORDER_UI, "out", stage_fn, "out"),
        DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIEW_ORDER_TONEMAP + 5, "post+",
                                      stage_fn, "post+"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIEW_ORDER_TONEMAP, "tonemap",
                                      stage_fn, "tonemap"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_POST, -1, "post-", stage_fn, "post-"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_TRANSPARENT, 0, "transparent", stage_fn,
                                      "transparent"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_RT, 0, "rt", stage_fn, "rt"), DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, 0, "light", stage_fn, "light"),
              DE_OK);
    ASSERT_EQ(
        de__view_register_stage(r, DE__VIEW_SLOT_VOLUMETRICS, 0, "volume", stage_fn, "volume"),
        DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, 0, "vis.a", stage_fn, k_vis_a),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, 0, "vis.b", stage_fn, "vis.b"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, -10, "vis.first", stage_fn,
                                      "vis.first"),
              DE_OK);
    de_render_add_hook(r, DE_HOOK_UI, hook_fn, "H.ui");
    de_render_add_hook(r, DE_HOOK_AFTER_TONEMAP, hook_fn, "H.after_tm");
    de_render_add_hook(r, DE_HOOK_BEFORE_TONEMAP, hook_fn, "H.before_tm");
    de_render_add_hook(r, DE_HOOK_AFTER_TRANSPARENT, hook_fn, "H.after_tr");
    de_render_add_hook(r, DE_HOOK_AFTER_LIGHTING, hook_fn, "H.after_light");
    de_render_add_hook(r, DE_HOOK_AFTER_GBUFFER, hook_fn, "H.after_gbuffer");
    de_render_add_hook(r, DE_HOOK_UI, hook_fn, "H.ui2");
    /* Refused: unknown point, NULL callback. */
    de_render_add_hook(r, (de_rg_hook)42, hook_fn, "bad");
    de_render_add_hook(r, DE_HOOK_UI, NULL, NULL);
    EXPECT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_COUNT, 0, "bad", stage_fn, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_POST, 0, "bad", NULL, NULL),
              DE_ERR_INVALID_ARGUMENT);

    const de_view a = view(f, "a", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view b = view(f, "b", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    (void)camera(f, b, 1.0);
    (void)camera(f, a, 0.0);
    ASSERT_EQ(frame(f), DE_OK);
    static const char *const want[] = {
        "vis.first", "vis.a",         "vis.b",       "H.after_gbuffer", "light",
        "rt",        "H.after_light", "transparent", "H.after_tr",      "volume",
        "post-",     "H.before_tm",   "tonemap",     "H.after_tm",      "post+",
        "out",       "H.ui",          "H.ui2"};
    const u32 nw = (u32)(sizeof want / sizeof want[0]);
    ASSERT_EQ(g_calls.count, 2u * nw);
    for (u32 vi = 0; vi < 2; ++vi)
        for (u32 i = 0; i < nw; ++i) {
            EXPECT_EQ(g_calls.view[vi * nw + i], vi == 0 ? a.id : b.id);
            EXPECT_STREQ(g_calls.what[vi * nw + i], want[i]);
        }
    /* Unregistering takes effect in the next frame. */
    de__view_unregister_stage(r, stage_fn, k_vis_a); /* by (fn, user) */
    memset(&g_calls, 0, sizeof g_calls);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(g_calls.count, 2u * (nw - 1u));
    EXPECT_STREQ(g_calls.what[1], "vis.b");
    stop(f);
}

/* Stages that add a pass loading and writing the view's colour, named after themselves. */
static void pass_stage(de__view_frame *vf, void *user) {
    de_rg_pass *p = de_rg_add_pass(vf->graph, (const char *)user, DE_QUEUE_GRAPHICS, NULL, NULL);
    ASSERT_TRUE(p != NULL);
    de_rg_read(p, vf->color, DE_ACCESS_RENDER_TARGET);
    de_rg_write(p, vf->color, DE_ACCESS_RENDER_TARGET);
}

TEST_F(views, pass_registration_order, vfx) {
    start(f, DE_GPU_NULL);
    de_renderer *r = f->r;
    /* Slot, then order, then registration: the passes end up p1 .. p6 in every view. */
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_POST, 0, "p6", pass_stage, "p6"), DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, 3, "p4", pass_stage, "p4"), DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, 3, "p5", pass_stage, "p5"), DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, 1, "p2", pass_stage, "p2"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, -3, "p3", pass_stage, "p3"),
              DE_OK);
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, 0, "p1", pass_stage, "p1"),
              DE_OK);
    const de_view a = view(f, "a", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view b = view(f, "b", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    (void)camera(f, a, 0.0);
    (void)camera(f, b, 1.0);
    de__gpu_null_log_enable(f->d, true);
    ASSERT_EQ(frame(f), DE_OK);
    de__gpu_null_log_enable(f->d, false);
    /* "gpu_scene.view" (DENG-177): the GPU scene's stage right after the debug clear, which
     * uploads each view's new scene constants in its first frame. */
    static const char *const want[] = {
        "view.debug_clear", "gpu_scene.view", "p1", "p2", "p3", "p4", "p5", "p6"};
    const u32 nw = (u32)(sizeof want / sizeof want[0]);
    u32 seen[2] = {0, 0};
    bool ok = true;
    const u32 n = de__gpu_null_log_count(f->d);
    for (u32 i = 0; i < n; ++i) {
        const de__gpu_null_entry *e = de__gpu_null_log_entry(f->d, i);
        if (e->op != DE__GPU_NULL_OP_MARKER_PUSH)
            continue;
        /* Lists are named "<graph> b<batch>.<chunk>": "view:a ..." or "view:b ...". */
        const u32 vi = strncmp(e->list, "view:a", 6) == 0   ? 0u
                       : strncmp(e->list, "view:b", 6) == 0 ? 1u
                                                            : 2u;
        if (vi == 2u)
            continue;
        if (seen[vi] >= nw || strcmp(e->text, want[seen[vi]]) != 0) {
            printf("view %u: marker %u is %s\n", vi, seen[vi], e->text);
            ok = false;
        }
        ++seen[vi];
    }
    EXPECT_TRUE(ok);
    EXPECT_EQ(seen[0], nw);
    EXPECT_EQ(seen[1], nw);
    stop(f);
}

/* ---- DENG-1140: the UI draws in output pixels, after scale and AA ---------------------------- */

typedef struct ui_probe {
    de_renderer *r;
    de_view view;
    u32 hooks;
    u32 size_w, size_h;     /* de_view_size at DE_HOOK_UI */
    u32 info_w, info_h;     /* de_view_hook_info at DE_HOOK_UI */
    de_gpu_format format;   /* de_view_hook_info().color_format */
    bool color_valid;       /* de_view_color at DE_HOOK_UI */
    u32 stages;             /* the internal stage at DE__VIEW_ORDER_UI */
    bool on_output;         /* that stage: color is the output */
    u32 out_w, out_h;       /* that stage: output_width x output_height */
    u32 stage_w, stage_h;   /* that stage: width x height */
} ui_probe;

static void ui_probe_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    (void)cmd;
    (void)pass;
    (void)user;
}

static void ui_probe_hook(de_rg *g, de_view v, void *user) {
    ui_probe *p = (ui_probe *)user;
    if (v.id != p->view.id)
        return;
    ++p->hooks;
    de_view_size(p->r, v, &p->size_w, &p->size_h);
    de_render_hook_info hi;
    if (de_view_hook_info(p->r, v, &hi)) {
        p->info_w = hi.width;
        p->info_h = hi.height;
        p->format = hi.color_format;
    }
    const de_rg_resource color = de_view_color(p->r, v);
    p->color_valid = DE_HANDLE_VALID(color);
    if (!p->color_valid)
        return;
    /* A UI-like draw onto the colour, named so the pass order can be read back. */
    de_rg_pass *pass = de_rg_add_pass(g, "test.ui", DE_QUEUE_GRAPHICS, ui_probe_execute, p);
    if (pass != NULL) {
        de_rg_read(pass, color, DE_ACCESS_RENDER_TARGET);
        de_rg_write(pass, color, DE_ACCESS_RENDER_TARGET);
    }
}

static void ui_probe_stage(de__view_frame *vf, void *user) {
    ui_probe *p = (ui_probe *)user;
    if (vf->view.id != p->view.id)
        return;
    ++p->stages;
    p->on_output = vf->color.id == vf->output.id;
    p->out_w = vf->output_width;
    p->out_h = vf->output_height;
    p->stage_w = vf->width;
    p->stage_h = vf->height;
}

/* Index of the first marker `name` of the main view's graph in the null log, or UINT32_MAX. */
static u32 marker_index(vfx *f, const char *name) {
    const u32 n = de__gpu_null_log_count(f->d);
    for (u32 i = 0; i < n; ++i) {
        const de__gpu_null_entry *e = de__gpu_null_log_entry(f->d, i);
        if (e->op == DE__GPU_NULL_OP_MARKER_PUSH && strncmp(e->list, "view:main", 9) == 0 &&
            strcmp(e->text, name) == 0)
            return i;
    }
    return UINT32_MAX;
}

/* DENG-1140: with render scale 1 or 2 (upscaler NONE), with no AA, FXAA or SMAA, everything of the
 * output slot (the UI composite, DE_HOOK_UI) draws at the viewport size in output pixels, on a
 * render target, after the scale and AA passes. Before, at scale 2 the UI got the 2x internal
 * colour (drawn at half size), and with FXAA (or SMAA) a storage texture (not drawn). At scale 1
 * without AA the tonemapped colour is already such a target, so it stays (no early resolve). */
TEST_F(views, ui_draws_in_output_pixels, vfx) {
    start(f, DE_GPU_NULL);
    const bool composite = de__composite_ready(de__views_composite(f->r));
    const de_view mv = de_renderer_main_view(f->r);
    (void)camera(f, mv, 0.0);
    ui_probe p = {.r = f->r, .view = mv};
    de_render_add_hook(f->r, DE_HOOK_UI, ui_probe_hook, &p);
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_OUTPUT, DE__VIEW_ORDER_UI,
                                      "test.ui_stage", ui_probe_stage, &p),
              DE_OK);
    const u32 W = DE__RENDER_OFFSCREEN_WIDTH, H = DE__RENDER_OFFSCREEN_HEIGHT;
    static const f32 scales[2] = {1.0f, 2.0f};
    static const de_antialias aas[3] = {DE_AA_NONE, DE_AA_FXAA, DE_AA_SMAA};
    static const char *const aa_names[3] = {"no AA", "FXAA", "SMAA"};
    for (u32 si = 0; si < 2; ++si)
        for (u32 ai = 0; ai < 3; ++ai) {
            de_render_settings s = de_renderer_get_settings(f->r);
            s.upscaler = DE_UPSCALE_NONE;
            s.render_scale = scales[si];
            s.aa = aas[ai];
            de_renderer_set_settings(f->r, &s);
            ASSERT_EQ(frame(f), DE_OK);
            p = (ui_probe){.r = f->r, .view = mv};
            de__gpu_null_log_enable(f->d, true);
            ASSERT_EQ(frame(f), DE_OK);
            de__gpu_null_log_enable(f->d, false);
            printf("scale %.0f, %s: hook %ux%u, info %ux%u, stage %ux%u on_output %d\n",
                   (double)scales[si], aa_names[ai], p.size_w, p.size_h, p.info_w,
                   p.info_h, p.stage_w, p.stage_h, (int)p.on_output);
            const de__view_info vi = info(f, mv);
            EXPECT_EQ(vi.width, (u32)(W * scales[si])); /* still rendered at the internal size */
            EXPECT_EQ(vi.height, (u32)(H * scales[si]));
            /* The output slot gets the output: the viewport in output pixels. */
            EXPECT_EQ(p.stages, 1u);
            EXPECT_EQ(p.out_w, W);
            EXPECT_EQ(p.out_h, H);
            EXPECT_EQ(p.hooks, 1u);
            EXPECT_TRUE(p.color_valid);
            EXPECT_EQ(p.format, DE__VIEW_OUTPUT_FORMAT);
            if (!composite && scales[si] != 1.0f)
                continue; /* no composite shader in this build: nothing can scale */
            if (scales[si] != 1.0f)
                EXPECT_TRUE(p.on_output); /* resolved to the output before the UI */
            EXPECT_EQ(p.stage_w, W);
            EXPECT_EQ(p.stage_h, H);
            EXPECT_EQ(p.size_w, W);
            EXPECT_EQ(p.size_h, H);
            EXPECT_EQ(p.info_w, W);
            EXPECT_EQ(p.info_h, H);
            /* Order: FXAA or SMAA (when it runs), then the resolve to the output, then the UI.
             * Without scale or AA the colour can already be an output-sized target: no early
             * resolve. */
            const u32 ui = marker_index(f, "test.ui"), res = marker_index(f, "view.resolve"),
                      fx = marker_index(f, "post.fxaa"), sm = marker_index(f, "post.smaa.blend");
            EXPECT_NE(ui, UINT32_MAX);
            if (scales[si] != 1.0f || fx != UINT32_MAX || sm != UINT32_MAX) {
                EXPECT_NE(res, UINT32_MAX);
                EXPECT_LT(res, ui);
            }
            if (fx != UINT32_MAX)
                EXPECT_LT(fx, res);
            if (sm != UINT32_MAX)
                EXPECT_LT(sm, res);
        }
    stop(f);
}

/* ---- Metal: pixels and validation ----------------------------------------------------------- */

/* The offscreen target read back (RGBA8, rows of DE__RENDER_OFFSCREEN_WIDTH * 4 bytes), or the
 * texture `t` of `w` x `h`. Caller frees with free(). */
static u8 *readback(vfx *f, de_gpu_texture t, u32 w, u32 h, u32 access) {
    de_gpu_wait_idle(f->d);
    const u32 pitch = (w * 4u + 255u) & ~255u;
    de_gpu_buffer rb = de_gpu_buffer_create(f->d, &(de_gpu_buffer_desc){.size = (u64)pitch * h,
                                                                        .usage = DE_USAGE_COPY_DST,
                                                                        .memory = DE_MEM_READBACK,
                                                                        .name = "views readback"});
    if (!DE_HANDLE_VALID(rb))
        return NULL;
    de_gpu_cmd *c = de_gpu_cmd_begin(f->d, DE_QUEUE_GRAPHICS, "views readback");
    if (access != DE_ACCESS_COPY_SRC) {
        const de_gpu_barrier b = {.texture = t, .before = access, .after = DE_ACCESS_COPY_SRC};
        de_gpu_cmd_barriers(c, &b, 1);
    }
    de_gpu_cmd_copy_texture_to_buffer(c, rb, 0, pitch, t, 0, 0);
    if (access != DE_ACCESS_COPY_SRC) {
        const de_gpu_barrier b = {.texture = t, .before = DE_ACCESS_COPY_SRC, .after = access};
        de_gpu_cmd_barriers(c, &b, 1);
    }
    const de_gpu_fence fence = de_gpu_fence_create(f->d, 0);
    const de_gpu_submit s = {.cmds = &c, .cmd_count = 1, .signal = fence, .signal_value = 1};
    u8 *out = NULL;
    if (de_gpu_queue_submit(f->d, DE_QUEUE_GRAPHICS, &s) == DE_OK &&
        de_gpu_fence_wait(f->d, fence, 1, WAIT_NS) == DE_OK) {
        const u8 *px = (const u8 *)de_gpu_buffer_map(f->d, rb);
        out = (u8 *)malloc((size_t)w * h * 4u);
        if (px != NULL && out != NULL)
            for (u32 y = 0; y < h; ++y)
                memcpy(out + (size_t)y * w * 4u, px + (size_t)y * pitch, (size_t)w * 4u);
    }
    de_gpu_fence_destroy(f->d, fence);
    de_gpu_buffer_destroy(f->d, rb);
    return out;
}

/* The pixel at (x, y) of a `w`-wide RGBA8 image is the view colour of `name` (+-2). */
static bool pixel_is(const u8 *img, u32 w, u32 x, u32 y, const char *name) {
    f32 c[4];
    de__view_debug_color(name, c);
    const u8 *p = img + ((size_t)y * w + x) * 4u;
    for (u32 k = 0; k < 3; ++k) {
        const int want = (int)(c[k] * 255.0f + 0.5f);
        if (abs((int)p[k] - want) > 2) {
            printf("(%u, %u) of %s: got %u %u %u, want %d %d %d\n", x, y, name, p[0], p[1], p[2],
                   (int)(c[0] * 255.0f + 0.5f), (int)(c[1] * 255.0f + 0.5f),
                   (int)(c[2] * 255.0f + 0.5f));
            return false;
        }
    }
    return true;
}

TEST_F(views, metal_split_rtt_readback, vfx) {
    start(f, DE_GPU_METAL);
    if (!de__composite_ready(de__views_composite(f->r)))
        SKIP("no composite shader in this build (the cooker and Slang are needed)");
    const de_gpu_texture t = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 256,
                                     .height = 256,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                              DE_USAGE_COPY_SRC,
                                     .name = "monitor"});
    ASSERT_TRUE(DE_HANDLE_VALID(t));
    const de_view l = view(f, "left", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    const de_view r = view(f, "right", 0.5f, 0, 0.5f, 1, 1, (de_gpu_texture){0});
    const de_view m = view(f, "monitor", 0, 0, 0, 0, -1, t);
    (void)camera(f, l, 0.0);
    (void)camera(f, r, 1.0);
    (void)camera(f, m, 2.0);
    de_view_set_render_scale(f->r, r, 0.5f);
    inset_hook h = {.r = f->r, .consumer = l, .tex = t};
    de_render_add_hook(f->r, DE_HOOK_UI, inset_fn, &h);
    for (u32 k = 0; k < 4; ++k)
        ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, r).width, 320u);
    EXPECT_EQ(info(f, l).width, 640u);
    const u32 W = DE__RENDER_OFFSCREEN_WIDTH, H = DE__RENDER_OFFSCREEN_HEIGHT;
    u8 *img = readback(f, de__renderer_offscreen(f->r), W, H, DE__RENDER_OFFSCREEN_FINAL_ACCESS);
    ASSERT_TRUE(img != NULL);
    EXPECT_TRUE(pixel_is(img, W, 100, 100, "monitor")); /* inset: left view's top-left quarter */
    EXPECT_TRUE(pixel_is(img, W, 300, 170, "monitor"));
    EXPECT_TRUE(pixel_is(img, W, 330, 190, "left")); /* outside the inset */
    EXPECT_TRUE(pixel_is(img, W, 600, 600, "left"));
    EXPECT_TRUE(pixel_is(img, W, 641, 10, "right")); /* half resolution, scaled up */
    EXPECT_TRUE(pixel_is(img, W, 1279, 719, "right"));
    free(img);
    u8 *tex = readback(f, t, 256, 256, DE_ACCESS_SHADER_READ);
    ASSERT_TRUE(tex != NULL);
    EXPECT_TRUE(pixel_is(tex, 256, 0, 0, "monitor"));
    EXPECT_TRUE(pixel_is(tex, 256, 255, 255, "monitor"));
    free(tex);
    de_renderer_destroy(f->r);
    f->r = NULL;
    de_gpu_texture_destroy(f->d, t);
    stop(f);
}

/* DENG-1140: a UI-like quad laid out in output pixels covers exactly those output pixels, with
 * render scale 1 and 2 (upscaler NONE), with no AA, FXAA and SMAA. */
typedef struct ui_rect_hook {
    de_renderer *r;
    de_view consumer;
    de_gpu_texture tex;
    f32 rect[4]; /* output pixels */
    u32 drawn;
} ui_rect_hook;

static void ui_rect_fn(de_rg *g, de_view v, void *user) {
    ui_rect_hook *h = (ui_rect_hook *)user;
    if (v.id != h->consumer.id)
        return;
    const de_rg_resource color = de_view_color(h->r, v);
    if (!DE_HANDLE_VALID(color))
        return;
    const de_rg_resource src = de_rg_import_texture(g, h->tex, DE_ACCESS_SHADER_READ);
    de_rg_set_name(g, src, "monitor");
    const de__composite_item it = {.src = src,
                                   .rect = {h->rect[0], h->rect[1], h->rect[2], h->rect[3]}};
    if (de__composite_add(de__views_composite(h->r), g, g->arena, "test.ui_rect", color,
                          DE__VIEW_OUTPUT_FORMAT, NULL, &it, 1) != NULL)
        ++h->drawn;
}

TEST_F(views, metal_ui_output_pixels, vfx) {
    start(f, DE_GPU_METAL);
    if (!de__composite_ready(de__views_composite(f->r)))
        SKIP("no composite shader in this build (the cooker and Slang are needed)");
    const de_gpu_texture t = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 64,
                                     .height = 64,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                              DE_USAGE_COPY_SRC,
                                     .name = "monitor"});
    ASSERT_TRUE(DE_HANDLE_VALID(t));
    const de_view g = view(f, "game", 0, 0, 1, 1, 0, (de_gpu_texture){0});
    const de_view m = view(f, "monitor", 0, 0, 0, 0, -1, t);
    (void)camera(f, g, 0.0);
    (void)camera(f, m, 2.0);
    ui_rect_hook h = {.r = f->r, .consumer = g, .tex = t, .rect = {100, 60, 200, 120}};
    de_render_add_hook(f->r, DE_HOOK_UI, ui_rect_fn, &h);
    const u32 W = DE__RENDER_OFFSCREEN_WIDTH, H = DE__RENDER_OFFSCREEN_HEIGHT;
    static const f32 scales[2] = {1.0f, 2.0f};
    static const de_antialias aas[3] = {DE_AA_NONE, DE_AA_FXAA, DE_AA_SMAA};
    static const char *const aa_names[3] = {"no AA", "FXAA", "SMAA"};
    for (u32 si = 0; si < 2; ++si)
        for (u32 ai = 0; ai < 3; ++ai) {
            de_render_settings s = de_renderer_get_settings(f->r);
            s.upscaler = DE_UPSCALE_NONE;
            s.render_scale = scales[si];
            s.aa = aas[ai];
            de_renderer_set_settings(f->r, &s);
            h.drawn = 0;
            for (u32 k = 0; k < 3; ++k)
                ASSERT_EQ(frame(f), DE_OK);
            EXPECT_EQ(h.drawn, 3u);
            EXPECT_EQ(info(f, g).width, (u32)(W * scales[si]));
            u8 *img =
                readback(f, de__renderer_offscreen(f->r), W, H, DE__RENDER_OFFSCREEN_FINAL_ACCESS);
            ASSERT_TRUE(img != NULL);
            printf("scale %.0f, %s\n", (double)scales[si], aa_names[ai]);
            /* Inside the quad's output-pixel rect (100..299, 60..179), near each corner. */
            EXPECT_TRUE(pixel_is(img, W, 101, 61, "monitor"));
            EXPECT_TRUE(pixel_is(img, W, 298, 61, "monitor"));
            EXPECT_TRUE(pixel_is(img, W, 101, 178, "monitor"));
            EXPECT_TRUE(pixel_is(img, W, 298, 178, "monitor"));
            /* Just outside it: the game view. */
            EXPECT_TRUE(pixel_is(img, W, 98, 120, "game"));
            EXPECT_TRUE(pixel_is(img, W, 301, 120, "game"));
            EXPECT_TRUE(pixel_is(img, W, 200, 58, "game"));
            EXPECT_TRUE(pixel_is(img, W, 200, 181, "game"));
            EXPECT_TRUE(pixel_is(img, W, W - 1, H - 1, "game"));
            free(img);
        }
    de_renderer_destroy(f->r);
    f->r = NULL;
    de_gpu_texture_destroy(f->d, t);
    stop(f);
}

TEST_F(views, metal_destroy_in_flight, vfx) {
    start(f, DE_GPU_METAL);
    de_view keep = view(f, "keep", 0, 0, 0.5f, 1, 0, (de_gpu_texture){0});
    (void)camera(f, keep, 0.0);
    const de_gpu_texture t = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.format = DE_FMT_RGBA8_UNORM,
                                     .width = 64,
                                     .height = 64,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED,
                                     .name = "churn target"});
    /* Views made and destroyed every few frames, with no wait: frames in flight still use the
     * destroyed views' graphs and outputs when the next frame retires them. */
    de_view churn[3] = {{0}, {0}, {0}};
    de_entity cams[3] = {DE_ENTITY_NULL, DE_ENTITY_NULL, DE_ENTITY_NULL};
    u32 max_retired = 0;
    for (u32 k = 0; k < 30; ++k) {
        const u32 i = k % 3u;
        if (DE_HANDLE_VALID(churn[i])) {
            de_view_destroy(f->r, churn[i]);
            de_entity_despawn(f->w, cams[i]);
        }
        churn[i] = view(f, NULL, 0.5f, 0, 0.5f, 1, (i32)i + 1, i == 2 ? t : (de_gpu_texture){0});
        if (i == 1)
            de_view_set_render_scale(f->r, churn[i], 0.5f);
        cams[i] = camera(f, churn[i], (f64)k);
        ASSERT_EQ(frame(f), DE_OK);
        const u32 rc = de__views_retired_count(f->r);
        max_retired = rc > max_retired ? rc : max_retired;
    }
    printf("most retired views waiting at once: %u\n", max_retired);
    de_gpu_wait_idle(f->d);
    ASSERT_EQ(frame(f), DE_OK);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(de__views_retired_count(f->r), 0u);
    de_renderer_destroy(f->r);
    f->r = NULL;
    de_gpu_texture_destroy(f->d, t);
    stop(f);
}

/* DENG-163: settings are configuration only until each post stage lands. */
TEST(post_settings, zero_defaults) {
    const de_post_settings zero = {0};
    const de_post_settings p = de__post_settings_resolve(&zero);
    EXPECT_FALSE(p.bloom_disable);
    EXPECT_FALSE(p.dof_enable);
    EXPECT_FALSE(p.motion_blur_enable);
    EXPECT_FALSE(p.grading_disable);
    EXPECT_FALSE(p.grain_enable);
    EXPECT_FALSE(p.vignette_enable);
    EXPECT_FLOAT_EQ(p.bloom_intensity, 0.04f, 0);
    EXPECT_FLOAT_EQ(p.bloom_threshold, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_compensation, 0.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_min_ev100, -8.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_max_ev100, 16.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_speed_up, 3.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_speed_down, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.dof_focal_length_mm, 50.0f, 0);
    EXPECT_FLOAT_EQ(p.dof_f_stop, 2.8f, 0);
    EXPECT_FLOAT_EQ(p.dof_focus_distance, 10.0f, 0);
    EXPECT_FLOAT_EQ(p.motion_blur_shutter_angle, 180.0f, 0);
    EXPECT_EQ(p.motion_blur_samples, 8u);
    EXPECT_EQ(p.grading_lut.id, 0u);
    EXPECT_FLOAT_EQ(p.grading_lut_weight, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.grain_intensity, 0.05f, 0);
    EXPECT_FLOAT_EQ(p.grain_size, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.vignette_intensity, 0.3f, 0);
    EXPECT_FLOAT_EQ(p.vignette_smoothness, 0.5f, 0);
    EXPECT_FLOAT_EQ(p.vignette_roundness, 1.0f, 0);
    const de_hdr_settings h = de__hdr_settings_resolve(NULL);
    EXPECT_FLOAT_EQ(h.paper_white_nits, 200.0f, 0);
    EXPECT_FLOAT_EQ(h.peak_nits, 1000.0f, 0);
    EXPECT_FLOAT_EQ(h.ui_brightness_nits, 200.0f, 0);
    EXPECT_FALSE(h.force_sdr);
}

TEST(post_settings, sanitize_and_normalize_once) {
    de_post_settings p = {.bloom_disable = true,
                          .dof_enable = true,
                          .bloom_intensity = -1,
                          .bloom_threshold = NAN,
                          .exposure_min_ev100 = 20,
                          .exposure_max_ev100 = -20,
                          .exposure_compensation = INFINITY,
                          .dof_f_stop = 1000,
                          .motion_blur_samples = UINT32_MAX,
                          .grading_lut = {91},
                          .grading_lut_weight = 3,
                          .grain_size = 100};
    p = de__post_settings_resolve(&p);
    EXPECT_TRUE(p.bloom_disable);
    EXPECT_TRUE(p.dof_enable);
    EXPECT_FLOAT_EQ(p.bloom_intensity, 0.04f, 0);
    EXPECT_FLOAT_EQ(p.bloom_threshold, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_min_ev100, -20.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_max_ev100, 20.0f, 0);
    EXPECT_FLOAT_EQ(p.exposure_compensation, 0.0f, 0);
    EXPECT_FLOAT_EQ(p.dof_f_stop, 128.0f, 0);
    EXPECT_EQ(p.motion_blur_samples, 64u);
    EXPECT_EQ(p.grading_lut.id, 91u);
    EXPECT_FLOAT_EQ(p.grading_lut_weight, 1.0f, 0);
    EXPECT_FLOAT_EQ(p.grain_size, 16.0f, 0);
    const de_post_settings again = de__post_settings_resolve(&p);
    EXPECT_FLOAT_EQ(again.bloom_intensity, p.bloom_intensity, 0);
    EXPECT_FLOAT_EQ(again.exposure_min_ev100, p.exposure_min_ev100, 0);
    EXPECT_FLOAT_EQ(again.dof_f_stop, p.dof_f_stop, 0);
    EXPECT_FLOAT_EQ(again.grain_size, p.grain_size, 0);
    de_hdr_settings h = {.paper_white_nits = 2000,
                         .peak_nits = 100,
                         .ui_brightness_nits = INFINITY,
                         .force_sdr = true};
    h = de__hdr_settings_resolve(&h);
    EXPECT_FLOAT_EQ(h.peak_nits, 2000.0f, 0);
    EXPECT_FLOAT_EQ(h.ui_brightness_nits, 200.0f, 0);
    EXPECT_TRUE(h.force_sdr);
}

typedef struct post_observation {
    de_view view;
    f32 bloom[2];
    u64 frame[2];
    u32 count;
} post_observation;
static void observe_post_settings(de__view_frame *vf, void *user) {
    post_observation *p = user;
    if (vf->view.id == p->view.id && p->count < 2) {
        p->frame[p->count] = vf->frame_index;
        p->bloom[p->count++] = vf->post.bloom_intensity;
    }
}

TEST_F(views, post_settings_copy_reset_generation_and_frame_snapshot, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 0)));
    const de_view other = view(f, "post", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(other));
    post_observation observed = {.view = main};
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_POST, 0, "observe.post",
                                      observe_post_settings, &observed),
              DE_OK);
    de_post_settings input = {.bloom_intensity = 0.2f, .dof_enable = true};
    de_view_set_post(f->r, main, &input);
    input.bloom_intensity = 0.9f; /* setter owns its copy */
    EXPECT_FLOAT_EQ(de_view_get_post(f->r, main).bloom_intensity, 0.2f, 0);
    EXPECT_TRUE(de_view_get_post(f->r, main).dof_enable);
    EXPECT_FLOAT_EQ(de_view_get_post(f->r, other).bloom_intensity, 0.04f, 0);
    ASSERT_EQ(frame(f), DE_OK);
    de_view_set_post(f->r, main, NULL);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(observed.count, 2u);
    EXPECT_GT(observed.frame[1], observed.frame[0]);
    EXPECT_FLOAT_EQ(observed.bloom[0], 0.2f, 0);
    EXPECT_FLOAT_EQ(observed.bloom[1], 0.04f, 0);
    EXPECT_FALSE(de_view_get_post(f->r, main).dof_enable);
    de_view_set_post(f->r, other, &input);
    de_view_destroy(f->r, other);
    de_view_set_post(f->r, other, &input); /* stale setter is harmless */
    const de_view replacement = view(f, "replacement", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(replacement));
    EXPECT_FLOAT_EQ(de_view_get_post(f->r, replacement).bloom_intensity, 0.04f, 0);
    EXPECT_FLOAT_EQ(de_view_get_post(f->r, other).bloom_intensity, 0.04f, 0);
    de_view_set_post(NULL, main, &input);
    EXPECT_FLOAT_EQ(de_view_get_post(NULL, main).bloom_intensity, 0.04f, 0);
    stop(f);
}

/* ---- DENG-1288: a dynamic-resolution target keeps the render-graph GPU timers on ----------------- */

static u32 timed_frames(vfx *f, u32 warm, u32 count) {
    u32 timed = 0;
    for (u32 i = 0; i < warm + count; ++i) {
        EXPECT_EQ(frame(f), DE_OK);
        if (i >= warm && de_renderer_stats(f->r)->gpu_ms > 0.0f)
            ++timed;
    }
    return timed;
}

TEST_F(views, dynres_target_keeps_gpu_timers_on_metal, vfx) {
    start(f, DE_GPU_METAL);
    const de_view mv = de_renderer_main_view(f->r);
    (void)camera(f, (de_view){0}, 0.0);
    for (u32 i = 0; i < 2; ++i)
        ASSERT_EQ(frame(f), DE_OK); /* the graph registers r.rg_gpu_timers */
    const de_cvar timers = de_cvar_find("r.rg_gpu_timers");
    ASSERT_TRUE(DE_HANDLE_VALID(timers));
    set_cvar("r.rg_gpu_timers", "0");
    /* No target: no samples, the timers stay off (output as before). */
    EXPECT_EQ(timed_frames(f, 4, 8), 0u);
    EXPECT_FALSE(de_cvar_bool(timers));
    /* A target: a sample in every frame although the cvar said off. */
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.dynamic_res_target_ms = 16.6f;
    de_view_set_settings(f->r, mv, &s);
    EXPECT_EQ(timed_frames(f, 4, 8), 8u);
    EXPECT_TRUE(de_cvar_bool(timers));
    /* Target 0 again: the timers go back to what the game had. */
    s.dynamic_res_target_ms = 0.0f;
    de_view_set_settings(f->r, mv, &s);
    EXPECT_EQ(timed_frames(f, 4, 8), 0u);
    EXPECT_FALSE(de_cvar_bool(timers));
    /* A game that turned them on itself keeps them on. */
    set_cvar("r.rg_gpu_timers", "1");
    s.dynamic_res_target_ms = 16.6f;
    de_view_set_settings(f->r, mv, &s);
    EXPECT_EQ(timed_frames(f, 4, 4), 4u);
    s.dynamic_res_target_ms = 0.0f;
    de_view_set_settings(f->r, mv, &s);
    EXPECT_EQ(timed_frames(f, 4, 4), 4u);
    EXPECT_TRUE(de_cvar_bool(timers));
    set_cvar("r.rg_gpu_timers", "1");
}

/* ---- DENG-1291: render on demand ------------------------------------------------------------ */

TEST_F(views, render_on_demand_skips_unchanged_frames, vfx) {
    start(f, DE_GPU_NULL);
    const de_view main = de_renderer_main_view(f->r);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, main, 0)));
    /* Off by default: every frame renders and none is skipped. */
    EXPECT_FALSE(de_renderer_render_on_demand(f->r));
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_EQ(frame(f), DE_OK);
        EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    }
    const u32 base = info(f, main).executed;
    EXPECT_EQ(base, 4u);
    EXPECT_EQ(de_renderer_stats(f->r)->frames_skipped, 0u);

    /* On: the frame that turns it on renders; then nothing woke it, so the frames skip. */
    de_renderer_set_render_on_demand(f->r, true);
    EXPECT_TRUE(de_renderer_render_on_demand(f->r));
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    for (u32 i = 0; i < 5; ++i) {
        ASSERT_EQ(frame(f), DE_OK);
        EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);
        EXPECT_FLOAT_EQ(de_renderer_stats(f->r)->gpu_ms, 0.0f, 0.0);
        EXPECT_EQ(de_renderer_stats(f->r)->pass_count, 0u);
        EXPECT_EQ(de_renderer_stats(f->r)->gpu_scene_upload_bytes, 0u);
    }
    EXPECT_EQ(info(f, main).executed, base + 1u);
    EXPECT_EQ(de_renderer_stats(f->r)->frames_skipped, 5u);

    /* The client wakes it: that frame renders, the next one skips again. */
    de_renderer_mark_dirty(f->r);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    EXPECT_EQ(info(f, main).executed, base + 2u);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);
    de_view_mark_dirty(f->r, main);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, main).executed, base + 3u);
    /* A stale handle wakes nothing. */
    de_view_mark_dirty(f->r, (de_view){0});
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);

    /* A view setter wakes it; so does a change of the settings. */
    de_view_set_max_fps(f->r, main, 0);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);
    de_render_settings s = de_renderer_get_settings(f->r);
    s.render_scale = s.render_scale == 1.0f ? 0.75f : 1.0f;
    de_renderer_set_settings(f->r, &s);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);

    /* A paused view: one frame composites the change, then the frames skip; resuming wakes it. */
    const de_view inset = view(f, "inset", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(inset));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 1)));
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    const u32 inset_runs = info(f, inset).executed;
    de_view_set_paused(f->r, inset, true);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_EQ(frame(f), DE_OK);
        EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);
    }
    EXPECT_EQ(info(f, inset).executed, inset_runs);
    de_view_set_paused(f->r, inset, false);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    EXPECT_EQ(info(f, inset).executed, inset_runs + 1u);

    /* Off again: every frame renders. */
    de_renderer_set_render_on_demand(f->r, false);
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_EQ(frame(f), DE_OK);
        EXPECT_FALSE(de_renderer_stats(f->r)->frame_skipped);
    }
    stop(f);
}

/* DENG-1297: a read-only query never wakes a renderer that renders on demand. */
TEST_F(views, layout_info_query_does_not_dirty, vfx) {
    start(f, DE_GPU_NULL);
    de_renderer_set_render_on_demand(f->r, true);
    const de_view inset = view(f, "inset", 0, 0, 0.5f, 0.5f, 1, (de_gpu_texture){0});
    ASSERT_TRUE(DE_HANDLE_VALID(inset));
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, inset, 1)));
    ASSERT_EQ(frame(f), DE_OK);
    de_view_set_paused(f->r, inset, true);
    ASSERT_EQ(frame(f), DE_OK);
    for (u32 i = 0; i < 4; ++i) {
        de_view_frame_info li;
        (void)de_view_layout_info(f->r, inset, &li);
        (void)de_view_layout_info(f->r, (de_view){0}, &li);
        ASSERT_EQ(frame(f), DE_OK);
        EXPECT_TRUE(de_renderer_stats(f->r)->frame_skipped);
    }
    stop(f);
}

/* ---- DENG-1292: dynamic resolution, seed and hold ------------------------------------------- */

TEST_F(views, dynres_seed_and_hold_without_a_target, vfx) {
    start(f, DE_GPU_NULL);
    const de_view mv = de_renderer_main_view(f->r);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, (de_view){0}, 0.0)));
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.render_scale = 1.0f;
    s.dynamic_res_target_ms = 0.0f;
    s.dynamic_res_min_scale = 0.5f;
    de_view_set_settings(f->r, mv, &s);
    ASSERT_EQ(frame(f), DE_OK);
    const u32 full_w = info(f, mv).width;
    ASSERT_TRUE(full_w > 3u);
    /* Default: unchanged. A seed alone waits for a controller (no target, no hold). */
    de_view_dynres_seed(f->r, mv, 0.5f);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, mv).width, full_w);
    /* A hold with a target of 0 renders at the held scale (the pending seed: 0.5). */
    de_view_dynres_hold(f->r, mv, 0.0f);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, mv).width, full_w / 2u);
    /* Hold at a given scale. */
    de_view_dynres_hold(f->r, mv, 0.75f);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, mv).width, (full_w * 3u + 2u) / 4u);
    /* Release with a target of 0: back to render_scale. */
    de_view_dynres_release(f->r, mv);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, mv).width, full_w);
    /* A stale handle is ignored. */
    de_view_dynres_seed(f->r, (de_view){0}, 0.5f);
    de_view_dynres_hold(f->r, (de_view){0}, 0.5f);
    de_view_dynres_release(f->r, (de_view){0});
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_EQ(info(f, mv).width, full_w);
    stop(f);
}

TEST_F(views, dynres_seed_starts_a_target_controller, vfx) {
    start(f, DE_GPU_NULL);
    const de_view mv = de_renderer_main_view(f->r);
    ASSERT_TRUE(de_entity_alive(f->w, camera(f, (de_view){0}, 0.0)));
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.render_scale = 1.0f;
    s.dynamic_res_target_ms = 16.6f;
    s.dynamic_res_min_scale = 0.5f;
    de_view_dynres_seed(f->r, mv, 0.5f); /* before the controller starts */
    de_view_set_settings(f->r, mv, &s);
    ASSERT_EQ(frame(f), DE_OK);
    const u32 w = info(f, mv).width; /* the controller started at the seed, not at 1 */
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(info(f, mv).width <= w);
    s.dynamic_res_target_ms = 0.0f;
    de_view_set_settings(f->r, mv, &s);
    ASSERT_EQ(frame(f), DE_OK);
    EXPECT_TRUE(info(f, mv).width > w); /* off: render_scale 1 again */
    stop(f);
}
