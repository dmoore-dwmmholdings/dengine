/* DENG-934: form field validation, context menus, modal sheets, autocomplete and the IME
 * composition guard of text inputs. All driven by synthetic input (headless). */
#include "nav_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "style_test_util.h"

static de_vec2 center(nav_fx *f, de_entity e) {
    de_vec4 r = ui_rect(&f->base, e);
    return (de_vec2){r.x + r.z / 2, r.y + r.w / 2};
}
static void mouse(nav_fx *f, de_mouse_button button, de_vec2 p) {
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    nav_frame(f);
    for (u32 down = 1; down < 3; ++down) {
        de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
        event.mouse_button.button = (u8)button;
        event.mouse_button.down = down == 1;
        event.mouse_button.x = p.x;
        event.mouse_button.y = p.y;
        event.mouse_button.clicks = 1;
        de__input_inject(f->input, &event);
        nav_frame(f);
    }
}
typedef struct seen {
    u32 count, kinds[8];
    de_entity targets[8];
    de_name actions[8];
    f32 values[8];
} seen;
static seen drain(nav_fx *f, de_ui_event_kind a, de_ui_event_kind b) {
    seen s = {0};
    const de_ui_event *e;
    while ((e = de_event_next(f->base.world, &f->events)))
        if ((e->kind == a || e->kind == b) && s.count < 8) {
            s.kinds[s.count] = e->kind;
            s.targets[s.count] = e->target;
            s.actions[s.count] = e->action;
            s.values[s.count++] = e->value;
        }
    return s;
}
static de_entity child_at(nav_fx *f, de_entity parent, u32 index) {
    de_entity c = de_entity_children_first(f->base.world, parent);
    while (c.bits && index--)
        c = de_entity_children_next(f->base.world, c);
    return c;
}
static de_entity last_child(nav_fx *f, de_entity parent) {
    de_entity last = {0};
    for (de_entity c = de_entity_children_first(f->base.world, parent); c.bits;
         c = de_entity_children_next(f->base.world, c))
        last = c;
    return last;
}

/* ---------- Validation ---------- */

TEST_F(ui_forms, validation_states_show_message_last_with_class_and_mark, nav_fx) {
    de_ui *ui = f->base.ui;
    de_ui_advanced *a = ui->advanced;
    de_entity field = ui_node(&f->base, f->root), label = ui_node(&f->base, field),
              control = ui_node(&f->base, field);
    ui_node_edit(&f->base, field)->direction = DE_UI_COLUMN;
    EXPECT_EQ(de_ui_form_field_get(ui, field), DE_UI_VALIDATION_NONE);
    EXPECT_FALSE(de_ui_form_field_set(ui, field, (de_ui_validation)7, (de_name){0}));
    de_entity bare = de_entity_spawn(f->base.world);
    EXPECT_FALSE(de_ui_form_field_set(ui, bare, DE_UI_VALIDATION_ERROR, (de_name){0}));
    ASSERT_TRUE(de_ui_form_field_set(ui, field, DE_UI_VALIDATION_ERROR, de_name_from("bad")));
    DeUiFormField *ff = de_entity_get(f->base.world, field, a->form_field);
    ff->control = control;
    nav_frame(f);
    EXPECT_EQ(de_ui_form_field_get(ui, field), DE_UI_VALIDATION_ERROR);
    const de_ui_field_state *s = de_entity_get_const(f->base.world, field, a->field_state);
    ASSERT_TRUE(s && s->message.bits);
    EXPECT_EQ(last_child(f, field).bits, s->message.bits);
    const DeUiNode *mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->display, DE_UI_FLEX);
    EXPECT_EQ(mn->style_class.hash, de_name_from("ui_field_error").hash);
    const DeUiText *text = de_entity_get_const(f->base.world, s->message, ui->ids.text);
    EXPECT_EQ(text->loc_id.hash, de_name_from("bad").hash);
    const de_ui_field_mark *mark = de_entity_get_const(f->base.world, control, a->field_mark);
    ASSERT_TRUE(mark);
    EXPECT_EQ(mark->owner.bits, field.bits);
    EXPECT_FALSE(de_entity_has(f->base.world, label, a->field_mark));
    /* A child added later still goes above the message. */
    de_entity extra = ui_node(&f->base, field);
    ASSERT_TRUE(de_ui_form_field_set(ui, field, DE_UI_VALIDATION_WARNING, de_name_from("hm")));
    nav_frame(f);
    s = de_entity_get_const(f->base.world, field, a->field_state);
    EXPECT_EQ(last_child(f, field).bits, s->message.bits);
    EXPECT_NE(last_child(f, field).bits, extra.bits);
    mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->style_class.hash, de_name_from("ui_field_warning").hash);
    ASSERT_TRUE(de_ui_form_field_set(ui, field, DE_UI_VALIDATION_VALID, (de_name){0}));
    nav_frame(f);
    mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->display, DE_UI_NONE); /* no message text */
    EXPECT_EQ(mn->style_class.hash, de_name_from("ui_field_valid").hash);
    /* Clearing the control moves the mark to the container. */
    ff = de_entity_get(f->base.world, field, a->form_field);
    ff->control = (de_entity){0};
    ASSERT_TRUE(de_ui_form_field_set(ui, field, DE_UI_VALIDATION_NONE, de_name_from("bad")));
    nav_frame(f);
    EXPECT_FALSE(de_entity_has(f->base.world, control, a->field_mark));
    EXPECT_TRUE(de_entity_has(f->base.world, field, a->field_mark));
    mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->display, DE_UI_NONE);
}

/* DENG-1350: a literal (non-loc) error message, and a cleared literal on the next plain set. */
TEST_F(ui_forms, literal_message_shows_without_a_loc_id_and_clears, nav_fx) {
    de_ui *ui = f->base.ui;
    de_ui_advanced *a = ui->advanced;
    de_entity field = ui_node(&f->base, f->root), control = ui_node(&f->base, field);
    (void)control;
    ui_node_edit(&f->base, field)->direction = DE_UI_COLUMN;
    EXPECT_FALSE(de_ui_form_field_set_text(ui, (de_entity){0}, DE_UI_VALIDATION_ERROR, "x"));
    ASSERT_TRUE(de_ui_form_field_set_text(ui, field, DE_UI_VALIDATION_ERROR, "Name is taken"));
    nav_frame(f);
    const de_ui_field_state *s = de_entity_get_const(f->base.world, field, a->field_state);
    ASSERT_TRUE(s);
    const DeUiText *t = de_entity_get_const(f->base.world, s->message, ui->ids.text);
    const DeUiNode *mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->display, DE_UI_FLEX);
    EXPECT_FALSE(t->loc_id.hash);
    EXPECT_STREQ(t->text, "Name is taken");
    EXPECT_EQ(mn->style_class.hash, de_name_from("ui_field_error").hash);
    EXPECT_STREQ(de_ui__text_content(ui, t).ptr, "Name is taken");
    /* A new literal replaces the text. */
    ASSERT_TRUE(de_ui_form_field_set_text(ui, field, DE_UI_VALIDATION_WARNING, "Too short"));
    nav_frame(f);
    s = de_entity_get_const(f->base.world, field, a->field_state);
    t = de_entity_get_const(f->base.world, s->message, ui->ids.text);
    EXPECT_STREQ(t->text, "Too short");
    /* An empty literal shows no message; the plain setter keeps the old behavior. */
    ASSERT_TRUE(de_ui_form_field_set_text(ui, field, DE_UI_VALIDATION_ERROR, ""));
    nav_frame(f);
    mn = de_entity_get_const(f->base.world, s->message, ui->ids.node);
    EXPECT_EQ(mn->display, DE_UI_NONE);
    ASSERT_TRUE(de_ui_form_field_set_text(ui, field, DE_UI_VALIDATION_ERROR, "Again"));
    ASSERT_TRUE(de_ui_form_field_set(ui, field, DE_UI_VALIDATION_ERROR, de_name_from("bad")));
    nav_frame(f);
    s = de_entity_get_const(f->base.world, field, a->field_state);
    t = de_entity_get_const(f->base.world, s->message, ui->ids.text);
    EXPECT_EQ(t->loc_id.hash, de_name_from("bad").hash);
    EXPECT_EQ(s->literal[0], 0);
}
/* DENG-1351: the validation marks default to green/amber/red and a sheet can retheme them. */
TEST_F(ui_forms, validation_mark_colors_default_and_follow_style_classes, nav_fx) {
    de_ui *ui = f->base.ui;
    de_vec4 c = de_ui__field_mark_color(ui, DE_UI_VALIDATION_VALID);
    EXPECT_FLOAT_EQ(c.x, .30f, 1e-4f);
    EXPECT_FLOAT_EQ(c.y, .69f, 1e-4f);
    c = de_ui__field_mark_color(ui, DE_UI_VALIDATION_WARNING);
    EXPECT_FLOAT_EQ(c.x, .88f, 1e-4f);
    c = de_ui__field_mark_color(ui, DE_UI_VALIDATION_ERROR);
    EXPECT_FLOAT_EQ(c.x, .90f, 1e-4f);
    EXPECT_FLOAT_EQ(de_ui__field_mark_color(ui, DE_UI_VALIDATION_NONE).w, 0, 0);
    ASSERT_EQ(style_install(ui, "[style.\"panel.ui_field_mark_error\"]\n"
                                "border_color = \"#ff8800\"\n"),
              DE_OK);
    c = de_ui__field_mark_color(ui, DE_UI_VALIDATION_ERROR);
    EXPECT_FLOAT_EQ(c.x, 1.f, 1e-3f);
    EXPECT_FLOAT_EQ(c.y, .2462f, 1e-3f); /* sheet colours are linear: sRGB 0x88 */
    EXPECT_FLOAT_EQ(c.z, 0.f, 1e-3f);
    c = de_ui__field_mark_color(ui, DE_UI_VALIDATION_VALID); /* other states keep the default */
    EXPECT_FLOAT_EQ(c.x, .30f, 1e-4f);
}

/* ---------- Context menu ---------- */

static de_entity menu_target(nav_fx *f) {
    de_entity t = nav_node(f, f->root, 20, 20, 0, DE_UI_WIDGET_BUTTON);
    DeUiContextMenu *m = de_entity_add(f->base.world, t, f->base.ui->advanced->context_menu);
    m->items[0] = de_name_from("copy");
    m->items[1] = de_name_from("paste");
    m->items[2] = de_name_from("delete");
    m->item_count = 3;
    m->disabled = 1u << 2;
    m->hold = .1f;
    nav_frame(f);
    return t;
}
static de_entity menu_popup(nav_fx *f, de_entity t) {
    const de_ui_menu_state *s =
        de_entity_get_const(f->base.world, t, f->base.ui->advanced->menu_state);
    return s ? s->popup : (de_entity){0};
}
TEST_F(ui_forms, context_menu_right_click_navigate_select_and_restore_focus, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity other = nav_node(f, f->root, 300, 20, 0, DE_UI_WIDGET_BUTTON);
    de_entity t = menu_target(f);
    de_ui_set_focus(ui, t);
    mouse(f, DE_MOUSE_RIGHT, center(f, t));
    nav_frame(f);
    ASSERT_TRUE(de_ui_context_menu_is_open(ui, t));
    de_entity popup = menu_popup(f, t);
    EXPECT_EQ(de_entity_children_count(f->base.world, popup), 3u);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 0).bits);
    EXPECT_FALSE(de_ui__widget_enabled(ui, child_at(f, popup, 2)));
    /* Focus is trapped in the modal menu. */
    de_ui_set_focus(ui, other);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 0).bits);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 1).bits);
    nav_key(f, DE_KEY_HOME);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 0).bits);
    nav_key(f, DE_KEY_END);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 1).bits); /* item 2 is disabled */
    (void)drain(f, DE_UI_EV_MENU_SELECT, DE_UI_EV_MENU_SELECT);
    nav_key(f, DE_KEY_RETURN);
    nav_frame(f);
    seen got = drain(f, DE_UI_EV_MENU_SELECT, DE_UI_EV_MENU_SELECT);
    ASSERT_EQ(got.count, 1u);
    EXPECT_EQ(got.targets[0].bits, t.bits);
    EXPECT_EQ(got.actions[0].hash, de_name_from("paste").hash);
    EXPECT_TRUE(got.values[0] == 1.f);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t));
    EXPECT_FALSE(de_entity_alive(f->base.world, popup));
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, t.bits);
}
TEST_F(ui_forms, context_menu_keyboard_open_escape_and_outside_press, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity t = menu_target(f);
    de_ui_set_focus(ui, t);
    input_test_key(f->input, DE_KEY_LSHIFT, true);
    nav_key(f, DE_KEY_F10);
    input_test_key(f->input, DE_KEY_LSHIFT, false);
    nav_frame(f);
    ASSERT_TRUE(de_ui_context_menu_is_open(ui, t));
    de_entity popup = menu_popup(f, t);
    EXPECT_TRUE(ui_rect(&f->base, popup).y >= ui_rect(&f->base, t).y + ui_rect(&f->base, t).w - 1);
    EXPECT_EQ(de_ui_focused(ui).bits, child_at(f, popup, 0).bits);
    nav_key(f, DE_KEY_ESCAPE);
    nav_frame(f);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t));
    EXPECT_EQ(de_ui_focused(ui).bits, t.bits);
    (void)drain(f, DE_UI_EV_MENU_SELECT, DE_UI_EV_MENU_SELECT);
    /* The Menu key, then a press outside. */
    nav_key(f, DE_KEY_MENU);
    nav_frame(f);
    ASSERT_TRUE(de_ui_context_menu_is_open(ui, t));
    mouse(f, DE_MOUSE_LEFT, (de_vec2){500, 350});
    nav_frame(f);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t));
    EXPECT_EQ(drain(f, DE_UI_EV_MENU_SELECT, DE_UI_EV_MENU_SELECT).count, 0u);
    /* The API: at a point, and false with no items. */
    ASSERT_TRUE(de_ui_context_menu_open(ui, t, (de_vec2){30, 30}));
    EXPECT_TRUE(de_ui_context_menu_is_open(ui, t));
    de_ui_context_menu_close(ui, t);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t));
    DeUiContextMenu *m = de_entity_get(f->base.world, t, ui->advanced->context_menu);
    m->item_count = 0;
    EXPECT_FALSE(de_ui_context_menu_open(ui, t, (de_vec2){30, 30}));
}
TEST_F(ui_forms, context_menu_long_press_touch_opens_without_click, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity t = menu_target(f);
    de_vec2 p = center(f, t);
    (void)drain(f, DE_UI_EV_CLICK, DE_UI_EV_CLICK);
    de_ui_pointer_input down = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_DOWN,
                                .position = p};
    de_ui_pointer_inject(ui, &down);
    for (u32 i = 0; i < 3; ++i)
        nav_frame(f);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t)); /* 0.05 s of a 0.1 s hold */
    for (u32 i = 0; i < 6; ++i)
        nav_frame(f);
    ASSERT_TRUE(de_ui_context_menu_is_open(ui, t));
    de_ui_pointer_input up = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_UP,
                              .position = p};
    de_ui_pointer_inject(ui, &up);
    nav_frame(f);
    EXPECT_TRUE(de_ui_context_menu_is_open(ui, t));
    seen clicks = drain(f, DE_UI_EV_CLICK, DE_UI_EV_CLICK);
    for (u32 i = 0; i < clicks.count; ++i)
        EXPECT_NE(clicks.targets[i].bits, t.bits);
    de_ui_context_menu_close(ui, t);
    /* A press that moves is a drag, not a long press. */
    de_ui_pointer_inject(ui, &down);
    nav_frame(f);
    de_ui_pointer_input move = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_MOVE,
                                .position = {p.x + 15, p.y}};
    de_ui_pointer_inject(ui, &move);
    for (u32 i = 0; i < 12; ++i)
        nav_frame(f);
    EXPECT_FALSE(de_ui_context_menu_is_open(ui, t));
    de_ui_pointer_inject(ui, &up);
    nav_frame(f);
}

/* ---------- Modal sheet ---------- */

TEST_F(ui_forms, modal_sheet_traps_focus_dismisses_and_restores, nav_fx) {
    de_ui *ui = f->base.ui;
    de_ui_advanced *a = ui->advanced;
    de_entity outside = nav_node(f, f->root, 300, 20, 0, DE_UI_WIDGET_BUTTON);
    de_entity sheet = ui_node(&f->base, f->root), panel = ui_node(&f->base, sheet);
    DeUiNode *pn = ui_node_edit(&f->base, panel);
    pn->width = (de_ui_len){DE_UI_PX, 200};
    pn->height = (de_ui_len){DE_UI_PX, 100};
    de_entity one = nav_node(f, panel, 10, 10, 0, DE_UI_WIDGET_BUTTON),
              two = nav_node(f, panel, 10, 50, 0, DE_UI_WIDGET_BUTTON);
    DeUiModalSheet *m = de_entity_add(f->base.world, sheet, a->sheet);
    m->dismissible = true;
    nav_frame(f);
    EXPECT_EQ(ui_node_edit(&f->base, sheet)->display, DE_UI_NONE);
    de_ui_set_focus(ui, outside);
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, true));
    nav_frame(f);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, one.bits);
    de_vec4 r = ui_rect(&f->base, sheet);
    EXPECT_TRUE(r.z >= 599 && r.w >= 399);
    for (u32 i = 0; i < 4; ++i) {
        nav_key(f, DE_KEY_TAB);
        de_entity now = de_ui_focused(ui);
        EXPECT_TRUE(now.bits == one.bits || now.bits == two.bits);
    }
    de_ui_set_focus(ui, outside);
    EXPECT_NE(de_ui_focused(ui).bits, outside.bits);
    /* A tap inside the panel does not dismiss. */
    (void)drain(f, DE_UI_EV_DISMISS, DE_UI_EV_DISMISS);
    mouse(f, DE_MOUSE_LEFT, (de_vec2){150, 90});
    EXPECT_EQ(drain(f, DE_UI_EV_DISMISS, DE_UI_EV_DISMISS).count, 0u);
    EXPECT_TRUE(((DeUiModalSheet *)de_entity_get(f->base.world, sheet, a->sheet))->open);
    nav_key(f, DE_KEY_ESCAPE);
    nav_frame(f);
    seen got = drain(f, DE_UI_EV_DISMISS, DE_UI_EV_DISMISS);
    ASSERT_EQ(got.count, 1u);
    EXPECT_EQ(got.targets[0].bits, sheet.bits);
    EXPECT_FALSE(((DeUiModalSheet *)de_entity_get(f->base.world, sheet, a->sheet))->open);
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    EXPECT_EQ(ui_node_edit(&f->base, sheet)->display, DE_UI_NONE);
    /* Reopen, tap the scrim. */
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, true));
    nav_frame(f);
    nav_frame(f);
    mouse(f, DE_MOUSE_LEFT, (de_vec2){500, 350});
    nav_frame(f);
    EXPECT_EQ(drain(f, DE_UI_EV_DISMISS, DE_UI_EV_DISMISS).count, 1u);
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    /* Not dismissible: Escape keeps it open; the app closes it without DISMISS. */
    m = de_entity_get(f->base.world, sheet, a->sheet);
    m->dismissible = false;
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, true));
    nav_frame(f);
    nav_frame(f);
    nav_key(f, DE_KEY_ESCAPE);
    nav_frame(f);
    EXPECT_TRUE(((DeUiModalSheet *)de_entity_get(f->base.world, sheet, a->sheet))->open);
    EXPECT_NE(ui_node_edit(&f->base, sheet)->display, DE_UI_NONE);
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, false));
    nav_frame(f);
    nav_frame(f);
    EXPECT_EQ(drain(f, DE_UI_EV_DISMISS, DE_UI_EV_DISMISS).count, 0u);
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    EXPECT_FALSE(de_entity_has(f->base.world, sheet, ui->ids.popup));
}

/* ---------- Text input: autocomplete and IME ---------- */

static de_entity text_field(nav_fx *f) {
    de_entity e = ui_node(&f->base, f->root);
    DeUiNode *n = ui_node_edit(&f->base, e);
    n->width = (de_ui_len){DE_UI_PX, 200};
    n->height = (de_ui_len){DE_UI_PX, 30};
    de_entity_add(f->base.world, e, f->base.ui->advanced->input);
    de_entity_add(f->base.world, e, f->base.ui->advanced->autocomplete);
    nav_frame(f);
    de_ui_set_focus(f->base.ui, e);
    nav_frame(f);
    return e;
}
static u32 caret(nav_fx *f, de_entity e) {
    const DeUiTextInput *in = de_entity_get_const(f->base.world, e, f->base.ui->advanced->input);
    return in ? in->caret : UINT32_MAX;
}
static bool text_is(nav_fx *f, de_entity e, const char *want) {
    de_str t = de_ui_text_input_get(f->base.ui, e);
    return t.len == strlen(want) && !memcmp(t.ptr, want, t.len);
}
TEST_F(ui_forms, autocomplete_keyboard_and_click_accept_replace_span, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity e = text_field(f);
    ASSERT_EQ(ui->advanced->active_input.bits, e.bits);
    input_test_text(f->input, "I like ap");
    nav_frame(f);
    ASSERT_TRUE(text_is(f, e, "I like ap"));
    de_str items[] = {de_str_from_cstr("apple"), de_str_from_cstr("apricot"),
                      de_str_from_cstr("avocado")};
    ASSERT_TRUE(de_ui_autocomplete_set(ui, e, items, 3, 7, 9));
    nav_frame(f);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), UINT32_MAX);
    const de_ui_complete_state *s =
        de_entity_get_const(f->base.world, e, ui->advanced->complete_state);
    ASSERT_TRUE(s && s->popup.bits);
    de_entity popup = s->popup;
    EXPECT_EQ(de_entity_children_count(f->base.world, popup), 3u);
    EXPECT_TRUE(ui_rect(&f->base, popup).y >= ui_rect(&f->base, e).y + 29);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), 0u);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), 1u);
    nav_key(f, DE_KEY_UP);
    nav_key(f, DE_KEY_UP);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), 2u); /* wraps */
    nav_key(f, DE_KEY_DOWN);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), 1u);
    (void)drain(f, DE_UI_EV_COMPLETE, DE_UI_EV_CHANGED);
    nav_key(f, DE_KEY_RETURN);
    EXPECT_TRUE(text_is(f, e, "I like apricot"));
    seen got = drain(f, DE_UI_EV_COMPLETE, DE_UI_EV_CHANGED);
    ASSERT_EQ(got.count, 2u);
    EXPECT_EQ(got.kinds[0], DE_UI_EV_COMPLETE);
    EXPECT_TRUE(got.values[0] == 1.f);
    EXPECT_EQ(got.kinds[1], DE_UI_EV_CHANGED);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), UINT32_MAX);
    EXPECT_FALSE(de_entity_alive(f->base.world, popup));
    EXPECT_EQ(ui->advanced->active_input.bits, e.bits);
    EXPECT_EQ(caret(f, e), 14u);
    /* A click on a suggestion accepts it and keeps the input active. */
    de_str fruit[] = {de_str_from_cstr("banana"), de_str_from_cstr("blueberry")};
    ASSERT_TRUE(de_ui_autocomplete_set(ui, e, fruit, 2, 7, 14));
    nav_frame(f);
    s = de_entity_get_const(f->base.world, e, ui->advanced->complete_state);
    mouse(f, DE_MOUSE_LEFT, center(f, child_at(f, s->popup, 1)));
    nav_frame(f);
    EXPECT_TRUE(text_is(f, e, "I like blueberry"));
    EXPECT_EQ(ui->advanced->active_input.bits, e.bits);
    /* Escape closes the list only; Return with no highlight submits. */
    ASSERT_TRUE(de_ui_autocomplete_set(ui, e, fruit, 2, 0, 1));
    nav_frame(f);
    nav_key(f, DE_KEY_ESCAPE);
    s = de_entity_get_const(f->base.world, e, ui->advanced->complete_state);
    EXPECT_FALSE(s->popup.bits);
    EXPECT_EQ(ui->advanced->active_input.bits, e.bits);
    ASSERT_TRUE(de_ui_autocomplete_set(ui, e, fruit, 2, 0, 1));
    nav_frame(f);
    (void)drain(f, DE_UI_EV_SUBMIT, DE_UI_EV_SUBMIT);
    nav_key(f, DE_KEY_RETURN);
    EXPECT_EQ(drain(f, DE_UI_EV_SUBMIT, DE_UI_EV_SUBMIT).count, 1u);
    EXPECT_TRUE(text_is(f, e, "I like blueberry"));
    /* Blur closes it; long items are cut on a code point boundary. */
    char longer[100];
    memset(longer, 'x', sizeof longer);
    memcpy(longer + 61, "\xe2\x82\xac", 3); /* bytes 61..63: a euro sign across the cut */
    de_str cut[] = {{longer, sizeof longer}};
    ASSERT_TRUE(de_ui_autocomplete_set(ui, e, cut, 1, 0, 0));
    s = de_entity_get_const(f->base.world, e, ui->advanced->complete_state);
    EXPECT_EQ(strlen(s->items[0]), 61u);
    de_ui_set_focus(ui, (de_entity){0});
    nav_frame(f);
    nav_frame(f);
    EXPECT_EQ(de_ui_autocomplete_highlight(ui, e), UINT32_MAX);
    s = de_entity_get_const(f->base.world, e, ui->advanced->complete_state);
    EXPECT_FALSE(s->popup.bits);
    EXPECT_FALSE(de_ui_autocomplete_set(ui, f->root, fruit, 2, 0, 0));
}
TEST_F(ui_forms, ime_composition_guards_keys_marks_clause_and_keyboard_hints, nav_fx) {
    de_ui *ui = f->base.ui;
    de_ui_advanced *a = ui->advanced;
    de_entity e = text_field(f);
    input_test_text(f->input, "ab");
    nav_frame(f);
    ASSERT_TRUE(text_is(f, e, "ab"));
    /* Marked text: "にほん" with the IME's target clause on the second code point. */
    input_test_text_edit(f->input, "にほん", 1, 1);
    input_test_key(f->input, DE_KEY_LEFT, true);
    input_test_key(f->input, DE_KEY_BACKSPACE, true);
    nav_frame(f);
    input_test_key(f->input, DE_KEY_LEFT, false);
    input_test_key(f->input, DE_KEY_BACKSPACE, false);
    nav_frame(f);
    EXPECT_TRUE(text_is(f, e, "ab"));
    EXPECT_EQ(caret(f, e), 2u);
    const de_ui_editor *s = de_entity_get_const(f->base.world, e, a->editor);
    EXPECT_TRUE(s->composing);
    EXPECT_EQ(s->preedit_start, 2u);
    EXPECT_EQ(s->preedit_end, 11u);
    EXPECT_EQ(s->clause_start, 5u);
    EXPECT_EQ(s->clause_end, 8u);
    /* The commit arrives with the Return that ended it: Return does not also submit. */
    (void)drain(f, DE_UI_EV_SUBMIT, DE_UI_EV_SUBMIT);
    input_test_text_edit(f->input, "", 0, 0);
    input_test_text(f->input, "日本");
    input_test_key(f->input, DE_KEY_RETURN, true);
    nav_frame(f);
    input_test_key(f->input, DE_KEY_RETURN, false);
    nav_frame(f);
    EXPECT_TRUE(text_is(f, e, "ab日本"));
    EXPECT_EQ(drain(f, DE_UI_EV_SUBMIT, DE_UI_EV_SUBMIT).count, 0u);
    s = de_entity_get_const(f->base.world, e, a->editor);
    EXPECT_FALSE(s->composing);
    EXPECT_EQ(s->clause_start, s->clause_end);
    /* After the composition, editing keys work again. */
    nav_key(f, DE_KEY_BACKSPACE);
    EXPECT_TRUE(text_is(f, e, "ab日"));
    /* Keyboard hints: password defaults, then app options. */
    DeUiTextInput *in = de_entity_get(f->base.world, e, a->input);
    in->password = true;
    de_platform_text_options opts = de_ui__input_keyboard(ui, e);
    EXPECT_EQ(opts.kind, DE_TEXT_KIND_PASSWORD);
    EXPECT_TRUE(opts.autocorrect_off);
    de_platform_text_options email = {.kind = DE_TEXT_KIND_EMAIL, .autocorrect_off = true};
    ASSERT_TRUE(de_ui_text_input_set_keyboard(ui, e, &email));
    opts = de_ui__input_keyboard(ui, e);
    EXPECT_EQ(opts.kind, DE_TEXT_KIND_EMAIL);
    EXPECT_FALSE(opts.multiline);
    ASSERT_TRUE(de_ui_text_input_set_keyboard(ui, e, NULL));
    EXPECT_EQ(de_ui__input_keyboard(ui, e).kind, DE_TEXT_KIND_PASSWORD);
    EXPECT_FALSE(de_ui_text_input_set_keyboard(ui, f->root, &email));
}
