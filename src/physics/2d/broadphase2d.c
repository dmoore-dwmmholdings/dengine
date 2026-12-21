/* broadphase2d.c: static + dynamic 2D AABB trees and the sorted pair list (DENG-253), the 2D port
 * of physics/broadphase/broadphase.c (DENG-133). See broadphase2d.h. The code is shared with the
 * 3D broadphase in physics/broadphase/broadphase_impl.inl (DENG-1397). */
#include "physics/2d/broadphase2d.h"

#include "core/de_sort.h"

#include <dengine/de_debug.h>

static bool box_valid(const de_aabb2d *b) {
    return b->min.x <= b->max.x && b->min.y <= b->max.y;
}

#define BP_DIM               2
#define BP_T                 de__bp2d
#define BP_DESC              de__bp2d_desc
#define BP_PAIR              de__bp2d_pair
#define BP_STATS_T           de__bp2d_stats
#define BP_QUERY_FN          de__bp2d_query_fn
#define BP_RAY_FN            de__bp2d_ray_fn
#define BP_NAME              "de__bp2d"
#define BP_LOG_NAME          "broadphase2d"
#define BP_RAISE_HINT        "de__bp2d_desc.max_pairs"
#define BP_WORLD             de_physics2d_world
#define BP_BODIES            de__body2d_pool
#define BP_BOX               de_aabb2d
#define BP_VEC               de_vec2
#define BP_TREE_COUNT        DE__BP2D_TREE_COUNT
#define BP_TREE_STATIC       DE__BP2D_TREE_STATIC
#define BP_TREE_DYNAMIC      DE__BP2D_TREE_DYNAMIC
#define BP_MIN_PAIRS         DE__BP2D_MIN_PAIRS
#define BP_EXT_VTBL          de__p2d_ext_vtbl
#define BP_EXT_SET           de__p2d_ext_set
#define BP_EXT_ID            DE__P2D_EXT_BROADPHASE
#define BP_GET               de__bp2d_get
#define BP_SHOULD_COLLIDE    de__bp2d_should_collide
#define BP_FILTER_TEST       de__p2d_filter_test
#define BP_OVERLAP           de__aabb2d_overlap
#define BP_CONTAINS          de__aabb2d_contains
#define BP_GROW              de__aabb2d_grow
#define BP_WITHIN            de__aabb2d_within
#define BP_TREE              de__tree2d
#define BP_TREE_POOL         de__tree2d_pool
#define BP_TREE_NODE         de__tree2d_node
#define BP_TREE_RAY          de__tree2d_ray
#define BP_TREE_NULL         DE__TREE2D_NULL
#define BP_TREE_POOL_INIT    de__tree2d_pool_init
#define BP_TREE_POOL_FREE    de__tree2d_pool_free
#define BP_TREE_INIT         de__tree2d_init
#define BP_TREE_INSERT       de__tree2d_insert
#define BP_TREE_REMOVE       de__tree2d_remove
#define BP_TREE_MOVE         de__tree2d_move
#define BP_TREE_BOX          de__tree2d_box
#define BP_TREE_QUERY        de__tree2d_query
#define BP_TREE_RAYCAST      de__tree2d_raycast
#define BP_TREE_HEIGHT       de__tree2d_height
#define BP_TREE_VALIDATE     de__tree2d_validate
#define BP_CREATE            de__bp2d_create
#define BP_ENSURE            de__bp2d_ensure
#define BP_SYNC              de__bp2d_sync
#define BP_UPDATE            de__bp2d_update
#define BP_SET_PAIR_DISTANCE de__bp2d_set_pair_distance
#define BP_PREDICT_BOX       de__bp2d_predict_box
#define BP_PAIRS             de__bp2d_pairs
#define BP_STATS             de__bp2d_stats_get
#define BP_VALIDATE          de__bp2d_validate
#define BP_TREE_GET          de__bp2d_tree
#define BP_PROXY             de__bp2d_proxy
#define BP_QUERY_AABB        de__bp2d_query_aabb
#define BP_RAYCAST           de__bp2d_raycast
#include "physics/broadphase/broadphase_impl.inl"

void de__bp2d_set_predict(de_physics2d_world *p, u32 index, de_vec2 lo, de_vec2 hi) {
    de__bp2d *bp = p != NULL ? de__bp2d_get(p) : NULL;
    if (bp == NULL || index >= bp->capacity)
        return;
    f32 g[4] = {lo.x, lo.y, hi.x, hi.y};
    bool any = false;
    for (u32 k = 0; k < 4; ++k) {
        if (!de__f32_finite(g[k]) || !(g[k] > 0.0f))
            g[k] = 0.0f;
        any = any || g[k] > 0.0f;
    }
    bp->grow_lo[index] = de__v2(g[0], g[1]);
    bp->grow_hi[index] = de__v2(g[2], g[3]);
    bp->grown[index] = any ? 1u : 0u;
}

void de__bp2d_invalidate_pairs(de_physics2d_world *p) {
    de__bp2d *bp = de__bp2d_get(p);
    if (bp)
        bp->requery_all = true;
}
