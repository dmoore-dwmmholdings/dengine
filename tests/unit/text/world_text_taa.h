/*
 * DENG-1299: world-space MSDF text on the deferred path with TAA at render scale 0.5. Every pixel
 * is compared at run time with a native (scale 1, no upscaler) render of the same pose, not with a
 * stored image. Metrics, over the union of the two ink masks (green channel, 0..255):
 *   - MAE between the converged TAA frame and the native reference;
 *   - the gradient energy (edge sharpness), the summed ink and the peak of the TAA frame.
 * Included by test_text_batch.c.
 */
#if defined(__APPLE__)
typedef struct wtt_metrics {
    f64 mae;       /* mean |taa - native| over ink pixels */
    f64 sharpness; /* sum |gradient| taa / native */
    f64 energy;    /* summed ink above the background, taa / native */
    u32 peak;      /* brightest TAA green */
    u32 ink;       /* pixels in the union ink mask */
} wtt_metrics;
static wtt_metrics wtt_compare(const u8 *taa, const u8 *ref, u32 w, u32 h) {
    f64 err = 0, gt = 0, gr = 0, et = 0, er = 0;
    u32 peak = 0;
    const f64 bg = ref[1];
    u32 ink = 0;
    for (u32 y = 1; y + 1 < h; ++y)
        for (u32 x = 1; x + 1 < w; ++x) {
            const size_t i = ((size_t)y * w + x) * 4 + 1;
            const size_t px = 4, py = (size_t)w * 4;
            const f64 a = taa[i], b = ref[i];
            gt += fabs((f64)taa[i + px] - taa[i - px]) + fabs((f64)taa[i + py] - taa[i - py]);
            gr += fabs((f64)ref[i + px] - ref[i - px]) + fabs((f64)ref[i + py] - ref[i - py]);
            if (fabs(a - bg) > 12 || fabs(b - bg) > 12) {
                et += a - bg;
                er += b - bg;
                peak = taa[i] > peak ? taa[i] : peak;
                err += fabs(a - b);
                ++ink;
            }
        }
    return (wtt_metrics){.mae = ink ? err / ink : 0,
                        .sharpness = gr > 0 ? gt / gr : 0,
                        .energy = er > 0 ? et / er : 0,
                        .peak = peak,
                        .ink = ink};
}
/* Camera x (in pixels of the 1280x800 view at the label's 2 m) at `frame` of a slow pan. */
static void wtt_pose(text_render_fx *f, f64 x_px) {
    de_builtin_component_ids bi = de_builtin_components(f->w);
    DeTransform *t = de_entity_get(f->w, f->main_camera, bi.transform);
    *t = de_transform_identity();
    t->position = (de_dvec3){x_px * 2.0 * 2.0 * tan(DE_PI / 6.0) / 800.0, 0, 2};
}
/* Renders `frames` frames while the camera pans `pan_px` pixels per frame, returns the last. */
static u8 *wtt_capture(text_render_fx *f, u32 w, u32 h, f32 scale, de_upscaler upscaler,
                       u32 frames, f64 pan_px, f64 end_px) {
    de_gpu_texture target = de_gpu_texture_create(
        f->d, &(de_gpu_texture_desc){.width = w,
                                     .height = h,
                                     .format = DE_FMT_RGBA8_UNORM,
                                     .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                              DE_USAGE_COPY_SRC});
    if (!target.id)
        return NULL;
    de_view view = de_view_create(f->r, &(de_view_desc){.target = target, .name = "world-text-taa"});
    de_render_settings settings = de_renderer_get_settings(f->r);
    settings.render_scale = scale;
    settings.upscaler = upscaler;
    de_view_set_settings(f->r, view, &settings);
    DeCamera *camera = de_entity_get(f->w, f->main_camera, de_component_find(f->w, "DeCamera"));
    camera->view = view;
    camera->tonemapper = de_tonemapper_builtin(f->r, DE_TM_NONE);
    for (u32 i = 0; i < frames; ++i) {
        wtt_pose(f, end_px - pan_px * (f64)(frames - 1 - i));
        de_text_update(f->fonts.t);
        render_frame(f);
    }
    u8 *out = readback_size(f, target, w, h);
    camera->view = (de_view){0};
    de_view_destroy(f->r, view);
    de_gpu_texture_destroy(f->d, target);
    return out;
}
TEST_F(text_batch, metal_deferred_world_text_taa_matches_native_static_and_panning, text_render_fx) {
    start_render_ex(f, DE_GPU_METAL, 0, false);
    de_asset_id font_id = de_asset_id_from("font/tt-msdf");
    f->scene_loads[0] = de_asset_load(f->fonts.assets, font_id, 0);
    ASSERT_EQ(de_asset_wait(f->fonts.assets, f->scene_loads[0], TEXT_WAIT), (int)DE_LOAD_READY);
    /* The card under the label supplies depth and motion like a Playfoil card. */
    ASSERT_EQ(de_fs_mount("textscene", DE_FONT_DATA "/../../../..", DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(
        de_asset_manifest_load(f->fonts.assets, "textscene:/tests/unit/text/screen-assets.toml"),
        DE_OK);
#if !DE_HAS_COOKER
    text_fixture_pack(f->fonts.assets, "textscene:/", f->scene_pack);
#endif
    const char *assets[] = {"mesh/card", "mat/white"};
    for (u32 i = 0; i < 2; ++i) {
        f->scene_loads[1 + i] = de_asset_load(f->fonts.assets, de_asset_id_from(assets[i]), 0);
        ASSERT_EQ(wait_screen_asset(f, f->scene_loads[1 + i]), (int)DE_LOAD_READY);
    }
    de_asset_id mesh_id = de_asset_id_from("mesh/card#card");
    de_mesh mesh = de_asset_mesh(f->fonts.assets, mesh_id);
    de_load_handle mesh_load = de_asset_load(f->fonts.assets, mesh_id, 0);
    ASSERT_EQ(wait_screen_asset(f, mesh_load), (int)DE_LOAD_READY);
    de_asset_release(f->fonts.assets, mesh_load);
    const DeRenderComponents *ids = de__render_components(f->w);
    de_builtin_component_ids bi = de_builtin_components(f->w);
    de_entity card = de_entity_spawn(f->w);
    DeTransform *card_transform = de_entity_add(f->w, card, bi.transform);
    *card_transform = de_transform_identity();
    card_transform->position = (de_dvec3){0, 0, -.02};
    card_transform->rotation = (de_quat){-.70710678f, 0, 0, .70710678f};
    DeMeshRenderer *drawable = de_entity_add(f->w, card, ids->mesh_renderer);
    drawable->mesh = mesh;
    drawable->materials[0] = de_asset_material(f->fonts.assets, de_asset_id_from("mat/white"));
    const f64 metres_per_pixel = 2.0 * 2.0 * tan(DE_PI / 6.0) / 800.0;
    de_entity entity = de_entity_spawn(f->w);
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
    /* A second label behind the card must stay hidden: the overlay tests depth by hand. */
    de_entity hidden = de_entity_spawn(f->w);
    DeTransform *hidden_transform = de_entity_add(f->w, hidden, bi.transform);
    *hidden_transform = de_transform_identity();
    hidden_transform->position = (de_dvec3){0, -40 * metres_per_pixel, -.3};
    DeWorldText *hidden_text = de_entity_add(f->w, hidden, de_component_find(f->w, "DeWorldText"));
    *hidden_text = *text;
    strcpy(hidden_text->literal, "Hidden Behind Card");
    /* Render scale 0.5 (DENG-1299) and 1.0 (PFL-248), each static and panning .25 px/frame. */
    static const f32 scales[4] = {.5f, .5f, 1, 1};
    static const f64 pans[4] = {0, .25, 0, .25};
    for (u32 i = 0; i < 4; ++i) {
        u8 *ref = wtt_capture(f, 1280, 800, 1, DE_UPSCALE_NONE, 4, 0, pans[i] * 63);
        u8 *taa = wtt_capture(f, 1280, 800, scales[i], DE_UPSCALE_TAA, 64, pans[i], pans[i] * 63);
        ASSERT_TRUE(ref && taa);
        wtt_metrics m = wtt_compare(taa, ref, 1280, 800);
        printf("deferred world text TAA scale %.1f pan %.2f: MAE %.2f sharp %.3f energy %.3f peak %u ink %u\n",
               scales[i], pans[i], m.mae, m.sharpness, m.energy, m.peak, m.ink);
        ASSERT_TRUE(stbi_write_png(i == 1 ? DE_TEXT_RENDER_CAPTURE ".taa_pan.png"
                                     : i == 0 ? DE_TEXT_RENDER_CAPTURE ".taa_static.png"
                                              : DE_TEXT_RENDER_CAPTURE ".taa_other.png",
                                   1280, 800, 4, taa, 1280 * 4));
        ASSERT_TRUE(stbi_write_png(i ? DE_TEXT_RENDER_CAPTURE ".ref_pan.png"
                                     : DE_TEXT_RENDER_CAPTURE ".ref_static.png",
                                   1280, 800, 4, ref, 1280 * 4));
        EXPECT_GT(m.ink, 400u);
        /* Fine text keeps its native edges at 0.5 and 1.0, static and panning. Before DENG-1299
         * (text drawn into the jittered input): MAE 42/61/31/57, sharpness .69/.47/.81/.60. */
        EXPECT_TRUE(m.mae < 3.0);
        EXPECT_TRUE(m.sharpness > .95 && m.sharpness < 1.05);
        EXPECT_TRUE(m.energy > .95 && m.energy < 1.05);
        EXPECT_GT(m.peak, 245u);
        free(ref);
        free(taa);
    }
}
#endif
