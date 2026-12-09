/* DENG-1153: DeUiFloatingPanel drag, safe-area clamp, edge docking, collapse, keyboard and
 * saved-rect restore. All driven by synthetic input (headless). */
#include "nav_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/render/draw_list.h"

#define PANEL_W 200.f
#define PANEL_H 150.f
#define TITLE_H 24.f

typedef struct panel_parts {
    de_entity panel, title, body;
} panel_parts;
static panel_parts make_panel(nav_fx *f) {
    de_ui *ui = f->base.ui;
    panel_parts p = {0};
    p.panel = ui_node(&f->base, DE_ENTITY_NULL);
    p.title = ui_node(&f->base, p.panel);
    p.body = ui_node(&f->base, p.panel);
    DeUiNode *n = ui_node_edit(&f->base, p.panel);
    n->direction = DE_UI_COLUMN;
    n->width = (de_ui_len){DE_UI_PX, PANEL_W};
    n->height = (de_ui_len){DE_UI_PX, PANEL_H};
    n = ui_node_edit(&f->base, p.title);
    n->width = (de_ui_len){DE_UI_PX, PANEL_W};
    n->height = (de_ui_len){DE_UI_PX, TITLE_H};
    n->shrink = 0;
    n = ui_node_edit(&f->base, p.body);
    n->width = (de_ui_len){DE_UI_PX, PANEL_W};
    n->height = (de_ui_len){DE_UI_PX, PANEL_H - TITLE_H};
    n->shrink = 0;
    DeUiFloatingPanel *fp = de_entity_add(f->base.world, p.panel, ui->advanced->floating_panel);
    fp->title_bar = p.title;
    nav_frame(f);
    nav_frame(f);
    return p;
}
static void rect_is(de_vec4 r, de_vec4 want) {
    expect_rect(r, want.x, want.y, want.z, want.w);
}
static void settle(nav_fx *f) {
    for (u32 i = 0; i < 3; ++i)
        nav_frame(f);
}
static void mouse_button(nav_fx *f, de_vec2 p, bool down) {
    de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
    event.mouse_button.button = (u8)DE_MOUSE_LEFT;
    event.mouse_button.down = down;
    event.mouse_button.x = p.x;
    event.mouse_button.y = p.y;
    event.mouse_button.clicks = 1;
    de__input_inject(f->input, &event);
    nav_frame(f);
}
/* A mouse drag from `from` to `to` in three moves. */
static void drag(nav_fx *f, de_vec2 from, de_vec2 to) {
    input_test_mouse_move(f->input, from.x, from.y, 0, 0);
    nav_frame(f);
    mouse_button(f, from, true);
    for (u32 i = 1; i <= 3; ++i) {
        f32 t = (f32)i / 3;
        de_vec2 p = {from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t};
        input_test_mouse_move(f->input, p.x, p.y, 0, 0);
        nav_frame(f);
    }
    mouse_button(f, to, false);
    settle(f);
}
static de_vec2 top_left(nav_fx *f, de_entity e) {
    de_vec4 r = ui_rect(&f->base, e);
    return (de_vec2){r.x, r.y};
}
/* Drag the title bar so that the panel's top-left corner moves to `to`. */
static void drag_to(nav_fx *f, panel_parts *p, de_vec2 to) {
    de_vec2 at = top_left(f, p->panel);
    de_vec2 grab = {at.x + 20, at.y + 10};
    drag(f, grab, (de_vec2){to.x + 20, to.y + 10});
}
typedef struct panel_events {
    u32 rects, clicks;
    f32 value;
} panel_events;
static panel_events drain(nav_fx *f, de_entity panel) {
    panel_events s = {0};
    const de_ui_event *e;
    while ((e = de_event_next(f->base.world, &f->events))) {
        if (e->kind == DE_UI_EV_PANEL_RECT && e->target.bits == panel.bits)
            ++s.rects, s.value = e->value;
        if (e->kind == DE_UI_EV_CLICK)
            ++s.clicks;
    }
    return s;
}
static de_ui_panel_rect get(nav_fx *f, de_entity panel) {
    de_ui_panel_rect r = {0};
    EXPECT_TRUE(de_ui_floating_panel_get(f->base.ui, panel, &r));
    return r;
}
static void place(nav_fx *f, de_entity panel, f32 x, f32 y, u32 dock) {
    de_ui_panel_rect r = {.rect = {x, y, 0, 0}, .dock = dock};
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, panel, &r));
    settle(f);
}

TEST_F(ui_floating_panel, starts_at_safe_origin_and_owns_its_anchor, nav_fx) {
    panel_parts p = make_panel(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){0, 0, PANEL_W, PANEL_H});
    EXPECT_TRUE(de_entity_has(f->base.world, p.panel, f->base.ui->ids.anchor));
    EXPECT_TRUE(de_entity_has(f->base.world, p.title, f->base.ui->focus->focusable));
    de_ui_panel_rect r = get(f, p.panel);
    EXPECT_FLOAT_EQ(r.rect.z, PANEL_W / 600.f, 1e-4f);
    EXPECT_FLOAT_EQ(r.rect.w, PANEL_H / 400.f, 1e-4f);
    EXPECT_FALSE(r.collapsed);
    de_entity bare = ui_node(&f->base, DE_ENTITY_NULL);
    EXPECT_FALSE(de_ui_floating_panel_get(f->base.ui, bare, &r));
    EXPECT_FALSE(de_ui_floating_panel_set(f->base.ui, bare, &r));
    EXPECT_FALSE(de_ui_floating_panel_get(f->base.ui, p.panel, NULL));
    de_ui_panel_rect bad = {.rect = {NAN, 0, 0, 0}};
    EXPECT_FALSE(de_ui_floating_panel_set(f->base.ui, p.panel, &bad));
}

TEST_F(ui_floating_panel, mouse_drag_moves_panel_and_sends_one_rect_event, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, PANEL_W, PANEL_H});
    (void)drain(f, p.panel);
    drag(f, (de_vec2){160, 110}, (de_vec2){260, 160});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){250, 150, PANEL_W, PANEL_H});
    panel_events ev = drain(f, p.panel);
    EXPECT_EQ(ev.rects, 1u);
    EXPECT_EQ(ev.clicks, 0u);
    EXPECT_FLOAT_EQ(ev.value, 0.f, 1e-6f);
    de_ui_panel_rect r = get(f, p.panel);
    EXPECT_FLOAT_EQ(r.rect.x, 250.f / 600.f, 1e-4f);
    EXPECT_FLOAT_EQ(r.rect.y, 150.f / 400.f, 1e-4f);
    EXPECT_EQ(r.dock, 0u);
    /* A press on the body does not drag. */
    drag(f, (de_vec2){300, 250}, (de_vec2){200, 200});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){250, 150, PANEL_W, PANEL_H});
    EXPECT_EQ(drain(f, p.panel).rects, 0u);
    /* A click without a move is not a drag. */
    drag(f, (de_vec2){260, 160}, (de_vec2){261, 161});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){250, 150, PANEL_W, PANEL_H});
    EXPECT_EQ(drain(f, p.panel).rects, 0u);
}

TEST_F(ui_floating_panel, drag_clamps_to_the_safe_area, nav_fx) {
    de_ui_set_viewport(f->base.ui, 600, 400,
                       (de_window_insets){.left = 30, .top = 20, .right = 40, .bottom = 10});
    panel_parts p = make_panel(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){30, 20, PANEL_W, PANEL_H});
    place(f, p.panel, .3f, .3f, 0);
    drag_to(f, &p, (de_vec2){900, 900});
    /* Safe area 30,20 530x370: the panel stops at its bottom-right corner. */
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){360, 240, PANEL_W, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, (u32)(DE_UI_DOCK_RIGHT | DE_UI_DOCK_BOTTOM));
    drag_to(f, &p, (de_vec2){-300, -300});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){30, 20, PANEL_W, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, (u32)(DE_UI_DOCK_LEFT | DE_UI_DOCK_TOP));
}

TEST_F(ui_floating_panel, snaps_to_each_edge_within_snap_distance, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .3f, .3f, 0);
    struct {
        de_vec2 to, want;
        u32 dock;
    } cases[] = {
        {{10, 120}, {0, 120}, DE_UI_DOCK_LEFT},
        {{390, 120}, {400, 120}, DE_UI_DOCK_RIGHT},
        {{150, 8}, {150, 0}, DE_UI_DOCK_TOP},
        {{150, 245}, {150, 250}, DE_UI_DOCK_BOTTOM},
        {{392, 6}, {400, 0}, DE_UI_DOCK_RIGHT | DE_UI_DOCK_TOP},
        {{150, 120}, {150, 120}, DE_UI_DOCK_NONE},
        {{30, 120}, {30, 120}, DE_UI_DOCK_NONE}, /* outside the 16 px snap */
    };
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        drag_to(f, &p, cases[i].to);
        rect_is(ui_rect(&f->base, p.panel),
                    (de_vec4){cases[i].want.x, cases[i].want.y, PANEL_W, PANEL_H});
        EXPECT_EQ(get(f, p.panel).dock, cases[i].dock);
        panel_events ev = drain(f, p.panel);
        EXPECT_EQ(ev.rects, 1u);
        EXPECT_FLOAT_EQ(ev.value, (f32)cases[i].dock, 1e-6f);
    }
    /* A larger snap distance, and no snapping. */
    DeUiFloatingPanel *fp = de_entity_get(f->base.world, p.panel, f->base.ui->advanced->floating_panel);
    fp->snap_distance = 40;
    drag_to(f, &p, (de_vec2){150, 120});
    drag_to(f, &p, (de_vec2){30, 120});
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_LEFT);
    fp = de_entity_get(f->base.world, p.panel, f->base.ui->advanced->floating_panel);
    fp->snap_distance = -1;
    drag_to(f, &p, (de_vec2){150, 120});
    drag_to(f, &p, (de_vec2){5, 120});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){5, 120, PANEL_W, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, 0u);
}

TEST_F(ui_floating_panel, docked_edge_stays_attached_on_resize_and_orientation, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .3f, .3f, 0);
    drag_to(f, &p, (de_vec2){395, 120});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){400, 120, PANEL_W, PANEL_H});
    /* Landscape to portrait, with a notch inset. */
    de_ui_set_viewport(f->base.ui, 400, 600, (de_window_insets){.top = 30, .right = 10});
    settle(f);
    de_vec4 r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.x + r.z, 390.f, .5f);
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_RIGHT);
    /* y keeps its fraction of the safe area: 120/400 of 570, below the 30 px inset. */
    EXPECT_FLOAT_EQ(r.y, 30.f + 570.f * .3f, 1.f);
}

TEST_F(ui_floating_panel, collapse_hides_body_and_restores_height, nav_fx) {
    de_ui_advanced *a = f->base.ui->advanced;
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, DE_UI_DOCK_BOTTOM);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 250, PANEL_W, PANEL_H});
    DeUiFloatingPanel *fp = de_entity_get(f->base.world, p.panel, a->floating_panel);
    fp->collapsed = true;
    settle(f);
    EXPECT_EQ(ui_node_edit(&f->base, p.body)->display, DE_UI_NONE);
    EXPECT_EQ(ui_node_edit(&f->base, p.title)->display, DE_UI_FLEX);
    /* Bottom-docked: the title bar stays on the bottom edge. */
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 400 - TITLE_H, PANEL_W, TITLE_H});
    EXPECT_TRUE(get(f, p.panel).collapsed);
    fp = de_entity_get(f->base.world, p.panel, a->floating_panel);
    fp->collapsed = false;
    settle(f);
    EXPECT_EQ(ui_node_edit(&f->base, p.body)->display, DE_UI_FLEX);
    EXPECT_FALSE(de_entity_has(f->base.world, p.body, a->panel_part));
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 250, PANEL_W, PANEL_H});
    /* A child that was already hidden stays hidden. */
    ui_node_edit(&f->base, p.body)->display = DE_UI_NONE;
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel,
                                         &(de_ui_panel_rect){.rect = {.25f, .25f, 0, 0}, .collapsed = true}));
    settle(f);
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel,
                                         &(de_ui_panel_rect){.rect = {.25f, .25f, 0, 0}}));
    settle(f);
    EXPECT_EQ(ui_node_edit(&f->base, p.body)->display, DE_UI_NONE);
}

TEST_F(ui_floating_panel, keyboard_moves_docks_and_toggles_collapse, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    de_ui_set_focus(f->base.ui, p.title);
    nav_frame(f);
    ASSERT_EQ(de_ui_focused(f->base.ui).bits, p.title.bits);
    (void)drain(f, p.panel);
    nav_key(f, DE_KEY_RIGHT);
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){166, 100, PANEL_W, PANEL_H});
    nav_key(f, DE_KEY_DOWN);
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){166, 116, PANEL_W, PANEL_H});
    EXPECT_EQ(drain(f, p.panel).rects, 2u);
    /* Focus stays on the title bar: the arrows did not navigate. */
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, p.title.bits);
    for (u32 i = 0; i < 12; ++i)
        nav_key(f, DE_KEY_LEFT);
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){0, 116, PANEL_W, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_LEFT);
    nav_key(f, DE_KEY_RIGHT); /* a key press leaves the edge */
    settle(f);
    EXPECT_EQ(get(f, p.panel).dock, 0u);
    (void)drain(f, p.panel);
    nav_key(f, DE_KEY_RETURN);
    settle(f);
    EXPECT_TRUE(get(f, p.panel).collapsed);
    panel_events ev = drain(f, p.panel);
    EXPECT_EQ(ev.rects, 1u);
    EXPECT_FLOAT_EQ(ev.value, 16.f, 1e-6f);
    nav_key(f, DE_KEY_SPACE);
    settle(f);
    EXPECT_FALSE(get(f, p.panel).collapsed);
    /* Focus leaves the title bar: the "ui.panel" map comes off. */
    de_ui_set_focus(f->base.ui, DE_ENTITY_NULL);
    nav_frame(f);
    EXPECT_EQ(f->base.ui->advanced->panel_map_owner.bits, 0u);
}

TEST_F(ui_floating_panel, injected_touch_and_pen_drag, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    (void)drain(f, p.panel);
    de_ui *ui = f->base.ui;
    de_ui_pointer_input in = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_DOWN,
                              .position = {160, 110}};
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    in.phase = DE_UI_POINTER_MOVE;
    in.position = (de_vec2){200, 140};
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    in.position = (de_vec2){210, 150};
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    in.phase = DE_UI_POINTER_UP;
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){200, 140, PANEL_W, PANEL_H});
    panel_events ev = drain(f, p.panel);
    EXPECT_EQ(ev.rects, 1u);
    EXPECT_EQ(ev.clicks, 0u);
    /* A cancelled pen drag keeps the panel where it is and sends nothing. */
    in = (de_ui_pointer_input){.kind = DE_UI_POINTER_PEN, .phase = DE_UI_POINTER_DOWN,
                               .position = {210, 150}};
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    in.phase = DE_UI_POINTER_MOVE;
    in.position = (de_vec2){250, 150};
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    in.phase = DE_UI_POINTER_CANCEL;
    EXPECT_TRUE(de_ui_pointer_inject(ui, &in));
    settle(f);
    EXPECT_EQ(drain(f, p.panel).rects, 0u);
    EXPECT_FALSE(f->base.ui->advanced->panel_state.id == 0);
}

TEST_F(ui_floating_panel, restore_saved_rect_after_viewport_resize, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    drag_to(f, &p, (de_vec2){300, 200});
    de_ui_panel_rect saved = get(f, p.panel);
    EXPECT_FLOAT_EQ(saved.rect.x, .5f, 1e-4f);
    EXPECT_FLOAT_EQ(saved.rect.y, .5f, 1e-4f);
    /* The next run: a new, larger viewport; the panel starts at the origin and is restored. */
    place(f, p.panel, 0, 0, 0);
    de_ui_set_viewport(f->base.ui, 1000, 800, (de_window_insets){0});
    settle(f);
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){500, 400, PANEL_W * 2, PANEL_H * 2});
    /* A saved corner dock wins over the saved position. */
    saved.dock = DE_UI_DOCK_RIGHT | DE_UI_DOCK_BOTTOM;
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){600, 500, PANEL_W * 2, PANEL_H * 2});
    /* A saved position that no longer fits is clamped into the safe area. */
    saved.rect.x = .95f, saved.rect.y = .95f, saved.dock = 0;
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){600, 500, PANEL_W * 2, PANEL_H * 2});
}

TEST_F(ui_floating_panel, any_scale_keeps_normalized_rect_and_scales_snap, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .5f, .25f, 0);
    de_ui_panel_rect at1 = get(f, p.panel);
    ASSERT_EQ(de_cvar_set(f->base.ui->scale_cvar, "1.5"), DE_OK);
    settle(f);
    de_ui_panel_rect at15 = get(f, p.panel);
    EXPECT_FLOAT_EQ(at15.rect.x, at1.rect.x, 1e-3f);
    EXPECT_FLOAT_EQ(at15.rect.y, at1.rect.y, 1e-3f);
    de_vec4 r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.z, PANEL_W * 1.5f, .5f);
    EXPECT_FLOAT_EQ(r.x, 300.f, .5f);
    /* 16 reference px is 24 output px at 1.5: 20 px from the edge snaps. */
    drag_to(f, &p, (de_vec2){20, 100});
    EXPECT_FLOAT_EQ(ui_rect(&f->base, p.panel).x, 0.f, .5f);
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_LEFT);
    /* Arrow steps scale too. */
    de_ui_set_focus(f->base.ui, p.title);
    nav_frame(f);
    nav_key(f, DE_KEY_RIGHT);
    settle(f);
    EXPECT_FLOAT_EQ(ui_rect(&f->base, p.panel).x, 24.f, .5f);
    ASSERT_EQ(de_cvar_set(f->base.ui->scale_cvar, "1"), DE_OK);
    settle(f);
}

/* DENG-1160: raise order. The topmost panel at a point is what the pointer route hits. */
static de_entity top_at(nav_fx *f, f32 x, f32 y) {
    return de_ui__hit_test(f->base.ui, DE_ENTITY_NULL, (de_vec2){x, y});
}
static void click_at(nav_fx *f, f32 x, f32 y) {
    input_test_mouse_move(f->input, x, y, 0, 0);
    nav_frame(f);
    mouse_button(f, (de_vec2){x, y}, true);
    mouse_button(f, (de_vec2){x, y}, false);
    settle(f);
}
/* Two panels: a at (0, 0), b at (100, 50). They overlap at (150, 100); later roots draw on top. */
static void make_pair(nav_fx *f, panel_parts *a, panel_parts *b) {
    *a = make_panel(f);
    *b = make_panel(f);
    place(f, a->panel, 0, 0, 0);
    place(f, b->panel, 100.f / 600.f, 50.f / 400.f, 0);
}

TEST_F(ui_floating_panel, press_raises_the_pressed_panel, nav_fx) {
    panel_parts a, b;
    make_pair(f, &a, &b);
    EXPECT_EQ(top_at(f, 150, 100).bits, b.panel.bits);
    /* A press on the body of a (not its title bar, and outside b) raises a. */
    click_at(f, 20, 100);
    EXPECT_EQ(top_at(f, 150, 100).bits, a.panel.bits);
    click_at(f, 280, 190); /* only b is here */
    EXPECT_EQ(top_at(f, 150, 100).bits, b.panel.bits);
    /* A press on a title bar raises too, and a drag release keeps the panel on top. */
    click_at(f, 20, 10);
    EXPECT_EQ(top_at(f, 150, 100).bits, a.panel.bits);
}

TEST_F(ui_floating_panel, keyboard_focus_raises_the_panel, nav_fx) {
    panel_parts a, b;
    make_pair(f, &a, &b);
    EXPECT_EQ(top_at(f, 150, 100).bits, b.panel.bits);
    de_ui_set_focus(f->base.ui, a.title);
    settle(f);
    EXPECT_EQ(top_at(f, 150, 100).bits, a.panel.bits);
    /* Focus staying in a does not re-raise: raising b by call wins until focus moves again. */
    EXPECT_TRUE(de_ui_floating_panel_raise(f->base.ui, b.panel));
    settle(f);
    EXPECT_EQ(top_at(f, 150, 100).bits, b.panel.bits);
    de_ui_set_focus(f->base.ui, b.title);
    settle(f);
    de_ui_set_focus(f->base.ui, a.title);
    settle(f);
    EXPECT_EQ(top_at(f, 150, 100).bits, a.panel.bits);
}

TEST_F(ui_floating_panel, raise_order_is_stable, nav_fx) {
    panel_parts a, b, c;
    a = make_panel(f);
    b = make_panel(f);
    c = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    place(f, b.panel, 0, 0, 0);
    place(f, c.panel, 0, 0, 0);
    EXPECT_EQ(top_at(f, 50, 100).bits, c.panel.bits);
    EXPECT_TRUE(de_ui_floating_panel_raise(f->base.ui, b.panel));
    EXPECT_TRUE(de_ui_floating_panel_raise(f->base.ui, b.panel)); /* top again: no change */
    settle(f);
    EXPECT_EQ(top_at(f, 50, 100).bits, b.panel.bits);
    EXPECT_TRUE(de_ui_floating_panel_raise(f->base.ui, a.panel));
    settle(f);
    EXPECT_EQ(top_at(f, 50, 100).bits, a.panel.bits);
    /* Move a away: b is next (raised before a), and c, never raised, is still below b. */
    place(f, a.panel, 400.f / 600.f, 200.f / 400.f, 0);
    EXPECT_EQ(top_at(f, 50, 100).bits, b.panel.bits);
    place(f, b.panel, 400.f / 600.f, 0, 0);
    EXPECT_EQ(top_at(f, 50, 100).bits, c.panel.bits);
    /* Moving or collapsing a panel does not change its place in the order. */
    place(f, a.panel, 0, 0, 0);
    EXPECT_EQ(top_at(f, 50, 100).bits, a.panel.bits);
    /* Not a floating panel. */
    EXPECT_FALSE(de_ui_floating_panel_raise(f->base.ui, ui_node(&f->base, DE_ENTITY_NULL)));
    EXPECT_FALSE(de_ui_floating_panel_raise(NULL, a.panel));
}

TEST_F(ui_floating_panel, raising_leaves_other_roots_in_order, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity x = ui_node(&f->base, DE_ENTITY_NULL), y = ui_node(&f->base, DE_ENTITY_NULL);
    de_entity roots[] = {x, y};
    for (u32 i = 0; i < 2; ++i) {
        DeUiNode *n = ui_node_edit(&f->base, roots[i]);
        n->width = (de_ui_len){DE_UI_PX, 100};
        n->height = (de_ui_len){DE_UI_PX, 100};
        de_ui__advanced_tag(ui, roots[i], DE_UI_WIDGET_PANEL);
    }
    panel_parts a = make_panel(f), b = make_panel(f);
    place(f, a.panel, 300.f / 600.f, 200.f / 400.f, 0);
    place(f, b.panel, 300.f / 600.f, 0, 0);
    EXPECT_EQ(top_at(f, 50, 50).bits, y.bits);
    EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
    click_at(f, 320, 220);
    click_at(f, 320, 20);
    EXPECT_EQ(top_at(f, 50, 50).bits, y.bits); /* x and y keep their order */
    /* Pressing a plain root raises nothing: b stays on top of a where they overlap. */
    place(f, a.panel, 300.f / 600.f, 0, 0);
    EXPECT_EQ(top_at(f, 350, 50).bits, b.panel.bits);
    click_at(f, 50, 50);
    EXPECT_EQ(top_at(f, 350, 50).bits, b.panel.bits);
    EXPECT_EQ(top_at(f, 50, 50).bits, y.bits);
}

TEST_F(ui_floating_panel, popup_and_modal_stay_above_a_raised_panel, nav_fx) {
    de_ui *ui = f->base.ui;
    panel_parts a = make_panel(f), b = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    place(f, b.panel, 300.f / 600.f, 0, 0);
    EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
    settle(f);
    EXPECT_EQ(top_at(f, 50, 100).bits, a.panel.bits);
    for (u32 modal = 0; modal < 2; ++modal) {
        /* The popup opens after the raise, as a root created later and as a node under a root. */
        de_entity pu = ui_node(&f->base, DE_ENTITY_NULL);
        DeUiNode *n = ui_node_edit(&f->base, pu);
        n->width = (de_ui_len){DE_UI_PX, 100};
        n->height = (de_ui_len){DE_UI_PX, 100};
        de_ui__advanced_tag(ui, pu, DE_UI_WIDGET_PANEL);
        DeUiPopup *p = de_entity_add(f->base.world, pu, ui->ids.popup);
        p->placement = DE_UI_POPUP_OVERLAY;
        p->modal = modal != 0;
        settle(f);
        de_vec4 r = ui_rect(&f->base, pu);
        de_vec2 c = {r.x + r.z / 2, r.y + r.w / 2};
        /* Put both panels under the popup, then raise the one that was raised first again. */
        place(f, a.panel, (c.x - 50) / 600.f, (c.y - 50) / 400.f, 0);
        place(f, b.panel, (c.x - 50) / 600.f, (c.y - 50) / 400.f, 0);
        EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
        settle(f);
        EXPECT_EQ(top_at(f, c.x, c.y).bits, pu.bits);
        /* The press goes to the popup, and the panel stays below it. */
        click_at(f, c.x, c.y);
        EXPECT_EQ(top_at(f, c.x, c.y).bits, pu.bits);
        de_entity_despawn_recursive(f->base.world, pu);
        settle(f);
        EXPECT_EQ(top_at(f, c.x, c.y).bits, a.panel.bits);
    }
}

/* DENG-1229: an overlay root draws and takes the pointer above floating panels. */
static de_entity make_overlay(nav_fx *f) {
    de_entity o = ui_node(&f->base, DE_ENTITY_NULL);
    DeUiNode *n = ui_node_edit(&f->base, o);
    n->width = (de_ui_len){DE_UI_PX, 60};
    n->height = (de_ui_len){DE_UI_PX, 60};
    n->shrink = 0;
    DeUiAnchor *an = de_entity_add(f->base.world, o, f->base.ui->ids.anchor);
    an->offset_max = (de_vec2){60, 60}; /* fixed 60x60 box at the top-left corner */
    de_ui__advanced_tag(f->base.ui, o, DE_UI_WIDGET_PANEL);
    return o;
}
/* Position of the first draw node of `e` in the sorted draw order, or UINT32_MAX. */
static u32 draw_position(nav_fx *f, de_entity e) {
    const de_ui_draw_node *nodes = NULL;
    const de_ui_inherited *inherited = NULL;
    u32 count = de_ui__draw_order(f->base.ui, &nodes, &inherited);
    for (u32 i = 0; i < count; ++i)
        if (f->base.ui->records[nodes[i].index].entity.bits == e.bits)
            return i;
    return UINT32_MAX;
}

TEST_F(ui_floating_panel, overlay_root_is_off_by_default, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity o = make_overlay(f);
    panel_parts a = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    EXPECT_FALSE(de_ui_overlay_root_get(ui, o));
    EXPECT_EQ(top_at(f, 50, 50).bits, a.panel.bits);
    EXPECT_LT(draw_position(f, o), draw_position(f, a.panel));
    EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
    settle(f);
    EXPECT_EQ(top_at(f, 50, 50).bits, a.panel.bits);
}

TEST_F(ui_floating_panel, overlay_root_draws_and_hits_above_panels, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity o = make_overlay(f);
    panel_parts a = make_panel(f), b = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    place(f, b.panel, 0, 0, 0);
    EXPECT_TRUE(de_ui_overlay_root_set(ui, o, true));
    EXPECT_TRUE(de_ui_overlay_root_get(ui, o));
    settle(f);
    EXPECT_GT(draw_position(f, o), draw_position(f, a.panel));
    EXPECT_GT(draw_position(f, o), draw_position(f, b.panel));
    EXPECT_EQ(top_at(f, 50, 50).bits, o.bits);
    /* Raising a panel does not lift it above the overlay root. */
    EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
    settle(f);
    EXPECT_GT(draw_position(f, o), draw_position(f, a.panel));
    EXPECT_EQ(top_at(f, 50, 50).bits, o.bits);
    /* Outside the overlay root the panel is still hit. */
    EXPECT_EQ(top_at(f, 150, 50).bits, a.panel.bits);
    /* Off again: the original order returns. */
    EXPECT_TRUE(de_ui_overlay_root_set(ui, o, false));
    settle(f);
    EXPECT_FALSE(de_ui_overlay_root_get(ui, o));
    EXPECT_LT(draw_position(f, o), draw_position(f, a.panel));
    EXPECT_EQ(top_at(f, 50, 50).bits, a.panel.bits);
}

TEST_F(ui_floating_panel, overlay_root_captures_the_press_and_leaves_panels, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity o = make_overlay(f);
    panel_parts a = make_panel(f), b = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    place(f, b.panel, 0, 0, 0);
    ASSERT_TRUE(de_ui_overlay_root_set(ui, o, true));
    settle(f);
    EXPECT_TRUE(de_ui_floating_panel_raise(ui, a.panel));
    settle(f);
    input_test_mouse_move(f->input, 50, 50, 0, 0);
    nav_frame(f);
    mouse_button(f, (de_vec2){50, 50}, true);
    EXPECT_EQ(ui->widgets->pointer.captured.bits, o.bits);
    /* Capture holds while the pointer leaves the overlay root. */
    input_test_mouse_move(f->input, 250, 50, 0, 0);
    nav_frame(f);
    EXPECT_EQ(ui->widgets->pointer.captured.bits, o.bits);
    mouse_button(f, (de_vec2){250, 50}, false);
    settle(f);
    EXPECT_EQ(ui->widgets->pointer.captured.bits, 0u);
    /* A press on the overlay root did not raise b above a (where they overlap, a is on top
     * and the overlay root is above both). */
    place(f, a.panel, 0.5f, 0, 0);
    place(f, b.panel, 0.5f, 0, 0);
    EXPECT_EQ(top_at(f, 350, 50).bits, a.panel.bits);
    /* A press where there is no overlay root still routes to the panel. */
    click_at(f, 350, 50);
    EXPECT_EQ(top_at(f, 350, 50).bits, a.panel.bits);
}

TEST_F(ui_floating_panel, popup_stays_above_an_overlay_root, nav_fx) {
    de_ui *ui = f->base.ui;
    de_entity o = make_overlay(f);
    panel_parts a = make_panel(f);
    place(f, a.panel, 0, 0, 0);
    ASSERT_TRUE(de_ui_overlay_root_set(ui, o, true));
    de_entity pu = ui_node(&f->base, DE_ENTITY_NULL);
    DeUiNode *n = ui_node_edit(&f->base, pu);
    n->width = (de_ui_len){DE_UI_PX, 100};
    n->height = (de_ui_len){DE_UI_PX, 100};
    de_ui__advanced_tag(ui, pu, DE_UI_WIDGET_PANEL);
    DeUiPopup *p = de_entity_add(f->base.world, pu, ui->ids.popup);
    p->placement = DE_UI_POPUP_OVERLAY;
    settle(f);
    de_vec4 r = ui_rect(&f->base, pu);
    de_vec2 c = {r.x + r.z / 2, r.y + r.w / 2};
    place(f, a.panel, (c.x - 50) / 600.f, (c.y - 50) / 400.f, 0);
    EXPECT_GT(draw_position(f, pu), draw_position(f, o));
    EXPECT_EQ(top_at(f, c.x, c.y).bits, pu.bits);
}

TEST_F(ui_floating_panel, overlay_root_set_rejects_bad_targets, nav_fx) {
    de_ui *ui = f->base.ui;
    panel_parts a = make_panel(f);
    EXPECT_FALSE(de_ui_overlay_root_set(NULL, a.panel, true));
    EXPECT_FALSE(de_ui_overlay_root_set(ui, DE_ENTITY_NULL, true));
    EXPECT_FALSE(de_ui_overlay_root_set(ui, a.title, true)); /* not a root */
    EXPECT_FALSE(de_ui_overlay_root_get(ui, a.title));
    EXPECT_FALSE(de_ui_overlay_root_get(NULL, a.panel));
}

/* DENG-1159: resizable panels. The grip is a 20x20 node at the top-left corner of the body, so
 * it stays inside the panel at every size. */
static de_entity add_grip(nav_fx *f, panel_parts *p) {
    de_entity grip = ui_node(&f->base, p->body);
    DeUiNode *n = ui_node_edit(&f->base, grip);
    n->width = (de_ui_len){DE_UI_PX, 20};
    n->height = (de_ui_len){DE_UI_PX, 20};
    n->shrink = 0;
    DeUiFloatingPanel *fp =
        de_entity_get(f->base.world, p->panel, f->base.ui->advanced->floating_panel);
    fp->resizable = true;
    fp->resize_grip = grip;
    settle(f);
    return grip;
}
static de_vec2 center(nav_fx *f, de_entity e) {
    de_vec4 r = ui_rect(&f->base, e);
    return (de_vec2){r.x + r.z / 2, r.y + r.w / 2};
}
/* Drag the grip by (dx, dy). */
static void drag_grip(nav_fx *f, de_entity grip, f32 dx, f32 dy) {
    de_vec2 c = center(f, grip);
    drag(f, c, (de_vec2){c.x + dx, c.y + dy});
}
static DeUiFloatingPanel *panel_of_fx(nav_fx *f, de_entity panel) {
    return de_entity_get(f->base.world, panel, f->base.ui->advanced->floating_panel);
}
static void shift_key(nav_fx *f, de_key key) {
    input_test_key(f->input, DE_KEY_LSHIFT, true);
    nav_key(f, key);
    input_test_key(f->input, DE_KEY_LSHIFT, false);
    settle(f);
}

TEST_F(ui_floating_panel, not_resizable_keeps_the_content_size, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    de_entity grip = add_grip(f, &p);
    panel_of_fx(f, p.panel)->resizable = false;
    settle(f);
    (void)drain(f, p.panel);
    drag_grip(f, grip, 60, 40);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, PANEL_W, PANEL_H});
    EXPECT_EQ(drain(f, p.panel).rects, 0u);
    /* A saved size is ignored, and Shift with an arrow key moves the panel as before. */
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel,
                                         &(de_ui_panel_rect){.rect = {.25f, .25f, .5f, .5f}}));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, PANEL_W, PANEL_H});
    de_ui_set_focus(f->base.ui, p.title);
    nav_frame(f);
    shift_key(f, DE_KEY_RIGHT);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){166, 100, PANEL_W, PANEL_H});
}

TEST_F(ui_floating_panel, grip_resizes_within_min_max_and_safe_area, nav_fx) {
    panel_parts p = make_panel(f);
    place(f, p.panel, .25f, .25f, 0);
    de_entity grip = add_grip(f, &p);
    (void)drain(f, p.panel);
    drag_grip(f, grip, 60, 40);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, PANEL_W + 60, PANEL_H + 40});
    panel_events ev = drain(f, p.panel);
    EXPECT_EQ(ev.rects, 1u);
    EXPECT_EQ(ev.clicks, 0u);
    de_ui_panel_rect r = get(f, p.panel);
    EXPECT_FLOAT_EQ(r.rect.z, 260.f / 600.f, 1e-4f);
    EXPECT_FLOAT_EQ(r.rect.w, 190.f / 400.f, 1e-4f);
    /* The default minimum is 48 reference px; min_size and max_size override it. */
    drag_grip(f, grip, -500, -500);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, 48, 48});
    DeUiFloatingPanel *fp = panel_of_fx(f, p.panel);
    fp->min_size = (de_vec2){120, 80};
    fp->max_size = (de_vec2){220, 0};
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, 120, 80});
    drag_grip(f, grip, 300, 100);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, 220, 180});
    /* The safe area stops the far edges: 450 x 300 of room from (150, 100). */
    fp = panel_of_fx(f, p.panel);
    fp->max_size = (de_vec2){0, 0};
    drag_grip(f, grip, 900, 900);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, 450, 300});
    EXPECT_EQ(get(f, p.panel).dock, (u32)(DE_UI_DOCK_RIGHT | DE_UI_DOCK_BOTTOM));
    /* A cancelled resize goes back to the size before the press. */
    de_vec2 c = center(f, grip);
    de_ui_pointer_input in = {.kind = DE_UI_POINTER_TOUCH, .phase = DE_UI_POINTER_DOWN,
                              .position = c};
    EXPECT_TRUE(de_ui_pointer_inject(f->base.ui, &in));
    in.phase = DE_UI_POINTER_MOVE;
    in.position = (de_vec2){c.x - 100, c.y - 100};
    EXPECT_TRUE(de_ui_pointer_inject(f->base.ui, &in));
    in.phase = DE_UI_POINTER_CANCEL;
    EXPECT_TRUE(de_ui_pointer_inject(f->base.ui, &in));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, 450, 300});
    EXPECT_EQ(get(f, p.panel).dock, (u32)(DE_UI_DOCK_RIGHT | DE_UI_DOCK_BOTTOM));
    /* Turning resizing off gives the authored size back. */
    fp = panel_of_fx(f, p.panel);
    fp->resizable = false;
    settle(f);
    EXPECT_FLOAT_EQ(ui_rect(&f->base, p.panel).z, PANEL_W, .5f);
    EXPECT_FLOAT_EQ(ui_rect(&f->base, p.panel).w, PANEL_H, .5f);
    EXPECT_FLOAT_EQ(ui_node_edit(&f->base, p.panel)->width.value, PANEL_W, 1e-6f);
}

TEST_F(ui_floating_panel, grip_resize_keeps_docking_correct, nav_fx) {
    panel_parts p = make_panel(f);
    de_entity grip = add_grip(f, &p);
    place(f, p.panel, .25f, .25f, DE_UI_DOCK_RIGHT);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){400, 100, PANEL_W, PANEL_H});
    /* Pulling the far edge off the docked edge undocks it; the left edge stays. */
    drag_grip(f, grip, -50, 0);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){400, 100, PANEL_W - 50, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, 0u);
    /* A far edge that ends within the snap distance of the safe-area edge docks there. */
    drag_grip(f, grip, 40, 0);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){400, 100, PANEL_W, PANEL_H});
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_RIGHT);
    /* The docked edge stays on the safe-area edge when the viewport changes. */
    de_ui_set_viewport(f->base.ui, 600, 400, (de_window_insets){.right = 30});
    settle(f);
    de_vec4 r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.x + r.z, 570.f, .5f);
    EXPECT_FLOAT_EQ(r.z, PANEL_W, .5f);
}

TEST_F(ui_floating_panel, keyboard_resizes_with_shift_and_keeps_docked_edges, nav_fx) {
    panel_parts p = make_panel(f);
    (void)add_grip(f, &p);
    place(f, p.panel, .25f, .25f, 0);
    de_ui_set_focus(f->base.ui, p.title);
    nav_frame(f);
    (void)drain(f, p.panel);
    shift_key(f, DE_KEY_RIGHT);
    shift_key(f, DE_KEY_DOWN);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){150, 100, PANEL_W + 16, PANEL_H + 16});
    EXPECT_EQ(drain(f, p.panel).rects, 2u);
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, p.title.bits);
    /* Docked right: Shift+Left moves the free (left) edge, and the panel stays docked. */
    de_ui_panel_rect cur = get(f, p.panel);
    cur.dock = DE_UI_DOCK_RIGHT;
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &cur));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel),
            (de_vec4){600 - PANEL_W - 16, 100, PANEL_W + 16, PANEL_H + 16});
    shift_key(f, DE_KEY_LEFT);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){600 - PANEL_W, 100, PANEL_W, PANEL_H + 16});
    EXPECT_EQ(get(f, p.panel).dock, (u32)DE_UI_DOCK_RIGHT);
    /* Collapsed: only the width changes, and the chosen height comes back on expand. */
    nav_key(f, DE_KEY_RETURN);
    settle(f);
    shift_key(f, DE_KEY_DOWN);
    shift_key(f, DE_KEY_RIGHT);
    de_vec4 r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.z, PANEL_W + 16, .5f);
    EXPECT_FLOAT_EQ(r.w, TITLE_H, .5f);
    de_ui_panel_rect saved = get(f, p.panel);
    EXPECT_FLOAT_EQ(saved.rect.w, (PANEL_H + 16) / 400.f, 1e-4f);
    nav_key(f, DE_KEY_RETURN);
    settle(f);
    r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.w, PANEL_H + 16, .5f);
    EXPECT_FLOAT_EQ(r.x + r.z, 600.f, .5f);
}

TEST_F(ui_floating_panel, restores_saved_size_across_viewports_and_scales, nav_fx) {
    panel_parts p = make_panel(f);
    (void)add_grip(f, &p);
    /* A saved state from the last run: 300 x 200 at (60, 40) in a 600 x 400 safe area. */
    de_ui_panel_rect saved = {.rect = {.1f, .1f, .5f, .5f}};
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){60, 40, 300, 200});
    /* A narrow safe area shrinks the panel; the size comes back when there is room again. */
    de_ui_set_viewport(f->base.ui, 600, 400, (de_window_insets){.left = 400});
    settle(f);
    de_vec4 r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.z, 200.f, .5f);
    EXPECT_FLOAT_EQ(r.x, 400.f, .5f);
    de_ui_set_viewport(f->base.ui, 600, 400, (de_window_insets){0});
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){60, 40, 300, 200});
    /* The size is reference pixels: at UI scale 1.5 it is 450 x 300 output pixels. */
    ASSERT_EQ(de_cvar_set(f->base.ui->scale_cvar, "1.5"), DE_OK);
    settle(f);
    r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.z, 450.f, .5f);
    EXPECT_FLOAT_EQ(r.w, 300.f, .5f);
    ASSERT_EQ(de_cvar_set(f->base.ui->scale_cvar, "1"), DE_OK);
    settle(f);
    /* A larger viewport (UI scale 2): the saved fractions give the same share of the screen. */
    de_ui_set_viewport(f->base.ui, 1000, 800, (de_window_insets){0});
    settle(f);
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){100, 80, 500, 400});
    de_ui_panel_rect back = get(f, p.panel);
    EXPECT_FLOAT_EQ(back.rect.z, .5f, 1e-4f);
    EXPECT_FLOAT_EQ(back.rect.w, .5f, 1e-4f);
    /* A zero size gives the axis back to the content. */
    saved.rect.z = saved.rect.w = 0;
    ASSERT_TRUE(de_ui_floating_panel_set(f->base.ui, p.panel, &saved));
    settle(f);
    r = ui_rect(&f->base, p.panel);
    EXPECT_FLOAT_EQ(r.z, PANEL_W * 2, .5f);
    EXPECT_FLOAT_EQ(r.w, PANEL_H * 2, .5f);
}
/* DENG-1355: under RTL the panel starts at the safe area's right (start) edge, and a drag still
 * follows the pointer. The written anchor is logical, so the layout mirrors it back. */
TEST_F(ui_floating_panel, rtl_starts_at_the_right_and_drags_follow_the_pointer, nav_fx) {
    de_ui_set_direction(f->base.ui, DE_UI_DIRECTION_RTL);
    panel_parts p = make_panel(f);
    settle(f);
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){600 - PANEL_W, 0, PANEL_W, PANEL_H});
    drag_to(f, &p, (de_vec2){100, 50});
    rect_is(ui_rect(&f->base, p.panel), (de_vec4){100, 50, PANEL_W, PANEL_H});
    EXPECT_TRUE(de_ui_node_is_mirrored(f->base.ui, p.title));
}
