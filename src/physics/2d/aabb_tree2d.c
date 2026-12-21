/* aabb_tree2d.c: the 2D broadphase's dynamic AABB tree (DENG-253). See aabb_tree2d.h. The code
 * is shared with the 3D tree in physics/broadphase/aabb_tree_impl.inl (DENG-1397). */
#include "physics/2d/aabb_tree2d.h"

static de_aabb2d box_union(const de_aabb2d *a, const de_aabb2d *b) {
    return de__aabb2d_union(a, b);
}

/* Half the perimeter: the SAH cost measure in 2D (a common factor of 2 changes no decision). */
static f32 box_area(const de_aabb2d *b) {
    return (b->max.x - b->min.x) + (b->max.y - b->min.y);
}

static de_vec2 box_center2(const de_aabb2d *b) {
    return de__v2_add(b->min, b->max); /* twice the center; only compared */
}

static bool box_ordered(const de_aabb2d *b) {
    return b->min.x <= b->max.x && b->min.y <= b->max.y;
}

#define TREE_(x)      de__tree2d_##x
#define TREE_T        de__tree2d
#define TREE_NULL     DE__TREE2D_NULL
#define TREE_NAME     "de__tree2d"
#define TREE_BOX      de_aabb2d
#define TREE_VEC      de_vec2
#define TREE_DIM      2
#define TREE_AXES(v)  (f64)(v).x, (f64)(v).y
#define TREE_VSUB     de__v2_sub
#define TREE_VDOT     de__v2_dot
#define TREE_OVERLAP  de__aabb2d_overlap
#define TREE_RAY_AABB de__ray2d_aabb
#include "physics/broadphase/aabb_tree_impl.inl"
