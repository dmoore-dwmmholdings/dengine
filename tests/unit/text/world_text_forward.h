/*
 * DENG-1318: world-space MSDF text in the forward path (scale 1, MSAA 4x, no upscaler). The tests
 * need a Metal host. They compare against analytic expectations, not stored images:
 *   - the label's ink (the sum of its coverage) scales with the pixel area, so a 2560x1600 view
 *     holds 4x the ink of a 1280x800 view of the same scene;
 *   - the edge band stays about one pixel wide (blur and temporal smear widen it);
 *   - two identical static frames are byte-identical (no jitter, no temporal reconstruction);
 *   - a camera pitch of 0, 30 and 60 degrees foreshortens the label by about cos(pitch).
 * Included by test_text_batch.c.
 */
#if defined(__APPLE__)
typedef struct wtf_stats {
    f64 ink;          /* sum of coverage, in pixels */
    u32 ink_pixels;   /* coverage above 0.1 */
    u32 edge_pixels;  /* coverage in (0.1, 0.9) */
    u32 peak;         /* brightest green code */
} wtf_stats;
static wtf_stats wtf_measure(const u8 *rgba, u32 w, u32 h) {
    u32 lo = 255, hi = 0;
    for (u32 i = 0; i < w * h; ++i) {
        u32 g = rgba[i * 4 + 1];
        lo = g < lo ? g : lo;
        hi = g > hi ? g : hi;
    }
    wtf_stats s = {.peak = hi};
    if (hi <= lo + 32)
        return s;
    for (u32 i = 0; i < w * h; ++i) {
        f32 c = ((f32)rgba[i * 4 + 1] - (f32)lo) / (f32)(hi - lo);
        s.ink += c;
        s.ink_pixels += c > .1f;
        s.edge_pixels += c > .1f && c < .9f;
    }
    return s;
}
static void wtf_pose(text_render_fx *f, f32 pitch) {
    de_builtin_component_ids bi = de_builtin_components(f->w);
    DeTransform *t = de_entity_get(f->w, f->main_camera, bi.transform);
    *t = de_transform_identity();
    t->position = (de_dvec3){0, 2.0 * sin((double)pitch), 2.0 * cos((double)pitch)};
    t->rotation = de_quat_axis_angle((de_vec3){1, 0, 0}, -pitch);
}
/* Renders `frames` frames of the scene into a w x h target and returns the last two read backs. */
static bool wtf_capture(text_render_fx *f, u32 w, u32 h, f32 pitch, u8 **first, u8 **second) {
    de_gpu_texture target = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.width = w,
                                     .height = h,
                                     .format = DE_FMT_RGBA8_UNORM,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                              DE_USAGE_COPY_SRC});
    if (!target.id)
        return false;
    de_view view =
        de_view_create(f->r, &(de_view_desc){.target = target, .name = "world-text-forward"});
    de_render_settings settings = de_render_settings_preset_simple();
    settings.render_path = DE_RENDER_PATH_FORWARD;
    de_view_set_settings(f->r, view, &settings);
    DeCamera *camera = de_entity_get(f->w, f->main_camera, de_component_find(f->w, "DeCamera"));
    camera->view = view;
    camera->tonemapper = de_tonemapper_builtin(f->r, DE_TM_NONE);
    wtf_pose(f, pitch);
    for (u32 i = 0; i < 4; ++i) {
        de_text_update(f->fonts.t);
        render_frame(f);
    }
    *first = readback_size(f, target, w, h);
    de_text_update(f->fonts.t);
    render_frame(f);
    *second = readback_size(f, target, w, h);
    camera->view = (de_view){0};
    de_view_destroy(f->r, view);
    de_gpu_texture_destroy(f->d, target);
    return *first && *second;
}
static u32 wtf_max_diff(const u8 *a, const u8 *b, size_t n) {
    u32 m = 0;
    for (size_t i = 0; i < n; ++i) {
        u32 d = a[i] > b[i] ? (u32)(a[i] - b[i]) : (u32)(b[i] - a[i]);
        m = d > m ? d : m;
    }
    return m;
}
TEST_F(text_batch, metal_forward_world_text_is_native_sharp_static_and_pitch_stable,
       text_render_fx) {
    start_render_ex(f, DE_GPU_METAL, 4, true);
    de_asset_id font_id = de_asset_id_from("font/tt-msdf");
    f->scene_loads[0] = de_asset_load(f->fonts.assets, font_id, 0);
    ASSERT_EQ(de_asset_wait(f->fonts.assets, f->scene_loads[0], TEXT_WAIT), (int)DE_LOAD_READY);
    ASSERT_EQ(de_renderer_msaa_samples(f->r), 4u);
    /* A 16 px em (a 12 pt label) at 1280x800 with the default 60 degree lens at 2 m. */
    const f64 metres_per_pixel = 2.0 * 2.0 * tan(DE_PI / 6.0) / 800.0;
    de_entity entity = de_entity_spawn(f->w);
    de_builtin_component_ids bi = de_builtin_components(f->w);
    DeTransform *transform = de_entity_add(f->w, entity, bi.transform);
    *transform = de_transform_identity();
    DeWorldText *text = de_entity_add(f->w, entity, de_component_find(f->w, "DeWorldText"));
    ASSERT_TRUE(text);
    *text = (DeWorldText){
        .style = {.font = de_asset_font(f->fonts.assets, font_id), .color = {0, 1, 0, 1}},
        .size_m = (f32)(16.0 * metres_per_pixel),
        .align = DE_ALIGN_CENTER,
        .depth_test = true};
    strcpy(text->literal, "Dealer 20   Wager 150");
    static const u32 sizes[2][2] = {{1280, 800}, {2560, 1600}};
    wtf_stats native[2];
    for (u32 i = 0; i < 2; ++i) {
        u8 *a = NULL, *b = NULL;
        ASSERT_TRUE(wtf_capture(f, sizes[i][0], sizes[i][1], 0, &a, &b));
        native[i] = wtf_measure(a, sizes[i][0], sizes[i][1]);
        const u32 diff = wtf_max_diff(a, b, (size_t)sizes[i][0] * sizes[i][1] * 4);
        printf("forward world text %ux%u: ink %.1f pixels %u edge %u (%.2f) peak %u diff %u\n",
               sizes[i][0], sizes[i][1], native[i].ink, native[i].ink_pixels,
               native[i].edge_pixels,
               native[i].ink_pixels ? (f64)native[i].edge_pixels / native[i].ink_pixels : 0.0,
               native[i].peak, diff);
        if (i == 0)
            ASSERT_TRUE(stbi_write_png(DE_TEXT_RENDER_CAPTURE ".forward_1280.png", (int)sizes[i][0],
                                       (int)sizes[i][1], 4, a, (int)sizes[i][0] * 4));
        EXPECT_EQ(diff, 0u);
        EXPECT_GT(native[i].ink_pixels, 400u * (i ? 4u : 1u));
        free(a);
        free(b);
    }
    /* Ink is area: the same scene on 4x the pixels has 4x the ink (2% for the filtering). */
    ASSERT_TRUE(native[0].ink > 100.0);
    EXPECT_FLOAT_EQ(native[1].ink / native[0].ink, 4.0, .08);
    /* A sharp MSDF edge covers one pixel in each side of a stroke. Both sizes stay within the
     * band an unfiltered edge produces (measured 0.76 and 0.46); a blur widens it. */
    for (u32 i = 0; i < 2; ++i)
        EXPECT_TRUE((f64)native[i].edge_pixels / native[i].ink_pixels < (i ? .6 : .85));
    /* Pitch 0..60: the label foreshortens by cos(pitch) (the camera orbits it), stays static. */
    const f32 pitches[] = {0, DE_PI / 6, DE_PI / 3};
    for (u32 i = 0; i < 3; ++i) {
        u8 *a = NULL, *b = NULL;
        ASSERT_TRUE(wtf_capture(f, 1280, 800, pitches[i], &a, &b));
        wtf_stats s = wtf_measure(a, 1280, 800);
        const u32 diff = wtf_max_diff(a, b, (size_t)1280 * 800 * 4);
        printf("forward world text pitch %.0f: ink %.1f ratio %.3f (cos %.3f) diff %u\n",
               pitches[i] * 180 / DE_PI, s.ink, s.ink / native[0].ink, cos(pitches[i]), diff);
        EXPECT_EQ(diff, 0u);
        EXPECT_FLOAT_EQ(s.ink / native[0].ink, cos(pitches[i]), .12);
        EXPECT_GT(s.ink_pixels, 200u);
        free(a);
        free(b);
    }
}
#endif
