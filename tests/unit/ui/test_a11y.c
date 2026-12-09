/* DENG-1327: the de_ui accessibility tree (roles, labels, actions, focus, dirty tracking) and,
 * on macOS, the NSAccessibility bridge read the way VoiceOver reads it. Everything runs
 * headless: the bridge sits on a plain NSView, so no window server is needed. */
#include "nav_test_util.h"
#include "ui/a11y/a11y_internal.h"
#include "ui/widgets/advanced_internal.h"
#include <stdio.h>
#if defined(__APPLE__) && !defined(DE_HEADLESS)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#define A11Y_COCOA 1
#include "a11y_cocoa.h"
#endif
#endif

static void set_text(nav_fx *f, de_entity e, const char *text) {
    DeUiText *t = de_entity_add(f->base.world, e, f->base.ui->ids.text);
    ASSERT_TRUE(t);
    memset(t, 0, sizeof *t);
    snprintf(t->text, sizeof t->text, "%s", text);
}
/* A bench HUD button: a focusable button node with a text child. */
static de_entity hud_button(nav_fx *f, de_entity parent, f32 y, i32 tab, const char *label) {
    de_entity b = nav_node(f, parent, 0, y, tab, DE_UI_WIDGET_BUTTON);
    if (!de_entity_has(f->base.world, b, f->base.ui->widgets->button))
        (void)de_entity_add(f->base.world, b, f->base.ui->widgets->button);
    set_text(f, ui_node(&f->base, b), label);
    return b;
}
static void set_label(nav_fx *f, de_entity e, const char *label) {
    de_ui *ui = f->base.ui;
    DeUiAccessible *a = de_entity_has(f->base.world, e, ui->a11y->accessible)
                            ? de_entity_get(f->base.world, e, ui->a11y->accessible)
                            : de_entity_add(f->base.world, e, ui->a11y->accessible);
    ASSERT_TRUE(a);
    snprintf(a->label, sizeof a->label, "%s", label);
}
static const de_a11y_node *find(const de_ui *ui, de_entity e) {
    u32 count = 0;
    const de_a11y_node *nodes = de_ui_a11y_nodes(ui, &count);
    for (u32 i = 0; i < count; ++i)
        if (nodes[i].id == e.bits)
            return &nodes[i];
    return NULL;
}

TEST_F(ui_a11y, maps_roles_labels_values_and_parents, nav_fx) {
    de_ui *ui = f->base.ui;
    de_world *w = f->base.world;
    de_entity start = hud_button(f, f->root, 0, 0, "Start");
    de_entity quit = nav_node(f, f->root, 0, 30, 1, DE_UI_WIDGET_BUTTON);
    (void)de_entity_add(w, quit, ui->widgets->button);
    set_label(f, quit, "Quit game");
    de_entity fps = nav_node(f, f->root, 0, 60, 2, DE_UI_WIDGET_TOGGLE);
    set_text(f, ui_node(&f->base, fps), "Show FPS");
    ((DeUiToggle *)de_entity_get(w, fps, ui->widgets->toggle))->on = true;
    de_entity vol = nav_node(f, f->root, 0, 90, 3, DE_UI_WIDGET_SLIDER);
    *(DeUiSlider *)de_entity_get(w, vol, ui->widgets->slider) =
        (DeUiSlider){.value = .5f, .min = 0, .max = 1, .step = .1f};
    set_label(f, vol, "Volume");
    de_entity list = nav_node(f, f->root, 0, 120, 4, DE_UI_WIDGET_LIST);
    set_label(f, list, "Scores");
    de_entity row = ui_node(&f->base, list);
    set_text(f, row, "Row one");
    de_entity readout = ui_node(&f->base, f->root);
    set_text(f, readout, "FPS 60");
    nav_frame(f);

    bool changed = false;
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    EXPECT_TRUE(changed);
    const de_a11y_node *n = find(ui, start);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_BUTTON);
    EXPECT_STREQ(n->label, "Start");
    EXPECT_EQ(n->actions, (u32)DE_A11Y_ACTION_PRESS);
    EXPECT_TRUE(n->w == 40.f);
    /* The text that labels a button is not a node of its own. */
    u32 count = 0;
    (void)de_ui_a11y_nodes(ui, &count);
    EXPECT_EQ(count, 7u); /* start, quit, fps, vol, list, its row text, readout */
    n = find(ui, quit);
    ASSERT_TRUE(n);
    EXPECT_STREQ(n->label, "Quit game");
    n = find(ui, fps);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_CHECKBOX);
    EXPECT_STREQ(n->label, "Show FPS");
    EXPECT_TRUE(n->flags & DE_A11Y_CHECKED);
    n = find(ui, vol);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_SLIDER);
    EXPECT_STREQ(n->label, "Volume");
    EXPECT_TRUE(n->flags & DE_A11Y_HAS_VALUE);
    EXPECT_TRUE(n->value == .5f);
    EXPECT_TRUE(n->max == 1.f);
    EXPECT_EQ(n->actions, (u32)(DE_A11Y_ACTION_INCREMENT | DE_A11Y_ACTION_DECREMENT));
    n = find(ui, list);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_LIST);
    EXPECT_STREQ(n->label, "Scores");
    n = find(ui, row);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_TEXT);
    EXPECT_EQ(n->parent, list.bits);
    EXPECT_STREQ(n->label, "Row one");
    n = find(ui, readout);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_TEXT);
    EXPECT_EQ(n->parent, 0u);
}

/* DENG-1347: a text input's placeholder is the node's hint; it is never the label or value. */
TEST_F(ui_a11y, text_input_placeholder_is_the_hint_not_the_value, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity in = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_INPUT);
    (void)de_entity_add(f->base.world, in, ui->advanced->input);
    ASSERT_TRUE(de_ui_text_input_set_placeholder(ui, in, (de_str){"Card rules", 10}));
    nav_frame(f);
    bool changed = false;
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    const de_a11y_node *n = find(ui, in);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->role, DE_A11Y_ROLE_TEXT);
    EXPECT_STREQ(n->hint, "Card rules");
    EXPECT_TRUE(n->label == NULL || n->label[0] == 0); /* empty value: no label */
    EXPECT_FALSE(n->flags & DE_A11Y_HAS_VALUE);
    ASSERT_EQ(de_ui_text_input_set(ui, in, (de_str){"Draw 2", 6}), DE_OK);
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    EXPECT_TRUE(changed);
    n = find(ui, in);
    ASSERT_TRUE(n);
    EXPECT_STREQ(n->label, "Draw 2"); /* the value is what the node reads */
    EXPECT_STREQ(n->hint, "Card rules");
    /* An input without a placeholder has no hint. */
    ASSERT_TRUE(de_ui_text_input_set_placeholder(ui, in, (de_str){0}));
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    EXPECT_TRUE(changed);
    EXPECT_TRUE(find(ui, in)->hint == NULL);
}
TEST_F(ui_a11y, follows_focus_disabled_and_hidden, nav_fx) {
    de_ui *ui = f->base.ui;
    de_world *w = f->base.world;
    de_entity a = hud_button(f, f->root, 0, 0, "A");
    de_entity b = hud_button(f, f->root, 30, 1, "B");
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    EXPECT_FALSE(find(ui, a)->flags & DE_A11Y_FOCUSED);
    de_ui_set_focus(ui, a);
    bool changed = false;
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    EXPECT_TRUE(changed);
    EXPECT_TRUE(find(ui, a)->flags & DE_A11Y_FOCUSED);
    EXPECT_EQ(de_ui_focus_next(ui, false).bits, b.bits);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    EXPECT_FALSE(find(ui, a)->flags & DE_A11Y_FOCUSED);
    EXPECT_TRUE(find(ui, b)->flags & DE_A11Y_FOCUSED);

    ((DeUiButton *)de_entity_get(w, a, ui->widgets->button))->disabled = true;
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    EXPECT_TRUE(find(ui, a)->flags & DE_A11Y_DISABLED);
    EXPECT_FALSE(find(ui, b)->flags & DE_A11Y_DISABLED);

    DeUiAccessible *hide = de_entity_add(w, b, ui->a11y->accessible);
    hide->hidden = true;
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    EXPECT_FALSE(find(ui, b));
    EXPECT_TRUE(find(ui, a));
}

TEST_F(ui_a11y, unchanged_tree_reports_no_change_and_allocates_nothing, nav_fx) {
    de_ui *ui = f->base.ui;
    for (u32 i = 0; i < 20; ++i)
        (void)hud_button(f, f->root, (f32)i * 30, (i32)i, "Button");
    nav_frame(f);
    bool changed = false;
    ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
    EXPECT_TRUE(changed);
    u32 count = 0;
    const de_a11y_node *first = de_ui_a11y_nodes(ui, &count);
    EXPECT_EQ(count, 20u);
    de_mem_stats before = de_mem_stats_for_tag(DE_MEM_UI);
    for (u32 i = 0; i < 100; ++i) {
        ASSERT_EQ(de_ui_a11y_update(ui, &changed), DE_OK);
        EXPECT_FALSE(changed);
    }
    de_mem_stats after = de_mem_stats_for_tag(DE_MEM_UI);
    EXPECT_EQ(after.alloc_count, before.alloc_count);
    EXPECT_EQ(de_ui_a11y_nodes(ui, &count), first);
}

TEST_F(ui_a11y, actions_press_buttons_flip_toggles_and_step_sliders, nav_fx) {
    de_ui *ui = f->base.ui;
    de_world *w = f->base.world;
    de_entity button = hud_button(f, f->root, 0, 0, "Go");
    de_entity toggle = nav_node(f, f->root, 0, 30, 1, DE_UI_WIDGET_TOGGLE);
    set_label(f, toggle, "Sound");
    de_entity slider = nav_node(f, f->root, 0, 60, 2, DE_UI_WIDGET_SLIDER);
    *(DeUiSlider *)de_entity_get(w, slider, ui->widgets->slider) =
        (DeUiSlider){.value = .5f, .min = 0, .max = 1, .step = .25f};
    set_label(f, slider, "Level");
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    (void)nav_events(f, DE_UI_EV_CLICK);
    EXPECT_TRUE(de_ui_a11y_action(ui, button.bits, DE_A11Y_ACTION_PRESS));
    EXPECT_EQ(nav_events(f, DE_UI_EV_CLICK), 1u);
    EXPECT_EQ(de_ui_focused(ui).bits, button.bits);
    EXPECT_TRUE(de_ui_a11y_action(ui, toggle.bits, DE_A11Y_ACTION_PRESS));
    EXPECT_TRUE(((const DeUiToggle *)de_entity_get_const(w, toggle, ui->widgets->toggle))->on);
    EXPECT_TRUE(de_ui_a11y_action(ui, slider.bits, DE_A11Y_ACTION_INCREMENT));
    EXPECT_TRUE(((const DeUiSlider *)de_entity_get_const(w, slider, ui->widgets->slider))->value >
                .5f);
    EXPECT_FALSE(de_ui_a11y_action(ui, button.bits, DE_A11Y_ACTION_INCREMENT));
    EXPECT_FALSE(de_ui_a11y_action(ui, 12345u, DE_A11Y_ACTION_PRESS));
    ((DeUiButton *)de_entity_get(w, button, ui->widgets->button))->disabled = true;
    nav_frame(f);
    ASSERT_EQ(de_ui_a11y_update(ui, NULL), DE_OK);
    EXPECT_FALSE(de_ui_a11y_action(ui, button.bits, DE_A11Y_ACTION_PRESS));
}

TEST_F(ui_a11y, system_keeps_the_tree_current_after_enable, nav_fx) {
    de_ui *ui = f->base.ui;
    ASSERT_EQ(de_ui_a11y_enable(ui), DE_OK);
    de_entity a = hud_button(f, f->root, 0, 0, "A");
    nav_frame(f);
    ASSERT_TRUE(find(ui, a));
    de_ui_set_focus(ui, a);
    nav_frame(f);
    EXPECT_TRUE(find(ui, a)->flags & DE_A11Y_FOCUSED);
}
/* DENG-1355: the tree reports the mirrored frames, so VoiceOver and TalkBack see the RTL
 * layout. */
TEST_F(ui_a11y, rtl_frames_are_mirrored, nav_fx) {
    de_ui *ui = f->base.ui;
    ASSERT_EQ(de_ui_a11y_enable(ui), DE_OK);
    de_entity a = hud_button(f, f->root, 0, 0, "A");
    nav_frame(f);
    ASSERT_TRUE(find(ui, a));
    EXPECT_FLOAT_EQ(find(ui, a)->x, 0, .5f);
    de_ui_set_direction(ui, DE_UI_DIRECTION_RTL);
    nav_frame(f);
    ASSERT_TRUE(find(ui, a));
    EXPECT_FLOAT_EQ(find(ui, a)->x, 600 - 40, .5f);
    EXPECT_FLOAT_EQ(find(ui, a)->w, 40, .5f);
}

#if defined(A11Y_COCOA)
TEST_F(ui_a11y, macos_nsaccessibility_lists_and_activates_the_hud, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity start = hud_button(f, f->root, 0, 0, "Start");
    de_entity pause = hud_button(f, f->root, 30, 1, "Pause");
    de_entity music = nav_node(f, f->root, 0, 60, 2, DE_UI_WIDGET_SLIDER);
    *(DeUiSlider *)de_entity_get(f->base.world, music, ui->widgets->slider) =
        (DeUiSlider){.value = .5f, .min = 0, .max = 1, .step = .25f};
    set_label(f, music, "Music");
    ASSERT_EQ(de_ui_a11y_enable(ui), DE_OK);
    void *view = a11y_cocoa_view();
    ASSERT_TRUE(view);
    de_platform_a11y *bridge = NULL;
    ASSERT_EQ(de_platform_a11y_create_view(view, de_ui_a11y_action, ui, &bridge), DE_OK);
    de_ui_a11y_set_bridge(ui, bridge, (de_window){0});
    nav_frame(f);

    a11y_cocoa_item items[8];
    ASSERT_EQ(a11y_cocoa_list(view, items, 8), 3u);
    EXPECT_STREQ(items[0].role, "AXButton");
    EXPECT_STREQ(items[0].label, "Start");
    EXPECT_STREQ(items[1].role, "AXButton");
    EXPECT_STREQ(items[1].label, "Pause");
    EXPECT_STREQ(items[2].role, "AXSlider");
    EXPECT_STREQ(items[2].label, "Music");
    EXPECT_STREQ(items[2].value, "0.5");
    EXPECT_TRUE(items[0].enabled);
    EXPECT_TRUE(items[0].w == 40.0);
    EXPECT_TRUE(items[1].y < items[0].y); /* AppKit frames have a bottom-left origin */

    /* VoiceOver's press and the tree following focus. */
    (void)nav_events(f, DE_UI_EV_CLICK);
    EXPECT_TRUE(a11y_cocoa_press(view, 1));
    EXPECT_EQ(nav_events(f, DE_UI_EV_CLICK), 1u);
    EXPECT_EQ(de_ui_focused(ui).bits, pause.bits);
    nav_frame(f);
    ASSERT_EQ(a11y_cocoa_list(view, items, 8), 3u);
    EXPECT_FALSE(items[0].focused);
    EXPECT_TRUE(items[1].focused);
    EXPECT_TRUE(a11y_cocoa_increment(view, 2));
    nav_frame(f);
    ASSERT_EQ(a11y_cocoa_list(view, items, 8), 3u);
    EXPECT_STREQ(items[2].value, "0.75");
    EXPECT_FALSE(a11y_cocoa_press(view, 2)); /* a slider has no press */
    (void)start;
    /* DENG-1355: the AppKit bridge reports the mirrored frame. */
    double ltr_x = items[0].x;
    de_ui_set_direction(ui, DE_UI_DIRECTION_RTL);
    nav_frame(f);
    ASSERT_EQ(a11y_cocoa_list(view, items, 8), 3u);
    EXPECT_TRUE(items[0].x == ltr_x + 600 - 40);

    de_ui_a11y_set_bridge(ui, NULL, (de_window){0});
    a11y_cocoa_release(view);
}
#endif
