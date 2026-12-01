/* test_text_valign.c: DeUiText.valign and the padded text box (DENG-1234, Playfoil PFL-161).
 * The fixture's live viewport is 400x100 with reference height 100 (scale 1). */
#include "ui_test_util.h"
#include "ui/render/draw_list.h"
#if defined(DE_UI_TEST_FONTS)
#include "../text/runtime_test_util.h"
#endif
/* A 200x80 node at (0, 0), under a root that fills the viewport, with padding (top, right,
 * bottom, left) and a border. */
static de_entity padded_node(ui_fx *f, f32 top, f32 right, f32 bottom, f32 left, f32 border) {
    de_entity root = ui_node(f, (de_entity){0});
    ui_node_edit(f, root)->align_items = DE_UI_ALIGN_START;
    de_entity e = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, e);
    n->width = (de_ui_len){DE_UI_PX, 200};
    n->height = (de_ui_len){DE_UI_PX, 80};
    n->shrink = 0;
    n->padding[0] = (de_ui_len){DE_UI_PX, top};
    n->padding[1] = (de_ui_len){DE_UI_PX, right};
    n->padding[2] = (de_ui_len){DE_UI_PX, bottom};
    n->padding[3] = (de_ui_len){DE_UI_PX, left};
    DeUiStyle *s = de_entity_add(f->world, e, f->ui->ids.style);
    *s = (DeUiStyle){.border_width = border, .opacity = 1, .text_color = {1, 1, 1, 1}};
    return e;
}
static const de_ui_record *record_of(ui_fx *f, de_entity e) {
    u32 index = de_ui__find(f->ui, e);
    ASSERT_TRUE(index != DE_UI_NONE_INDEX);
    return &f->ui->records[index];
}
TEST_F(ui_text_valign, default_box_is_the_rect_and_others_apply_padding, ui_fx) {
    de_entity e = padded_node(f, 10, 20, 30, 40, 2);
    ui_frame(f);
    const de_vec4 rect = ui_rect(f, e);
    expect_rect(rect, 0, 0, 200, 80);
    const de_ui_record *record = record_of(f, e);
    de_vec4 box = de_ui__text_box(f->ui, record, rect, DE_UI_VALIGN_DEFAULT);
    EXPECT_TRUE(memcmp(&box, &rect, sizeof box) == 0);
    /* Padding plus the border on every side: the box layout gives the node's children. */
    const de_ui_valign modes[] = {DE_UI_VALIGN_TOP, DE_UI_VALIGN_CENTER, DE_UI_VALIGN_BOTTOM};
    for (u32 i = 0; i < 3; ++i) {
        box = de_ui__text_box(f->ui, record, rect, modes[i]);
        EXPECT_FLOAT_EQ(box.x, 42, 0);
        EXPECT_FLOAT_EQ(box.y, 12, 0);
        EXPECT_FLOAT_EQ(box.z, 200 - 42 - 22, 0);
        EXPECT_FLOAT_EQ(box.w, 80 - 12 - 32, 0);
    }
    /* Padding larger than the rect clamps the box to zero size. */
    ui_node_edit(f, e)->padding[0] = (de_ui_len){DE_UI_PX, 100};
    ui_frame(f);
    expect_rect(ui_rect(f, e), 0, 0, 200, 80);
    box = de_ui__text_box(f->ui, record, rect, DE_UI_VALIGN_TOP);
    EXPECT_FLOAT_EQ(box.w, 0, 0);
}
TEST(ui_text_valign, origin_for_each_mode) {
    const de_vec4 box = {42, 12, 136, 36};
    const de_vec2 size = {50, 15};
    de_vec2 o = de_ui__text_origin(box, size, DE_UI_VALIGN_DEFAULT);
    EXPECT_FLOAT_EQ(o.x, 42, 0);
    EXPECT_FLOAT_EQ(o.y, 12, 0);
    o = de_ui__text_origin(box, size, DE_UI_VALIGN_TOP);
    EXPECT_FLOAT_EQ(o.x, 42, 0);
    EXPECT_FLOAT_EQ(o.y, 12, 0);
    /* 21 free pixels: 10 above (rounded down) and 11 below. */
    o = de_ui__text_origin(box, size, DE_UI_VALIGN_CENTER);
    EXPECT_FLOAT_EQ(o.x, 42, 0);
    EXPECT_FLOAT_EQ(o.y, 22, 0);
    o = de_ui__text_origin(box, size, DE_UI_VALIGN_BOTTOM);
    EXPECT_FLOAT_EQ(o.y, 33, 0);
    EXPECT_TRUE(o.y + size.y <= box.y + box.w);
    /* A fractional text height stays inside the box and on a whole pixel. */
    o = de_ui__text_origin(box, (de_vec2){50, 15.5f}, DE_UI_VALIGN_BOTTOM);
    EXPECT_FLOAT_EQ(o.y, 32, 0);
    o = de_ui__text_origin(box, (de_vec2){50, 15.5f}, DE_UI_VALIGN_CENTER);
    EXPECT_FLOAT_EQ(o.y, 22, 0);
    /* Text taller than the box overflows evenly (CENTER) or upwards (BOTTOM). */
    o = de_ui__text_origin(box, (de_vec2){50, 56}, DE_UI_VALIGN_CENTER);
    EXPECT_FLOAT_EQ(o.y, 2, 0);
    o = de_ui__text_origin(box, (de_vec2){50, 56}, DE_UI_VALIGN_BOTTOM);
    EXPECT_FLOAT_EQ(o.y, -8, 0);
    o = de_ui__text_origin(box, (de_vec2){50, 56}, DE_UI_VALIGN_TOP);
    EXPECT_FLOAT_EQ(o.y, 12, 0);
}
TEST_F(ui_text_valign, valign_is_reflected, ui_fx) {
    const de_type_desc *info = de_type_get(f->types, de_type_find(f->types, "DeUiText"));
    ASSERT_TRUE(info != NULL);
    bool found = false;
    for (u32 i = 0; i < info->field_count; ++i)
        if (!strcmp(info->fields[i].name, "valign")) {
            found = true;
            EXPECT_EQ(info->fields[i].offset, (u32)offsetof(DeUiText, valign));
        }
    EXPECT_TRUE(found);
}
#if defined(DE_UI_TEST_FONTS)
/* The distance glyph quads reach past the glyph box: the SDF spread at these sizes (the
 * label's quads start 2.5 pixels left of the rect with DEFAULT placement). */
#define GLYPH_PAD 4.f
typedef struct text_bounds {
    u32 count;
    f32 min_x, min_y, max_x, max_y;
} text_bounds;
static text_bounds glyph_bounds(ui_fx *f) {
    const struct de_ui_render *r = f->ui->render;
    text_bounds b = {0, INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (u32 i = 0; i < r->build.count; ++i) {
        const de_ui_gpu_quad *q = &r->build.commands[i].gpu;
        if (q->kind != DE_UI_QUAD_TEXT)
            continue;
        ++b.count;
        b.min_x = fminf(b.min_x, q->rect.x);
        b.min_y = fminf(b.min_y, q->rect.y);
        b.max_x = fmaxf(b.max_x, q->rect.x + q->rect.z);
        b.max_y = fmaxf(b.max_y, q->rect.y + q->rect.w);
    }
    return b;
}
static text_bounds frame_with(ui_fx *f, de_entity e, de_ui_valign valign) {
    ((DeUiText *)de_entity_get(f->world, e, f->ui->ids.text))->valign = valign;
    ui_frame(f);
    return glyph_bounds(f);
}
#endif
TEST_F(ui_text_valign, tall_button_label_is_centred_in_the_padded_box, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    /* The default button style's padding [8, 16] and border 1, on an 80 pixel tall button. */
    de_entity e = padded_node(f, 8, 16, 8, 16, 1);
    const char *s = "Play";
    DeUiText *label = de_entity_add(f->world, e, f->ui->ids.text);
    label->style.font = fonts.latin;
    label->style.size_px = 20;
    memcpy(label->text, s, strlen(s));
    const text_bounds legacy = frame_with(f, e, DE_UI_VALIGN_DEFAULT);
    ASSERT_TRUE(legacy.count > 0u);
    const de_vec4 rect = ui_rect(f, e);
    const de_vec4 box = de_ui__text_box(f->ui, record_of(f, e), rect, DE_UI_VALIGN_CENTER);
    expect_rect(box, 17, 9, 166, 62);
    de_ui_text_metrics m = {0};
    de_text_style style = {.font = fonts.latin, .size_px = 20};
    ASSERT_EQ(de_ui_measure_text(f->ui,
                                 &(de_ui_text_measure_desc){
                                     .utf8 = {s, strlen(s)}, .style = &style, .wrap_width = box.z},
                                 NULL, 0, &m),
              DE_OK);
    ASSERT_TRUE(m.size.y > 0 && m.size.y < box.w);
    const f32 free = box.w - m.size.y;

    const text_bounds top = frame_with(f, e, DE_UI_VALIGN_TOP);
    const text_bounds center = frame_with(f, e, DE_UI_VALIGN_CENTER);
    const text_bounds bottom = frame_with(f, e, DE_UI_VALIGN_BOTTOM);
    ASSERT_EQ(top.count, legacy.count);
    ASSERT_EQ(center.count, legacy.count);
    ASSERT_EQ(bottom.count, legacy.count);
    /* DEFAULT ignores padding and border: its glyphs sit as far from the rect's corner as TOP's
     * sit from the content box's corner. */
    EXPECT_FLOAT_EQ(legacy.min_x - rect.x, top.min_x - box.x, .001f);
    EXPECT_FLOAT_EQ(legacy.min_y - rect.y, top.min_y - box.y, .001f);
    EXPECT_FLOAT_EQ(top.min_x - legacy.min_x, 17, .001f);
    EXPECT_FLOAT_EQ(top.min_y - legacy.min_y, 9, .001f);
    /* Each mode moves the whole label down by the origin offset, and nothing else. */
    EXPECT_FLOAT_EQ(center.min_y - top.min_y, floorf(free * .5f), .001f);
    EXPECT_FLOAT_EQ(bottom.min_y - top.min_y, floorf(free), .001f);
    EXPECT_FLOAT_EQ(center.min_x, top.min_x, .001f);
    EXPECT_FLOAT_EQ(bottom.min_x, top.min_x, .001f);
    EXPECT_FLOAT_EQ(center.max_y - center.min_y, top.max_y - top.min_y, .001f);
    /* The line box of every mode is inside the content box; the centred one is within one
     * pixel of the middle. */
    const de_ui_valign modes[] = {DE_UI_VALIGN_TOP, DE_UI_VALIGN_CENTER, DE_UI_VALIGN_BOTTOM};
    const text_bounds all[] = {top, center, bottom};
    for (u32 i = 0; i < 3; ++i) {
        const de_vec2 o = de_ui__text_origin(box, m.size, modes[i]);
        EXPECT_TRUE(o.x == box.x && o.y >= box.y && o.y + m.size.y <= box.y + box.w);
        /* Glyph quads extend past the glyphs by the SDF margin (GLYPH_PAD). */
        EXPECT_TRUE(all[i].min_x >= box.x - GLYPH_PAD);
        EXPECT_TRUE(all[i].max_x <= box.x + box.z + GLYPH_PAD);
        EXPECT_TRUE(all[i].min_y >= o.y - GLYPH_PAD);
        EXPECT_TRUE(all[i].max_y <= o.y + m.size.y + GLYPH_PAD);
    }
    const de_vec2 origin = de_ui__text_origin(box, m.size, DE_UI_VALIGN_CENTER);
    EXPECT_FLOAT_EQ(origin.y + m.size.y * .5f, box.y + box.w * .5f, 1);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
TEST_F(ui_text_valign, padded_text_wraps_at_the_content_width, ui_fx) {
#if defined(DE_UI_TEST_FONTS)
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    f->ui->desc.text = fonts.t;
    de_entity e = padded_node(f, 4, 40, 4, 40, 0);
    const char *s = "The quick brown fox jumps over";
    DeUiText *label = de_entity_add(f->world, e, f->ui->ids.text);
    label->style.font = fonts.latin;
    label->style.size_px = 16;
    memcpy(label->text, s, strlen(s));
    const text_bounds top = frame_with(f, e, DE_UI_VALIGN_TOP);
    ASSERT_TRUE(top.count > 0u);
    const de_vec4 box = de_ui__text_box(f->ui, record_of(f, e), ui_rect(f, e), DE_UI_VALIGN_TOP);
    EXPECT_FLOAT_EQ(box.z, 120, 0);
    EXPECT_TRUE(top.min_x >= box.x - GLYPH_PAD);
    EXPECT_TRUE(top.max_x <= box.x + box.z + GLYPH_PAD);
    /* Wrapped at 120, not at the rect's 200: more than one line. */
    EXPECT_TRUE(top.max_y - top.min_y > 2 * 16);
    f->ui->desc.text = NULL;
    runtime_fx_teardown(&fonts);
#else
    SKIP("font cooker disabled");
#endif
}
