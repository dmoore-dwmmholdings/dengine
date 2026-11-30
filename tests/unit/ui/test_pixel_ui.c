#include "ui_test_util.h"
#include "ui/world/world_internal.h"
#include "ui/render/draw_list.h"
TEST_F(ui_pixel, integer_scale_and_all_edges_on_internal_grid, ui_fx) {
    f->ui->desc.pixel_art = true;
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, "1.7"), DE_OK);
    de_entity root = ui_node(f, (de_entity){0}), child = ui_node(f, root);
    DeUiNode *node = ui_node_edit(f, child);
    node->width = (de_ui_len){DE_UI_PX, 10.25f};
    node->height = (de_ui_len){DE_UI_PX, 8.125f};
    DeUiStyle *style = de_entity_add(f->world, child, f->ui->ids.style);
    *style = (DeUiStyle){.background = {1, 1, 1, 1}, .opacity = 1};
    ui_frame(f);
    EXPECT_FLOAT_EQ(f->ui->scale, 2, 0);
    struct de_ui_render *r = f->ui->render;
    ASSERT_TRUE(r->build.count > 0);
    for (u32 i = 0; i < r->build.count; ++i) {
        const de_vec4 rect = r->build.commands[i].gpu.rect;
        EXPECT_FLOAT_EQ(rect.x, roundf(rect.x), 0);
        EXPECT_FLOAT_EQ(rect.y, roundf(rect.y), 0);
        EXPECT_FLOAT_EQ(rect.x + rect.z, roundf(rect.x + rect.z), 0);
        EXPECT_FLOAT_EQ(rect.y + rect.w, roundf(rect.y + rect.w), 0);
    }
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, "1"), DE_OK);
}
TEST_F(ui_pixel, letterbox_pointer_mapping_and_normal_path_unchanged, ui_fx) {
    struct de_ui_render *r = f->ui->render;
    f->ui->desc.pixel_art = true;
    r->pixel_layout_valid = true;
    r->pixel_layout = (de_view_frame_info){.pixel_art = true,
                                           .pixel = {.internal_width = 480, .internal_height = 270},
                                           .viewport_px = {10, 20, 2560, 1440},
                                           .content_px = {80, 45, 2400, 1350}};
    de_vec2 point = de_ui__screen_pointer(f->ui, (de_vec2){10 + 80 + 5 * 120, 20 + 45 + 5 * 50});
    EXPECT_FLOAT_EQ(point.x, 120, 0);
    EXPECT_FLOAT_EQ(point.y, 50, 0);
    f->ui->desc.pixel_art = false;
    point = de_ui__screen_pointer(f->ui, (de_vec2){123, 456});
    EXPECT_FLOAT_EQ(point.x, 123, 0);
    EXPECT_FLOAT_EQ(point.y, 456, 0);
}
TEST(ui_pixel, expansion_edges_snap_consistently) {
    de_vec4 rect = {.25f, .75f, 10.5f, 5.5f};
    de_ui__pixel_snap_rect(&rect);
    EXPECT_FLOAT_EQ(rect.x, 0, 0);
    EXPECT_FLOAT_EQ(rect.y, 1, 0);
    EXPECT_FLOAT_EQ(rect.z, 11, 0);
    EXPECT_FLOAT_EQ(rect.w, 5, 0);
}
#if DE_HAS_RENDER
#include "render/world/render_world.h"
#include "render/views_internal.h"
/* DENG-917: with fit_safe_area the pointer maps through the same rect the image is drawn in. */
TEST_F(ui_pixel, safe_area_pointer_mapping_uses_render_rect, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &f->device),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_view view = de_renderer_main_view(f->renderer);
    de_pixel_art_settings settings = {.internal_width = 480,
                                      .internal_height = 270,
                                      .integer_scale_only = true,
                                      .fit_safe_area = true};
    de_view_set_pixel_art(f->renderer, view, &settings);
    /* Offscreen 1280 x 720; safe rect 62..1218 x 0..700: 2x, 960 x 540 at (160, 80). */
    de__views_test_safe_area(f->renderer, &(de_window_insets){62, 0, 62, 20});
    ASSERT_EQ(de_ui_create(
                  &(de_ui_desc){
                      .renderer = f->renderer, .view = view, .pixel_art = true, .max_nodes = 8},
                  &f->ui),
              DE_OK);
    ASSERT_TRUE(de_ui__pixel_prepare(f->ui));
    de_view_frame_info info;
    ASSERT_TRUE(de_view_layout_info(f->renderer, view, &info));
    struct de_ui_render *render = f->ui->render;
    const de_view_frame_info *built = &render->pixel_layout;
    EXPECT_MEMEQ(&built->content_px, &info.content_px, sizeof info.content_px);
    EXPECT_FLOAT_EQ(info.content_px.x, 160, 0);
    EXPECT_FLOAT_EQ(info.content_px.y, 80, 0);
    /* Corners and a middle point of the image map to internal pixels. */
    de_vec2 p = de_ui__screen_pointer(f->ui, (de_vec2){160, 80});
    EXPECT_FLOAT_EQ(p.x, 0, 0);
    EXPECT_FLOAT_EQ(p.y, 0, 0);
    p = de_ui__screen_pointer(f->ui, (de_vec2){160 + 2 * 240 + 1, 80 + 2 * 135 + 1});
    EXPECT_FLOAT_EQ(p.x, 240.5f, 0);
    EXPECT_FLOAT_EQ(p.y, 135.5f, 0);
    p = de_ui__screen_pointer(f->ui, (de_vec2){160 + 960, 80 + 540});
    EXPECT_FLOAT_EQ(p.x, 480, 0);
    EXPECT_FLOAT_EQ(p.y, 270, 0);
    /* The inset strip left of the image is outside the internal grid. */
    p = de_ui__screen_pointer(f->ui, (de_vec2){30, 300});
    EXPECT_TRUE(p.x < 0);
    /* New insets: the next prepare follows the new rect. */
    de__views_test_safe_area(f->renderer, &(de_window_insets){0});
    ASSERT_TRUE(de_ui__pixel_prepare(f->ui));
    p = de_ui__screen_pointer(f->ui, (de_vec2){160, 90});
    EXPECT_FLOAT_EQ(p.x, 0, 0); /* 2x at (160, 90) with zero insets */
    EXPECT_FLOAT_EQ(p.y, 0, 0);
    de__views_test_safe_area(f->renderer, NULL);
}
TEST_F(ui_pixel, advisory_resize_mismatch_skips_packet_until_matching_extract, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &f->device),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_view view = de_renderer_main_view(f->renderer);
    de_pixel_art_settings settings = {
        .internal_width = 480, .internal_height = 270, .integer_scale_only = true};
    de_view_set_pixel_art(f->renderer, view, &settings);
    ASSERT_EQ(de_ui_create(
                  &(de_ui_desc){
                      .renderer = f->renderer, .view = view, .pixel_art = true, .max_nodes = 32},
                  &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_entity root = ui_node(f, (de_entity){0});
    DeUiStyle *style = de_entity_add(f->world, root, f->ui->ids.style);
    *style = (DeUiStyle){.background = {1, 1, 1, 1}, .opacity = 1};
    de_component camera_type = de_component_find(f->world, "DeCamera");
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, camera_type) = (DeCamera){
        .view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 270, .near_z = .1f};
    ui_frame(f);
    EXPECT_EQ(f->ui->width, 480u);
    EXPECT_EQ(f->ui->height, 270u);
    settings.internal_width = 320;
    settings.internal_height = 180;
    de_view_set_pixel_art(f->renderer, view, &settings);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = f->ui->render;
    EXPECT_EQ(r->published, UINT32_MAX); /* Never submit old-grid quads with new-grid view data. */
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    de_gpu_wait_idle(f->device);
    ui_frame(f);
    EXPECT_EQ(f->ui->width, 320u);
    EXPECT_EQ(f->ui->height, 180u);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    ASSERT_TRUE(r->published != UINT32_MAX);
    EXPECT_EQ(r->snapshots[r->published].camera.pixel.internal_width, 320u);
    EXPECT_TRUE(r->snapshots[r->published].camera_valid);
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    de_gpu_wait_idle(f->device);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
}
#endif
