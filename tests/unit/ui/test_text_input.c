#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "../input/input_test_util.h"
typedef struct edit_fx {
    ui_fx base;
    de_input *input;
    de_entity editor;
} edit_fx;
static void edit_fx_setup(edit_fx *f) {
    ui_fx_setup(&f->base);
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    de_ui_attach(f->base.ui, NULL);
    f->base.ui->desc.input = f->input;
    de_ui_attach(f->base.ui, f->base.world);
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->editor = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->editor);
    n->width = (de_ui_len){DE_UI_PX, 200};
    n->height = (de_ui_len){DE_UI_PX, 40};
    de_entity_add(f->base.world, f->editor, f->base.ui->advanced->input);
    ui_frame(&f->base);
    de_ui__input_submit(f->base.ui, f->editor);
}
static void edit_fx_teardown(edit_fx *f) {
    ui_fx_teardown(&f->base);
    de_input_destroy(f->input);
}
static void edit_frame(edit_fx *f) {
    if (f->base.ui->desc.text)
        de_text_update(f->base.ui->desc.text);
    input_test_frame(f->input);
    ASSERT_EQ(de_world_run_schedule(f->base.world, DE_SCHEDULE_PRE_UPDATE, INPUT_TEST_DT, 0),
              DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->base.world, DE_SCHEDULE_FIXED_UPDATE, INPUT_TEST_DT, 0),
              DE_OK);
    ui_frame(&f->base);
}
static DeUiTextInput *editing(edit_fx *f) {
    return de_entity_get(f->base.world, f->editor, f->base.ui->advanced->input);
}
TEST_F(ui_text_input, injected_japanese_preedit_then_commit_no_buffer_mutation, edit_fx) {
    input_test_text_edit(f->input, "にほん", 2, 1);
    edit_frame(f);
    DeUiTextInput *in = editing(f);
    EXPECT_EQ(in->length, 0u);
    EXPECT_EQ(in->buffer[0], 0);
    const de_ui_editor *state =
        de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_TRUE(strstr(state->display, "にほん") != NULL);
    EXPECT_TRUE(state->preedit_end > state->preedit_start);
    input_test_text_edit(f->input, "", 0, 0);
    input_test_text(f->input, "日本");
    edit_frame(f);
    in = editing(f);
    EXPECT_EQ(in->length, 6u);
    EXPECT_TRUE(strcmp(in->buffer, "日本") == 0);
    state = de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_EQ(state->preedit_start, state->preedit_end);
}
TEST_F(ui_text_input, preedit_cursor_maps_codepoints_without_changing_selection_or_history,
       edit_fx) {
    const char *committed = "left右";
    ASSERT_EQ(de_ui_text_input_set(f->base.ui, f->editor, (de_str){committed, strlen(committed)}),
              DE_OK);
    ASSERT_TRUE(de_ui_text_input_apply(
        f->base.ui, f->editor,
        &(de_ui_text_edit){.kind = DE_UI_TEXT_SELECT, .caret = 4, .anchor = 7}));
    /* The accent is a separate code point; the emoji occupies four UTF-8 bytes.
     * A nonzero IME selection length must not move the cursor to its far end. */
    const char *preedit = "世e\xcc\x81🌍界";
    const struct {
        i32 cursor, selection;
        u32 byte;
    } cases[] = {{0, 0, 0},
                 {1, 2, 3},
                 {2, 1, 4},
                 {3, 0, 6},
                 {4, 1, 10},
                 {5, 0, 13},
                 {INT32_MAX, INT32_MAX, 13},
                 {-1, -1, 0},
                 {INT32_MIN, 0, 0}};
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        input_test_text_edit(f->input, preedit, cases[i].cursor, cases[i].selection);
        edit_frame(f);
        const de_ui_editor *s =
            de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
        EXPECT_EQ(s->preedit_start, 4u);
        EXPECT_EQ(s->preedit_end, 17u);
        EXPECT_EQ(s->displayed_caret, 4u + cases[i].byte);
        EXPECT_EQ(editing(f)->caret, 4u);
        EXPECT_EQ(s->anchor, 7u);
        EXPECT_TRUE(strcmp(de_ui__input_data(editing(f), s), committed) == 0);
        EXPECT_TRUE(strcmp(de_ui__input_display(s), "left世e\xcc\x81🌍界右") == 0);
        EXPECT_FALSE(de_ui_text_input_undo(f->base.ui, f->editor));
    }
    input_test_text_edit(f->input, "", INT32_MAX, -1);
    edit_frame(f);
    const de_ui_editor *s =
        de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_EQ(s->displayed_caret, 4u);
    EXPECT_EQ(s->preedit_start, s->preedit_end);
    /* Committing replaces the original selection, with one ordinary undo step. */
    input_test_text(f->input, "界");
    edit_frame(f);
    EXPECT_TRUE(strcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, "left界") == 0);
    ASSERT_TRUE(de_ui_text_input_undo(f->base.ui, f->editor));
    EXPECT_TRUE(strcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, committed) == 0);
    s = de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_EQ(editing(f)->caret, 4u);
    EXPECT_EQ(s->anchor, 7u);
    ASSERT_TRUE(de_ui_text_input_redo(f->base.ui, f->editor));
    EXPECT_TRUE(strcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, "left界") == 0);
}
TEST_F(ui_text_input, document_password_preedit_cursor_uses_display_bytes_and_focus_cancel,
       edit_fx) {
    char document[601];
    for (u32 i = 0; i < 100; ++i)
        memcpy(document + 4 * i, "🌍", 4);
    memset(document + 400, 'x', 200);
    document[600] = 0;
    ASSERT_EQ(de_ui_text_input_set(f->base.ui, f->editor, (de_str){document, 600}), DE_OK);
    ASSERT_TRUE(de_ui_text_input_apply(
        f->base.ui, f->editor,
        &(de_ui_text_edit){.kind = DE_UI_TEXT_SELECT, .caret = 600, .anchor = 600}));
    editing(f)->password = true;
    input_test_text_edit(f->input, "e\xcc\x81🌍", 3, 0);
    edit_frame(f);
    const de_ui_editor *s =
        de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_EQ(s->preedit_start, 900u);
    EXPECT_EQ(s->preedit_end, 907u);
    EXPECT_EQ(s->displayed_caret, 907u);
    EXPECT_TRUE(memcmp(de_ui__input_display(s), "\xe2\x80\xa2", 3) == 0);
    EXPECT_TRUE(strcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, document) == 0);
    input_test_key(f->input, DE_KEY_ESCAPE, true);
    edit_frame(f);
    EXPECT_EQ(f->base.ui->advanced->active_input.bits, 0u);
    de_ui__input_refresh(f->base.ui, f->editor);
    s = de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_EQ(s->displayed_caret, 900u);
    EXPECT_EQ(s->preedit_start, s->preedit_end);
    EXPECT_TRUE(strcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, document) == 0);
    EXPECT_FALSE(de_ui_text_input_undo(f->base.ui, f->editor));
}
TEST(ui_text_input, grapheme_selection_word_navigation_and_255_byte_cap) {
    DeUiTextInput in = {0};
    de_ui_editor state = {0};
    const char *utf = "a\xcc\x81👨‍👩‍👧‍👦b";
    ASSERT_TRUE(de_ui__input_replace(&in, &state, (de_str){utf, strlen(utf)}));
    EXPECT_EQ(in.length, 29u);
    de_ui__input_move(&in, &state, -1, false, false);
    EXPECT_EQ(in.caret, 28u);
    de_ui__input_move(&in, &state, -1, true, false);
    EXPECT_EQ(in.caret, 3u);
    EXPECT_EQ(state.anchor, 28u);
    ASSERT_TRUE(de_ui__input_replace(&in, &state, (de_str){"", 0}));
    EXPECT_TRUE(strcmp(in.buffer, "a\xcc\x81"
                                  "b") == 0);
    memset(&in, 0, sizeof in);
    memset(&state, 0, sizeof state);
    char ascii[254];
    memset(ascii, 'x', 253);
    ascii[253] = 0;
    ASSERT_TRUE(de_ui__input_replace(&in, &state, (de_str){ascii, 253}));
    EXPECT_FALSE(de_ui__input_replace(&in, &state, (de_str){"日", 3}));
    EXPECT_EQ(in.length, 253u);
    ASSERT_TRUE(de_ui__input_replace(&in, &state, (de_str){"ab", 2}));
    EXPECT_EQ(in.length, 255u);
    EXPECT_EQ(in.buffer[255], 0);
    memset(&in, 0, sizeof in);
    memset(&state, 0, sizeof state);
    de_ui__input_replace(&in, &state, (de_str){"one two three", 13});
    de_ui__input_move(&in, &state, -1, false, true);
    EXPECT_EQ(in.caret, 8u);
    de_ui__input_move(&in, &state, -1, true, true);
    EXPECT_EQ(in.caret, 4u);
    EXPECT_EQ(state.anchor, 8u);
}
static char clip[256];
static de_result clip_set(const char *s) {
    size_t n = strlen(s);
    if (n >= sizeof clip)
        n = sizeof clip - 1;
    memcpy(clip, s, n);
    memset(clip + n, 0, sizeof clip - n);
    return DE_OK;
}
static size_t clip_get(char *out, size_t cap) {
    size_t n = strlen(clip);
    if (cap) {
        size_t c = n < cap - 1 ? n : cap - 1;
        memcpy(out, clip, c);
        out[c] = 0;
    }
    return n;
}
TEST_F(ui_text_input, injected_select_copy_cut_paste_password_and_multiline_submit, edit_fx) {
    f->base.ui->advanced->clipboard_set = clip_set;
    f->base.ui->advanced->clipboard_get = clip_get;
    input_test_text(f->input, "hello");
    edit_frame(f);
    input_test_key(f->input, DE_KEY_LCTRL, true);
    input_test_key(f->input, DE_KEY_A, true);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_A, false);
    input_test_key(f->input, DE_KEY_C, true);
    edit_frame(f);
    EXPECT_TRUE(strcmp(clip, "hello") == 0);
    input_test_key(f->input, DE_KEY_C, false);
    input_test_key(f->input, DE_KEY_X, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->length, 0u);
    input_test_key(f->input, DE_KEY_X, false);
    input_test_key(f->input, DE_KEY_V, true);
    edit_frame(f);
    EXPECT_TRUE(strcmp(editing(f)->buffer, "hello") == 0);
    input_test_key(f->input, DE_KEY_V, false);
    input_test_key(f->input, DE_KEY_LCTRL, false);
    editing(f)->password = true;
    edit_frame(f);
    const de_ui_editor *state =
        de_entity_get_const(f->base.world, f->editor, f->base.ui->advanced->editor);
    EXPECT_TRUE(strstr(state->display, "hello") == NULL);
    EXPECT_EQ(strlen(state->display), 15u);
    de_event_reader reader = de_event_reader_create(f->base.world, f->base.ui->event);
    input_test_key(f->input, DE_KEY_RETURN, true);
    edit_frame(f);
    const de_ui_event *ev;
    u32 submits = 0;
    while ((ev = de_event_next(f->base.world, &reader)))
        if (ev->kind == DE_UI_EV_SUBMIT)
            ++submits;
    EXPECT_EQ(submits, 1u);
    input_test_key(f->input, DE_KEY_RETURN, false);
    edit_frame(f);
    editing(f)->multiline = true;
    input_test_key(f->input, DE_KEY_RETURN, true);
    edit_frame(f);
    EXPECT_TRUE(strchr(editing(f)->buffer, '\n') != NULL);
}

TEST_F(ui_text_input, keyboard_editor_context_blocks_navigation_submit_and_cancel_once, edit_fx) {
    ui_fx *b = &f->base;
    de_entity button = ui_node(b, (de_entity){0});
    de_entity_add(b->world, button, b->ui->widgets->button);
    de_entity_add(b->world, button, b->ui->widgets->focusable);
    ui_frame(b);
    input_test_text(f->input, "abcd");
    edit_frame(f);
    EXPECT_EQ(de_ui_focused(b->ui).bits, f->editor.bits);
    ASSERT_TRUE(b->ui->advanced->edit_map.id);
    input_test_key(f->input, DE_KEY_LEFT, true);
    edit_frame(f);
    de_action_map ui_map = de_action_map_find(f->input, "ui");
    ASSERT_TRUE(ui_map.id);
    EXPECT_FLOAT_EQ(de_action_value2(f->input, de_action_find(f->input, ui_map, "navigate")).x, 0,
                    0);
    EXPECT_EQ(editing(f)->caret, 3u);
    EXPECT_EQ(de_ui_focused(b->ui).bits, f->editor.bits);
    input_test_key(f->input, DE_KEY_LEFT, false);
    input_test_key(f->input, DE_KEY_RIGHT, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 4u);
    EXPECT_EQ(de_ui_focused(b->ui).bits, f->editor.bits);
    input_test_key(f->input, DE_KEY_RIGHT, false);
    input_test_key(f->input, DE_KEY_SPACE, true);
    input_test_text(f->input, " ");
    de_event_reader reader = de_event_reader_create(b->world, b->ui->event);
    edit_frame(f);
    EXPECT_EQ(editing(f)->length, 5u);
    const de_ui_event *event;
    u32 submits = 0;
    while ((event = de_event_next(b->world, &reader)))
        if (event->kind == DE_UI_EV_SUBMIT || event->kind == DE_UI_EV_CLICK)
            ++submits;
    EXPECT_EQ(submits, 0u);
    input_test_key(f->input, DE_KEY_SPACE, false);
    input_test_key(f->input, DE_KEY_RETURN, true);
    edit_frame(f);
    submits = 0;
    while ((event = de_event_next(b->world, &reader)))
        if (event->kind == DE_UI_EV_SUBMIT)
            ++submits;
    EXPECT_EQ(submits, 1u);
    input_test_key(f->input, DE_KEY_RETURN, false);
    edit_frame(f);
    editing(f)->multiline = true;
    input_test_key(f->input, DE_KEY_RETURN, true);
    edit_frame(f);
    submits = 0;
    while ((event = de_event_next(b->world, &reader)))
        if (event->kind == DE_UI_EV_SUBMIT)
            ++submits;
    EXPECT_EQ(submits, 0u);
    EXPECT_TRUE(strchr(editing(f)->buffer, '\n') != NULL);
    input_test_key(f->input, DE_KEY_RETURN, false);
    input_test_key(f->input, DE_KEY_ESCAPE, true);
    edit_frame(f);
    EXPECT_EQ(b->ui->advanced->active_input.bits, 0u);
    EXPECT_EQ(de_ui_focused(b->ui).bits, 0u);
    edit_frame(f);
    EXPECT_EQ(b->ui->advanced->active_input.bits, 0u);
    input_test_key(f->input, DE_KEY_ESCAPE, false);
    edit_frame(f);
    EXPECT_EQ(b->ui->advanced->active_input.bits, 0u);
}
/* DENG-1347: placeholder text shows only while the value is empty and nothing is composing. */
static bool placeholder_shown(edit_fx *f) {
    const DeUiText *t = de_entity_get_const(f->base.world, f->editor, f->base.ui->ids.text);
    return de_ui__input_placeholder_shown(f->base.ui, f->editor) && t->literal.len == 5 &&
           !memcmp(t->literal.ptr, "Rules", 5);
}
TEST_F(ui_text_input, placeholder_shows_while_empty_hides_when_typed_and_returns_when_cleared,
       edit_fx) {
    de_ui *ui = f->base.ui;
    EXPECT_EQ(de_ui_text_input_get_placeholder(ui, f->editor).len, 0u); /* default: none */
    EXPECT_FALSE(de_ui_text_input_set_placeholder(ui, (de_entity){0},
                                                  (de_str){"x", 1}));
    ASSERT_TRUE(de_ui_text_input_set_placeholder(ui, f->editor, (de_str){"Rules", 5}));
    EXPECT_EQ(de_ui_text_input_get_placeholder(ui, f->editor).len, 5u);
    edit_frame(f);
    EXPECT_TRUE(placeholder_shown(f)); /* empty */
    EXPECT_EQ(de_ui_text_input_get(ui, f->editor).len, 0u); /* the hint is not the value */
    EXPECT_EQ(editing(f)->length, 0u);
    input_test_text(f->input, "a");
    edit_frame(f);
    EXPECT_FALSE(placeholder_shown(f)); /* typed */
    EXPECT_EQ(editing(f)->length, 1u);
    ASSERT_EQ(de_ui_text_input_set(ui, f->editor, (de_str){"", 0}), DE_OK);
    edit_frame(f);
    EXPECT_TRUE(placeholder_shown(f)); /* cleared */
    /* An IME composition hides it while the committed value is still empty. */
    input_test_text_edit(f->input, "にほん", 2, 1);
    edit_frame(f);
    EXPECT_FALSE(placeholder_shown(f));
    EXPECT_EQ(editing(f)->length, 0u);
    input_test_text_edit(f->input, "", 0, 0);
    edit_frame(f);
    EXPECT_TRUE(placeholder_shown(f));
    /* NULL or empty clears it; a too long or NUL-holding string is refused. */
    EXPECT_FALSE(de_ui_text_input_set_placeholder(ui, f->editor, (de_str){"a\0b", 3}));
    char big[300];
    memset(big, 'x', sizeof big);
    EXPECT_FALSE(de_ui_text_input_set_placeholder(ui, f->editor, (de_str){big, 256}));
    EXPECT_TRUE(de_ui_text_input_set_placeholder(ui, f->editor, (de_str){0}));
    edit_frame(f);
    EXPECT_FALSE(placeholder_shown(f));
    EXPECT_EQ(de_ui_text_input_get_placeholder(ui, f->editor).len, 0u);
}
TEST_F(ui_text_input, placeholder_works_on_multiline_inputs, edit_fx) {
    editing(f)->multiline = true;
    ASSERT_TRUE(de_ui_text_input_set_placeholder(f->base.ui, f->editor, (de_str){"Rules", 5}));
    edit_frame(f);
    EXPECT_TRUE(placeholder_shown(f));
    input_test_text(f->input, "x");
    edit_frame(f);
    EXPECT_FALSE(placeholder_shown(f));
}
#if defined(DE_UI_TEST_FONTS)
#include "../text/runtime_test_util.h"
#include "text/glyph_cache_internal.h"
/* DENG-1347 pixel check: the placeholder draws as text quads at the muted alpha, and a typed
 * value draws at the full alpha. */
static u32 text_quads(const ui_fx *b, f32 *alpha) {
    const struct de_ui_render *r = b->ui->render;
    u32 count = 0;
    for (u32 i = 0; i < r->build.count; ++i)
        if (r->build.commands[i].gpu.kind == DE_UI_QUAD_TEXT) {
            ++count;
            *alpha = r->build.commands[i].gpu.color.w;
        }
    return count;
}
TEST_F(ui_text_input, placeholder_draws_muted_then_value_draws_full_alpha, edit_fx) {
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    ui_fx *b = &f->base;
    b->ui->desc.text = fonts.t;
    de_font latin = de_asset_font(fonts.assets, de_asset_id_from("font/latin"));
    de_load_handle load = de_asset_load(fonts.assets, de_asset_id_from("font/latin"), 0);
    ASSERT_EQ(de_asset_wait(fonts.assets, load, 60ULL * 1000000000), (int)DE_LOAD_READY);
    de_text_update(fonts.t);
    DeUiText *text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style =
        (de_text_style){.font = latin, .size_px = 20, .line_height = 1, .color = {1, 1, 1, 1}};
    ASSERT_TRUE(de_ui_text_input_set_placeholder(b->ui, f->editor, (de_str){"Rules", 5}));
    f32 alpha = 0;
    u32 quads = 0;
    for (u32 i = 0; i < 32 && !quads; ++i) { /* glyphs may need a background atlas job */
        edit_frame(f);
        de_text__glyph_jobs_wait(fonts.t);
        de_text_update(fonts.t);
        quads = text_quads(b, &alpha);
    }
    EXPECT_EQ(quads, 5u);
    EXPECT_FLOAT_EQ(alpha, .55f, .001f);
    input_test_text(f->input, "ab");
    for (u32 i = 0; i < 8; ++i) {
        edit_frame(f);
        de_text__glyph_jobs_wait(fonts.t);
        de_text_update(fonts.t);
    }
    edit_frame(f);
    quads = text_quads(b, &alpha);
    EXPECT_EQ(quads, 2u);
    EXPECT_FLOAT_EQ(alpha, 1.f, .001f);
    b->ui->desc.text = NULL;
    de_ui_attach(b->ui, NULL);
    de_asset_release(fonts.assets, load);
    de_text_destroy(fonts.t);
    fonts.t = NULL;
}
typedef struct editor_glyph_gate {
    de_sem started, release;
    de_task_counter counter;
} editor_glyph_gate;
static void editor_glyph_hold(void *user) {
    editor_glyph_gate *gate = user;
    de_sem_post(&gate->started, 1);
    de_sem_wait(&gate->release);
}
TEST_F(ui_text_input, public_rtl_hit_test_mouse_drag_double_word_and_horizontal_scroll, edit_fx) {
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    ui_fx *b = &f->base;
    b->ui->desc.text = fonts.t;
    de_font hebrew = de_asset_font(fonts.assets, de_asset_id_from("font/hebrew"));
    de_load_handle load = de_asset_load(fonts.assets, de_asset_id_from("font/hebrew"), 0);
    ASSERT_EQ(de_asset_wait(fonts.assets, load, 60ULL * 1000000000), (int)DE_LOAD_READY);
    de_text_update(fonts.t);
    DeUiText *text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style =
        (de_text_style){.font = hebrew, .size_px = 20, .line_height = 1, .color = {1, 1, 1, 1}};
    DeUiTextInput *in = editing(f);
    memcpy(in->buffer, "שלום", 9);
    in->length = in->caret = 8;
    de_ui_editor *state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = 8;
    ui_frame(b);
    de_text_layout *layout = NULL;
    de_text_style style = text->style;
    ASSERT_EQ(de_text_layout_build(fonts.t,
                                   &(de_text_layout_desc){.utf8 = {"שלום", 8}, .style = &style},
                                   NULL, &layout),
              DE_OK);
    u32 expected = de_text_layout_hit_test(layout, (de_vec2){0, 10});
    de_text_layout_free(layout);
    de__input_event ev = input_test_event(DE_RAW_MOUSE_BUTTON);
    ev.mouse_button.button = DE_MOUSE_LEFT;
    ev.mouse_button.down = true;
    ev.mouse_button.x = 4;
    ev.mouse_button.y = 14;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, expected);
    ev.mouse_button.down = false;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style.font = fonts.latin;
    in = editing(f);
    memcpy(in->buffer, "one two", 8);
    in->length = in->caret = 7;
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = 7;
    state->last_click = -10;
    ui_frame(b);
    ev.mouse_button.down = true;
    ev.mouse_button.x = 7;
    ev.mouse_button.y = 14;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    input_test_mouse_move(f->input, 80, 14, 73, 0);
    edit_frame(f);
    in = editing(f);
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    EXPECT_TRUE(in->caret != state->anchor);
    ev.mouse_button.down = false;
    ev.mouse_button.x = 7;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    ev.mouse_button.down = true;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    in = editing(f);
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    EXPECT_EQ(state->anchor, 0u);
    EXPECT_EQ(in->caret, 3u);
    ev.mouse_button.down = false;
    de__input_inject(f->input, &ev);
    edit_frame(f);
    in = editing(f);
    memset(in->buffer, 'W', 100);
    in->buffer[100] = 0;
    in->length = in->caret = 100;
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = 100;
    edit_frame(f);
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    EXPECT_TRUE(state->scroll_x > 0);
    for (u32 i = 0; i < 16; ++i)
        edit_frame(f);
    u64 before = 0, after = 0;
    for (u32 i = 0; i < DE_MEM_TAG_BUILTIN_COUNT_; ++i)
        before += de_mem_stats_for_tag(i).alloc_count;
    for (u32 i = 0; i < 100; ++i)
        edit_frame(f);
    for (u32 i = 0; i < DE_MEM_TAG_BUILTIN_COUNT_; ++i)
        after += de_mem_stats_for_tag(i).alloc_count;
    EXPECT_EQ(after, before);
    in = editing(f);
    memcpy(in->buffer, "secret123", sizeof("secret123"));
    in->length = in->caret = 9;
    in->password = true;
    for (u32 i = 0; i < 32; ++i)
        edit_frame(f);
    /* Frame count is not completion: the bullet may need a background atlas job. */
    de_text__glyph_jobs_wait(fonts.t);
    de_text_update(fonts.t);
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    de_text_style password_style =
        ((const DeUiText *)de_entity_get_const(b->world, f->editor, b->ui->ids.text))->style;
    de_text_layout *password_layout = NULL;
    ASSERT_EQ(de_text_layout_build(
                  fonts.t,
                  &(de_text_layout_desc){.utf8 = {state->display, strlen(state->display)},
                                         .style = &password_style},
                  NULL, &password_layout),
              DE_OK);
    de_glyph_quad password_quads[16];
    EXPECT_EQ(de_text_layout_quads(password_layout, password_quads, 16), 9u);
    de_text_layout_free(password_layout);
    b->ui->desc.text = NULL;
    de_ui_attach(b->ui, NULL);
    de_asset_release(fonts.assets, load);
    de_text_destroy(fonts.t);
    fonts.t = NULL;
    runtime_fx_teardown(&fonts);
}
/* DENG-1355: a mirrored single-line field keeps its text at the right edge, draws its caret
 * there, and Left moves toward the end of the text. */
TEST_F(ui_text_input, rtl_field_aligns_right_and_swaps_arrows, edit_fx) {
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    ui_fx *b = &f->base;
    b->ui->desc.text = fonts.t;
    de_font hebrew = de_asset_font(fonts.assets, de_asset_id_from("font/hebrew"));
    de_load_handle load = de_asset_load(fonts.assets, de_asset_id_from("font/hebrew"), 0);
    ASSERT_EQ(de_asset_wait(fonts.assets, load, 60ULL * 1000000000), (int)DE_LOAD_READY);
    de_text_update(fonts.t);
    DeUiText *text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style =
        (de_text_style){.font = hebrew, .size_px = 20, .line_height = 1, .color = {1, 1, 1, 1}};
    de_ui_set_direction(b->ui, DE_UI_DIRECTION_RTL);
    DeUiTextInput *in = editing(f);
    memcpy(in->buffer, "שלום", 9);
    in->length = 8;
    in->caret = 0;
    de_ui_editor *state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = 0;
    edit_frame(f);
    EXPECT_TRUE(de_ui_node_is_mirrored(b->ui, f->editor));
    de_vec4 r = ui_rect(b, f->editor);
    EXPECT_FLOAT_EQ(r.x, 200, .5f); /* the 200 wide field sits at the right of the 400 root */
    de_text_layout *layout = NULL;
    de_text_style style = text->style;
    ASSERT_EQ(de_text_layout_build(fonts.t,
                                   &(de_text_layout_desc){.utf8 = {"שלום", 8},
                                                          .style = &style,
                                                          .direction = DE_DIR_RTL},
                                   NULL, &layout),
              DE_OK);
    f32 text_w = de_text_layout_size(layout).x;
    de_text_layout_free(layout);
    ASSERT_TRUE(text_w > 0);
    /* The text's origin: the field's right edge, less the 4 px inset and the text width. */
    de_vec2 offset = {0};
    f32 wrap = r.z;
    de_ui__input_geometry(b->ui, f->editor, &offset, &wrap, NULL);
    EXPECT_FLOAT_EQ(offset.x, r.z - 4 - text_w, .5f);
    /* The caret at offset 0 of an RTL paragraph is its right end. */
    const struct de_ui_render *render = b->ui->render;
    bool caret_right = false;
    for (u32 i = 0; i < render->build.count; ++i) {
        de_vec4 q = render->build.commands[i].gpu.rect;
        if (q.z == 1 && fabsf(q.x - (r.x + r.z - 4)) < 1.5f)
            caret_right = true;
    }
    EXPECT_TRUE(caret_right);
    input_test_key(f->input, DE_KEY_LEFT, true);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_LEFT, false);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 2u);
    input_test_key(f->input, DE_KEY_RIGHT, true);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_RIGHT, false);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 0u);
    b->ui->desc.text = NULL;
    de_ui_attach(b->ui, NULL);
    de_asset_release(fonts.assets, load);
    de_text_destroy(fonts.t);
    fonts.t = NULL;
    runtime_fx_teardown(&fonts);
}
#endif
TEST_F(ui_text_input, escape_editor_does_not_close_parent_modal, edit_fx) {
    ui_fx *b = &f->base;
    de_entity root = de_entity_parent(b->world, f->editor), modal = ui_node(b, root);
    DeUiNode *node = ui_node_edit(b, modal);
    node->width = (de_ui_len){DE_UI_PX, 300};
    node->height = (de_ui_len){DE_UI_PX, 80};
    DeUiPopup *popup = de_entity_add(b->world, modal, b->ui->ids.popup);
    *popup = (DeUiPopup){.anchor = root, .placement = DE_UI_POPUP_OVERLAY, .modal = true};
    ASSERT_EQ(de_entity_set_parent(b->world, f->editor, modal), DE_OK);
    ui_frame(b);
    de_ui__input_submit(b->ui, f->editor);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_ESCAPE, true);
    edit_frame(f);
    EXPECT_EQ(b->ui->advanced->active_input.bits, 0u);
    EXPECT_TRUE(ui_node_edit(b, modal)->display != DE_UI_NONE);
    input_test_key(f->input, DE_KEY_ESCAPE, false);
    edit_frame(f);
    EXPECT_EQ(b->ui->advanced->active_input.bits, 0u);
    EXPECT_TRUE(ui_node_edit(b, modal)->display != DE_UI_NONE);
}
typedef struct editor_source {
    char text[256], locked[256];
} editor_source;
static void editor_count_chunk(const de_query_chunk *chunk, void *user) {
    *(u32 *)user += chunk->count;
}
static void editor_observe(de_system_ctx *ctx) {
    u32 *count = ctx->user;
    *count = 0;
    de_query_each(ctx->world, ctx->queries[0], editor_count_chunk, count);
}
TEST_F(ui_text_input, actual_committed_binding_refresh_writeback_preedit_and_readonly, edit_fx) {
    ui_fx *b = &f->base;
    static const de_field_info fields[] = {
        DE_FIELD(editor_source, text, DE_FK_STRING, DE_FIELD_DEFAULT),
        DE_FIELD(editor_source, locked, DE_FK_STRING, DE_FIELD_DEFAULT | DE_FIELD_READONLY)};
    de_type_id type;
    ASSERT_EQ(de_type_register_ex(b->types,
                                  &(de_type_desc){.name = "EditorSource",
                                                  .size = sizeof(editor_source),
                                                  .align = _Alignof(editor_source),
                                                  .version = 1,
                                                  .is_pod = true,
                                                  .fields = fields,
                                                  .field_count = 2},
                                  &type, NULL),
              DE_OK);
    de_component component = de_component_register(b->world, type, DE_COMP_SNAPSHOT);
    de_entity source;
    ASSERT_EQ(de_entity_spawn_with(b->world, &component, 1, &source), DE_OK);
    editor_source *data = de_entity_get(b->world, source, component);
    memcpy(data->text, "Captain", sizeof("Captain"));
    memcpy(data->locked, "Locked", sizeof("Locked"));
    de_component binding_id = de_component_find(b->world, "DeUiBinding");
    ASSERT_TRUE(binding_id.id);
    DeUiBinding *binding = de_entity_add(b->world, f->editor, binding_id);
    binding->source = source;
    memcpy(binding->path, "EditorSource.text", sizeof("EditorSource.text"));
    memcpy(binding->property, "text", sizeof("text"));
    binding->mode = DE_UI_BIND_TWO_WAY;
    ui_frame(b);
    EXPECT_TRUE(strcmp(editing(f)->buffer, "Captain") == 0);
    const DeUiText *display = de_entity_get_const(b->world, f->editor, b->ui->ids.text);
    EXPECT_EQ(display->literal.len, 7u);
    EXPECT_TRUE(memcmp(display->literal.ptr, "Captain", 7) == 0);
    data = de_entity_get(b->world, source, component);
    memcpy(data->text, "Pilot", sizeof("Pilot"));
    ui_frame(b);
    EXPECT_TRUE(strcmp(editing(f)->buffer, "Pilot") == 0);
    display = de_entity_get_const(b->world, f->editor, b->ui->ids.text);
    EXPECT_EQ(display->literal.len, 5u);
    u32 changes = 0;
    de_query_term term = {component, DE_READ};
    de_query_filter filter = {component, DE_CHANGED};
    de_query_desc query = {.terms = &term, .term_count = 1, .filters = &filter, .filter_count = 1};
    ASSERT_TRUE(de_system_add(b->world, &(de_system_desc){.name = "editor.source.observe",
                                                          .schedule = DE_SCHEDULE_UPDATE,
                                                          .fn = editor_observe,
                                                          .user = &changes,
                                                          .queries = &query,
                                                          .query_count = 1})
                    .id);
    ASSERT_EQ(de_world_run_schedule(b->world, DE_SCHEDULE_UPDATE, .016f, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(b->world, DE_SCHEDULE_UPDATE, .016f, 0), DE_OK);
    EXPECT_EQ(changes, 0u);
    editing(f)->caret = editing(f)->length;
    de_ui_editor *state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = editing(f)->caret;
    input_test_text_edit(f->input, "にほん", 2, 1);
    edit_frame(f);
    const editor_source *read = de_entity_get_const(b->world, source, component);
    EXPECT_TRUE(strcmp(read->text, "Pilot") == 0);
    ASSERT_EQ(de_world_run_schedule(b->world, DE_SCHEDULE_UPDATE, .016f, 0), DE_OK);
    EXPECT_EQ(changes, 0u);
    input_test_text_edit(f->input, "", 0, 0);
    input_test_text(f->input, "!");
    edit_frame(f);
    read = de_entity_get_const(b->world, source, component);
    EXPECT_TRUE(strcmp(read->text, "Pilot!") == 0);
    ASSERT_EQ(de_world_run_schedule(b->world, DE_SCHEDULE_UPDATE, .016f, 0), DE_OK);
    EXPECT_EQ(changes, 1u);
    binding = de_entity_get(b->world, f->editor, binding_id);
    memcpy(binding->path, "EditorSource.locked", sizeof("EditorSource.locked"));
    ui_frame(b);
    EXPECT_TRUE(strcmp(editing(f)->buffer, "Locked") == 0);
    editing(f)->caret = editing(f)->length;
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = editing(f)->caret;
    input_test_text(f->input, "?");
    edit_frame(f);
    read = de_entity_get_const(b->world, source, component);
    EXPECT_TRUE(strcmp(read->locked, "Locked") == 0);
}
#if defined(DE_UI_TEST_FONTS)
TEST_F(ui_text_input, runtime_password_page_metadata_required_for_retained_extract, edit_fx) {
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    editor_glyph_gate gate = {0};
    ASSERT_EQ(de_sem_init(&gate.started, 0), DE_OK);
    ASSERT_EQ(de_sem_init(&gate.release, 0), DE_OK);
    de_task_submit(fonts.t->glyph_cache->tasks, DE_TASK_POOL_BACKGROUND, editor_glyph_hold, &gate,
                   &gate.counter);
    de_sem_wait(&gate.started);
    ui_fx *b = &f->base;
    b->ui->desc.text = fonts.t;
    DeUiText *text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style = (de_text_style){
        .font = fonts.latin, .size_px = 20, .line_height = 1, .color = {1, 1, 1, 1}};
    DeUiTextInput *in = editing(f);
    memcpy(in->buffer, "secret123", sizeof("secret123"));
    in->length = in->caret = 9;
    in->password = true;
    for (u32 i = 0; i < 32; ++i)
        edit_frame(f);
    /* All UI frames finish while the sole glyph worker is held. */
    u64 pending = de_text_get_stats(fonts.t).runtime_pending;
    de_sem_post(&gate.release, 1);
    de_task_wait(fonts.t->glyph_cache->tasks, &gate.counter);
    de_sem_destroy(&gate.started);
    de_sem_destroy(&gate.release);
    EXPECT_GT(pending, 0u);
    de_text__glyph_jobs_wait(fonts.t);
    de_text_update(fonts.t);
    const de_ui_editor *state = de_entity_get_const(b->world, f->editor, b->ui->advanced->editor);
    de_text_style style = text->style;
    de_text_layout *layout = NULL;
    ASSERT_EQ(
        de_text_layout_build(fonts.t,
                             &(de_text_layout_desc){
                                 .utf8 = {state->display, strlen(state->display)}, .style = &style},
                             NULL, &layout),
        DE_OK);
    de_glyph_quad quads[16] = {0};
    ASSERT_EQ(de_text_layout_quads(layout, quads, 16), 9u);
    de_text_page_info info = {0};
    EXPECT_EQ(de_text_get_page_info(fonts.t, quads[0].font, quads[0].atlas_page, &info), DE_OK);
    de_text_layout_free(layout);
    b->ui->desc.text = NULL;
    de_ui_attach(b->ui, NULL);
    de_text_destroy(fonts.t);
    fonts.t = NULL;
    runtime_fx_teardown(&fonts);
}
#endif

TEST_F(ui_text_input, script_document_growth_unicode_history_and_cleanup, edit_fx) {
    char script[65537];
    for (u32 i = 0; i < 65536; ++i)
        script[i] = i % 64 == 63 ? '\n' : 'x';
    script[65536] = 0;
    ASSERT_EQ(de_ui_text_input_set(f->base.ui, f->editor, (de_str){script, 65536}), DE_OK);
    DeUiTextInput *in = editing(f);
    in->multiline = true;
    in->caret = 65536;
    de_ui_editor *s = de_entity_get(f->base.world, f->editor, f->base.ui->advanced->editor);
    s->anchor = in->caret;
    input_test_text(f->input, "a\xcc\x81👨‍👩‍👧‍👦");
    edit_frame(f);
    de_str document = de_ui_text_input_get(f->base.ui, f->editor);
    ASSERT_EQ(document.len, 65564u);
    EXPECT_TRUE(memcmp(document.ptr, script, 65536) == 0);
    input_test_key(f->input, DE_KEY_BACKSPACE, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->length, 65539u); /* Entire ZWJ family deleted. */
    input_test_key(f->input, DE_KEY_BACKSPACE, false);
    edit_frame(f);
    ASSERT_TRUE(de_ui_text_input_undo(f->base.ui, f->editor));
    EXPECT_EQ(editing(f)->length, 65564u);
    ASSERT_TRUE(de_ui_text_input_undo(f->base.ui, f->editor));
    EXPECT_EQ(editing(f)->length, 65536u);
    EXPECT_EQ(editing(f)->caret, 65536u);
    ASSERT_TRUE(de_ui_text_input_redo(f->base.ui, f->editor));
    EXPECT_EQ(editing(f)->length, 65564u);
    input_test_text(f->input, "!");
    edit_frame(f);
    EXPECT_FALSE(de_ui_text_input_redo(f->base.ui, f->editor));
    document = de_ui_text_input_get(f->base.ui, f->editor);
    EXPECT_EQ(document.ptr[document.len - 1], '!');
    /* Replacing from an overlapping borrowed slice is supported, and clears history. */
    ASSERT_EQ(de_ui_text_input_set(f->base.ui, f->editor, (de_str){document.ptr + 65000, 100}),
              DE_OK);
    EXPECT_EQ(de_ui_text_input_get(f->base.ui, f->editor).len, 100u);
    EXPECT_FALSE(de_ui_text_input_undo(f->base.ui, f->editor));
    de_entity_remove(f->base.world, f->editor, f->base.ui->advanced->input);
    ui_frame(&f->base);
    EXPECT_TRUE(f->base.ui->advanced->documents == NULL);
}

#if defined(DE_UI_TEST_FONTS)
TEST_F(ui_text_input, vertical_caret_retains_column_selection_and_scrolls_multiline, edit_fx) {
    runtime_fx fonts = {0};
    runtime_fx_setup(&fonts);
    ui_fx *b = &f->base;
    b->ui->desc.text = fonts.t;
    DeUiText *text = de_entity_get(b->world, f->editor, b->ui->ids.text);
    text->style = (de_text_style){
        .font = fonts.latin, .size_px = 20, .line_height = 1, .color = {1, 1, 1, 1}};
    const char *document = "abcdef\nx\nabcdef\nlast";
    ASSERT_EQ(de_ui_text_input_set(b->ui, f->editor, (de_str){document, strlen(document)}), DE_OK);
    editing(f)->multiline = true;
    editing(f)->caret = 5;
    de_ui_editor *state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    state->anchor = 5;
    input_test_key(f->input, DE_KEY_DOWN, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 8u);
    input_test_key(f->input, DE_KEY_DOWN, false);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_LSHIFT, true);
    input_test_key(f->input, DE_KEY_DOWN, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 14u);
    state = de_entity_get(b->world, f->editor, b->ui->advanced->editor);
    EXPECT_EQ(state->anchor, 8u);
    EXPECT_TRUE(state->scroll_y > 0);
    input_test_key(f->input, DE_KEY_DOWN, false);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_LSHIFT, false);
    input_test_key(f->input, DE_KEY_UP, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 8u);
    input_test_key(f->input, DE_KEY_UP, false);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_UP, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->caret, 5u);
    input_test_key(f->input, DE_KEY_UP, false);
    edit_frame(f);
    b->ui->desc.text = NULL;
    de_ui_attach(b->ui, NULL);
    de_text_destroy(fonts.t);
    fonts.t = NULL;
    runtime_fx_teardown(&fonts);
}
#endif

typedef struct edit_journal {
    de_ui_text_edit edits[128];
    char payload[128][128];
    u32 count;
} edit_journal;
static void record_edit(de_entity entity, const de_ui_text_edit *edit, void *user) {
    (void)entity;
    edit_journal *j = user;
    ASSERT_TRUE(j->count < 128);
    ASSERT_TRUE(edit->text.len < 128);
    u32 i = j->count++;
    j->edits[i] = *edit;
    if (edit->text.len)
        memcpy(j->payload[i], edit->text.ptr, edit->text.len);
    j->edits[i].text.ptr = j->payload[i];
}
TEST(ui_text_input, committed_edit_journal_replays_in_fresh_world_without_raw_input) {
    edit_fx live = {0};
    edit_fx_setup(&live);
    edit_journal journal = {0};
    de_ui_set_text_edit_observer(live.base.ui, record_edit, &journal);
    input_test_text(live.input, "abc\n日本");
    edit_frame(&live);
    input_test_key(live.input, DE_KEY_LEFT, true);
    edit_frame(&live);
    input_test_key(live.input, DE_KEY_LEFT, false);
    edit_frame(&live);
    input_test_text(live.input, "!");
    edit_frame(&live);
    input_test_key(live.input, DE_KEY_LCTRL, true);
    input_test_key(live.input, DE_KEY_Z, true);
    edit_frame(&live);
    input_test_key(live.input, DE_KEY_Z, false);
    edit_frame(&live);
    input_test_key(live.input, DE_KEY_LSHIFT, true);
    input_test_key(live.input, DE_KEY_Z, true);
    edit_frame(&live);
    de_str expected = de_ui_text_input_get(live.base.ui, live.editor);
    char result[128];
    memcpy(result, expected.ptr, expected.len + 1);
    u32 caret = editing(&live)->caret;
    const de_ui_editor *s =
        de_entity_get_const(live.base.world, live.editor, live.base.ui->advanced->editor);
    u32 anchor = s->anchor;
    EXPECT_TRUE(journal.count > 4);
    edit_fx_teardown(&live);
    edit_fx replay = {0};
    edit_fx_setup(&replay);
    for (u32 i = 0; i < journal.count; ++i)
        ASSERT_TRUE(de_ui_text_input_apply(replay.base.ui, replay.editor, &journal.edits[i]));
    de_str actual = de_ui_text_input_get(replay.base.ui, replay.editor);
    EXPECT_TRUE(strcmp(actual.ptr, result) == 0);
    EXPECT_EQ(editing(&replay)->caret, caret);
    s = de_entity_get_const(replay.base.world, replay.editor, replay.base.ui->advanced->editor);
    EXPECT_EQ(s->anchor, anchor);
    /* Replayed commands build actual undo history, rather than just installing snapshots. */
    ASSERT_TRUE(de_ui_text_input_undo(replay.base.ui, replay.editor));
    EXPECT_TRUE(strcmp(de_ui_text_input_get(replay.base.ui, replay.editor).ptr, "abc\n日本") == 0);
    edit_fx_teardown(&replay);
}

static char document_clipboard[8193];
static size_t document_clip_get(char *out, size_t cap) {
    size_t n = strlen(document_clipboard);
    if (out && cap) {
        size_t copy = n < cap - 1 ? n : cap - 1;
        memcpy(out, document_clipboard, copy);
        out[copy] = 0;
    }
    return n;
}
static de_result document_clip_set(const char *text) {
    size_t n = strlen(text);
    if (n >= sizeof document_clipboard)
        return DE_ERR_INVALID_ARGUMENT;
    memmove(document_clipboard, text, n + 1);
    return DE_OK;
}
TEST_F(ui_text_input, document_clipboard_paste_cut_and_undo_preserve_all_bytes, edit_fx) {
    memset(document_clipboard, 's', 8192);
    document_clipboard[8192] = 0;
    f->base.ui->advanced->clipboard_get = document_clip_get;
    f->base.ui->advanced->clipboard_set = document_clip_set;
    input_test_key(f->input, DE_KEY_LCTRL, true);
    input_test_key(f->input, DE_KEY_V, true);
    edit_frame(f);
    ASSERT_EQ(editing(f)->length, 8192u);
    EXPECT_TRUE(memcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, document_clipboard, 8192) ==
                0);
    input_test_key(f->input, DE_KEY_V, false);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_A, true);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_A, false);
    edit_frame(f);
    input_test_key(f->input, DE_KEY_X, true);
    edit_frame(f);
    EXPECT_EQ(editing(f)->length, 0u);
    EXPECT_EQ(strlen(document_clipboard), 8192u);
    ASSERT_TRUE(de_ui_text_input_undo(f->base.ui, f->editor));
    EXPECT_EQ(editing(f)->length, 8192u);
    EXPECT_TRUE(memcmp(de_ui_text_input_get(f->base.ui, f->editor).ptr, document_clipboard, 8192) ==
                0);
}
