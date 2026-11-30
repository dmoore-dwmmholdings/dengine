/* DENG-931: colour conversions (PFL-R86.AC3, exhaustive over 8-bit RGB) and the colour picker
 * driven by synthetic mouse, touch and pen input (PFL-R85, headless). */
#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/widgets/widgets_internal.h"
#include "../input/input_test_util.h"
/* Exact f32 equality (EXPECT_EQ takes integers and pointers only). */
#define EXPECT_F32_EQ(a, b) EXPECT_TRUE((a) == (b))

/* ---------- Pure conversions ---------- */

TEST(ui_color, hsv_round_trips_every_8bit_rgb_exactly) {
    u32 rgb_fail = 0, hsv_fail = 0, range_fail = 0;
    for (u32 c = 0; c < (1u << 24); ++c) {
        u32 rgba = c << 8 | (c & 0xFF);
        de_ui_hsv hsv = de_ui_rgba_to_hsv(rgba);
        if (!(hsv.h >= 0 && hsv.h < 360 && hsv.s >= 0 && hsv.s <= 1 && hsv.v >= 0 && hsv.v <= 1))
            ++range_fail;
        u32 back = de_ui_hsv_to_rgba(hsv, (u8)(rgba & 0xFF));
        if (back != rgba)
            ++rgb_fail;
        de_ui_hsv again = de_ui_rgba_to_hsv(back);
        if (memcmp(&again, &hsv, sizeof hsv) != 0)
            ++hsv_fail;
    }
    EXPECT_EQ(rgb_fail, 0u);
    EXPECT_EQ(hsv_fail, 0u);
    EXPECT_EQ(range_fail, 0u);
}

TEST(ui_color, hex_round_trips_every_8bit_rgb_and_alpha) {
    char text[DE_UI_HEX_MAX];
    u32 fail = 0;
    for (u32 c = 0; c < (1u << 24); ++c) {
        u32 rgba = c << 8 | ((c * 37u) & 0xFF);
        u32 back = 0;
        if (de_ui_color_to_hex(rgba, true, text) != 9u ||
            de_ui_color_from_hex(de_str_from_cstr(text), &back) != DE_OK || back != rgba)
            ++fail;
        if (de_ui_color_to_hex(rgba, false, text) != 7u ||
            de_ui_color_from_hex(de_str_from_cstr(text), &back) != DE_OK ||
            back != (rgba | 0xFFu))
            ++fail;
    }
    EXPECT_EQ(fail, 0u);
    for (u32 a = 0; a < 256; ++a) {
        u32 rgba = 0x12AB7F00u | a, back = 0;
        de_ui_color_to_hex(rgba, true, text);
        ASSERT_EQ(de_ui_color_from_hex(de_str_from_cstr(text), &back), DE_OK);
        EXPECT_EQ(back, rgba);
        /* Canonical text survives text -> colour -> text. */
        char again[DE_UI_HEX_MAX];
        de_ui_color_to_hex(back, true, again);
        EXPECT_STREQ(again, text);
    }
    de_ui_color_to_hex(0x0A1B2C3Du, true, text);
    EXPECT_STREQ(text, "#0A1B2C3D");
    de_ui_color_to_hex(0x0A1B2C3Du, false, text);
    EXPECT_STREQ(text, "#0A1B2C");
    EXPECT_EQ(de_ui_color_to_hex(1u, true, NULL), 0u);
}

TEST(ui_color, hex_parse_forms_and_errors) {
    u32 v = 0;
    EXPECT_EQ(de_ui_color_from_hex(de_str_from_cstr("#abc"), &v), DE_OK);
    EXPECT_EQ(v, 0xAABBCCFFu);
    EXPECT_EQ(de_ui_color_from_hex(de_str_from_cstr("abcd"), &v), DE_OK);
    EXPECT_EQ(v, 0xAABBCCDDu);
    EXPECT_EQ(de_ui_color_from_hex(de_str_from_cstr("  #12aBcD \n"), &v), DE_OK);
    EXPECT_EQ(v, 0x12ABCDFFu);
    EXPECT_EQ(de_ui_color_from_hex(de_str_from_cstr("00000000"), &v), DE_OK);
    EXPECT_EQ(v, 0u);
    v = 0x55u;
    const char *bad[] = {"", "#", "#12", "#12345", "#1234567", "#123456789", "#12345g",
                         "##123456", "12 3456", "0x123456"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        EXPECT_NE(de_ui_color_from_hex(de_str_from_cstr(bad[i]), &v), DE_OK);
        de_error_clear();
        EXPECT_EQ(v, 0x55u);
    }
    EXPECT_NE(de_ui_color_from_hex((de_str){NULL, 0}, &v), DE_OK);
    de_error_clear();
    EXPECT_EQ(de_ui_color_from_hex(de_str_from_cstr("#fff"), NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

TEST(ui_color, hsv_edges_wrap_clamp_and_nan) {
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){0, 1, 1}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){120, 1, 1}, 0x80), 0x00FF0080u);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){240, 1, 1}, 0), 0x0000FF00u);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){360, 1, 1}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){-120, 1, 1}, 0xFF), 0x0000FFFFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){720 + 60, 1, 1}, 0xFF), 0xFFFF00FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){-1e-9f, 1, 1}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){NAN, 1, 1}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){INFINITY, 1, 1}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){0, 2, 5}, 0xFF), 0xFF0000FFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){0, -1, 1}, 0xFF), 0xFFFFFFFFu);
    EXPECT_EQ(de_ui_hsv_to_rgba((de_ui_hsv){0, NAN, NAN}, 0xFF), 0x000000FFu);
    de_ui_hsv grey = de_ui_rgba_to_hsv(0x808080FFu);
    EXPECT_F32_EQ(grey.h, 0.f);
    EXPECT_F32_EQ(grey.s, 0.f);
    de_ui_hsv black = de_ui_rgba_to_hsv(0x000000FFu);
    EXPECT_F32_EQ(black.v, 0.f);
    EXPECT_F32_EQ(black.s, 0.f);
    de_ui_hsv magenta = de_ui_rgba_to_hsv(0xFF00FFFFu);
    EXPECT_FLOAT_EQ(magenta.h, 300.f, 1e-4f);
    de_vec4 lin = de_ui_color_linear(0xFF800040u);
    EXPECT_FLOAT_EQ(lin.x, 1.f, 1e-6f);
    EXPECT_FLOAT_EQ(lin.y, .2158605f, 1e-5f);
    EXPECT_FLOAT_EQ(lin.z, 0.f, 1e-6f);
    EXPECT_FLOAT_EQ(lin.w, 64.f / 255.f, 1e-6f);
}

/* ---------- Widget fixture ---------- */

typedef struct color_fx {
    ui_fx base;
    de_input *input;
    de_entity picker;
    de_event_reader reader;
} color_fx;
static void color_fx_setup(color_fx *f) {
    ui_fx_setup(&f->base);
    /* 400 x 400 at scale 1 so the whole picker (about 204 px tall) is on screen. */
    f->base.ui->desc.reference_height = 400;
    de_ui_set_viewport(f->base.ui, 400, 400, (de_window_insets){0});
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    f->base.ui->desc.input = f->input;
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->picker = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->picker);
    n->width = (de_ui_len){DE_UI_PX, 300};
    DeUiColorPicker *p = de_entity_add(f->base.world, f->picker, f->base.ui->advanced->color_picker);
    ASSERT_TRUE(p);
    p->rgba = 0x3366CCFFu;
    p->alpha = true;
    p->eyedropper = true;
    p->swatch_count = 3;
    p->swatches[0] = 0xFF0000FFu;
    p->swatches[1] = 0x00FF0080u;
    p->swatches[2] = 0x0000FFFFu;
    ui_frame(&f->base);
    ui_frame(&f->base);
    f->reader = de_event_reader_create(f->base.world, f->base.ui->event);
}
static void color_fx_teardown(color_fx *f) {
    ui_fx_teardown(&f->base);
    de_input_destroy(f->input);
}
static const DeUiColorPicker *picker(color_fx *f) {
    return de_entity_get_const(f->base.world, f->picker, f->base.ui->advanced->color_picker);
}
static de_ui_color_state *state(color_fx *f) {
    return de_entity_get(f->base.world, f->picker, f->base.ui->advanced->color_state);
}
static de_vec2 at(color_fx *f, de_entity e, f32 u, f32 v) {
    de_vec4 r = ui_rect(&f->base, e);
    return (de_vec2){r.x + u * r.z, r.y + v * r.w};
}
static void frame(color_fx *f) {
    input_test_frame(f->input);
    ASSERT_EQ(de_world_run_schedule(f->base.world, DE_SCHEDULE_PRE_UPDATE, INPUT_TEST_DT, 0),
              DE_OK);
    ui_frame(&f->base);
}
static void mouse_button(color_fx *f, bool down, de_vec2 p) {
    de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
    event.mouse_button.button = DE_MOUSE_LEFT;
    event.mouse_button.down = down;
    event.mouse_button.x = p.x;
    event.mouse_button.y = p.y;
    event.mouse_button.clicks = 1;
    de__input_inject(f->input, &event);
}
typedef struct seen {
    u32 changed, clicks, eyedropper;
    f32 last_value;
} seen;
static seen drain(color_fx *f) {
    seen s = {0};
    const de_ui_event *ev;
    while ((ev = de_event_next(f->base.world, &f->reader))) {
        if (ev->target.bits != f->picker.bits)
            continue;
        if (ev->kind == DE_UI_EV_CHANGED)
            ++s.changed, s.last_value = ev->value;
        else if (ev->kind == DE_UI_EV_CLICK)
            ++s.clicks;
        else if (ev->kind == DE_UI_EV_EYEDROPPER)
            ++s.eyedropper;
    }
    return s;
}
static bool inject(color_fx *f, de_ui_pointer_kind kind, de_ui_pointer_phase phase, de_vec2 p) {
    de_ui_pointer_input in = {.kind = kind, .phase = phase, .position = p, .pressure = .75f};
    return de_ui_pointer_inject(f->base.ui, &in);
}
static void type_into(color_fx *f, de_entity field, const char *text) {
    de_str now = de_ui_text_input_get(f->base.ui, field);
    de_ui_text_edit sel = {.kind = DE_UI_TEXT_SELECT, .caret = (u32)now.len, .anchor = 0};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, field, &sel));
    de_ui_text_edit rep = {.kind = DE_UI_TEXT_REPLACE, .text = de_str_from_cstr(text)};
    ASSERT_TRUE(de_ui_text_input_apply(f->base.ui, field, &rep));
    ui_frame(&f->base);
}
static bool text_is(color_fx *f, de_entity field, const char *want) {
    de_str t = de_ui_text_input_get(f->base.ui, field);
    return t.len == strlen(want) && !memcmp(t.ptr, want, t.len);
}

/* ---------- Widget tests ---------- */

TEST_F(ui_color, builds_parts_layout_and_fields, color_fx) {
    de_ui_color_state *s = state(f);
    ASSERT_TRUE(s);
    expect_rect(ui_rect(&f->base, s->area), 0, 0, 300, 120);
    expect_rect(ui_rect(&f->base, s->hue_strip), 0, 124, 300, 16);
    de_vec4 row = ui_rect(&f->base, s->row);
    EXPECT_FLOAT_EQ(row.y, 144.f, .5f);
    EXPECT_EQ(de_entity_children_count(f->base.world, s->swatches), 3u);
    EXPECT_TRUE(text_is(f, s->hex, "#3366CC"));
    EXPECT_TRUE(text_is(f, s->alpha, "255"));
    const DeUiColorPicker *p = picker(f);
    de_ui_hsv want = de_ui_rgba_to_hsv(0x3366CCFFu);
    EXPECT_F32_EQ(p->hue, want.h);
    EXPECT_F32_EQ(p->saturation, want.s);
    EXPECT_F32_EQ(p->value, want.v);
    EXPECT_EQ(drain(f).changed, 0u); /* programmatic values send no CHANGED */
    /* Turning features off hides their parts. */
    DeUiColorPicker *edit = de_entity_get(f->base.world, f->picker, f->base.ui->advanced->color_picker);
    edit->alpha = false;
    edit->eyedropper = false;
    edit->swatch_count = 0;
    ui_frame(&f->base);
    s = state(f);
    EXPECT_EQ(ui_node_edit(&f->base, s->alpha)->display, DE_UI_NONE);
    EXPECT_EQ(ui_node_edit(&f->base, s->dropper)->display, DE_UI_NONE);
    EXPECT_EQ(ui_node_edit(&f->base, s->swatches)->display, DE_UI_NONE);
}

TEST_F(ui_color, programmatic_rgba_and_hsv_edits_sync, color_fx) {
    DeUiColorPicker *p = de_entity_get(f->base.world, f->picker, f->base.ui->advanced->color_picker);
    p->rgba = 0x80808040u; /* grey keeps the current hue */
    f32 hue = p->hue;
    ui_frame(&f->base);
    p = de_entity_get(f->base.world, f->picker, f->base.ui->advanced->color_picker);
    EXPECT_F32_EQ(p->hue, hue);
    EXPECT_F32_EQ(p->saturation, 0.f);
    EXPECT_TRUE(text_is(f, state(f)->hex, "#808080"));
    EXPECT_TRUE(text_is(f, state(f)->alpha, "64"));
    p->hue = 120;
    p->saturation = 1;
    p->value = 1;
    ui_frame(&f->base);
    p = de_entity_get(f->base.world, f->picker, f->base.ui->advanced->color_picker);
    EXPECT_EQ(p->rgba, 0x00FF0040u);
    EXPECT_TRUE(text_is(f, state(f)->hex, "#00FF00"));
    EXPECT_EQ(drain(f).changed, 0u);
}

TEST_F(ui_color, mouse_drags_area_and_hue_without_click, color_fx) {
    de_ui_color_state *s = state(f);
    de_vec2 p0 = at(f, s->area, .5f, .5f), p1 = at(f, s->area, 1.f, 0.f);
    input_test_mouse_move(f->input, p0.x, p0.y, 0, 0);
    mouse_button(f, true, p0);
    frame(f);
    EXPECT_TRUE(de_ui_pointer_consumed(f->base.ui));
    EXPECT_FLOAT_EQ(picker(f)->saturation, .5f, 1e-4f);
    EXPECT_FLOAT_EQ(picker(f)->value, .5f, 1e-4f);
    input_test_mouse_move(f->input, p1.x + 50, p1.y - 50, p1.x + 50 - p0.x, p1.y - 50 - p0.y);
    frame(f);
    EXPECT_F32_EQ(picker(f)->saturation, 1.f); /* clamped to the area while captured */
    EXPECT_F32_EQ(picker(f)->value, 1.f);
    mouse_button(f, false, p1);
    frame(f);
    seen ev = drain(f);
    EXPECT_GE(ev.changed, 2u);
    EXPECT_EQ(ev.clicks, 0u);
    u32 rgba = picker(f)->rgba;
    EXPECT_F32_EQ(ev.last_value, (f32)(rgba >> 8));
    EXPECT_EQ(rgba, de_ui_hsv_to_rgba((de_ui_hsv){picker(f)->hue, 1, 1}, 0xFF));
    EXPECT_FALSE(state(f)->dragging);
    /* Hue strip: the far right end stays below 360 so it does not wrap to red. */
    s = state(f);
    de_vec2 h0 = at(f, s->hue_strip, 1.f / 3.f, .5f), h1 = at(f, s->hue_strip, 1.f, .5f);
    input_test_mouse_move(f->input, h0.x, h0.y, h0.x - p1.x, h0.y - p1.y);
    mouse_button(f, true, h0);
    frame(f);
    EXPECT_FLOAT_EQ(picker(f)->hue, 120.f, .01f);
    EXPECT_EQ(picker(f)->rgba, 0x00FF00FFu);
    input_test_mouse_move(f->input, h1.x + 20, h1.y, h1.x + 20 - h0.x, 0);
    mouse_button(f, false, h1);
    frame(f);
    EXPECT_TRUE(picker(f)->hue < 360.f);
    EXPECT_TRUE(picker(f)->hue > 359.f);
    EXPECT_EQ(drain(f).clicks, 0u);
}

TEST_F(ui_color, touch_drag_through_pointer_emulation, color_fx) {
    de_touch_set_pointer_emulation(f->input, true);
    de_ui_color_state *s = state(f);
    de_vec2 p0 = at(f, s->area, .25f, .75f), p1 = at(f, s->area, .75f, .25f);
    input_test_touch(f->input, 7, DE_TOUCH_DOWN, p0.x, p0.y);
    frame(f);
    EXPECT_FLOAT_EQ(picker(f)->saturation, .25f, 1e-3f);
    EXPECT_FLOAT_EQ(picker(f)->value, .25f, 1e-3f);
    input_test_touch(f->input, 7, DE_TOUCH_MOVE, p1.x, p1.y);
    frame(f);
    input_test_touch(f->input, 7, DE_TOUCH_UP, p1.x, p1.y);
    frame(f);
    EXPECT_FLOAT_EQ(picker(f)->saturation, .75f, 1e-3f);
    EXPECT_FLOAT_EQ(picker(f)->value, .75f, 1e-3f);
    seen ev = drain(f);
    EXPECT_GE(ev.changed, 2u);
    EXPECT_EQ(ev.clicks, 0u);
}

TEST_F(ui_color, injected_pen_and_touch_drag_and_cancel_restores, color_fx) {
    de_ui_color_state *s = state(f);
    u32 start = picker(f)->rgba;
    f32 start_hue = picker(f)->hue;
    de_vec2 h0 = at(f, s->hue_strip, .5f, .5f), h1 = at(f, s->hue_strip, .1f, .5f);
    EXPECT_TRUE(inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_DOWN, h0));
    EXPECT_FLOAT_EQ(picker(f)->hue, 180.f, .01f);
    frame(f); /* the mouse route stays out of the way while the pen holds the capture */
    EXPECT_TRUE(de_ui_pointer_consumed(f->base.ui));
    EXPECT_FLOAT_EQ(picker(f)->hue, 180.f, .01f);
    EXPECT_TRUE(inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_MOVE, h1));
    EXPECT_FLOAT_EQ(picker(f)->hue, 36.f, .01f);
    de_ui_pointer_input last = de_ui_pointer_last(f->base.ui);
    EXPECT_EQ(last.kind, DE_UI_POINTER_PEN);
    EXPECT_EQ(last.phase, DE_UI_POINTER_MOVE);
    EXPECT_FLOAT_EQ(last.pressure, .75f, 1e-6f);
    EXPECT_TRUE(inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_CANCEL, h1));
    EXPECT_EQ(picker(f)->rgba, start);
    EXPECT_F32_EQ(picker(f)->hue, start_hue);
    seen ev = drain(f);
    EXPECT_GE(ev.changed, 3u);
    EXPECT_F32_EQ(ev.last_value, (f32)(start >> 8));
    EXPECT_EQ(ev.clicks, 0u);
    EXPECT_EQ(f->base.ui->widgets->pointer.captured.bits, 0u);
    /* A touch drag that ends normally keeps its colour. */
    de_vec2 a0 = at(f, s->area, 0.f, 0.f), a1 = at(f, s->area, .5f, 1.f);
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, a0));
    EXPECT_TRUE(inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, a1));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, a1);
    EXPECT_F32_EQ(picker(f)->value, 0.f);
    EXPECT_FLOAT_EQ(picker(f)->saturation, .5f, 1e-4f);
    EXPECT_EQ(picker(f)->rgba, 0x000000FFu);
    EXPECT_EQ(f->base.ui->widgets->pointer.captured.bits, 0u);
    EXPECT_EQ(drain(f).clicks, 0u);
    /* Injected input outside the picker is not consumed. */
    EXPECT_FALSE(inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_DOWN, (de_vec2){390, 390}));
    inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_UP, (de_vec2){390, 390});
    EXPECT_FALSE(inject(f, DE_UI_POINTER_PEN, DE_UI_POINTER_MOVE, (de_vec2){NAN, 1}));
}

TEST_F(ui_color, hex_and_alpha_fields_edit_the_colour, color_fx) {
    de_ui_color_state *s = state(f);
    type_into(f, s->hex, "#ff8000");
    EXPECT_EQ(picker(f)->rgba, 0xFF8000FFu); /* six digits keep the alpha */
    seen ev = drain(f);
    EXPECT_EQ(ev.changed, 1u);
    EXPECT_F32_EQ(ev.last_value, (f32)0xFF8000u);
    EXPECT_TRUE(text_is(f, state(f)->hex, "#ff8000")); /* the field being typed in is left alone */
    type_into(f, state(f)->hex, "#12345680");
    EXPECT_EQ(picker(f)->rgba, 0x12345680u);
    EXPECT_TRUE(text_is(f, state(f)->alpha, "128"));
    type_into(f, state(f)->hex, "#12zz"); /* invalid text changes nothing */
    EXPECT_EQ(picker(f)->rgba, 0x12345680u);
    type_into(f, state(f)->alpha, "17");
    EXPECT_EQ(picker(f)->rgba, 0x12345611u);
    type_into(f, state(f)->alpha, "300");
    EXPECT_EQ(picker(f)->rgba, 0x12345611u);
    type_into(f, state(f)->alpha, "");
    EXPECT_EQ(picker(f)->rgba, 0x12345611u);
}

TEST_F(ui_color, swatch_click_and_keyboard_steps, color_fx) {
    de_ui_color_state *s = state(f);
    de_entity second = de_entity_children_next(f->base.world,
                                               de_entity_children_first(f->base.world, s->swatches));
    de_vec2 p = at(f, second, .5f, .5f);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    mouse_button(f, true, p);
    frame(f);
    mouse_button(f, false, p);
    frame(f);
    ui_frame(&f->base);
    EXPECT_EQ(picker(f)->rgba, 0x00FF0080u); /* the swatch's own alpha */
    EXPECT_TRUE(text_is(f, state(f)->hex, "#00FF00"));
    EXPECT_GE(drain(f).changed, 1u);
    s = state(f);
    de_ui__color_increment(f->base.ui, s->hue_strip);
    EXPECT_FLOAT_EQ(picker(f)->hue, 121.f, 1e-3f);
    de_ui__color_decrement(f->base.ui, s->area);
    EXPECT_FLOAT_EQ(picker(f)->value, .99f, 1e-4f);
    EXPECT_EQ(drain(f).changed, 2u);
}

TEST_F(ui_color, eyedropper_request_sample_and_cancel, color_fx) {
    EXPECT_EQ(de_ui_color_picker_sample(f->base.ui, f->picker, &(u32){0x11223344u}), DE_ERR_BUSY);
    de_error_clear();
    EXPECT_FALSE(de_ui_color_picker_sampling(f->base.ui, f->picker));
    de_ui_color_state *s = state(f);
    de_vec2 p = at(f, s->dropper, .5f, .5f);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    mouse_button(f, true, p);
    frame(f);
    mouse_button(f, false, p);
    frame(f);
    ui_frame(&f->base);
    EXPECT_EQ(drain(f).eyedropper, 1u);
    EXPECT_TRUE(de_ui_color_picker_sampling(f->base.ui, f->picker));
    u32 sample = 0xAABBCC00u;
    EXPECT_EQ(de_ui_color_picker_sample(f->base.ui, f->picker, &sample), DE_OK);
    EXPECT_EQ(picker(f)->rgba, 0xAABBCCFFu); /* the picker keeps its alpha */
    EXPECT_FALSE(de_ui_color_picker_sampling(f->base.ui, f->picker));
    EXPECT_EQ(drain(f).changed, 1u);
    /* A second request answered with NULL cancels and changes nothing. */
    mouse_button(f, true, p);
    frame(f);
    mouse_button(f, false, p);
    frame(f);
    ui_frame(&f->base);
    EXPECT_TRUE(de_ui_color_picker_sampling(f->base.ui, f->picker));
    EXPECT_EQ(de_ui_color_picker_sample(f->base.ui, f->picker, NULL), DE_OK);
    EXPECT_EQ(picker(f)->rgba, 0xAABBCCFFu);
    EXPECT_FALSE(de_ui_color_picker_sampling(f->base.ui, f->picker));
    EXPECT_EQ(de_ui_color_picker_sample(f->base.ui, (de_entity){0}, NULL),
              DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}
