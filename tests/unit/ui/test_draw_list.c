#include "ui_test_util.h"
#include "ui/render/draw_list.h"
#include "ui/binding/binding_internal.h"
#include "asset/hot_reload_internal.h"
#include "gpu/gpu_backend.h"
#include "render/loaders/render_assets.h"
#include "de_alloc_guard.h"
#include "render_device.h"
#include <stdio.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
static DeUiStyle *style(ui_fx *f, de_entity entity, de_vec4 color, f32 opacity) {
    DeUiStyle *s = de_entity_add(f->world, entity, f->ui->ids.style);
    *s = (DeUiStyle){.background = color, .opacity = opacity, .text_color = {1, 1, 1, 1}};
    return s;
}
static void dimensions(ui_fx *f, de_entity e, f32 w, f32 h) {
    DeUiNode *n = ui_node_edit(f, e);
    n->width = (de_ui_len){DE_UI_PX, w};
    n->height = (de_ui_len){DE_UI_PX, h};
    n->shrink = 0;
}
static struct de_ui_render *render(ui_fx *f) {
    return f->ui->render;
}
TEST_F(ui_draw, command_generation_opacity_sort_popup, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){.1f, .1f, .1f, 1}, .5f);
    de_entity a = ui_node(f, root), b = ui_node(f, root), popup = ui_node(f, root);
    dimensions(f, a, 20, 20);
    dimensions(f, b, 20, 20);
    dimensions(f, popup, 20, 20);
    style(f, a, (de_vec4){1, 0, 0, 1}, .5f);
    style(f, b, (de_vec4){0, 1, 0, 1}, 1);
    style(f, popup, (de_vec4){0, 0, 1, 1}, 1);
    ui_node_edit(f, a)->z_order = 10;
    ui_node_edit(f, b)->z_order = -1;
    ui_node_edit(f, popup)->z_order = -100;
    DeUiPopup *p = de_entity_add(f->world, popup, f->ui->ids.popup);
    *p = (DeUiPopup){.anchor = a, .placement = DE_UI_POPUP_OVERLAY};
    ui_frame(f);
    struct de_ui_render *r = render(f);
    ASSERT_EQ(r->build.count, 4u);
    EXPECT_FLOAT_EQ(r->build.commands[0].gpu.color.y, 1, 0); /* child z=-1 precedes root z=0 */
    EXPECT_FLOAT_EQ(r->build.commands[2].gpu.color.x, 1, 0);
    EXPECT_FLOAT_EQ(r->build.commands[2].gpu.color.w, .25f, 0);
    EXPECT_FLOAT_EQ(r->build.commands[3].gpu.color.z, 1, 0); /* popup wins despite low z */
}
/* DENG-960: DeUiGradient emits one gradient quad over the padding box, after the style quad, with
 * sRGB-encoded straight corners whose alpha carries the node opacity. */
TEST_F(ui_draw, gradient_component_fills_padding_box_with_encoded_corners, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    DeUiStyle *s = style(f, root, (de_vec4){.2f, .2f, .2f, 1}, .5f);
    s->border_width = 2;
    s->border_color = (de_vec4){1, 1, 1, 1};
    s->corner_radius = 6;
    de_component id = de_component_find(f->world, "DeUiGradient");
    ASSERT_TRUE(id.id);
    DeUiGradient *g = de_entity_add(f->world, root, id);
    ASSERT_TRUE(g);
    *g = (DeUiGradient){0xFF0000FFu, 0x00FF0080u, 0x0000FFFFu, 0xFFFFFF00u};
    ui_frame(f);
    struct de_ui_render *r = render(f);
    ASSERT_EQ(r->build.count, 2u);
    const de_ui_gpu_quad *box = &r->build.commands[0].gpu, *q = &r->build.commands[1].gpu;
    EXPECT_EQ(box->flags & DE_UI_QUAD_FLAG_GRADIENT, 0u);
    EXPECT_EQ(q->kind, (u32)DE_UI_QUAD_RECT);
    EXPECT_EQ(q->flags, DE_UI_QUAD_FLAG_GRADIENT);
    expect_rect(q->rect, box->rect.x + 2, box->rect.y + 2, box->rect.z - 4, box->rect.w - 4);
    EXPECT_FLOAT_EQ(q->params.x, 4, 1e-6f);
    EXPECT_FLOAT_EQ(q->params.y, 0, 0);
    EXPECT_FLOAT_EQ(q->color.x, 1, 0);
    EXPECT_FLOAT_EQ(q->color.w, .5f, 1e-6f);
    EXPECT_FLOAT_EQ(q->border.y, 1, 0);
    EXPECT_FLOAT_EQ(q->border.w, 128.f / 255.f * .5f, 1e-6f);
    EXPECT_FLOAT_EQ(q->outline.z, 1, 0);
    EXPECT_FLOAT_EQ(q->shadow.x, 1, 0);
    EXPECT_FLOAT_EQ(q->shadow.w, 0, 0);
    /* A border wider than half the node leaves no padding box: nothing to draw. */
    ((DeUiStyle *)de_entity_get(f->world, root, f->ui->ids.style))->border_width =
        box->rect.w * .5f + 1;
    ui_frame(f);
    EXPECT_EQ(render(f)->build.count, 1u);
}
TEST(ui_draw, emit_gradient_keeps_corners_and_tints_alpha) {
    const de_vec4 corners[4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, .5f}, {1, 1, 1, 0}};
    EXPECT_TRUE(de_ui__emit_gradient(NULL, (de_vec4){0, 0, 10, 10}, corners, 0));
    de_vec4 e = de_ui__color_encoded(0x336699CCu);
    EXPECT_FLOAT_EQ(e.x, 0x33 / 255.f, 1e-7f);
    EXPECT_FLOAT_EQ(e.y, 0x66 / 255.f, 1e-7f);
    EXPECT_FLOAT_EQ(e.z, 0x99 / 255.f, 1e-7f);
    EXPECT_FLOAT_EQ(e.w, 0xCC / 255.f, 1e-7f);
}
TEST(ui_draw, nine_slice_three_sizes_and_small_destination) {
    de_ui_gpu_quad quads[9];
    for (u32 width = 100; width <= 300; width += 100) {
        ASSERT_EQ(de_ui__nine_slice((de_vec4){10, 20, (f32)width, 80}, (de_vec4){0, 0, 1, 1},
                                    (de_vec4){8, 6, 8, 6}, 32, 24, 2, quads),
                  9u);
        expect_rect(quads[0].rect, 10, 20, 16, 12);
        expect_rect(quads[8].rect, (f32)width - 6, 88, 16, 12);
        EXPECT_FLOAT_EQ(quads[4].uv.x, .25f, 1e-6f);
        EXPECT_FLOAT_EQ(quads[4].uv.y, .25f, 1e-6f);
        EXPECT_FLOAT_EQ(quads[4].uv.z, .75f, 1e-6f);
        EXPECT_FLOAT_EQ(quads[4].uv.w, .75f, 1e-6f);
    }
    u32 count = de_ui__nine_slice((de_vec4){0, 0, 8, 6}, (de_vec4){0, 0, 1, 1},
                                  (de_vec4){8, 6, 8, 6}, 32, 24, 1, quads);
    for (u32 i = 0; i < count; ++i) {
        EXPECT_TRUE(quads[i].rect.x + quads[i].rect.z <= 8);
        EXPECT_TRUE(quads[i].rect.y + quads[i].rect.w <= 6);
    }
    EXPECT_EQ(de_ui__nine_slice((de_vec4){0, 0, 10, 10}, (de_vec4){0, 0, 1, 1},
                                (de_vec4){1, 1, 1, 1}, 0, 24, 1, quads),
              0u);
}
TEST_F(ui_draw, nested_clip_intersection, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), parent = ui_node(f, root),
              child = ui_node(f, parent);
    dimensions(f, parent, 100, 50);
    ui_node_edit(f, parent)->clip = true;
    dimensions(f, child, 200, 80);
    style(f, child, (de_vec4){1, 1, 1, 1}, 1);
    ui_frame(f);
    struct de_ui_render *r = render(f);
    ASSERT_EQ(r->build.count, 1u);
    expect_rect(r->build.commands[0].clip, 0, 0, 100, 50);
    expect_rect(de_ui__clip_intersect((de_vec4){0, 0, 10, 10}, (de_vec4){20, 20, 10, 10}), 20, 20,
                0, 0);
}
TEST_F(ui_draw, overflow_truncates_without_overwrite, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    for (u32 i = 0; i < 8; ++i) {
        de_entity e = ui_node(f, root);
        dimensions(f, e, 10, 10);
        style(f, e, (de_vec4){1, 1, 1, 1}, 1);
    }
    de_cvar max = render(f)->max_quads;
    ASSERT_EQ(de_cvar_set(max, "2"), DE_OK);
    ui_frame(f);
    EXPECT_EQ(render(f)->build.count, 2u);
    EXPECT_EQ(de_ui_get_render_stats(f->ui).truncated, 6u);
    ASSERT_EQ(de_cvar_set(max, "65536"), DE_OK);
}
TEST_F(ui_draw, extract_copy_preserves_previous_frame, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){1, 0, 0, 1}, 1);
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = render(f);
    u32 first = r->published;
    u64 token = r->snapshots[first].generation;
    style(f, root, (de_vec4){0, 1, 0, 1}, 1);
    ui_frame(f);
    EXPECT_FLOAT_EQ(r->snapshots[first].commands[0].gpu.color.x, 1, 0);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    EXPECT_TRUE(first != r->published);
    EXPECT_TRUE(token != r->snapshots[r->published].generation);
    EXPECT_FLOAT_EQ(r->snapshots[first].commands[0].gpu.color.x, 1, 0);
    EXPECT_FLOAT_EQ(r->snapshots[r->published].commands[0].gpu.color.y, 1, 0);
}
TEST_F(ui_draw, two_thousand_widgets_static_zero_alloc_build_extract, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    for (u32 i = 0; i < 2000; ++i) {
        de_entity e = ui_node(f, root);
        dimensions(f, e, 4, 4);
        style(f, e, (de_vec4){1, 1, 1, 1}, 1);
    }
    for (u32 i = 0; i < 8; ++i) {
        ui_frame(f);
        ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    }
    de_alloc_guard guard = {0};
    de_alloc_guard_begin(&guard);
    f64 total = 0;
    const u64 frame_start = de_time_now_ns();
    for (u32 i = 0; i < 1000; ++i) {
        ui_frame(f);
        ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
        total += de_ui_get_render_stats(f->ui).build_extract_ms;
    }
    const f64 whole_frame_mean_ms = (f64)(de_time_now_ns() - frame_start) / 1e9;
    de_alloc_guard_end(&guard);
    DE_ALLOC_GUARD_ASSERT_ZERO(&guard);
    printf("2000-widget build+Extract mean %.4fms, quads%u\n", total / 1000,
           de_ui_get_render_stats(f->ui).quads);
    printf("2000-widget whole UI frame+Extract mean %.4fms (1000 frames)\n", whole_frame_mean_ms);
    EXPECT_EQ(de_ui_get_render_stats(f->ui).quads, 2000u);
    /* DENG-911: the simulator shares the host CPU with the build and runs Debug: timed, not
     * budgeted. The zero-alloc assertion above stays on every platform. */
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
    (void)whole_frame_mean_ms;
#else
    EXPECT_TRUE(whole_frame_mean_ms <= 2.5);
    EXPECT_TRUE(total / 1000 <= .5);
#endif
}
/* DENG-1323: rounded clip chains reach the quads of descendants, not the clip node's own. */
static de_entity clip_panel(ui_fx *f, de_entity parent, f32 size, f32 radius, f32 pad) {
    de_entity e = ui_node(f, parent);
    dimensions(f, e, size, size);
    DeUiNode *n = ui_node_edit(f, e);
    n->clip = true;
    for (u32 i = 0; i < 4; ++i)
        n->padding[i] = (de_ui_len){DE_UI_PX, pad};
    DeUiStyle *s = style(f, e, (de_vec4){0, 0, 0, 0}, 1);
    s->corner_radius = radius;
    return e;
}
static const de_ui_gpu_quad *quad_chain(const struct de_ui_render *r, u32 command) {
    u32 slot = r->build.commands[command].gpu.flags >> DE_UI_QUAD_MASK_SHIFT;
    return slot ? &r->build.masks[slot - r->capacity] : NULL;
}
static u32 quad_masks(const struct de_ui_render *r, u32 command) {
    const de_ui_gpu_quad *chain = quad_chain(r, command);
    return chain ? chain->texture : 0;
}
TEST_F(ui_draw, rounded_clip_masks_children_only_and_skips_interior_quads, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    de_entity panel = clip_panel(f, root, 100, 20, 0);
    DeUiStyle *s = de_entity_get(f->world, panel, f->ui->ids.style);
    s->background = (de_vec4){.2f, .2f, .2f, 1};
    ui_node_edit(f, panel)->direction = DE_UI_COLUMN;
    de_entity corner = ui_node(f, panel), middle = ui_node(f, panel), far = ui_node(f, panel);
    dimensions(f, corner, 30, 30);
    style(f, corner, (de_vec4){1, 0, 0, 1}, 1);
    dimensions(f, middle, 40, 10);
    ui_node_edit(f, middle)->margin[3] = (de_ui_len){DE_UI_PX, 30};
    ui_node_edit(f, middle)->margin[0] = (de_ui_len){DE_UI_PX, 10};
    style(f, middle, (de_vec4){0, 1, 0, 1}, 1);
    dimensions(f, far, 400, 10);
    style(f, far, (de_vec4){0, 0, 1, 1}, 1);
    ui_frame(f);
    struct de_ui_render *r = render(f);
    ASSERT_EQ(r->build.count, 4u);
    EXPECT_EQ(quad_masks(r, 0), 0u); /* the panel's own fill */
    EXPECT_EQ(quad_masks(r, 1), 1u); /* touches the rounded corner */
    expect_rect(quad_chain(r, 1)->rect, 0, 0, 100, 100);
    EXPECT_FLOAT_EQ(quad_chain(r, 1)->params.x, 20, 0);
    EXPECT_EQ(quad_masks(r, 2), 0u); /* interior: the scissor is exact */
    EXPECT_EQ(quad_masks(r, 3), 1u); /* wider than the panel */
    EXPECT_EQ(r->build.mask_count, 1u); /* the children of one node share a slot */
    EXPECT_EQ(quad_chain(r, 1), quad_chain(r, 3));
    EXPECT_EQ(sizeof(de_ui_gpu_quad), 144u);
}
TEST_F(ui_draw, rounded_clip_chain_keeps_innermost_four, ui_fx) {
    de_entity parent = ui_node(f, (de_entity){0});
    for (u32 i = 0; i < 6; ++i)
        parent = clip_panel(f, parent, 200 - 10.f * (f32)i, 10 + (f32)i, 5);
    de_entity leaf = ui_node(f, parent);
    dimensions(f, leaf, 400, 400);
    style(f, leaf, (de_vec4){1, 1, 1, 1}, 1);
    ui_frame(f);
    struct de_ui_render *r = render(f);
    ASSERT_EQ(r->build.count, 1u);
    const de_ui_gpu_quad *q = quad_chain(r, 0);
    ASSERT_TRUE(q);
    ASSERT_EQ(quad_masks(r, 0), DE_UI_MAX_MASKS);
    EXPECT_FLOAT_EQ(q->params.x, 12, 0); /* outermost two dropped: 10 and 11 */
    EXPECT_FLOAT_EQ(q->params.w, 15, 0);
    EXPECT_FLOAT_EQ(q->border.z, 150, 0);
}
TEST_F(ui_draw, twenty_rounded_clip_panels_build_cost, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->wrap = DE_UI_WRAP;
    ui_node_edit(f, root)->align_content = DE_UI_ALIGN_START;
    for (u32 i = 0; i < 20; ++i) {
        de_entity panel = clip_panel(f, root, 18, 6, 1);
        ((DeUiStyle *)de_entity_get(f->world, panel, f->ui->ids.style))->background =
            (de_vec4){.2f, .2f, .2f, 1};
        for (u32 c = 0; c < 3; ++c) {
            de_entity child = ui_node(f, panel);
            dimensions(f, child, 40, 6);
            style(f, child, (de_vec4){1, 0, 0, 1}, 1);
        }
    }
    for (u32 i = 0; i < 8; ++i) {
        ui_frame(f);
        ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    }
    f64 best = 1e9;
    for (u32 batch = 0; batch < 10; ++batch) {
        f64 total = 0;
        for (u32 i = 0; i < 100; ++i) {
            ui_frame(f);
            ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
            total += de_ui_get_render_stats(f->ui).build_extract_ms;
        }
        best = fmin(best, total / 100);
    }
    u32 masked = 0;
    const struct de_ui_render *r = render(f);
    for (u32 i = 0; i < r->build.count; ++i)
        masked += quad_masks(r, i) > 0;
    printf("20 rounded clip panels: %u quads, %u masked, build+Extract best-batch mean %.4fms\n",
           r->build.count, masked, best);
    EXPECT_GT(masked, 20u);
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
    (void)best;
#else
    EXPECT_TRUE(best < .05);
#endif
}
#if DE_HAS_RENDER
#include "render/renderer_internal.h"
#include "render/world/render_world.h"
static void draw_renderer(ui_fx *f, de_gpu_backend backend) {
    de_fp_env_init_thread();
    de_ui_destroy(f->ui);
    f->ui = NULL;
    de_result device_result = de_gpu_device_create(
        &(de_gpu_device_desc){.backend = backend, .pipeline_cache_dir = ""}, &f->device);
    if (backend != DE_GPU_NULL) /* e.g. the iOS simulator GPU, which is below the Base tier */
        de_test_require_base_device(device_result, f->device);
    ASSERT_EQ(device_result, DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->device,
                                                     .assets = f->assets,
                                                     .types = f->types,
                                                     .frames_in_flight = 2},
                                 &f->renderer),
              DE_OK);
    de_renderer_attach(f->renderer, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    ASSERT_EQ(
        de_ui_create(
            &(de_ui_desc){.renderer = f->renderer, .reference_height = 512, .max_nodes = 6000},
            &f->ui),
        DE_OK);
    de_ui_set_viewport(f->ui, 512, 512, (de_window_insets){0});
    de_ui_attach(f->ui, f->world);
}
static void draw_kick(ui_fx *f) {
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
}
TEST_F(ui_draw, no_camera_twelve_frames_retire_unsubmitted_packets, ui_fx) {
    draw_renderer(f, DE_GPU_NULL);
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){1, 1, 1, 1}, 1);
    for (u32 i = 0; i < 12; ++i) {
        draw_kick(f);
        struct de_ui_render *r = render(f);
        EXPECT_EQ(r->snapshots[r->published].generation, (u64)i + 1);
        EXPECT_EQ(r->snapshots[r->published].last_gpu_fence, 0u);
        EXPECT_EQ(de_renderer_completed_extract_frame(f->renderer), (u64)i + 1);
        EXPECT_EQ(de_ui_get_render_stats(f->ui).truncated, 0u);
    }
}
#if DE_HAS_GPU_METAL
static de_gpu_texture floating_view(ui_fx *f, de_gpu_buffer *readback, de_view *view) {
    de_gpu_texture target = de_gpu_texture_create(
        f->device, &(de_gpu_texture_desc){.width = 512,
                                          .height = 512,
                                          .format = DE_FMT_RGBA32_FLOAT,
                                          .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                   DE_USAGE_COPY_SRC});
    ASSERT_TRUE(target.id);
    *readback = de_gpu_buffer_create(f->device, &(de_gpu_buffer_desc){.size = 512u * 512u * 16u,
                                                                      .usage = DE_USAGE_COPY_DST,
                                                                      .memory = DE_MEM_READBACK});
    ASSERT_TRUE(readback->id);
    *view = de_view_create(
        f->renderer, &(de_view_desc){.target = target, .name = "UI linear nits qualification"});
    ASSERT_TRUE(view->id);
    /* The editor integration now confines UI to its explicit view (or the main view by default).
     * This fixture captures an offscreen view, so bind its UI to that view before extraction. */
    f->ui->desc.view = *view;
    de_builtin_component_ids bi = de_builtin_components(f->world);
    de_component camera = de_component_find(f->world, "DeCamera");
    de_component components[] = {bi.transform, camera};
    de_entity e;
    ASSERT_EQ(de_entity_spawn_with(f->world, components, 2, &e), DE_OK);
    *(DeTransform *)de_entity_get(f->world, e, bi.transform) = de_transform_identity();
    *(DeCamera *)de_entity_get(f->world, e, camera) = (DeCamera){
        .view = *view, .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
    return target;
}
static de_vec4 read_float_pixel(ui_fx *f, de_gpu_texture target, de_gpu_buffer buffer, u32 x,
                                u32 y) {
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->device, DE_QUEUE_GRAPHICS, "UI float readback");
    ASSERT_TRUE(cmd);
    de_gpu_barrier b = {
        .texture = target, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, &b, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, buffer, 0, 512 * 16, target, 0, 0);
    b.before = DE_ACCESS_COPY_SRC;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &b, 1);
    ASSERT_EQ(de_gpu_queue_submit(f->device, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->device);
    const de_vec4 *p = de_gpu_buffer_map(f->device, buffer);
    ASSERT_TRUE(p);
    return p[y * 512 + x];
}
TEST_F(ui_draw, metal_paint_change_updates_pixels_without_geometry_relayout, ui_fx) {
    draw_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){1, 0, 0, 1}, 1);
    draw_kick(f);
    const de_vec4 red = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(red.x, 1, .001f);
    EXPECT_FLOAT_EQ(red.z, 0, .001f);
    DeUiStyle *changed = de_entity_get(f->world, root, f->ui->ids.style);
    changed->background = (de_vec4){0, 0, 1, 1};
    draw_kick(f);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_measured, 0u);
    const de_vec4 blue = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(blue.x, 0, .001f);
    EXPECT_FLOAT_EQ(blue.z, 1, .001f);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
static f32 srgb_decode(f32 c) {
    return c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f);
}
/* DENG-960: the gradient shader interpolates the corners bilinearly per pixel in sRGB-encoded,
 * premultiplied space and writes linear premultiplied colour. */
TEST_F(ui_draw, metal_gradient_quad_interpolates_encoded_corners_per_pixel, ui_fx) {
    draw_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity root = ui_node(f, (de_entity){0});
    de_component id = de_component_find(f->world, "DeUiGradient");
    ASSERT_TRUE(id.id);
    DeUiGradient *g = de_entity_add(f->world, root, id);
    ASSERT_TRUE(g);
    /* Top: white to the pure hue (red); bottom: black, as the colour picker's HSV area. */
    *g = (DeUiGradient){0xFFFFFFFFu, 0xFF0000FFu, 0x000000FFu, 0x000000FFu};
    draw_kick(f);
    const u32 xs[] = {0, 128, 256, 400, 511}, ys[] = {0, 100, 256, 511};
    for (u32 j = 0; j < 4; ++j)
        for (u32 i = 0; i < 5; ++i) {
            f32 s = (xs[i] + .5f) / 512, v = 1 - (ys[j] + .5f) / 512;
            f32 hi = v, lo = v * (1 - s); /* HSV on encoded channels: r = v, g = b = v(1-s) */
            de_vec4 p = read_float_pixel(f, target, readback, xs[i], ys[j]);
            EXPECT_FLOAT_EQ(p.x, srgb_decode(hi), 2e-3f);
            EXPECT_FLOAT_EQ(p.y, srgb_decode(lo), 2e-3f);
            EXPECT_FLOAT_EQ(p.z, srgb_decode(lo), 2e-3f);
            EXPECT_FLOAT_EQ(p.w, 1, 1e-3f);
        }
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
TEST_F(ui_draw, metal_display_hides_ui_and_restores_pixels, ui_fx) {
    draw_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    draw_kick(f);
    const de_vec4 background = read_float_pixel(f, target, readback, 256, 256);
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){0, 1, 0, 1}, 1);
    draw_kick(f);
    const de_vec4 visible = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(visible.x, 0, .001f);
    EXPECT_FLOAT_EQ(visible.y, 1, .001f);
    const de_view_display hidden = {.disabled_features = DE_VIEW_HIDE_UI};
    ASSERT_EQ(de_view_set_display(f->renderer, view, &hidden), DE_OK);
    draw_kick(f);
    const de_vec4 absent = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(absent.x, background.x, .001f);
    EXPECT_FLOAT_EQ(absent.y, background.y, .001f);
    EXPECT_FLOAT_EQ(absent.z, background.z, .001f);
    ASSERT_EQ(de_view_set_display(f->renderer, view, NULL), DE_OK);
    draw_kick(f);
    const de_vec4 restored = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(restored.x, visible.x, .001f);
    EXPECT_FLOAT_EQ(restored.y, visible.y, .001f);
    EXPECT_FLOAT_EQ(restored.z, visible.z, .001f);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
TEST_F(ui_draw, metal_linear_ui_nits_alpha_and_two_thousand_widget_batch, ui_fx) {
    draw_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity root = ui_node(f, (de_entity){0});
    DeUiStyle *s = style(f, root, (de_vec4){0, 0, 0, 0}, 1);
    draw_kick(f);
    de_vec4 background = read_float_pixel(f, target, readback, 256, 256);
    const f32 nits[] = {80, 203, 400};
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_EQ(
            de_renderer_set_ui_output(f->renderer, &(de_ui_output_calibration){true, nits[i], 203}),
            DE_OK);
        s = de_entity_get(f->world, root, f->ui->ids.style);
        s->background = (de_vec4){1, 1, 1, 1};
        draw_kick(f);
        de_vec4 p = read_float_pixel(f, target, readback, 256, 256);
        EXPECT_FLOAT_EQ(p.x * 203, nits[i], .5f);
        EXPECT_FLOAT_EQ(p.y, p.x, .002f);
        EXPECT_FLOAT_EQ(p.z, p.x, .002f);
        s = de_entity_get(f->world, root, f->ui->ids.style);
        s->background.w = .5f;
        draw_kick(f);
        de_vec4 alpha = read_float_pixel(f, target, readback, 256, 256);
        EXPECT_FLOAT_EQ(alpha.x, .5f * nits[i] / 203 + .5f * background.x, .003f);
        printf("UIlinearwhite %.0fnits: opaque%g halfalpha%g (paperwhite203); not PQ/scRGB display "
               "qualification\n",
               (double)nits[i], (double)p.x, (double)alpha.x);
    }
    ASSERT_EQ(de_renderer_set_ui_output(f->renderer,
                                        &(de_ui_output_calibration){.hdr = false,
                                                                    .ui_white_nits = 203,
                                                                    .paper_white_nits = 203}),
              DE_OK);
    DeUiGrid *grid = de_entity_add(f->world, root, f->ui->ids.grid);
    grid->column_count = 1;
    grid->columns[0] = (de_ui_len){DE_UI_FR, 1};
    ui_node_edit(f, root)->display =
        DE_UI_GRID; /* Visible fixed-position children use explicit anchors. */
    for (u32 i = 0; i < 2000; ++i) {
        de_entity e = ui_node(f, root);
        DeUiAnchor *a = de_entity_add(f->world, e, f->ui->ids.anchor);
        f32 x = (f32)(i % 50) * 8, y = (f32)(i / 50) * 8;
        *a = (DeUiAnchor){.offset_min = {x, y}, .offset_max = {x + 8, y + 8}};
        style(f, e, (de_vec4){.2f, .4f, .8f, 1}, 1);
    }
    draw_kick(f);
    de_gpu_wait_idle(f->device);
    de_ui_render_stats stats = de_ui_get_render_stats(f->ui);
    printf("actualMetal2000-widget HUD: quads%u draws%u build+Extract%.4fms\n", stats.quads,
           stats.draw_calls, (double)stats.build_extract_ms);
    EXPECT_EQ(stats.quads, 2001u);
    EXPECT_TRUE(stats.draw_calls > 0 && stats.draw_calls <= 4);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
TEST_F(ui_draw, metal_exact_extract_token_ignores_future_published_packet, ui_fx) {
    draw_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity root = ui_node(f, (de_entity){0});
    style(f, root, (de_vec4){1, 0, 0, 1}, 1);
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = render(f);
    u32 old = r->published;
    u64 token = r->snapshots[old].generation;
    style(f, root, (de_vec4){0, 1, 0, 1}, 1);
    ui_frame(f);
    /* Interleave a deliberately future published UI packet before actual worldN renders.
     * A latest-published implementation would draw green; the immutable world token selects red. */
    u32 future = (old + 1) % DE_UI_RENDER_SNAPSHOTS;
    de_ui_draw_list *p = &r->snapshots[future];
    memcpy(p->commands, r->build.commands, (size_t)r->build.count * sizeof *p->commands);
    memcpy(p->roots, r->build.roots, (size_t)r->build.root_count * sizeof *p->roots);
    p->count = r->build.count;
    p->root_count = r->build.root_count;
    p->generation = token + 1;
    p->valid = true;
    r->published = future;
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    de_vec4 color = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(color.x, 1, .001f);
    EXPECT_FLOAT_EQ(color.y, 0, .001f);
    EXPECT_EQ(r->snapshots[old].last_gpu_fence, 1u);
    EXPECT_EQ(p->last_gpu_fence, 0u);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
#if defined(DE_UI_DRAW_ASSET_ROOT)
TEST_F(ui_draw, metal_unsent_image_packet_keeps_same_slot_reload_generation_alive, ui_fx) {
#if DE__ASSET_RELOAD_ENABLED
    ASSERT_EQ(de_asset_system_create(&(de_asset_system_desc){.types = f->types, .hot_reload = true},
                                     &f->assets),
              DE_OK);
    de__asset_reload_set_watching(f->assets, false);
    draw_renderer(f, DE_GPU_METAL);
    ASSERT_EQ(de_fs_mount("uireload", DE_UI_DRAW_ASSET_ROOT, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uireload:/tests/unit/ui/assets.toml"), DE_OK);
    de_asset_id id = de_asset_id_from("ui/checker");
    de_texture image = de_asset_texture(f->assets, id);
    f->load = de_asset_load(f->assets, id, 0);
    u64 end = de_time_now_ns() + 30000000000ULL;
    while (de_asset_status(f->assets, f->load, NULL) != DE_LOAD_READY && de_time_now_ns() < end) {
        de_asset_system_update(f->assets, NULL);
        de_render_uploader_flush(f->renderer->uploader);
        de_render_uploader_acquire_submit(f->renderer->uploader);
        de_sleep_ns(1000000);
    }
    ASSERT_EQ(de_asset_status(f->assets, f->load, NULL), DE_LOAD_READY);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity e = ui_node(f, (de_entity){0});
    *(DeUiImage *)de_entity_add(f->world, e, f->ui->ids.image) =
        (DeUiImage){.texture = image, .uv_rect = {0, 0, 1, 1}, .tint = {1, 0, 0, 1}};
    de_gpu_texture old = de_render_texture_gpu(f->renderer, image);
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    struct de_ui_render *r = render(f);
    de_ui_draw_list *packet = &r->snapshots[r->published];
    ASSERT_EQ(packet->count, 1u);
    EXPECT_EQ(packet->last_gpu_fence, 0u);
    EXPECT_EQ(packet->commands[0].texture_lease.id, old.id);
    u32 descriptor = packet->commands[0].gpu.texture;
    de__asset_reload_on_change(f->assets, "uireload:/tests/data/fonts/latin/pixel.png",
                               DE_WATCH_MODIFIED, false);
    end = de_time_now_ns() + 30000000000ULL;
    while (de_render_texture_gpu(f->renderer, image).id == old.id && de_time_now_ns() < end) {
        de_asset_system_update(f->assets, NULL);
        de_render_uploader_flush(f->renderer->uploader);
        de_render_uploader_acquire_submit(f->renderer->uploader);
        de_sleep_ns(1000000);
    }
    ASSERT_NE(de_render_texture_gpu(f->renderer, image).id, old.id);
    for (u32 i = 0; i < 8; ++i) {
        de_asset_system_update(f->assets, NULL);
        de_render_uploader_flush(f->renderer->uploader);
    }
    de_gpu_wait_idle(f->device);
    ASSERT_TRUE(de__gpu_get_texture(f->device, old) != NULL);
    EXPECT_TRUE(de__gpu_get_texture(f->device, old)->destroy_requested);
    EXPECT_EQ(de_gpu_texture_bindless(f->device, old, 0, false), descriptor);
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    (void)read_float_pixel(f, target, readback, 0, 0);
    const de_vec4 *pixels = de_gpu_buffer_map(f->device, readback);
    u32 visible = 0;
    for (u32 i = 0; i < 512 * 512; ++i)
        visible += pixels[i].x > .2f && pixels[i].y < .05f && pixels[i].z < .05f;
    EXPECT_GT(visible, 100u);
    printf("Unsent hot-reload packet rendered%u pixels from its leased generation\n", visible);
    de_ui__packet_unpin(r, packet);
    EXPECT_TRUE(de__gpu_get_texture(f->device, old) == NULL);
    de_gpu_wait_idle(f->device);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
    ASSERT_EQ(de_fs_unmount("uireload", DE_UI_DRAW_ASSET_ROOT), DE_OK);
#else
    SKIP("hot reload is a Debug/Dev feature");
#endif
}
static f32 clip_coverage(f32 px, f32 py, const de_vec4 *m, const f32 *radius, u32 count);
TEST_F(ui_draw, metal_bound_text_tint_changes_actual_glyph_pixels_with_default_sheet, ui_fx) {
    de_asset_system_desc assets = {.types = f->types};
#if !DE_HAS_COOKER
    assets.mode = DE_ASSET_MODE_PACKED;
#endif
    ASSERT_EQ(de_asset_system_create(&assets, &f->assets), DE_OK);
    de_text_system *text = NULL;
    ASSERT_EQ(de_text_create(NULL, f->assets, &text), DE_OK);
    draw_renderer(f, DE_GPU_METAL);
    ASSERT_EQ(de_text_attach(text, f->renderer, f->world), DE_OK);
    f->ui->desc.text = text;
    ASSERT_EQ(de_fs_mount("uitint", DE_UI_DRAW_ASSET_ROOT, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uitint:/tests/golden/ui/assets.toml"), DE_OK);
#if !DE_HAS_COOKER
    text_fixture_pack(f->assets, "uitint:/", f->asset_pack);
#endif
    de_asset_id id = de_asset_id_from("ui/font");
    de_font font = de_asset_font(f->assets, id);
    f->load = de_asset_load(f->assets, id, 0);
    u64 deadline = de_time_now_ns() + 30000000000ULL;
    while (de_asset_status(f->assets, f->load, NULL) != DE_LOAD_READY &&
           de_time_now_ns() < deadline) {
        de_asset_system_update(f->assets, NULL);
        de_text_update(text);
        de__renderer_kick_prepare(f->renderer);
        de_sleep_ns(1000000);
    }
    ASSERT_EQ(de_asset_status(f->assets, f->load, NULL), DE_LOAD_READY);
    typedef struct UiTintSource {
        de_vec4 color;
    } UiTintSource;
    const de_field_info field = DE_FIELD(UiTintSource, color, DE_FK_COLOR, DE_FIELD_DEFAULT);
    de_type_id type;
    ASSERT_EQ(de_type_register_ex(f->types,
                                  &(de_type_desc){.name = "UiTintSource",
                                                  .size = sizeof(UiTintSource),
                                                  .align = _Alignof(UiTintSource),
                                                  .version = 1,
                                                  .is_pod = true,
                                                  .fields = &field,
                                                  .field_count = 1},
                                  &type, NULL),
              DE_OK);
    de_component source_component = de_component_register(f->world, type, 0);
    de_entity source = de_entity_spawn(f->world);
    ASSERT_TRUE(de_entity_add(f->world, source, source_component));
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity e = ui_node(f, (de_entity){0});
    DeUiText *label = de_entity_add(f->world, e, f->ui->ids.text);
    label->style = (de_text_style){.font = font, .size_px = 64, .color = {1, 1, 1, 1}};
    strcpy(label->text, "MMMM");
    DeUiBinding *binding = de_entity_add(f->world, e, f->ui->binding->component);
    binding->source = source;
    strcpy(binding->path, "UiTintSource.color");
    strcpy(binding->property, "tint");
    for (u32 phase = 0; phase < 2; ++phase) {
        ((UiTintSource *)de_entity_get(f->world, source, source_component))->color =
            phase ? (de_vec4){0, 1, 0, 1} : (de_vec4){1, 0, 0, 1};
        for (u32 frame = 0; frame < 3; ++frame) {
            de_asset_system_update(f->assets, NULL);
            de_text_update(text);
            draw_kick(f);
        }
        (void)read_float_pixel(f, target, readback, 0, 0);
        const de_vec4 *pixels = de_gpu_buffer_map(f->device, readback);
        ASSERT_TRUE(pixels);
        u32 red = 0, green = 0;
        for (u32 y = 0; y < 128; ++y)
            for (u32 x = 0; x < 256; ++x) {
                de_vec4 p = pixels[y * 512 + x];
                red += p.x > .2f && p.y < .05f && p.z < .05f;
                green += p.y > .2f && p.x < .05f && p.z < .05f;
            }
        printf("Metal bound text phase%u: red%u green%u glyph pixels\n", phase, red, green);
        EXPECT_GT(phase ? green : red, 100u);
        EXPECT_EQ(phase ? red : green, 0u);
        EXPECT_GT(de_ui_get_render_stats(f->ui).draw_calls, 0u);
    }
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
    de_ui_destroy(f->ui);
    f->ui = NULL;
    de_text_destroy(text);
    ASSERT_EQ(de_fs_unmount("uitint", DE_UI_DRAW_ASSET_ROOT), DE_OK);
}
TEST_F(ui_draw, metal_rounded_clip_masks_text_glyphs, ui_fx) {
    de_asset_system_desc assets = {.types = f->types};
#if !DE_HAS_COOKER
    assets.mode = DE_ASSET_MODE_PACKED;
#endif
    ASSERT_EQ(de_asset_system_create(&assets, &f->assets), DE_OK);
    de_text_system *text = NULL;
    ASSERT_EQ(de_text_create(NULL, f->assets, &text), DE_OK);
    draw_renderer(f, DE_GPU_METAL);
    ASSERT_EQ(de_text_attach(text, f->renderer, f->world), DE_OK);
    f->ui->desc.text = text;
    ASSERT_EQ(de_fs_mount("uitint", DE_UI_DRAW_ASSET_ROOT, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uitint:/tests/golden/ui/assets.toml"), DE_OK);
#if !DE_HAS_COOKER
    text_fixture_pack(f->assets, "uitint:/", f->asset_pack);
#endif
    de_asset_id id = de_asset_id_from("ui/font");
    de_font font = de_asset_font(f->assets, id);
    f->load = de_asset_load(f->assets, id, 0);
    u64 deadline = de_time_now_ns() + 30000000000ULL;
    while (de_asset_status(f->assets, f->load, NULL) != DE_LOAD_READY &&
           de_time_now_ns() < deadline) {
        de_asset_system_update(f->assets, NULL);
        de_text_update(text);
        de__renderer_kick_prepare(f->renderer);
        de_sleep_ns(1000000);
    }
    ASSERT_EQ(de_asset_status(f->assets, f->load, NULL), DE_LOAD_READY);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    /* A 200x70 pill whose rounded ends cut into the first and last glyph. */
    de_entity panel = clip_panel(f, ui_node(f, (de_entity){0}), 200, 35, 0), label = ui_node(f, panel);
    dimensions(f, panel, 200, 70);
    DeUiText *t = de_entity_add(f->world, label, f->ui->ids.text);
    t->style = (de_text_style){.font = font, .size_px = 64, .color = {1, 1, 1, 1}};
    strcpy(t->text, "MMMM");
    static f32 reference[70][200];
    const de_vec4 mask = {0, 0, 200, 70};
    const f32 radius = 35;
    for (u32 phase = 0; phase < 2; ++phase) {
        ui_node_edit(f, panel)->clip = phase == 1; /* phase 0: the same glyphs, unclipped */
        for (u32 frame = 0; frame < 3; ++frame) {
            de_asset_system_update(f->assets, NULL);
            de_text_update(text);
            draw_kick(f);
        }
        (void)read_float_pixel(f, target, readback, 0, 0);
        const de_vec4 *pixels = de_gpu_buffer_map(f->device, readback);
        ASSERT_TRUE(pixels);
        u32 cut = 0, kept = 0, bad = 0, partial = 0;
        for (u32 y = 0; y < 70; ++y)
            for (u32 x = 0; x < 200; ++x) {
                f32 got = pixels[y * 512 + x].x;
                if (!phase) {
                    reference[y][x] = got;
                    continue;
                }
                f32 want = reference[y][x] *
                           clip_coverage((f32)x + .5f, (f32)y + .5f, &mask, &radius, 1);
                bad += fabsf(want - got) > .1f;
                cut += reference[y][x] > .3f && want < .02f;
                kept += want > .3f && fabsf(want - reference[y][x]) < .02f;
                partial += reference[y][x] > .3f && want > .05f && want < .95f * reference[y][x];
            }
        if (phase) {
            printf("Metal rounded clip text: %u glyph pixels cut, %u kept, %u AA, %u bad\n", cut,
                   kept, partial, bad);
            EXPECT_GT(cut, 20u); /* the corners remove real glyph pixels */
            EXPECT_GT(kept, 500u);
            EXPECT_EQ(bad, 0u);
        }
    }
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
    de_ui_destroy(f->ui);
    f->ui = NULL;
    de_text_destroy(text);
    ASSERT_EQ(de_fs_unmount("uitint", DE_UI_DRAW_ASSET_ROOT), DE_OK);
}
/* DENG-1400: a text-heavy screen takes the font/page locks once per run of glyphs sharing a
 * page, and every glyph command still carries exactly what a per-glyph lookup resolves. */
TEST_F(ui_draw, metal_text_extract_resolves_pages_once_per_run_and_matches_per_glyph, ui_fx) {
    de_asset_system_desc assets = {.types = f->types};
#if !DE_HAS_COOKER
    assets.mode = DE_ASSET_MODE_PACKED;
#endif
    ASSERT_EQ(de_asset_system_create(&assets, &f->assets), DE_OK);
    de_text_system *text = NULL;
    ASSERT_EQ(de_text_create(NULL, f->assets, &text), DE_OK);
    draw_renderer(f, DE_GPU_METAL);
    ASSERT_EQ(de_text_attach(text, f->renderer, f->world), DE_OK);
    f->ui->desc.text = text;
    ASSERT_EQ(de_fs_mount("uiextract", DE_UI_DRAW_ASSET_ROOT, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uiextract:/tests/golden/ui/assets.toml"), DE_OK);
#if !DE_HAS_COOKER
    text_fixture_pack(f->assets, "uiextract:/", f->asset_pack);
#endif
    de_asset_id id = de_asset_id_from("ui/font");
    de_font font = de_asset_font(f->assets, id);
    f->load = de_asset_load(f->assets, id, 0);
    u64 deadline = de_time_now_ns() + 30000000000ULL;
    while (de_asset_status(f->assets, f->load, NULL) != DE_LOAD_READY &&
           de_time_now_ns() < deadline) {
        de_asset_system_update(f->assets, NULL);
        de_text_update(text);
        de__renderer_kick_prepare(f->renderer);
        de_sleep_ns(1000000);
    }
    ASSERT_EQ(de_asset_status(f->assets, f->load, NULL), DE_LOAD_READY);
    de_entity root = ui_node(f, (de_entity){0});
    for (u32 n = 0; n < 12; ++n) {
        de_entity e = ui_node(f, root);
        DeUiText *label = de_entity_add(f->world, e, f->ui->ids.text);
        label->style = (de_text_style){.font = font, .size_px = 12, .color = {1, 1, 1, 1}};
        for (u32 i = 0; i < 400; ++i)
            label->text[i] = "MWAB"[(i * 7 + n) & 3];
        label->text[400] = 0;
    }
    for (u32 frame = 0; frame < 6; ++frame) {
        de_asset_system_update(f->assets, NULL);
        de_text_update(text);
        draw_kick(f);
    }
    struct de_ui_render *r = render(f);
    const de_ui_draw_list *packet = &r->snapshots[r->published];
    u32 glyphs = 0, unique = 0, runs = 0;
    u64 last_font = 0;
    u32 last_page = UINT32_MAX;
    for (u32 i = 0; i < packet->count; ++i) {
        const de_ui_draw_cmd *c = &packet->commands[i];
        if (!c->font.id)
            continue;
        ++glyphs;
        if (c->font.id != last_font || c->page != last_page)
            ++runs;
        last_font = c->font.id;
        last_page = c->page;
        /* Whatever the cache did, the command equals a fresh per-glyph resolve. */
        de_text_page_info info = {0};
        ASSERT_EQ(de_text_get_page_info(text, c->font, c->page, &info), DE_OK);
        EXPECT_FLOAT_EQ(c->gpu.params.z, info.distance_range, 0);
        EXPECT_EQ(c->gpu.flags & 1u, info.bitmap ? 1u : 0u);
        u32 bindless = info.initialized && info.texture.id
                           ? de_gpu_texture_bindless(f->device, info.texture, 0, false)
                           : UINT32_MAX;
        EXPECT_EQ(c->gpu.texture, bindless);
        EXPECT_EQ(c->gpu.sampler, de_gpu_sampler_bindless(f->device, info.pixel ? r->nearest
                                                                                  : r->linear));
    }
    unique = 1; /* one font */
    for (u32 i = 0; i < packet->count; ++i)
        if (packet->commands[i].font.id && packet->commands[i].page > unique - 1)
            unique = packet->commands[i].page + 1;
    EXPECT_GT(glyphs, 3000u);
    /* Lookups scale with page runs (here at most the page changes), never with glyphs. */
    EXPECT_EQ(r->extract_font_lookups, runs);
    EXPECT_LE(r->extract_font_lookups, glyphs / 50u + unique);
    /* Only a run's first command owns pins; the packet still unpins to nothing. */
    u32 owners = 0;
    for (u32 i = 0; i < packet->count; ++i)
        owners += (packet->commands[i].pins & 2u) != 0;
    EXPECT_EQ(owners, runs);
    /* Micro-bench: Extract of the large text block. */
    const u32 reps = 200;
    f64 spent = 0;
    for (u32 i = 0; i < reps; ++i) {
        /* Retire every packet (untimed) so each rep does the full pin and resolve work. */
        for (u32 s = 0; s < DE_UI_RENDER_SNAPSHOTS; ++s)
            de_ui__packet_unpin(r, &r->snapshots[s]);
        r->published = UINT32_MAX;
        ui_frame(f);
        const f32 before = r->stats.build_extract_ms;
        ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
        ASSERT_TRUE(r->published != UINT32_MAX);
        /* build_extract_ms accumulates the UI Extract time within a frame; reset per run. */
        spent += r->stats.build_extract_ms >= before ? r->stats.build_extract_ms - before
                                                       : r->stats.build_extract_ms;
    }
    const f64 ms = spent / reps;
    printf("Text extract bench: %u glyph commands, %u page runs, mean %.4fms per Extract\n",
           glyphs, runs, ms);
    de_gpu_device *device = f->device;
    (void)device;
    de_ui_destroy(f->ui);
    f->ui = NULL;
    de_text_destroy(text);
    ASSERT_EQ(de_fs_unmount("uiextract", DE_UI_DRAW_ASSET_ROOT), DE_OK);
}
#endif
#endif
#endif
#if DE_HAS_RENDER && defined(DE_UI_DRAW_ASSET_ROOT)
#include "asset/slots_internal.h"
TEST_F(ui_draw, image_pin_survives_load_release_and_despawn_until_packet_retirement, ui_fx) {
    de_asset_system_desc assets = {.types = f->types};
#if !DE_HAS_COOKER
    assets.mode = DE_ASSET_MODE_PACKED;
#endif
    ASSERT_EQ(de_asset_system_create(&assets, &f->assets), DE_OK);
    draw_renderer(f, DE_GPU_NULL);
    ASSERT_EQ(de_fs_mount("uidrawassets", DE_UI_DRAW_ASSET_ROOT, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uidrawassets:/tests/unit/ui/assets.toml"), DE_OK);
#if !DE_HAS_COOKER
    text_fixture_pack(f->assets, "uidrawassets:/tests/data/fonts/latin/", f->asset_pack);
#endif
    de_asset_id id = de_asset_id_from("ui/checker");
    de_texture texture = de_asset_texture(f->assets, id);
    f->load = de_asset_load(f->assets, id, 0);
    u64 until = de_time_now_ns() + 30000000000ULL;
    while (de_asset_status(f->assets, f->load, NULL) != DE_LOAD_READY && de_time_now_ns() < until) {
        de_asset_system_update(f->assets, NULL);
        de__renderer_kick_prepare(f->renderer);
        de_sleep_ns(1000000);
    }
    ASSERT_EQ(de_asset_status(f->assets, f->load, NULL), DE_LOAD_READY);
    de_entity root = ui_node(f, (de_entity){0});
    DeUiImage *image = de_entity_add(f->world, root, f->ui->ids.image);
    *image = (DeUiImage){.texture = texture, .uv_rect = {0, 0, 1, 1}, .tint = {1, 1, 1, 1}};
    de_component camera = de_component_find(f->world, "DeCamera");
    de_builtin_component_ids bi = de_builtin_components(f->world);
    de_component components[] = {camera, bi.transform};
    de_entity e;
    ASSERT_EQ(de_entity_spawn_with(f->world, components, 2, &e), DE_OK);
    *(DeTransform *)de_entity_get(f->world, e, bi.transform) = de_transform_identity();
    *(DeCamera *)de_entity_get(f->world, e, camera) =
        (DeCamera){.projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
    draw_kick(f);
    struct de_ui_render *r = render(f);
    u32 packet = r->published;
    ASSERT_TRUE(r->snapshots[packet].commands[0].pins & 1u);
    ASSERT_TRUE(r->snapshots[packet].last_gpu_fence > 0);
    de_asset_release(f->assets, f->load);
    f->load = (de_load_handle){0};
    de_asset_flush_unused(f->assets);
    EXPECT_TRUE(de_render_texture_gpu(f->renderer, texture).id);
    de_entity_despawn_recursive(f->world, root);
    /* The authored entity is gone, but the submitted packet still owns its generation. */
    u32 handles = 0;
    de__slot_refs(de__slot_get(f->assets, texture.id), &handles, NULL);
    EXPECT_TRUE(handles > 0);
    de_asset_flush_unused(f->assets);
    EXPECT_TRUE(de_render_texture_gpu(f->renderer, texture).id);
    for (u32 i = 0; i < 6; ++i) {
        draw_kick(f);
        de_gpu_wait_idle(f->device);
    }
    de__slot_refs(de__slot_get(f->assets, texture.id), &handles, NULL);
    EXPECT_EQ(handles, 0u);
    de_asset_flush_unused(f->assets);
    EXPECT_EQ(de_render_texture_gpu(f->renderer, texture).id, 0u);
    ASSERT_EQ(de_fs_unmount("uidrawassets", DE_UI_DRAW_ASSET_ROOT), DE_OK);
}
#endif

static void geometry_override(de_ui *ui, de_entity entity, de_vec2 *offset, f32 *width,
                              void *user) {
    (void)ui;
    EXPECT_EQ(entity.bits, 123u);
    EXPECT_FLOAT_EQ(*width, 80, 0);
    ++*(u32 *)user;
    *offset = (de_vec2){-17, 4};
    *width = 0; /* A single line does not wrap to its visual clip. */
}
TEST_F(ui_draw, optional_text_geometry_preserves_defaults_and_clip, ui_fx) {
    de_vec2 offset;
    f32 width;
    de_ui__text_geometry(f->ui, (de_entity){123}, 80, &offset, &width);
    EXPECT_FLOAT_EQ(offset.x, 0, 0);
    EXPECT_FLOAT_EQ(width, 80, 0);
    u32 calls = 0;
    de_ui__set_text_geometry(f->ui, geometry_override, &calls);
    de_entity root = ui_node(f, (de_entity){0});
    dimensions(f, root, 80, 20);
    ui_node_edit(f, root)->clip = true;
    style(f, root, (de_vec4){1, 1, 1, 1}, 1);
    ui_frame(f);
    de_vec4 clip = render(f)->build.commands[0].clip;
    de_ui__text_geometry(f->ui, (de_entity){123}, 80, &offset, &width);
    EXPECT_EQ(calls, 1u);
    EXPECT_FLOAT_EQ(offset.x, -17, 0);
    EXPECT_FLOAT_EQ(offset.y, 4, 0);
    EXPECT_FLOAT_EQ(width, 0, 0);
    EXPECT_TRUE(memcmp(&clip, &render(f)->build.commands[0].clip, sizeof clip) == 0);
    de_ui__set_text_geometry(f->ui, NULL, NULL);
    de_ui__text_geometry(f->ui, (de_entity){123}, 80, &offset, &width);
    EXPECT_EQ(calls, 1u);
    EXPECT_FLOAT_EQ(offset.x, 0, 0);
    EXPECT_FLOAT_EQ(width, 80, 0);
}
#if DE_HAS_RENDER
/* ---- DENG-1139: an image from a runtime texture (de_texture_create_from_pixels) ---------- */
static void runtime_image_renderer(ui_fx *f, de_gpu_backend backend) {
    de_asset_system_desc assets = {.types = f->types};
#if !DE_HAS_COOKER
    assets.mode = DE_ASSET_MODE_PACKED;
#endif
    ASSERT_EQ(de_asset_system_create(&assets, &f->assets), DE_OK); /* runtime textures need it */
    draw_renderer(f, backend);
}
static de_entity runtime_image_node(ui_fx *f, de_texture texture) {
    de_entity root = ui_node(f, (de_entity){0});
    dimensions(f, root, 512, 512); /* explicit: an auto size measures zero before the copy */
    DeUiImage *image = de_entity_add(f->world, root, f->ui->ids.image);
    *image = (DeUiImage){.texture = texture, .uv_rect = {0, 0, 1, 1}, .tint = {1, 1, 1, 1}};
    return root;
}
static void runtime_image_camera(ui_fx *f) {
    de_component camera = de_component_find(f->world, "DeCamera");
    de_builtin_component_ids bi = de_builtin_components(f->world);
    de_component components[] = {camera, bi.transform};
    de_entity e;
    ASSERT_EQ(de_entity_spawn_with(f->world, components, 2, &e), DE_OK);
    *(DeTransform *)de_entity_get(f->world, e, bi.transform) = de_transform_identity();
    *(DeCamera *)de_entity_get(f->world, e, camera) =
        (DeCamera){.projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 2, .near_z = .1f};
}
/* Rendered frames until the last create or update of `t` is visible. */
static void runtime_image_wait(ui_fx *f, de_texture t) {
    for (u32 i = 0; i < 120 && de_texture_pixels_pending(f->renderer, t); ++i) {
        de_renderer_pump_uploads(f->renderer);
        draw_kick(f);
        de_gpu_wait_idle(f->device);
    }
    ASSERT_FALSE(de_texture_pixels_pending(f->renderer, t));
}
static const de_ui_draw_cmd *runtime_image_cmd(ui_fx *f) {
    struct de_ui_render *r = render(f);
    ASSERT_TRUE(r->published < DE_UI_RENDER_SNAPSHOTS);
    ASSERT_TRUE(r->snapshots[r->published].count >= 1u);
    return &r->snapshots[r->published].commands[0];
}
static void runtime_image_fill(u8 *px, u32 count, u8 r, u8 g, u8 b) {
    for (u32 i = 0; i < count; ++i) {
        px[i * 4 + 0] = r;
        px[i * 4 + 1] = g;
        px[i * 4 + 2] = b;
        px[i * 4 + 3] = 255;
    }
}
TEST_F(ui_draw, runtime_texture_image_extract_swap_and_destroy, ui_fx) {
    runtime_image_renderer(f, DE_GPU_NULL);
    runtime_image_camera(f);
    u8 px[8 * 8 * 4];
    runtime_image_fill(px, 64, 255, 0, 0);
    const de_texture_pixels all = {.data = px, .width = 8, .height = 8};
    de_texture t = {0};
    ASSERT_EQ(de_texture_create_from_pixels(
                  f->renderer, &(de_texture_pixels_desc){.format = DE_FMT_RGBA8_UNORM}, &all, &t),
              DE_OK);
    runtime_image_node(f, t);

    /* Before the first copy is complete the handle resolves to nothing: no texture, no lease. */
    const bool pending = de_texture_pixels_pending(f->renderer, t);
    ui_frame(f);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 0, 0), DE_OK);
    if (pending) {
        EXPECT_EQ(runtime_image_cmd(f)->gpu.texture, UINT32_MAX);
        EXPECT_EQ(runtime_image_cmd(f)->texture_lease.id, 0u);
    }
    ASSERT_EQ(de__render_extract_and_kick(f->renderer, f->world), DE_OK);
    runtime_image_wait(f, t);

    /* Extract: no asset pin (no slot), the published GPU texture leased and bound. */
    draw_kick(f);
    const de_gpu_texture first = de_render_texture_gpu(f->renderer, t);
    ASSERT_TRUE(first.id);
    const de_ui_draw_cmd *c = runtime_image_cmd(f);
    EXPECT_EQ(c->image.id, t.id);
    EXPECT_EQ(c->pins & 1u, 0u);
    EXPECT_EQ(c->texture_lease.id, first.id);
    EXPECT_EQ(c->gpu.texture, de_gpu_texture_bindless(f->device, first, 0, false));
    EXPECT_NE(c->gpu.texture, UINT32_MAX);

    /* Swap after an update: the same handle publishes another GPU texture; the next Extract
     * names it, with no change to the component. */
    runtime_image_fill(px, 64, 0, 0, 255);
    ASSERT_EQ(de_texture_update_pixels(f->renderer, t, 0, 0, &all), DE_OK);
    runtime_image_wait(f, t);
    draw_kick(f);
    const de_gpu_texture second = de_render_texture_gpu(f->renderer, t);
    ASSERT_TRUE(second.id);
    EXPECT_NE(second.id, first.id); /* the pool was empty: a new texture (DENG-1115) */
    c = runtime_image_cmd(f);
    EXPECT_EQ(c->texture_lease.id, second.id);
    EXPECT_EQ(c->gpu.texture, de_gpu_texture_bindless(f->device, second, 0, false));

    /* The dirty-rectangle form swaps too (a pooled texture may come back: whatever is current). */
    for (u32 round = 0; round < 3; ++round) {
        runtime_image_fill(px, 64, 0, (u8)(80 * round), 0);
        ASSERT_EQ(de_texture_update_pixels_rect(f->renderer, t, &all,
                                                (de_texture_rect){2, 2, 3, 3}),
                  DE_OK);
        runtime_image_wait(f, t);
        draw_kick(f);
        const de_gpu_texture now = de_render_texture_gpu(f->renderer, t);
        ASSERT_TRUE(now.id);
        c = runtime_image_cmd(f);
        EXPECT_EQ(c->texture_lease.id, now.id);
        EXPECT_EQ(c->gpu.texture, de_gpu_texture_bindless(f->device, now, 0, false));
    }
    EXPECT_EQ(de_ui_get_render_stats(f->ui).truncated, 0u);

    /* Destroyed: the stale handle draws nothing; earlier packets release their leases as they
     * retire, and the GPU textures go after them, with no use after free. */
    de_texture_destroy(f->renderer, t);
    for (u32 i = 0; i < 6; ++i) {
        draw_kick(f);
        de_gpu_wait_idle(f->device);
        c = runtime_image_cmd(f);
        EXPECT_EQ(c->image.id, t.id);
        EXPECT_EQ(c->gpu.texture, UINT32_MAX);
        EXPECT_EQ(c->texture_lease.id, 0u);
    }
    struct de_ui_render *r = render(f);
    for (u32 i = 0; i < DE_UI_RENDER_SNAPSHOTS; ++i)
        for (u32 k = 0; r->snapshots[i].valid && k < r->snapshots[i].count; ++k)
            EXPECT_EQ(r->snapshots[i].commands[k].texture_lease.id, 0u);
    /* A later runtime texture may reuse the entry: the old handle stays stale. */
    de_texture again = {0};
    ASSERT_EQ(
        de_texture_create_from_pixels(f->renderer, &(de_texture_pixels_desc){0}, &all, &again),
        DE_OK);
    runtime_image_wait(f, again);
    draw_kick(f);
    EXPECT_EQ(runtime_image_cmd(f)->gpu.texture, UINT32_MAX);
    de_texture_destroy(f->renderer, again);
    draw_kick(f);
    de_gpu_wait_idle(f->device);
}
#if DE_HAS_GPU_METAL
TEST_F(ui_draw, metal_runtime_texture_image_pixels_follow_updates_and_destroy, ui_fx) {
    runtime_image_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    draw_kick(f);
    const de_vec4 background = read_float_pixel(f, target, readback, 256, 256);
    u8 px[4 * 4 * 4];
    runtime_image_fill(px, 16, 255, 0, 0);
    const de_texture_pixels all = {.data = px, .width = 4, .height = 4};
    de_texture t = {0};
    ASSERT_EQ(de_texture_create_from_pixels(
                  f->renderer, &(de_texture_pixels_desc){.format = DE_FMT_RGBA8_UNORM}, &all, &t),
              DE_OK);
    runtime_image_node(f, t);
    runtime_image_wait(f, t);
    draw_kick(f);
    de_vec4 p = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(p.x, 1, .01f);
    EXPECT_FLOAT_EQ(p.y, 0, .01f);
    EXPECT_FLOAT_EQ(p.z, 0, .01f);
    /* Whole update, then the dirty-rectangle form: each swap shows with no component change. */
    runtime_image_fill(px, 16, 0, 0, 255);
    ASSERT_EQ(de_texture_update_pixels(f->renderer, t, 0, 0, &all), DE_OK);
    runtime_image_wait(f, t);
    draw_kick(f);
    p = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(p.x, 0, .01f);
    EXPECT_FLOAT_EQ(p.z, 1, .01f);
    runtime_image_fill(px, 16, 0, 255, 0);
    ASSERT_EQ(de_texture_update_pixels_rect(f->renderer, t, &all, (de_texture_rect){0}), DE_OK);
    runtime_image_wait(f, t);
    draw_kick(f);
    p = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(p.x, 0, .01f);
    EXPECT_FLOAT_EQ(p.y, 1, .01f);
    EXPECT_FLOAT_EQ(p.z, 0, .01f);
    /* Destroyed: the image draws nothing and the view shows its background again. */
    de_texture_destroy(f->renderer, t);
    for (u32 i = 0; i < 3; ++i) {
        draw_kick(f);
        de_gpu_wait_idle(f->device);
    }
    p = read_float_pixel(f, target, readback, 256, 256);
    EXPECT_FLOAT_EQ(p.x, background.x, .001f);
    EXPECT_FLOAT_EQ(p.y, background.y, .001f);
    EXPECT_FLOAT_EQ(p.z, background.z, .001f);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
/* DENG-1323: analytic pixel checks of the rounded clip on a rendered target. A mask is a
 * rounded rect x, y, w, h with radius r; coverage is the clamped signed distance at the pixel
 * centre, and a chain multiplies. */
static f32 clip_coverage(f32 px, f32 py, const de_vec4 *m, const f32 *radius, u32 count) {
    f32 c = 1;
    for (u32 i = 0; i < count; ++i) {
        f32 hx = m[i].z * .5f, hy = m[i].w * .5f, qx = fabsf(px - m[i].x - hx) - hx + radius[i],
            qy = fabsf(py - m[i].y - hy) - hy + radius[i];
        f32 d = hypotf(fmaxf(qx, 0), fmaxf(qy, 0)) + fminf(fmaxf(qx, qy), 0) - radius[i];
        c *= fmaxf(0, fminf(1, .5f - d));
    }
    return c;
}
static void check_rounded_chain(ui_fx *f, f32 ui_scale) {
    draw_renderer(f, DE_GPU_METAL);
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, ui_scale > 1.5f ? "2" : "1"), DE_OK);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    de_entity parent = ui_node(f, (de_entity){0});
    static const f32 radius_ref[4] = {60, 8, 12, 16};
    de_vec4 masks[4];
    f32 radii[4];
    for (u32 i = 0; i < 4; ++i) {
        f32 inset = 5.f * (f32)i, size = 200 - 10 * (f32)i;
        parent = clip_panel(f, parent, size, radius_ref[i], i < 3 ? 5 : 0);
        masks[i] = (de_vec4){inset * ui_scale, inset * ui_scale, size * ui_scale, size * ui_scale};
        radii[i] = radius_ref[i] * ui_scale;
    }
    de_entity leaf = ui_node(f, parent);
    dimensions(f, leaf, 400, 400);
    style(f, leaf, (de_vec4){1, 0, 0, 1}, 1);
    draw_kick(f);
    (void)read_float_pixel(f, target, readback, 0, 0);
    const de_vec4 *pixels = de_gpu_buffer_map(f->device, readback);
    ASSERT_TRUE(pixels);
    u32 bad = 0, partial = 0, inside = 0, outside = 0;
    f32 worst = 0;
    const u32 extent = (u32)(200 * ui_scale);
    for (u32 y = 0; y < extent; ++y)
        for (u32 x = 0; x < extent; ++x) {
            f32 want = clip_coverage((f32)x + .5f, (f32)y + .5f, masks, radii, 4),
                got = pixels[y * 512 + x].x;
            f32 diff = fabsf(want - got);
            worst = fmaxf(worst, diff);
            bad += diff > .08f;
            partial += want > .05f && want < .95f;
            inside += want >= .95f && got > .92f;
            outside += want <= .05f && got < .08f;
            EXPECT_FLOAT_EQ(pixels[y * 512 + x].y, 0, .01f);
        }
    printf("rounded clip chain scale %g: worst coverage error %.3f, %u AA pixels, %u bad\n",
           (double)ui_scale, (double)worst, partial, bad);
    EXPECT_EQ(bad, 0u);
    EXPECT_GT(partial, 40u);
    EXPECT_GT(inside, 1000u);
    EXPECT_GT(outside, 500u);
    /* Corner pixels outside every mask stay at the target clear colour, the centre is red. */
    EXPECT_FLOAT_EQ(pixels[0].x, 0, .001f);
    EXPECT_FLOAT_EQ(pixels[(u32)(100 * ui_scale) * 512 + (u32)(100 * ui_scale)].x, 1, .001f);
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, "1"), DE_OK); /* the cvar outlives the fixture */
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
TEST_F(ui_draw, metal_rounded_clip_four_deep_scale_1, ui_fx) {
    check_rounded_chain(f, 1);
}
TEST_F(ui_draw, metal_rounded_clip_four_deep_scale_2, ui_fx) {
    check_rounded_chain(f, 2);
}
TEST_F(ui_draw, metal_rounded_clip_masks_image_children, ui_fx) {
    runtime_image_renderer(f, DE_GPU_METAL);
    de_gpu_buffer readback;
    de_view view;
    de_gpu_texture target = floating_view(f, &readback, &view);
    u8 px[4 * 4 * 4];
    runtime_image_fill(px, 16, 255, 0, 0);
    const de_texture_pixels all = {.data = px, .width = 4, .height = 4};
    de_texture t = {0};
    ASSERT_EQ(de_texture_create_from_pixels(
                  f->renderer, &(de_texture_pixels_desc){.format = DE_FMT_RGBA8_UNORM}, &all, &t),
              DE_OK);
    de_entity panel = clip_panel(f, ui_node(f, (de_entity){0}), 200, 50, 0), image = ui_node(f, panel);
    dimensions(f, image, 300, 300);
    DeUiImage *im = de_entity_add(f->world, image, f->ui->ids.image);
    *im = (DeUiImage){.texture = t, .uv_rect = {0, 0, 1, 1}, .tint = {1, 1, 1, 1}};
    runtime_image_wait(f, t);
    draw_kick(f);
    (void)read_float_pixel(f, target, readback, 0, 0);
    const de_vec4 *pixels = de_gpu_buffer_map(f->device, readback);
    ASSERT_TRUE(pixels);
    const de_vec4 mask = {0, 0, 200, 200};
    const f32 radius = 50;
    u32 bad = 0, partial = 0;
    for (u32 y = 0; y < 200; ++y)
        for (u32 x = 0; x < 200; ++x) {
            f32 want = clip_coverage((f32)x + .5f, (f32)y + .5f, &mask, &radius, 1);
            bad += fabsf(want - pixels[y * 512 + x].x) > .08f;
            partial += want > .05f && want < .95f;
        }
    EXPECT_EQ(bad, 0u);
    EXPECT_GT(partial, 40u);
    EXPECT_FLOAT_EQ(pixels[2 * 512 + 2].x, 0, .001f); /* square corner of the image: clipped */
    EXPECT_FLOAT_EQ(pixels[100 * 512 + 100].x, 1, .001f);
    EXPECT_FLOAT_EQ(pixels[100 * 512 + 250].x, 0, .001f); /* beyond the panel */
    de_texture_destroy(f->renderer, t);
    de_gpu_buffer_destroy(f->device, readback);
    de_gpu_texture_destroy(f->device, target);
}
#endif
#endif
