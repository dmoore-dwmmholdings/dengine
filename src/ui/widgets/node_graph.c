/* DeUiNodeGraph (DENG-932): a node-graph canvas for PFL-R86 (500 nodes at 60 fps) with touch and
 * mouse parity (PFL-R85.AC1), for the Playfoil rule and flow editors (PFL-R31, PFL-R32). The app
 * owns the graph: the canvas reads nodes and edges from a de_ui_node_graph_source each frame,
 * culls them to its rect, hit-tests them and sends de_ui_graph_edit callbacks. It stores only the
 * view (DeUiNodeGraph) and the gesture in progress (de_ui_graph_state). */
#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include "ui/world/world_internal.h"
#include <dengine/de_platform.h>
#include <math.h>
#include <string.h>
#define NONE DE_UI_GRAPH_NONE
#define HEADER 24.f
#define ROW 20.f
#define FOOTER 8.f
#define DEFAULT_WIDTH 160.f
#define MAX_ROWS 1024u
#define PORT_RADIUS 5.f
#define MOUSE_SLOP 4.f
#define TOUCH_SLOP 8.f
#define PORT_HIT_MOUSE 8.f
#define PORT_HIT_TOUCH 22.f
#define EDGE_HIT_MOUSE 5.f
#define EDGE_HIT_TOUCH 14.f
#define DOUBLE_PRESS .45f
#define HOLD_CONTEXT .5f
#define LOD_DETAIL .4f
#define LOD_PLAIN .2f
#define WHEEL_ZOOM 1.15f
#define WHEEL_PAN 40.f
#define CURVE_MAX 32u
#define LABEL_FONT 13.f
enum graph_mode {
    MODE_NONE,
    MODE_PENDING_NODE,
    MODE_MOVE,
    MODE_PENDING_WIRE,
    MODE_WIRE,
    MODE_PENDING_EMPTY,
    MODE_MARQUEE,
    MODE_PENDING_EDGE,
    MODE_PAN
};

/* ---------- Access ---------- */
static de_ui_graph_state *state_of(de_ui *ui, de_entity e) {
    return de_entity_get(ui->world, e, ui->advanced->graph_state);
}
static const de_ui_graph_state *state_const(const de_ui *ui, de_entity e) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->graph_state.id)
        return NULL;
    return de_entity_get_const(ui->world, e, ui->advanced->graph_state);
}
static const DeUiNodeGraph *graph_of(const de_ui *ui, de_entity e) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->node_graph.id)
        return NULL;
    return de_entity_get_const(ui->world, e, ui->advanced->node_graph);
}
static bool live(const de_ui *ui, de_entity e) {
    return graph_of(ui, e) && de_entity_alive(ui->world, e) && state_const(ui, e);
}
/* A canvas that has not been prepared yet gets its state now, so API calls work before frame 1. */
static bool ensure(de_ui *ui, de_entity e) {
    if (!graph_of(ui, e) || !de_entity_alive(ui->world, e))
        return false;
    if (!de_entity_has(ui->world, e, ui->advanced->graph_state)) {
        de_ui_graph_state *s = de_entity_add(ui->world, e, ui->advanced->graph_state);
        if (!s)
            return false;
        s->generation = 1;
        s->press_hit = s->wire_from = s->wire_target = s->last_tap =
            (de_ui_graph_hit){DE_UI_GRAPH_HIT_NONE, NONE, NONE, NONE};
    }
    return true;
}
static de_ui_graph_hit no_hit(void) {
    return (de_ui_graph_hit){DE_UI_GRAPH_HIT_NONE, NONE, NONE, NONE};
}
static bool inside(de_vec4 r, de_vec2 p) {
    return r.z > 0 && r.w > 0 && p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}
static bool overlap(de_vec4 a, de_vec4 b) {
    return a.x < b.x + b.z && b.x < a.x + a.z && a.y < b.y + b.w && b.y < a.y + a.w;
}
static de_vec4 rect_of(const de_ui *ui, de_entity e) {
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    return n ? n->computed_rect : (de_vec4){0};
}
static void modifiers(de_ui *ui, bool *shift, bool *ctrl) {
    de_input *in = ui->desc.input;
    *shift = in && (de_key_down(in, DE_KEY_LSHIFT) || de_key_down(in, DE_KEY_RSHIFT));
    *ctrl = in && (de_key_down(in, DE_KEY_LCTRL) || de_key_down(in, DE_KEY_RCTRL) ||
                   de_key_down(in, DE_KEY_LGUI) || de_key_down(in, DE_KEY_RGUI));
}
static de_text_style font_of(de_ui *ui, de_entity e) {
    const DeUiText *t = de_entity_get_const(ui->world, e, ui->ids.text);
    return t ? t->style : (de_text_style){0};
}
static f32 dist2(de_vec2 a, de_vec2 b) {
    f32 x = a.x - b.x, y = a.y - b.y;
    return x * x + y * y;
}
static f32 segment_dist2(de_vec2 p, de_vec2 a, de_vec2 b) {
    f32 bx = b.x - a.x, by = b.y - a.y, len = bx * bx + by * by;
    f32 t = len > 0 ? ((p.x - a.x) * bx + (p.y - a.y) * by) / len : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return dist2(p, (de_vec2){a.x + bx * t, a.y + by * t});
}

/* ---------- View: the graph-to-physical mapping ---------- */
typedef struct graph_view {
    de_vec4 rect; /* canvas, physical pixels */
    de_vec2 pan;
    f32 zoom, k;  /* k = zoom * ui scale: physical pixels per graph unit */
    u32 flags;
} graph_view;
static f32 min_zoom(const DeUiNodeGraph *g) {
    return isfinite(g->min_zoom) && g->min_zoom > 0 ? g->min_zoom : .1f;
}
static f32 max_zoom(const DeUiNodeGraph *g) {
    f32 lo = min_zoom(g), hi = isfinite(g->max_zoom) && g->max_zoom > 0 ? g->max_zoom : 4.f;
    return hi > lo ? hi : lo;
}
static f32 clamp_zoom(const DeUiNodeGraph *g, f32 z) {
    if (!isfinite(z) || !(z > 0))
        z = 1;
    f32 lo = min_zoom(g), hi = max_zoom(g);
    return z < lo ? lo : z > hi ? hi : z;
}
static graph_view view_of(const de_ui *ui, de_entity e) {
    graph_view v = {0};
    const DeUiNodeGraph *g = graph_of(ui, e);
    v.rect = rect_of(ui, e);
    v.zoom = 1;
    if (g) {
        v.pan = (de_vec2){isfinite(g->pan.x) ? g->pan.x : 0, isfinite(g->pan.y) ? g->pan.y : 0};
        v.zoom = clamp_zoom(g, g->zoom);
        v.flags = g->flags;
    }
    f32 scale = ui->scale > 0 ? ui->scale : 1;
    v.k = v.zoom * scale;
    return v;
}
static de_vec2 to_screen(const graph_view *v, de_vec2 g) {
    return (de_vec2){v->rect.x + (g.x - v->pan.x) * v->k, v->rect.y + (g.y - v->pan.y) * v->k};
}
static de_vec2 from_screen(const graph_view *v, de_vec2 p) {
    return (de_vec2){v->pan.x + (p.x - v->rect.x) / v->k, v->pan.y + (p.y - v->rect.y) / v->k};
}
static de_vec4 screen_rect(const graph_view *v, de_vec4 g) {
    de_vec2 p = to_screen(v, (de_vec2){g.x, g.y});
    return (de_vec4){p.x, p.y, g.z * v->k, g.w * v->k};
}
static void set_view(de_ui *ui, de_entity e, de_vec2 pan, f32 zoom) {
    const DeUiNodeGraph *old = graph_of(ui, e);
    if (!old || !isfinite(pan.x) || !isfinite(pan.y))
        return;
    zoom = clamp_zoom(old, zoom);
    if (old->pan.x == pan.x && old->pan.y == pan.y && old->zoom == zoom)
        return;
    DeUiNodeGraph *g = de_entity_get(ui->world, e, ui->advanced->node_graph);
    g->pan = pan;
    g->zoom = zoom;
}
static void pan_by(de_ui *ui, de_entity e, de_vec2 physical_delta) {
    graph_view v = view_of(ui, e);
    set_view(ui, e, (de_vec2){v.pan.x - physical_delta.x / v.k, v.pan.y - physical_delta.y / v.k},
             v.zoom);
}

/* ---------- Source and geometry ---------- */
static u32 node_count(const de_ui_node_graph_source *src) {
    return src->node_count && src->node ? src->node_count(src->user) : 0;
}
static u32 edge_count(const de_ui_node_graph_source *src) {
    return src->edge_count && src->edge && src->node ? src->edge_count(src->user) : 0;
}
static de_ui_graph_node get_node(const de_ui_node_graph_source *src, u32 i) {
    de_ui_graph_node n = {0};
    src->node(src->user, i, &n);
    return n;
}
static de_ui_graph_edge get_edge(const de_ui_node_graph_source *src, u32 i) {
    de_ui_graph_edge ed = {0};
    src->edge(src->user, i, &ed);
    return ed;
}
static f32 node_width(const de_ui_graph_node *n) {
    return isfinite(n->width) && n->width > 0 ? n->width : DEFAULT_WIDTH;
}
static u32 rows_of(const de_ui_graph_node *n) {
    u32 rows = n->inputs > n->outputs ? n->inputs : n->outputs;
    return rows < MAX_ROWS ? rows : MAX_ROWS;
}
static u32 ports_of(const de_ui_graph_node *n, bool output) {
    u32 p = output ? n->outputs : n->inputs;
    return p < MAX_ROWS ? p : MAX_ROWS;
}
static de_vec4 node_rect_x(const de_ui_graph_node *node, f32 extra) {
    return (de_vec4){node->position.x, node->position.y, node_width(node),
                     HEADER + extra + ROW * (f32)rows_of(node) + FOOTER};
}
static de_vec2 port_position_x(const de_ui_graph_node *node, bool output, u32 port, f32 extra) {
    return (de_vec2){node->position.x + (output ? node_width(node) : 0),
                     node->position.y + HEADER + extra + ROW * (f32)port + ROW * .5f};
}
de_vec4 de_ui_node_graph_node_rect(const de_ui_graph_node *node) {
    return node ? node_rect_x(node, 0) : (de_vec4){0};
}
de_vec2 de_ui_node_graph_port_position(const de_ui_graph_node *node, bool output, u32 port) {
    return node ? port_position_x(node, output, port, 0) : (de_vec2){0};
}
/* How much taller than HEADER the node's header is (graph units): its wrapped title needs more
 * room (DENG-1379). Only nodes with a bound title label have any; the table is sorted. */
static f32 extra_of(const de_ui_graph_state *s, u32 index) {
    u32 lo = 0, hi = s ? s->hdr_count : 0;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (s->hdr_node[mid] == index)
            return s->hdr_extra[mid];
        if (s->hdr_node[mid] < index)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}
static de_vec4 node_rect_of(const de_ui_graph_state *s, const de_ui_graph_node *n, u32 index) {
    return node_rect_x(n, extra_of(s, index));
}
static de_vec2 port_of(const de_ui_graph_state *s, const de_ui_graph_node *n, u32 index,
                       bool output, u32 port) {
    return port_position_x(n, output, port, extra_of(s, index));
}
/* The graph points of both ends of an edge; false when it names a missing node or port. */
static bool edge_ends(const de_ui_graph_state *s, const de_ui_node_graph_source *src, u32 nodes,
                      const de_ui_graph_edge *ed, de_vec2 *from, de_vec2 *to) {
    if (ed->from_node >= nodes || ed->to_node >= nodes)
        return false;
    de_ui_graph_node a = get_node(src, ed->from_node), b = get_node(src, ed->to_node);
    if (ed->from_port >= ports_of(&a, true) || ed->to_port >= ports_of(&b, false))
        return false;
    *from = port_of(s, &a, ed->from_node, true, ed->from_port);
    *to = port_of(s, &b, ed->to_node, false, ed->to_port);
    return true;
}
/* A cubic bezier from an output (leaves to the right) to an input (enters from the left). */
typedef struct curve {
    de_vec2 p[4];
} curve;
static curve curve_of(de_vec2 from, de_vec2 to) {
    f32 dx = fabsf(to.x - from.x) * .5f;
    dx = dx > 40.f ? dx : 40.f;
    return (curve){{from, {from.x + dx, from.y}, {to.x - dx, to.y}, to}};
}
static de_vec4 curve_bounds(const curve *c) {
    f32 x0 = c->p[0].x, y0 = c->p[0].y, x1 = x0, y1 = y0;
    for (u32 i = 1; i < 4; ++i) {
        x0 = fminf(x0, c->p[i].x), y0 = fminf(y0, c->p[i].y);
        x1 = fmaxf(x1, c->p[i].x), y1 = fmaxf(y1, c->p[i].y);
    }
    return (de_vec4){x0, y0, x1 - x0, y1 - y0};
}
static de_vec2 curve_at(const curve *c, f32 t) {
    f32 u = 1 - t, a = u * u * u, b = 3 * u * u * t, d = 3 * u * t * t, f = t * t * t;
    return (de_vec2){a * c->p[0].x + b * c->p[1].x + d * c->p[2].x + f * c->p[3].x,
                     a * c->p[0].y + b * c->p[1].y + d * c->p[2].y + f * c->p[3].y};
}
/* Screen-space polyline of a graph-space curve: about 12 px per segment, 4 to 32 segments. */
static u32 polyline(const graph_view *v, const curve *c, de_vec2 *out) {
    f32 len = (sqrtf(dist2(c->p[0], c->p[1])) + sqrtf(dist2(c->p[1], c->p[2])) +
               sqrtf(dist2(c->p[2], c->p[3]))) *
              v->k;
    /* About one segment per 12 px; a curve only a few pixels long needs one or two. */
    f32 want = len / 12.f;
    u32 least = len < 24.f ? 1u : len < 48.f ? 2u : 4u;
    u32 n = want > (f32)CURVE_MAX ? CURVE_MAX : want < (f32)least ? least : (u32)want;
    for (u32 i = 0; i <= n; ++i)
        out[i] = to_screen(v, curve_at(c, (f32)i / (f32)n));
    return n;
}
static de_vec4 grow(de_vec4 r, f32 d) { return (de_vec4){r.x - d, r.y - d, r.z + 2 * d, r.w + 2 * d}; }

/* ---------- Hit testing ---------- */
static bool same_hit(de_ui_graph_hit a, de_ui_graph_hit b) {
    return a.kind == b.kind && a.node == b.node && a.port == b.port && a.edge == b.edge;
}
static de_ui_graph_hit hit_at(de_ui *ui, de_entity e, de_vec2 p, bool touch) {
    de_ui_graph_hit hit = no_hit();
    const de_ui_graph_state *s = state_const(ui, e);
    if (!s || !isfinite(p.x) || !isfinite(p.y))
        return hit;
    de_ui_node_graph_source src = s->source;
    u32 nodes = node_count(&src);
    graph_view v = view_of(ui, e);
    f32 scale = ui->scale > 0 ? ui->scale : 1;
    /* Ports first: the nearest within the radius (a later node wins a tie). */
    f32 port_r = (touch ? PORT_HIT_TOUCH : PORT_HIT_MOUSE) * scale, best = port_r * port_r;
    for (u32 i = 0; i < nodes; ++i) {
        de_ui_graph_node n = get_node(&src, i);
        de_vec4 r = screen_rect(&v, node_rect_of(s, &n, i));
        if (!inside(grow(r, port_r), p))
            continue;
        for (u32 side = 0; side < 2; ++side) {
            bool output = side == 1;
            for (u32 j = 0, count = ports_of(&n, output); j < count; ++j) {
                f32 d = dist2(to_screen(&v, port_of(s, &n, i, output, j)), p);
                if (d <= best) {
                    best = d;
                    hit = (de_ui_graph_hit){output ? DE_UI_GRAPH_HIT_OUTPUT : DE_UI_GRAPH_HIT_INPUT,
                                            i, j, NONE};
                }
            }
        }
    }
    if (hit.kind != DE_UI_GRAPH_HIT_NONE)
        return hit;
    for (u32 i = nodes; i-- > 0;) {
        de_ui_graph_node n = get_node(&src, i);
        if (inside(screen_rect(&v, node_rect_of(s, &n, i)), p))
            return (de_ui_graph_hit){DE_UI_GRAPH_HIT_NODE, i, NONE, NONE};
    }
    f32 edge_r = (touch ? EDGE_HIT_TOUCH : EDGE_HIT_MOUSE) * scale;
    best = edge_r * edge_r;
    for (u32 i = 0, edges = edge_count(&src); i < edges; ++i) {
        de_ui_graph_edge ed = get_edge(&src, i);
        de_vec2 a, b;
        if (!edge_ends(s, &src, nodes, &ed, &a, &b))
            continue;
        curve c = curve_of(a, b);
        if (!inside(grow(screen_rect(&v, curve_bounds(&c)), edge_r + 1), p))
            continue;
        de_vec2 pts[CURVE_MAX + 1];
        u32 n = polyline(&v, &c, pts);
        for (u32 j = 0; j < n; ++j) {
            f32 d = segment_dist2(p, pts[j], pts[j + 1]);
            if (d <= best) {
                best = d;
                hit = (de_ui_graph_hit){DE_UI_GRAPH_HIT_EDGE, NONE, NONE, i};
            }
        }
    }
    return hit;
}

/* ---------- Edits ---------- */
static bool reserve(de_ui *ui, u32 count) {
    de_ui_advanced *a = ui->advanced;
    if (count <= a->graph_scratch_capacity)
        return true;
    u32 cap = a->graph_scratch_capacity ? a->graph_scratch_capacity : 256;
    while (cap < count)
        cap = cap > 0x7FFFFFFFu ? count : cap * 2;
    u32 *p = DE_ALLOC(ui->alloc, (u64)cap * sizeof(u32), _Alignof(u32), DE_MEM_UI);
    if (!p)
        return false;
    if (a->graph_scratch)
        DE_FREE(ui->alloc, a->graph_scratch, (u64)a->graph_scratch_capacity * sizeof(u32));
    a->graph_scratch = p;
    a->graph_scratch_capacity = cap;
    return true;
}
/* The selected nodes, then the selected edges, into the scratch array. */
static bool gather(de_ui *ui, const de_ui_node_graph_source *src, bool edges, u32 *node_n,
                   u32 *edge_n) {
    u32 nodes = node_count(src), en = edges ? edge_count(src) : 0;
    *node_n = *edge_n = 0;
    if (!reserve(ui, nodes + en))
        return false;
    u32 *out = ui->advanced->graph_scratch;
    for (u32 i = 0; i < nodes; ++i)
        if (get_node(src, i).flags & DE_UI_GRAPH_NODE_SELECTED)
            out[(*node_n)++] = i;
    for (u32 i = 0; i < en; ++i)
        if (get_edge(src, i).flags & DE_UI_GRAPH_EDGE_SELECTED)
            out[*node_n + (*edge_n)++] = i;
    return true;
}
static void send(de_ui *ui, de_entity e, de_ui_graph_edit *edit) {
    const de_ui_graph_state *s = state_const(ui, e);
    if (!s || !s->source.edit)
        return;
    de_ui_node_graph_source src = s->source;
    src.edit(src.user, edit);
}
static void send_select(de_ui *ui, de_entity e, u32 op, const u32 *nodes, u32 node_n,
                        const u32 *edges, u32 edge_n, bool touch) {
    de_ui_graph_edit ed = {.kind = DE_UI_GRAPH_EDIT_SELECT,
                           .op = op,
                           .nodes = nodes,
                           .node_count = node_n,
                           .edges = edges,
                           .edge_count = edge_n,
                           .touch = touch};
    send(ui, e, &ed);
}
static void send_at(de_ui *ui, de_entity e, u32 kind, de_ui_graph_hit hit, de_vec2 physical,
                    bool touch) {
    graph_view v = view_of(ui, e);
    de_ui_graph_edit ed = {
        .kind = kind, .hit = hit, .position = from_screen(&v, physical), .touch = touch};
    send(ui, e, &ed);
}
static void send_move(de_ui *ui, de_entity e, u32 phase, de_vec2 delta) {
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    u32 single = s->press_hit.node, node_n = 0, edge_n = 0;
    const u32 *nodes = NULL;
    if (gather(ui, &src, false, &node_n, &edge_n) && node_n)
        nodes = ui->advanced->graph_scratch;
    else if (single != NONE)
        nodes = &single, node_n = 1;
    s = state_const(ui, e);
    de_ui_graph_edit ed = {.kind = DE_UI_GRAPH_EDIT_MOVE,
                           .phase = phase,
                           .nodes = nodes,
                           .node_count = node_n,
                           .delta = delta,
                           .total = s->move_total,
                           .touch = s->press_touch};
    send(ui, e, &ed);
}
/* Stop the gesture in progress: a node move is cancelled and a wire dropped without an edit.
 * With `lock` the rest of the pointer drag is ignored (after a pinch, Escape or a touch hold). */
static void abort_gesture(de_ui *ui, de_entity e, bool lock) {
    de_ui_graph_state *s = state_of(ui, e);
    u32 mode = s->mode;
    s->mode = MODE_NONE;
    s->press_button = 0;
    s->lock = lock;
    s->last_tap_valid = false;
    if (mode == MODE_MOVE)
        send_move(ui, e, DE_UI_GRAPH_MOVE_CANCEL, (de_vec2){0});
}
static bool is_touch(de_ui *ui) {
    const de_ui_pointer_state *p = &ui->widgets->pointer;
    if (p->external)
        return p->last.kind == DE_UI_POINTER_TOUCH;
    de_touch t;
    return ui->desc.input && de_touch_primary(ui->desc.input, &t);
}

/* ---------- Wiring ---------- */
static de_ui_graph_edge proposed(de_ui_graph_hit from, de_ui_graph_hit to) {
    de_ui_graph_edge ed = {.from_node = NONE, .from_port = NONE, .to_node = NONE, .to_port = NONE};
    de_ui_graph_hit out = from.kind == DE_UI_GRAPH_HIT_OUTPUT ? from : to;
    de_ui_graph_hit in = from.kind == DE_UI_GRAPH_HIT_OUTPUT ? to : from;
    if (out.kind == DE_UI_GRAPH_HIT_OUTPUT)
        ed.from_node = out.node, ed.from_port = out.port;
    if (in.kind == DE_UI_GRAPH_HIT_INPUT)
        ed.to_node = in.node, ed.to_port = in.port;
    return ed;
}
static bool can_connect(const de_ui_node_graph_source *src, de_ui_graph_hit from,
                        de_ui_graph_hit to) {
    bool opposite = (from.kind == DE_UI_GRAPH_HIT_OUTPUT && to.kind == DE_UI_GRAPH_HIT_INPUT) ||
                    (from.kind == DE_UI_GRAPH_HIT_INPUT && to.kind == DE_UI_GRAPH_HIT_OUTPUT);
    if (!opposite)
        return false;
    de_ui_graph_edge ed = proposed(from, to);
    if (src->can_connect)
        return src->can_connect(src->user, &ed);
    return ed.from_node != ed.to_node;
}
static void wire_track(de_ui *ui, de_entity e, de_vec2 at) {
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    de_ui_graph_hit from = s->wire_from;
    de_ui_graph_hit target = hit_at(ui, e, at, s->press_touch);
    bool port = target.kind == DE_UI_GRAPH_HIT_INPUT || target.kind == DE_UI_GRAPH_HIT_OUTPUT;
    bool valid = port && can_connect(&src, from, target);
    de_ui_graph_state *w = state_of(ui, e);
    w->wire_end = at;
    w->wire_target = port ? target : no_hit();
    w->wire_valid = valid;
}
static void wire_start(de_ui *ui, de_entity e, de_vec2 at) {
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    de_ui_graph_hit hit = s->press_hit, from = hit;
    if (hit.kind == DE_UI_GRAPH_HIT_INPUT) {
        /* A connected input gives up its (last) edge and the wire follows from that output. */
        u32 found = NONE;
        de_ui_graph_edge edge = {0};
        for (u32 i = 0, n = edge_count(&src); i < n; ++i) {
            de_ui_graph_edge ed = get_edge(&src, i);
            if (ed.to_node == hit.node && ed.to_port == hit.port)
                found = i, edge = ed;
        }
        if (found != NONE) {
            u32 index = found;
            de_ui_graph_edit ed = {.kind = DE_UI_GRAPH_EDIT_DISCONNECT,
                                   .edges = &index,
                                   .edge_count = 1,
                                   .edge = edge,
                                   .touch = s->press_touch};
            send(ui, e, &ed);
            from = (de_ui_graph_hit){DE_UI_GRAPH_HIT_OUTPUT, edge.from_node, edge.from_port, NONE};
        }
    }
    de_ui_graph_state *w = state_of(ui, e);
    w->wire_from = from;
    w->mode = MODE_WIRE;
    wire_track(ui, e, at);
}
static void wire_end(de_ui *ui, de_entity e, de_vec2 at) {
    wire_track(ui, e, at);
    const de_ui_graph_state *s = state_const(ui, e);
    graph_view v = view_of(ui, e);
    de_ui_graph_edit ed = {.touch = s->press_touch, .position = from_screen(&v, at)};
    if (s->wire_valid) {
        ed.kind = DE_UI_GRAPH_EDIT_CONNECT;
        ed.edge = proposed(s->wire_from, s->wire_target);
        ed.hit = s->wire_target;
    } else {
        ed.kind = DE_UI_GRAPH_EDIT_DROP_WIRE;
        ed.edge = proposed(s->wire_from, no_hit());
        ed.hit = s->wire_target;
    }
    send(ui, e, &ed);
}

/* ---------- Pointer drag (left button, touch and pen through the shared route) ---------- */
static void press(de_ui *ui, de_entity e, de_vec2 at) {
    de_ui_advanced *a = ui->advanced;
    bool touch = is_touch(ui);
    if (de_ui_focused(ui).bits != e.bits)
        de_ui_set_focus(ui, e);
    de_ui_graph_hit hit = hit_at(ui, e, at, touch);
    de_ui_graph_state *s = state_of(ui, e);
    u32 flags = graph_of(ui, e)->flags;
    s->press_touch = touch;
    s->press_at = s->last_at = at;
    s->press_time = a->time;
    s->press_hit = hit;
    s->dragged = s->press_kept = s->held_context = s->wire_valid = s->lock = false;
    s->move_total = (de_vec2){0};
    s->wire_target = no_hit();
    bool toggle_mode = touch && (flags & DE_UI_GRAPH_TOUCH_TOGGLE);
    s->press_double = !toggle_mode && s->last_tap_valid && same_hit(s->last_tap, hit) &&
                      a->time - s->last_tap_time <= DOUBLE_PRESS;
    if (s->press_double)
        s->last_tap_valid = false;
    bool shift, ctrl;
    modifiers(ui, &shift, &ctrl);
    u32 op = ctrl ? DE_UI_GRAPH_SELECT_TOGGLE : shift ? DE_UI_GRAPH_SELECT_ADD
                                                      : DE_UI_GRAPH_SELECT_SET;
    s->select_op = op;
    if (!touch && ui->desc.input && de_key_down(ui->desc.input, DE_KEY_SPACE)) {
        s->mode = MODE_PAN;
        return;
    }
    bool read_only = (flags & DE_UI_GRAPH_READ_ONLY) != 0;
    u32 kind = hit.kind;
    if ((kind == DE_UI_GRAPH_HIT_INPUT || kind == DE_UI_GRAPH_HIT_OUTPUT) && !read_only) {
        s->mode = MODE_PENDING_WIRE;
        return;
    }
    if (kind == DE_UI_GRAPH_HIT_INPUT || kind == DE_UI_GRAPH_HIT_OUTPUT || kind == DE_UI_GRAPH_HIT_NODE) {
        u32 node = hit.node;
        s->mode = MODE_PENDING_NODE;
        if (toggle_mode) {
            s->press_kept = true; /* the release toggles it */
            return;
        }
        de_ui_node_graph_source src = s->source;
        bool selected = node < node_count(&src) &&
                        (get_node(&src, node).flags & DE_UI_GRAPH_NODE_SELECTED);
        if (op == DE_UI_GRAPH_SELECT_SET && selected) {
            state_of(ui, e)->press_kept = true; /* keep the selection so a drag moves all of it */
            return;
        }
        send_select(ui, e, op, &node, 1, NULL, 0, touch);
        return;
    }
    if (kind == DE_UI_GRAPH_HIT_EDGE) {
        u32 edge = hit.edge;
        s->mode = MODE_PENDING_EDGE;
        send_select(ui, e, op, NULL, 0, &edge, 1, touch);
        return;
    }
    s->mode = MODE_PENDING_EMPTY;
}
static void drag_to(de_ui *ui, de_entity e, de_vec2 at) {
    de_ui_graph_state *s = state_of(ui, e);
    f32 scale = ui->scale > 0 ? ui->scale : 1;
    if (!s->dragged) {
        f32 slop = (s->press_touch ? TOUCH_SLOP : MOUSE_SLOP) * scale;
        if (dist2(at, s->press_at) <= slop * slop)
            return;
        s->dragged = true;
        s->last_tap_valid = false;
    }
    u32 flags = graph_of(ui, e)->flags;
    bool read_only = (flags & DE_UI_GRAPH_READ_ONLY) != 0;
    switch (s->mode) {
    case MODE_PENDING_NODE:
        if (read_only) {
            s->mode = s->press_touch ? MODE_PAN : MODE_NONE;
            drag_to(ui, e, at);
            return;
        }
        s->mode = MODE_MOVE;
        {
            graph_view v = view_of(ui, e);
            de_vec2 d = {(at.x - s->last_at.x) / v.k, (at.y - s->last_at.y) / v.k};
            s->move_total = d;
            s->last_at = at;
            send_move(ui, e, DE_UI_GRAPH_MOVE_BEGIN, d);
        }
        return;
    case MODE_MOVE: {
        graph_view v = view_of(ui, e);
        de_vec2 d = {(at.x - s->last_at.x) / v.k, (at.y - s->last_at.y) / v.k};
        if (d.x == 0 && d.y == 0)
            return;
        s->move_total.x += d.x;
        s->move_total.y += d.y;
        s->last_at = at;
        send_move(ui, e, DE_UI_GRAPH_MOVE_UPDATE, d);
        return;
    }
    case MODE_PENDING_WIRE:
        wire_start(ui, e, at);
        return;
    case MODE_WIRE:
        wire_track(ui, e, at);
        return;
    case MODE_PENDING_EMPTY:
        s->mode = s->press_touch && !(flags & DE_UI_GRAPH_TOUCH_MARQUEE) ? MODE_PAN : MODE_MARQUEE;
        drag_to(ui, e, at);
        return;
    case MODE_PENDING_EDGE:
        s->mode = s->press_touch ? MODE_PAN : MODE_NONE;
        if (s->mode == MODE_PAN)
            drag_to(ui, e, at);
        return;
    case MODE_PAN: {
        de_vec2 d = {at.x - s->last_at.x, at.y - s->last_at.y};
        s->last_at = at;
        pan_by(ui, e, d);
        return;
    }
    case MODE_MARQUEE:
        s->last_at = at;
        return;
    default:
        return;
    }
}
static de_vec4 marquee_rect(const de_ui_graph_state *s) {
    f32 x0 = fminf(s->press_at.x, s->last_at.x), y0 = fminf(s->press_at.y, s->last_at.y);
    return (de_vec4){x0, y0, fabsf(s->last_at.x - s->press_at.x),
                     fabsf(s->last_at.y - s->press_at.y)};
}
static void marquee_select(de_ui *ui, de_entity e) {
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    de_vec4 m = marquee_rect(s);
    bool touch = s->press_touch;
    u32 op = s->select_op, nodes = node_count(&src), count = 0;
    if (!reserve(ui, nodes))
        return;
    graph_view v = view_of(ui, e);
    u32 *out = ui->advanced->graph_scratch;
    for (u32 i = 0; i < nodes; ++i) {
        de_ui_graph_node n = get_node(&src, i);
        if (overlap(screen_rect(&v, node_rect_of(s, &n, i)), m))
            out[count++] = i;
    }
    if (count || op == DE_UI_GRAPH_SELECT_SET)
        send_select(ui, e, op, out, count, NULL, 0, touch);
}
static void release(de_ui *ui, de_entity e, de_vec2 at) {
    de_ui_graph_state *s = state_of(ui, e);
    if (s->mode != MODE_NONE && s->mode != MODE_MARQUEE && s->mode != MODE_WIRE &&
        s->mode != MODE_PENDING_WIRE)
        drag_to(ui, e, at);
    s = state_of(ui, e);
    u32 mode = s->mode;
    bool touch = s->press_touch, dragged = s->dragged;
    de_ui_graph_hit hit = s->press_hit;
    if (mode == MODE_MARQUEE)
        s->last_at = at;
    switch (mode) {
    case MODE_PENDING_NODE:
        if (s->press_kept) {
            u32 node = hit.node;
            bool toggle = touch && (graph_of(ui, e)->flags & DE_UI_GRAPH_TOUCH_TOGGLE);
            send_select(ui, e, toggle ? DE_UI_GRAPH_SELECT_TOGGLE : DE_UI_GRAPH_SELECT_SET, &node,
                        1, NULL, 0, touch);
        }
        break;
    case MODE_MOVE:
        send_move(ui, e, DE_UI_GRAPH_MOVE_END, (de_vec2){0});
        break;
    case MODE_PENDING_WIRE:
        if (dist2(at, s->press_at) > 0 && !same_hit(hit_at(ui, e, at, touch), hit)) {
            wire_start(ui, e, at);
            wire_end(ui, e, at);
        }
        break;
    case MODE_WIRE:
        wire_end(ui, e, at);
        break;
    case MODE_PENDING_EMPTY:
        if (s->select_op == DE_UI_GRAPH_SELECT_SET)
            send_select(ui, e, DE_UI_GRAPH_SELECT_SET, NULL, 0, NULL, 0, touch);
        break;
    case MODE_MARQUEE:
        marquee_select(ui, e);
        break;
    default:
        break;
    }
    s = state_of(ui, e);
    if (!dragged && mode != MODE_PAN) {
        if (s->press_double) {
            s->last_tap_valid = false;
            send_at(ui, e, DE_UI_GRAPH_EDIT_ACTIVATE, hit, s->press_at, touch);
        } else {
            s->last_tap_valid = true;
            s->last_tap = hit;
            s->last_tap_time = s->press_time;
        }
    }
    s = state_of(ui, e);
    s->mode = MODE_NONE;
    s->press_double = false;
}
bool de_ui__graph_drag(de_ui *ui, de_entity e, de_vec2 at, de_ui_drag_phase phase) {
    de_ui_advanced *a = ui->advanced;
    if (!a || !a->node_graph.id || !de_entity_has(ui->world, e, a->node_graph))
        return false;
    /* Every phase is handled, so a release never reaches submit or CLICK. */
    if (!ensure(ui, e))
        return true;
    if (phase == DE_UI__DRAG_CANCEL) {
        abort_gesture(ui, e, false);
        return true;
    }
    if (!de_ui__widget_enabled(ui, e))
        return true;
    if (phase == DE_UI__DRAG_BEGIN) {
        if (state_const(ui, e)->press_button)
            return true; /* a middle or right button pan owns the gesture */
        press(ui, e, at);
        return true;
    }
    de_ui_graph_state *s = state_of(ui, e);
    if (s->lock || s->pinching || s->press_button) {
        if (phase == DE_UI__DRAG_END && !s->pinching) {
            s->lock = false;
            s->mode = MODE_NONE;
        }
        return true;
    }
    if (phase == DE_UI__DRAG_MOVE)
        drag_to(ui, e, at);
    else
        release(ui, e, at);
    return true;
}

/* ---------- Frame: wheel, middle and right buttons, pinch, touch hold and keys ---------- */
static de_vec2 touch_physical(de_ui *ui, const de_touch *t) {
    de_vec2 p = t->position_pt;
    if (ui->desc.window.id) {
        u32 lw = 0, lh = 0, pw = 0, ph = 0;
        de_window_size_points(ui->desc.window, &lw, &lh);
        de_window_size_pixels(ui->desc.window, &pw, &ph);
        if (lw && lh) {
            p.x *= (f32)pw / (f32)lw;
            p.y *= (f32)ph / (f32)lh;
        }
    }
    return de_ui__screen_pointer(ui, p);
}
static bool touch_live(const de_touch *t) {
    return t->phase != DE_INPUT_TOUCH_ENDED && t->phase != DE_INPUT_TOUCH_CANCELED;
}
static void pinch(de_ui *ui, de_entity e, de_input *in) {
    const de_ui_graph_state *s = state_const(ui, e);
    graph_view v = view_of(ui, e);
    de_touch t[2];
    if (s->pinching) {
        bool ok = de_touch_find(in, s->finger_device[0], s->finger[0], &t[0]) &&
                  de_touch_find(in, s->finger_device[1], s->finger[1], &t[1]) &&
                  touch_live(&t[0]) && touch_live(&t[1]);
        if (!ok) {
            state_of(ui, e)->pinching = false;
            return;
        }
    } else {
        u32 found = 0;
        for (u32 i = 0, n = de_touch_count(in); i < n && found < 2; ++i)
            if (de_touch_at(in, i, &t[found]) && touch_live(&t[found]))
                ++found;
        if (found < 2)
            return;
        de_vec2 p0 = touch_physical(ui, &t[0]), p1 = touch_physical(ui, &t[1]);
        bool ours = ui->widgets->pointer.captured.bits == e.bits;
        if (!ours && !(inside(v.rect, p0) && inside(v.rect, p1)))
            return;
        abort_gesture(ui, e, ours);
        de_vec2 mid = {(p0.x + p1.x) * .5f, (p0.y + p1.y) * .5f};
        de_ui_graph_state *w = state_of(ui, e);
        w->pinching = true;
        w->finger[0] = t[0].id, w->finger[1] = t[1].id;
        w->finger_device[0] = t[0].device, w->finger_device[1] = t[1].device;
        w->pinch_dist = fmaxf(sqrtf(dist2(p0, p1)), 1.f);
        w->pinch_zoom = v.zoom;
        w->pinch_graph = from_screen(&v, mid);
        return;
    }
    de_vec2 p0 = touch_physical(ui, &t[0]), p1 = touch_physical(ui, &t[1]);
    de_vec2 mid = {(p0.x + p1.x) * .5f, (p0.y + p1.y) * .5f};
    f32 d = fmaxf(sqrtf(dist2(p0, p1)), 1.f);
    const DeUiNodeGraph *g = graph_of(ui, e);
    f32 zoom = clamp_zoom(g, s->pinch_zoom * d / s->pinch_dist);
    f32 k = zoom * (ui->scale > 0 ? ui->scale : 1);
    /* The graph point that was under the midpoint stays under it. */
    de_vec2 pan = {s->pinch_graph.x - (mid.x - v.rect.x) / k,
                   s->pinch_graph.y - (mid.y - v.rect.y) / k};
    set_view(ui, e, pan, zoom);
}
static de_vec2 mouse_physical(de_ui *ui) {
    const de_ui_pointer_state *p = &ui->widgets->pointer;
    de_vec2 at = p->position;
    if (p->root.bits) {
        de_vec4 r = rect_of(ui, p->root);
        at.x += r.x, at.y += r.y;
    }
    return at;
}
static void mouse(de_ui *ui, de_entity e, de_input *in) {
    graph_view v = view_of(ui, e);
    de_vec2 at = mouse_physical(ui);
    bool over = ui->widgets->pointer.hovered.bits == e.bits && inside(v.rect, at);
    de_vec2 wheel = de_mouse_wheel(in);
    if (over && (wheel.x != 0 || wheel.y != 0) && isfinite(wheel.x) && isfinite(wheel.y)) {
        bool shift, ctrl;
        modifiers(ui, &shift, &ctrl);
        if ((v.flags & DE_UI_GRAPH_WHEEL_PANS) && !ctrl)
            set_view(ui, e,
                     (de_vec2){v.pan.x - wheel.x * WHEEL_PAN / v.zoom,
                               v.pan.y - wheel.y * WHEEL_PAN / v.zoom},
                     v.zoom);
        else
            de_ui_node_graph_zoom_at(ui, e, at, v.zoom * powf(WHEEL_ZOOM, wheel.y));
    }
    const de_ui_graph_state *s = state_const(ui, e);
    if (s->press_button) {
        de_mouse_button b = s->press_button == 1 ? DE_MOUSE_MIDDLE : DE_MOUSE_RIGHT;
        de_ui_graph_state *w = state_of(ui, e);
        if (de_mouse_down(in, b)) {
            f32 slop = MOUSE_SLOP * (ui->scale > 0 ? ui->scale : 1);
            if (!w->dragged && dist2(at, w->press_at) > slop * slop)
                w->dragged = true;
            if (w->dragged) {
                de_vec2 d = {at.x - w->last_at.x, at.y - w->last_at.y};
                w->last_at = at;
                pan_by(ui, e, d);
            }
            return;
        }
        bool context = w->press_button == 2 && !w->dragged;
        de_vec2 p = w->press_at;
        w->press_button = 0;
        if (context)
            send_at(ui, e, DE_UI_GRAPH_EDIT_CONTEXT, hit_at(ui, e, p, false), p, false);
        return;
    }
    if (!over || s->mode != MODE_NONE || ui->widgets->pointer.captured.bits)
        return;
    u32 button = de_mouse_pressed(in, DE_MOUSE_MIDDLE) ? 1u
                 : de_mouse_pressed(in, DE_MOUSE_RIGHT) ? 2u
                                                        : 0u;
    if (!button)
        return;
    de_ui_graph_state *w = state_of(ui, e);
    w->press_button = button;
    w->press_at = w->last_at = at;
    w->dragged = false;
    w->last_tap_valid = false;
    if (de_ui_focused(ui).bits != e.bits)
        de_ui_set_focus(ui, e);
}
static void keys(de_ui *ui, de_entity e, de_input *in) {
    if (de_ui_focused(ui).bits != e.bits)
        return;
    const de_ui_graph_state *s = state_const(ui, e);
    if (de_key_pressed(in, DE_KEY_ESCAPE) && (s->mode != MODE_NONE || s->press_button))
        abort_gesture(ui, e, ui->widgets->pointer.captured.bits == e.bits);
    s = state_const(ui, e);
    if (s->mode != MODE_NONE || s->press_button)
        return;
    bool shift, ctrl;
    modifiers(ui, &shift, &ctrl);
    if ((de_key_pressed(in, DE_KEY_DELETE) || de_key_pressed(in, DE_KEY_BACKSPACE)) &&
        !(graph_of(ui, e)->flags & DE_UI_GRAPH_READ_ONLY))
        (void)de_ui_node_graph_delete_selection(ui, e);
    if (ctrl && de_key_pressed(in, DE_KEY_A)) {
        de_ui_node_graph_source src = state_const(ui, e)->source;
        u32 n = node_count(&src);
        if (!reserve(ui, n))
            return;
        for (u32 i = 0; i < n; ++i)
            ui->advanced->graph_scratch[i] = i;
        send_select(ui, e, DE_UI_GRAPH_SELECT_SET, ui->advanced->graph_scratch, n, NULL, 0,
                    false);
    }
}
void de_ui__graph_frame(de_ui *ui, de_entity e) {
    de_input *in = ui->desc.input;
    if (!in || !ensure(ui, e))
        return;
    if (!de_ui__widget_enabled(ui, e)) {
        if (state_const(ui, e)->mode != MODE_NONE || state_const(ui, e)->press_button)
            abort_gesture(ui, e, false);
        return;
    }
    de_ui_graph_state *s = state_of(ui, e);
    bool captured = ui->widgets->pointer.captured.bits == e.bits;
    if (s->lock && !captured && !s->pinching)
        s->lock = false;
    /* A touch held still for 0.5 s on the canvas: CONTEXT, and the rest of the drag is ignored. */
    if (s->press_touch && captured && !s->dragged && !s->held_context && !s->lock &&
        !s->pinching && s->mode != MODE_NONE && s->mode != MODE_PAN &&
        ui->advanced->time - s->press_time >= HOLD_CONTEXT) {
        de_ui_graph_hit hit = s->press_hit;
        de_vec2 p = s->press_at;
        abort_gesture(ui, e, true);
        state_of(ui, e)->held_context = true;
        send_at(ui, e, DE_UI_GRAPH_EDIT_CONTEXT, hit, p, true);
    }
    pinch(ui, e, in);
    if (!ui->widgets->pointer.external)
        mouse(ui, e, in);
    keys(ui, e, in);
}

/* ---------- Prepare: tag, focus, clip and the title labels ---------- */
static f32 label_bind(de_ui *ui, de_entity e, de_entity label, u32 index,
                       const de_ui_graph_node *n, const graph_view *v, const de_text_style *font,
                       u32 generation, const de_ui_node_graph_source *src) {
    const de_ui_graph_label *gl = de_entity_get_const(ui->world, label, ui->advanced->graph_label);
    if (!gl)
        return 0;
    if (gl->node != index || gl->generation != generation) {
        char text[sizeof(((DeUiText *)0)->text)];
        text[0] = '\0';
        src->title(src->user, index, text, (u32)sizeof text);
        text[sizeof text - 1] = '\0';
        const DeUiText *old = de_entity_get_const(ui->world, label, ui->ids.text);
        if (old && strcmp(old->text, text)) {
            DeUiText *t = de_entity_get(ui->world, label, ui->ids.text);
            memcpy(t->text, text, strlen(text) + 1);
        }
        de_ui_graph_label *w = de_entity_get(ui->world, label, ui->advanced->graph_label);
        w->node = index;
        w->generation = generation;
    }
    f32 base = font->size_px > 0 && isfinite(font->size_px) ? font->size_px : LABEL_FONT;
    const DeUiText *old = de_entity_get_const(ui->world, label, ui->ids.text);
    if (old && old->style.size_px != base * v->zoom) {
        DeUiText *t = de_entity_get(ui->world, label, ui->ids.text);
        t->style = *font;
        t->style.size_px = base * v->zoom;
        if (!(t->style.color.w > 0)) {
            t->style.color = (de_vec4){.92f, .94f, 1, 1};
            de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, "ui_graph_title", NULL, NULL,
                                      &t->style.color);
        }
    }
    /* The title is as tall as its text (DENG-1379): the line height at this zoom, or every wrapped
     * line. Anchor offsets are layout pixels, so the metrics use scale 1. */
    f32 title_w = (node_width(n) - 16) * v->zoom, title_h = (HEADER - 8) * v->zoom;
    const DeUiText *shown = de_entity_get_const(ui->world, label, ui->ids.text);
    if (shown && ui->desc.text && shown->style.font.id) {
        de_ui_text_metrics m = {0};
        de_ui_text_measure_desc md = {.utf8 = {shown->text, strlen(shown->text)},
                                      .style = &shown->style,
                                      .align = shown->align,
                                      .wrap_width = title_w,
                                      .scale = 1,
                                      .direction = de_ui_node_is_rtl(ui, label) ? DE_DIR_RTL
                                                                                : DE_DIR_AUTO};
        if (de_ui_measure_text(ui, &md, NULL, 0, &m) == DE_OK && isfinite(m.size.y) &&
            m.size.y > title_h)
            title_h = m.size.y;
    } else if (shown && shown->style.size_px * 1.25f > title_h && isfinite(shown->style.size_px))
        title_h = shown->style.size_px * 1.25f;
    de_vec2 o = {(n->position.x + 8 - v->pan.x) * v->zoom,
                 (n->position.y + 4 - v->pan.y) * v->zoom};
    DeUiAnchor want = {.offset_min = o,
                       .offset_max = {o.x + title_w, o.y + title_h}};
    const DeUiAnchor *an = de_entity_get_const(ui->world, label, ui->ids.anchor);
    if (an && memcmp(an, &want, sizeof want)) {
        DeUiAnchor *w = de_entity_get(ui->world, label, ui->ids.anchor);
        *w = want;
    }
    const DeUiNode *node = de_entity_get_const(ui->world, label, ui->ids.node);
    if (node && node->display != DE_UI_FLEX) {
        DeUiNode *w = de_entity_get(ui->world, label, ui->ids.node);
        w->display = DE_UI_FLEX;
    }
    (void)e;
    /* The header must hold the title with the same 4 units above and below it. */
    f32 need = title_h / v->zoom + 8;
    /* A fraction of a unit (one line of text a little taller than its slot) leaves the geometry
     * alone; whole units keep the node rect and port positions stable under zoom. */
    return need > HEADER + 1.f ? ceilf(need - HEADER) : 0;
}
static de_entity label_spawn(de_ui *ui, de_entity e, const de_text_style *font) {
    de_entity c = de_ui__advanced_node(ui, e, 0, 0);
    if (!c.bits)
        return c;
    DeUiNode *n = de_entity_get(ui->world, c, ui->ids.node);
    n->clip = true;
    DeUiText *t = de_entity_add(ui->world, c, ui->ids.text);
    if (t)
        *t = (DeUiText){.style = *font};
    (void)de_entity_add(ui->world, c, ui->ids.anchor);
    /* Text is auto-tagged as a label widget; presses on a title must still reach the canvas. */
    (void)de_entity_add(ui->world, c, ui->widgets->pointer_ignore);
    de_ui_graph_label *gl = de_entity_add(ui->world, c, ui->advanced->graph_label);
    if (gl)
        *gl = (de_ui_graph_label){.owner = e, .node = NONE};
    return c;
}
static void labels(de_ui *ui, de_entity e) {
    de_entity pool[DE_UI_GRAPH_LABEL_MAX];
    u32 have = 0, used = 0;
    for (de_entity c = de_entity_children_first(ui->world, e); c.bits && have < DE_UI_GRAPH_LABEL_MAX;
         c = de_entity_children_next(ui->world, c)) {
        const de_ui_graph_label *gl = de_entity_get_const(ui->world, c, ui->advanced->graph_label);
        if (gl && gl->owner.bits == e.bits)
            pool[have++] = c;
    }
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    u32 generation = s->generation;
    graph_view v = view_of(ui, e);
    de_text_style font = font_of(ui, e);
    u32 hdr_node[DE_UI_GRAPH_LABEL_MAX], hdr_n = 0;
    f32 hdr_extra[DE_UI_GRAPH_LABEL_MAX];
    if (src.title && v.zoom >= LOD_DETAIL && v.rect.z > 0 && v.rect.w > 0) {
        for (u32 i = 0, n = node_count(&src); i < n && used < DE_UI_GRAPH_LABEL_MAX; ++i) {
            de_ui_graph_node node = get_node(&src, i);
            if (!overlap(screen_rect(&v, de_ui_node_graph_node_rect(&node)), v.rect))
                continue;
            if (used == have) {
                de_entity c = label_spawn(ui, e, &font);
                if (!c.bits)
                    break;
                pool[have++] = c;
            }
            f32 extra = label_bind(ui, e, pool[used++], i, &node, &v, &font, generation, &src);
            if (extra > 0 && isfinite(extra) && hdr_n < DE_UI_GRAPH_LABEL_MAX) {
                hdr_node[hdr_n] = i;
                hdr_extra[hdr_n++] = extra;
            }
        }
    }
    for (u32 i = used; i < have; ++i) {
        const DeUiNode *node = de_entity_get_const(ui->world, pool[i], ui->ids.node);
        if (node && node->display != DE_UI_NONE) {
            DeUiNode *w = de_entity_get(ui->world, pool[i], ui->ids.node);
            w->display = DE_UI_NONE;
        }
    }
    de_ui_graph_state *w = state_of(ui, e);
    if (w) {
        w->stats.labels = used;
        memcpy(w->hdr_node, hdr_node, hdr_n * sizeof *hdr_node);
        memcpy(w->hdr_extra, hdr_extra, hdr_n * sizeof *hdr_extra);
        w->hdr_count = hdr_n;
    }
}
void de_ui__graph_prepare(de_ui *ui, de_entity e) {
    de_ui__advanced_tag(ui, e, DE_UI_WIDGET_NODE_GRAPH);
    if (!de_entity_has(ui->world, e, ui->widgets->focusable))
        de_entity_add(ui->world, e, ui->widgets->focusable);
    if (!ensure(ui, e))
        return;
    const DeUiNode *root = de_entity_get_const(ui->world, e, ui->ids.node);
    if (!root)
        return;
    if (!root->clip) {
        DeUiNode *w = de_entity_get(ui->world, e, ui->ids.node);
        w->clip = true;
    }
    labels(ui, e);
}

/* ---------- Drawing: solid quads and anti-aliased segments, culled, within a quad budget ---- */
typedef struct graph_draw {
    de_ui_draw_emitter *em;
    u32 quads, limit;
    bool truncated;
    struct graph_palette *pal;
    const de_ui_graph_state *state;
} graph_draw;
/* The header height in graph units: HEADER, or taller when the node's wrapped title needs it
 * (DENG-1379). The ports and the node body start below it (DENG-1383). */
static f32 header_of(const graph_draw *d, u32 index) {
    return HEADER + extra_of(d->state, index);
}
/* Colours, read from the stylesheet once per draw (default_style.toml, node_graph classes
 * ui_graph_*). The values here are the fallbacks when no sheet sets them. */
typedef struct graph_palette {
    de_vec4 canvas, grid, node, header, border, selected, hot, error, port_in, port_out, port_line,
        edge, wire, wire_valid, wire_invalid, marquee_fill, marquee_line, title;
} graph_palette;
static void style_color(de_ui *ui, const char *cls, de_vec4 *bg, de_vec4 *line, de_vec4 *text) {
    de_ui__style_class_colors(ui, DE_UI_WIDGET_NODE_GRAPH, cls, bg, line, text);
}
static void load_palette(de_ui *ui, graph_palette *p) {
    *p = (graph_palette){.canvas = {.08f, .085f, .1f, 1},
                         .grid = {1, 1, 1, .05f},
                         .node = {.13f, .14f, .17f, .96f},
                         .header = {.25f, .35f, .55f, 1},
                         .border = {.3f, .32f, .38f, 1},
                         .selected = {.95f, .75f, .3f, 1},
                         .hot = {.6f, .65f, .75f, 1},
                         .error = {.95f, .3f, .3f, 1},
                         .port_in = {.55f, .7f, .95f, 1},
                         .port_out = {.55f, .85f, .55f, 1},
                         .port_line = {.1f, .1f, .12f, 1},
                         .edge = {.7f, .74f, .82f, .9f},
                         .wire = {.85f, .88f, .95f, 1},
                         .wire_valid = {.35f, .9f, .45f, 1},
                         .wire_invalid = {.95f, .3f, .3f, 1},
                         .marquee_fill = {.45f, .65f, 1, .12f},
                         .marquee_line = {.45f, .65f, 1, .8f},
                         .title = {.92f, .94f, 1, 1}};
    style_color(ui, "ui_graph_canvas", &p->canvas, &p->grid, NULL);
    style_color(ui, "ui_graph_node", &p->node, &p->border, NULL);
    style_color(ui, "ui_graph_header", &p->header, NULL, NULL);
    style_color(ui, "ui_graph_selected", &p->selected, NULL, NULL);
    style_color(ui, "ui_graph_hot", NULL, &p->hot, NULL);
    style_color(ui, "ui_graph_error", NULL, &p->error, NULL);
    style_color(ui, "ui_graph_port_in", &p->port_in, &p->port_line, NULL);
    style_color(ui, "ui_graph_port_out", &p->port_out, NULL, NULL);
    style_color(ui, "ui_graph_edge", &p->edge, NULL, NULL);
    style_color(ui, "ui_graph_wire", &p->wire, NULL, NULL);
    style_color(ui, "ui_graph_wire_valid", &p->wire_valid, NULL, NULL);
    style_color(ui, "ui_graph_wire_invalid", &p->wire_invalid, NULL, NULL);
    style_color(ui, "ui_graph_marquee", &p->marquee_fill, &p->marquee_line, NULL);
    style_color(ui, "ui_graph_title", NULL, NULL, &p->title);
}
static bool room(graph_draw *d, u32 n) {
    if (d->quads + n > d->limit) {
        d->truncated = true;
        return false;
    }
    d->quads += n;
    return true;
}
static void quad(graph_draw *d, de_vec4 r, de_vec4 fill, de_vec4 border, f32 bw, f32 radius) {
    if (room(d, 1))
        de_ui__emit_rect(d->em, r, fill, border, bw, radius);
}
static void line(graph_draw *d, de_vec2 a, de_vec2 b, f32 width, de_vec4 color) {
    if (room(d, 1))
        (void)de_ui__emit_line(d->em, a, b, width, color);
}
static void draw_curve(graph_draw *d, const graph_view *v, const curve *c, f32 width,
                       de_vec4 color) {
    de_vec2 pts[CURVE_MAX + 1];
    u32 n = polyline(v, c, pts);
    for (u32 i = 0; i < n && !d->truncated; ++i)
        line(d, pts[i], pts[i + 1], width, color);
}
static void draw_grid(graph_draw *d, const DeUiNodeGraph *g, const graph_view *v) {
    f32 spacing = isfinite(g->grid_spacing) && g->grid_spacing > 0 ? g->grid_spacing : 32.f;
    f32 step = spacing * v->k, scale = v->k / v->zoom;
    if (step < 8 * scale) /* too dense: every fourth line */
        step *= 4, spacing *= 4;
    if (step < 8 * scale)
        return;
    de_vec4 none = {0}, color = d->pal->grid;
    f32 x0 = floorf(v->pan.x / spacing) * spacing, y0 = floorf(v->pan.y / spacing) * spacing;
    f32 w = fmaxf(1.f, scale);
    for (f32 x = to_screen(v, (de_vec2){x0, 0}).x; x < v->rect.x + v->rect.z; x += step)
        if (x >= v->rect.x)
            quad(d, (de_vec4){x, v->rect.y, w, v->rect.w}, color, none, 0, 0);
    for (f32 y = to_screen(v, (de_vec2){0, y0}).y; y < v->rect.y + v->rect.w; y += step)
        if (y >= v->rect.y)
            quad(d, (de_vec4){v->rect.x, y, v->rect.z, w}, color, none, 0, 0);
}
static void draw_node(graph_draw *d, const graph_view *v, const de_ui_graph_node *n, u32 index,
                      bool hot) {
    de_vec4 r = screen_rect(v, node_rect_of(d->state, n, index)), none = {0};
    const graph_palette *pal = d->pal;
    de_vec4 header = n->color.w > 0 ? n->color : pal->header;
    bool selected = (n->flags & DE_UI_GRAPH_NODE_SELECTED) != 0;
    bool error = (n->flags & DE_UI_GRAPH_NODE_ERROR) != 0;
    f32 scale = v->k / v->zoom;
    if (v->zoom < LOD_PLAIN) {
        quad(d, r, selected ? pal->selected : header, none, 0, 0);
        return;
    }
    de_vec4 border = error      ? pal->error
                     : selected ? pal->selected
                     : hot      ? pal->hot
                                : pal->border;
    f32 radius = 6 * v->k, bw = (selected || error ? 2.f : 1.f) * scale;
    quad(d, r, pal->node, border, bw, radius);
    quad(d, (de_vec4){r.x + bw, r.y + bw, r.z - 2 * bw, header_of(d, index) * v->k - bw}, header, none, 0,
         fmaxf(radius - bw, 0));
    if (v->zoom < LOD_DETAIL)
        return;
    f32 pr = PORT_RADIUS * v->k;
    for (u32 side = 0; side < 2; ++side)
        for (u32 j = 0, count = ports_of(n, side == 1); j < count && !d->truncated; ++j) {
            de_vec2 p = to_screen(v, port_of(d->state, n, index, side == 1, j));
            if (!inside(grow(v->rect, pr), p))
                continue;
            quad(d, (de_vec4){p.x - pr, p.y - pr, 2 * pr, 2 * pr},
                 side ? pal->port_out : pal->port_in, pal->port_line, scale, pr);
        }
}
void de_ui__graph_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    if (!live(ui, e) || !(r.z > 0) || !(r.w > 0))
        return;
    const de_ui_graph_state *s = state_const(ui, e);
    de_ui_node_graph_source src = s->source;
    const DeUiNodeGraph *g = graph_of(ui, e);
    graph_view v = view_of(ui, e);
    v.rect = r;
    /* Edges get two thirds of the budget, so a dense graph drops edges before it drops nodes. */
    graph_palette pal;
    load_palette(ui, &pal);
    graph_draw d = {.em = em,
                    .limit = DE_UI_GRAPH_QUAD_BUDGET / 3 * 2,
                    .pal = &pal,
                    .state = s};
    de_vec4 none = {0};
    quad(&d, r, pal.canvas, none, 0, 0);
    if (!(g->flags & DE_UI_GRAPH_NO_GRID))
        draw_grid(&d, g, &v);
    u32 nodes = node_count(&src), visible_nodes = 0, visible_edges = 0;
    f32 scale = v.k / v.zoom;
    f32 width = fminf(fmaxf(2.5f * v.zoom, 1.f), 4.f) * scale;
    de_vec4 view_r = grow(r, width + 2);
    for (u32 i = 0, n = edge_count(&src); i < n && !d.truncated; ++i) {
        de_ui_graph_edge ed = get_edge(&src, i);
        de_vec2 a, b;
        if (!edge_ends(s, &src, nodes, &ed, &a, &b))
            continue;
        curve c = curve_of(a, b);
        if (!overlap(screen_rect(&v, curve_bounds(&c)), view_r))
            continue;
        ++visible_edges;
        bool selected = (ed.flags & DE_UI_GRAPH_EDGE_SELECTED) != 0;
        de_vec4 color = selected ? pal.selected : ed.color.w > 0 ? ed.color : pal.edge;
        draw_curve(&d, &v, &c, selected ? width * 1.6f : width, color);
    }
    bool edges_cut = d.truncated;
    d.truncated = false;
    d.limit = DE_UI_GRAPH_QUAD_BUDGET;
    const de_ui_graph_hit hot = s->wire_target;
    for (u32 i = 0; i < nodes && !d.truncated; ++i) {
        de_ui_graph_node n = get_node(&src, i);
        if (!overlap(screen_rect(&v, grow(node_rect_of(s, &n, i), PORT_RADIUS)), r))
            continue;
        ++visible_nodes;
        draw_node(&d, &v, &n, i, s->mode == MODE_WIRE && hot.node == i);
    }
    if (s->mode == MODE_WIRE && s->wire_from.node < nodes) {
        de_ui_graph_node n = get_node(&src, s->wire_from.node);
        bool output = s->wire_from.kind == DE_UI_GRAPH_HIT_OUTPUT;
        de_vec2 fixed = port_of(s, &n, s->wire_from.node, output, s->wire_from.port);
        de_vec2 free = from_screen(&v, s->wire_end);
        curve c = output ? curve_of(fixed, free) : curve_of(free, fixed);
        de_vec4 color = s->wire_target.kind == DE_UI_GRAPH_HIT_NONE ? pal.wire
                        : s->wire_valid                         ? pal.wire_valid
                                                                : pal.wire_invalid;
        draw_curve(&d, &v, &c, width, color);
    }
    if (s->mode == MODE_MARQUEE)
        quad(&d, marquee_rect(s), pal.marquee_fill, pal.marquee_line, scale, 0);
    de_ui_graph_state *w = state_of(ui, e);
    w->stats.visible_nodes = visible_nodes;
    w->stats.visible_edges = visible_edges;
    w->stats.quads = d.quads;
    w->stats.truncated = d.truncated || edges_cut;
}

/* ---------- Public API ---------- */
de_result de_ui_node_graph_set_source(de_ui *ui, de_entity graph,
                                      const de_ui_node_graph_source *source) {
    if (!ui || !ui->advanced || !ensure(ui, graph))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "not a live node graph");
    if (source && (!source->node_count || !source->node))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "node_count and node are required");
    abort_gesture(ui, graph, false);
    de_ui_graph_state *s = state_of(ui, graph);
    s->source = source ? *source : (de_ui_node_graph_source){0};
    s->press_hit = s->wire_from = s->wire_target = s->last_tap = no_hit();
    s->last_tap_valid = false;
    ++s->generation;
    return DE_OK;
}
void de_ui_node_graph_invalidate(de_ui *ui, de_entity graph) {
    if (ui && ui->advanced && ensure(ui, graph))
        ++state_of(ui, graph)->generation;
}
de_vec2 de_ui_node_graph_to_screen(const de_ui *ui, de_entity graph, de_vec2 point) {
    if (!ui || !graph_of(ui, graph))
        return (de_vec2){0};
    graph_view v = view_of(ui, graph);
    return to_screen(&v, point);
}
de_vec2 de_ui_node_graph_from_screen(const de_ui *ui, de_entity graph, de_vec2 physical) {
    if (!ui || !graph_of(ui, graph))
        return (de_vec2){0};
    graph_view v = view_of(ui, graph);
    return from_screen(&v, physical);
}
void de_ui_node_graph_zoom_at(de_ui *ui, de_entity graph, de_vec2 physical, f32 zoom) {
    const DeUiNodeGraph *g = ui ? graph_of(ui, graph) : NULL;
    if (!g || !isfinite(physical.x) || !isfinite(physical.y) || !isfinite(zoom))
        return;
    graph_view v = view_of(ui, graph);
    de_vec2 at = from_screen(&v, physical);
    zoom = clamp_zoom(g, zoom);
    f32 k = zoom * (ui->scale > 0 ? ui->scale : 1);
    set_view(ui, graph,
             (de_vec2){at.x - (physical.x - v.rect.x) / k, at.y - (physical.y - v.rect.y) / k},
             zoom);
}
void de_ui_node_graph_fit(de_ui *ui, de_entity graph, f32 margin) {
    if (!ui || !ui->advanced || !ensure(ui, graph))
        return;
    const de_ui_graph_state *st = state_const(ui, graph);
    de_ui_node_graph_source src = st->source;
    u32 n = node_count(&src);
    if (!n)
        return;
    f32 x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (u32 i = 0; i < n; ++i) {
        de_ui_graph_node node = get_node(&src, i);
        de_vec4 r = node_rect_of(st, &node, i);
        x0 = fminf(x0, r.x), y0 = fminf(y0, r.y);
        x1 = fmaxf(x1, r.x + r.z), y1 = fmaxf(y1, r.y + r.w);
    }
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1))
        return;
    graph_view v = view_of(ui, graph);
    f32 scale = ui->scale > 0 ? ui->scale : 1;
    f32 m = isfinite(margin) && margin > 0 ? margin : 0;
    f32 w = v.rect.z / scale - 2 * m, h = v.rect.w / scale - 2 * m;
    if (!(w > 0) || !(h > 0))
        return;
    f32 zoom = fminf(fminf(w / fmaxf(x1 - x0, 1), h / fmaxf(y1 - y0, 1)), 1.f);
    zoom = clamp_zoom(graph_of(ui, graph), zoom);
    /* Centre the bounds. */
    f32 cx = (x0 + x1) * .5f, cy = (y0 + y1) * .5f;
    set_view(ui, graph,
             (de_vec2){cx - v.rect.z / scale * .5f / zoom, cy - v.rect.w / scale * .5f / zoom},
             zoom);
}
de_ui_graph_hit de_ui_node_graph_hit_test(de_ui *ui, de_entity graph, de_vec2 physical,
                                          bool touch) {
    if (!ui || !ui->advanced || !ensure(ui, graph))
        return no_hit();
    return hit_at(ui, graph, physical, touch);
}
u32 de_ui_node_graph_delete_selection(de_ui *ui, de_entity graph) {
    if (!ui || !ui->advanced || !ensure(ui, graph))
        return 0;
    de_ui_node_graph_source src = state_const(ui, graph)->source;
    u32 node_n = 0, edge_n = 0;
    if (!gather(ui, &src, true, &node_n, &edge_n) || node_n + edge_n == 0)
        return 0;
    const u32 *p = ui->advanced->graph_scratch;
    de_ui_graph_edit ed = {.kind = DE_UI_GRAPH_EDIT_DELETE,
                           .nodes = node_n ? p : NULL,
                           .node_count = node_n,
                           .edges = edge_n ? p + node_n : NULL,
                           .edge_count = edge_n};
    send(ui, graph, &ed);
    return node_n + edge_n;
}
bool de_ui_node_graph_wiring(const de_ui *ui, de_entity graph, de_ui_graph_hit *from,
                             bool *valid) {
    const de_ui_graph_state *s = live(ui, graph) ? state_const(ui, graph) : NULL;
    bool on = s && s->mode == MODE_WIRE;
    if (from)
        *from = on ? s->wire_from : no_hit();
    if (valid)
        *valid = on && s->wire_valid;
    return on;
}
de_ui_node_graph_stats de_ui_node_graph_last_stats(const de_ui *ui, de_entity graph) {
    const de_ui_graph_state *s = live(ui, graph) ? state_const(ui, graph) : NULL;
    return s ? s->stats : (de_ui_node_graph_stats){0};
}
