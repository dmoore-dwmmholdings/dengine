/*
 * test_decal_render.c (DENG-1268): the DeDecal pass in the real renderer (ECS entities, a loaded
 * mesh and material, runtime material instances, the extract and the deferred G-buffer), Metal.
 * A plane lit through the deferred path, a DeDecal over it whose material is a runtime instance no
 * mesh references: GB0 (read after decal.project) holds the decal's base colour where the decal
 * is, and the plane's own where it is not.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "de_test.h"
#include "render_device.h"
#include "gpu/gpu_backend.h"
#include <dengine/de_platform.h>
#include <math.h>
#include <string.h>
#if DE_DECAL_SCENE_TEST && DE_HAS_GPU_METAL
#include <dengine/de_asset.h>
#include <dengine/de_ecs.h>
#include <dengine/de_task.h>
#include "render/renderer_internal.h"
#include "render/views_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/passes/vis/vis_stages.h"
#include "render/passes/vis/gbuffer.h"
#include "render/passes/decal/decal.h"
#include "render/world/render_world.h"
#include "render/graph/rg_internal.h"
#include "loader_test_util.h"
#include "dpak_writer.h"
#include <stdio.h>
#include <stdlib.h>

#define WAIT_NS (120ull * 1000000000ull)
#define SIZE    64u

typedef struct decal_scene {
    de_tracking_allocator tracking;
    de_allocator allocator;
    de_task_system *tasks;
    de_type_registry *types;
    de_asset_system *assets;
    de_world *world;
    de_gpu_device *device;
    de_renderer *renderer;
    de_load_handle load;
    de_gpu_texture target;
    de_gpu_buffer gb0_readback;
    de_view view;
    de_entity camera, plane, decal;
    de_mesh mesh;
    de_material material, decal_material;
    de_texture decal_texture;
    bool textured;
    de_component transform, geometry, camera_c, decal_c;
    char pack[128];
    bool armed;
    de_rg_resource gb0, buf;
    u32 captured_w;
} decal_scene;

static void decal_scene_setup(decal_scene *f) {
    de_fp_env_init_thread();
    f->allocator = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
    ASSERT_EQ(de_fs_mount("decal", DE_DECAL_TMP, DE_MOUNT_WRITABLE, 0), DE_OK);
}
static void decal_scene_teardown(decal_scene *f) {
    if (f->device)
        de_gpu_wait_idle(f->device);
    if (f->assets && f->load.id)
        de_asset_release(f->assets, f->load);
    if (f->assets)
        de_asset_system_destroy(f->assets);
    de_renderer_destroy(f->renderer);
    if (f->world)
        de_world_destroy(f->world);
    if (f->device) {
        de_gpu_texture_destroy(f->device, f->target);
        de_gpu_buffer_destroy(f->device, f->gb0_readback);
        de_gpu_device_destroy(f->device);
    }
    if (f->types)
        de_type_registry_destroy(f->types);
    if (f->tasks)
        de_task_system_destroy(f->tasks);
    if (f->pack[0])
        EXPECT_EQ(de_file_delete(f->pack), DE_OK);
    (void)de_cvar_set(de_cvar_find("r.pipelined"), "1");
    EXPECT_EQ(de_tracking_allocator_stats(&f->tracking).bytes_live, 0u);
    EXPECT_EQ(de_fs_unmount("decal", DE_DECAL_TMP), DE_OK);
}

/* The unit plane of test_taa.c (scene_plane): x and y in 0..1, normal +z, one submesh. */
static lt_blob scene_plane(u64 material) {
    lt_blob b = lt_dmsh(4, material, 0);
    for (u32 c = 0; c < 3; ++c) {
        de_cooked_put_f32(b.data + 128 + c * 4, 0);
        de_cooked_put_f32(b.data + 140 + c * 4, 1.f / 65535);
    }
    de_cooked_put_f32(b.data + 160, 1.f / 65535);
    de_cooked_put_f32(b.data + 164, 1.f / 65535);
    const u32 streams = de_cooked_get_u32(b.data + 56);
    for (u32 s = 0; s < 3; ++s) {
        const u8 *record = b.data + streams + s * DE_COOKED_MESH_STREAM_SIZE;
        const u32 offset = de_cooked_get_u32(record + 8), bytes = de_cooked_get_u32(record + 12);
        memset(b.data + offset, 0, bytes);
        for (u32 i = 0; i < 4; ++i) {
            const u16 values[4] = {(i & 1) ? 65535 : 0, (i & 2) ? 65535 : 0, 32768, 0};
            if (s == 1)
                continue;
            for (u32 c = 0; c < (s == 0 ? 4u : 2u); ++c) {
                const u32 at = offset + i * (s == 0 ? 8 : 4) + c * 2;
                b.data[at] = (u8)values[c];
                b.data[at + 1] = (u8)(values[c] >> 8);
            }
        }
    }
    const u8 indices[6] = {0, 1, 2, 2, 1, 3};
    for (u32 i = 0; i < 6; ++i)
        de_cooked_put_u32(b.data + de_cooked_get_u32(b.data + 84) + i * 4, indices[i]);
    memcpy(b.data + de_cooked_get_u32(b.data + 80), indices, sizeof indices);
    de_cooked_put_f32(b.data + de_cooked_get_u32(b.data + 72) + 28, 2);
    return b;
}

static void scene_assets(decal_scene *f) {
    const de_asset_id mesh_id = de_asset_id_from("decal/plane"),
                      mat_id = de_asset_id_from("decal/white");
    const de_asset_id tex_id = de_asset_id_from("decal/shadow_tex");
    lt_blob mesh = scene_plane(mat_id.hash), mat = lt_dmat(NULL, NULL, 0, 1);
    /* A 4 x 4 RGBA8 texture, black with alpha 0.72 (Playfoil's card shadow). */
    lt_blob tex = lt_dtex(DE_TEX_2D, DE_FMT_RGBA8_UNORM, 4, 4, 1, 1, 0, 0, false);
    ASSERT_TRUE(tex.data != NULL);
    {
        const u64 off = de_cooked_get_u64(tex.data + DE_COOKED_TEXTURE_HEADER_SIZE);
        const u32 pitch = de_cooked_get_u32(tex.data + DE_COOKED_TEXTURE_HEADER_SIZE + 16);
        for (u32 y = 0; y < 4; ++y)
            for (u32 x = 0; x < 4; ++x) {
                u8 *px = tex.data + off + (u64)y * pitch + x * 4u;
                px[0] = px[1] = px[2] = 0;
                px[3] = 184;
            }
    }
    snprintf(f->pack, sizeof f->pack, "decal:/scene-%llu.dpak",
             (unsigned long long)de_time_now_ns());
    dpak_writer *writer = NULL;
    ASSERT_EQ(dpak_writer_create(&(dpak_writer_desc){.include_names = true}, &writer), DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, mesh_id.hash, "mesh", mesh.data, mesh.size, &mat_id.hash, 1,
                              "decal/plane"),
              DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, mat_id.hash, "material", mat.data, mat.size, NULL, 0,
                              "decal/white"),
              DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, tex_id.hash, "texture", tex.data, tex.size, NULL, 0,
                              "decal/shadow_tex"),
              DE_OK);
    const u64 ids[] = {mesh_id.hash, mat_id.hash, tex_id.hash};
    ASSERT_EQ(dpak_writer_add_bundle(writer, "decal", ids, 3, NULL, 0, false, 0), DE_OK);
    ASSERT_EQ(dpak_writer_finish(writer, f->pack), DE_OK);
    dpak_writer_destroy(writer);
    lt_free(&mesh);
    lt_free(&mat);
    lt_free(&tex);
    ASSERT_EQ(de_asset_pack_mount(f->assets, f->pack, 0), DE_OK);
    f->load = de_asset_load_bundle(f->assets, "decal", 0);
    de_load_state state = DE_LOAD_LOADING;
    const u64 deadline = de_time_now_ns() + WAIT_NS;
    while ((state == DE_LOAD_LOADING || state == DE_LOAD_PENDING) && de_time_now_ns() < deadline) {
        de_renderer_pump_uploads(f->renderer);
        state = de_asset_wait(f->assets, f->load, 1000000);
    }
    ASSERT_EQ(state, DE_LOAD_READY);
    f->mesh = de_asset_mesh(f->assets, mesh_id);
    f->decal_texture = de_asset_texture(f->assets, tex_id);
    const de_material base = de_asset_material(f->assets, mat_id);
    /* The plane's material: lit, opaque, a dull green-grey. */
    f->material = de_material_create_instance(f->renderer, base);
    /* The decal's material: a runtime instance no mesh uses. */
    f->decal_material = de_material_create_instance(f->renderer, base);
    ASSERT_TRUE(f->mesh.id && f->material.id && f->decal_material.id);
    de_standard_material params;
    ASSERT_EQ(de_material_get_params(f->renderer, f->material, &params), DE_OK);
    params.unlit = false;
    params.alpha_mode = DE_COOKED_ALPHA_OPAQUE;
    params.base_color = (de_vec4){.05f, .25f, .15f, 1};
    ASSERT_EQ(de_material_set_params(f->renderer, f->material, &params), DE_OK);
    ASSERT_EQ(de_material_get_params(f->renderer, f->decal_material, &params), DE_OK);
    params.unlit = false;
    params.alpha_mode = DE_COOKED_ALPHA_BLEND;
    params.base_color = (de_vec4){1.f, 0.f, 0.f, 1};
    if (f->textured) {
        params.base_color = (de_vec4){0.f, 0.f, 0.f, 1.f};
        params.base_color_tex = f->decal_texture;
    }
    ASSERT_EQ(de_material_set_params(f->renderer, f->decal_material, &params), DE_OK);
}

static void capture_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    decal_scene *f = user;
    de_gpu_cmd_copy_texture_to_buffer(cmd, de_rg_buffer(pass, f->buf), 0, SIZE * 4u,
                                      de_rg_texture(pass, f->gb0), 0, 0);
}
/* After the decal stage (order 5): GB0 into the readback buffer. */
static void capture_stage(de__view_frame *vf, void *user) {
    decal_scene *f = user;
    if (!f->armed || vf->view.id != f->view.id)
        return;
    const de__vis_context *vc =
        de__vis_frame_context(de__views_vis(f->renderer), vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !DE_HANDLE_VALID(vc->gbuffer[DE__GB0]) || vc->width != SIZE)
        return;
    f->gb0 = vc->gbuffer[DE__GB0];
    f->captured_w = vc->width;
    f->buf = de_rg_import_buffer(vf->graph, f->gb0_readback, DE_ACCESS_NONE);
    de_rg_pass *p =
        de_rg_add_pass(vf->graph, "decal.test.capture", DE_QUEUE_GRAPHICS, capture_execute, f);
    de_rg_pass_side_effect(p);
    de_rg_read(p, f->gb0, DE_ACCESS_COPY_SRC);
    de_rg_write(p, f->buf, DE_ACCESS_COPY_DST);
}

static void open_scene(decal_scene *f, bool textured) {
    f->textured = textured;
    ASSERT_EQ(de_task_system_create(
                  &(de_task_system_desc){.allocator = &f->allocator, .worker_count = 2}, &f->tasks),
              DE_OK);
    ASSERT_EQ(de_type_registry_create(&f->allocator, &f->types), DE_OK);
    ASSERT_EQ(de_asset_system_create(&(de_asset_system_desc){.allocator = &f->allocator,
                                                             .tasks = f->tasks,
                                                             .io_threads = 1,
                                                             .cache_dir = "decal:/cache",
                                                             .types = f->types},
                                     &f->assets),
              DE_OK);
    de_result device_result = de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                                         .allocator = &f->allocator,
                                                                         .debug_layer = true},
                                                   &f->device);
    de_test_require_base_device(device_result, f->device);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device,
                                                     .assets = f->assets,
                                                     .types = f->types,
                                                     .allocator = &f->allocator},
                                 &f->renderer),
              DE_OK);
    ASSERT_EQ(
        de_world_create(
            &(de_world_desc){.allocator = &f->allocator, .types = f->types, .tasks = f->tasks},
            &f->world),
        DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    settings.upscaler = DE_UPSCALE_NONE;
    settings.render_scale = 1.0f;
    settings.aa = DE_AA_NONE;
    settings.dynamic_res_target_ms = 0;
    settings.shadows = settings.ao = settings.gi = settings.reflections = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    const de_builtin_component_ids bi = de_builtin_components(f->world);
    f->transform = bi.transform;
    f->geometry = de_component_find(f->world, "DeMeshRenderer");
    f->camera_c = de_component_find(f->world, "DeCamera");
    f->decal_c = de_component_find(f->world, "DeDecal");
    ASSERT_TRUE(f->decal_c.id);
    scene_assets(f);
    f->target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = SIZE,
                                          .height = SIZE,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    f->gb0_readback = de_gpu_buffer_create(f->device,
                                           &(de_gpu_buffer_desc){.size = (u64)SIZE * SIZE * 4,
                                                                 .usage = DE_USAGE_COPY_DST,
                                                                 .memory = DE_MEM_READBACK});
    ASSERT_TRUE(f->target.id && f->gb0_readback.id);
    f->view = de_view_create(f->renderer,
                             &(de_view_desc){.target = f->target, .name = "decal.test"});
    ASSERT_TRUE(f->view.id);
    de_view_set_settings(f->renderer, f->view, &settings);
    {
        const de_component fields[] = {f->transform, f->camera_c};
        ASSERT_EQ(de_entity_spawn_with(f->world, fields, 2, &f->camera), DE_OK);
        DeTransform *t = de_entity_get(f->world, f->camera, f->transform);
        *t = de_transform_identity();
        t->position = (de_dvec3){0, 0, 4};
        DeCamera *c = de_entity_get(f->world, f->camera, f->camera_c);
        c->tonemapper = de_tonemapper_builtin(f->renderer, DE_TM_NONE);
        c->view = f->view;
        c->projection = DE_PROJ_PERSPECTIVE;
        c->fov_y = 0.9f;
        c->near_z = 0.05f;
        c->exposure_ev100 = 0;
    }
    {
        /* The plane covers x, y in -2..2 at z = 0 (the mesh is the unit square 0..1). */
        const de_component fields[] = {f->transform, f->geometry};
        ASSERT_EQ(de_entity_spawn_with(f->world, fields, 2, &f->plane), DE_OK);
        DeTransform *t = de_entity_get(f->world, f->plane, f->transform);
        *t = de_transform_identity();
        t->position = (de_dvec3){-2, -2, 0};
        t->scale = (de_vec3){4, 4, 1};
        DeMeshRenderer *m = de_entity_get(f->world, f->plane, f->geometry);
        m->mesh = f->mesh;
        m->materials[0] = f->material;
    }
    ASSERT_EQ(de__view_register_stage(f->renderer, DE__VIEW_SLOT_VISIBILITY,
                                      DE__DECAL_STAGE_ORDER + 1, "decal.test.capture",
                                      capture_stage, f),
              DE_OK);
}

/* One frame; returns the mean GB0 of the pixel block [x0, x0 + 8) x [y0, y0 + 8). */
static void frame_gb0(decal_scene *f, u32 x0, u32 y0, double out[4]) {
    f->armed = true;
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 1.f / 60, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    de__render_world_wait_idle(f->renderer);
    de_gpu_wait_idle(f->device);
    f->armed = false;
    ASSERT_EQ(f->captured_w, SIZE);
    const u8 *g = (const u8 *)de_gpu_buffer_map(f->device, f->gb0_readback);
    ASSERT_TRUE(g != NULL);
    memset(out, 0, 4 * sizeof *out);
    for (u32 y = y0; y < y0 + 8; ++y)
        for (u32 x = x0; x < x0 + 8; ++x)
            for (u32 c = 0; c < 4; ++c)
                out[c] += g[((size_t)y * SIZE + x) * 4u + c] / 64.0;
}

TEST_F(decal, decal_instance_changes_gbuffer_metal, decal_scene) {
    open_scene(f, false);
    double before[4], after[4], outside[4];
    frame_gb0(f, 28, 28, before);
    /* A decal-only material instance (no mesh uses it): a 1 x 1 x 0.5 m box on the plane (the mesh's
     * z is 0.5), its +z the plane's normal. The view sees about 3.9 m of the plane, so the box
     * covers the middle quarter of the image. */
    const de_component fields[] = {f->transform, f->decal_c};
    ASSERT_EQ(de_entity_spawn_with(f->world, fields, 2, &f->decal), DE_OK);
    DeTransform *t = de_entity_get(f->world, f->decal, f->transform);
    *t = de_transform_identity();
    t->position.z = 0.5; /* the mesh's z is 32768 / 65535 */
    DeDecal *d = de_entity_get(f->world, f->decal, f->decal_c);
    d->material = f->decal_material;
    d->extent = (de_vec3){1.0f, 1.0f, 0.5f};
    d->angle_fade = 0.0f;
    frame_gb0(f, 28, 28, after);
    frame_gb0(f, 2, 2, outside);
    printf("gb0 before decal %.1f %.1f %.1f %.1f, with decal %.1f %.1f %.1f %.1f, outside %.1f "
           "%.1f %.1f %.1f\n",
           before[0], before[1], before[2], before[3], after[0], after[1], after[2], after[3],
           outside[0], outside[1], outside[2], outside[3]);
    EXPECT_TRUE(after[0] > before[0] + 100.0); /* red base colour */
    EXPECT_TRUE(after[1] < before[1] - 20.0);
    EXPECT_TRUE(fabs(outside[0] - before[0]) < 2.0); /* off the box: the plane's own */
}

/* Playfoil's card shadow: a black texture of alpha 0.72, the material an instance no mesh uses.
 * The plane's albedo (.05, .25, .15 linear) drops to 28 % of itself under the decal. */
TEST_F(decal, textured_decal_instance_darkens_gbuffer_metal, decal_scene) {
    open_scene(f, true);
    ASSERT_TRUE(f->decal_texture.id != 0);
    double before[4], after[4];
    frame_gb0(f, 28, 28, before);
    const de_component fields[] = {f->transform, f->decal_c};
    ASSERT_EQ(de_entity_spawn_with(f->world, fields, 2, &f->decal), DE_OK);
    DeTransform *t = de_entity_get(f->world, f->decal, f->transform);
    *t = de_transform_identity();
    t->position.z = 0.5;
    DeDecal *d = de_entity_get(f->world, f->decal, f->decal_c);
    d->material = f->decal_material;
    d->extent = (de_vec3){1.0f, 1.0f, 0.5f};
    d->angle_fade = 0.0f;
    for (u32 i = 0; i < 4; ++i)
        frame_gb0(f, 28, 28, after); /* the texture's streaming settles */
    printf("textured decal: gb0 before %.1f %.1f %.1f, after %.1f %.1f %.1f\n", before[0],
           before[1], before[2], after[0], after[1], after[2]);
    EXPECT_TRUE(after[1] < before[1] * 0.75);
}
#endif

TEST(decal_render, scene_test_built) {
#if !(DE_DECAL_SCENE_TEST && DE_HAS_GPU_METAL)
    SKIP("the Metal decal scene test is not in this build");
#endif
}
