/*
 * test_material_2d.c: 2D materials, screen-space quads and posts (DENG-985). Executable
 * test_material_2d, CTest names material_2d.<test>.
 *
 * Null backend only (headless): material creation and validation, parameter and texture checks,
 * stale handles, draw validation, the batch split (material, layer, view, stage, posts), the
 * capacity limits, the pure call sort, and frames recorded through the render hooks. No golden
 * image: pixels are not compared here.
 */
#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_ecs.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>

#include "render/components_internal.h"
#include "render/renderer_internal.h"
#include "render/sprite/material_2d.h"
#include "render/world/render_world.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- Fixture -------------------------------------------------------------------------------- */

typedef struct mfx {
    de_tracking_allocator track, dev_track;
    de_allocator alloc, dev_alloc;
    de_type_registry *types;
    de_world *w;
    de_gpu_device *d;
    de_renderer *r;
    DeRenderComponents ids;
    de_builtin_component_ids bi;
} mfx;

static void set_cvar(const char *name, const char *value) {
    const de_cvar cv = de_cvar_find(name);
    if (DE_HANDLE_VALID(cv))
        (void)de_cvar_set(cv, value);
}

static void start(mfx *f) {
    f->alloc = de_tracking_allocator_init(&f->track, NULL, DE_MEM_RENDER);
    f->dev_alloc = de_tracking_allocator_init(&f->dev_track, NULL, DE_MEM_RENDER);
    de_fp_env_init_thread();
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL,
                                                         .allocator = &f->dev_alloc,
                                                         .pipeline_cache_dir = ""},
                                   &f->d),
              DE_OK);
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

static void stop(mfx *f) {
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

static void mfx_setup(mfx *f) {
    (void)f;
}

static void mfx_teardown(mfx *f) {
    if (f->r != NULL || f->w != NULL || f->d != NULL)
        stop(f);
}

static de_result frame(mfx *f) {
    de_result r = de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60.0f, 0.0f);
    if (r == DE_OK)
        r = de_world_run_schedule(f->w, DE_SCHEDULE_EXTRACT, 1.0f / 60.0f, 0.0f);
    if (r == DE_OK)
        r = de__render_extract_and_kick(f->r, f->w);
    return r;
}

static de_entity camera(mfx *f, de_view v) {
    const de_component comps[2] = {f->bi.transform, f->ids.camera};
    de_entity e = DE_ENTITY_NULL;
    if (de_entity_spawn_with(f->w, comps, 2, &e) != DE_OK)
        return DE_ENTITY_NULL;
    de_transform t = de_transform_identity();
    t.position = (de_dvec3){0.0, 0.0, 2.0};
    *(DeTransform *)de_entity_get(f->w, e, f->bi.transform) = t;
    ((DeCamera *)de_entity_get(f->w, e, f->ids.camera))->view = v;
    return e;
}

static de_quad_2d quad(f32 x, f32 y) {
    return (de_quad_2d){.rect = {x, y, 16, 16}, .color = {1, 1, 1, 1}};
}

static de_result draw(mfx *f, de_material_2d m, de_2d_stage stage, i32 layer, u32 count) {
    de_quad_2d q[4];
    for (u32 i = 0; i < 4; ++i)
        q[i] = quad((f32)i * 20.0f, 0);
    return de_render_2d_draw(
        f->r, &(de_draw_2d){.stage = stage, .layer = layer, .material = m, .quads = q,
                            .count = count});
}

static const de__r2d_batch *packet(mfx *f, u32 *n) {
    de__r2d_prepare(f->r); /* the 2D part of de__renderer_kick_prepare */
    return de__r2d_packet(f->r, n);
}

/* ---- Materials ------------------------------------------------------------------------------ */

TEST_F(material_2d, create_builtin_and_destroy, mfx) {
    start(f);
    const f32 params[4] = {1, 2, 3, 4};
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_material_2d b = de_material_2d_create(
        f->r, &(de_material_2d_desc){.blend = DE_BLEND_2D_ADD,
                                     .param_bytes = sizeof params,
                                     .params = params,
                                     .nearest = true,
                                     .name = "glow"});
    ASSERT_TRUE(DE_HANDLE_VALID(a));
    ASSERT_TRUE(DE_HANDLE_VALID(b));
    EXPECT_NE(a.id, b.id);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 2u);
    for (u32 blend = 0; blend < DE_BLEND_2D_COUNT; ++blend) {
        const de_material_2d m =
            de_material_2d_create(f->r, &(de_material_2d_desc){.blend = (de_blend_2d)blend});
        EXPECT_TRUE(DE_HANDLE_VALID(m));
        de_material_2d_destroy(f->r, m);
    }
    de_material_2d_destroy(f->r, a);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 1u);
    /* A stale handle is refused, and a new material in the same slot gets a new handle. */
    EXPECT_EQ(de_material_2d_set_params(f->r, a, 0, params, 4), DE_ERR_INVALID_ARGUMENT);
    const de_material_2d c = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    ASSERT_TRUE(DE_HANDLE_VALID(c));
    EXPECT_NE(c.id, a.id);
    de_material_2d_destroy(f->r, a); /* stale: no effect */
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 2u);
    stop(f); /* b and c are released by the renderer */
}

TEST_F(material_2d, create_rejects_bad_desc, mfx) {
    start(f);
    EXPECT_FALSE(DE_HANDLE_VALID(de_material_2d_create(f->r, NULL)));
    EXPECT_FALSE(DE_HANDLE_VALID(de_material_2d_create(
        f->r, &(de_material_2d_desc){.blend = DE_BLEND_2D_COUNT})));
    EXPECT_FALSE(
        DE_HANDLE_VALID(de_material_2d_create(f->r, &(de_material_2d_desc){.param_bytes = 3})));
    EXPECT_FALSE(
        DE_HANDLE_VALID(de_material_2d_create(f->r, &(de_material_2d_desc){.param_bytes = 68})));
    EXPECT_EQ(de_error_last()->result, DE_ERR_INVALID_ARGUMENT);
    /* A custom shader needs the renderer's asset system; this renderer has none. */
    EXPECT_FALSE(DE_HANDLE_VALID(
        de_material_2d_create(f->r, &(de_material_2d_desc){.shader = {0x10001u}})));
    EXPECT_EQ(de_error_last()->result, DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 0u);
    stop(f);
}

TEST_F(material_2d, pool_limit, mfx) {
    start(f);
    de_material_2d all[DE_MATERIAL_2D_MAX];
    for (u32 i = 0; i < DE_MATERIAL_2D_MAX; ++i) {
        all[i] = de_material_2d_create(f->r, &(de_material_2d_desc){0});
        ASSERT_TRUE(DE_HANDLE_VALID(all[i]));
    }
    EXPECT_FALSE(DE_HANDLE_VALID(de_material_2d_create(f->r, &(de_material_2d_desc){0})));
    EXPECT_EQ(de_error_last()->result, DE_ERR_BUSY);
    de_material_2d_destroy(f->r, all[7]);
    EXPECT_TRUE(DE_HANDLE_VALID(de_material_2d_create(f->r, &(de_material_2d_desc){0})));
    stop(f);
}

TEST_F(material_2d, params_and_textures_are_checked, mfx) {
    start(f);
    const f32 init[8] = {0};
    const de_material_2d m = de_material_2d_create(
        f->r, &(de_material_2d_desc){.param_bytes = sizeof init, .params = init});
    ASSERT_TRUE(DE_HANDLE_VALID(m));
    const f32 v[2] = {0.5f, 2.0f};
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 8, v, sizeof v), DE_OK);
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 24, v, sizeof v), DE_OK);  /* the last 8 bytes */
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 28, v, sizeof v), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 2, v, 4), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 0, v, 6), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 0, NULL, 4), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_params(f->r, m, 64, v, 0), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_texture(f->r, m, 3, (de_gpu_texture){0}), DE_OK);
    EXPECT_EQ(de_material_2d_set_texture(f->r, m, 4, (de_gpu_texture){0}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_material_2d_set_texture(f->r, (de_material_2d){0}, 0, (de_gpu_texture){0}),
              DE_ERR_INVALID_ARGUMENT);
    /* The batch carries the parameters as they were when the frame was kicked. */
    ASSERT_EQ(draw(f, m, DE_2D_STAGE_OVERLAY, 0, 1), DE_OK);
    u32 n = 0;
    const de__r2d_batch *b = packet(f, &n);
    ASSERT_EQ(n, 1u);
    EXPECT_FLOAT_EQ(b[0].params[2], 0.5f, 0);
    EXPECT_FLOAT_EQ(b[0].params[3], 2.0f, 0);
    EXPECT_FLOAT_EQ(b[0].params[7], 2.0f, 0);
    EXPECT_FLOAT_EQ(b[0].params[8], 0.0f, 0);
    stop(f);
}

/* ---- Draws and batching --------------------------------------------------------------------- */

TEST_F(material_2d, draw_validation, mfx) {
    start(f);
    de_quad_2d q = quad(0, 0);
    de_draw_2d d = {.quads = &q, .count = 1};
    EXPECT_EQ(de_render_2d_draw(f->r, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.count = 1}), DE_ERR_INVALID_ARGUMENT);
    d.stage = DE_2D_STAGE_COUNT;
    EXPECT_EQ(de_render_2d_draw(f->r, &d), DE_ERR_INVALID_ARGUMENT);
    d.stage = DE_2D_STAGE_SCENE;
    q.rect.x = NAN;
    EXPECT_EQ(de_render_2d_draw(f->r, &d), DE_ERR_INVALID_ARGUMENT);
    q = quad(0, 0);
    q.rect.z = 0;
    EXPECT_EQ(de_render_2d_draw(f->r, &d), DE_ERR_INVALID_ARGUMENT);
    q = quad(0, 0);
    q.rotation = INFINITY;
    EXPECT_EQ(de_render_2d_draw(f->r, &d), DE_ERR_INVALID_ARGUMENT);
    d.material = (de_material_2d){0x7777u};
    q = quad(0, 0);
    EXPECT_EQ(de_render_2d_draw(f->r, &d), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_render_2d_post(f->r, (de_view){0}, DE_2D_STAGE_SCENE, 0, (de_material_2d){0}),
              DE_ERR_INVALID_ARGUMENT);
    u32 n = 1;
    (void)packet(f, &n);
    EXPECT_EQ(n, 0u); /* nothing was queued */
    stop(f);
}

TEST_F(material_2d, same_material_merges_and_changes_split, mfx) {
    start(f);
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_material_2d b =
        de_material_2d_create(f->r, &(de_material_2d_desc){.blend = DE_BLEND_2D_MULTIPLY});
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 0, 2), DE_OK);
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 0, 3), DE_OK);
    ASSERT_EQ(draw(f, b, DE_2D_STAGE_OVERLAY, 0, 1), DE_OK);
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 0, 4), DE_OK);
    u32 n = 0;
    const de__r2d_batch *bt = packet(f, &n);
    ASSERT_EQ(n, 3u);
    EXPECT_EQ(bt[0].material, a.id);
    EXPECT_EQ(bt[0].first, 0u);
    EXPECT_EQ(bt[0].count, 5u);
    EXPECT_EQ(bt[1].material, b.id);
    EXPECT_EQ(bt[1].first, 5u);
    EXPECT_EQ(bt[1].count, 1u);
    EXPECT_EQ(bt[2].material, a.id);
    EXPECT_EQ(bt[2].count, 4u);
    EXPECT_NE(bt[0].pipeline.id, bt[1].pipeline.id);
    const de_render_2d_stats s = de_render_2d_get_stats(f->r);
    EXPECT_EQ(s.quads, 10u);
    EXPECT_EQ(s.batches, 3u);
    EXPECT_EQ(s.dropped, 0u);
    /* The lists reset each frame. */
    (void)packet(f, &n);
    EXPECT_EQ(n, 0u);
    stop(f);
}

TEST_F(material_2d, default_material_and_quad_defaults, mfx) {
    start(f);
    de_quad_2d q = quad(4, 8);
    q.nearest = true;
    ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.quads = &q, .count = 1}), DE_OK);
    q.nearest = false;
    q.uv = (de_vec4){0.25f, 0.25f, 0.5f, 0.5f};
    ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.quads = &q, .count = 1}), DE_OK);
    u32 n = 0, nq = 0;
    const de__r2d_batch *b = packet(f, &n);
    const de__r2d_gpu_quad *gq = de__r2d_packet_quads(f->r, &nq);
    ASSERT_EQ(n, 1u); /* both use the built-in default material */
    ASSERT_EQ(nq, 2u);
    EXPECT_NE(b[0].material, 0u);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 0u); /* the default is internal */
    EXPECT_FLOAT_EQ(gq[0].uv.z, 1.0f, 0);
    EXPECT_FLOAT_EQ(gq[1].uv.x, 0.25f, 0);
    EXPECT_FLOAT_EQ(gq[0].rect.y, 8.0f, 0);
    EXPECT_NE(gq[0].sampler, gq[1].sampler); /* nearest against linear */
    EXPECT_EQ(gq[0].flags, 0u);
    stop(f);
}

TEST_F(material_2d, layers_views_and_stages_sort_and_split, mfx) {
    start(f);
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_view second = de_view_create(
        f->r, &(de_view_desc){.name = "second", .viewport = {0, 0, 0.5f, 1}, .order = 1});
    ASSERT_TRUE(DE_HANDLE_VALID(second));
    de_quad_2d q = quad(0, 0);
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 5, 1), DE_OK);  /* overlay, layer 5 */
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, -2, 2), DE_OK); /* overlay, layer -2: first */
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_SCENE, 9, 1), DE_OK);    /* scene: before the overlay */
    ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.view = second,
                                                     .stage = DE_2D_STAGE_OVERLAY,
                                                     .material = a,
                                                     .quads = &q,
                                                     .count = 1}),
              DE_OK);
    u32 n = 0;
    const de__r2d_batch *b = packet(f, &n);
    /* Same material in one (view, stage): merged across layers in sorted order. */
    ASSERT_EQ(n, 3u);
    const u32 main = de_renderer_main_view(f->r).id;
    u32 seen_second = 0;
    for (u32 i = 0; i < n; ++i) {
        if (b[i].view == second.id) {
            ++seen_second;
            EXPECT_EQ(b[i].count, 1u);
            continue;
        }
        EXPECT_EQ(b[i].view, main);
    }
    EXPECT_EQ(seen_second, 1u);
    /* Within the main view: the scene stage first, then the overlay with layer -2 first. */
    const de__r2d_batch *scene = NULL, *overlay = NULL;
    for (u32 i = 0; i < n; ++i) {
        if (b[i].view != main)
            continue;
        if (b[i].stage == DE_2D_STAGE_SCENE)
            scene = &b[i];
        else
            overlay = &b[i];
    }
    ASSERT_TRUE(scene != NULL && overlay != NULL);
    EXPECT_LT(scene - b, overlay - b);
    EXPECT_EQ(overlay->count, 3u);
    EXPECT_EQ(overlay->layer, -2);
    /* Batches are sorted by view, then stage, so a hook finds its range in one scan. */
    for (u32 i = 1; i < n; ++i)
        EXPECT_TRUE(b[i - 1].view < b[i].view ||
                    (b[i - 1].view == b[i].view && b[i - 1].stage <= b[i].stage));
    de_view_destroy(f->r, second);
    stop(f);
}

TEST_F(material_2d, post_breaks_batches, mfx) {
    start(f);
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_material_2d fx =
        de_material_2d_create(f->r, &(de_material_2d_desc){.blend = DE_BLEND_2D_OPAQUE});
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_SCENE, 0, 2), DE_OK);
    ASSERT_EQ(de_render_2d_post(f->r, (de_view){0}, DE_2D_STAGE_SCENE, 0, fx), DE_OK);
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_SCENE, 0, 1), DE_OK);
    ASSERT_EQ(de_render_2d_post(f->r, (de_view){0}, DE_2D_STAGE_SCENE, 1, fx), DE_OK);
    ASSERT_EQ(de_render_2d_post(f->r, (de_view){0}, DE_2D_STAGE_COUNT, 0, fx),
              DE_ERR_INVALID_ARGUMENT);
    u32 n = 0, nq = 0;
    const de__r2d_batch *b = packet(f, &n);
    const de__r2d_gpu_quad *q = de__r2d_packet_quads(f->r, &nq);
    ASSERT_EQ(n, 4u);
    EXPECT_FALSE(b[0].post);
    EXPECT_EQ(b[0].count, 2u);
    EXPECT_TRUE(b[1].post);
    EXPECT_EQ(b[1].count, 1u);
    EXPECT_FALSE(b[2].post);
    EXPECT_TRUE(b[3].post); /* layer 1: after every layer-0 call */
    EXPECT_EQ(q[b[1].first].flags, DE__R2D_FLAG_SCENE | DE__R2D_FLAG_FULL);
    const de_render_2d_stats s = de_render_2d_get_stats(f->r);
    EXPECT_EQ(s.posts, 2u);
    EXPECT_EQ(s.quads, 3u);
    stop(f);
}

TEST_F(material_2d, destroyed_material_is_dropped_from_the_frame, mfx) {
    start(f);
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_material_2d b = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 0, 2), DE_OK);
    ASSERT_EQ(draw(f, b, DE_2D_STAGE_OVERLAY, 0, 3), DE_OK);
    de_material_2d_destroy(f->r, a);
    u32 n = 0;
    const de__r2d_batch *bt = packet(f, &n);
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(bt[0].material, b.id);
    EXPECT_EQ(de_render_2d_get_stats(f->r).dropped, 2u);
    stop(f);
}

TEST_F(material_2d, capacity_limits_drop_and_count, mfx) {
    start(f);
    static de_quad_2d many[DE_RENDER_2D_MAX_QUADS + 10];
    for (u32 i = 0; i < DE_RENDER_2D_MAX_QUADS + 10; ++i)
        many[i] = quad((f32)(i % 64), (f32)(i / 64));
    ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.quads = many,
                                                     .count = DE_RENDER_2D_MAX_QUADS + 10}),
              DE_OK);
    ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.quads = many, .count = 1}), DE_OK);
    u32 n = 0, nq = 0;
    (void)packet(f, &n);
    (void)de__r2d_packet_quads(f->r, &nq);
    EXPECT_EQ(nq, DE_RENDER_2D_MAX_QUADS);
    EXPECT_EQ(de_render_2d_get_stats(f->r).dropped, 11u);
    /* Calls over the batch limit are dropped too. */
    for (u32 i = 0; i < DE_RENDER_2D_MAX_BATCHES + 3; ++i)
        ASSERT_EQ(de_render_2d_draw(f->r, &(de_draw_2d){.quads = many, .count = 1}), DE_OK);
    (void)packet(f, &n);
    (void)de__r2d_packet_quads(f->r, &nq);
    EXPECT_EQ(nq, DE_RENDER_2D_MAX_BATCHES);
    EXPECT_EQ(n, 1u);
    EXPECT_EQ(de_render_2d_get_stats(f->r).dropped, 3u);
    stop(f);
}

TEST(material_2d, sort_is_stable_by_view_stage_layer) {
    de__r2d_call c[6] = {
        {.view = 2, .stage = 0, .layer = 0, .seq = 0},
        {.view = 1, .stage = 1, .layer = 0, .seq = 1},
        {.view = 1, .stage = 0, .layer = 3, .seq = 2},
        {.view = 1, .stage = 0, .layer = -1, .seq = 3},
        {.view = 1, .stage = 0, .layer = 3, .seq = 4},
        {.view = 1, .stage = 0, .layer = 3, .seq = 5},
    };
    de__r2d_call scratch[6];
    de__r2d_sort_calls(c, 6, scratch);
    const u32 want[6] = {3, 2, 4, 5, 1, 0};
    for (u32 i = 0; i < 6; ++i)
        EXPECT_EQ(c[i].seq, want[i]);
    de__r2d_sort_calls(c, 0, scratch); /* empty: no effect */
    const de__r2d_call x = {.view = 1, .material = 5}, y = {.view = 1, .material = 5};
    de__r2d_call z = y;
    EXPECT_TRUE(de__r2d_can_merge(&x, &y));
    z.material = 6;
    EXPECT_FALSE(de__r2d_can_merge(&x, &z));
    z = y;
    z.post = 1;
    EXPECT_FALSE(de__r2d_can_merge(&x, &z));
    z = y;
    z.stage = 1;
    EXPECT_FALSE(de__r2d_can_merge(&x, &z));
}

/* ---- Sampler / mip selection (DENG-1294) ------------------------------------------------------ */

TEST(material_2d, linear_sampler_is_trilinear) {
    de_gpu_sampler_desc d;
    de__r2d_sampler_desc(false, 8.0f, &d);
    EXPECT_EQ(d.min, DE_FILTER_LINEAR);
    EXPECT_EQ(d.mag, DE_FILTER_LINEAR);
    EXPECT_EQ(d.mip, DE_FILTER_LINEAR); /* a nearest mip filter gave moire when minified */
    EXPECT_EQ(d.u, DE_ADDR_CLAMP);
    EXPECT_EQ(d.v, DE_ADDR_CLAMP);
    EXPECT_TRUE(d.max_aniso == 8.0f);
    de__r2d_sampler_desc(false, 99.0f, &d);
    EXPECT_TRUE(d.max_aniso == 16.0f);
    de__r2d_sampler_desc(false, NAN, &d);
    EXPECT_TRUE(d.max_aniso == 1.0f);
    de__r2d_sampler_desc(false, 0.0f, &d);
    EXPECT_TRUE(d.max_aniso == 1.0f);
}

TEST(material_2d, nearest_sampler_keeps_pixel_art_exact) {
    de_gpu_sampler_desc d;
    de__r2d_sampler_desc(true, 16.0f, &d);
    EXPECT_EQ(d.min, DE_FILTER_NEAREST);
    EXPECT_EQ(d.mag, DE_FILTER_NEAREST);
    EXPECT_EQ(d.mip, DE_FILTER_NEAREST);
    EXPECT_TRUE(d.max_aniso == 1.0f);
}

/* ---- Frames through the hooks --------------------------------------------------------------- */

TEST_F(material_2d, frames_record_through_the_hooks, mfx) {
    start(f);
    ASSERT_NE(camera(f, de_renderer_main_view(f->r)).bits, 0u);
    const f32 tint[4] = {1, 0.5f, 0.25f, 1};
    const de_material_2d a = de_material_2d_create(f->r, &(de_material_2d_desc){0});
    const de_material_2d fx = de_material_2d_create(
        f->r, &(de_material_2d_desc){.blend = DE_BLEND_2D_SCREEN,
                                     .param_bytes = sizeof tint,
                                     .params = tint});
    ASSERT_TRUE(DE_HANDLE_VALID(a) && DE_HANDLE_VALID(fx));
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_EQ(draw(f, a, DE_2D_STAGE_SCENE, 0, 4), DE_OK);
        ASSERT_EQ(de_render_2d_post(f->r, (de_view){0}, DE_2D_STAGE_SCENE, 1, fx), DE_OK);
        ASSERT_EQ(draw(f, a, DE_2D_STAGE_OVERLAY, 0, 2), DE_OK);
        ASSERT_EQ(frame(f), DE_OK);
        const de_render_2d_stats s = de_render_2d_get_stats(f->r);
        EXPECT_EQ(s.batches, 3u);
        EXPECT_EQ(s.posts, 1u);
        EXPECT_EQ(s.quads, 6u);
        /* One draw batch in each stage, plus the post's copy and post passes. */
        EXPECT_EQ(s.draw_calls, 4u);
    }
    de_material_2d_destroy(f->r, fx); /* waits for the frames that used it */
    ASSERT_EQ(frame(f), DE_OK);
    stop(f);
}
