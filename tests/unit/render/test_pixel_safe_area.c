/* DENG-917: pixel-art fit inside the safe-area insets, and de_view_set_viewport. Headless: the
 * null GPU backend and a renderer without a window (offscreen 1280 x 720); the insets come from
 * the de__views_test_safe_area hook, so no window is created. */
#include "de_test.h"
#include "render/pixel/pixel_internal.h"
#include "render/renderer_internal.h"
#include "render/world/render_world.h"
#include "render/components_internal.h"
#include <dengine/de_reflect.h>
#include <dengine/de_ecs.h>
#include <string.h>
#include <math.h>

/* iPhone landscape from DENG-888: 2622 x 1206 px, insets l,t,r,b 186,0,186,60. */
static const de_window_insets phone = {186, 0, 186, 60};

TEST(pixel_safe, layout_in_integer_and_fractional) {
    u32 vp[4] = {0, 0, 2622, 1206}, safe[4];
    ASSERT_TRUE(de__pixel_safe_rect(vp, 2622, 1206, phone, safe));
    EXPECT_EQ(safe[0], 186u);
    EXPECT_EQ(safe[1], 0u);
    EXPECT_EQ(safe[2], 2250u);
    EXPECT_EQ(safe[3], 1146u);
    de__pixel_layout a = de__pixel_layout_in(480, 270, safe, true);
    EXPECT_FLOAT_EQ(a.scale, 4, 0);
    EXPECT_FLOAT_EQ(a.x, 186 + 165, 0);
    EXPECT_FLOAT_EQ(a.y, 33, 0);
    EXPECT_FLOAT_EQ(a.width, 1920, 0);
    EXPECT_FLOAT_EQ(a.height, 1080, 0);
    a = de__pixel_layout_in(480, 270, safe, false);
    EXPECT_FLOAT_EQ(a.scale, 1146.f / 270, 1e-5);
    EXPECT_FLOAT_EQ(a.height, 1146, 1e-3);
    EXPECT_FLOAT_EQ(a.y, 0, 1e-3);
    /* Inside the safe rect on every side, and centred in it. */
    EXPECT_TRUE(a.x >= 186 && a.x + a.width <= 2622 - 186 + 1e-3f);
    EXPECT_FLOAT_EQ(a.x - 186, (2622 - 186) - (a.x + a.width), 1e-3);
    /* The unrestricted fractional fit fills the height and crosses the home-indicator inset. */
    de__pixel_layout whole = de__pixel_layout_make(480, 270, 2622, 1206, false);
    EXPECT_TRUE(whole.y + whole.height > 1206 - 60);
    /* A zero rect gives a zero layout; zero internal size too. */
    u32 zero[4] = {0};
    EXPECT_FLOAT_EQ(de__pixel_layout_in(480, 270, zero, true).width, 0, 0);
    EXPECT_FLOAT_EQ(de__pixel_layout_in(0, 270, safe, true).width, 0, 0);
}

TEST(pixel_safe, whole_rect_matches_default_layout_bitwise) {
    static const u32 sizes[][4] = {{480, 270, 1920, 1080}, {480, 270, 2560, 1440},
                                   {320, 180, 2622, 1206}, {480, 270, 1281, 719},
                                   {256, 224, 2752, 2064}, {480, 270, 37, 21}};
    for (u32 i = 0; i < sizeof sizes / sizeof sizes[0]; ++i)
        for (u32 integer = 0; integer < 2; ++integer) {
            const u32 *s = sizes[i];
            u32 rect[4] = {0, 0, s[2], s[3]};
            de__pixel_layout a = de__pixel_layout_make(s[0], s[1], s[2], s[3], integer);
            de__pixel_layout b = de__pixel_layout_in(s[0], s[1], rect, integer);
            EXPECT_MEMEQ(&a, &b, sizeof a);
        }
}

TEST(pixel_safe, safe_rect_viewport_intersection) {
    u32 out[4];
    /* Zero insets: the whole viewport. */
    u32 vp[4] = {100, 50, 800, 600};
    ASSERT_TRUE(de__pixel_safe_rect(vp, 1280, 720, (de_window_insets){0}, out));
    EXPECT_EQ(out[0], 0u);
    EXPECT_EQ(out[1], 0u);
    EXPECT_EQ(out[2], 800u);
    EXPECT_EQ(out[3], 600u);
    /* Left half of the screen: only the left inset touches it. */
    u32 left[4] = {0, 0, 1311, 1206};
    ASSERT_TRUE(de__pixel_safe_rect(left, 2622, 1206, phone, out));
    EXPECT_EQ(out[0], 186u);
    EXPECT_EQ(out[1], 0u);
    EXPECT_EQ(out[2], 1311u - 186u);
    EXPECT_EQ(out[3], 1146u);
    /* A viewport entirely under an inset: false and the whole viewport. */
    u32 strip[4] = {0, 0, 100, 1206};
    EXPECT_FALSE(de__pixel_safe_rect(strip, 2622, 1206, phone, out));
    EXPECT_EQ(out[0], 0u);
    EXPECT_EQ(out[2], 100u);
    EXPECT_EQ(out[3], 1206u);
    /* Insets larger than the target do not wrap. */
    u32 full[4] = {0, 0, 64, 64};
    EXPECT_FALSE(de__pixel_safe_rect(full, 64, 64, (de_window_insets){100, 100, 100, 100}, out));
    EXPECT_EQ(out[2], 64u);
}

typedef struct safe_fx {
    de_tracking_allocator tracking;
    de_allocator allocator;
    de_gpu_device *d;
    de_renderer *r;
    de_type_registry *types;
    de_world *world;
    de_entity camera;
    de_view view;
    u32 seen;
    bool render_safe;
    de_vec4 render_content;
} safe_fx;
static void safe_fx_setup(safe_fx *f) {
    f->allocator = de_tracking_allocator_init(&f->tracking, NULL, DE_MEM_RENDER);
}
static void safe_fx_teardown(safe_fx *f) {
    if (f->d)
        de_gpu_wait_idle(f->d);
    if (f->r)
        de_renderer_destroy(f->r);
    if (f->world)
        de_world_destroy(f->world);
    if (f->types)
        de_type_registry_destroy(f->types);
    if (f->d)
        de_gpu_device_destroy(f->d);
    de_cvar cv = de_cvar_find("r.pipelined");
    if (cv.id)
        (void)de_cvar_set(cv, "1");
}
/* After Pixel.Upscale: what the render side drew with. */
static void observe_output(de__view_frame *vf, void *user) {
    safe_fx *f = user;
    if (vf->view.id != f->view.id || !vf->pixel_art)
        return;
    ++f->seen;
    f->render_safe = vf->pixel_safe_area;
    f->render_content = vf->pixel_content;
}
static void open_safe(safe_fx *f) {
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &f->d), DE_OK);
    ASSERT_EQ(de_type_registry_create(de_heap_allocator(), &f->types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = de_heap_allocator(), .types = f->types},
                              &f->world),
              DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d,
                                                     .types = f->types,
                                                     .allocator = &f->allocator,
                                                     .frames_in_flight = 2},
                                 &f->r),
              DE_OK);
    de_renderer_attach(f->r, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "0"), DE_OK);
    f->view = de_renderer_main_view(f->r);
    const de_builtin_component_ids bi = de_builtin_components(f->world);
    const DeRenderComponents *ids = de__render_components(f->world);
    de_component components[] = {bi.transform, ids->camera};
    ASSERT_EQ(de_entity_spawn_with(f->world, components, 2, &f->camera), DE_OK);
    *(DeTransform *)de_entity_get(f->world, f->camera, bi.transform) = de_transform_identity();
    *(DeCamera *)de_entity_get(f->world, f->camera, ids->camera) = (DeCamera){
        .projection = DE_PROJ_ORTHOGRAPHIC, .ortho_height = 270, .near_z = .1f};
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_OUTPUT, 1, "pixel.safe.observe",
                                      observe_output, f),
              DE_OK);
}
static void safe_frame(safe_fx *f) {
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, 1.f / 60, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->world), DE_OK);
    de_gpu_wait_idle(f->d);
}
static de_pixel_art_settings settings(bool integer, bool fit) {
    return (de_pixel_art_settings){.internal_width = 480,
                                   .internal_height = 270,
                                   .integer_scale_only = integer,
                                   .letterbox_color = {0, 0, 0, 1},
                                   .fit_safe_area = fit};
}

TEST_F(pixel_safe, renderer_fits_inside_insets_and_follows_changes, safe_fx) {
    open_safe(f);
    /* 1280 x 720 offscreen, insets like a phone in landscape at that size. */
    const de_window_insets in = {62, 0, 62, 20};
    de__views_test_safe_area(f->r, &in);
    de_view_frame_info info;

    /* Off: exactly the default centring, whatever the insets. */
    de_pixel_art_settings s = settings(false, false);
    de_view_set_pixel_art(f->r, f->view, &s);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    de__pixel_layout def = de__pixel_layout_make(480, 270, 1280, 720, false);
    EXPECT_MEMEQ(&info.content_px, &((de_vec4){def.x, def.y, def.width, def.height}),
                 sizeof info.content_px);
    safe_frame(f);
    EXPECT_FALSE(f->render_safe);

    /* Fractional fit inside 1156 x 700 at (62, 0). */
    s = settings(false, true);
    de_view_set_pixel_art(f->r, f->view, &s);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    const u32 rect[4] = {62, 0, 1156, 700};
    de__pixel_layout want = de__pixel_layout_in(480, 270, rect, false);
    EXPECT_FLOAT_EQ(info.content_px.x, want.x, 0);
    /* Width-limited: 1156 / 480 < 700 / 270, so the image spans the safe width. */
    EXPECT_FLOAT_EQ(info.content_px.x, 62, 1e-3);
    EXPECT_FLOAT_EQ(info.content_px.z, 1156, 1e-3);
    EXPECT_FLOAT_EQ(info.content_px.y, (700 - 1156 * 270.f / 480) / 2, 1e-3);
    EXPECT_TRUE(info.content_px.x >= 62 && info.content_px.x + info.content_px.z <= 1218 + 1e-3f);
    safe_frame(f);
    ASSERT_TRUE(f->seen > 0);
    EXPECT_TRUE(f->render_safe); /* the render side draws the rect Extract froze */
    EXPECT_MEMEQ(&f->render_content, &info.content_px, sizeof info.content_px);

    /* Integer fit: 2x, 960 x 540 centred in the safe rect. */
    s = settings(true, true);
    de_view_set_pixel_art(f->r, f->view, &s);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    EXPECT_FLOAT_EQ(info.content_px.x, 62 + (1156 - 960) / 2, 0);
    EXPECT_FLOAT_EQ(info.content_px.y, (700 - 540) / 2, 0);
    EXPECT_FLOAT_EQ(info.content_px.z, 960, 0);
    safe_frame(f);
    EXPECT_MEMEQ(&f->render_content, &info.content_px, sizeof info.content_px);

    /* The insets change (rotation): the next Extract follows with no call from the game. */
    de__views_test_safe_area(f->r, &(de_window_insets){0, 0, 0, 200});
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    EXPECT_FLOAT_EQ(info.content_px.y, (520 - 270) / 2, 0); /* 1x: 520 rows left */
    EXPECT_FLOAT_EQ(info.content_px.x, (1280 - 480) / 2, 0);
    safe_frame(f);
    EXPECT_MEMEQ(&f->render_content, &info.content_px, sizeof info.content_px);

    /* Zero insets: the same rect as the default layout. */
    de__views_test_safe_area(f->r, &(de_window_insets){0});
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    def = de__pixel_layout_make(480, 270, 1280, 720, true);
    EXPECT_MEMEQ(&info.content_px, &((de_vec4){def.x, def.y, def.width, def.height}),
                 sizeof info.content_px);
    de__views_test_safe_area(f->r, NULL);
}

TEST_F(pixel_safe, set_viewport_validates_and_applies, safe_fx) {
    open_safe(f);
    de_view_frame_info info;
    ASSERT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){.25f, 0, .5f, 1}), DE_OK);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    EXPECT_FLOAT_EQ(info.viewport_px.x, 320, 0);
    EXPECT_FLOAT_EQ(info.viewport_px.y, 0, 0);
    EXPECT_FLOAT_EQ(info.viewport_px.z, 640, 0);
    EXPECT_FLOAT_EQ(info.viewport_px.w, 720, 0);
    /* Invalid viewports leave the view where it was. */
    EXPECT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){.75f, 0, .5f, 1}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){-.1f, 0, .5f, 1}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){0, 0, 0, 1}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){NAN, 0, .5f, 1}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_view_set_viewport(f->r, f->view, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_view_set_viewport(NULL, f->view, (f32[4]){0}), DE_ERR_INVALID_ARGUMENT);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    EXPECT_FLOAT_EQ(info.viewport_px.x, 320, 0);
    EXPECT_FLOAT_EQ(info.viewport_px.z, 640, 0);
    /* Stale handle. */
    de_view extra = de_view_create(f->r, &(de_view_desc){.name = "extra"});
    ASSERT_TRUE(extra.id != 0);
    de_view_destroy(f->r, extra);
    EXPECT_EQ(de_view_set_viewport(f->r, extra, (f32[4]){0}), DE_ERR_INVALID_ARGUMENT);
    /* Pixel art follows the new viewport, and the safe rect is relative to it. */
    de_pixel_art_settings s = settings(true, true);
    de_view_set_pixel_art(f->r, f->view, &s);
    de__views_test_safe_area(f->r, &(de_window_insets){400, 0, 0, 0});
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    /* Viewport 320..960; safe from 400: local 80..640 = 560 wide, 1x (480 x 270). */
    EXPECT_FLOAT_EQ(info.output_width, 640, 0);
    EXPECT_FLOAT_EQ(info.content_px.x, 80 + (560 - 480) / 2, 0);
    EXPECT_FLOAT_EQ(info.content_px.y, (720 - 270) / 2, 0); /* 560 / 480 < 2: 1x */
    de__views_test_safe_area(f->r, NULL);
    /* All zero: the whole target again. */
    ASSERT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){0}), DE_OK);
    ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
    EXPECT_FLOAT_EQ(info.viewport_px.z, 1280, 0);
    safe_frame(f);
}

TEST_F(pixel_safe, no_allocation_per_frame, safe_fx) {
    open_safe(f);
    de_pixel_art_settings s = settings(false, true);
    de_view_set_pixel_art(f->r, f->view, &s);
    de__views_test_safe_area(f->r, &(de_window_insets){62, 0, 62, 20});
    for (u32 i = 0; i < 8; ++i) /* warm up: graph targets, arenas, caches */
        safe_frame(f);
    const de_tracking_stats before = de_tracking_allocator_stats(&f->tracking);
    de_view_frame_info info;
    for (u32 i = 0; i < 32; ++i) {
        /* Insets toggling every frame (rotation) and the viewport set to the same rect. */
        de__views_test_safe_area(f->r, &(de_window_insets){62u * (i & 1), 0, 62, 20});
        ASSERT_EQ(de_view_set_viewport(f->r, f->view, (f32[4]){0}), DE_OK);
        ASSERT_TRUE(de_view_layout_info(f->r, f->view, &info));
        safe_frame(f);
    }
    EXPECT_EQ(de_tracking_allocator_stats(&f->tracking).alloc_count, before.alloc_count);
    de__views_test_safe_area(f->r, NULL);
}
