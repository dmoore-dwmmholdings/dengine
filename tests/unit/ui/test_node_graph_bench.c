/* DENG-932 opt-in bench (label bench, Release/Shipping only): UI cost per frame of a node-graph
 * canvas with 500 and 5,000 nodes (about 1.5 edges per node) that pans every frame. A frame is the
 * UI pass (title labels), the draw walk (headless: culling, curves and quads without a GPU) and
 * 8 hit tests. PFL-R86 asks 60 fps at 500 nodes on an A14; this measures the desktop host, and the
 * device timing is a follow-up. Prints mean and max per frame. */
#include "ui_test_util.h"
#include "ui/widgets/advanced_internal.h"
#include <stdio.h>

typedef struct bench_graph {
    u32 nodes, edges, cols;
} bench_graph;
static u32 bench_node_count(void *user) { return ((bench_graph *)user)->nodes; }
static void bench_node(void *user, u32 i, de_ui_graph_node *out) {
    bench_graph *g = user;
    *out = (de_ui_graph_node){.position = {(f32)(i % g->cols) * 220.f, (f32)(i / g->cols) * 120.f},
                              .inputs = 2,
                              .outputs = 2,
                              .flags = i % 7 == 0 ? DE_UI_GRAPH_NODE_SELECTED : 0u};
}
static u32 bench_edge_count(void *user) { return ((bench_graph *)user)->edges; }
static void bench_edge(void *user, u32 i, de_ui_graph_edge *out) {
    bench_graph *g = user;
    u32 from = (i / 3) % g->nodes, k = i % 3;
    u32 to = k == 0 ? from + 1 : k == 1 ? from + g->cols : from + g->cols + 1;
    to %= g->nodes;
    *out = (de_ui_graph_edge){
        .from_node = from, .from_port = k % 2, .to_node = to, .to_port = k == 2 ? 1u : 0u};
}
static void bench_title(void *user, u32 i, char *text, u32 capacity) {
    (void)user;
    snprintf(text, capacity, "Rule %u", i);
}

typedef struct bench_result {
    f64 mean_ms, max_ms;
    u32 visible, quads;
    bool truncated;
} bench_result;
static bench_result run(u32 nodes, f32 zoom, u32 frames) {
    ui_fx fx = {0}, *f = &fx;
    ui_fx_setup(f);
    f->ui->desc.reference_height = 1080;
    de_ui_set_viewport(f->ui, 1920, 1080, (de_window_insets){0});
    de_entity root = ui_node(f, (de_entity){0});
    de_entity canvas = ui_node(f, root);
    DeUiNode *n = ui_node_edit(f, canvas);
    n->width = (de_ui_len){DE_UI_PERCENT, 100};
    n->height = (de_ui_len){DE_UI_PX, 1080};
    DeUiNodeGraph *g = de_entity_add(f->world, canvas, f->ui->advanced->node_graph);
    g->zoom = zoom;
    bench_graph data = {nodes, nodes * 3 / 2, 40};
    de_ui_node_graph_source src = {.node_count = bench_node_count,
                                   .node = bench_node,
                                   .edge_count = bench_edge_count,
                                   .edge = bench_edge,
                                   .title = bench_title,
                                   .user = &data};
    de_ui_node_graph_set_source(f->ui, canvas, &src);
    for (u32 i = 0; i < 4; ++i)
        ui_frame(f);
    bench_result r = {0};
    f64 total = 0;
    for (u32 i = 0; i < frames; ++i) {
        g = de_entity_get(f->world, canvas, f->ui->advanced->node_graph);
        g->pan = (de_vec2){(f32)i * 3.f, (f32)i * 1.5f};
        u64 t0 = de_time_now_ns();
        ui_frame(f);
        de_vec4 rect = ui_rect(f, canvas);
        de_ui__graph_draw(f->ui, canvas, rect, NULL);
        for (u32 h = 0; h < 8; ++h)
            (void)de_ui_node_graph_hit_test(
                f->ui, canvas, (de_vec2){rect.x + 200.f * (f32)h, rect.y + 100.f * (f32)h}, h & 1);
        f64 ms = (f64)(de_time_now_ns() - t0) / 1e6;
        total += ms;
        if (ms > r.max_ms)
            r.max_ms = ms;
    }
    de_ui_node_graph_stats s = de_ui_node_graph_last_stats(f->ui, canvas);
    r.visible = s.visible_nodes;
    r.quads = s.quads;
    r.truncated = s.truncated;
    r.mean_ms = total / frames;
    ui_fx_teardown(f);
    return r;
}
TEST(ui_node_graph_bench, pan_frame_time_500_and_5000_nodes) {
    /* Zoom 0.4 shows about 20 x 22 nodes (all of the 500-node graph's first rows) with labels and
     * ports; zoom 0.1 shows the whole 500-node graph as plain rects. */
    bench_result a = run(500, .4f, 600), b = run(500, .1f, 600), c = run(5000, .4f, 600),
                 d = run(5000, .1f, 600);
    printf("node graph 1920x1080, ~1.5 edges per node, panning every frame:\n"
           "  500 nodes, zoom 0.4:   mean %.3f ms, max %.3f ms (%u visible, %u quads)\n"
           "  500 nodes, zoom 0.1:   mean %.3f ms, max %.3f ms (%u visible, %u quads)\n"
           "  5,000 nodes, zoom 0.4: mean %.3f ms, max %.3f ms (%u visible, %u quads)\n"
           "  5,000 nodes, zoom 0.1: mean %.3f ms, max %.3f ms (%u visible, %u quads%s)\n",
           a.mean_ms, a.max_ms, a.visible, a.quads, b.mean_ms, b.max_ms, b.visible, b.quads,
           c.mean_ms, c.max_ms, c.visible, c.quads, d.mean_ms, d.max_ms, d.visible, d.quads,
           d.truncated ? ", truncated" : "");
    /* A 60 fps frame is 16.7 ms; the UI side should take a small part of it on the host. */
    EXPECT_TRUE(a.mean_ms < 4.0);
    EXPECT_TRUE(b.mean_ms < 4.0);
    EXPECT_TRUE(c.mean_ms < 8.0);
    EXPECT_FALSE(a.truncated);
    EXPECT_FALSE(b.truncated);
    /* Edges get part of the budget only, so even 5,000 nodes zoomed out still draw nodes. */
    EXPECT_TRUE(d.visible > 0);
}
