/* DENG-1315: small UI text against a CoreText reference rendered at test time.
 * Included by test_text_batch.c, which owns the Metal render fixture. Reference images are never
 * stored; macOS renders them through CoreText on every run. */
#if defined(__APPLE__)
#include "coretext_reference.h"
typedef struct small_text_target {
    const char *asset;
    const char *label;
    const char *file;
} small_text_target;
typedef struct small_text_result {
    f32 ink_mae;
    f32 mae;          /* mean |engine - reference| over the line box, in 1/255 units */
    u32 vanished;     /* glyphs whose reference ink is strong but whose engine ink is gone */
    f32 mean_engine, mean_reference;
} small_text_result;
typedef struct black_clear { de_rg_resource target; } black_clear;
static void black_clear_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    black_clear *p = user;
    de_gpu_attachment attachment = {.texture = de_rg_texture(pass, p->target),
                                    .clear = true,
                                    .store = true,
                                    .clear_color = {0, 0, 0, 1}};
    de_gpu_cmd_begin_render(cmd, &attachment, 1, NULL);
    de_gpu_cmd_end_render(cmd);
}
static void black_clear_stage(de__view_frame *vf, void *user) {
    (void)user;
    black_clear *p = de_arena_push_zero(vf->graph->arena, sizeof *p, 16);
    if (!p)
        return;
    p->target = vf->color;
    de_rg_pass *pass =
        de_rg_add_pass(vf->graph, "small.background", DE_QUEUE_GRAPHICS, black_clear_execute, p);
    if (pass)
        de_rg_write(pass, p->target, DE_ACCESS_RENDER_TARGET);
}
static small_text_result small_text_case(text_render_fx *f, de_font handle, const char *file,
                                         const char *text, f32 size_px, de_vec2 origin,
                                         bool snap_layout, bool snap_draw) {
    small_text_result result = {0};
    de_text_font *font = de_text__font_get(f->fonts.t, handle);
    de_text_style style = {.font = handle, .size_px = size_px, .color = {1, 1, 1, 1}};
    /* The unsnapped layout is the ideal placement the reference uses; the engine may snap. */
    de_text_layout *ideal = NULL, *layout = NULL;
    de_text_layout_desc desc = {.utf8 = de_str_from_cstr(text), .style = &style};
    ASSERT_EQ(de_text_layout_build(f->fonts.t, &desc, NULL, &ideal), DE_OK);
    desc.pixel_snap = snap_layout;
    ASSERT_EQ(de_text_layout_build(f->fonts.t, &desc, NULL, &layout), DE_OK);
    de_glyph_quad ideal_quads[96], quads[96];
    u32 count = de_text_layout_quads(ideal, ideal_quads, 96);
    ASSERT_EQ(de_text_layout_quads(layout, quads, 96), count);
    u32 cps[96];
    f32 pen_x[96], pen_y[96];
    u32 reference_count = 0;
    for (u32 i = 0; i < count; ++i) {
        for (const char *c = text; *c; ++c) {
            de_text_glyph_entry e;
            if (!de_text__glyph(f->fonts.t, handle, de_text__codepoint(font, (u8)*c), &e) ||
                memcmp(&e.uv, &ideal_quads[i].uv, sizeof e.uv) != 0)
                continue;
            cps[reference_count] = (u32)(u8)*c;
            pen_x[reference_count] = ideal_quads[i].pos.x + origin.x - e.plane.x * size_px;
            pen_y[reference_count] = ideal_quads[i].pos.y + origin.y + e.plane.w * size_px;
            ++reference_count;
            break;
        }
    }
    ASSERT_EQ(reference_count, count);
    static u8 reference[1280 * 720];
    ASSERT_TRUE(de_test_coretext_coverage(file, size_px, cps, pen_x, pen_y, count, reference, 1280,
                                          720));
    de_text_update(f->fonts.t);
    const de_text_draw_opts options = {.font = handle, .pixel_snap = snap_draw};
    ASSERT_EQ(de_text_draw(f->fonts.t, (de_view){0}, quads, count, origin, &options), DE_OK);
    render_frame(f);
    u8 *pixels = readback(f);
    ASSERT_TRUE(pixels);
    de_vec2 size = de_text_layout_size(ideal);
    de_font_metrics metrics;
    ASSERT_EQ(de_text_font_metrics(f->fonts.t, handle, size_px, &metrics), DE_OK);
    const f32 baseline = origin.y + metrics.ascent;
    int x0 = (int)floorf(origin.x) - 1, x1 = (int)ceilf(origin.x + size.x) + 1;
    int y0 = (int)floorf(baseline - metrics.ascent) - 1,
        y1 = (int)ceilf(baseline - metrics.descent) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 1280) x1 = 1280;
    if (y1 > 720) y1 = 720;
    double sum = 0, se = 0, sr = 0, ink = 0, ink_n = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            int e = pixels[4 * (y * 1280 + x) + 1], r = reference[y * 1280 + x];
            sum += abs(e - r);
            if (e > 8 || r > 8) {
                ink += abs(e - r);
                ink_n += 1;
            }
            se += e;
            sr += r;
        }
    double n = (double)(x1 - x0) * (double)(y1 - y0);
    result.mae = (f32)(sum / n);
    result.ink_mae = ink_n > 0 ? (f32)(ink / ink_n) : 0;
    result.mean_engine = (f32)(se / n);
    result.mean_reference = (f32)(sr / n);
    for (u32 i = 0; i < count; ++i) {
        int gx0 = (int)floorf(ideal_quads[i].pos.x + origin.x), gx1 = (int)ceilf(ideal_quads[i].pos.x + origin.x + ideal_quads[i].pos.z);
        int gy0 = (int)floorf(ideal_quads[i].pos.y + origin.y), gy1 = (int)ceilf(ideal_quads[i].pos.y + origin.y + ideal_quads[i].pos.w);
        int rp = 0, ep = 0;
        for (int y = gy0; y < gy1 && y >= 0 && y < 720; ++y)
            for (int x = gx0; x < gx1 && x >= 0 && x < 1280; ++x) {
                int e = pixels[4 * (y * 1280 + x) + 1], r = reference[y * 1280 + x];
                if (r > rp) rp = r;
                if (e > ep) ep = e;
            }
        if (rp >= 128 && ep < rp / 2)
            ++result.vanished;
    }
    free(pixels);
    de_text_layout_free(ideal);
    de_text_layout_free(layout);
    return result;
}
TEST_F(text_batch, metal_small_text_matches_coretext_reference, text_render_fx) {
    start_render(f, DE_GPU_METAL);
    const small_text_target targets[] = {
        {"font/tt-msdf", "NotoSans", DE_FONT_DATA "/NotoSans.ttf"},
        {"font/cff-msdf", "SourceCodePro", DE_FONT_DATA "/SourceCodePro.otf"}};
    const f32 scales[] = {1.0f, 1.5f, 2.0f};
    const f32 points[] = {10, 12, 14, 16, 24, 48};
    const de_vec2 origins[] = {{20, 100}, {20.37f, 100.5f}};
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_OUTPUT, 0, "small.background",
                                      black_clear_stage, NULL),
              DE_OK);
    const bool snap = false; /* DENG-1315: measured; snapping quads is worse than unsnapped MSDF. */
    double worst_ui = 0;
    u32 vanished_ui = 0;
    for (u32 t = 0; t < 2; ++t) {
        de_asset_id id = de_asset_id_from(targets[t].asset);
        f->scene_loads[t] = de_asset_load(f->fonts.assets, id, 0);
        ASSERT_EQ(de_asset_wait(f->fonts.assets, f->scene_loads[t], TEXT_WAIT), (int)DE_LOAD_READY);
        de_font handle = de_asset_font(f->fonts.assets, id);
        for (u32 s = 0; s < 3; ++s)
            for (u32 p = 0; p < 6; ++p)
                for (u32 o = 0; o < 2; ++o) {
                    const f32 size = points[p] * scales[s];
                    small_text_result r = small_text_case(f, handle, targets[t].file,
                                                          "Hamburg il1 0847 Wf", size, origins[o],
                                                          snap, snap);
                    printf("SMALLTEXT %s scale=%.1f pt=%g origin=%u mae=%.2f ink_mae=%.1f vanished=%u "
                           "mean_engine=%.2f mean_ref=%.2f\n",
                           targets[t].label, scales[s], points[p], o, r.mae, r.ink_mae, r.vanished,
                           r.mean_engine, r.mean_reference);
                    EXPECT_EQ(r.vanished, 0u);
                    EXPECT_TRUE(r.mae < (points[p] >= 48 ? 2.0f : 6.0f));
                    if (points[p] >= 12 && points[p] <= 16) {
                        if (r.mae > worst_ui) worst_ui = r.mae;
                        vanished_ui += r.vanished;
                    }
                }
    }
    EXPECT_TRUE(worst_ui < 6.0);
    EXPECT_EQ(vanished_ui, 0u);
    printf("SMALLTEXT worst 12-16pt mae=%.2f vanished=%u\n", worst_ui, vanished_ui);
    de__view_unregister_stage(f->r, black_clear_stage, NULL);
}
#endif
