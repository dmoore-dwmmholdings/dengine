/*
 * test_layer_order_native.c: DENG-1304, explicit 2D layer order against the retained UI. Real draw
 * and readback on Metal (skips elsewhere); no golden data. A full-view opaque red 2D quad and a
 * green UI panel overlap; the pixel at the panel's centre says which is on top. The result must
 * not depend on whether the 2D material or the UI was created first. CTest: ui_layer_order.<test>.
 */
#include "ui_test_util.h"
#include "render/world/render_world.h"
#include "render_device.h"
#include <stdio.h>

#define SIZE 256u

typedef struct px {
    u8 r, g, b;
} px;

#if DE_HAS_GPU_METAL /* only the Metal scenarios read pixels back; unused helpers fail -Werror elsewhere */
static px read_px(const u8 *pixels, u32 x, u32 y) {
    const u8 *p = pixels + ((size_t)y * SIZE + x) * 4;
    return (px){p[0], p[1], p[2]};
}
#endif
#if !DE_HAS_GPU_METAL
/* A run-time answer: SKIP does not return, and an unconditional one leaves the caller's checks
 * (and a function's return) as unreachable code (MSVC C4702). */
static bool no_metal_backend(void) {
    volatile int v = 1;
    return v != 0;
}
#endif
static bool is_green(px p) {
    return p.g > 150 && p.r < 40 && p.b < 40;
}
static bool is_red(px p) {
    return p.r > 150 && p.g < 40 && p.b < 40;
}

#if DE_HAS_GPU_METAL
static const u8 *capture(ui_fx *f, de_view view, de_gpu_texture target, de_gpu_buffer buffer, bool draw_red,
                         de_2d_stage stage, i32 layer) {
    for (u32 pass = 0; pass < 2; ++pass) { /* the second frame is the one read */
        if (draw_red) {
            de_quad_2d q = {.rect = {0, 0, SIZE, SIZE}, .color = {1, 0, 0, 1}};
            ASSERT_EQ(de_render_2d_draw(f->renderer, &(de_draw_2d){.view = view,
                                                                  .stage = stage,
                                                                  .layer = layer,
                                                                  .quads = &q,
                                                                  .count = 1}),
                      DE_OK);
        }
        ui_frame(f);
        ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
        ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
        de_gpu_wait_idle(f->device);
    }
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->device, DE_QUEUE_GRAPHICS, "layer order readback");
    de_gpu_barrier barrier = {
        .texture = target, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, buffer, 0, SIZE * 4, target, 0, 0);
    barrier.before = DE_ACCESS_COPY_SRC;
    barrier.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->device, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->device);
    return de_gpu_buffer_map(f->device, buffer);
}

#endif

/* Builds the renderer, a UI with one green panel and (before or after the UI) the 2D material,
 * then draws the red quad at `stage`. Returns the pixel at the panel's centre in `centre` and at
 * the view's corner (outside the panel) in `corner`. */
static void scenario(ui_fx *f, bool material_first, de_2d_stage stage, px *centre, px *corner) {
#if DE_HAS_GPU_METAL
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL, .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal unavailable");
    de_test_require_base_device(DE_OK, f->device);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = SIZE,
                                          .height = SIZE,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "layer-order"});
    de_material_2d material = {0};
    if (material_first) {
        material = de_material_2d_create(f->renderer, &(de_material_2d_desc){0});
        ASSERT_TRUE(material.id != 0);
    }
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = SIZE,
                                         .max_nodes = 16},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_ui_set_viewport(f->ui, SIZE, SIZE, (de_window_insets){0});
    if (!material_first) { /* the 2D material is created after the UI */
        material = de_material_2d_create(f->renderer, &(de_material_2d_desc){0});
        ASSERT_TRUE(material.id != 0);
    }
    de_entity root = ui_node(f, DE_ENTITY_NULL);
    *(DeUiAnchor *)de_entity_add(f->world, root, f->ui->ids.anchor) =
        (DeUiAnchor){.anchor_min = {0.25f, 0.25f}, .anchor_max = {0.75f, 0.75f}};
    *(DeUiStyle *)de_entity_add(f->world, root, f->ui->ids.style) =
        (DeUiStyle){.background = {0, 1, 0, 1}, .opacity = 1};
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = SIZE * SIZE * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    /* The UI alone: its panel is on screen at the centre. */
    const u8 *alone = capture(f, view, target, buffer, false, stage, 0);
    ASSERT_TRUE(is_green(read_px(alone, SIZE / 2, SIZE / 2)));
    /* The red quad (the explicit material would be used by the default; it only has to exist). */
    const u8 *both = capture(f, view, target, buffer, true, stage, 0);
    *centre = read_px(both, SIZE / 2, SIZE / 2);
    *corner = read_px(both, 2, 2);
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
#else
    (void)f, (void)material_first, (void)stage;
    *centre = (px){0};
    *corner = (px){0};
    if (no_metal_backend())
        SKIP("needs the Metal backend");
#endif
}

TEST_F(ui_layer_order, below_ui_wins_with_the_material_created_after_the_ui, ui_fx) {
    px c, e;
    scenario(f, false, DE_2D_STAGE_BELOW_UI, &c, &e);
    EXPECT_TRUE(is_green(c)); /* the UI is over the quad */
    EXPECT_TRUE(is_red(e));   /* the quad still fills the rest */
}
TEST_F(ui_layer_order, above_ui_wins_with_the_material_created_after_the_ui, ui_fx) {
    px c, e;
    scenario(f, false, DE_2D_STAGE_ABOVE_UI, &c, &e);
    EXPECT_TRUE(is_red(c)); /* the quad is over the UI */
    EXPECT_TRUE(is_red(e));
}
TEST_F(ui_layer_order, below_ui_wins_with_the_material_created_first, ui_fx) {
    px c, e;
    scenario(f, true, DE_2D_STAGE_BELOW_UI, &c, &e);
    EXPECT_TRUE(is_green(c));
    EXPECT_TRUE(is_red(e));
}
TEST_F(ui_layer_order, above_ui_wins_with_the_material_created_first, ui_fx) {
    px c, e;
    scenario(f, true, DE_2D_STAGE_ABOVE_UI, &c, &e);
    EXPECT_TRUE(is_red(c));
    EXPECT_TRUE(is_red(e));
}

/* Two overlapping world panels: green near (z -3), red far (z -6). Returns the centre pixel. */
static px panels(ui_fx *f, i16 near_layer, i16 far_layer) {
    px out = {0};
#if DE_HAS_GPU_METAL
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL, .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal unavailable");
    de_test_require_base_device(DE_OK, f->device);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = SIZE,
                                          .height = SIZE,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "panel-layer"});
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = SIZE,
                                         .max_nodes = 16},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    const de_component panel = de_component_find(f->world, "DeUiWorldPanel");
    ASSERT_TRUE(panel.id);
    const f32 z[2] = {-3, -6};
    const i16 layer[2] = {near_layer, far_layer};
    const de_vec4 color[2] = {{0, 1, 0, 1}, {1, 0, 0, 1}};
    for (u32 i = 0; i < 2; ++i) {
        de_entity root = ui_node(f, DE_ENTITY_NULL);
        *(DeUiWorldPanel *)de_entity_add(f->world, root, panel) = (DeUiWorldPanel){
            .size_m = {1, 1}, .pixels_per_meter = 100, .depth_test = true, .layer = layer[i]};
        *(DeUiStyle *)de_entity_add(f->world, root, f->ui->ids.style) =
            (DeUiStyle){.background = color[i], .opacity = 1};
        DeTransform t = de_transform_identity();
        t.position.z = z[i];
        *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) = t;
    }
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = SIZE * SIZE * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    out = read_px(capture(f, view, target, buffer, false, DE_2D_STAGE_SCENE, 0), SIZE / 2,
                  SIZE / 2);
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
#else
    (void)f, (void)near_layer, (void)far_layer;
    if (no_metal_backend())
        SKIP("needs the Metal backend");
#endif
    return out;
}

TEST_F(ui_layer_order, world_panel_layer_beats_depth, ui_fx) {
    /* Equal layers: the farther panel draws first, the nearer one is on top. */
    EXPECT_TRUE(is_green(panels(f, 0, 0)));
}
TEST_F(ui_layer_order, world_panel_higher_layer_draws_over_a_nearer_panel, ui_fx) {
    /* The far panel on layer 1 draws after the near one on layer 0. */
    EXPECT_TRUE(is_red(panels(f, 0, 1)));
}
