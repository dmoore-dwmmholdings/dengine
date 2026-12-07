/*
 * test_forward_layered.c (DENG-1317): the layered (finish, holo) material in the forward path.
 * Executable test_render_forward_layered; CTest names render_forward_layered.<suite>.<test>.
 * Metal only (SKIPs without a device or the Base tier); the whole renderer, one card.
 *
 *   layered_matches_deferred   a full-screen card with a layered material (a mask, a colour
 *                              texture, a pattern, an iridescent layer, a glossy layer) renders on
 *                              the deferred path and on the forward path at three view angles
 *                              (0, 32 and 58 degrees off the card's normal). No stored image: the
 *                              two outputs are compared at runtime, by the mean absolute error
 *                              per channel (0..255) and the largest error, over the card's
 *                              pixels. The forward pass must also have run the finish tier (a
 *                              view that reads it as the Standard base differs from deferred by
 *                              much more: the test measures that too, so it cannot pass idly).
 *   unknown_model_falls_back   a material of a game model with no forward hook, on a forward view:
 *                              the view renders with the deferred path (the resolve pass runs),
 *                              the one-time log line is written once over three frames, and
 *                              nothing fails.
 *   hook_layout                the forward module's push-constant block still matches forward.h.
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
#include <dengine/de_shader.h>

#include "gpu/gpu_backend.h"
#include "render/formats/de_cooked_mesh.h"
#include "render/loaders/render_assets.h"
#include "render/shaders/engine_shaders.h"
#include "render/materials/material_instances.h"
#include "render/components_internal.h"
#include "render/formats/de_cooked_material.h"
#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/materials/brdf_luts.h"
#include "render/materials/layered_material.h"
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

#define FL_W      640u
#define FL_H      400u
#define FL_TEX    256u
#define FL_FRAMES 6u
/* The agreed tolerance of forward against deferred on the layered card (0..255 per channel, over
 * the card's pixels): the two paths differ in the texture footprint (hardware derivatives against
 * analytic) and in the thin G-buffer's quantisation of the deferred lighting inputs. */
#define FL_MEAN_MAX 1.0
#define FL_MAX_MAX  32.0
/* What the unlayered (Standard base) reading would cost: it must exceed the tolerance by a
 * margin, or the test would pass without the finish shader. */
#define FL_BASE_MEAN_MIN 3.0

typedef struct flx {
    de_tracking_allocator tracking;
    de_allocator alloc;
    de_gpu_device *dev;
    de_renderer *r;
    de_type_registry *types;
    de_world *ecs;
    world scene;
    bool scene_live;
    de__rw_view camera;
    de_gpu_texture tex[8];
    u32 tex_count;
} flx;

static u32 g_fl_bindless[8], g_fl_tex_count;

static u32 fl_texture(void *user, de_texture t) {
    (void)user;
    return t.id >= 1u && t.id <= g_fl_tex_count ? g_fl_bindless[t.id - 1u] : 0u;
}

static void flx_setup(flx *f) {
    memset(f, 0, sizeof *f);
    f->alloc = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
    memset(g_mesh, 0, sizeof g_mesh);
    memset(g_mat, 0, sizeof g_mat);
    g_mesh_count = g_mat_count = 0;
    g_fl_tex_count = 0;
}

static void flx_teardown(flx *f) {
    if (f->dev)
        de_gpu_wait_idle(f->dev);
    if (f->r) {
        if (f->r->render_world)
            f->r->render_world->current = f->r->render_world->last = NULL;
        de_renderer_destroy(f->r);
    }
    for (u32 i = 0; f->dev && i < f->tex_count; ++i)
        de_gpu_texture_destroy(f->dev, f->tex[i]);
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

/* The renderer on Metal with a FL_W x FL_H offscreen target, no AA, no upscaler, no shadows and no
 * screen-space effects (both paths then differ only in how they shade). */
static void fl_open(flx *f) {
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
                                       .width = FL_W,
                                       .height = FL_H,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_COPY_SRC,
                                       .name = "forward layered target"});
    ASSERT_TRUE(DE_HANDLE_VALID(f->r->offscreen));
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = 1.0f;
    s.aa = DE_AA_NONE;
    s.dynamic_res_target_ms = 0;
    s.reflections = s.gi = s.shadows = s.ao = DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &s);
    de__gpu_scene_destroy(f->r->gpu_scene);
    ASSERT_EQ(
        de__gpu_scene_create(&(de__gpu_scene_desc){.device = f->dev,
                                                   .allocator = &f->alloc,
                                                   .resolver = {.mesh = fake_mesh,
                                                                .material = fake_material,
                                                                .texture_bindless = fl_texture},
                                                   .material_models = f->r->material_models,
                                                   .staging_bytes = 4u << 20,
                                                   .views_in_view_graphs = true,
                                                   .initial_capacity[DE__GS_VIEWS] = DE__VIEW_MAX},
                             &f->r->gpu_scene),
        DE_OK);
}

typedef void (*fl_texel_fn)(u32 x, u32 y, u8 out[4]);

/* Layer mask: R a diagonal ramp (the glossy layer), G vertical bands (the iridescent layer). */
static void fl_texel_mask(u32 x, u32 y, u8 out[4]) {
    out[0] = (u8)(((x + y) * 255u) / (2u * FL_TEX));
    out[1] = (u8)(((y / 32u) & 1u) ? 255u : 70u);
    out[2] = 0;
    out[3] = 255;
}
/* The iridescent layer's colour: a warm tint with a fine weave. */
static void fl_texel_color(u32 x, u32 y, u8 out[4]) {
    const u32 w = ((x ^ y) & 8u) ? 40u : 0u;
    out[0] = (u8)(215u + w / 4u);
    out[1] = (u8)(170u + w / 2u);
    out[2] = (u8)(110u + w);
    out[3] = 255;
}
/* The pattern: R the film strength, G a smooth thickness shift. */
static void fl_texel_pattern(u32 x, u32 y, u8 out[4]) {
    out[0] = (u8)(160u + ((x * 5u + y * 3u) % 96u));
    out[1] = (u8)(((x * 2u + y) * 255u) / (3u * FL_TEX));
    out[2] = 0;
    out[3] = 255;
}
/* The Standard base colour: a soft grey-blue gradient. */
static void fl_texel_base(u32 x, u32 y, u8 out[4]) {
    out[0] = (u8)(70u + (x * 60u) / FL_TEX);
    out[1] = (u8)(80u + (y * 60u) / FL_TEX);
    out[2] = 150;
    out[3] = 255;
}

/* A FL_TEX square RGBA8 texture (one mip: the two paths then sample the same texels); returns its
 * de_texture id (1-based). */
static u32 fl_tex(flx *f, const char *name, de_gpu_format fmt, fl_texel_fn fn) {
    ASSERT_TRUE(f->tex_count < 8u);
    const u32 pitch = FL_TEX * 4u;
    const de_gpu_texture tex = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = fmt,
                                       .width = FL_TEX,
                                       .height = FL_TEX,
                                       .mip_count = 1,
                                       .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST,
                                       .name = name});
    ASSERT_TRUE(DE_HANDLE_VALID(tex));
    const de_gpu_buffer up = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * FL_TEX,
                                      .usage = DE_USAGE_COPY_SRC,
                                      .memory = DE_MEM_UPLOAD,
                                      .name = "forward layered texture upload"});
    ASSERT_TRUE(DE_HANDLE_VALID(up));
    u8 *map = (u8 *)de_gpu_buffer_map(f->dev, up);
    ASSERT_TRUE(map != NULL);
    for (u32 y = 0; y < FL_TEX; ++y)
        for (u32 x = 0; x < FL_TEX; ++x)
            fn(x, y, map + (u64)y * pitch + x * 4u);
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "forward layered texture upload");
    de_gpu_barrier b = {.texture = tex, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST};
    de_gpu_cmd_barriers(cmd, &b, 1);
    de_gpu_cmd_copy_buffer_to_texture(cmd, tex, 0, 0, up, 0, pitch);
    b.before = DE_ACCESS_COPY_DST;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &b, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    de_gpu_buffer_destroy(f->dev, up);
    f->tex[f->tex_count] = tex;
    g_fl_bindless[f->tex_count] = de_gpu_texture_bindless(f->dev, tex, 0, false);
    ASSERT_TRUE(g_fl_bindless[f->tex_count] != DE_GPU_BINDLESS_INVALID);
    g_fl_tex_count = ++f->tex_count;
    return f->tex_count;
}

static void fl_camera(flx *f, de_vec3 eye, de_vec3 target) {
    const de_mat4 view = de_m4_look_at(eye, target, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

/* One card (a 0.9 x 0.6 m plane at the origin facing +z) with the layered material when
 * `layers` (else the same Standard base alone), a key light and a point light. */
static void fl_scene(flx *f, bool layers) {
    world_init(&f->scene, 2);
    f->scene_live = true;
    ASSERT_TRUE(g_mesh_count < MAX_MESHES);
    mesh_plane(&g_mesh[g_mesh_count], f->dev, 4, 4, 0.25f);
    const u32 plane = ++g_mesh_count;
    const u32 t_base = fl_tex(f, "fl base", DE_FMT_RGBA8_SRGB, fl_texel_base);
    const u32 t_mask = fl_tex(f, "fl mask", DE_FMT_RGBA8_UNORM, fl_texel_mask);
    const u32 t_color = fl_tex(f, "fl color", DE_FMT_RGBA8_SRGB, fl_texel_color);
    const u32 t_pattern = fl_tex(f, "fl pattern", DE_FMT_RGBA8_UNORM, fl_texel_pattern);
    const u32 mat = material_add(1.0f, 0.55f, 0.0f, 0.5f);
    de_render_material *rm = &g_mat[mat - 1];
    rm->standard.base_color = (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
    rm->textures[DE_COOKED_TEX_BASE_COLOR].id = t_base;
    if (layers) {
        rm->textures[DE_COOKED_TEX_LAYER_MASK].id = t_mask;
        rm->textures[DE_COOKED_TEX_LAYER_COLOR0 + 1u].id = t_color;
        rm->textures[DE_COOKED_TEX_LAYER_PATTERN0 + 1u].id = t_pattern;
        de_layered_material l = de_layered_material_default();
        l.layer_count = 2;
        l.layers[0].color = (de_vec4){0.9f, 0.9f, 0.95f, 1.0f};
        l.layers[0].blend = DE_LAYER_BLEND_MULTIPLY;
        l.layers[0].roughness = 0.12f;
        l.layers[0].metallic = 0.6f;
        l.layers[0].specular = 0.8f;
        l.layers[0].coat_roughness = 0.05f;
        l.layers[1].color = (de_vec4){1.0f, 0.8f, 0.5f, 1.0f};
        l.layers[1].blend = DE_LAYER_BLEND_MIX;
        l.layers[1].roughness = 0.25f;
        l.layers[1].metallic = 0.2f;
        l.layers[1].specular = 1.0f;
        l.layers[1].coat = 0.5f;
        l.layers[1].coat_roughness = 0.05f;
        l.layers[1].iridescence = 0.9f;
        l.layers[1].iridescence_ior = 1.6f;
        l.layers[1].thickness_min = 200.0f;
        l.layers[1].thickness_max = 700.0f;
        l.layers[1].pattern_scale = 2.0f;
        l.tilt = (de_vec2){0.25f, -0.4f};
        l.view_weight = 0.7f;
        rm->layered = true;
        rm->layers = l;
        const de_material_model lm = de_material_model_layered(f->r);
        ASSERT_TRUE(DE_HANDLE_VALID(lm));
        rm->model = de_material_model_id(lm);
        rm->model_hash = de_cooked_material_model_hash(DE__LAYERED_MODEL_NAME);
    }
    world_set(&f->scene, 0, plane,
              de_affine_from_trs((de_vec3){0, 0, 0}, de_quat_axis_angle((de_vec3){0, 0, 1}, 0.0f),
                                 (de_vec3){1.8f, 1.2f, 1.0f}),
              mat);
    const DeLight key = {.kind = DE_LIGHT_DIRECTIONAL,
                         .color = {1.0f, 0.97f, 0.92f},
                         .intensity = 3.0f,
                         .source_radius = 0.0f};
    const de_vec3 towards = de_v3_normalize((de_vec3){0.35f, 0.25f, -1.0f});
    world_light(&f->scene, 0, &key,
                trs((de_vec3){0}, de_v3_normalize((de_vec3){towards.y, -towards.x, 0.0f}),
                    acosf(-towards.z), 1));
    const DeLight pt = {.kind = DE_LIGHT_POINT,
                        .color = {0.9f, 0.95f, 1.0f},
                        .intensity = 60.0f,
                        .range = 6.0f,
                        .source_radius = 0.05f};
    world_light(&f->scene, 1, &pt, trs((de_vec3){-0.8f, 0.6f, 1.0f}, (de_vec3){0, 0, 1}, 0, 1));
    f->camera = (de__rw_view){.entity = 100,
                              .camera = {.near_z = 0.05f, .fov_y = 0.9f, .exposure_ev100 = 0.0f}};
    fl_camera(f, (de_vec3){0, 0, 1.6f}, (de_vec3){0, 0, 0});
    f->scene.f.views = &f->camera;
    f->scene.f.view_count = 1;
}

static void fl_frame(flx *f) {
    world_begin(&f->scene);
    /* The camera moves between frames: every instance is marked dirty (as a moved view). */
    f->r->render_world->last = &f->scene.f;
    f->r->render_world->current = &f->scene.f;
    de__renderer_kick_prepare(f->r);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
}

static void fl_set_path(flx *f, de_render_path path) {
    de_render_settings st = de_renderer_get_settings(f->r);
    st.render_path = path;
    de_renderer_set_settings(f->r, &st);
}

static bool fl_has_pass(flx *f, const char *name) {
    const de_render_stats *st = de_renderer_stats(f->r);
    for (u32 p = 0; p < st->pass_count; ++p)
        if (strcmp(st->pass_names[p], name) == 0)
            return true;
    return false;
}

/* The offscreen output (RGBA8, FL_W x FL_H) into `dst`, packed. */
static void fl_read(flx *f, u8 *dst) {
    const u32 pitch = (FL_W * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * FL_H,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "forward layered read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "forward layered read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < FL_H; ++y)
        memcpy(dst + (u64)y * FL_W * 4u, m + (u64)y * pitch, FL_W * 4u);
    de_gpu_buffer_destroy(f->dev, out);
}

/* The mean and the largest absolute difference per channel (0..255) over the pixels where either
 * image is brighter than the background, ignoring a 6 px border (the card's silhouette). */
typedef struct fl_diff {
    f64 mean, max;
    u32 pixels;
} fl_diff;

static fl_diff fl_compare(const u8 *a, const u8 *b) {
    fl_diff d = {0};
    f64 sum = 0;
    for (u32 y = 6; y < FL_H - 6u; ++y)
        for (u32 x = 6; x < FL_W - 6u; ++x) {
            const u8 *pa = a + ((u64)y * FL_W + x) * 4u, *pb = b + ((u64)y * FL_W + x) * 4u;
            for (u32 c = 0; c < 3; ++c) {
                const f64 e = fabs((f64)pa[c] - (f64)pb[c]);
                sum += e;
                d.max = e > d.max ? e : d.max;
            }
            ++d.pixels;
        }
    d.mean = d.pixels ? sum / (3.0 * (f64)d.pixels) : 0.0;
    return d;
}

static const de_vec3 k_eyes[3] = {{0.0f, 0.0f, 1.6f},   /* 0 degrees off the normal */
                                  {0.88f, -0.46f, 1.35f}, /* about 32 */
                                  {1.45f, 0.55f, 0.95f}}; /* about 58 */

static void fl_angle(const de_vec3 *e, f64 *deg) {
    const f64 len = sqrt((f64)e->x * e->x + (f64)e->y * e->y + (f64)e->z * e->z);
    *deg = acos((f64)e->z / len) * 57.29577951308232;
}

typedef struct fl_images {
    u8 deferred[3][FL_W * FL_H * 4u];
    u8 forward[3][FL_W * FL_H * 4u];
    u8 base[3][FL_W * FL_H * 4u]; /* the deferred render of the Standard base alone */
} fl_images;

static fl_images g_fl;

TEST_F(forward_layered, layered_matches_deferred, flx) {
    fl_open(f);
    fl_scene(f, true);
    for (u32 a = 0; a < 3; ++a) {
        fl_camera(f, k_eyes[a], (de_vec3){0, 0, 0});
        fl_set_path(f, DE_RENDER_PATH_DEFERRED);
        for (u32 i = 0; i < FL_FRAMES; ++i)
            fl_frame(f);
        EXPECT_TRUE(fl_has_pass(f, "vis.resolve"));
        fl_read(f, g_fl.deferred[a]);
        fl_set_path(f, DE_RENDER_PATH_FORWARD);
        for (u32 i = 0; i < FL_FRAMES; ++i)
            fl_frame(f);
        EXPECT_TRUE(fl_has_pass(f, "forward.opaque"));
        EXPECT_FALSE(fl_has_pass(f, "vis.resolve"));
        fl_read(f, g_fl.forward[a]);
    }
    /* The same card as a plain Standard base on the deferred path: what a forward view that did not
     * shade the layers would show. */
    world_free(&f->scene);
    f->scene_live = false;
    g_mat_count = 0;
    fl_scene(f, false);
    for (u32 a = 0; a < 3; ++a) {
        fl_camera(f, k_eyes[a], (de_vec3){0, 0, 0});
        fl_set_path(f, DE_RENDER_PATH_DEFERRED);
        for (u32 i = 0; i < FL_FRAMES; ++i)
            fl_frame(f);
        fl_read(f, g_fl.base[a]);
    }
    for (u32 a = 0; a < 3; ++a) {
        f64 deg;
        fl_angle(&k_eyes[a], &deg);
        const fl_diff fd = fl_compare(g_fl.forward[a], g_fl.deferred[a]);
        const fl_diff bd = fl_compare(g_fl.base[a], g_fl.deferred[a]);
        printf("forward vs deferred, view %.0f deg: mean abs error %.3f / 255, max %.0f "
               "(unlayered base vs deferred: mean %.3f, max %.0f)\n",
               deg, fd.mean, fd.max, bd.mean, bd.max);
        EXPECT_TRUE(fd.mean < FL_MEAN_MAX);
        EXPECT_TRUE(fd.max < FL_MAX_MAX);
        EXPECT_TRUE(bd.mean > FL_BASE_MEAN_MIN);
        EXPECT_TRUE(bd.mean > 2.0 * fd.mean);
        const char *dir = getenv("FWD_LAYERED_DUMP");
        if (dir != NULL && *dir) {
            const u8 *imgs[3] = {g_fl.forward[a], g_fl.deferred[a], g_fl.base[a]};
            const char *names[3] = {"forward", "deferred", "base"};
            for (u32 k = 0; k < 3; ++k) {
                char path[512];
                snprintf(path, sizeof path, "%s/%s_%u.ppm", dir, names[k], a);
                FILE *fp = fopen(path, "wb");
                if (fp == NULL)
                    continue;
                fprintf(fp, "P6\n%u %u\n255\n", FL_W, FL_H);
                for (u32 i = 0; i < FL_W * FL_H; ++i)
                    fwrite(imgs[k] + i * 4u, 1, 3, fp);
                fclose(fp);
            }
        }
    }
}

/* ---- The unknown-model fallback ----------------------------------------------------------------- */

typedef struct fl_log {
    u32 hits;
    char line[256];
} fl_log;

static void fl_log_sink(const de_log_record *rec, void *user) {
    fl_log *l = (fl_log *)user;
    char buf[DE_LOG_MESSAGE_MAX];
    const size_t n = rec->message.len < sizeof buf - 1 ? rec->message.len : sizeof buf - 1;
    memcpy(buf, rec->message.ptr, n);
    buf[n] = '\0';
    if (strstr(buf, "has no forward shading") != NULL) {
        if (l->hits++ == 0)
            snprintf(l->line, sizeof l->line, "%s", buf);
    }
}

TEST_F(forward_layered, unknown_model_falls_back, flx) {
    fl_log log = {0};
    /* Records reach sinks only once logging runs; the console sink stays on for the other lines. */
    ASSERT_EQ(de_log_init(&(de_log_desc){0}), DE_OK);
    de_log_add_sink(fl_log_sink, &log);
    fl_open(f);
    fl_scene(f, false);
    /* A game model the engine knows nothing about: the layered kernel registered under another
     * name stands in (any registered model id past the built-ins is "a game model"). */
    const de_material_model lm = de_material_model_layered(f->r);
    ASSERT_TRUE(DE_HANDLE_VALID(lm));
    de__material_models *models = f->r->material_models;
    de__engine_shader_code code;
    const char *const entries[1] = {"cs_resolve_model"};
    ASSERT_EQ(de__engine_shader_load(f->dev, &f->alloc, "material_layered", 0, entries, 1, &code,
                                     NULL, 0),
              DE_OK);
    de_shader_reflection refl;
    memset(&refl, 0, sizeof refl);
    refl.stage = (de_shader_stage)code.entries[0].stage;
    refl.threadgroup[0] = code.entries[0].threadgroup[0];
    refl.threadgroup[1] = code.entries[0].threadgroup[1];
    refl.threadgroup[2] = code.entries[0].threadgroup[2];
    refl.push_constant_bytes = code.entries[0].push_constant_bytes;
    u32 id = 0;
    const de_result added =
        de__material_models_add(models, "fl_mystery", &code.entries[0].blob, &refl, &id);
    de__engine_shader_code_free(&code);
    ASSERT_EQ(added, DE_OK);
    de_render_material *rm = &g_mat[0];
    rm->model = id;
    rm->model_hash = de_cooked_material_model_hash("fl_mystery");
    de__material_instances_touch(f->r->material_instances);
    fl_camera(f, k_eyes[1], (de_vec3){0, 0, 0});
    fl_set_path(f, DE_RENDER_PATH_FORWARD);
    for (u32 i = 0; i < FL_FRAMES; ++i)
        fl_frame(f);
    de_log_flush();
    /* The view fell back: the visibility buffer ran, the forward opaque pass did not. */
    EXPECT_TRUE(fl_has_pass(f, "vis.resolve"));
    EXPECT_FALSE(fl_has_pass(f, "forward.opaque"));
    EXPECT_EQ(log.hits, 1u); /* logged once over all the frames */
    EXPECT_TRUE(strstr(log.line, "fl_mystery") != NULL);
    printf("fallback log: %s\n", log.line);
    static u8 img[FL_W * FL_H * 4u];
    fl_read(f, img);
    u64 lit = 0;
    for (u32 i = 0; i < FL_W * FL_H; ++i)
        lit += (u64)img[i * 4u] + img[i * 4u + 1u] + img[i * 4u + 2u] > 30u;
    EXPECT_TRUE(lit > (u64)FL_W * FL_H / 4u); /* the card is drawn, not black */
    /* Back to a supported material: the forward pass returns. */
    rm->model = 0;
    rm->model_hash = 0;
    de__material_instances_touch(f->r->material_instances);
    f->scene.touch_all = true;
    for (u32 i = 0; i < FL_FRAMES; ++i)
        fl_frame(f);
    EXPECT_TRUE(fl_has_pass(f, "forward.opaque"));
    de_log_flush();
    EXPECT_EQ(log.hits, 1u);
    de_log_shutdown();
}

/* The forward module's push block (ForwardParams) is the one forward.h mirrors, with the hook
 * module importing it. */
TEST(forward_layered, hook_module_exists) {
    FILE *fp = fopen(DE_FWL_SHADER_DIR "/forward/forward_model.slang", "rb");
    ASSERT_TRUE(fp != NULL);
    char buf[4096];
    const size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    EXPECT_TRUE(strstr(buf, "de_forward_shade_model") != NULL);
    EXPECT_TRUE(strstr(buf, "ps_forward_model") != NULL);
    EXPECT_EQ((u32)sizeof(de__fwd_params), 128u);
}
