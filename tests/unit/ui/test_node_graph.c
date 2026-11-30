/* DENG-932: the node-graph canvas (PFL-R86, PFL-R85.AC1 touch and mouse parity; serves the
 * PFL-R31 rule editor and the PFL-R32 flow editor). Headless: synthetic mouse, touch (pointer
 * emulation and raw two-finger gestures), injected touch and pen, and keyboard input. */
#include "ui_test_util.h"
#include "style_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include "ui/widgets/widgets_internal.h"
#include "../input/input_test_util.h"
#include <stdio.h>
#define NONE DE_UI_GRAPH_NONE
#define EXPECT_F32_EQ(a, b) EXPECT_TRUE((a) == (b))
#define MAX_NODES 16u
#define MAX_EDGES 16u

/* ---------- An app-owned graph that applies the edits it receives ---------- */

typedef struct graph_data {
    de_ui_graph_node nodes[MAX_NODES];
    de_ui_graph_edge edges[MAX_EDGES];
    u32 node_n, edge_n;
    u32 edits[8]; /* count per edit kind */
    de_ui_graph_edit last;        /* the last edit (arrays not kept) */
    u32 last_nodes[MAX_NODES], last_node_n;
    u32 last_edges[MAX_EDGES], last_edge_n;
    u32 move_phases[4];
    u32 title_calls;
    bool reject_all; /* can_connect */
} graph_data;
static u32 node_count_cb(void *user) { return ((graph_data *)user)->node_n; }
static void node_cb(void *user, u32 i, de_ui_graph_node *out) { *out = ((graph_data *)user)->nodes[i]; }
static u32 edge_count_cb(void *user) { return ((graph_data *)user)->edge_n; }
static void edge_cb(void *user, u32 i, de_ui_graph_edge *out) { *out = ((graph_data *)user)->edges[i]; }
static void title_cb(void *user, u32 i, char *text, u32 capacity) {
    ++((graph_data *)user)->title_calls;
    snprintf(text, capacity, "Node %u", i);
}
static bool connect_cb(void *user, const de_ui_graph_edge *e) {
    return !((graph_data *)user)->reject_all && e->from_node != e->to_node;
}
static void edit_cb(void *user, const de_ui_graph_edit *ed) {
    graph_data *d = user;
    ++d->edits[ed->kind];
    d->last = *ed;
    d->last_node_n = ed->node_count < MAX_NODES ? ed->node_count : MAX_NODES;
    d->last_edge_n = ed->edge_count < MAX_EDGES ? ed->edge_count : MAX_EDGES;
    for (u32 i = 0; i < d->last_node_n; ++i)
        d->last_nodes[i] = ed->nodes[i];
    for (u32 i = 0; i < d->last_edge_n; ++i)
        d->last_edges[i] = ed->edges[i];
    switch (ed->kind) {
    case DE_UI_GRAPH_EDIT_SELECT:
        if (ed->op == DE_UI_GRAPH_SELECT_SET) {
            for (u32 i = 0; i < d->node_n; ++i)
                d->nodes[i].flags &= ~DE_UI_GRAPH_NODE_SELECTED;
            for (u32 i = 0; i < d->edge_n; ++i)
                d->edges[i].flags &= ~DE_UI_GRAPH_EDGE_SELECTED;
        }
        for (u32 i = 0; i < ed->node_count; ++i) {
            u32 *f = &d->nodes[ed->nodes[i]].flags;
            *f = ed->op == DE_UI_GRAPH_SELECT_TOGGLE ? *f ^ DE_UI_GRAPH_NODE_SELECTED
                                                     : *f | DE_UI_GRAPH_NODE_SELECTED;
        }
        for (u32 i = 0; i < ed->edge_count; ++i) {
            u32 *f = &d->edges[ed->edges[i]].flags;
            *f = ed->op == DE_UI_GRAPH_SELECT_TOGGLE ? *f ^ DE_UI_GRAPH_EDGE_SELECTED
                                                     : *f | DE_UI_GRAPH_EDGE_SELECTED;
        }
        break;
    case DE_UI_GRAPH_EDIT_MOVE:
        ++d->move_phases[ed->phase];
        for (u32 i = 0; i < ed->node_count; ++i) {
            de_vec2 delta = ed->phase == DE_UI_GRAPH_MOVE_CANCEL
                                ? (de_vec2){-ed->total.x, -ed->total.y}
                                : ed->delta;
            d->nodes[ed->nodes[i]].position.x += delta.x;
            d->nodes[ed->nodes[i]].position.y += delta.y;
        }
        break;
    case DE_UI_GRAPH_EDIT_CONNECT:
        if (d->edge_n < MAX_EDGES)
            d->edges[d->edge_n++] = ed->edge;
        break;
    case DE_UI_GRAPH_EDIT_DISCONNECT: {
        u32 k = ed->edges[0];
        memmove(&d->edges[k], &d->edges[k + 1], (d->edge_n - k - 1) * sizeof d->edges[0]);
        --d->edge_n;
        break;
    }
    default:
        break;
    }
}

/* ---------- Fixture: a 400 x 300 canvas at scale 1, three nodes and one edge ----------
 * n0 (0,0) 160 wide, 1 in, 1 out: rect (0,0,160,52), out0 at (160,34)
 * n1 (300,0), 2 in: rect (300,0,160,72), in0 at (300,34), in1 at (300,54)
 * n2 (40,150) 100 wide, 1 out: rect (40,150,100,52), out0 at (140,184)
 * e0: n0.out0 -> n1.in0, a straight line at y = 34. */
typedef struct graph_fx {
    ui_fx base;
    de_input *input;
    de_entity graph;
    de_vec2 o; /* canvas origin, physical */
    graph_data data;
} graph_fx;
static DeUiNodeGraph *graph(graph_fx *f) {
    return de_entity_get(f->base.world, f->graph, f->base.ui->advanced->node_graph);
}
static void source(graph_fx *f) {
    de_ui_node_graph_source src = {node_count_cb, node_cb, edge_count_cb, edge_cb, title_cb,
                                   connect_cb,    edit_cb, &f->data};
    ASSERT_EQ(de_ui_node_graph_set_source(f->base.ui, f->graph, &src), DE_OK);
}
static void graph_fx_setup(graph_fx *f) {
    ui_fx_setup(&f->base);
    f->base.ui->desc.reference_height = 400;
    de_ui_set_viewport(f->base.ui, 400, 400, (de_window_insets){0});
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    f->base.ui->desc.input = f->input;
    de_entity root = ui_node(&f->base, (de_entity){0});
    f->graph = ui_node(&f->base, root);
    DeUiNode *n = ui_node_edit(&f->base, f->graph);
    n->width = (de_ui_len){DE_UI_PX, 400};
    n->height = (de_ui_len){DE_UI_PX, 300};
    ASSERT_TRUE(de_entity_add(f->base.world, f->graph, f->base.ui->advanced->node_graph));
    f->data = (graph_data){0};
    f->data.nodes[0] = (de_ui_graph_node){.position = {0, 0}, .inputs = 1, .outputs = 1};
    f->data.nodes[1] = (de_ui_graph_node){.position = {300, 0}, .inputs = 2};
    f->data.nodes[2] = (de_ui_graph_node){.position = {40, 150}, .width = 100, .outputs = 1};
    f->data.node_n = 3;
    f->data.edges[0] = (de_ui_graph_edge){.from_node = 0, .from_port = 0, .to_node = 1, .to_port = 0};
    f->data.edge_n = 1;
    source(f);
    ui_frame(&f->base);
    ui_frame(&f->base);
    de_vec4 r = ui_rect(&f->base, f->graph);
    f->o = (de_vec2){r.x, r.y};
}
static void graph_fx_teardown(graph_fx *f) {
    ui_fx_teardown(&f->base);
    de_input_destroy(f->input);
}
static void frame(graph_fx *f) {
    input_test_frame(f->input);
    ASSERT_EQ(de_world_run_schedule(f->base.world, DE_SCHEDULE_PRE_UPDATE, INPUT_TEST_DT, 0),
              DE_OK);
    ui_frame(&f->base);
}
static de_vec2 at(graph_fx *f, f32 x, f32 y) { return (de_vec2){f->o.x + x, f->o.y + y}; }
static void button(graph_fx *f, de_mouse_button b, bool down, de_vec2 p) {
    de__input_event event = input_test_event(DE_RAW_MOUSE_BUTTON);
    event.mouse_button.button = b;
    event.mouse_button.down = down;
    event.mouse_button.x = p.x;
    event.mouse_button.y = p.y;
    event.mouse_button.clicks = 1;
    de__input_inject(f->input, &event);
}
/* A wheel event carries the pointer position (de_input moves the mouse to it). */
static void wheel(graph_fx *f, f32 dx, f32 dy) {
    de__input_event event = input_test_event(DE_RAW_MOUSE_WHEEL);
    de_vec2 p = de_mouse_position(f->input);
    event.mouse_wheel.x = p.x;
    event.mouse_wheel.y = p.y;
    event.mouse_wheel.dx = dx;
    event.mouse_wheel.dy = dy;
    de__input_inject(f->input, &event);
}
static void mods(graph_fx *f, de_key mod, bool down) {
    if (mod) {
        input_test_key(f->input, mod, down);
        frame(f);
    }
}
/* A mouse drag from p to q in `steps` moves (0 steps: a click). */
static void mouse_drag(graph_fx *f, de_vec2 p, de_vec2 q, u32 steps, de_key mod) {
    mods(f, mod, true);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    button(f, DE_MOUSE_LEFT, true, p);
    frame(f);
    for (u32 i = 1; i <= steps; ++i) {
        f32 t = (f32)i / (f32)steps;
        input_test_mouse_move(f->input, p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, 0, 0);
        frame(f);
    }
    button(f, DE_MOUSE_LEFT, false, steps ? q : p);
    frame(f);
    mods(f, mod, false);
}
static void click(graph_fx *f, de_vec2 p, de_key mod) { mouse_drag(f, p, p, 0, mod); }
/* The same drag with a finger through de_input pointer emulation. */
static void touch_drag(graph_fx *f, de_vec2 p, de_vec2 q, u32 steps) {
    input_test_touch(f->input, 3, DE_TOUCH_DOWN, p.x, p.y);
    frame(f);
    for (u32 i = 1; i <= steps; ++i) {
        f32 t = (f32)i / (f32)steps;
        input_test_touch(f->input, 3, DE_TOUCH_MOVE, p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t);
        frame(f);
    }
    input_test_touch(f->input, 3, DE_TOUCH_UP, steps ? q.x : p.x, steps ? q.y : p.y);
    frame(f);
    frame(f);
}
static bool inject(graph_fx *f, de_ui_pointer_kind kind, de_ui_pointer_phase phase, de_vec2 p) {
    de_ui_pointer_input in = {.kind = kind, .phase = phase, .position = p, .pressure = 1};
    return de_ui_pointer_inject(f->base.ui, &in);
}
static void inject_drag(graph_fx *f, de_ui_pointer_kind kind, de_vec2 p, de_vec2 q, u32 steps) {
    inject(f, kind, DE_UI_POINTER_DOWN, p);
    for (u32 i = 1; i <= steps; ++i) {
        f32 t = (f32)i / (f32)steps;
        inject(f, kind, DE_UI_POINTER_MOVE,
               (de_vec2){p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t});
    }
    inject(f, kind, DE_UI_POINTER_UP, steps ? q : p);
    frame(f);
}
static bool selected(graph_fx *f, u32 node) {
    return (f->data.nodes[node].flags & DE_UI_GRAPH_NODE_SELECTED) != 0;
}
static u32 selected_mask(graph_fx *f) {
    u32 m = 0;
    for (u32 i = 0; i < f->data.node_n; ++i)
        m |= selected(f, i) ? 1u << i : 0u;
    return m;
}
static void clear_counts(graph_fx *f) {
    memset(f->data.edits, 0, sizeof f->data.edits);
    memset(f->data.move_phases, 0, sizeof f->data.move_phases);
}
static de_ui_node_graph_stats draw(graph_fx *f) {
    de_ui__graph_draw(f->base.ui, f->graph, ui_rect(&f->base, f->graph), NULL);
    return de_ui_node_graph_last_stats(f->base.ui, f->graph);
}

/* ---------- Pan and zoom maths ---------- */

/* DENG-972: the canvas, node, port, edge and wire colours and the title colour come from the
 * node_graph classes in default_style.toml, and a theme sheet overrides them. */
TEST_F(ui_node_graph, default_style_sets_the_graph_classes_and_a_sheet_overrides_it, graph_fx) {
    de_ui *ui = f->base.ui;
    const char *fills[] = {"ui_graph_canvas", "ui_graph_node",      "ui_graph_header",
                           "ui_graph_selected", "ui_graph_port_in", "ui_graph_port_out",
                           "ui_graph_edge",   "ui_graph_wire",      "ui_graph_wire_valid",
                           "ui_graph_wire_invalid", "ui_graph_marquee"};
    for (u32 i = 0; i < 11; ++i) {
        de_vec4 bg = {9, 9, 9, 9};
        EXPECT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, fills[i], &bg, NULL,
                                              NULL));
        EXPECT_TRUE(bg.x != 9.f);
    }
    de_vec4 title = {0}, line = {0};
    EXPECT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_title", NULL,
                                          NULL, &title));
    EXPECT_TRUE(title.w > .9f);
    EXPECT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_hot", NULL,
                                          &line, NULL));
    EXPECT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_error", NULL,
                                          &line, NULL));
    ASSERT_EQ(style_install(ui, "[style.\"node_graph.ui_graph_canvas\"]\nbackground = \"#00ff00\"\n"),
              DE_OK);
    de_vec4 bg = {0}, grid = {7, 7, 7, 7};
    ASSERT_TRUE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_canvas", &bg,
                                          &grid, NULL));
    EXPECT_F32_EQ(bg.y, 1.f);
    EXPECT_F32_EQ(grid.x, 7.f); /* not set by the sheet: the fallback stays */
    EXPECT_FALSE(de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_node", &bg,
                                           NULL, NULL));
    EXPECT_EQ(draw(f).quads > 0, true); /* draws with the sheet and the fallbacks */
}
TEST_F(ui_node_graph, pan_zoom_mapping_and_clamps, graph_fx) {
    de_ui *ui = f->base.ui;
    de_vec2 s = de_ui_node_graph_to_screen(ui, f->graph, (de_vec2){10, 20});
    EXPECT_FLOAT_EQ(s.x, f->o.x + 10, 1e-4f);
    EXPECT_FLOAT_EQ(s.y, f->o.y + 20, 1e-4f);
    graph(f)->pan = (de_vec2){100, -50};
    graph(f)->zoom = 2;
    s = de_ui_node_graph_to_screen(ui, f->graph, (de_vec2){110, -40});
    EXPECT_FLOAT_EQ(s.x, f->o.x + 20, 1e-4f);
    EXPECT_FLOAT_EQ(s.y, f->o.y + 20, 1e-4f);
    de_vec2 g = de_ui_node_graph_from_screen(ui, f->graph, s);
    EXPECT_FLOAT_EQ(g.x, 110, 1e-4f);
    EXPECT_FLOAT_EQ(g.y, -40, 1e-4f);
    /* zoom_at keeps the graph point under the pointer. */
    de_vec2 p = at(f, 123, 77), before = de_ui_node_graph_from_screen(ui, f->graph, p);
    de_ui_node_graph_zoom_at(ui, f->graph, p, .5f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, .5f, 1e-6f);
    de_vec2 after = de_ui_node_graph_from_screen(ui, f->graph, p);
    EXPECT_FLOAT_EQ(after.x, before.x, 1e-3f);
    EXPECT_FLOAT_EQ(after.y, before.y, 1e-3f);
    /* Clamped to [0.1, 4] by default and to the canvas limits when set. */
    de_ui_node_graph_zoom_at(ui, f->graph, p, 100);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 4, 1e-6f);
    de_ui_node_graph_zoom_at(ui, f->graph, p, 0.001f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, .1f, 1e-6f);
    graph(f)->min_zoom = .5f;
    graph(f)->max_zoom = 2;
    de_ui_node_graph_zoom_at(ui, f->graph, p, 3);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 2, 1e-6f);
    de_ui_node_graph_zoom_at(ui, f->graph, p, NAN);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 2, 1e-6f);
    /* Zoom 0 is read as 1. */
    graph(f)->zoom = 0;
    graph(f)->pan = (de_vec2){0, 0};
    s = de_ui_node_graph_to_screen(ui, f->graph, (de_vec2){10, 0});
    EXPECT_FLOAT_EQ(s.x, f->o.x + 10, 1e-4f);
}

TEST_F(ui_node_graph, fit_centres_the_graph_without_zooming_in, graph_fx) {
    de_ui *ui = f->base.ui;
    /* Bounds (0,0)-(460,202) in a 400 x 300 canvas, 20 px margin: zoom 360/460. */
    de_ui_node_graph_fit(ui, f->graph, 20);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 360.f / 460.f, 1e-4f);
    de_vec2 c = de_ui_node_graph_to_screen(ui, f->graph, (de_vec2){230, 101});
    EXPECT_FLOAT_EQ(c.x, f->o.x + 200, .01f);
    EXPECT_FLOAT_EQ(c.y, f->o.y + 150, .01f);
    /* A small graph is centred at zoom 1. */
    f->data.node_n = 1;
    f->data.edge_n = 0;
    de_ui_node_graph_fit(ui, f->graph, 20);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 1, 1e-6f);
    c = de_ui_node_graph_to_screen(ui, f->graph, (de_vec2){80, 26});
    EXPECT_FLOAT_EQ(c.x, f->o.x + 200, .01f);
    EXPECT_FLOAT_EQ(c.y, f->o.y + 150, .01f);
}

/* ---------- Hit testing ---------- */

TEST_F(ui_node_graph, hit_test_ports_nodes_and_edges, graph_fx) {
    de_ui *ui = f->base.ui;
    de_ui_graph_hit h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 161, 35), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_OUTPUT);
    EXPECT_EQ(h.node, 0u);
    EXPECT_EQ(h.port, 0u);
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 302, 55), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_INPUT);
    EXPECT_EQ(h.node, 1u);
    EXPECT_EQ(h.port, 1u);
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 80, 10), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_NODE);
    EXPECT_EQ(h.node, 0u);
    EXPECT_EQ(h.port, NONE);
    /* On the edge (a straight line at y 34) and 4 px off it. */
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 230, 38), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_EDGE);
    EXPECT_EQ(h.edge, 0u);
    EXPECT_EQ(h.node, NONE);
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 230, 44), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_NONE);
    /* Touch has larger targets: 15 px from the port is the edge for a mouse, the port for touch. */
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 175, 34), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_EDGE);
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 175, 34), true);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_OUTPUT);
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 230, 44), true);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_EDGE);
    /* A later node wins where nodes overlap. */
    f->data.nodes[2].position = (de_vec2){60, 20};
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 100, 40), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_NODE);
    EXPECT_EQ(h.node, 2u);
    /* Zoomed: hit areas follow the mapping. */
    f->data.nodes[2].position = (de_vec2){40, 150};
    graph(f)->zoom = 2;
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 320, 68), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_OUTPUT);
    EXPECT_EQ(h.node, 0u);
    /* Edges to a missing port are skipped, not hit. */
    f->data.edges[0].to_port = 9;
    graph(f)->zoom = 1;
    h = de_ui_node_graph_hit_test(ui, f->graph, at(f, 230, 34), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_NONE);
}

TEST_F(ui_node_graph, curved_edge_hit_follows_the_bezier, graph_fx) {
    /* n2.out0 (140,184) -> n1.in1 (300,54). The midpoint of the curve is the midpoint of the
     * ends, by symmetry. */
    f->data.edges[1] = (de_ui_graph_edge){.from_node = 2, .from_port = 0, .to_node = 1, .to_port = 1};
    f->data.edge_n = 2;
    de_ui_graph_hit h = de_ui_node_graph_hit_test(f->base.ui, f->graph, at(f, 220, 119), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_EDGE);
    EXPECT_EQ(h.edge, 1u);
    /* The chord is far from the curve near its ends: (180,151) is on the chord, not the curve. */
    h = de_ui_node_graph_hit_test(f->base.ui, f->graph, at(f, 180, 151), false);
    EXPECT_EQ(h.kind, DE_UI_GRAPH_HIT_NONE);
}

/* ---------- Selection ---------- */

TEST_F(ui_node_graph, click_shift_and_ctrl_select, graph_fx) {
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(selected_mask(f), 1u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_SET);
    EXPECT_FALSE(f->data.last.touch);
    EXPECT_EQ(de_ui_focused(f->base.ui).bits, f->graph.bits);
    click(f, at(f, 90, 170), DE_KEY_LSHIFT);
    EXPECT_EQ(selected_mask(f), 5u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_ADD);
    click(f, at(f, 80, 10), DE_KEY_LGUI);
    EXPECT_EQ(selected_mask(f), 4u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_TOGGLE);
    click(f, at(f, 80, 10), DE_KEY_LCTRL);
    EXPECT_EQ(selected_mask(f), 5u);
    /* A click on a selected node keeps the selection until the release, then selects only it. */
    clear_counts(f);
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(selected_mask(f), 1u);
    /* An edge click selects the edge; an empty click clears everything. */
    click(f, at(f, 230, 34), 0);
    EXPECT_TRUE(f->data.edges[0].flags & DE_UI_GRAPH_EDGE_SELECTED);
    EXPECT_EQ(selected_mask(f), 0u);
    click(f, at(f, 250, 250), 0);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_SELECT);
    EXPECT_EQ(f->data.last.node_count, 0u);
    EXPECT_FALSE(f->data.edges[0].flags & DE_UI_GRAPH_EDGE_SELECTED);
    /* Shift on empty space keeps the selection. */
    click(f, at(f, 80, 10), 0);
    clear_counts(f);
    click(f, at(f, 250, 250), DE_KEY_LSHIFT);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_SELECT], 0u);
    EXPECT_EQ(selected_mask(f), 1u);
}

TEST_F(ui_node_graph, marquee_selects_with_modifiers, graph_fx) {
    mouse_drag(f, at(f, 20, 120), at(f, 200, 260), 4, 0);
    EXPECT_EQ(selected_mask(f), 4u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_SET);
    /* The marquee is drawn while dragging. */
    input_test_mouse_move(f->input, f->o.x + 20, f->o.y + 290, 0, 0);
    button(f, DE_MOUSE_LEFT, true, at(f, 20, 290));
    frame(f);
    input_test_mouse_move(f->input, f->o.x + 180, f->o.y + 40, 0, 0);
    frame(f);
    u32 quads_with = draw(f).quads;
    button(f, DE_MOUSE_LEFT, false, at(f, 180, 40));
    frame(f);
    EXPECT_GT(quads_with, draw(f).quads);
    EXPECT_EQ(selected_mask(f), 5u); /* SET n0 and n2 */
    /* Shift adds; Ctrl toggles. */
    click(f, at(f, 80, 10), 0);
    mouse_drag(f, at(f, 20, 120), at(f, 200, 260), 3, DE_KEY_LSHIFT);
    EXPECT_EQ(selected_mask(f), 5u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_ADD);
    /* The box touches n0 and n1: n0 toggles off, n1 toggles on. */
    mouse_drag(f, at(f, 330, 120), at(f, 100, 30), 3, DE_KEY_LCTRL);
    EXPECT_EQ(selected_mask(f), 6u);
    EXPECT_EQ(f->data.last.op, (u32)DE_UI_GRAPH_SELECT_TOGGLE);
}

TEST_F(ui_node_graph, keyboard_select_all_delete_and_escape, graph_fx) {
    de_ui_set_focus(f->base.ui, f->graph);
    input_test_key(f->input, DE_KEY_LGUI, true);
    input_test_key(f->input, DE_KEY_A, true);
    frame(f);
    input_test_key(f->input, DE_KEY_A, false);
    input_test_key(f->input, DE_KEY_LGUI, false);
    frame(f);
    EXPECT_EQ(selected_mask(f), 7u);
    f->data.edges[0].flags = DE_UI_GRAPH_EDGE_SELECTED;
    input_test_key(f->input, DE_KEY_DELETE, true);
    frame(f);
    input_test_key(f->input, DE_KEY_DELETE, false);
    frame(f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_DELETE], 1u);
    EXPECT_EQ(f->data.last_node_n, 3u);
    EXPECT_EQ(f->data.last_edge_n, 1u);
    EXPECT_EQ(de_ui_node_graph_delete_selection(f->base.ui, f->graph), 4u);
    /* Read-only canvases do not delete from the keyboard. */
    graph(f)->flags = DE_UI_GRAPH_READ_ONLY;
    clear_counts(f);
    input_test_key(f->input, DE_KEY_BACKSPACE, true);
    frame(f);
    input_test_key(f->input, DE_KEY_BACKSPACE, false);
    frame(f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_DELETE], 0u);
}

/* ---------- Move ---------- */

TEST_F(ui_node_graph, drag_moves_the_selection_and_escape_cancels, graph_fx) {
    mouse_drag(f, at(f, 80, 10), at(f, 120, 40), 4, 0);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 40, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.y, 30, 1e-3f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_BEGIN], 1u);
    EXPECT_GE(f->data.move_phases[DE_UI_GRAPH_MOVE_UPDATE], 2u);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_END], 1u);
    EXPECT_FLOAT_EQ(f->data.last.total.x, 40, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.last.total.y, 30, 1e-3f);
    /* With n0 and n2 selected a drag on n0 moves both, in graph units at zoom 2. */
    click(f, at(f, 90, 170), DE_KEY_LSHIFT);
    graph(f)->zoom = 2;
    de_vec2 n0 = de_ui_node_graph_to_screen(f->base.ui, f->graph, (de_vec2){60, 40});
    mouse_drag(f, n0, (de_vec2){n0.x + 20, n0.y - 10}, 2, 0);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 50, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.y, 25, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 50, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.y, 145, 1e-3f);
    /* A move under the slop is a click; Escape mid-drag sends CANCEL and the nodes return. */
    graph(f)->zoom = 1;
    clear_counts(f);
    de_vec2 p = at(f, 100, 35); /* n0's header is now at y 25 */
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    button(f, DE_MOUSE_LEFT, true, p);
    frame(f);
    input_test_mouse_move(f->input, p.x + 2, p.y + 2, 0, 0);
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_BEGIN], 0u);
    input_test_mouse_move(f->input, p.x + 30, p.y + 20, 0, 0);
    frame(f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 80, 1e-3f);
    input_test_key(f->input, DE_KEY_ESCAPE, true);
    frame(f);
    input_test_key(f->input, DE_KEY_ESCAPE, false);
    input_test_mouse_move(f->input, p.x + 60, p.y + 20, 0, 0);
    frame(f);
    button(f, DE_MOUSE_LEFT, false, at(f, 160, 30));
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_CANCEL], 1u);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_END], 0u);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 50, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.y, 25, 1e-3f);
    /* Read-only: no move. */
    graph(f)->flags = DE_UI_GRAPH_READ_ONLY;
    clear_counts(f);
    mouse_drag(f, at(f, 100, 35), at(f, 140, 60), 3, 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_MOVE], 0u);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 50, 1e-3f);
}

/* ---------- Wiring ---------- */

TEST_F(ui_node_graph, drag_to_connect_drop_and_reject, graph_fx) {
    /* n2.out0 -> n1.in1. The wire shows valid while over the port. */
    de_vec2 p = at(f, 140, 184), q = at(f, 301, 55);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    button(f, DE_MOUSE_LEFT, true, p);
    frame(f);
    input_test_mouse_move(f->input, (p.x + q.x) * .5f, (p.y + q.y) * .5f, 0, 0);
    frame(f);
    de_ui_graph_hit from;
    bool valid = true;
    EXPECT_TRUE(de_ui_node_graph_wiring(f->base.ui, f->graph, &from, &valid));
    EXPECT_EQ(from.kind, DE_UI_GRAPH_HIT_OUTPUT);
    EXPECT_EQ(from.node, 2u);
    EXPECT_FALSE(valid);
    input_test_mouse_move(f->input, q.x, q.y, 0, 0);
    frame(f);
    EXPECT_TRUE(de_ui_node_graph_wiring(f->base.ui, f->graph, NULL, &valid));
    EXPECT_TRUE(valid);
    EXPECT_GT(draw(f).quads, 0u);
    button(f, DE_MOUSE_LEFT, false, q);
    frame(f);
    EXPECT_FALSE(de_ui_node_graph_wiring(f->base.ui, f->graph, NULL, NULL));
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONNECT], 1u);
    ASSERT_EQ(f->data.edge_n, 2u);
    EXPECT_EQ(f->data.edges[1].from_node, 2u);
    EXPECT_EQ(f->data.edges[1].from_port, 0u);
    EXPECT_EQ(f->data.edges[1].to_node, 1u);
    EXPECT_EQ(f->data.edges[1].to_port, 1u);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_SELECT], 0u); /* a port press does not select */
    /* Released on empty space: DROP_WIRE at the graph point, with the free end NONE. */
    mouse_drag(f, at(f, 140, 184), at(f, 250, 250), 3, 0);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_DROP_WIRE);
    EXPECT_EQ(f->data.last.edge.from_node, 2u);
    EXPECT_EQ(f->data.last.edge.to_node, NONE);
    EXPECT_FLOAT_EQ(f->data.last.position.x, 250, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.last.position.y, 250, 1e-3f);
    /* Out to an input of the same node: rejected by can_connect, so a drop. */
    mouse_drag(f, at(f, 160, 34), at(f, 0, 34), 3, 0);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_DROP_WIRE);
    EXPECT_EQ(f->data.edge_n, 2u);
    /* Output to output never connects. */
    mouse_drag(f, at(f, 140, 184), at(f, 160, 34), 3, 0);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_DROP_WIRE);
    /* From an input with no edge to an output: CONNECT in output-to-input order. */
    f->data.edge_n = 1;
    mouse_drag(f, at(f, 300, 54), at(f, 140, 184), 3, 0);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_CONNECT);
    EXPECT_EQ(f->data.last.edge.from_node, 2u);
    EXPECT_EQ(f->data.last.edge.to_node, 1u);
    EXPECT_EQ(f->data.last.edge.to_port, 1u);
}

TEST_F(ui_node_graph, drag_from_connected_input_reconnects, graph_fx) {
    /* Pick e0 off n1.in0 and drop it on n1.in1. */
    mouse_drag(f, at(f, 300, 34), at(f, 300, 54), 3, 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_DISCONNECT], 1u);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONNECT], 1u);
    ASSERT_EQ(f->data.edge_n, 1u);
    EXPECT_EQ(f->data.edges[0].from_node, 0u);
    EXPECT_EQ(f->data.edges[0].to_node, 1u);
    EXPECT_EQ(f->data.edges[0].to_port, 1u);
    /* Pick it off and drop it on nothing: removed. */
    mouse_drag(f, at(f, 300, 54), at(f, 250, 250), 3, 0);
    EXPECT_EQ(f->data.edge_n, 0u);
    EXPECT_EQ(f->data.last.kind, (u32)DE_UI_GRAPH_EDIT_DROP_WIRE);
    EXPECT_EQ(f->data.last.edge.from_node, 0u);
}

/* ---------- Touch and pen parity (PFL-R85.AC1) ---------- */

TEST_F(ui_node_graph, touch_emulation_matches_the_mouse, graph_fx) {
    de_touch_set_pointer_emulation(f->input, true);
    /* Tap selects; drag on a node moves it; drag from a port connects. */
    touch_drag(f, at(f, 80, 10), at(f, 80, 10), 0);
    EXPECT_EQ(selected_mask(f), 1u);
    EXPECT_TRUE(f->data.last.touch);
    touch_drag(f, at(f, 80, 10), at(f, 120, 40), 4);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 40, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.y, 30, 1e-3f);
    touch_drag(f, at(f, 140, 184), at(f, 300, 54), 4);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONNECT], 1u);
    EXPECT_TRUE(f->data.last.touch);
    /* A one-finger drag on empty space pans (the mouse draws a marquee there). */
    clear_counts(f);
    touch_drag(f, at(f, 250, 250), at(f, 200, 220), 4);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, 50, 1e-3f);
    EXPECT_FLOAT_EQ(graph(f)->pan.y, 30, 1e-3f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_SELECT], 0u);
    /* With TOUCH_MARQUEE it draws the marquee like the mouse. */
    graph(f)->pan = (de_vec2){0, 0};
    graph(f)->flags = DE_UI_GRAPH_TOUCH_MARQUEE;
    touch_drag(f, at(f, 20, 120), at(f, 200, 260), 4);
    EXPECT_EQ(selected_mask(f), 4u);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, 0, 1e-6f);
}

TEST_F(ui_node_graph, injected_touch_and_pen_match_the_mouse, graph_fx) {
    /* Pen behaves as the mouse: a drag on empty space is a marquee. */
    inject_drag(f, DE_UI_POINTER_PEN, at(f, 20, 120), at(f, 200, 260), 4);
    EXPECT_EQ(selected_mask(f), 4u);
    EXPECT_FALSE(f->data.last.touch);
    inject_drag(f, DE_UI_POINTER_PEN, at(f, 90, 170), at(f, 110, 180), 3);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 60, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.y, 160, 1e-3f);
    /* Injected touch: the larger port target (12 px off) still starts a wire. */
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 172, 34), at(f, 300, 54), 4);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONNECT], 1u);
    EXPECT_TRUE(f->data.last.touch);
    /* TOUCH_TOGGLE: taps toggle nodes (a tablet select mode). */
    graph(f)->flags = DE_UI_GRAPH_TOUCH_TOGGLE;
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 80, 10), at(f, 80, 10), 0);
    EXPECT_EQ(selected_mask(f), 5u);
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 80, 10), at(f, 80, 10), 0);
    EXPECT_EQ(selected_mask(f), 4u);
    /* A cancelled touch drag moves the nodes back. */
    graph(f)->flags = 0;
    clear_counts(f);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, at(f, 100, 170));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, at(f, 150, 200));
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 110, 1e-3f);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_CANCEL, at(f, 150, 200));
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_CANCEL], 1u);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 60, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.y, 160, 1e-3f);
}

TEST_F(ui_node_graph, pinch_zooms_about_the_midpoint_and_two_fingers_pan, graph_fx) {
    /* Raw touches without pointer emulation (a host or platform delivering two fingers). */
    de_vec2 a = at(f, 100, 100), b = at(f, 200, 100);
    input_test_touch(f->input, 1, DE_TOUCH_DOWN, a.x, a.y);
    input_test_touch(f->input, 2, DE_TOUCH_DOWN, b.x, b.y);
    frame(f);
    de_vec2 g = de_ui_node_graph_from_screen(f->base.ui, f->graph, at(f, 150, 100));
    input_test_touch(f->input, 1, DE_TOUCH_MOVE, f->o.x + 50, a.y);
    input_test_touch(f->input, 2, DE_TOUCH_MOVE, f->o.x + 250, b.y);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 2, 1e-4f);
    de_vec2 still = de_ui_node_graph_from_screen(f->base.ui, f->graph, at(f, 150, 100));
    EXPECT_FLOAT_EQ(still.x, g.x, 1e-3f);
    EXPECT_FLOAT_EQ(still.y, g.y, 1e-3f);
    /* Both fingers down 40 px: the graph follows (20 graph units at zoom 2). */
    de_vec2 pan = graph(f)->pan;
    input_test_touch(f->input, 1, DE_TOUCH_MOVE, f->o.x + 50, a.y + 40);
    input_test_touch(f->input, 2, DE_TOUCH_MOVE, f->o.x + 250, b.y + 40);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 2, 1e-4f);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, pan.x, 1e-3f);
    EXPECT_FLOAT_EQ(graph(f)->pan.y, pan.y - 20, 1e-3f);
    input_test_touch(f->input, 1, DE_TOUCH_UP, f->o.x + 50, a.y + 40);
    input_test_touch(f->input, 2, DE_TOUCH_UP, f->o.x + 250, b.y + 40);
    frame(f);
    frame(f);
    EXPECT_FALSE(((const de_ui_graph_state *)de_entity_get_const(f->base.world, f->graph, f->base.ui->advanced->graph_state))
                     ->pinching);
    /* Pinch-in clamps at min_zoom. */
    input_test_touch(f->input, 1, DE_TOUCH_DOWN, f->o.x + 0, a.y);
    input_test_touch(f->input, 2, DE_TOUCH_DOWN, f->o.x + 390, b.y);
    frame(f);
    input_test_touch(f->input, 1, DE_TOUCH_MOVE, f->o.x + 190, a.y);
    input_test_touch(f->input, 2, DE_TOUCH_MOVE, f->o.x + 191, b.y);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, .1f, 1e-5f);
    input_test_touch(f->input, 1, DE_TOUCH_UP, f->o.x + 190, a.y);
    input_test_touch(f->input, 2, DE_TOUCH_UP, f->o.x + 191, b.y);
    frame(f);
}

TEST_F(ui_node_graph, pinch_cancels_a_one_finger_move, graph_fx) {
    de_touch_set_pointer_emulation(f->input, true);
    input_test_touch(f->input, 1, DE_TOUCH_DOWN, f->o.x + 80, f->o.y + 10);
    frame(f);
    input_test_touch(f->input, 1, DE_TOUCH_MOVE, f->o.x + 110, f->o.y + 30);
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_BEGIN], 1u);
    input_test_touch(f->input, 2, DE_TOUCH_DOWN, f->o.x + 200, f->o.y + 30);
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_CANCEL], 1u);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 0, 1e-3f);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.y, 0, 1e-3f);
    input_test_touch(f->input, 2, DE_TOUCH_MOVE, f->o.x + 300, f->o.y + 30);
    frame(f);
    EXPECT_TRUE(graph(f)->zoom > 1.f);
    input_test_touch(f->input, 1, DE_TOUCH_UP, f->o.x + 110, f->o.y + 30);
    input_test_touch(f->input, 2, DE_TOUCH_UP, f->o.x + 300, f->o.y + 30);
    frame(f);
    frame(f);
    EXPECT_EQ(f->data.move_phases[DE_UI_GRAPH_MOVE_END], 0u);
    EXPECT_FLOAT_EQ(f->data.nodes[0].position.x, 0, 1e-3f);
}

/* ---------- Wheel, buttons, context and activate ---------- */

TEST_F(ui_node_graph, wheel_zoom_and_middle_right_pan, graph_fx) {
    de_vec2 p = at(f, 200, 150);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    frame(f);
    de_vec2 g = de_ui_node_graph_from_screen(f->base.ui, f->graph, p);
    wheel(f, 0, 1);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 1.15f, 1e-4f);
    de_vec2 still = de_ui_node_graph_from_screen(f->base.ui, f->graph, p);
    EXPECT_FLOAT_EQ(still.x, g.x, 1e-3f);
    EXPECT_FLOAT_EQ(still.y, g.y, 1e-3f);
    /* WHEEL_PANS: the wheel pans and Ctrl+wheel zooms. */
    graph(f)->flags = DE_UI_GRAPH_WHEEL_PANS;
    graph(f)->zoom = 1;
    graph(f)->pan = (de_vec2){0, 0};
    wheel(f, 0, -1);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->pan.y, 40, 1e-3f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 1, 1e-6f);
    input_test_key(f->input, DE_KEY_LCTRL, true);
    wheel(f, 0, 1);
    frame(f);
    input_test_key(f->input, DE_KEY_LCTRL, false);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->zoom, 1.15f, 1e-4f);
    /* Middle-button drag pans. */
    graph(f)->zoom = 1;
    graph(f)->pan = (de_vec2){0, 0};
    button(f, DE_MOUSE_MIDDLE, true, p);
    frame(f);
    input_test_mouse_move(f->input, p.x - 30, p.y - 10, 0, 0);
    frame(f);
    button(f, DE_MOUSE_MIDDLE, false, (de_vec2){p.x - 30, p.y - 10});
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, 30, 1e-3f);
    EXPECT_FLOAT_EQ(graph(f)->pan.y, 10, 1e-3f);
    /* Space+drag pans with the left button. */
    input_test_key(f->input, DE_KEY_SPACE, true);
    frame(f);
    mouse_drag(f, at(f, 200, 150), at(f, 210, 150), 2, 0);
    input_test_key(f->input, DE_KEY_SPACE, false);
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, 20, 1e-3f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_SELECT], 0u);
    /* Right-button drag pans; a right click without a drag sends CONTEXT. */
    clear_counts(f);
    input_test_mouse_move(f->input, p.x, p.y, 0, 0);
    button(f, DE_MOUSE_RIGHT, true, p);
    frame(f);
    input_test_mouse_move(f->input, p.x + 20, p.y, 0, 0);
    frame(f);
    button(f, DE_MOUSE_RIGHT, false, (de_vec2){p.x + 20, p.y});
    frame(f);
    EXPECT_FLOAT_EQ(graph(f)->pan.x, 0, 1e-3f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONTEXT], 0u);
    graph(f)->pan = (de_vec2){0, 0};
    de_vec2 n = at(f, 80, 10);
    input_test_mouse_move(f->input, n.x, n.y, 0, 0);
    button(f, DE_MOUSE_RIGHT, true, n);
    frame(f);
    button(f, DE_MOUSE_RIGHT, false, n);
    frame(f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONTEXT], 1u);
    EXPECT_EQ(f->data.last.hit.kind, DE_UI_GRAPH_HIT_NODE);
    EXPECT_EQ(f->data.last.hit.node, 0u);
    EXPECT_FLOAT_EQ(f->data.last.position.x, 80, 1e-3f);
}

TEST_F(ui_node_graph, double_click_tap_and_touch_hold, graph_fx) {
    click(f, at(f, 80, 10), 0);
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_ACTIVATE], 1u);
    EXPECT_EQ(f->data.last.hit.node, 0u);
    /* A third click is a new first click. */
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_ACTIVATE], 1u);
    /* Clicks on different nodes are not a double click. */
    click(f, at(f, 90, 170), 0);
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_ACTIVATE], 1u);
    /* Too slow: not a double click. */
    for (u32 i = 0; i < 40; ++i)
        frame(f);
    click(f, at(f, 80, 10), 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_ACTIVATE], 1u);
    /* Double tap on empty space (an app can add a node there). */
    for (u32 i = 0; i < 40; ++i)
        frame(f);
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 250, 250), at(f, 250, 250), 0);
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 250, 250), at(f, 250, 250), 0);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_ACTIVATE], 2u);
    EXPECT_EQ(f->data.last.hit.kind, DE_UI_GRAPH_HIT_NONE);
    EXPECT_TRUE(f->data.last.touch);
    /* A still touch held for 0.5 s sends CONTEXT and the rest of the drag is ignored. */
    clear_counts(f);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_DOWN, at(f, 90, 170));
    for (u32 i = 0; i < 36; ++i)
        frame(f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_CONTEXT], 1u);
    EXPECT_EQ(f->data.last.hit.node, 2u);
    EXPECT_TRUE(f->data.last.touch);
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_MOVE, at(f, 150, 220));
    inject(f, DE_UI_POINTER_TOUCH, DE_UI_POINTER_UP, at(f, 150, 220));
    frame(f);
    EXPECT_EQ(f->data.edits[DE_UI_GRAPH_EDIT_MOVE], 0u);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 40, 1e-6f);
    /* The next touch works normally. */
    inject_drag(f, DE_UI_POINTER_TOUCH, at(f, 90, 170), at(f, 100, 190), 2);
    EXPECT_FLOAT_EQ(f->data.nodes[2].position.x, 50, 1e-3f);
}

/* ---------- Culling, level of detail, labels and the source ---------- */

TEST_F(ui_node_graph, draw_culls_to_the_viewport, graph_fx) {
    de_ui_node_graph_stats s = draw(f);
    EXPECT_EQ(s.visible_nodes, 3u);
    EXPECT_EQ(s.visible_edges, 1u);
    EXPECT_FALSE(s.truncated);
    u32 detailed = s.quads;
    /* Pan n1 out of view: two nodes, and the edge still crosses the canvas. */
    graph(f)->pan = (de_vec2){-200, 0};
    s = draw(f);
    EXPECT_EQ(s.visible_nodes, 2u);
    EXPECT_EQ(s.visible_edges, 1u);
    graph(f)->pan = (de_vec2){5000, 5000};
    s = draw(f);
    EXPECT_EQ(s.visible_nodes, 0u);
    EXPECT_EQ(s.visible_edges, 0u);
    /* Far zoomed out: plain node rects and no ports. */
    graph(f)->pan = (de_vec2){0, 0};
    graph(f)->zoom = .15f;
    graph(f)->flags = DE_UI_GRAPH_NO_GRID;
    s = draw(f);
    EXPECT_EQ(s.visible_nodes, 3u);
    EXPECT_LT(s.quads, detailed);
    /* No source: nothing to draw but the background. */
    ASSERT_EQ(de_ui_node_graph_set_source(f->base.ui, f->graph, NULL), DE_OK);
    s = draw(f);
    EXPECT_EQ(s.visible_nodes, 0u);
    EXPECT_EQ(s.quads, 1u);
    de_ui_node_graph_source bad = {.node_count = node_count_cb};
    EXPECT_NE(de_ui_node_graph_set_source(f->base.ui, f->graph, &bad), DE_OK);
    de_error_clear();
}

TEST_F(ui_node_graph, title_labels_follow_the_view, graph_fx) {
    frame(f);
    EXPECT_EQ(de_ui_node_graph_last_stats(f->base.ui, f->graph).labels, 3u);
    u32 calls = f->data.title_calls;
    EXPECT_GE(calls, 3u);
    /* Panning moves the labels without reading the titles again. */
    graph(f)->pan = (de_vec2){-10, 0};
    frame(f);
    frame(f);
    EXPECT_EQ(f->data.title_calls, calls);
    /* invalidate reads them again. */
    de_ui_node_graph_invalidate(f->base.ui, f->graph);
    frame(f);
    EXPECT_EQ(f->data.title_calls, calls + 3);
    /* Under zoom 0.4 there are no labels; off-screen nodes get none. */
    graph(f)->zoom = .3f;
    frame(f);
    EXPECT_EQ(de_ui_node_graph_last_stats(f->base.ui, f->graph).labels, 0u);
    graph(f)->zoom = 1;
    graph(f)->pan = (de_vec2){-200, 0};
    frame(f);
    EXPECT_EQ(de_ui_node_graph_last_stats(f->base.ui, f->graph).labels, 2u);
}

TEST_F(ui_node_graph, api_rejects_other_entities, graph_fx) {
    de_entity other = ui_node(&f->base, (de_entity){0});
    de_ui_node_graph_source src = {.node_count = node_count_cb, .node = node_cb};
    EXPECT_NE(de_ui_node_graph_set_source(f->base.ui, other, &src), DE_OK);
    de_error_clear();
    EXPECT_EQ(de_ui_node_graph_hit_test(f->base.ui, other, f->o, false).kind,
              DE_UI_GRAPH_HIT_NONE);
    EXPECT_EQ(de_ui_node_graph_delete_selection(f->base.ui, other), 0u);
    EXPECT_FALSE(de_ui_node_graph_wiring(f->base.ui, other, NULL, NULL));
    EXPECT_EQ(de_ui_node_graph_last_stats(f->base.ui, other).quads, 0u);
    de_ui_node_graph_fit(f->base.ui, other, 10);
    de_ui_graph_node n = {.position = {1, 2}, .inputs = 3, .outputs = 1, .width = 0};
    de_vec4 r = de_ui_node_graph_node_rect(&n);
    EXPECT_FLOAT_EQ(r.z, 160, 1e-6f);
    EXPECT_FLOAT_EQ(r.w, 24 + 60 + 8, 1e-6f);
    de_vec2 p = de_ui_node_graph_port_position(&n, true, 0);
    EXPECT_FLOAT_EQ(p.x, 161, 1e-6f);
    EXPECT_FLOAT_EQ(p.y, 36, 1e-6f);
}
