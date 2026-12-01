/* DENG-1240: DE_UI_INPUT_GAME_FOCUS. The game owns focus; de_ui reads no navigation input and
 * does not move focus on presses, while modal popups and sheets still trap focus, block the
 * nodes below them and restore focus when they close. */
#include "nav_test_util.h"
#include "ui/widgets/advanced_internal.h"

static de_vec2 mid(nav_fx *f, de_entity e) {
    de_vec4 r = ui_rect(&f->base, e);
    return (de_vec2){r.x + r.z / 2, r.y + r.w / 2};
}
static void click(nav_fx *f, de_vec2 p) {
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    nav_frame(f);
    for (u32 down = 1; down < 3; ++down) {
        de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
        event.mouse_button.button = (u8)DE_MOUSE_LEFT;
        event.mouse_button.down = down == 1;
        event.mouse_button.x = p.x;
        event.mouse_button.y = p.y;
        event.mouse_button.clicks = 1;
        de__input_inject(f->input, &event);
        nav_frame(f);
    }
}
/* Counts events of `kind` (and target, when non-null), draining the reader. */
static u32 count(nav_fx *f, de_ui_event_kind kind, de_entity target) {
    u32 n = 0;
    const de_ui_event *e;
    while ((e = de_event_next(f->base.world, &f->events)))
        if (e->kind == kind && (!target.bits || e->target.bits == target.bits))
            ++n;
    return n;
}

TEST_F(ui_game_focus, reads_no_navigation_and_passes_every_input_to_the_game, nav_fx) {
    de_ui *ui = f->base.ui;
    de_action_map game = de_action_map_create(f->input, "game");
    de_binding binding = {
        .source = DE_BIND_KEY, .code = DE_KEY_RETURN, .composite_slot = DE_COMPOSITE_NONE};
    de_action fire =
        de_action_add(f->input, game,
                      &(de_action_desc){.name = "fire", .bindings = &binding, .binding_count = 1});
    de_action_map_push(f->input, game);
    de_entity a = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_BUTTON);
    de_entity b = nav_node(f, f->root, 0, 70, 0, DE_UI_WIDGET_BUTTON);
    EXPECT_EQ(de_ui_input_mode_get(ui), DE_UI_INPUT_NON_MODAL);
    de_ui_set_input_mode(ui, DE_UI_INPUT_GAME_FOCUS);
    EXPECT_EQ(de_ui_input_mode_get(ui), DE_UI_INPUT_GAME_FOCUS);
    nav_frame(f);
    EXPECT_FALSE(de_action_map_active(f->input, ui->focus->map));
    nav_key(f, DE_KEY_TAB);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_focused(ui).bits, 0u);
    /* The game moves focus; Return reaches the game and does not press the node. */
    EXPECT_EQ(de_ui_focus_next(ui, false).bits, a.bits);
    EXPECT_EQ(de_ui_focus_next(ui, false).bits, b.bits);
    EXPECT_EQ(de_ui_focus_next(ui, true).bits, a.bits);
    EXPECT_TRUE(de_ui_focus_visible(ui));
    (void)count(f, DE_UI_EV_CLICK, DE_ENTITY_NULL);
    input_test_key(f->input, DE_KEY_RETURN, true);
    nav_pre(f);
    EXPECT_TRUE(de_action_triggered(f->input, fire));
    nav_fixed(f);
    nav_post(f);
    input_test_key(f->input, DE_KEY_RETURN, false);
    nav_frame(f);
    EXPECT_EQ(count(f, DE_UI_EV_CLICK, DE_ENTITY_NULL), 0u);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    EXPECT_TRUE(de_ui_activate(ui, de_ui_focused(ui)));
    EXPECT_EQ(count(f, DE_UI_EV_CLICK, a), 1u);
    /* A press still clicks, but focus stays where the game put it. */
    click(f, mid(f, b));
    EXPECT_EQ(count(f, DE_UI_EV_CLICK, b), 1u);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    /* Back with nothing open: the root gets the cancel event and the call reports false. */
    EXPECT_FALSE(de_ui_cancel(ui));
    EXPECT_EQ(count(f, DE_UI_EV_SUBMIT, f->root), 1u);
    /* Other modes keep their behaviour: a press moves focus again. */
    de_ui_set_input_mode(ui, DE_UI_INPUT_NON_MODAL);
    nav_frame(f);
    EXPECT_TRUE(de_action_map_active(f->input, ui->focus->map));
    click(f, mid(f, b));
    EXPECT_EQ(de_ui_focused(ui).bits, b.bits);
    de_ui_set_input_mode(ui, (de_ui_input_mode)99);
    EXPECT_EQ(de_ui_input_mode_get(ui), DE_UI_INPUT_NON_MODAL);
    EXPECT_FALSE(de_ui_cancel(NULL));
    EXPECT_EQ(de_ui_focus_next(NULL, false).bits, 0u);
    EXPECT_EQ(de_ui_modal_top(NULL).bits, 0u);
}

TEST_F(ui_game_focus, modal_sheet_traps_blocks_and_restores_while_game_owns_focus, nav_fx) {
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
    m->dismissible = false;
    de_ui_set_input_mode(ui, DE_UI_INPUT_GAME_FOCUS);
    nav_frame(f);
    de_vec2 outside_at = mid(f, outside);
    de_ui_set_focus(ui, outside);
    EXPECT_EQ(de_ui_modal_top(ui).bits, 0u);
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, true));
    nav_frame(f);
    nav_frame(f);
    /* Opening the modal moves focus into it, also in GAME_FOCUS. */
    EXPECT_EQ(de_ui_modal_top(ui).bits, sheet.bits);
    EXPECT_EQ(de_ui_focused(ui).bits, one.bits);
    EXPECT_FALSE(de_action_map_active(f->input, ui->focus->map));
    /* The game cannot move focus out, and de_ui's own keys do nothing. */
    de_ui_set_focus(ui, outside);
    EXPECT_EQ(de_ui_focused(ui).bits, one.bits);
    nav_key(f, DE_KEY_TAB);
    EXPECT_EQ(de_ui_focused(ui).bits, one.bits);
    for (u32 i = 0; i < 4; ++i) {
        de_entity now = de_ui_focus_next(ui, i & 1u);
        EXPECT_TRUE(now.bits == one.bits || now.bits == two.bits);
    }
    de_ui_set_focus(ui, two);
    EXPECT_EQ(de_ui_focused(ui).bits, two.bits);
    nav_key(f, DE_KEY_ESCAPE);
    EXPECT_TRUE(((DeUiModalSheet *)de_entity_get(f->base.world, sheet, a->sheet))->open);
    /* Nodes below the sheet do not get the pointer. */
    (void)count(f, DE_UI_EV_CLICK, DE_ENTITY_NULL);
    click(f, outside_at);
    EXPECT_EQ(count(f, DE_UI_EV_CLICK, outside), 0u);
    EXPECT_EQ(de_ui_focused(ui).bits, two.bits);
    /* The game's back input closes it through de_ui_cancel, which restores focus. */
    m = de_entity_get(f->base.world, sheet, a->sheet);
    m->dismissible = true;
    EXPECT_TRUE(de_ui_cancel(ui));
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    EXPECT_EQ(de_ui_modal_top(ui).bits, 0u);
    nav_frame(f);
    EXPECT_EQ(count(f, DE_UI_EV_DISMISS, sheet), 1u);
    EXPECT_FALSE(((DeUiModalSheet *)de_entity_get(f->base.world, sheet, a->sheet))->open);
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    /* Closing it from game code restores focus as well. */
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, true));
    nav_frame(f);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, one.bits);
    ASSERT_TRUE(de_ui_modal_sheet_set_open(ui, sheet, false));
    nav_frame(f);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, outside.bits);
    EXPECT_EQ(de_ui_modal_top(ui).bits, 0u);
}
