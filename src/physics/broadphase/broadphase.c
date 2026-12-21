/* broadphase.c: static + dynamic AABB trees and the sorted pair list (DENG-133). See
 * broadphase.h. The code is shared with the 2D broadphase in broadphase_impl.inl (DENG-1397). */
#include "physics/broadphase/broadphase.h"

#include "core/de_sort.h"

#include <dengine/de_debug.h>

static bool box_valid(const de_aabb *b) {
    return b->min.x <= b->max.x && b->min.y <= b->max.y && b->min.z <= b->max.z;
}

/* The world box grown by the margin, rounded outward (computed in f64). */
static de_aabb fat_box(const de_aabb *b, f32 margin) {
    const f64 m = (f64)margin;
    de_aabb r;
    r.min.x = de__f32_round_down((f64)b->min.x - m);
    r.min.y = de__f32_round_down((f64)b->min.y - m);
    r.min.z = de__f32_round_down((f64)b->min.z - m);
    r.max.x = de__f32_round_up((f64)b->max.x + m);
    r.max.y = de__f32_round_up((f64)b->max.y + m);
    r.max.z = de__f32_round_up((f64)b->max.z + m);
    return r;
}

/* World boxes a and b overlap, or (DENG-135) are within distance d on every axis. Such pairs are
 * always candidates: sync keeps every fat box around its world box grown by d (d <= margin), and
 * boxes within d have overlapping grown boxes (the f32 sums here round no further out than the
 * outward-rounded grown boxes). */
static bool boxes_within(const de_aabb *a, const de_aabb *b, f32 d) {
    if (d == 0.0f)
        return de__aabb_overlap(a, b);
    return a->min.x <= b->max.x + d && b->min.x <= a->max.x + d && a->min.y <= b->max.y + d &&
           b->min.y <= a->max.y + d && a->min.z <= b->max.z + d && b->min.z <= a->max.z + d;
}

/* Registers (or finds) the cvars; registration takes the registry lock, so only at create. */
static de_cvar margin_cvar(void) {
    de_cvar_desc d;
    memset(&d, 0, sizeof d);
    d.name = DE__BP_MARGIN_CVAR;
    d.help = "Physics broadphase fat-AABB margin in meters (read when the broadphase is created; "
             "performance only, never changes the pairs)";
    d.type = DE_CVAR_FLOAT;
    d.default_number = (f64)DE__BP_DEFAULT_MARGIN;
    d.min = 0.0;
    d.max = 10.0;
    return de_cvar_register(&d);
}

static de_cvar max_pairs_cvar(void) {
    de_cvar_desc d;
    memset(&d, 0, sizeof d);
    d.name = DE__BP_MAX_PAIRS_CVAR;
    d.help = "Physics broadphase pair capacity (read when the broadphase is created; 0 = "
             "max(1024, 4 * max_bodies))";
    d.type = DE_CVAR_INT;
    d.default_number = 0.0;
    d.min = 0.0;
    d.max = 67108864.0;
    return de_cvar_register(&d);
}

#define BP_DIM               3
#define BP_T                 de__broadphase
#define BP_DESC              de__broadphase_desc
#define BP_PAIR              de__bp_pair
#define BP_STATS_T           de__bp_stats
#define BP_QUERY_FN          de__bp_query_fn
#define BP_RAY_FN            de__bp_ray_fn
#define BP_NAME              "de__broadphase"
#define BP_LOG_NAME          "broadphase"
#define BP_RAISE_HINT        "cvar " DE__BP_MAX_PAIRS_CVAR
#define BP_WORLD             de_physics_world
#define BP_BODIES            de__body_pool
#define BP_BOX               de_aabb
#define BP_VEC               de_vec3
#define BP_TREE_COUNT        DE__BP_TREE_COUNT
#define BP_TREE_STATIC       DE__BP_TREE_STATIC
#define BP_TREE_DYNAMIC      DE__BP_TREE_DYNAMIC
#define BP_MIN_PAIRS         DE__BP_MIN_PAIRS
#define BP_EXT_VTBL          de__phys_ext_vtbl
#define BP_EXT_SET           de__phys_ext_set
#define BP_EXT_ID            DE__PHYS_EXT_BROADPHASE
#define BP_GET               de__broadphase_get
#define BP_SHOULD_COLLIDE    de__bp_should_collide
#define BP_FILTER_TEST       de__collision_filter_test
#define BP_OVERLAP           de__aabb_overlap
#define BP_CONTAINS          de__aabb_contains
#define BP_GROW              fat_box
#define BP_WITHIN            boxes_within
#define BP_TREE              de__tree
#define BP_TREE_POOL         de__tree_pool
#define BP_TREE_NODE         de__tree_node
#define BP_TREE_RAY          de__tree_ray
#define BP_TREE_NULL         DE__TREE_NULL
#define BP_TREE_POOL_INIT    de__tree_pool_init
#define BP_TREE_POOL_FREE    de__tree_pool_free
#define BP_TREE_INIT         de__tree_init
#define BP_TREE_INSERT       de__tree_insert
#define BP_TREE_REMOVE       de__tree_remove
#define BP_TREE_MOVE         de__tree_move
#define BP_TREE_BOX          de__tree_box
#define BP_TREE_QUERY        de__tree_query
#define BP_TREE_RAYCAST      de__tree_raycast
#define BP_TREE_HEIGHT       de__tree_height
#define BP_TREE_VALIDATE     de__tree_validate
#define BP_CREATE            de__broadphase_create
#define BP_ENSURE            de__broadphase_ensure
#define BP_SYNC              de__broadphase_sync
#define BP_UPDATE            de__broadphase_update
#define BP_SET_PAIR_DISTANCE de__broadphase_set_pair_distance
#define BP_PREDICT_BOX       de__broadphase_predict_box
#define BP_PAIRS             de__broadphase_pairs
#define BP_STATS             de__broadphase_stats
#define BP_VALIDATE          de__broadphase_validate
#define BP_TREE_GET          de__broadphase_tree
#define BP_PROXY             de__broadphase_proxy
#define BP_QUERY_AABB        de__broadphase_query_aabb
#define BP_RAYCAST           de__broadphase_raycast
#include "physics/broadphase/broadphase_impl.inl"

void de__broadphase_set_predict(de_physics_world *p, u32 index, de_vec3 lo, de_vec3 hi) {
    de__broadphase *bp = p != NULL ? de__broadphase_get(p) : NULL;
    if (bp == NULL || index >= bp->capacity)
        return;
    f32 g[6] = {lo.x, lo.y, lo.z, hi.x, hi.y, hi.z};
    bool any = false;
    for (u32 k = 0; k < 6; ++k) {
        if (!de__f32_finite(g[k]) || !(g[k] > 0.0f))
            g[k] = 0.0f;
        any = any || g[k] > 0.0f;
    }
    bp->grow_lo[index] = de__v3(g[0], g[1], g[2]);
    bp->grow_hi[index] = de__v3(g[3], g[4], g[5]);
    bp->grown[index] = any ? 1u : 0u;
}
