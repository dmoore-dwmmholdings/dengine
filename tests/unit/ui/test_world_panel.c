#include "ui_test_util.h"
#include "ui/world/world_internal.h"
#include "ui/render/draw_list.h"
#include "ui/widgets/widgets_internal.h"
#include "render/upscale/upscaler.h"
#include <stdio.h>
static de_entity panel_root(ui_fx *f) {
    de_entity root = ui_node(f, (de_entity){0});
    de_component panel = de_component_find(f->world, "DeUiWorldPanel");
    ASSERT_TRUE(panel.id);
    *(DeUiWorldPanel *)de_entity_add(f->world, root, panel) =
        (DeUiWorldPanel){.size_m = {2, 1}, .pixels_per_meter = 100, .depth_test = true};
    return root;
}
TEST_F(ui_world, per_root_panel_pixels_preserve_screen_root, ui_fx) {
    de_entity screen = ui_node(f, (de_entity){0});
    de_entity root = panel_root(f), child = ui_node(f, root);
    DeUiNode *node = ui_node_edit(f, child);
    node->width = (de_ui_len){DE_UI_PERCENT, 100};
    node->height = (de_ui_len){DE_UI_PERCENT, 100};
    ui_frame(f);
    expect_rect(ui_rect(f, root), 0, 0, 200, 100);
    expect_rect(ui_rect(f, child), 0, 0, 200, 100);
    expect_rect(ui_rect(f, screen), 0, 0, 400, 100);
    EXPECT_EQ(f->ui->width, 400u);
    EXPECT_EQ(f->ui->height, 100u);
    de_component panel = de_component_find(f->world, "DeUiWorldPanel");
    ((DeUiWorldPanel *)de_entity_get(f->world, root, panel))->size_m.x = 3;
    ui_frame(f);
    expect_rect(ui_rect(f, root), 0, 0, 300, 100);
    expect_rect(ui_rect(f, screen), 0, 0, 400, 100);
}
TEST_F(ui_world, popups_use_panel_extent_scale_and_ignore_screen_safe_insets, ui_fx) {
    de_ui_set_viewport(f->ui, 400, 200,
                       (de_window_insets){.left = 10, .top = 20, .right = 30, .bottom = 40});
    de_entity roots[] = {panel_root(f), ui_node(f, DE_ENTITY_NULL)};
    de_entity popups[2], children[2];
    for (u32 i = 0; i < 2; ++i) {
        de_entity anchor = ui_node(f, roots[i]);
        *(DeUiAnchor *)de_entity_add(f->world, anchor, f->ui->ids.anchor) =
            (DeUiAnchor){.offset_min = {180, 80}, .offset_max = {190, 90}};
        /* A nested popup still belongs to the containing root's coordinate space. */
        de_entity container = ui_node(f, roots[i]);
        popups[i] = ui_node(f, container);
        DeUiNode *node = ui_node_edit(f, popups[i]);
        node->width = (de_ui_len){DE_UI_PX, 60};
        node->height = (de_ui_len){DE_UI_PX, 40};
        node->safe_area = true;
        *(DeUiPopup *)de_entity_add(f->world, popups[i], f->ui->ids.popup) =
            (DeUiPopup){.anchor = anchor, .placement = DE_UI_POPUP_BOTTOM};
        children[i] = ui_node(f, popups[i]);
        node = ui_node_edit(f, children[i]);
        node->width = (de_ui_len){DE_UI_PX, 10};
        node->height = (de_ui_len){DE_UI_PX, 5};
    }
    ui_frame(f);
    expect_rect(ui_rect(f, popups[0]), 140, 60, 60, 40);
    expect_rect(ui_rect(f, children[0]), 140, 60, 10, 5);
    expect_rect(ui_rect(f, popups[1]), 250, 80, 120, 80);
    expect_rect(ui_rect(f, children[1]), 250, 80, 20, 10);
    EXPECT_FLOAT_EQ(f->ui->scale, 2, 0);
    /* Resize only the panel. Screen placement and scale must remain unchanged. */
    DeUiWorldPanel *panel =
        de_entity_get(f->world, roots[0], de_component_find(f->world, "DeUiWorldPanel"));
    panel->size_m = (de_vec2){1, .5f};
    ui_frame(f);
    expect_rect(ui_rect(f, popups[0]), 40, 10, 60, 40);
    expect_rect(ui_rect(f, children[0]), 40, 10, 10, 5);
    expect_rect(ui_rect(f, popups[1]), 250, 80, 120, 80);
    EXPECT_FLOAT_EQ(f->ui->scale, 2, 0);
}
TEST_F(ui_world, popup_percent_and_oversize_clamps_are_independent_between_panels, ui_fx) {
    de_ui_set_viewport(f->ui, 800, 300, (de_window_insets){.left = 25, .top = 15});
    de_entity first = panel_root(f), second = panel_root(f);
    DeUiWorldPanel *panel =
        de_entity_get(f->world, second, de_component_find(f->world, "DeUiWorldPanel"));
    panel->size_m = (de_vec2){1, .5f};
    de_entity roots[] = {first, second};
    for (u32 i = 0; i < 2; ++i) {
        de_entity popup = ui_node(f, roots[i]);
        DeUiNode *node = ui_node_edit(f, popup);
        node->width = (de_ui_len){DE_UI_PERCENT, 150};
        node->height = (de_ui_len){DE_UI_PERCENT, 125};
        de_entity_add(f->world, popup, f->ui->ids.popup);
        ui_frame(f);
        expect_rect(ui_rect(f, popup), 0, 0, i ? 100.f : 200.f, i ? 50.f : 100.f);
    }
    EXPECT_FLOAT_EQ(f->ui->scale, 3, 0);
}
TEST_F(ui_world, analytic_projected_button_center_hits_at_hundred_km, ui_fx) {
    de_entity root = panel_root(f), button = ui_node(f, root);
    de_entity_add(f->world, button, f->ui->widgets->button);
    ui_node_edit(f, button)->width = (de_ui_len){DE_UI_PERCENT, 100};
    ui_node_edit(f, button)->height = (de_ui_len){DE_UI_PERCENT, 100};
    ui_frame(f);
    de_view_frame_info camera = {.render_origin = {100000, 100000, 0},
                                 .viewport_px = {0, 0, 800, 400},
                                 .output_width = 800,
                                 .output_height = 400};
    camera.view_matrix = de_m4_look_at((de_vec3){0, 0, 5}, (de_vec3){0}, (de_vec3){0, 1, 0});
    camera.projection = de_m4_perspective_rz(1, 2, .1f);
    camera.view_projection = de_m4_mul(&camera.projection, &camera.view_matrix);
    de_dvec3 origin;
    de_vec3 direction;
    ASSERT_TRUE(de_ui__world_camera_ray(&camera, (de_vec2){400, 200}, &origin, &direction));
    DeGlobalTransform transform = de_transform_identity();
    transform.position = (de_dvec3){100000, 100000, 0};
    DeUiWorldPanel panel = {.size_m = {2, 1}, .pixels_per_meter = 100};
    de_vec2 point;
    f32 distance;
    ASSERT_TRUE(de_ui__world_intersect(&panel, &transform, origin, direction, &point, &distance));
    EXPECT_FLOAT_EQ(point.x, 100, .001f);
    EXPECT_FLOAT_EQ(point.y, 50, .001f);
    EXPECT_TRUE(distance > 0);
    EXPECT_EQ(de_ui__hit_test(f->ui, root, point).bits, button.bits);
    de_ui__pointer_route(f->ui, root, point, true, false, true);
    de_event_reader reader = de_event_reader_create(f->world, f->ui->event);
    de_ui__pointer_route(f->ui, root, point, false, true, false);
    const de_ui_event *event = NULL;
    bool clicked = false;
    while ((event = de_event_next(f->world, &reader)))
        clicked |= event->kind == DE_UI_EV_CLICK && event->target.bits == button.bits;
    EXPECT_TRUE(clicked);
}
/* DENG-1225: a screen-root capture (a dragged screen panel) stops the world reroute, even when the
 * pointer is over a world panel. */
TEST_F(ui_world, screen_capture_keeps_pointer_events_over_world_panel, ui_fx) {
    de_entity screen_button = ui_node(f, (de_entity){0});
    de_entity_add(f->world, screen_button, f->ui->widgets->button);
    ui_node_edit(f, screen_button)->width = (de_ui_len){DE_UI_PX, 20};
    ui_node_edit(f, screen_button)->height = (de_ui_len){DE_UI_PX, 20};
    de_entity root = panel_root(f), button = ui_node(f, root);
    de_entity_add(f->world, root, f->ui->hierarchy.transform);
    *(DeTransform *)de_entity_get(f->world, root, f->ui->hierarchy.transform) =
        de_transform_identity();
    de_entity_add(f->world, button, f->ui->widgets->button);
    ui_node_edit(f, button)->width = (de_ui_len){DE_UI_PERCENT, 100};
    ui_node_edit(f, button)->height = (de_ui_len){DE_UI_PERCENT, 100};
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = f->ui->render;
    ASSERT_TRUE(r);
    de_view_frame_info camera = {.render_origin = {0, 0, 0},
                                 .viewport_px = {0, 0, 800, 400},
                                 .output_width = 800,
                                 .output_height = 400};
    camera.view_matrix = de_m4_look_at((de_vec3){0, 0, 5}, (de_vec3){0}, (de_vec3){0, 1, 0});
    camera.projection = de_m4_perspective_rz(1, 2, .1f);
    camera.view_projection = de_m4_mul(&camera.projection, &camera.view_matrix);
    ASSERT_TRUE(de_ui__world_set_camera(f->ui, &camera));
    ASSERT_TRUE(r->build.root_count > 0);
    de_ui_pointer_state *pointer = &f->ui->widgets->pointer;
    const de_vec2 over_world = {400, 200}; /* the world panel's centre, off the screen root */
    /* A screen root is captured (a drag in progress): the world panel does not take the event. */
    pointer->captured = screen_button;
    pointer->root = (de_entity){0};
    EXPECT_FALSE(de_ui__world_pointer(f->ui, over_world, false, false, true));
    EXPECT_EQ(pointer->captured.bits, screen_button.bits);
    EXPECT_EQ(pointer->root.bits, 0ull);
    /* Without a capture the same pointer position reaches the world panel. */
    pointer->captured = (de_entity){0};
    EXPECT_TRUE(de_ui__world_pointer(f->ui, over_world, true, false, true));
    EXPECT_EQ(pointer->root.bits, root.bits);
}
TEST(ui_world, ray_mapping_rotated_scaled_and_rejection) {
    DeUiWorldPanel panel = {.size_m = {2, 1}, .pixels_per_meter = 100};
    DeGlobalTransform t = de_transform_identity();
    t.rotation = de_quat_axis_angle((de_vec3){0, 1, 0}, DE_PI * .5f);
    t.scale = (de_vec3){2, 3, 1};
    de_vec2 point;
    f32 distance;
    ASSERT_TRUE(de_ui__world_intersect(&panel, &t, (de_dvec3){10, 0, 0}, (de_vec3){-1, 0, 0},
                                       &point, &distance));
    EXPECT_FLOAT_EQ(point.x, 100, .001f);
    EXPECT_FLOAT_EQ(point.y, 50, .001f);
    EXPECT_FLOAT_EQ(distance, 10, .001f);
    EXPECT_FALSE(de_ui__world_intersect(&panel, &t, (de_dvec3){10, 0, 0}, (de_vec3){0, 1, 0},
                                        &point, &distance));
    EXPECT_FALSE(de_ui__world_intersect(&panel, &t, (de_dvec3){10, 0, 0}, (de_vec3){1, 0, 0},
                                        &point, &distance));
    t.scale.x = 0;
    EXPECT_FALSE(de_ui__world_intersect(&panel, &t, (de_dvec3){10, 0, 0}, (de_vec3){-1, 0, 0},
                                        &point, &distance));
}
TEST_F(ui_world, extract_pose_snapshot_survives_next_simulation, ui_fx) {
    de_entity root = panel_root(f);
    DeTransform *transform = de_entity_add(f->world, root, f->ui->hierarchy.transform);
    *transform = de_transform_identity();
    transform->position = (de_dvec3){100000, 100000, -3};
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = f->ui->render;
    u32 first = r->published;
    ASSERT_TRUE(r->snapshots[first].roots[0].transform_valid);
    EXPECT_FLOAT_EQ(r->snapshots[first].roots[0].transform.position.x, 100000, 0);
    transform = de_entity_get(f->world, root, f->ui->hierarchy.transform);
    transform->position.x = 100002;
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    EXPECT_TRUE(first != r->published);
    EXPECT_FLOAT_EQ(r->snapshots[first].roots[0].transform.position.x, 100000, 0);
    EXPECT_FLOAT_EQ(r->snapshots[r->published].roots[0].transform.position.x, 100002, 0);
}
/* DENG-1220: billboard panels. The pose helper is what the pointer and the picks use; the shader
 * applies the same rule (ui_world.slang, world_basis). */
static de_view_frame_info billboard_camera(de_vec3 eye) {
    de_view_frame_info camera = {.render_origin = {0, 0, 0},
                                 .viewport_px = {0, 0, 800, 400},
                                 .output_width = 800,
                                 .output_height = 400};
    camera.view_matrix = de_m4_look_at(eye, (de_vec3){0}, (de_vec3){0, 1, 0});
    camera.projection = de_m4_perspective_rz(1, 2, .1f);
    camera.view_projection = de_m4_mul(&camera.projection, &camera.view_matrix);
    return camera;
}
static void expect_vec3(de_vec3 v, f32 x, f32 y, f32 z) {
    EXPECT_FLOAT_EQ(v.x, x, .0001f);
    EXPECT_FLOAT_EQ(v.y, y, .0001f);
    EXPECT_FLOAT_EQ(v.z, z, .0001f);
}
TEST(ui_world, billboard_is_off_by_default_and_keeps_the_pose) {
    DeUiWorldPanel panel = {.size_m = {2, 1}, .pixels_per_meter = 100};
    DeGlobalTransform t = de_transform_identity();
    t.rotation = de_quat_axis_angle((de_vec3){0, 1, 0}, DE_PI * .5f);
    t.scale = (de_vec3){2, 3, 1};
    const de_view_frame_info camera = billboard_camera((de_vec3){3, 2, 5});
    EXPECT_EQ((u32)panel.billboard, (u32)DE_UI_BILLBOARD_NONE);
    DeGlobalTransform pose;
    de_ui__world_pose(&panel, &t, &camera, &pose);
    EXPECT_TRUE(memcmp(&pose, &t, sizeof t) == 0);
    panel.billboard = DE_UI_BILLBOARD_SPHERICAL;
    de_ui__world_pose(&panel, &t, NULL, &pose); /* no camera yet: authored pose */
    EXPECT_TRUE(memcmp(&pose, &t, sizeof t) == 0);
    panel.billboard = 9; /* out of range counts as none */
    de_ui__world_pose(&panel, &t, &camera, &pose);
    EXPECT_TRUE(memcmp(&pose, &t, sizeof t) == 0);
}
TEST(ui_world, spherical_billboard_is_parallel_to_the_view_plane) {
    DeUiWorldPanel panel = {.size_m = {2, 1},
                            .pixels_per_meter = 100,
                            .billboard = DE_UI_BILLBOARD_SPHERICAL};
    DeGlobalTransform t = de_transform_identity();
    t.position = (de_dvec3){0, 0, 0};
    t.rotation = de_quat_axis_angle((de_vec3){0, 1, 0}, DE_PI * .5f); /* edge-on to +Z */
    t.scale = (de_vec3){2, 3, 1};
    const de_view_frame_info camera = billboard_camera((de_vec3){3, 2, 5});
    DeGlobalTransform pose;
    de_ui__world_pose(&panel, &t, &camera, &pose);
    const f32 *m = camera.view_matrix.m;
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){1, 0, 0}), m[0], m[4], m[8]);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){0, 1, 0}), m[1], m[5], m[9]);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){0, 0, 1}), m[2], m[6], m[10]);
    expect_vec3(pose.scale, 2, 3, 1);
    EXPECT_FLOAT_EQ((f32)pose.position.x, 0, 0);
    /* The ray to the centre runs in the plane of the edge-on authored pose, so only the
     * billboarded pose is hit, in the middle. */
    const de_view_frame_info side = billboard_camera((de_vec3){0, 2, 5});
    de_ui__world_pose(&panel, &t, &side, &pose);
    de_dvec3 origin;
    de_vec3 direction;
    ASSERT_TRUE(de_ui__world_camera_ray(&side, (de_vec2){400, 200}, &origin, &direction));
    de_vec2 point;
    f32 distance;
    EXPECT_FALSE(de_ui__world_intersect(&panel, &t, origin, direction, &point, &distance));
    ASSERT_TRUE(de_ui__world_intersect(&panel, &pose, origin, direction, &point, &distance));
    EXPECT_FLOAT_EQ(point.x, 100, .01f);
    EXPECT_FLOAT_EQ(point.y, 50, .01f);
}
TEST(ui_world, axis_y_billboard_turns_about_the_panel_up_axis) {
    DeUiWorldPanel panel = {.size_m = {2, 1},
                            .pixels_per_meter = 100,
                            .billboard = DE_UI_BILLBOARD_AXIS_Y};
    DeGlobalTransform t = de_transform_identity();
    DeGlobalTransform pose;
    /* Identity: panel up stays +Y; the normal turns towards the camera in the XZ plane. */
    de_view_frame_info camera = billboard_camera((de_vec3){4, 2, 3});
    de_ui__world_pose(&panel, &t, &camera, &pose);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){0, 1, 0}), 0, 1, 0);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){0, 0, 1}), .8f, 0, .6f);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){1, 0, 0}), .6f, 0, -.8f);
    /* A tilted panel keeps its own up axis and faces the camera about it. */
    t.rotation = de_quat_axis_angle((de_vec3){1, 0, 0}, DE_PI * .5f); /* up becomes +Z */
    const de_vec3 up = de_quat_rotate(t.rotation, (de_vec3){0, 1, 0});
    de_ui__world_pose(&panel, &t, &camera, &pose);
    expect_vec3(de_quat_rotate(pose.rotation, (de_vec3){0, 1, 0}), up.x, up.y, up.z);
    const de_vec3 normal = de_quat_rotate(pose.rotation, (de_vec3){0, 0, 1});
    EXPECT_FLOAT_EQ(de_v3_dot(normal, up), 0, .0001f);
    EXPECT_TRUE(normal.x * 4 + normal.y * 2 > 0); /* faces the camera's side */
    /* The camera on the pivot axis has no facing direction: the authored pose stays. */
    camera = billboard_camera((de_vec3){0, 0, 5});
    t.rotation = de_quat_axis_angle((de_vec3){1, 0, 0}, -DE_PI * .5f); /* up becomes -Z... */
    de_ui__world_pose(&panel, &t, &camera, &pose);
    EXPECT_TRUE(memcmp(&pose, &t, sizeof t) == 0);
}
TEST_F(ui_world, billboard_pointer_and_pick_use_the_drawn_pose, ui_fx) {
    de_entity root = panel_root(f), button = ui_node(f, root);
    de_entity_add(f->world, root, f->ui->hierarchy.transform);
    DeTransform *transform = de_entity_get(f->world, root, f->ui->hierarchy.transform);
    *transform = de_transform_identity();
    transform->rotation = de_quat_axis_angle((de_vec3){0, 1, 0}, DE_PI * .5f); /* edge-on */
    de_entity_add(f->world, button, f->ui->widgets->button);
    ui_node_edit(f, button)->width = (de_ui_len){DE_UI_PERCENT, 100};
    ui_node_edit(f, button)->height = (de_ui_len){DE_UI_PERCENT, 100};
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    const de_view_frame_info camera = billboard_camera((de_vec3){0, 0, 5});
    ASSERT_TRUE(de_ui__world_set_camera(f->ui, &camera));
    struct de_ui_render *r = f->ui->render;
    ASSERT_TRUE(r && r->build.root_count > 0);
    de_ui_pointer_state *pointer = &f->ui->widgets->pointer;
    const de_vec2 centre = {400, 200};
    de_ui_panel_pick pick;
    de_ui_pick_hit hits[4];
    u32 count = 0;
    /* Off: the edge-on panel cannot be hit. */
    EXPECT_FALSE(de_ui__world_pointer(f->ui, centre, true, false, true));
    EXPECT_EQ(pointer->root.bits, 0ull);
    ASSERT_EQ(de_ui_pick_ray(f->ui, (de_dvec3){0, 0, 5}, (de_vec3){0, 0, -1}, &pick, hits, 4,
                             &count),
              DE_OK);
    EXPECT_EQ(pick.panel.bits, 0ull);
    /* On: both the pointer and the editor pick find it in the camera-facing pose. */
    DeUiWorldPanel *panel =
        de_entity_get(f->world, root, de_component_find(f->world, "DeUiWorldPanel"));
    panel->billboard = DE_UI_BILLBOARD_SPHERICAL;
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    ASSERT_TRUE(de_ui__world_set_camera(f->ui, &camera));
    EXPECT_TRUE(de_ui__world_pointer(f->ui, centre, true, false, true));
    EXPECT_EQ(pointer->root.bits, root.bits);
    ASSERT_EQ(de_ui_pick_ray(f->ui, (de_dvec3){0, 0, 5}, (de_vec3){0, 0, -1}, &pick, hits, 4,
                             &count),
              DE_OK);
    EXPECT_EQ(pick.panel.bits, root.bits);
    EXPECT_FLOAT_EQ(pick.pixel.x, 100, .01f);
    EXPECT_FLOAT_EQ(pick.pixel.y, 50, .01f);
    /* The corner mapping agrees: the corners are in the camera-facing plane (z = 0 here). */
    de_dvec3 corners[4];
    ASSERT_EQ(de_ui_node_world_corners(f->ui, button, corners, NULL), DE_OK);
    for (u32 i = 0; i < 4; ++i)
        EXPECT_FLOAT_EQ((f32)corners[i].z, 0, .0001f);
    EXPECT_FLOAT_EQ((f32)(corners[1].x - corners[0].x), 2, .0001f);
}
/* DENG-1272: when max_nodes is full a new node gets no record. It is not laid out and a world
 * panel among them is not drawn (Playfoil's 7-seat table filled 1200 nodes before its plates).
 * The layout stats count the dropped nodes, so the loss is visible. */
TEST_F(ui_world, nodes_past_max_nodes_are_counted_as_dropped, ui_fx) {
    const u32 capacity = f->ui->capacity;
    for (u32 i = 0; i < capacity - 4; ++i)
        (void)ui_node(f, (de_entity){0});
    ui_frame(f);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).dropped_nodes, 0u);
    de_entity plates[8];
    for (u32 i = 0; i < 8; ++i)
        plates[i] = panel_root(f);
    ui_frame(f);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).dropped_nodes, 4u);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).total_nodes, capacity);
    /* Freeing room lets the dropped panels in on the next pass. */
    for (u32 i = 0; i < 4; ++i)
        de_entity_despawn(f->world, plates[i]);
    ui_frame(f);
    ui_frame(f);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).dropped_nodes, 0u);
}
#if DE_HAS_GPU_METAL
#include "render/world/render_world.h"
#include <stdlib.h>
#include <math.h>
static const u8 *world_native_capture_size(ui_fx *f, de_gpu_texture target, de_gpu_buffer buffer,
                                           u32 width, u32 height);
static const u8 *world_native_capture(ui_fx *f, de_gpu_texture target, de_gpu_buffer buffer) {
    return world_native_capture_size(f, target, buffer, 512, 512);
}
static const u8 *world_native_capture_size(ui_fx *f, de_gpu_texture target, de_gpu_buffer buffer,
                                           u32 width, u32 height) {
    (void)height;
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    de_gpu_wait_idle(f->device);
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->device, DE_QUEUE_GRAPHICS, "world UI native readback");
    de_gpu_barrier barrier = {
        .texture = target, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, buffer, 0, width * 4, target, 0, 0);
    barrier.before = DE_ACCESS_COPY_SRC;
    barrier.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->device, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->device);
    return de_gpu_buffer_map(f->device, buffer);
}
TEST_F(ui_world, native_actual_panel_consumer_and_large_origin_readback, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .debug_layer = true,
                                                   .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal device unavailable");
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = 512,
                                          .height = 512,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "world-ui-unit"});
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = 512,
                                         .max_nodes = 32},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_entity root = panel_root(f);
    DeUiStyle *style = de_entity_add(f->world, root, f->ui->ids.style);
    *style = (DeUiStyle){.background = {0, 1, 0, 1}, .opacity = 1};
    DeTransform transform = de_transform_identity();
    transform.position.z = -3;
    *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) = transform;
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    de_component camera_type = de_component_find(f->world, "DeCamera");
    *(DeCamera *)de_entity_add(f->world, camera, camera_type) = (DeCamera){
        .view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = 512 * 512 * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    (void)world_native_capture(f, target, buffer);
    /* Compare the same first jitter phase on either side of the large-origin camera cut.
     * AUTO stays active; different Halton phases would change silhouette sample positions. */
    de__upscalers_forget(f->renderer, view);
    const u8 *pixels = world_native_capture(f, target, buffer);
    const u8 *center = pixels + ((size_t)256 * 512 + 256) * 4;
    printf("World UI native center RGB %u %u %u\n", center[0], center[1], center[2]);
    ASSERT_TRUE(center[1] > 100 && center[0] < 20 && center[2] < 20);
    ASSERT_TRUE(de_ui_get_render_stats(f->ui).draw_calls > 0);
    u8 *original = malloc(512 * 512 * 4);
    ASSERT_TRUE(original);
    memcpy(original, pixels, 512 * 512 * 4);
    DeTransform *pose = de_entity_get(f->world, root, f->ui->hierarchy.transform);
    pose->position.x = pose->position.y = 100000;
    pose = de_entity_get(f->world, camera, f->ui->hierarchy.transform);
    pose->position.x = pose->position.y = 100000;
    pixels = world_native_capture(f, target, buffer);
    u32 changed = 0;
    for (u32 i = 0; i < 512 * 512 * 4; ++i)
        changed += abs((int)pixels[i] - (int)original[i]) > 1;
    printf("World UI100km differing codes>1: %u\n", changed);
    EXPECT_EQ(changed, 0u);
    free(original);
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
}
/* DENG-1318: a de_ui world panel in the forward path (MSAA 4x, scale 1, no upscaler): two identical
 * static frames are byte-identical, the edge band stays about one pixel and the ink follows
 * cos(pitch) for a camera pitch of 0, 30 and 60 degrees. Analytic checks, no goldens. */
static u8 *forward_panel_frames(ui_fx *f, de_gpu_texture target, de_gpu_buffer buffer, u32 w,
                                u32 h, u8 **second) {
    for (u32 i = 0; i < 4; ++i)
        (void)world_native_capture_size(f, target, buffer, w, h);
    u8 *a = malloc((size_t)w * h * 4), *b = malloc((size_t)w * h * 4);
    *second = b;
    if (!a || !b)
        return NULL;
    memcpy(a, world_native_capture_size(f, target, buffer, w, h), (size_t)w * h * 4);
    memcpy(b, world_native_capture_size(f, target, buffer, w, h), (size_t)w * h * 4);
    return a;
}
TEST_F(ui_world, native_forward_panel_is_sharp_static_and_pitch_stable, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .debug_layer = true,
                                                   .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal device unavailable");
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device,
                                                     .types = f->types,
                                                     .msaa_samples = 4},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset_simple();
    settings.render_path = DE_RENDER_PATH_FORWARD;
    de_renderer_set_settings(f->renderer, &settings);
    const u32 w = 1280, h = 800;
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = w,
                                          .height = h,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view = de_view_create(f->renderer,
                                  &(de_view_desc){.target = target, .name = "world-ui-forward"});
    de_view_set_settings(f->renderer, view, &settings);
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = 800,
                                         .max_nodes = 32},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_entity root = panel_root(f);
    *(DeUiStyle *)de_entity_add(f->world, root, f->ui->ids.style) =
        (DeUiStyle){.background = {0, 1, 0, 1}, .opacity = 1};
    *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) =
        de_transform_identity();
    de_entity camera = de_entity_spawn(f->world);
    de_entity_add(f->world, camera, f->ui->hierarchy.transform);
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = (u64)w * h * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    const f32 pitches[] = {0, DE_PI / 6, DE_PI / 3};
    double base = 0;
    for (u32 i = 0; i < 3; ++i) {
        DeTransform *pose = de_entity_get(f->world, camera, f->ui->hierarchy.transform);
        *pose = de_transform_identity();
        pose->position = (de_dvec3){0, 3.0 * sin(pitches[i]), 3.0 * cos(pitches[i])};
        pose->rotation = de_quat_axis_angle((de_vec3){1, 0, 0}, -pitches[i]);
        u8 *b = NULL;
        u8 *a = forward_panel_frames(f, target, buffer, w, h, &b);
        ASSERT_TRUE(a && b);
        u32 lo = 255, hi = 0, max_diff = 0, ink_pixels = 0, edge_pixels = 0;
        for (u32 k = 0; k < w * h; ++k) {
            u32 g = a[k * 4 + 1];
            lo = g < lo ? g : lo;
            hi = g > hi ? g : hi;
        }
        double ink = 0;
        ASSERT_TRUE(hi > lo + 32);
        for (u32 k = 0; k < w * h * 4; ++k)
            max_diff = (u32)abs((int)a[k] - (int)b[k]) > max_diff ? (u32)abs((int)a[k] - (int)b[k])
                                                                   : max_diff;
        for (u32 k = 0; k < w * h; ++k) {
            double c = ((double)a[k * 4 + 1] - lo) / (hi - lo);
            ink += c;
            ink_pixels += c > .1;
            edge_pixels += c > .1 && c < .9;
        }
        if (i == 0)
            base = ink;
        printf("forward panel pitch %.0f: ink %.1f ratio %.3f edge %u/%u diff %u\n",
               pitches[i] * 180 / DE_PI, ink, base > 0 ? ink / base : 0, edge_pixels, ink_pixels,
               max_diff);
        EXPECT_EQ(max_diff, 0u);
        ASSERT_TRUE(base > 1000.0);
        EXPECT_FLOAT_EQ((f32)(ink / base), cosf(pitches[i]), .12f);
        EXPECT_TRUE((double)edge_pixels / ink_pixels < .1);
        free(a);
        free(b);
    }
    de_gpu_buffer_destroy(f->device, buffer);
    de_view_destroy(f->renderer, view);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
}
/* DENG-1219: adjacent world panels share one render pass per depth mode. Eight overlapping,
 * translucent panels (six depth-tested, two overlays) must read back byte-identical with the
 * batched passes and with one pass per panel. */
static u32 world_panel_passes(ui_fx *f) {
    const de_render_stats *st = de_renderer_stats(f->renderer);
    u32 n = 0;
    for (u32 i = 0; st && i < st->pass_count; ++i)
        n += st->pass_names[i] && strcmp(st->pass_names[i], "UI.WorldPanel") == 0;
    return n;
}
TEST_F(ui_world, native_batched_panels_match_one_pass_per_panel, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .debug_layer = true,
                                                   .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal device unavailable");
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = 512,
                                          .height = 512,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "world-ui-batch"});
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = 512,
                                         .max_nodes = 64},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_component panel_type = de_component_find(f->world, "DeUiWorldPanel");
    for (u32 i = 0; i < 8; ++i) {
        de_entity root = panel_root(f);
        DeUiWorldPanel *panel = de_entity_get(f->world, root, panel_type);
        panel->size_m = (de_vec2){1.2f, 0.8f};
        panel->depth_test = i < 6;
        DeUiStyle *style = de_entity_add(f->world, root, f->ui->ids.style);
        *style = (DeUiStyle){.background = {(f32)(i & 1), (f32)((i >> 1) & 1),
                                            (f32)((i >> 2) & 1) * 0.8f + 0.2f, 0.45f},
                             .opacity = 1};
        DeTransform transform = de_transform_identity();
        transform.position = (de_dvec3){-0.45 + 0.13 * i, 0.3 - 0.09 * i, -3.0 - 0.1 * i};
        *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) = transform;
    }
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2,
                   .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = 512 * 512 * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    u8 *batched = malloc(512 * 512 * 4);
    ASSERT_TRUE(batched);
    u32 passes[2] = {0, 0}, draws[2] = {0, 0};
    for (u32 mode = 0; mode < 2; ++mode) {
        ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, mode == 1));
        (void)world_native_capture(f, target, buffer);
        /* The same first jitter phase in both modes (see the large-origin test above). */
        de__upscalers_forget(f->renderer, view);
        const u8 *pixels = world_native_capture(f, target, buffer);
        passes[mode] = world_panel_passes(f);
        draws[mode] = de_ui_get_render_stats(f->ui).draw_calls;
        if (mode == 0)
            memcpy(batched, pixels, 512 * 512 * 4);
        else
            EXPECT_EQ(memcmp(batched, pixels, 512 * 512 * 4), 0);
    }
    printf("World UI batch: passes batched %u unbatched %u, draws %u %u\n", passes[0], passes[1],
           draws[0], draws[1]);
    EXPECT_EQ(draws[0], 8u);
    EXPECT_EQ(draws[1], 8u);
    if (passes[1]) {
        EXPECT_EQ(passes[0], 2u);
        EXPECT_EQ(passes[1], 8u);
    }
    const u8 *center = batched + ((size_t)256 * 512 + 256) * 4;
    ASSERT_TRUE(center[0] + center[1] + center[2] > 30);
    free(batched);
    ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, false));
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
}
/* DENG-1272: world panels past the sixth were dropped without a log line. With one pass per
 * panel, 8 and then 16 panels record 8 and 16 passes, and the draw count follows. */
TEST_F(ui_world, native_many_panels_record_one_pass_each, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .debug_layer = true,
                                                   .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal device unavailable");
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = 512,
                                          .height = 512,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "world-ui-many"});
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = 512,
                                         .max_nodes = 64},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_component panel_type = de_component_find(f->world, "DeUiWorldPanel");
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2,
                   .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = 512 * 512 * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, true));
    u32 made = 0;
    for (u32 count = 8; count <= 16; count *= 2) {
        for (; made < count; ++made) {
            de_entity root = panel_root(f);
            DeUiWorldPanel *panel = de_entity_get(f->world, root, panel_type);
            panel->size_m = (de_vec2){0.3f, 0.2f};
            panel->depth_test = true;
            DeUiStyle *style = de_entity_add(f->world, root, f->ui->ids.style);
            *style = (DeUiStyle){.background = {0.9f, 0.4f, 0.2f, 0.5f}, .opacity = 1};
            DeTransform transform = de_transform_identity();
            transform.position = (de_dvec3){-0.8 + 0.1 * made, 0.1 * (made & 3), -3.0};
            *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) = transform;
        }
        (void)world_native_capture(f, target, buffer);
        (void)world_native_capture(f, target, buffer);
        const u32 passes = world_panel_passes(f);
        printf("World UI many panels: %u panels, %u passes, %u draws\n", count, passes,
               de_ui_get_render_stats(f->ui).draw_calls);
        EXPECT_EQ(passes, count);
        EXPECT_EQ(de_ui_get_render_stats(f->ui).draw_calls, count);
    }
    ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, false));
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
}
/* DENG-1272: the Playfoil table's plates. HUD_MAX roots built once, hidden, each a clipped ROW
 * with padding, a border, a text child and a world panel with a transform; every frame the
 * active ones get a new size, density, billboard and depth mode, and the rest stay hidden.
 * Screen-space roots share the UI. Every active plate must record a draw. */
static void plate_apply(ui_fx *f, de_entity root, u32 i, u32 frame) {
    de_component panel_type = de_component_find(f->world, "DeUiWorldPanel");
    const bool hangs = (i & 1) != 0;
    const f32 ppm = 48.f + (f32)((i + frame) % 3) * 16.f;
    const f32 pw = 90.f + (f32)((i * 7 + frame) % 5) * 12.f, ph = 28.f + (f32)(i % 2) * 14.f;
    DeUiWorldPanel *wp = de_entity_get(f->world, root, panel_type);
    wp->billboard = hangs ? DE_UI_BILLBOARD_SPHERICAL : DE_UI_BILLBOARD_NONE;
    wp->pixels_per_meter = ppm;
    wp->size_m = (de_vec2){pw / ppm, ph / ppm};
    wp->depth_test = !hangs;
    DeUiNode *n = ui_node_edit(f, root);
    n->width = (de_ui_len){DE_UI_PX, pw};
    n->height = (de_ui_len){DE_UI_PX, ph};
    n->display = DE_UI_FLEX;
    DeTransform *tr = de_entity_get(f->world, root, f->ui->hierarchy.transform);
    tr->position = (de_dvec3){-1.2 + 0.15 * (f64)i, -0.9 + 0.1 * (f64)i, -3.0};
    tr->scale = (de_vec3){1, 1, 1};
}
TEST_F(ui_world, native_plate_panels_all_draw, ui_fx) {
    de_ui_destroy(f->ui);
    f->ui = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_METAL,
                                                   .debug_layer = true,
                                                   .pipeline_cache_dir = ""},
                             &f->device) != DE_OK)
        SKIP("Metal device unavailable");
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device, .types = f->types},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->renderer, &settings);
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = 512,
                                          .height = 512,
                                          .format = DE_FMT_RGBA8_UNORM,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    de_view view =
        de_view_create(f->renderer, &(de_view_desc){.target = target, .name = "world-ui-plates"});
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->renderer,
                                         .view = view,
                                         .reference_height = 512,
                                         .max_nodes = 1200},
                           &f->ui),
              DE_OK);
    de_ui_attach(f->ui, f->world);
    de_component panel_type = de_component_find(f->world, "DeUiWorldPanel");
    /* Screen-space roots: a title bar and a floating panel. */
    for (u32 i = 0; i < 4; ++i) {
        de_entity screen = ui_node(f, (de_entity){0});
        DeUiNode *n = ui_node_edit(f, screen);
        n->width = (de_ui_len){DE_UI_PX, 120};
        n->height = (de_ui_len){DE_UI_PX, 24};
        *(DeUiStyle *)de_entity_add(f->world, screen, f->ui->ids.style) =
            (DeUiStyle){.background = {.1f, .1f, .1f, .8f}, .opacity = 1};
    }
    enum { PLATES = 17 };
    de_entity plates[PLATES];
    for (u32 i = 0; i < PLATES; ++i) {
        de_entity root = plates[i] = ui_node(f, (de_entity){0});
        DeUiNode *n = ui_node_edit(f, root);
        n->direction = DE_UI_ROW;
        n->width = (de_ui_len){DE_UI_PX, 64};
        n->height = (de_ui_len){DE_UI_PX, 28};
        n->shrink = 0;
        n->clip = true;
        n->padding[0] = n->padding[2] = (de_ui_len){DE_UI_PX, 5};
        n->padding[1] = n->padding[3] = (de_ui_len){DE_UI_PX, 10};
        *(DeUiStyle *)de_entity_add(f->world, root, f->ui->ids.style) =
            (DeUiStyle){.background = {.9f, .85f, .7f, 1},
                        .border_color = {.7f, .5f, .2f, 1},
                        .border_width = 1,
                        .corner_radius = 4,
                        .opacity = 1};
        de_entity text = ui_node(f, root);
        DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
        *label = (DeUiText){.literal = {"Seat", 4}};
        label->style.size_px = 15;
        *(DeUiWorldPanel *)de_entity_add(f->world, root, panel_type) = (DeUiWorldPanel){
            .size_m = {1.f, .2f},
            .pixels_per_meter = 64.f,
            .depth_test = true,
            .billboard = DE_UI_BILLBOARD_SPHERICAL};
        *(DeTransform *)de_entity_add(f->world, root, f->ui->hierarchy.transform) =
            de_transform_identity();
        ui_node_edit(f, root)->display = DE_UI_NONE;
    }
    de_entity camera = de_entity_spawn(f->world);
    *(DeTransform *)de_entity_add(f->world, camera, f->ui->hierarchy.transform) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(f->world, camera, de_component_find(f->world, "DeCamera")) =
        (DeCamera){.view = view, .projection = DE_PROJ_PERSPECTIVE, .fov_y = 1.0f, .near_z = .1f};
    de_gpu_buffer buffer =
        de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = 512 * 512 * 4,
                                                              .usage = DE_USAGE_COPY_DST,
                                                              .memory = DE_MEM_READBACK});
    static const u32 counts[] = {4, 6, 7, 8, 12, 17};
    for (u32 mode = 0; mode < 2; ++mode) {
        ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, mode == 1));
        for (u32 c = 0; c < sizeof counts / sizeof *counts; ++c) {
            const u32 active = counts[c];
            u32 passes = 0, draws = 0;
            for (u32 frame = 0; frame < 4; ++frame) {
                for (u32 i = 0; i < PLATES; ++i) {
                    if (i < active)
                        plate_apply(f, plates[i], i, frame);
                    else
                        ui_node_edit(f, plates[i])->display = DE_UI_NONE;
                }
                (void)world_native_capture(f, target, buffer);
                passes = world_panel_passes(f);
                draws = de_ui_get_render_stats(f->ui).draw_calls;
            }
            printf("World UI plates: %s, %u active, %u passes, %u draws\n",
                   mode ? "unbatched" : "batched", active, passes, draws);
            EXPECT_TRUE(passes > 0);
            EXPECT_EQ(de_ui_get_layout_stats(f->ui).dropped_nodes, 0u);
            EXPECT_EQ(draws, active + 1); /* and the screen-space UI pass */
            if (mode)
                EXPECT_EQ(passes, active);
        }
    }
    ASSERT_TRUE(de_ui__world_set_unbatched(f->ui, false));
    de_gpu_buffer_destroy(f->device, buffer);
    de_gpu_texture_destroy(f->device, target);
}
#endif
