/* aabb_tree.c: the broadphase's dynamic AABB tree (DENG-133). See aabb_tree.h. The code is
 * shared with the 2D tree in aabb_tree_impl.inl (DENG-1397). */
#include "physics/broadphase/aabb_tree.h"

static de_aabb box_union(const de_aabb *a, const de_aabb *b) {
    de_aabb r;
    r.min = de__v3_min(a->min, b->min);
    r.max = de__v3_max(a->max, b->max);
    return r;
}

/* Half the surface area: the SAH cost measure (a common factor of 2 changes no decision). */
static f32 box_area(const de_aabb *b) {
    const f32 dx = b->max.x - b->min.x;
    const f32 dy = b->max.y - b->min.y;
    const f32 dz = b->max.z - b->min.z;
    return dx * dy + dy * dz + dz * dx;
}

static de_vec3 box_center2(const de_aabb *b) {
    return de__v3_add(b->min, b->max); /* twice the center; only compared */
}

static bool box_ordered(const de_aabb *b) {
    return b->min.x <= b->max.x && b->min.y <= b->max.y && b->min.z <= b->max.z;
}

#define TREE_(x)      de__tree_##x
#define TREE_T        de__tree
#define TREE_NULL     DE__TREE_NULL
#define TREE_NAME     "de__tree"
#define TREE_BOX      de_aabb
#define TREE_VEC      de_vec3
#define TREE_DIM      3
#define TREE_AXES(v)  (f64)(v).x, (f64)(v).y, (f64)(v).z
#define TREE_VSUB     de__v3_sub
#define TREE_VDOT     de__v3_dot
#define TREE_OVERLAP  de__aabb_overlap
#define TREE_RAY_AABB de__ray_aabb
#include "physics/broadphase/aabb_tree_impl.inl"
