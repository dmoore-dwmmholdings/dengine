/* test_text_metrics.c: de_ui_measure_text, the editor's text metrics with the game's fonts
 * (DENG-782). The fixture's live viewport is 400x100 with reference height 100 (scale 1). */
#include "ui_test_util.h"
#include "ui/layout/layout_internal.h"
#include "ui/widgets/advanced_internal.h"
#if defined(DE_UI_TEST_FONTS)
#include "../text/runtime_test_util.h"
static de_vec2 direct_size_dir(runtime_fx *fonts, const char *s, f32 size_px, f32 wrap,
                               de_text_dir direction) {
    de_text_style style = {.font = fonts->latin, .size_px = size_px};
    de_text_layout_desc d = {
        .utf8 = {s, strlen(s)}, .style = &style, .max_width = wrap, .direction = direction};
    de_text_layout *l = NULL;
    if (de_text_layout_build(fonts->t, &d, NULL, &l) != DE_OK)
        return (de_vec2){-1, -1};
    de_vec2 size = de_text_layout_size(l);
    de_text_layout_free(l);
    return size;
}
static de_vec2 direct_size(runtime_fx *fonts, const char *s, f32 size_px, f32 wrap) {
    return direct_size_dir(fonts, s, size_px, wrap, DE_DIR_AUTO);
}
#endif
TEST_F(ui_text_metrics, matches_the_text_widget_and_reports_lines, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    const char *s = "The quick brown fox wraps over multiple lines";
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->direction = DE_UI_COLUMN;
    de_entity text = ui_node(f, root);
    DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
    label->style.font = fonts.latin;
    label->style.size_px = 20;
    memcpy(label->text, s, strlen(s));
    de_ui_set_viewport(f->ui, 100, 100, (de_window_insets){0});
    ui_node_edit(f, text)->shrink = 0;
    ui_frame(f);
    de_text_style style = {.font = fonts.latin, .size_px = 20};
    de_ui_text_metrics m = {0};
    de_text_line lines[8] = {0};
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){.utf8 = {s, strlen(s)},
                                                            .style = &style,
                                                            .wrap_width = 100},
                                 lines, 8, &m),
              DE_OK);
    /* Node rects are rounded to whole pixels. */
    EXPECT_FLOAT_EQ(m.size.y, ui_rect(f, text).w, .5f);
    EXPECT_TRUE(m.size.x <= 100);
    EXPECT_FLOAT_EQ(m.scale, 1, 0);
    EXPECT_TRUE(m.line_count > 1);
    EXPECT_FLOAT_EQ(m.line_height * m.line_count, m.size.y, .001f);
    EXPECT_FALSE(m.overflow_x);
    EXPECT_FALSE(m.overflow_y);
    EXPECT_EQ(lines[0].byte_start, 0u);
    EXPECT_EQ(lines[m.line_count - 1].byte_end, (u32)strlen(s));
    for (u32 i = 1; i < m.line_count && i < 8; ++i)
        EXPECT_EQ(lines[i].byte_start, lines[i - 1].byte_end);
    /* No wrap: one line, the natural width. */
    ASSERT_EQ(de_ui_measure_text(
                  f->ui, &(de_ui_text_measure_desc){.utf8 = {s, strlen(s)}, .style = &style},
                  NULL, 0, &m),
              DE_OK);
    EXPECT_EQ(m.line_count, 1u);
    EXPECT_FLOAT_EQ(m.size.x, direct_size(&fonts, s, 20, 0).x, .001f);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_metrics, scale_default_size_and_overflow, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    const char *s = "Overflowing";
    de_text_style style = {.font = fonts.latin, .size_px = 20};
    de_ui_text_metrics m = {0};
    /* An explicit layout scale multiplies the size, as a preview at that scale lays it out. */
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){
                                     .utf8 = {s, strlen(s)}, .style = &style, .scale = 2},
                                 NULL, 0, &m),
              DE_OK);
    EXPECT_FLOAT_EQ(m.scale, 2, 0);
    de_vec2 big = direct_size(&fonts, s, 40, 0);
    EXPECT_FLOAT_EQ(m.size.x, big.x, .001f);
    EXPECT_FLOAT_EQ(m.size.y, big.y, .001f);
    /* size_px 0 is 16 px, as a DeUiText with no size. */
    de_text_style unsized = {.font = fonts.latin};
    ASSERT_EQ(de_ui_measure_text(
                  f->ui, &(de_ui_text_measure_desc){.utf8 = {s, strlen(s)}, .style = &unsized},
                  NULL, 0, &m),
              DE_OK);
    EXPECT_FLOAT_EQ(m.size.x, direct_size(&fonts, s, 16, 0).x, .001f);
    /* One word wider than the wrap width cannot break: overflow_x. A box lower than the
     * text: overflow_y. */
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){.utf8 = {s, strlen(s)},
                                                            .style = &style,
                                                            .wrap_width = 10,
                                                            .box_height = 5},
                                 NULL, 0, &m),
              DE_OK);
    EXPECT_TRUE(m.overflow_x);
    EXPECT_TRUE(m.overflow_y);
    EXPECT_TRUE(m.size.x > 10);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_metrics, invalid_arguments, ui_fx) {
    de_text_style style = {.size_px = 20};
    de_ui_text_metrics m = {0};
    de_ui_text_measure_desc d = {.utf8 = DE_STR("x"), .style = &style};
    EXPECT_EQ(de_ui_measure_text(NULL, &d, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_ui_measure_text(f->ui, NULL, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 1, &m), DE_ERR_INVALID_ARGUMENT);
    /* No text system attached to the UI. */
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
    d.wrap_width = NAN;
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
    d.wrap_width = 0;
    d.direction = (de_text_dir)7; /* DENG-1389 */
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
    d.direction = DE_DIR_AUTO;
    d.style = NULL;
    EXPECT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_ERR_INVALID_ARGUMENT);
}
/* DENG-585: de_ui_find_text_overflow lists the text nodes that do not fit their box, for the
 * editor's localization preview (DIDE-R193). */
#if defined(DE_UI_TEST_FONTS)
static de_entity overflow_label(ui_fx *f, runtime_fx *fonts, de_entity parent, const char *s,
                                f32 w, f32 h) {
    de_entity e = ui_node(f, parent);
    DeUiNode *n = ui_node_edit(f, e);
    if (w > 0)
        n->width = (de_ui_len){DE_UI_PX, w};
    if (h > 0)
        n->height = (de_ui_len){DE_UI_PX, h};
    n->shrink = 0;
    DeUiText *label = de_entity_add(f->world, e, f->ui->ids.text);
    label->style.font = fonts->latin;
    label->style.size_px = 20;
    memcpy(label->text, s, strlen(s));
    return e;
}
#endif
TEST_F(ui_text_metrics, finds_text_that_overflows_its_box, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->direction = DE_UI_COLUMN;
    /* Text wraps and breaks inside words, so only one glyph wider than its 6 px box gives
     * overflow_x. */
    de_entity wide = overflow_label(f, &fonts, root, "W", 6, 40);
    /* Auto-sized: fits. */
    de_entity fits = overflow_label(f, &fonts, root, "Fits", 0, 0);
    /* Wide enough, too low: overflow_y only. */
    de_entity low = overflow_label(f, &fonts, root, "Low", 300, 4);
    /* Hidden, and inside a hidden node: skipped. */
    de_entity hidden = overflow_label(f, &fonts, root, "Hidden overflowing text", 10, 4);
    ui_node_edit(f, hidden)->display = DE_UI_NONE;
    de_entity under = overflow_label(f, &fonts, hidden, "Under a hidden node", 10, 4);
    (void)under;
    /* Padding shrinks the content box: 300 px less 2 x 146 px padding is 8 px. */
    de_entity padded = overflow_label(f, &fonts, root, "W", 300, 40);
    ui_node_edit(f, padded)->padding[1] = (de_ui_len){DE_UI_PX, 146};
    ui_node_edit(f, padded)->padding[3] = (de_ui_len){DE_UI_PX, 146};
    ui_frame(f);

    de_ui_text_overflow found[8];
    memset(found, 0, sizeof found);
    u32 count = 99;
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, found, 8, &count), DE_OK);
    ASSERT_EQ(count, 3u);
    /* Pre-order: wide, low, padded. */
    EXPECT_EQ(found[0].entity.bits, wide.bits);
    EXPECT_TRUE(found[0].overflow_x);
    EXPECT_FLOAT_EQ(found[0].box_size.x, 6, .5f);
    EXPECT_TRUE(found[0].text_size.x > 6);
    EXPECT_EQ(found[1].entity.bits, low.bits);
    EXPECT_FALSE(found[1].overflow_x);
    EXPECT_TRUE(found[1].overflow_y);
    EXPECT_FLOAT_EQ(found[1].box_size.y, 4, .5f);
    EXPECT_TRUE(found[1].text_size.y > 4);
    EXPECT_EQ(found[2].entity.bits, padded.bits);
    EXPECT_TRUE(found[2].overflow_x);
    EXPECT_FLOAT_EQ(found[2].box_size.x, 8, .5f);
    for (u32 i = 0; i < count; ++i)
        EXPECT_TRUE(found[i].entity.bits != fits.bits);

    /* Capacity: the full count, the first entries written. */
    memset(found, 0, sizeof found);
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, found, 1, &count), DE_OK);
    EXPECT_EQ(count, 3u);
    EXPECT_EQ(found[0].entity.bits, wide.bits);
    EXPECT_EQ(found[1].entity.bits, 0u);
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, NULL, 0, &count), DE_OK);
    EXPECT_EQ(count, 3u);
    /* A subtree root. */
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, low, found, 8, &count), DE_OK);
    EXPECT_EQ(count, 1u);
    EXPECT_EQ(found[0].entity.bits, low.bits);
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, fits, found, 8, &count), DE_OK);
    EXPECT_EQ(count, 0u);

    /* Longer text after a relayout (as pseudo-localization makes it): it wraps into more lines
     * than its fixed 30 px height holds. */
    DeUiText *label = de_entity_get(f->world, fits, f->ui->ids.text);
    ui_node_edit(f, fits)->width = (de_ui_len){DE_UI_PX, 50};
    ui_node_edit(f, fits)->height = (de_ui_len){DE_UI_PX, 30};
    memcpy(label->text, "[Fiiits !!!]", 13);
    ui_frame(f);
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, fits, found, 8, &count), DE_OK);
    EXPECT_EQ(count, 1u);
    EXPECT_TRUE(found[0].overflow_y);

    de_entity stray = ui_node(f, (de_entity){0}); /* not laid out yet */
    EXPECT_EQ(de_ui_find_text_overflow(f->ui, stray, found, 8, &count), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, NULL, 1, &count),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, found, 8, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_ui_find_text_overflow(NULL, (de_entity){0}, found, 8, &count),
              DE_ERR_INVALID_ARGUMENT);
    f->ui->desc.text = NULL;
    EXPECT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, found, 8, &count),
              DE_ERR_INVALID_ARGUMENT);
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
/* DENG-1221: a world-panel root is laid out at scale 1, so its text is measured at scale 1 even
 * while the screen scale is 2. */
TEST_F(ui_text_metrics, world_panel_text_overflow_ignores_screen_scale, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_component panel = de_component_find(f->world, "DeUiWorldPanel");
    ASSERT_TRUE(panel.id);
    de_entity root = ui_node(f, (de_entity){0});
    *(DeUiWorldPanel *)de_entity_add(f->world, root, panel) =
        (DeUiWorldPanel){.size_m = {2, 1}, .pixels_per_meter = 100};
    /* A label whose box is 2 px wider than its text at scale 1. */
    de_text_style style = {.font = fonts.latin, .size_px = 20};
    de_ui_text_metrics m = {0};
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){.utf8 = DE_STR("World"),
                                                            .style = &style,
                                                            .scale = 1},
                                 NULL, 0, &m),
              DE_OK);
    (void)overflow_label(f, &fonts, root, "World", ceilf(m.size.x) + 2, 40);
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, "2"), DE_OK);
    ui_frame(f);
    EXPECT_FLOAT_EQ(f->ui->scale, 2, .001f);
    de_ui_text_overflow found[4];
    u32 count = 99;
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, root, found, 4, &count), DE_OK);
    EXPECT_EQ(count, 0u);
    ASSERT_EQ(de_ui_find_text_overflow(f->ui, (de_entity){0}, found, 4, &count), DE_OK);
    EXPECT_EQ(count, 0u);
    ASSERT_EQ(de_cvar_set(f->ui->scale_cvar, "1"), DE_OK);
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_metrics, auto_width_text_in_row_fits_content_when_centered, ui_fx) {
    /* DENG-1378: centered or end-aligned text was laid out as wide as the row, so an AUTO box
     * holding it filled the row and pushed its siblings away. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    f32 reference = 0;
    for (u32 align = 0; align < 3; ++align) {
        de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root),
                  text = ui_node(f, box), sib = ui_node(f, root);
        ui_node_edit(f, root)->direction = DE_UI_ROW;
        ui_node_edit(f, sib)->width = (de_ui_len){DE_UI_PX, 40};
        DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
        label->style.font = fonts.latin;
        label->style.size_px = 20;
        label->align = (de_text_align)align; /* START, CENTER, END */
        memcpy(label->text, "Caption", 7);
        ui_frame(f);
        f32 width = ui_rect(f, box).z;
        if (!align)
            reference = width;
        EXPECT_TRUE(reference > 0.f && reference < 200.f);
        /* Aligned text can measure a fraction wider; the box rounds each width up (DENG-1438). */
        EXPECT_FLOAT_EQ(width, reference, 1.f);
        EXPECT_FLOAT_EQ(ui_rect(f, sib).x, reference, 1.f);
    }
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_metrics, auto_height_follows_text_squeezed_in_percent_width_row, ui_fx) {
    /* DENG-1380: a percent-width row measured its AUTO height from text at the full content width.
     * A fixed sibling then squeezed the text onto more lines and it overflowed the box. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_ui_set_viewport(f->ui, 400, 100, (de_window_insets){0});
    const char *s = "The quick brown fox wraps over multiple lines of text here";
    for (u32 v = 0; v < 4; ++v) {
        de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root),
                  text = ui_node(f, box), sib = ui_node(f, box);
        ui_node_edit(f, root)->direction = DE_UI_COLUMN;
        ui_node_edit(f, root)->align_items = DE_UI_ALIGN_START;
        DeUiNode *b = ui_node_edit(f, box);
        b->direction = DE_UI_ROW;
        b->shrink = 0;
        b->width = (de_ui_len){DE_UI_PERCENT, 60};
        if (v & 1)
            b->gap = 10;
        ui_node_edit(f, sib)->width = (de_ui_len){DE_UI_PX, 100};
        ui_node_edit(f, sib)->height = (de_ui_len){DE_UI_PX, 10};
        if (v & 2)
            ui_node_edit(f, text)->width = (de_ui_len){DE_UI_PERCENT, 100};
        DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
        label->style.font = fonts.latin;
        label->style.size_px = 20;
        memcpy(label->text, s, strlen(s));
        ui_frame(f);
        de_vec4 outer = ui_rect(f, box), t = ui_rect(f, text);
        de_text_style style = {.font = fonts.latin, .size_px = 20};
        de_ui_text_metrics m = {0};
        ASSERT_EQ(de_ui_measure_text(f->ui,
                                     &(de_ui_text_measure_desc){.utf8 = {s, strlen(s)},
                                                                .style = &style,
                                                                .wrap_width = t.z},
                                     NULL, 0, &m),
                  DE_OK);
        EXPECT_TRUE(t.z < 200.f);
        EXPECT_TRUE(m.line_count > 1);
        EXPECT_TRUE(outer.w + .5f >= m.size.y);
        ui_node_edit(f, root)->display = DE_UI_NONE;
    }
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
#if defined(DE_UI_TEST_FONTS)
/* A row that cannot fit its items: `leaves` text leaves, the next level and a fixed sibling. */
static void nested_squeezed_rows(ui_fx *f, runtime_fx *fonts, de_entity parent, u32 depth,
                                 u32 leaves) {
    const char *s = "The quick brown fox wraps over multiple lines";
    de_entity row = ui_node(f, parent);
    ui_node_edit(f, row)->direction = DE_UI_ROW;
    for (u32 i = 0; i < leaves; ++i) {
        de_entity text = ui_node(f, row);
        DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
        label->style.font = fonts->latin;
        label->style.size_px = 16;
        memcpy(label->text, s, strlen(s));
    }
    if (depth > 1)
        nested_squeezed_rows(f, fonts, row, depth - 1, leaves);
    de_entity sib = ui_node(f, row);
    ui_node_edit(f, sib)->width = (de_ui_len){DE_UI_PX, 40};
    ui_node_edit(f, sib)->height = (de_ui_len){DE_UI_PX, 10};
}
/* Text layouts built by the first layout pass of the tree, and by a second unchanged one. */
static u64 nested_squeezed_text_calls(ui_fx *f, runtime_fx *fonts, u32 depth, u32 leaves,
                                      u64 *second_frame) {
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->direction = DE_UI_COLUMN;
    nested_squeezed_rows(f, fonts, root, depth, leaves);
    u64 before = f->ui->text_measure_calls;
    ui_frame(f);
    u64 first = f->ui->text_measure_calls - before;
    before = f->ui->text_measure_calls;
    ui_frame(f);
    *second_frame = f->ui->text_measure_calls - before;
    ui_node_edit(f, root)->display = DE_UI_NONE;
    ui_frame(f);
    return first;
}
#endif
TEST_F(ui_text_metrics, nested_squeezed_rows_shape_text_linearly_in_leaves, ui_fx) {
    /* DENG-1399: measure and measure_assigned evicted each other from a one-entry cache, so each
     * level of nested squeezed rows re-measured its whole subtree, and text was shaped again at
     * widths it had already been shaped at. Each node now keeps a few results and its text sizes
     * by width: the count grows linearly with the leaves and an unchanged frame shapes nothing. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_ui_set_viewport(f->ui, 400, 100, (de_window_insets){0});
    const u32 depth = 4;
    u64 calls[3] = {0};
    for (u32 i = 0; i < 3; ++i) {
        const u32 leaves = 2u << i;
        u64 second = 1;
        calls[i] = nested_squeezed_text_calls(f, &fonts, depth, leaves, &second);
        EXPECT_EQ(second, 0u);
        EXPECT_TRUE(calls[i] >= (u64)depth * leaves);
        /* Each level's squeeze measures its subtree at new widths, so a leaf is shaped at a few
         * distinct widths per level above it, each once. */
        EXPECT_TRUE(calls[i] <= (u64)leaves * depth * (1u << depth));
    }
    /* Doubling the leaves about doubles the layouts built (the slack covers cache evictions). */
    EXPECT_TRUE(calls[1] <= 2 * calls[0] + depth * 2);
    EXPECT_TRUE(calls[2] <= 2 * calls[1] + depth * 2);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
#if defined(DE_UI_TEST_FONTS)
/* Text layouts built and nodes measured by the first layout pass of `depth` nested rows. */
static u64 nested_depth_calls(ui_fx *f, runtime_fx *fonts, u32 depth, u32 *nodes) {
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->direction = DE_UI_COLUMN;
    nested_squeezed_rows(f, fonts, root, depth, 1);
    u64 before = f->ui->text_measure_calls;
    ui_frame(f);
    u64 calls = f->ui->text_measure_calls - before;
    *nodes = de_ui_get_layout_stats(f->ui).nodes_measured;
    ui_node_edit(f, root)->display = DE_UI_NONE;
    ui_frame(f);
    return calls;
}
#endif
TEST_F(ui_text_metrics, nested_squeezed_rows_measure_linearly_in_depth, ui_fx) {
    /* DENG-1445: a squeezed row measured each child in full at the row's width and again at the
     * squeezed width, and each full measure squeezed the child's own rows, so a leaf under d
     * squeezed rows was measured at about 2^d widths. At this viewport depth 7 built 829 text
     * layouts and measured nodes 2163 times. A row's flex bases now need widths only, which
     * never squeeze, and a text leaf reuses its size at any width its lines still fit: about one
     * text layout per leaf, and node measures bounded by a small multiple of depth^2. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_ui_set_viewport(f->ui, 1000, 100, (de_window_insets){0});
    u64 calls[9] = {0};
    u32 nodes[9] = {0};
    for (u32 depth = 1; depth <= 8; ++depth)
        calls[depth] = nested_depth_calls(f, &fonts, depth, &nodes[depth]);
    for (u32 depth = 1; depth <= 8; ++depth) {
        /* One text leaf per level: text layouts grow linearly with the depth. */
        EXPECT_TRUE(calls[depth] >= depth);
        EXPECT_TRUE(calls[depth] <= 6u * depth);
        EXPECT_TRUE(nodes[depth] <= 12u * depth * depth);
    }
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
static u32 title_nodes(void *user) {
    (void)user;
    return 1;
}
static void title_node(void *user, u32 i, de_ui_graph_node *out) {
    (void)user;
    (void)i;
    *out = (de_ui_graph_node){.position = {0, 0}, .inputs = 1, .outputs = 1};
}
static void title_text(void *user, u32 i, char *text, u32 capacity) {
    (void)user;
    (void)i;
    snprintf(text, capacity, "%s", "A node title long enough to wrap onto several lines");
}
TEST_F(ui_text_metrics, node_graph_title_label_is_as_tall_as_its_text, ui_fx) {
    /* DENG-1379: the title label was fixed at HEADER - 8 (16) graph units high, so a taller or
     * wrapped title was clipped. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_entity root = ui_node(f, (de_entity){0}), canvas = ui_node(f, root);
    DeUiNode *cn = ui_node_edit(f, canvas);
    cn->width = (de_ui_len){DE_UI_PX, 300};
    cn->height = (de_ui_len){DE_UI_PX, 80};
    DeUiText *style = de_entity_add(f->world, canvas, f->ui->ids.text);
    style->style.font = fonts.latin;
    style->style.size_px = 20;
    ASSERT_TRUE(de_entity_add(f->world, canvas, f->ui->advanced->node_graph));
    de_ui_node_graph_source src = {.node_count = title_nodes, .node = title_node,
                                   .title = title_text};
    ASSERT_EQ(de_ui_node_graph_set_source(f->ui, canvas, &src), DE_OK);
    ui_frame(f);
    ui_frame(f);
    de_entity label = {0};
    for (de_entity c = de_entity_children_first(f->world, canvas); c.bits;
         c = de_entity_children_next(f->world, c))
        if (de_entity_get_const(f->world, c, f->ui->advanced->graph_label))
            label = c;
    ASSERT_TRUE(label.bits);
    de_vec4 r = ui_rect(f, label);
    const DeUiText *t = de_entity_get_const(f->world, label, f->ui->ids.text);
    ASSERT_TRUE(t && t->text[0]);
    de_text_style ts = t->style;
    de_ui_text_metrics m = {0};
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){.utf8 = {t->text, strlen(t->text)},
                                                            .style = &ts,
                                                            .wrap_width = r.z,
                                                            .scale = 1},
                                 NULL, 0, &m),
              DE_OK);
    EXPECT_TRUE(m.line_count > 1);
    EXPECT_TRUE(r.w + .5f >= m.size.y);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
static void long_title_text(void *user, u32 i, char *text, u32 capacity) {
    (void)user;
    (void)i;
    snprintf(text, capacity, "%s",
             "An exceptionally long node title that keeps going and going until it has to wrap "
             "onto at least three separate lines of the header");
}
TEST_F(ui_text_metrics, node_graph_long_title_header_grows_and_ports_follow, ui_fx) {
    /* DENG-1383: a title that wraps to 3+ lines grows the header (DENG-1379); the first port row,
     * the node body and the port hit areas must start below it, not under the wrapped title. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_entity root = ui_node(f, (de_entity){0}), canvas = ui_node(f, root);
    DeUiNode *cn = ui_node_edit(f, canvas);
    cn->width = (de_ui_len){DE_UI_PX, 300};
    cn->height = (de_ui_len){DE_UI_PX, 90};
    DeUiText *style = de_entity_add(f->world, canvas, f->ui->ids.text);
    style->style.font = fonts.latin;
    style->style.size_px = 13;
    ASSERT_TRUE(de_entity_add(f->world, canvas, f->ui->advanced->node_graph));
    de_ui_node_graph_source src = {.node_count = title_nodes, .node = title_node,
                                   .title = long_title_text};
    ASSERT_EQ(de_ui_node_graph_set_source(f->ui, canvas, &src), DE_OK);
    ui_frame(f);
    ui_frame(f);
    de_entity label = {0};
    for (de_entity c = de_entity_children_first(f->world, canvas); c.bits;
         c = de_entity_children_next(f->world, c))
        if (de_entity_get_const(f->world, c, f->ui->advanced->graph_label))
            label = c;
    ASSERT_TRUE(label.bits);
    const DeUiText *t = de_entity_get_const(f->world, label, f->ui->ids.text);
    ASSERT_TRUE(t && t->text[0]);
    de_text_style ts = t->style;
    de_vec4 lr = ui_rect(f, label), cr = ui_rect(f, canvas);
    de_ui_text_metrics m = {0};
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){.utf8 = {t->text, strlen(t->text)},
                                                            .style = &ts,
                                                            .wrap_width = lr.z,
                                                            .scale = 1},
                                 NULL, 0, &m),
              DE_OK);
    EXPECT_TRUE(m.line_count >= 3);
    /* The title is taller than the 16-unit default, and the header grew past the default 24. */
    EXPECT_TRUE(lr.w > 16.f + .5f);
    const f32 header_bottom = (lr.y - cr.y) + lr.w + 4.f; /* the label sits 4 units below the top */
    EXPECT_TRUE(header_bottom > 24.f);
    /* The first port row (rows are 20 units, the port at its middle) starts at the header bottom:
     * the old position, inside the header, is no longer a port... */
    const f32 x = cr.x;
    de_ui_graph_hit old = de_ui_node_graph_hit_test(f->ui, canvas, (de_vec2){x, cr.y + 34.f}, false);
    EXPECT_TRUE(old.kind != DE_UI_GRAPH_HIT_INPUT);
    /* ...and the port sits at header bottom + half a row, so the row top is not above the header. */
    de_ui_graph_hit now = de_ui_node_graph_hit_test(
        f->ui, canvas, (de_vec2){x, cr.y + header_bottom + 10.f}, false);
    EXPECT_EQ(now.kind, (u32)DE_UI_GRAPH_HIT_INPUT);
    EXPECT_EQ(now.node, 0u);
    EXPECT_EQ(now.port, 0u);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_metrics, rtl_node_measures_in_its_draw_direction, ui_fx) {
    /* DENG-1389: text that starts with a strong LTR character resolved LTR under DE_DIR_AUTO
     * while an RTL node draws it with DE_DIR_RTL. Bidi run edges kern differently, so an AUTO
     * box measured narrower than the drawn line and wrapped its last word. */
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    const char *s = "Ty, AV.";
    const de_vec2 rtl = direct_size_dir(&fonts, s, 20, 0, DE_DIR_RTL),
                  ltr = direct_size_dir(&fonts, s, 20, 0, DE_DIR_AUTO);
    ASSERT_TRUE(rtl.x > 0 && ltr.x > 0);
    /* The test needs a string whose RTL and AUTO widths differ. */
    ASSERT_TRUE(fabsf(rtl.x - ltr.x) > .5f);
    /* de_ui_measure_text takes the direction. */
    de_text_style style = {.font = fonts.latin, .size_px = 20};
    de_ui_text_metrics m = {0};
    de_ui_text_measure_desc d = {.utf8 = {s, strlen(s)}, .style = &style, .scale = 1};
    ASSERT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_OK);
    EXPECT_FLOAT_EQ(m.size.x, ltr.x, .001f);
    d.direction = DE_DIR_RTL;
    ASSERT_EQ(de_ui_measure_text(f->ui, &d, NULL, 0, &m), DE_OK);
    EXPECT_FLOAT_EQ(m.size.x, rtl.x, .001f);
    /* An AUTO box around the text of an RTL node is as wide as the RTL line. (DENG-1438: the
     * box is the width rounded up, so the text does not wrap.) */
    de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root), text = ui_node(f, box);
    ui_node_edit(f, root)->direction = DE_UI_ROW;
    DeUiText *label = de_entity_add(f->world, text, f->ui->ids.text);
    label->style.font = fonts.latin;
    label->style.size_px = 20;
    memcpy(label->text, s, strlen(s));
    ui_frame(f);
    EXPECT_FLOAT_EQ(ui_rect(f, box).z, ceilf(ltr.x), .001f);
    EXPECT_FLOAT_EQ(de_ui__measure_text(f->ui, text, (de_vec2){ui_rect(f, text).z, 0}).y, ltr.y, .5f);
    /* An ancestor's DeUiDirection changes the measure in the same pass (DENG-1388). */
    DeUiDirection *dir = de_entity_add(f->world, root, f->ui->ids.direction);
    dir->direction = DE_UI_DIRECTION_RTL;
    ui_frame(f);
    EXPECT_FLOAT_EQ(ui_rect(f, box).z, ceilf(rtl.x), .001f);
    EXPECT_FLOAT_EQ(de_ui__measure_text(f->ui, text, (de_vec2){ui_rect(f, text).z, 0}).y, rtl.y, .5f);
    /* The UI direction does too. */
    de_entity_remove(f->world, root, f->ui->ids.direction);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    EXPECT_FLOAT_EQ(ui_rect(f, box).z, ceilf(rtl.x), .001f);
    EXPECT_FLOAT_EQ(de_ui__measure_text(f->ui, text, (de_vec2){ui_rect(f, text).z, 0}).y, rtl.y, .5f);
    const u32 index = de_ui__find(f->ui, box);
    ASSERT_TRUE(index != DE_UI_NONE_INDEX);
    EXPECT_FLOAT_EQ(f->ui->records[index].intrinsic.x, ceilf(rtl.x), .001f);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_INHERIT);
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
