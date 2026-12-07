#include "ui_test_util.h"
/* Expected rectangles come from Taffy 0.7.7 (a CSS flexbox implementation) run on the same
 * inputs: flex-wrap, align-content and the item margins/grow/shrink listed per case. */
typedef struct wrap_item {
    f32 w, h, grow, shrink, margin[4];
} wrap_item;
typedef struct wrap_case {
    const char *name;
    de_ui_dir dir;
    de_ui_wrap wrap;
    de_ui_align justify, items, content;
    f32 w, h, gap, pad;
    u32 count;
    wrap_item item[8];
    f32 expect[8][4];
} wrap_case;
static const wrap_case cases[] = {
    {"stretch", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_STRETCH, 320, 200, 10, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{0,0,100,30},{110,0,100,30},{220,0,100,30},{0,105,100,30},{110,105,100,30}}},
    {"start", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_START, 320, 200, 10, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{0,0,100,30},{110,0,100,30},{220,0,100,30},{0,40,100,30},{110,40,100,30}}},
    {"center", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_CENTER, 320, 200, 10, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{0,65,100,30},{110,65,100,30},{220,65,100,30},{0,105,100,30},{110,105,100,30}}},
    {"end", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_END, 320, 200, 10, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{0,130,100,30},{110,130,100,30},{220,130,100,30},{0,170,100,30},{110,170,100,30}}},
    {"space_between", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_SPACE_BETWEEN, 320, 200, 0, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{0,0,100,30},{100,0,100,30},{200,0,100,30},{0,170,100,30},{100,170,100,30}}},
    {"space_around", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_CENTER, DE_UI_ALIGN_START, DE_UI_ALIGN_SPACE_AROUND, 320, 200, 0, 0, 5, {{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}},{100,30,0,1,{0,0,0,0}}}, {{10,35,100,30},{110,35,100,30},{210,35,100,30},{60,135,100,30},{160,135,100,30}}},
    {"reverse_stretch", DE_UI_ROW, DE_UI_WRAP_REVERSE, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_STRETCH, 320, 200, 10, 0, 5, {{80,20,0,1,{0,0,0,0}},{120,50,0,1,{0,0,0,0}},{60,30,0,1,{0,0,0,0}},{100,40,0,1,{0,0,0,0}},{90,25,0,1,{0,0,0,0}}}, {{0,180,80,20},{90,150,120,50},{220,170,60,30},{0,50,100,40},{110,65,90,25}}},
    {"reverse_end_center", DE_UI_ROW, DE_UI_WRAP_REVERSE, DE_UI_ALIGN_START, DE_UI_ALIGN_CENTER, DE_UI_ALIGN_END, 320, 200, 5, 10, 5, {{80,20,0,1,{0,0,0,0}},{120,50,0,1,{0,0,0,0}},{60,30,0,1,{0,0,0,0}},{100,40,0,1,{0,0,0,0}},{90,25,0,1,{0,0,0,0}}}, {{10,70,80,20},{95,55,120,50},{220,65,60,30},{10,10,100,40},{115,18,90,25}}},
    {"column_wrap_between", DE_UI_COLUMN, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_SPACE_BETWEEN, 300, 100, 0, 0, 5, {{80,20,0,1,{0,0,0,0}},{120,50,0,1,{0,0,0,0}},{60,30,0,1,{0,0,0,0}},{100,40,0,1,{0,0,0,0}},{90,25,0,1,{0,0,0,0}}}, {{0,0,80,20},{0,20,120,50},{0,70,60,30},{200,0,100,40},{200,40,90,25}}},
    {"grow_margins_shrink", DE_UI_ROW, DE_UI_WRAP, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_START, 320, 200, 10, 0, 4, {{150,30,1,1,{0,0,0,0}},{100,40,2,1,{5,5,5,5}},{200,20,1,1,{0,0,0,0}},{500,30,0,1,{0,0,0,0}}}, {{0,0,167,30},{182,5,133,40},{0,60,320,20},{0,90,320,30}}},
    {"row_reverse_justify", DE_UI_ROW_REVERSE, DE_UI_WRAP, DE_UI_ALIGN_CENTER, DE_UI_ALIGN_END, DE_UI_ALIGN_START, 320, 150, 10, 0, 5, {{80,20,0,1,{0,0,0,0}},{120,50,0,1,{0,0,0,0}},{60,30,0,1,{0,0,0,0}},{100,40,0,1,{0,0,0,0}},{90,25,0,1,{0,0,0,0}}}, {{220,30,80,20},{90,0,120,50},{20,20,60,30},{160,60,100,40},{60,75,90,25}}},
    {"column_reverse_wrap_reverse", DE_UI_COLUMN_REVERSE, DE_UI_WRAP_REVERSE, DE_UI_ALIGN_START, DE_UI_ALIGN_START, DE_UI_ALIGN_START, 300, 100, 0, 0, 5, {{80,20,0,1,{0,0,0,0}},{120,50,0,1,{0,0,0,0}},{60,30,0,1,{0,0,0,0}},{100,40,0,1,{0,0,0,0}},{90,25,0,1,{0,0,0,0}}}, {{220,80,80,20},{180,30,120,50},{240,0,60,30},{80,60,100,40},{90,35,90,25}}},
};
TEST_F(ui_flex_wrap, css_reference_cases, ui_fx) {
    for (u32 c = 0; c < sizeof cases / sizeof *cases; ++c) {
        const wrap_case *k = &cases[c];
        de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root), kids[8];
        DeUiNode *n = ui_node_edit(f, box);
        n->direction = k->dir;
        n->wrap = k->wrap;
        n->justify = k->justify;
        n->align_items = k->items;
        n->align_content = k->content;
        n->width = (de_ui_len){DE_UI_PX, k->w};
        n->height = (de_ui_len){DE_UI_PX, k->h};
        n->shrink = 0;
        n->gap = k->gap;
        for (u32 e = 0; e < 4; ++e)
            n->padding[e] = (de_ui_len){DE_UI_PX, k->pad};
        for (u32 i = 0; i < k->count; ++i) {
            kids[i] = ui_node(f, box);
            n = ui_node_edit(f, kids[i]);
            n->width = (de_ui_len){DE_UI_PX, k->item[i].w};
            n->height = (de_ui_len){DE_UI_PX, k->item[i].h};
            n->grow = k->item[i].grow;
            n->shrink = k->item[i].shrink;
            for (u32 e = 0; e < 4; ++e)
                n->margin[e] = (de_ui_len){DE_UI_PX, k->item[i].margin[e]};
        }
        ui_frame(f);
        for (u32 i = 0; i < k->count; ++i) {
            de_vec4 r = ui_rect(f, kids[i]);
            if (fabsf(r.x - k->expect[i][0]) > .5f || fabsf(r.y - k->expect[i][1]) > .5f ||
                fabsf(r.z - k->expect[i][2]) > .5f || fabsf(r.w - k->expect[i][3]) > .5f)
                printf("case %s item %u: got %g %g %g %g\n", k->name, i, r.x, r.y, r.z, r.w);
            expect_rect(r, k->expect[i][0], k->expect[i][1], k->expect[i][2], k->expect[i][3]);
        }
        for (u32 i = 0; i < k->count; ++i)
            de_entity_despawn(f->world, kids[i]);
        de_entity_despawn(f->world, box);
        de_entity_despawn(f->world, root);
        ui_frame(f);
    }
}
TEST_F(ui_flex_wrap, auto_height_follows_lines, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), box = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, box);
    n->wrap = DE_UI_WRAP;
    n->align_self = DE_UI_ALIGN_START;
    n->width = (de_ui_len){DE_UI_PX, 250};
    n->gap = 10;
    n->shrink = 0;
    for (u32 i = 0; i < 5; ++i) {
        n = ui_node_edit(f, ui_node(f, box));
        n->width = (de_ui_len){DE_UI_PX, 100};
        n->height = (de_ui_len){DE_UI_PX, 20};
    }
    ui_frame(f);
    /* Two per line (210 fits, 320 does not): three lines of 20 with two gaps of 10. */
    expect_rect(ui_rect(f, box), 0, 0, 250, 80);
}
TEST_F(ui_flex_wrap, resize_rewraps_without_allocation, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), kids[24];
    DeUiNode *n = ui_node_edit(f, root);
    n->wrap = DE_UI_WRAP;
    n->align_content = DE_UI_ALIGN_START;
    n->gap = 10;
    for (u32 i = 0; i < 24; ++i) {
        kids[i] = ui_node(f, root);
        n = ui_node_edit(f, kids[i]);
        n->width = (de_ui_len){DE_UI_PX, 100};
        n->height = (de_ui_len){DE_UI_PX, 30};
        n->shrink = 0;
    }
    /* The reference height stays 100, so the UI scale stays 1. */
    de_ui_set_viewport(f->ui, 1280, 100, (de_window_insets){0});
    ui_frame(f);
    /* 11 items fit in 1280 (11*100 + 10*10 = 1200); the twelfth starts line two. */
    expect_rect(ui_rect(f, kids[10]), 1100, 0, 100, 30);
    expect_rect(ui_rect(f, kids[11]), 0, 40, 100, 30);
    expect_rect(ui_rect(f, kids[23]), 110, 80, 100, 30);
    for (u32 pass = 0; pass < 3; ++pass) {
        de_ui_set_viewport(f->ui, 700, 100, (de_window_insets){0});
        ui_frame(f);
        de_ui_set_viewport(f->ui, 1280, 100, (de_window_insets){0});
        ui_frame(f);
    }
    u64 before = 0;
    for (u32 tag = 0; tag < DE_MEM_TAG_BUILTIN_COUNT_; ++tag)
        before += de_mem_stats_for_tag(tag).alloc_count;
    for (u32 pass = 0; pass < 100; ++pass) {
        de_ui_set_viewport(f->ui, pass & 1 ? 1280 : 700, 100, (de_window_insets){0});
        ui_frame(f);
    }
    u64 after = 0;
    for (u32 tag = 0; tag < DE_MEM_TAG_BUILTIN_COUNT_; ++tag)
        after += de_mem_stats_for_tag(tag).alloc_count;
    EXPECT_EQ(after, before);
    /* Last pass was 1280; one more resize to 700 gives six per line (6*100 + 5*10 = 650). */
    de_ui_set_viewport(f->ui, 700, 100, (de_window_insets){0});
    ui_frame(f);
    expect_rect(ui_rect(f, kids[5]), 550, 0, 100, 30);
    expect_rect(ui_rect(f, kids[6]), 0, 40, 100, 30);
    expect_rect(ui_rect(f, kids[23]), 550, 120, 100, 30);
}
