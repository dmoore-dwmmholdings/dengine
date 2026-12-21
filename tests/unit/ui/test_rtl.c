/* DENG-1355: layout direction and RTL mirroring. Runtime checks of the mirrored rects and
 * widget draw commands; no goldens. The viewport is 400x100 at scale 1. */
#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/widgets/widgets_internal.h"
#include "ui/render/draw_list.h"
#include "../input/input_test_util.h"
static de_entity row_of_three(ui_fx *f, de_entity children[3]) {
    de_entity root = ui_node(f, (de_entity){0});
    for (u32 i = 0; i < 3; ++i) {
        children[i] = ui_node(f, root);
        ui_node_edit(f, children[i])->width = (de_ui_len){DE_UI_PX, 50};
    }
    return root;
}
static DeUiDirection *direction(ui_fx *f, de_entity e) {
    if (!de_entity_has(f->world, e, f->ui->ids.direction))
        (void)de_entity_add(f->world, e, f->ui->ids.direction);
    return de_entity_get(f->world, e, f->ui->ids.direction);
}
TEST_F(ui_rtl, flex_row_reverses_and_ltr_is_unchanged, ui_fx) {
    de_entity c[3];
    de_entity root = row_of_three(f, c);
    ui_frame(f);
    expect_rect(ui_rect(f, c[0]), 0, 0, 50, 100);
    expect_rect(ui_rect(f, c[2]), 100, 0, 50, 100);
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, c[0]));
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    EXPECT_EQ(de_ui_get_direction(f->ui), DE_UI_DIRECTION_RTL);
    EXPECT_EQ(de_ui_resolved_direction(f->ui), DE_UI_DIRECTION_RTL);
    ui_frame(f);
    expect_rect(ui_rect(f, root), 0, 0, 400, 100);
    expect_rect(ui_rect(f, c[0]), 350, 0, 50, 100);
    expect_rect(ui_rect(f, c[1]), 300, 0, 50, 100);
    expect_rect(ui_rect(f, c[2]), 250, 0, 50, 100);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, c[1]));
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, c[1]));
    /* END justification mirrors to the left edge. */
    ui_node_edit(f, root)->justify = DE_UI_ALIGN_END;
    ui_frame(f);
    expect_rect(ui_rect(f, c[0]), 100, 0, 50, 100);
    expect_rect(ui_rect(f, c[2]), 0, 0, 50, 100);
    /* ROW_REVERSE under RTL runs left to right. */
    DeUiNode *n = ui_node_edit(f, root);
    n->justify = DE_UI_ALIGN_START;
    n->direction = DE_UI_ROW_REVERSE;
    ui_frame(f);
    expect_rect(ui_rect(f, c[0]), 0, 0, 50, 100);
    expect_rect(ui_rect(f, c[2]), 100, 0, 50, 100);
    /* Back to LTR: the same rects as before. */
    ui_node_edit(f, root)->direction = DE_UI_ROW;
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_LTR);
    ui_frame(f);
    expect_rect(ui_rect(f, c[0]), 0, 0, 50, 100);
    expect_rect(ui_rect(f, c[2]), 100, 0, 50, 100);
    EXPECT_FALSE(de_ui_node_is_mirrored(f->ui, c[0]));
}
TEST_F(ui_rtl, padding_margin_and_column_mirror, ui_fx) {
    de_entity c[3];
    de_entity root = row_of_three(f, c);
    DeUiNode *n = ui_node_edit(f, root);
    n->padding[3] = (de_ui_len){DE_UI_PX, 10}; /* left = start */
    n->padding[1] = (de_ui_len){DE_UI_PX, 30}; /* right = end */
    ui_node_edit(f, c[0])->margin[3] = (de_ui_len){DE_UI_PX, 5};
    ui_frame(f);
    EXPECT_FLOAT_EQ(ui_rect(f, c[0]).x, 15, .5f);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    /* The start padding (10) and the start margin (5) are now on the right. */
    expect_rect(ui_rect(f, c[0]), 400 - 10 - 5 - 50, 0, 50, 100);
    expect_rect(ui_rect(f, c[1]), 400 - 10 - 5 - 100, 0, 50, 100);
    /* A column stretches across, with the padding mirrored. */
    n = ui_node_edit(f, root);
    n->direction = DE_UI_COLUMN;
    for (u32 i = 0; i < 3; ++i) {
        DeUiNode *child = ui_node_edit(f, c[i]);
        child->width = (de_ui_len){0};
        child->height = (de_ui_len){DE_UI_PX, 20};
        child->margin[3] = (de_ui_len){0};
    }
    ui_node_edit(f, c[1])->width = (de_ui_len){DE_UI_PX, 40};
    ui_frame(f);
    /* Cross-axis START is the right edge: a 40 wide child sits at 400 - 10 - 40. */
    EXPECT_FLOAT_EQ(ui_rect(f, c[1]).x, 350, .5f);
}
TEST_F(ui_rtl, anchor_insets_mirror, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), hud = ui_node(f, root), left = ui_node(f, root);
    *(DeUiAnchor *)de_entity_add(f->world, hud, f->ui->ids.anchor) = (DeUiAnchor){
        .anchor_min = {1, 0}, .anchor_max = {1, 0}, .offset_min = {-100, 10}, .offset_max = {-10, 40}};
    *(DeUiAnchor *)de_entity_add(f->world, left, f->ui->ids.anchor) =
        (DeUiAnchor){.offset_min = {20, 0}, .offset_max = {60, 30}};
    ui_frame(f);
    expect_rect(ui_rect(f, hud), 300, 10, 90, 30);
    expect_rect(ui_rect(f, left), 20, 0, 40, 30);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    expect_rect(ui_rect(f, hud), 10, 10, 90, 30);
    expect_rect(ui_rect(f, left), 340, 0, 40, 30);
}
TEST_F(ui_rtl, node_override_and_opt_out, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, box);
    n->width = (de_ui_len){DE_UI_PX, 200};
    de_entity a = ui_node(f, box), b = ui_node(f, box);
    ui_node_edit(f, a)->width = (de_ui_len){DE_UI_PX, 50};
    ui_node_edit(f, b)->width = (de_ui_len){DE_UI_PX, 50};
    /* An RTL subtree in an LTR UI. */
    direction(f, box)->direction = DE_UI_DIRECTION_RTL;
    ui_frame(f);
    expect_rect(ui_rect(f, box), 0, 0, 200, 100);
    expect_rect(ui_rect(f, a), 150, 0, 50, 100);
    expect_rect(ui_rect(f, b), 100, 0, 50, 100);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, a));
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, root));
    /* Opt-out: still RTL (text, keys), but laid out as authored. */
    direction(f, box)->no_mirror = true;
    ui_frame(f);
    expect_rect(ui_rect(f, a), 0, 0, 50, 100);
    expect_rect(ui_rect(f, b), 50, 0, 50, 100);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, a));
    EXPECT_FALSE(de_ui_node_is_mirrored(f->ui, a));
    /* An LTR subtree in an RTL UI: the box itself mirrors, its children do not. */
    *direction(f, box) = (DeUiDirection){.direction = DE_UI_DIRECTION_LTR};
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    expect_rect(ui_rect(f, box), 200, 0, 200, 100);
    expect_rect(ui_rect(f, a), 200, 0, 50, 100);
    expect_rect(ui_rect(f, b), 250, 0, 50, 100);
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, a));
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, root));
}
TEST_F(ui_rtl, popup_aligns_to_anchor_end_and_swaps_sides, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), anchor = ui_node(f, root);
    *(DeUiAnchor *)de_entity_add(f->world, anchor, f->ui->ids.anchor) =
        (DeUiAnchor){.offset_min = {100, 10}, .offset_max = {200, 30}};
    de_entity popup = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, popup);
    n->width = (de_ui_len){DE_UI_PX, 60};
    n->height = (de_ui_len){DE_UI_PX, 20};
    *(DeUiPopup *)de_entity_add(f->world, popup, f->ui->ids.popup) =
        (DeUiPopup){.anchor = anchor, .placement = DE_UI_POPUP_BOTTOM};
    ui_frame(f);
    expect_rect(ui_rect(f, popup), 100, 30, 60, 20);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    /* The anchor is now 200..300; the popup aligns to its right edge. */
    expect_rect(ui_rect(f, anchor), 200, 10, 100, 20);
    expect_rect(ui_rect(f, popup), 240, 30, 60, 20);
    ((DeUiPopup *)de_entity_get(f->world, popup, f->ui->ids.popup))->placement =
        DE_UI_POPUP_RIGHT; /* RIGHT is the end side: left of the anchor under RTL */
    ui_frame(f);
    expect_rect(ui_rect(f, popup), 140, 10, 60, 20);
}
TEST_F(ui_rtl, direction_queries_need_no_layout_pass, ui_fx) {
    /* DENG-1388: the queries resolve from the DeUiDirection chain and the UI direction now. */
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root), leaf = ui_node(f, box);
    /* Made this frame, before any layout pass. */
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, leaf));
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, leaf));
    direction(f, box)->no_mirror = true;
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, leaf));
    EXPECT_FALSE(de_ui_node_is_mirrored(f->ui, leaf));
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, root));
    *direction(f, box) = (DeUiDirection){.direction = DE_UI_DIRECTION_LTR};
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, leaf));
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, root));
    /* An explicit direction below an opted-out node uses its own no_mirror. */
    *direction(f, root) = (DeUiDirection){.no_mirror = true};
    *direction(f, box) = (DeUiDirection){.direction = DE_UI_DIRECTION_RTL};
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, leaf));
    EXPECT_FALSE(de_ui_node_is_mirrored(f->ui, root));
    /* Not a UI node, or no entity. */
    de_entity plain = de_entity_spawn(f->world);
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, plain));
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, (de_entity){0}));
    EXPECT_FALSE(de_ui_node_is_mirrored(NULL, leaf));
}
TEST_F(ui_rtl, hidden_subtree_reads_the_current_direction, ui_fx) {
    /* DENG-1388: layout skips a display-none subtree, but its direction still follows. */
    de_entity root = ui_node(f, (de_entity){0}), hidden = ui_node(f, root),
              leaf = ui_node(f, hidden);
    ui_node_edit(f, hidden)->display = DE_UI_NONE;
    ui_frame(f);
    EXPECT_FALSE(de_ui_node_is_rtl(f->ui, leaf));
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, leaf));
    ui_frame(f);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, leaf));
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, leaf));
    /* The layout pass resolves hidden records too, so a shown subtree starts in step. */
    const u32 index = de_ui__find(f->ui, leaf);
    ASSERT_TRUE(index != DE_UI_NONE_INDEX);
    EXPECT_TRUE(f->ui->records[index].rtl);
    EXPECT_TRUE(f->ui->records[index].mirror);
}
TEST_F(ui_rtl, place_physical_keeps_the_node_place, ui_fx) {
    /* DENG-1386: anchors stay physical; the node's content still mirrors. */
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    de_entity root = ui_node(f, (de_entity){0}), tip = ui_node(f, root), mirrored = ui_node(f, root);
    const DeUiAnchor at = {.offset_min = {20, 0}, .offset_max = {120, 30}};
    *(DeUiAnchor *)de_entity_add(f->world, tip, f->ui->ids.anchor) = at;
    *(DeUiAnchor *)de_entity_add(f->world, mirrored, f->ui->ids.anchor) = at;
    direction(f, tip)->place_physical = true;
    de_entity a = ui_node(f, tip), b = ui_node(f, tip);
    ui_node_edit(f, tip)->direction = DE_UI_ROW;
    ui_node_edit(f, a)->width = (de_ui_len){DE_UI_PX, 30};
    ui_node_edit(f, b)->width = (de_ui_len){DE_UI_PX, 30};
    ui_frame(f);
    expect_rect(ui_rect(f, tip), 20, 0, 100, 30);
    expect_rect(ui_rect(f, mirrored), 280, 0, 100, 30);
    expect_rect(ui_rect(f, a), 90, 0, 30, 30); /* the row inside still runs right to left */
    expect_rect(ui_rect(f, b), 60, 0, 30, 30);
    EXPECT_TRUE(de_ui_node_is_mirrored(f->ui, tip));
    /* A flex child keeps its left-to-right slot; its siblings still mirror. */
    de_entity c[3];
    de_entity row = row_of_three(f, c);
    direction(f, c[0])->place_physical = true;
    ui_frame(f);
    expect_rect(ui_rect(f, row), 0, 0, 400, 100);
    expect_rect(ui_rect(f, c[0]), 0, 0, 50, 100);
    expect_rect(ui_rect(f, c[1]), 300, 0, 50, 100);
    /* Under LTR the flag changes nothing. */
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_LTR);
    ui_frame(f);
    expect_rect(ui_rect(f, tip), 20, 0, 100, 30);
    expect_rect(ui_rect(f, a), 20, 0, 30, 30);
    expect_rect(ui_rect(f, c[0]), 0, 0, 50, 100);
    /* Clearing it mirrors the place again. */
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    direction(f, tip)->place_physical = false;
    ui_frame(f);
    expect_rect(ui_rect(f, tip), 280, 0, 100, 30);
}
TEST_F(ui_rtl, place_physical_popup_aligns_as_ltr, ui_fx) {
    /* DENG-1386: the popup keeps the anchor's start edge and its LEFT/RIGHT placement. */
    de_entity root = ui_node(f, (de_entity){0}), anchor = ui_node(f, root);
    *(DeUiAnchor *)de_entity_add(f->world, anchor, f->ui->ids.anchor) =
        (DeUiAnchor){.offset_min = {100, 10}, .offset_max = {200, 30}};
    de_entity popup = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, popup);
    n->width = (de_ui_len){DE_UI_PX, 60};
    n->height = (de_ui_len){DE_UI_PX, 20};
    *(DeUiPopup *)de_entity_add(f->world, popup, f->ui->ids.popup) =
        (DeUiPopup){.anchor = anchor, .placement = DE_UI_POPUP_BOTTOM};
    direction(f, popup)->place_physical = true;
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    expect_rect(ui_rect(f, anchor), 200, 10, 100, 20);
    expect_rect(ui_rect(f, popup), 200, 30, 60, 20);
    ((DeUiPopup *)de_entity_get(f->world, popup, f->ui->ids.popup))->placement =
        DE_UI_POPUP_RIGHT;
    ui_frame(f);
    expect_rect(ui_rect(f, popup), 300, 10, 60, 20);
    EXPECT_TRUE(de_ui_node_is_rtl(f->ui, popup));
}
TEST_F(ui_rtl, locale_rule, ui_fx) {
    EXPECT_TRUE(de_ui_locale_is_rtl("ar"));
    EXPECT_TRUE(de_ui_locale_is_rtl("he-IL"));
    EXPECT_TRUE(de_ui_locale_is_rtl("fa_IR"));
    EXPECT_TRUE(de_ui_locale_is_rtl("UR"));
    EXPECT_TRUE(de_ui_locale_is_rtl("en-XB")); /* RTL pseudo-locale */
    EXPECT_TRUE(de_ui_locale_is_rtl("pa-Arab-PK"));
    EXPECT_FALSE(de_ui_locale_is_rtl("az-Latn"));
    EXPECT_FALSE(de_ui_locale_is_rtl("ar-Latn"));
    EXPECT_FALSE(de_ui_locale_is_rtl("en-US"));
    EXPECT_FALSE(de_ui_locale_is_rtl("arn"));
    EXPECT_FALSE(de_ui_locale_is_rtl(""));
    EXPECT_FALSE(de_ui_locale_is_rtl(NULL));
}
TEST(ui_rtl, default_follows_the_selected_locale) {
    /* en-XB has no table, so de_loc_locale() falls back; the selection still decides. */
    de_text_system *t = NULL;
    ASSERT_EQ(de_text_create(NULL, NULL, &t), DE_OK);
    de_ui *ui = NULL;
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.text = t, .reference_height = 100, .max_nodes = 16}, &ui),
              DE_OK);
    EXPECT_EQ(de_ui_resolved_direction(ui), DE_UI_DIRECTION_LTR);
    ASSERT_EQ(de_loc_set_locale(t, "en-XB"), DE_OK);
    EXPECT_EQ(de_ui_resolved_direction(ui), DE_UI_DIRECTION_RTL);
    de_ui_set_direction(ui, DE_UI_DIRECTION_LTR);
    EXPECT_EQ(de_ui_resolved_direction(ui), DE_UI_DIRECTION_LTR);
    de_ui_set_direction(ui, DE_UI_DIRECTION_INHERIT);
    ASSERT_EQ(de_loc_set_locale(t, "en-US"), DE_OK);
    EXPECT_EQ(de_ui_resolved_direction(ui), DE_UI_DIRECTION_LTR);
    de_ui_destroy(ui);
    de_text_destroy(t);
}
/* Widget draws: the last rects the widget emitted, read from the build list. */
static const de_ui_draw_cmd *last_cmd(ui_fx *f, u32 back) {
    const struct de_ui_render *r = f->ui->render;
    if (r->build.count <= back)
        return NULL;
    return &r->build.commands[r->build.count - 1 - back];
}
static de_entity widget_node(ui_fx *f, f32 w, f32 h) {
    de_entity root = ui_node(f, (de_entity){0}), e = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, e);
    n->width = (de_ui_len){DE_UI_PX, w};
    n->height = (de_ui_len){DE_UI_PX, h};
    return e;
}
TEST_F(ui_rtl, progress_fills_from_the_right, ui_fx) {
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    de_entity e = widget_node(f, 200, 20);
    ((DeUiProgress *)de_entity_add(f->world, e, f->ui->widgets->progress))->value = .25f;
    ui_frame(f);
    de_vec4 r = ui_rect(f, e);
    EXPECT_FLOAT_EQ(r.x, 200, .5f);
    const de_ui_draw_cmd *fill = last_cmd(f, 0);
    ASSERT_TRUE(fill);
    EXPECT_FLOAT_EQ(fill->gpu.rect.z, 50, .5f);
    EXPECT_FLOAT_EQ(fill->gpu.rect.x + fill->gpu.rect.z, r.x + r.z, 1.5f);
    direction(f, e)->no_mirror = true;
    ui_frame(f);
    fill = last_cmd(f, 0);
    EXPECT_FLOAT_EQ(fill->gpu.rect.x, ui_rect(f, e).x, 1.5f);
}
TEST_F(ui_rtl, toggle_knob_mirrors, ui_fx) {
    de_entity e = widget_node(f, 60, 30);
    DeUiToggle *t = de_entity_add(f->world, e, f->ui->widgets->toggle);
    t->on = true;
    ui_frame(f);
    de_vec4 r = ui_rect(f, e);
    f32 ltr_on = last_cmd(f, 0)->gpu.rect.x - r.x;
    EXPECT_TRUE(ltr_on > r.z * .5f);
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    ui_frame(f);
    r = ui_rect(f, e);
    f32 rtl_on = last_cmd(f, 0)->gpu.rect.x - r.x;
    EXPECT_TRUE(rtl_on < r.z * .5f);
}
TEST_F(ui_rtl, slider_fills_and_drags_from_the_right, ui_fx) {
    de_ui_set_direction(f->ui, DE_UI_DIRECTION_RTL);
    de_entity e = widget_node(f, 200, 20);
    *(DeUiSlider *)de_entity_add(f->world, e, f->ui->widgets->slider) =
        (DeUiSlider){.value = 2.5f, .min = 0, .max = 10};
    ui_frame(f);
    de_vec4 r = ui_rect(f, e);
    const de_ui_draw_cmd *knob = last_cmd(f, 0), *fill = last_cmd(f, 1);
    ASSERT_TRUE(knob && fill);
    EXPECT_FLOAT_EQ(fill->gpu.rect.x + fill->gpu.rect.z, r.x + r.z, 1.5f);
    EXPECT_TRUE(fill->gpu.rect.z < r.z * .5f);
    EXPECT_TRUE(knob->gpu.rect.x > r.x + r.z * .5f);
}
typedef struct rtl_scroll_fx {
    ui_fx base;
    de_input *input;
    de_entity scroll, child;
} rtl_scroll_fx;
static void rtl_scroll_fx_setup(rtl_scroll_fx *f) {
    ui_fx_setup(&f->base);
    f->input = input_test_create(NULL);
    f->base.ui->desc.input = f->input;
    de_ui_set_direction(f->base.ui, DE_UI_DIRECTION_RTL);
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->scroll = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->scroll);
    n->width = (de_ui_len){DE_UI_PX, 200};
    n->height = (de_ui_len){DE_UI_PX, 80};
    n->direction = DE_UI_COLUMN;
    DeUiScroll *v = de_entity_add(f->base.world, f->scroll, f->base.ui->advanced->scroll);
    v->vertical = true;
    v->horizontal = true;
    f->child = ui_node(&f->base, f->scroll);
    n = ui_node_edit(&f->base, f->child);
    n->width = (de_ui_len){DE_UI_PX, 500};
    n->height = (de_ui_len){DE_UI_PX, 400};
    n->shrink = 0;
    ui_frame(&f->base);
    ui_frame(&f->base);
}
static void rtl_scroll_fx_teardown(rtl_scroll_fx *f) {
    ui_fx_teardown(&f->base);
    de_input_destroy(f->input);
}
TEST_F(ui_rtl, scroll_bar_on_the_left_and_content_from_the_right, rtl_scroll_fx) {
    ui_fx *b = &f->base;
    de_vec4 r = ui_rect(b, f->scroll), c = ui_rect(b, f->child);
    EXPECT_FLOAT_EQ(r.x, 200, .5f);
    /* Wide content starts at the right edge and overflows to the left. */
    EXPECT_FLOAT_EQ(c.x + c.z, r.x + r.z, 12.5f);
    EXPECT_TRUE(c.x < r.x);
    /* A narrow, tall rect at the scroll view's left edge: the vertical bar. */
    const struct de_ui_render *render = b->ui->render;
    bool left_bar = false, right_bar = false;
    for (u32 i = 0; i < render->build.count; ++i) {
        de_vec4 q = render->build.commands[i].gpu.rect;
        if (q.z > 0 && q.z < 16 && q.w > 20 && q.y >= r.y - .5f && q.y + q.w <= r.y + r.w + .5f) {
            if (q.x < r.x + 16)
                left_bar = true;
            if (q.x + q.z > r.x + r.z - 16)
                right_bar = true;
        }
    }
    EXPECT_TRUE(left_bar);
    EXPECT_FALSE(right_bar);
    /* A positive horizontal offset reveals content further to the left. */
    de_ui_scroll_offset(b->ui, f->scroll, (de_vec2){100, 0});
    ui_frame(b);
    de_vec4 moved = ui_rect(b, f->child);
    EXPECT_FLOAT_EQ(moved.x, c.x + 100, .5f);
}
