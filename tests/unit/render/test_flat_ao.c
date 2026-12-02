/*
 * test_flat_ao.c (DENG-1268, DENG-1269): renderer-level regressions found by Playfoil (PFL-193).
 *   - flat_plane_ao_keeps_direct_light: Base tier, High, no upscaler, no AA, render scale 1,
 *     shadows High, a flat open plane under a shadow-casting directional light, 20 m from the
 *     camera. GTAO High must leave the lit plane as bright as GTAO off (AO is about 1 on a flat
 *     plane and never touches direct light).
 *   - decal_over_plane_changes_gbuffer: a DeDecal over a plane changes the G-buffer (gb0) of the
 *     plane's pixels once decal.project has run.
 */
#include "de_test.h"
#include <dengine/de_reflect.h>
#include "gpu/gpu_backend.h"
#include "render/renderer_internal.h"
#include "render/graph/rg_internal.h"
#include "render/passes/ao/gtao_internal.h"
#include "render/passes/vis/gbuffer.h"
#include "render/passes/decal/decal.h"
#include "render/passes/vis/vis_stages.h"
#include "render/scene/gpu_scene.h"
#include "render/views_internal.h"
#include "render/world/render_world.h"
#include "render/formats/de_cooked_mesh.h"
#include "render/formats/de_cooked_material.h"
#include "render/materials/brdf_luts.h"
#include "render/materials/material_models.h"
#include "render/loaders/render_assets.h"
#include "render/lighting/lighting.h"
#include "render_d3d12_test.h"
#include "gpu/vulkan/vk_internal.h"
#include "gpu/d3d12/d3d12_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lighting_fixture.h"

#define FW 256u
#define FH 256u

static bool g_sheen = true, g_black_decal;
typedef struct frame_out {
    double gb0[4], gb0_max_diff_from_first;
    double rgb[3]; /* mean of the centre 64 x 64 of the output, 0..255 */
} frame_out;

/* A graph pass copying GB0 after the decal stage (order 5) into a readback buffer. */
typedef struct gb_capture {
    de_renderer *r;
    de_gpu_buffer buffer;
    de_rg_resource gb0, buf;
    bool armed;
    u32 width, height;
} gb_capture;
static void gb_capture_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    gb_capture *c = user;
    de_gpu_cmd_copy_texture_to_buffer(cmd, de_rg_buffer(pass, c->buf), 0, FW * 4u,
                                      de_rg_texture(pass, c->gb0), 0, 0);
}
static void gb_capture_stage(de__view_frame *vf, void *user) {
    gb_capture *c = user;
    if (!c->armed || !(vf->view.id == de_renderer_main_view(c->r).id))
        return;
    const de__vis_context *vc =
        de__vis_frame_context(de__views_vis(c->r), vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !DE_HANDLE_VALID(vc->gbuffer[DE__GB0]))
        return;
    c->gb0 = vc->gbuffer[DE__GB0];
    c->width = vc->width;
    c->height = vc->height;
    c->buf = de_rg_import_buffer(vf->graph, c->buffer, DE_ACCESS_NONE);
    de_rg_pass *p = de_rg_add_pass(vf->graph, "flat.capture.gb0", DE_QUEUE_GRAPHICS,
                                   gb_capture_execute, c);
    de_rg_pass_side_effect(p);
    de_rg_read(p, c->gb0, DE_ACCESS_COPY_SRC);
    de_rg_write(p, c->buf, DE_ACCESS_COPY_DST);
}

static void render_flat(lx *f, de_quality ao, f32 height, bool spot, bool yup, bool decal,
                        frame_out *out) {
    de_type_registry *types = NULL;
    de_world *ecs = NULL;
    de_renderer *r = NULL;
    ASSERT_EQ(de_type_registry_create(&f->alloc, &types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = &f->alloc, .types = types}, &ecs),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->dev,
                                                     .types = types,
                                                     .allocator = &f->alloc,
                                                     .frames_in_flight = 2},
                                 &r),
              DE_OK);
    de_renderer_attach(r, ecs);
    cvar_set("r.pipelined", "0");
    cvar_set("r.shadow_distance", "40");
    cvar_set("r.ao_radius", "0.3");
    cvar_set("r.ambient_fallback", "1");
    de_gpu_texture_destroy(f->dev, r->offscreen);
    r->offscreen = de_gpu_texture_create(
        f->dev, &(de_gpu_texture_desc){.format = DE__RENDER_OFFSCREEN_FORMAT,
                                       .width = FW,
                                       .height = FH,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_COPY_SRC,
                                       .name = "flat ao target"});
    ASSERT_TRUE(DE_HANDLE_VALID(r->offscreen));
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = 1.0f;
    s.aa = DE_AA_NONE;
    s.dynamic_res_target_ms = 0;
    s.reflections = s.gi = s.sss = DE_QUALITY_OFF;
    s.shadows = DE_QUALITY_HIGH;
    s.ao = ao;
    de_renderer_set_settings(r, &s);
    de__gpu_scene_destroy(r->gpu_scene);
    r->gpu_scene = NULL;
    ASSERT_EQ(
        de__gpu_scene_create(&(de__gpu_scene_desc){.device = f->dev,
                                                   .allocator = &f->alloc,
                                                   .resolver = {.mesh = fake_mesh,
                                                                .material = fake_material,
                                                                .texture_bindless = fake_texture},
                                                   .staging_bytes = 16u << 20,
                                                   .views_in_view_graphs = true,
                                                   .initial_capacity[DE__GS_VIEWS] = DE__VIEW_MAX},
                             &r->gpu_scene),
        DE_OK);
    const u32 mat = material_add(.6f, .8f, 0, .5f);
    de_standard_material *sm = &g_mat[mat - 1].standard;
    sm->base_color = (de_vec4){0.004401f, 0.043599f, 0.027212f, 1.0f};
    if (g_sheen) {
        sm->sheen_color = (de_vec3){0.10f, 0.22f, 0.18f};
        sm->sheen_roughness = 0.6f;
    }
    const u32 mesh = lx_mesh_plane(f, 8, 8, 1.5f);
    world_set(&f->w, 0, mesh, yup ? trs((de_vec3){0}, (de_vec3){1, 0, 0}, 1.5707963f, 1) : at(0, 0, 0), mat);
    for (u32 i = 0; i < f->w.f.instances.count; ++i)
        f->w.f.instances.flags[i] |= (u8)DE__RW_INST_CAST_SHADOWS;
    const DeLight key = {.kind = DE_LIGHT_DIRECTIONAL,
                         .color = {1.0f, 0.96f, 0.9f},
                         .intensity = 3.0f,
                         .cast_shadows = true,
                         .source_radius = 0.035f};
    world_light(&f->w, 0, &key, trs((de_vec3){0}, (de_vec3){1, 0, 0}, yup ? 1.5707963f + 0.3f : 0.3f, 1));
    DeLight fill = key;
    fill.intensity = 1.0f;
    fill.cast_shadows = false;
    world_light(&f->w, 2, &fill, trs((de_vec3){0}, (de_vec3){1, 0, 0}, yup ? 1.5707963f - 0.5f : -0.5f, 1));
    world_light(&f->w, 3, &fill, trs((de_vec3){0}, (de_vec3){0, 1, 0}, 0.7f, 1));
    if (spot) {
        const DeLight lamp = {.kind = DE_LIGHT_SPOT,
                              .color = {1.0f, 0.9f, 0.8f},
                              .intensity = 400.0f,
                              .range = 30.0f,
                              .spot_inner = 0.4f,
                              .spot_outer = 0.8f};
        world_light(&f->w, 1, &lamp, yup ? trs((de_vec3){0, -4, 0}, (de_vec3){1, 0, 0}, 1.5707963f, 1) : at(0, 0, 4));
    }
    if (decal) {
        const u32 dmat = material_add(1.0f, 0.5f, 0.0f, 0.5f);
        de_standard_material *dm = &g_mat[dmat - 1].standard;
        dm->base_color = g_black_decal ? (de_vec4){0.0f, 0.0f, 0.0f, 0.72f} : (de_vec4){1.0f, 0.0f, 0.0f, 1.0f};
        de__decal_snapshot *d = &f->w.f.decals[0];
        memset(d, 0, sizeof *d);
        d->entity = 77u;
        d->transform = yup ? trs((de_vec3){0, 0, 0}, (de_vec3){1, 0, 0}, 1.5707963f, 1) : at(0, 0, 0);
        d->decal.material.id = dmat;
        d->decal.extent = (de_vec3){2.0f, 2.0f, 0.5f};
        d->decal.angle_fade = 0.0f;
        f->w.f.decal_count = 1;
    }
    gb_capture cap = {.r = r, .armed = true};
    cap.buffer = de_gpu_buffer_create(f->dev, &(de_gpu_buffer_desc){.size = (u64)FW * 4u * FH,
                                                                    .usage = DE_USAGE_COPY_DST,
                                                                    .memory = DE_MEM_READBACK,
                                                                    .name = "flat gb0"});
    ASSERT_TRUE(DE_HANDLE_VALID(cap.buffer));
    ASSERT_EQ(de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, DE__DECAL_STAGE_ORDER + 1,
                                      "flat.capture.gb0", gb_capture_stage, &cap),
              DE_OK);
    const de_vec3 eye = yup ? (de_vec3){0, -height, 0} : (de_vec3){0, 0, height}, target = {0, 0, 0};
    const de_mat4 view = de_m4_look_at(eye, target, yup ? (de_vec3){0, 0, 1} : (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    de__rw_view camera = {.entity = 999,
                          .camera = {.near_z = 0.05f, .fov_y = 0.9f, .view = de_renderer_main_view(r)}};
    camera.transform = de_affine_from_m4(&inv);
    camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, camera.transform.m, sizeof rot.m);
    camera.rotation = de_quat_from_m3(&rot);
    f->w.f.views = &camera;
    f->w.f.view_count = 1;
    f->w.f.main_view = 0;
    for (u32 frame = 0; frame < 12; ++frame) {
        world_begin(&f->w);
        r->render_world->last = &f->w.f;
        r->render_world->current = &f->w.f;
        de__renderer_kick_prepare(r);
        ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    }
    de_gpu_wait_idle(f->dev);
    de__gtao_info info = {0};
    const bool has_ao = de__gtao_get(r->gtao, de_renderer_main_view(r), &info);
    printf("gtao: present %d dispatches %u\n", has_ao, has_ao ? info.dispatches : 0u);
    const u32 pitch = FW * 4u;
    de_gpu_buffer rb = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * FH,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "flat ao readback"});
    ASSERT_TRUE(DE_HANDLE_VALID(rb));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "flat ao readback");
    de_gpu_cmd_copy_texture_to_buffer(cmd, rb, 0, pitch, r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, rb);
    ASSERT_TRUE(m != NULL);
    memset(out, 0, sizeof *out);
    for (u32 y = FH / 2 - 32; y < FH / 2 + 32; ++y)
        for (u32 x = FW / 2 - 32; x < FW / 2 + 32; ++x)
            for (u32 c = 0; c < 3; ++c)
                out->rgb[c] += m[(size_t)y * pitch + x * 4u + c] / 4096.0;
    de_gpu_buffer_destroy(f->dev, rb);
    {
        const u8 *g = (const u8 *)de_gpu_buffer_map(f->dev, cap.buffer);
        ASSERT_TRUE(g != NULL);
        printf("gb0 capture %ux%u\n", cap.width, cap.height);
        for (u32 y = FH / 2 - 32; y < FH / 2 + 32; ++y)
            for (u32 x = FW / 2 - 32; x < FW / 2 + 32; ++x)
                for (u32 c = 0; c < 4; ++c)
                    out->gb0[c] += g[(size_t)y * FW * 4u + x * 4u + c] / 4096.0;
    }
    de__view_unregister_stage(r, gb_capture_stage, &cap);
    de_gpu_buffer_destroy(f->dev, cap.buffer);
    f->w.f.decal_count = 0;
    f->w.f.views = NULL;
    f->w.f.view_count = 0;
    r->render_world->current = r->render_world->last = NULL;
    de_renderer_destroy(r);
    de_world_destroy(ecs);
    de_type_registry_destroy(types);
    EXPECT_EQ(validation_errors(f->dev), 0u);
}

static void flat_plane_ao(lx *f, de_gpu_backend backend, f32 height, bool spot, bool yup) {
    frame_out off, on;
    lx_open(f, backend);
    render_flat(f, DE_QUALITY_OFF, height, spot, yup, false, &off);
    render_flat(f, DE_QUALITY_HIGH, height, spot, yup, false, &on);
    printf("flat plane height %.1f spot %d: AO off rgb %.2f %.2f %.2f, AO high rgb %.2f %.2f %.2f\n",
           height, spot, off.rgb[0], off.rgb[1], off.rgb[2], on.rgb[0], on.rgb[1], on.rgb[2]);
    EXPECT_TRUE(off.rgb[0] + off.rgb[1] + off.rgb[2] > 30.0); /* the plane is lit */
    for (u32 c = 0; c < 3; ++c) {
        EXPECT_TRUE(on.rgb[c] > off.rgb[c] * 0.9);
        EXPECT_TRUE(on.rgb[c] < off.rgb[c] * 1.1 + 1.0);
    }
}

#define FLAT_TEST(tag, backend)                                                                    \
    TEST_F(flat_ao, flat_plane_ao_keeps_direct_light_near_##tag, lx) {                            \
        flat_plane_ao(f, backend, 4.0f, false, false);                                                    \
    }                                                                                              \
    TEST_F(flat_ao, flat_plane_ao_keeps_direct_light_far_##tag, lx) {                             \
        flat_plane_ao(f, backend, 20.0f, true, false);                                             \
    }                                                                                              \
    TEST_F(flat_ao, flat_plane_ao_keeps_direct_light_neg_y_up_##tag, lx) {                         \
        flat_plane_ao(f, backend, 20.0f, true, true);                                              \
    }
FLAT_TEST(metal, DE_GPU_METAL)
FLAT_TEST(vulkan, DE_GPU_VULKAN)
FLAT_TEST(d3d12, DE_GPU_D3D12)

static void decal_over_plane(lx *f, de_gpu_backend backend, bool yup) {
    frame_out without, with;
    lx_open(f, backend);
    render_flat(f, DE_QUALITY_OFF, 6.0f, false, yup, false, &without);
    render_flat(f, DE_QUALITY_OFF, 6.0f, false, yup, true, &with);
    printf("gb0 without decal %.2f %.2f %.2f %.2f, with decal %.2f %.2f %.2f %.2f\n",
           without.gb0[0], without.gb0[1], without.gb0[2], without.gb0[3], with.gb0[0],
           with.gb0[1], with.gb0[2], with.gb0[3]);
    printf("output without %.2f %.2f %.2f with %.2f %.2f %.2f\n", without.rgb[0], without.rgb[1],
           without.rgb[2], with.rgb[0], with.rgb[1], with.rgb[2]);
    /* The decal blends its red base colour into GB0.rgb (the plane's is a dull grey-green). */
    EXPECT_TRUE(with.gb0[0] > without.gb0[0] + 20.0);
    EXPECT_TRUE(with.gb0[1] < without.gb0[1] + 1.0);
    EXPECT_TRUE(with.rgb[0] > without.rgb[0] + 5.0);
}
#define DECAL_TEST(tag, backend)                                                                   \
    TEST_F(flat_ao, decal_over_plane_changes_gbuffer_##tag, lx) {                                  \
        decal_over_plane(f, backend, false);                                                       \
    }                                                                                              \
    TEST_F(flat_ao, decal_over_plane_neg_y_up_changes_gbuffer_##tag, lx) {                         \
        decal_over_plane(f, backend, true);                                                        \
    }
DECAL_TEST(metal, DE_GPU_METAL)
DECAL_TEST(vulkan, DE_GPU_VULKAN)
DECAL_TEST(d3d12, DE_GPU_D3D12)

/* Playfoil's card shadow is a black decal (alpha 0.72). A decal changes GB0's albedo, roughness and
 * normal only, so the lit output drops where the albedo carries it and keeps the specular and
 * ambient reflection (and a sheen lobe, which comes from the material block) of the surface. */
TEST_F(flat_ao, black_decal_darkens_output_metal, lx) {
    frame_out a, b;
    lx_open(f, DE_GPU_METAL);
    g_black_decal = true;
    render_flat(f, DE_QUALITY_OFF, 6.0f, false, false, false, &a);
    render_flat(f, DE_QUALITY_OFF, 6.0f, false, false, true, &b);
    g_black_decal = false;
    const double without = a.rgb[0] + a.rgb[1] + a.rgb[2], with = b.rgb[0] + b.rgb[1] + b.rgb[2];
    printf("black decal over the sheen plane: output %.1f -> %.1f\n", without, with);
    EXPECT_TRUE(with < without * 0.95);
}
