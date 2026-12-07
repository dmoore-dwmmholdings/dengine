/*
 * test_forward_card_shadow.c (DENG-1319): soft, stable card-on-felt shadows in the forward path.
 * Executable test_render_forward_card_shadow; CTest names render_forward_card_shadow.<suite>.<test>.
 * Metal only (SKIPs without a device). The checks are analytic runtime pixel tests, no stored
 * image: a thin card plane lies h above a felt plane under one directional shadow light on the
 * forward path, seen from straight above, and the felt's luminance is read along the row across the
 * card's edge on the side the shadow falls.
 *   no_acne          the lit felt and the card top are flat (no banding or speckle).
 *   touches_edge     at h = 0.3 mm the shadow starts at the card edge: no lit gap (peter-panning).
 *   penumbra_widens  the penumbra at h = 30 mm is wider than at h = 0.3 mm, in millimetres.
 *   stable           the shadow edge keeps its world position when the camera moves sub-texel.
 * The recommended light settings for a card scene are in Client integration (the PR) and in
 * CARD_* below.
 */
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
#include "render/formats/de_cooked_mesh.h"
#include "render/loaders/render_assets.h"
#include "render/components_internal.h"
#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/materials/brdf_luts.h"
#include "render/materials/material_models.h"
#include "render/passes/forward/forward.h"
#include "render/passes/vis/gbuffer.h"
#include "render/passes/vis/vis_stages.h"
#include "render/renderer_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/views_internal.h"
#include "render/world/render_world.h"
#if DE_HAS_GPU_VULKAN
#include "gpu/vulkan/vk_internal.h"
#endif
#include "render_d3d12_test.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lighting_fixture.h"

#define CS_W      640u
#define CS_H      400u
#define CS_FRAMES 3u
/* The scene, in metres: a card 63 x 88 mm (a +z plane, its +x edge at CARD_EDGE) over the felt at
 * z = 0. The light shines towards -z and +x with CARD_TAN = tan(angle from vertical), so the shadow
 * falls CARD_TAN * h to the +x side of the edge. */
#define CARD_EDGE 0.0315f
#define CARD_TAN  1.5f
/* The light settings a card scene uses (see the PR's Client integration). */
#define CARD_SOURCE_RADIUS 0.02f /* angular radius, rad: the penumbra is about h * 2 * radius */
#define CARD_SHADOW_DIST   0.35f /* m: the cascades fit the table, not the room */
#define CARD_NEAR          0.005f
#define CARD_FOV           0.9f

typedef struct csx {
    de_tracking_allocator tracking;
    de_allocator alloc;
    de_gpu_device *dev;
    de_renderer *r;
    de_type_registry *types;
    de_world *ecs;
    world scene;
    bool scene_live;
    de__rw_view camera;
} csx;

static void csx_setup(csx *f) {
    memset(f, 0, sizeof *f);
    f->alloc = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
    memset(g_mesh, 0, sizeof g_mesh);
    memset(g_mat, 0, sizeof g_mat);
    g_mesh_count = g_mat_count = 0;
}

static void csx_teardown(csx *f) {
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

/* The renderer on Metal, forward path, shadows High, no AA, no upscaler, no screen-space effects. */
static void cs_open(csx *f) {
    de_fp_env_init_thread();
    if (!backend_built(DE_GPU_METAL))
        SKIP("Metal is not in this build");
#if defined(__APPLE__)
    setenv("MTL_DEBUG_LAYER", "0", 1);
#endif
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .allocator = &f->alloc,
                                                   .pipeline_cache_dir = ""},
                             &f->dev) != DE_OK)
        SKIP("no usable GPU");
    if (!de_gpu_get_caps(f->dev)->base_tier_ok)
        SKIP("GPU below Base tier");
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
    de_gpu_texture_destroy(f->dev, f->r->offscreen);
    f->r->offscreen = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = DE__RENDER_OFFSCREEN_FORMAT,
                                       .width = CS_W,
                                       .height = CS_H,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_COPY_SRC,
                                       .name = "card shadow target"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->r->offscreen));
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = 1.0f;
    s.aa = DE_AA_NONE;
    s.dynamic_res_target_ms = 0;
    s.reflections = s.gi = s.ao = DE_QUALITY_OFF;
    s.shadows = DE_QUALITY_HIGH;
    s.render_path = DE_RENDER_PATH_FORWARD;
    de_renderer_set_settings(f->r, &s);
    de__gpu_scene_destroy(f->r->gpu_scene);
    ASSERT_EQ(
        de__gpu_scene_create(&(de__gpu_scene_desc){.device = f->dev,
                                                   .allocator = &f->alloc,
                                                   .resolver = {.mesh = fake_mesh,
                                                                .material = fake_material,
                                                                .texture_bindless = fake_texture},
                                                   .material_models = f->r->material_models,
                                                   .staging_bytes = 4u << 20,
                                                   .views_in_view_graphs = true,
                                                   .initial_capacity[DE__GS_VIEWS] = DE__VIEW_MAX},
                             &f->r->gpu_scene),
        DE_OK);
}

static void cs_camera(csx *f, de_vec3 eye) {
    const de_vec3 target = {eye.x, eye.y, 0.0f};
    const de_mat4 view = de_m4_look_at(eye, target, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

/* The card at height `h` over the felt, the key light, a camera over (cx, 0) at height `d`. */
static void cs_scene(csx *f, f32 h) {
    world_init(&f->scene, 3);
    f->scene_live = true;
    mesh_plane(&g_mesh[g_mesh_count], f->dev, 1, 1, 1.0f); /* a unit square at the origin, +z */
    const u32 plane = ++g_mesh_count;
    const u32 felt = material_add(0.25f, 1.0f, 0.0f, 0.2f);
    const u32 card = material_add(0.9f, 0.6f, 0.0f, 0.3f);
    world_set(&f->scene, 0, plane,
              de_affine_from_trs((de_vec3){0, 0, 0}, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                 (de_vec3){1.0f, 0.6f, 1.0f}),
              felt);
    world_set(&f->scene, 1, plane,
              de_affine_from_trs((de_vec3){0, 0, h}, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                 (de_vec3){0.063f, 0.088f, 1.0f}),
              card);
    f->scene.f.instances.flags[1] |= DE__RW_INST_CAST_SHADOWS;
    const DeLight key = {.kind = DE_LIGHT_DIRECTIONAL,
                         .color = {1.0f, 1.0f, 1.0f},
                         .intensity = 6.0f,
                         .source_radius = CARD_SOURCE_RADIUS,
                         .cast_shadows = true,
                         .shadow_distance = CARD_SHADOW_DIST};
    const de_vec3 towards = de_v3_normalize((de_vec3){CARD_TAN, 0.0f, -1.0f});
    world_light(&f->scene, 0, &key,
                trs((de_vec3){0}, de_v3_normalize((de_vec3){towards.y, -towards.x, 0.0f}),
                    acosf(-towards.z), 1));
    f->camera = (de__rw_view){.entity = 100,
                              .camera = {.near_z = CARD_NEAR, .fov_y = CARD_FOV,
                                         .exposure_ev100 = 0.0f}};
    f->scene.f.views = &f->camera;
    f->scene.f.view_count = 1;
}

/* Lifts the card to height `h` (what a drag does): the transform and bounds change, so the
 * caster is re-rendered. */
static void cs_set_card(csx *f, f32 h) {
    const de_affine xf = de_affine_from_trs((de_vec3){0, 0, h},
                                            de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                            (de_vec3){0.063f, 0.088f, 1.0f});
    de__rw_instances *in = &f->scene.f.instances;
    in->transform[1] = in->prev_transform[1] = xf;
    const de_render_mesh *m = &g_mesh[0].rm;
    const de_aabb b = {{m->bounds_min[0], m->bounds_min[1], m->bounds_min[2]},
                       {m->bounds_max[0], m->bounds_max[1], m->bounds_max[2]}};
    in->bounds[1] = de_aabb_transform(b, &xf);
    f->scene.touch_all = true;
}

static void cs_frame(csx *f) {
    world_begin(&f->scene);
    f->r->render_world->last = &f->scene.f;
    f->r->render_world->current = &f->scene.f;
    de__renderer_kick_prepare(f->r);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
}

static bool cs_has_pass(csx *f, const char *name) {
    const de_render_stats *st = de_renderer_stats(f->r);
    for (u32 p = 0; p < st->pass_count; ++p)
        if (strcmp(st->pass_names[p], name) == 0)
            return true;
    return false;
}

/* The green channel (0..255) of the offscreen output, CS_W x CS_H, into `dst`. */
static void cs_read(csx *f, u8 *dst) {
    const u32 pitch = (CS_W * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * CS_H,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "card shadow read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "card shadow read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < CS_H; ++y)
        for (u32 x = 0; x < CS_W; ++x)
            dst[(u64)y * CS_W + x] = m[(u64)y * pitch + x * 4u + 1u];
    de_gpu_buffer_destroy(f->dev, out);
}

/* One render: the camera over (cx, 0) at height `d`; `img` is the green channel. Returns the
 * felt's scale in millimetres per pixel. */
static f64 cs_render(csx *f, f32 cx, f32 d, u8 *img) {
    cs_camera(f, (de_vec3){cx, 0.0f, d});
    for (u32 i = 0; i < CS_FRAMES; ++i)
        cs_frame(f);
    ASSERT_TRUE(cs_has_pass(f, "forward.opaque"));
    cs_read(f, img);
    return 1000.0 * 2.0 * (f64)d * tan(0.5 * CARD_FOV) / (f64)CS_H;
}

/* The profile across the card's +x edge, the camera over x = CARD_EDGE + shift. */
typedef struct cs_edge {
    f64 mm_per_px;
    f64 lit;      /* the felt far from the shadow */
    f64 card;     /* the card's top */
    f64 dark;     /* the darkest felt pixel */
    u32 first;    /* the first felt pixel after the card */
    f64 ten, half, ninety; /* where the felt recovers to 10, 50 and 90% (pixel centres, sub-pixel) */
    f64 width_mm; /* ninety - ten, in millimetres */
    f64 end_mm;   /* the 50% point's distance from the card edge on the felt, millimetres */
    f64 world_mm; /* the 50% point's world x, millimetres (the stability measure) */
} cs_edge;

/* The profile: each column's mean over the rows (the edge is vertical; the penumbra's sampling
 * noise differs row to row, so the mean is the edge itself). */
static f64 g_prof[CS_W];

static f64 cs_cross(const f64 *row, u32 from, u32 to, f64 level) {
    for (u32 x = from; x + 1u < to; ++x)
        if (row[x] < level && row[x + 1u] >= level)
            return (f64)x + 0.5 + (level - row[x]) / (row[x + 1u] - row[x]);
    return -1.0;
}

/* `edge_col` is the card edge's column (continuous, pixel edges at integers); `cam_x` the camera's
 * world x in metres. False when the shadow has no clean recovery. */
static bool cs_edge_of(const u8 *img, f64 mm_per_px, f64 cam_x, f64 edge_col, cs_edge *e) {
    memset(e, 0, sizeof *e);
    e->mm_per_px = mm_per_px;
    for (u32 x = 0; x < CS_W; ++x) {
        f64 sum = 0;
        for (u32 y = 16; y < CS_H - 16u; ++y)
            sum += img[(u64)y * CS_W + x];
        g_prof[x] = sum / (f64)(CS_H - 32u);
    }
    const f64 *row = g_prof;
    e->card = row[8];
    u32 x = 8;
    while (x < CS_W - 1u && row[x] > 0.55 * e->card)
        ++x;
    e->first = x;
    e->lit = row[CS_W - 8u];
    u32 darkest = e->first;
    for (u32 i = e->first; i < CS_W - 8u && row[i] <= e->lit + 0.5; ++i)
        if (row[i] < row[darkest])
            darkest = i;
    e->dark = row[darkest];
    const f64 span = e->lit - e->dark;
    if (span < 8.0)
        return false;
    e->ten = cs_cross(row, darkest, CS_W - 8u, e->dark + 0.1 * span);
    e->half = cs_cross(row, darkest, CS_W - 8u, e->dark + 0.5 * span);
    e->ninety = cs_cross(row, darkest, CS_W - 8u, e->dark + 0.9 * span);
    if (e->ten < 0 || e->half < 0 || e->ninety < 0)
        return false;
    e->width_mm = (e->ninety - e->ten) * mm_per_px;
    e->end_mm = (e->half - edge_col) * mm_per_px;
    e->world_mm = cam_x * 1000.0 + (e->half - 0.5 * (f64)CS_W) * mm_per_px;
    return true;
}

static u8 g_img[CS_W * CS_H];

/* The three card heights of the scene and a camera for each (over the edge, close enough to read
 * 0.1 mm, wide enough to hold the whole shadow). */
typedef struct cs_case {
    f32 h, d, shift;
} cs_case;
static const cs_case k_cases[3] = {{0.0003f, 0.025f, 0.0f},
                                   {0.003f, 0.040f, 0.010f},
                                   {0.030f, 0.100f, 0.030f}};

/* The card edge's column on the felt (z = 0) when the camera is over x = CARD_EDGE + shift at
 * height d: the edge is at -shift in the view. (The card's own top is at height h, so it shows a
 * little further out; the shadow measures from the felt.) */
static f64 cs_edge_col(const cs_case *c) {
    const f64 mm = 1000.0 * 2.0 * (f64)c->d * tan(0.5 * CARD_FOV) / (f64)CS_H;
    return 0.5 * (f64)CS_W - 1000.0 * (f64)c->shift / mm;
}

static bool cs_measure(csx *f, const cs_case *c, f32 extra, cs_edge *e) {
    cs_set_card(f, c->h);
    const f32 cx = CARD_EDGE + c->shift + extra;
    const f64 mm = cs_render(f, cx, c->d, g_img);
    cs_case moved = *c;
    moved.shift = c->shift + extra;
    return cs_edge_of(g_img, mm, (f64)cx, cs_edge_col(&moved), e);
}

/* A pixel next to the shadow is not darker than the lit felt by more than this (0..255): flat
 * lighting must come out flat, a band or speckle is acne. */
#define CS_FLAT 2.0
/* The shadow's far end on the felt may differ from CARD_TAN * h by at most this (mm): more is a
 * bias that peels the shadow off (peter-panning) or pushes it out. */
#define CS_END_TOL_MM 0.12
/* The penumbra (10 to 90% recovery) at 30 mm is at least this many times the one at 0.3 mm. */
#define CS_WIDEN_MIN 8.0
/* The shadow edge's world position moves by less than this many pixels under camera motion. */
#define CS_STABLE_PX 0.4

static void cs_flat_region(const u8 *img, u32 x0, u32 x1, f64 level, const char *what) {
    u32 bad = 0, worst = 0;
    for (u32 y = 4; y < CS_H - 4u; ++y)
        for (u32 x = x0; x < x1; ++x) {
            const f64 d = fabs((f64)img[(u64)y * CS_W + x] - level);
            if (d > CS_FLAT) {
                ++bad;
                worst = (u32)d > worst ? (u32)d : worst;
            }
        }
    if (bad)
        printf("%s: %u pixels off by more than %.0f (worst %u)\n", what, bad, CS_FLAT, worst);
    EXPECT_EQ(bad, 0u);
}

/* No acne: the lit felt past the shadow and the card's top face are flat. */
TEST_F(forward_card_shadow, no_acne, csx) {
    cs_open(f);
    cs_scene(f, k_cases[0].h);
    for (u32 k = 0; k < 3; ++k) {
        cs_edge e;
        ASSERT_TRUE(cs_measure(f, &k_cases[k], 0.0f, &e));
        const u32 felt0 = (u32)ceil(e.ninety) + 4u;
        ASSERT_TRUE(felt0 + 8u < CS_W);
        cs_flat_region(g_img, felt0, CS_W - 2u, e.lit, "lit felt");
        ASSERT_TRUE(e.first > 12u);
        cs_flat_region(g_img, 2u, e.first - 4u, e.card, "card top");
    }
}

/* At 0.3 mm the shadow starts at the card edge (no lit gap) and ends where the geometry says. */
TEST_F(forward_card_shadow, touches_edge, csx) {
    cs_open(f);
    cs_scene(f, k_cases[0].h);
    cs_edge e;
    ASSERT_TRUE(cs_measure(f, &k_cases[0], 0.0f, &e));
    const f64 *row = g_prof;
    const f64 dim = e.dark + 0.35 * (e.lit - e.dark);
    printf("0.3 mm: first felt px %u (%.0f %.0f %.0f), lit %.0f, end %.3f mm (geometric %.3f)\n", e.first,
           row[e.first], row[e.first + 1], row[e.first + 2], e.lit, e.end_mm,
           1000.0 * CARD_TAN * k_cases[0].h);
    /* The felt pixels against the edge are in shadow. */
    EXPECT_TRUE(row[e.first] < dim);
    EXPECT_TRUE(row[e.first + 1u] < dim);
    EXPECT_TRUE(row[e.first + 2u] < dim);
    EXPECT_TRUE(fabs((f64)e.first - cs_edge_col(&k_cases[0])) <= 2.0);
    EXPECT_TRUE(fabs(e.end_mm - 1000.0 * CARD_TAN * k_cases[0].h) <= CS_END_TOL_MM);
}

/* The penumbra widens with the gap: 0.3, 3 and 30 mm. The far end tracks the geometry at each. */
TEST_F(forward_card_shadow, penumbra_widens, csx) {
    cs_open(f);
    cs_scene(f, k_cases[0].h);
    cs_edge e[3];
    for (u32 k = 0; k < 3; ++k) {
        ASSERT_TRUE(cs_measure(f, &k_cases[k], 0.0f, &e[k]));
        const f64 geometric = 1000.0 * CARD_TAN * k_cases[k].h;
        printf("h=%.1f mm: penumbra %.3f mm, shadow end %.3f mm (geometric %.3f)\n",
               1000.0 * k_cases[k].h, e[k].width_mm, e[k].end_mm, geometric);
        EXPECT_TRUE(fabs(e[k].end_mm - geometric) <= CS_END_TOL_MM + 0.02 * geometric);
    }
    EXPECT_TRUE(e[1].width_mm > e[0].width_mm);
    EXPECT_TRUE(e[2].width_mm > e[1].width_mm);
    EXPECT_TRUE(e[2].width_mm > CS_WIDEN_MIN * e[0].width_mm);
}

/* The shadow edge keeps its world position when the camera moves by a fraction of a shadow texel
 * and by a few: the cascades snap to the shadow-map grid, so the edge does not swim. */
TEST_F(forward_card_shadow, stable, csx) {
    cs_open(f);
    cs_scene(f, k_cases[0].h);
    static const f32 step[3] = {0.00001f, 0.0001f, 0.0005f}; /* camera step per frame, metres */
    for (u32 k = 0; k < 3; ++k) {
        f64 lo = 1e9, hi = -1e9, mm_px = 0;
        for (u32 i = 0; i < 9; ++i) {
            cs_edge e;
            ASSERT_TRUE(cs_measure(f, &k_cases[k], step[k] * (f32)i, &e));
            lo = e.world_mm < lo ? e.world_mm : lo;
            hi = e.world_mm > hi ? e.world_mm : hi;
            mm_px = e.mm_per_px;
        }
        printf("h=%.1f mm: edge wanders %.4f mm (%.2f px) over %.3f mm of camera travel\n",
               1000.0 * k_cases[k].h, hi - lo, (hi - lo) / mm_px, 8000.0 * step[k]);
        EXPECT_TRUE(hi - lo < CS_STABLE_PX * mm_px);
    }
}
