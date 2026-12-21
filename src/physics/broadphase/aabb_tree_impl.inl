/*
 * aabb_tree_impl.inl: the dynamic AABB tree (DENG-133), written once for the 3D tree
 * (broadphase/aabb_tree.c) and the 2D tree (2d/aabb_tree2d.c, DENG-253). Each of those files
 * defines the names and box helpers below, then includes this file once (DENG-1397).
 *
 *   TREE_(x)                the tree's symbol for x: de__tree_x or de__tree2d_x
 *   TREE_T, TREE_NULL       the tree type and its "no node" index
 *   TREE_NAME               the tree's name as a string, for log messages
 *   TREE_BOX, TREE_VEC      the box and vector types (de_aabb / de_aabb2d, de_vec3 / de_vec2)
 *   TREE_DIM, TREE_AXES(v)  the axis count and "(f64)v.x, (f64)v.y[, (f64)v.z]"
 *   TREE_VSUB, TREE_VDOT    vector subtract and dot product
 *   TREE_OVERLAP            closed-box overlap test (the header's de__aabb[2d]_overlap)
 *   TREE_RAY_AABB           the ray / box function this file defines (de__ray[2d]_aabb)
 *   box_union, box_area, box_center2, box_ordered   static box helpers (box_area is the SAH
 *                           cost: half the surface area in 3D, half the perimeter in 2D)
 */

/* The node, pool and ray types as plain names, so "TREE_NODE *n" reads as a declaration (also to
 * clang-format, which takes "TREE_(node) *n" for a product). */
#define TREE_NODE TREE_(node)
#define TREE_POOL TREE_(pool)
#define TREE_RAY  TREE_(ray)

static bool box_equal(const TREE_BOX *a, const TREE_BOX *b) {
    return memcmp(a, b, sizeof *a) == 0;
}

static u32 max_u32(u32 a, u32 b) {
    return a > b ? a : b;
}

/* ---- Pool -------------------------------------------------------------------------------- */

de_result TREE_(pool_init)(TREE_POOL *pool, const de_allocator *a, u32 capacity) {
    memset(pool, 0, sizeof *pool);
    pool->free_head = TREE_NULL;
    if (capacity == 0)
        return DE_OK;
    pool->nodes = (TREE_NODE *)DE_ALLOC(a, sizeof(TREE_NODE) * (size_t)capacity,
                                        DE_ALIGNOF(TREE_NODE), DE_MEM_PHYSICS);
    if (pool->nodes == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "broadphase: tree pool of %u nodes", capacity);
    pool->capacity = capacity;
    return DE_OK;
}

void TREE_(pool_free)(TREE_POOL *pool, const de_allocator *a) {
    if (pool->nodes != NULL)
        DE_FREE(a, pool->nodes, sizeof(TREE_NODE) * (size_t)pool->capacity);
    memset(pool, 0, sizeof *pool);
    pool->free_head = TREE_NULL;
}

static u32 node_alloc(TREE_POOL *pool) {
    u32 n;
    if (pool->free_head != TREE_NULL) {
        n = pool->free_head;
        pool->free_head = pool->nodes[n].parent;
    } else {
        DE_ASSERT(pool->high_water < pool->capacity);
        n = pool->high_water++;
    }
    ++pool->used;
    TREE_NODE *x = &pool->nodes[n];
    x->parent = TREE_NULL;
    x->child1 = TREE_NULL;
    x->child2 = TREE_NULL;
    x->value = TREE_NULL;
    x->height = 0;
    return n;
}

static void node_free(TREE_POOL *pool, u32 n) {
    TREE_NODE *x = &pool->nodes[n];
    x->parent = pool->free_head;
    x->child1 = TREE_NULL;
    x->child2 = TREE_NULL;
    x->value = TREE_NULL;
    x->height = TREE_NULL;
    pool->free_head = n;
    --pool->used;
}

void TREE_(init)(TREE_T *t, TREE_POOL *pool) {
    t->pool = pool;
    t->root = TREE_NULL;
    t->leaf_count = 0;
    t->node_count = 0;
}

/* ---- Insertion ---------------------------------------------------------------------------- */

/*
 * The sibling with the lowest SAH cost for a new leaf with box d (Box2D v3 b2FindBestSibling,
 * with box_area: surface area in 3D, half perimeter in 2D). Cost of making node x the sibling:
 * area(x ∪ d) (the new parent) plus the growth of every ancestor of x ("inherited" cost). The
 * descent follows one path and stops when neither child can beat the best cost found so far (lower
 * bound).
 */
static u32 find_best_sibling(const TREE_T *t, const TREE_BOX *d) {
    const TREE_NODE *nodes = t->pool->nodes;
    const TREE_VEC center_d = box_center2(d);
    const f32 area_d = box_area(d);

    u32 index = t->root;
    TREE_BOX root_box = nodes[index].box;
    f32 area_base = box_area(&root_box);
    TREE_BOX u = box_union(&root_box, d);
    f32 direct_cost = box_area(&u);
    f32 inherited = 0.0f;
    u32 best = index;
    f32 best_cost = direct_cost;

    while (nodes[index].height > 0) {
        const u32 c1 = nodes[index].child1;
        const u32 c2 = nodes[index].child2;

        const f32 cost = direct_cost + inherited;
        if (cost < best_cost) {
            best = index;
            best_cost = cost;
        }
        inherited += direct_cost - area_base;

        const bool leaf1 = nodes[c1].height == 0;
        const bool leaf2 = nodes[c2].height == 0;

        f32 lower1 = FLT_MAX, area1 = 0.0f;
        const TREE_BOX u1 = box_union(&nodes[c1].box, d);
        const f32 direct1 = box_area(&u1);
        if (leaf1) {
            const f32 cost1 = direct1 + inherited;
            if (cost1 < best_cost) {
                best = c1;
                best_cost = cost1;
            }
        } else {
            area1 = box_area(&nodes[c1].box);
            lower1 = inherited + direct1 + de__minf(area_d - area1, 0.0f);
        }

        f32 lower2 = FLT_MAX, area2 = 0.0f;
        const TREE_BOX u2 = box_union(&nodes[c2].box, d);
        const f32 direct2 = box_area(&u2);
        if (leaf2) {
            const f32 cost2 = direct2 + inherited;
            if (cost2 < best_cost) {
                best = c2;
                best_cost = cost2;
            }
        } else {
            area2 = box_area(&nodes[c2].box);
            lower2 = inherited + direct2 + de__minf(area_d - area2, 0.0f);
        }

        if (leaf1 && leaf2)
            break;
        if (best_cost <= lower1 && best_cost <= lower2)
            break;
        if (lower1 == lower2 && !leaf1) {
            /* No choice by area (both children contain d): take the closer center. */
            const TREE_VEC e1 = TREE_VSUB(box_center2(&nodes[c1].box), center_d);
            const TREE_VEC e2 = TREE_VSUB(box_center2(&nodes[c2].box), center_d);
            lower1 = TREE_VDOT(e1, e1);
            lower2 = TREE_VDOT(e2, e2);
        }
        if (lower1 < lower2 && !leaf1) {
            index = c1;
            area_base = area1;
            direct_cost = direct1;
        } else {
            index = c2;
            area_base = area2;
            direct_cost = direct2;
        }
    }
    return best;
}

/* Node a's height and box from its children. */
static void refit(TREE_NODE *nodes, u32 a) {
    TREE_NODE *n = &nodes[a];
    n->box = box_union(&nodes[n->child1].box, &nodes[n->child2].box);
    n->height = 1u + max_u32(nodes[n->child1].height, nodes[n->child2].height);
}

/*
 * Box2D v3 b2RotateNodes: at node A with children B and C, try swapping a child with a
 * grandchild on the other side, and keep the swap that lowers the summed area of A's children
 * the most (A's own box does not change). Ties keep the earlier candidate (none, BF, BG, CD, CE).
 */
static void rotate(TREE_NODE *nodes, u32 ia) {
    TREE_NODE *A = &nodes[ia];
    if (A->height < 2)
        return;
    const u32 ib = A->child1, ic = A->child2;
    TREE_NODE *B = &nodes[ib];
    TREE_NODE *C = &nodes[ic];

    if (B->height == 0) {
        /* B leaf, C internal: swap B with a child of C. */
        const u32 i_f = C->child1, ig = C->child2;
        TREE_NODE *F = &nodes[i_f];
        TREE_NODE *G = &nodes[ig];
        const f32 cost_base = box_area(&C->box);
        const TREE_BOX bg = box_union(&B->box, &G->box);
        const f32 cost_bf = box_area(&bg);
        const TREE_BOX bf = box_union(&B->box, &F->box);
        const f32 cost_bg = box_area(&bf);
        if (cost_base < cost_bf && cost_base < cost_bg)
            return;
        if (cost_bf < cost_bg) {
            A->child1 = i_f;
            C->child1 = ib;
            B->parent = ic;
            F->parent = ia;
            C->box = bg;
            C->height = 1u + max_u32(B->height, G->height);
            A->height = 1u + max_u32(C->height, F->height);
        } else {
            A->child1 = ig;
            C->child2 = ib;
            B->parent = ic;
            G->parent = ia;
            C->box = bf;
            C->height = 1u + max_u32(B->height, F->height);
            A->height = 1u + max_u32(C->height, G->height);
        }
    } else if (C->height == 0) {
        /* C leaf, B internal: swap C with a child of B. */
        const u32 id = B->child1, ie = B->child2;
        TREE_NODE *D = &nodes[id];
        TREE_NODE *E = &nodes[ie];
        const f32 cost_base = box_area(&B->box);
        const TREE_BOX ce = box_union(&C->box, &E->box);
        const f32 cost_cd = box_area(&ce);
        const TREE_BOX cd = box_union(&C->box, &D->box);
        const f32 cost_ce = box_area(&cd);
        if (cost_base < cost_cd && cost_base < cost_ce)
            return;
        if (cost_cd < cost_ce) {
            A->child2 = id;
            B->child1 = ic;
            C->parent = ib;
            D->parent = ia;
            B->box = ce;
            B->height = 1u + max_u32(C->height, E->height);
            A->height = 1u + max_u32(B->height, D->height);
        } else {
            A->child2 = ie;
            B->child2 = ic;
            C->parent = ib;
            E->parent = ia;
            B->box = cd;
            B->height = 1u + max_u32(C->height, D->height);
            A->height = 1u + max_u32(B->height, E->height);
        }
    } else {
        const u32 id = B->child1, ie = B->child2, i_f = C->child1, ig = C->child2;
        TREE_NODE *D = &nodes[id];
        TREE_NODE *E = &nodes[ie];
        TREE_NODE *F = &nodes[i_f];
        TREE_NODE *G = &nodes[ig];
        const f32 area_b = box_area(&B->box);
        const f32 area_c = box_area(&C->box);
        enum { ROT_NONE, ROT_BF, ROT_BG, ROT_CD, ROT_CE } best = ROT_NONE;
        f32 best_cost = area_b + area_c;

        const TREE_BOX bg = box_union(&B->box, &G->box);
        const f32 cost_bf = area_b + box_area(&bg);
        if (cost_bf < best_cost) {
            best = ROT_BF;
            best_cost = cost_bf;
        }
        const TREE_BOX bf = box_union(&B->box, &F->box);
        const f32 cost_bg = area_b + box_area(&bf);
        if (cost_bg < best_cost) {
            best = ROT_BG;
            best_cost = cost_bg;
        }
        const TREE_BOX ce = box_union(&C->box, &E->box);
        const f32 cost_cd = area_c + box_area(&ce);
        if (cost_cd < best_cost) {
            best = ROT_CD;
            best_cost = cost_cd;
        }
        const TREE_BOX cd = box_union(&C->box, &D->box);
        const f32 cost_ce = area_c + box_area(&cd);
        if (cost_ce < best_cost) {
            best = ROT_CE;
            best_cost = cost_ce;
        }
        switch (best) {
        case ROT_NONE:
            break;
        case ROT_BF:
            A->child1 = i_f;
            C->child1 = ib;
            B->parent = ic;
            F->parent = ia;
            C->box = bg;
            C->height = 1u + max_u32(B->height, G->height);
            A->height = 1u + max_u32(C->height, F->height);
            break;
        case ROT_BG:
            A->child1 = ig;
            C->child2 = ib;
            B->parent = ic;
            G->parent = ia;
            C->box = bf;
            C->height = 1u + max_u32(B->height, F->height);
            A->height = 1u + max_u32(C->height, G->height);
            break;
        case ROT_CD:
            A->child2 = id;
            B->child1 = ic;
            C->parent = ib;
            D->parent = ia;
            B->box = ce;
            B->height = 1u + max_u32(C->height, E->height);
            A->height = 1u + max_u32(B->height, D->height);
            break;
        case ROT_CE:
            A->child2 = ie;
            B->child2 = ic;
            C->parent = ib;
            E->parent = ia;
            B->box = cd;
            B->height = 1u + max_u32(C->height, D->height);
            A->height = 1u + max_u32(B->height, E->height);
            break;
        }
    }
}

/* Links an allocated leaf node into the tree. */
static void insert_leaf(TREE_T *t, u32 leaf) {
    TREE_NODE *nodes = t->pool->nodes;
    if (t->root == TREE_NULL) {
        t->root = leaf;
        nodes[leaf].parent = TREE_NULL;
        return;
    }
    const TREE_BOX leaf_box = nodes[leaf].box;
    const u32 sibling = find_best_sibling(t, &leaf_box);

    const u32 old_parent = nodes[sibling].parent;
    const u32 new_parent = node_alloc(t->pool);
    TREE_NODE *np = &nodes[new_parent];
    np->parent = old_parent;
    np->value = TREE_NULL;
    np->box = box_union(&leaf_box, &nodes[sibling].box);
    np->height = nodes[sibling].height + 1u;
    np->child1 = sibling;
    np->child2 = leaf;
    nodes[sibling].parent = new_parent;
    nodes[leaf].parent = new_parent;
    if (old_parent != TREE_NULL) {
        if (nodes[old_parent].child1 == sibling)
            nodes[old_parent].child1 = new_parent;
        else
            nodes[old_parent].child2 = new_parent;
    } else {
        t->root = new_parent;
    }
    ++t->node_count;

    /* Refit and rotate up to the root. */
    for (u32 i = nodes[leaf].parent; i != TREE_NULL; i = nodes[i].parent) {
        refit(nodes, i);
        rotate(nodes, i);
    }
}

/* Unlinks a leaf (its node stays allocated) and frees its parent. */
static void remove_leaf(TREE_T *t, u32 leaf) {
    TREE_NODE *nodes = t->pool->nodes;
    if (leaf == t->root) {
        t->root = TREE_NULL;
        return;
    }
    const u32 parent = nodes[leaf].parent;
    const u32 grand = nodes[parent].parent;
    const u32 sibling = nodes[parent].child1 == leaf ? nodes[parent].child2 : nodes[parent].child1;
    if (grand != TREE_NULL) {
        if (nodes[grand].child1 == parent)
            nodes[grand].child1 = sibling;
        else
            nodes[grand].child2 = sibling;
        nodes[sibling].parent = grand;
        node_free(t->pool, parent);
        for (u32 i = grand; i != TREE_NULL; i = nodes[i].parent)
            refit(nodes, i);
    } else {
        t->root = sibling;
        nodes[sibling].parent = TREE_NULL;
        node_free(t->pool, parent);
    }
    --t->node_count;
}

u32 TREE_(insert)(TREE_T *t, TREE_BOX box, u32 value) {
    TREE_POOL *pool = t->pool;
    /* A leaf and (unless the tree is empty) a new parent. */
    if (pool->capacity - pool->used < 2u)
        return TREE_NULL;
    const u32 leaf = node_alloc(pool);
    TREE_NODE *n = &pool->nodes[leaf];
    n->box = box;
    n->value = value;
    n->height = 0;
    ++t->leaf_count;
    ++t->node_count;
    insert_leaf(t, leaf);
    return leaf;
}

void TREE_(remove)(TREE_T *t, u32 leaf) {
    DE_ASSERT(leaf < t->pool->high_water && t->pool->nodes[leaf].height == 0);
    remove_leaf(t, leaf);
    node_free(t->pool, leaf);
    --t->leaf_count;
    --t->node_count;
}

void TREE_(move)(TREE_T *t, u32 leaf, TREE_BOX box) {
    DE_ASSERT(leaf < t->pool->high_water && t->pool->nodes[leaf].height == 0);
    remove_leaf(t, leaf);
    t->pool->nodes[leaf].box = box;
    insert_leaf(t, leaf);
}

u32 TREE_(height)(const TREE_T *t) {
    return t->root == TREE_NULL ? 0u : t->pool->nodes[t->root].height;
}

/* ---- Traversal ---------------------------------------------------------------------------- */

/*
 * The node after `n` in a depth-first, child1-first walk that skips n's subtree: climb while n
 * is a child2 (or the root), then step to the sibling. TREE_NULL when the walk is over.
 */
static u32 next_skip(const TREE_T *t, u32 n) {
    const TREE_NODE *nodes = t->pool->nodes;
    while (n != t->root) {
        const u32 par = nodes[n].parent;
        if (nodes[par].child1 == n)
            return nodes[par].child2;
        n = par;
    }
    return TREE_NULL;
}

f64 TREE_(area_cost)(const TREE_T *t) {
    f64 sum = 0.0;
    const TREE_NODE *nodes = t->pool->nodes;
    u32 n = t->root;
    while (n != TREE_NULL) {
        if (nodes[n].height > 0) {
            sum += (f64)box_area(&nodes[n].box);
            n = nodes[n].child1;
        } else {
            n = next_skip(t, n);
        }
    }
    return sum;
}

bool TREE_(query)(const TREE_T *t, TREE_BOX box, TREE_(query_fn) fn, void *user) {
    const TREE_NODE *nodes = t->pool->nodes;
    u32 n = t->root;
    while (n != TREE_NULL) {
        const TREE_NODE *x = &nodes[n];
        if (TREE_OVERLAP(&x->box, &box)) {
            if (x->height == 0) {
                if (!fn(user, n, x->value))
                    return false;
            } else {
                n = x->child1;
                continue;
            }
        }
        n = next_skip(t, n);
    }
    return true;
}

bool TREE_RAY_AABB(const TREE_RAY *ray, f32 max_fraction, const TREE_BOX *box, f64 *t_enter) {
    const f64 o[TREE_DIM] = {TREE_AXES(ray->origin)};
    const f64 d[TREE_DIM] = {TREE_AXES(ray->delta)};
    const f64 lo[TREE_DIM] = {TREE_AXES(box->min)};
    const f64 hi[TREE_DIM] = {TREE_AXES(box->max)};
    f64 tmin = 0.0, tmax = (f64)max_fraction;
    if (!(tmax >= 0.0))
        return false;
    for (u32 k = 0; k < TREE_DIM; ++k) {
        if (d[k] == 0.0) {
            if (o[k] < lo[k] || o[k] > hi[k])
                return false;
            continue;
        }
        f64 t1 = (lo[k] - o[k]) / d[k];
        f64 t2 = (hi[k] - o[k]) / d[k];
        if (t1 > t2) {
            const f64 s = t1;
            t1 = t2;
            t2 = s;
        }
        tmin = de__maxd(tmin, t1);
        tmax = de__mind(tmax, t2);
        if (tmin > tmax)
            return false;
    }
    *t_enter = tmin;
    return true;
}

f32 TREE_(raycast)(const TREE_T *t, const TREE_RAY *ray, TREE_(ray_fn) fn, void *user) {
    const TREE_NODE *nodes = t->pool->nodes;
    f32 max_fraction = ray->max_fraction;
    u32 n = t->root;
    while (n != TREE_NULL) {
        const TREE_NODE *x = &nodes[n];
        f64 t_enter;
        if (TREE_RAY_AABB(ray, max_fraction, &x->box, &t_enter)) {
            if (x->height == 0) {
                const f32 r = fn(user, ray, n, x->value, max_fraction);
                if (!(r > 0.0f)) /* <= 0 or NaN: stop */
                    return 0.0f;
                if (r < max_fraction)
                    max_fraction = r;
            } else {
                n = x->child1;
                continue;
            }
        }
        n = next_skip(t, n);
    }
    return max_fraction;
}

/* ---- Validation --------------------------------------------------------------------------- */

#define TREE_CHECK(cond, ...)                                                                      \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            DE_WARN(de__physics_log(), TREE_NAME "_validate: " __VA_ARGS__);                       \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

bool TREE_(validate)(const TREE_T *t) {
    const TREE_POOL *pool = t->pool;
    const TREE_NODE *nodes = pool->nodes;
    if (t->root == TREE_NULL) {
        TREE_CHECK(t->leaf_count == 0 && t->node_count == 0, "empty tree with %u leaves %u nodes",
                   t->leaf_count, t->node_count);
        return true;
    }
    TREE_CHECK(t->root < pool->high_water, "root %u out of range", t->root);
    TREE_CHECK(nodes[t->root].parent == TREE_NULL, "root %u has a parent", t->root);
    u32 leaves = 0, count = 0;
    u32 n = t->root;
    while (n != TREE_NULL) {
        TREE_CHECK(n < pool->high_water, "node %u out of range", n);
        const TREE_NODE *x = &nodes[n];
        TREE_CHECK(x->height != TREE_NULL, "node %u is on the free list", n);
        ++count;
        TREE_CHECK(count <= pool->used, "more nodes than allocated (cycle?)");
        if (x->height == 0) {
            TREE_CHECK(x->child1 == TREE_NULL && x->child2 == TREE_NULL, "leaf %u has children", n);
            TREE_CHECK(box_ordered(&x->box), "leaf %u has an inverted box", n);
            ++leaves;
            n = next_skip(t, n);
            continue;
        }
        const u32 c1 = x->child1, c2 = x->child2;
        TREE_CHECK(c1 < pool->high_water && c2 < pool->high_water && c1 != c2,
                   "node %u has bad children %u %u", n, c1, c2);
        TREE_CHECK(nodes[c1].parent == n && nodes[c2].parent == n,
                   "children of %u do not point back", n);
        TREE_CHECK(x->value == TREE_NULL, "internal node %u has a value", n);
        TREE_CHECK(x->height == 1u + max_u32(nodes[c1].height, nodes[c2].height),
                   "node %u height %u is not 1 + max(%u, %u)", n, x->height, nodes[c1].height,
                   nodes[c2].height);
        const TREE_BOX u = box_union(&nodes[c1].box, &nodes[c2].box);
        TREE_CHECK(box_equal(&u, &x->box), "node %u box is not the union of its children", n);
        n = c1;
    }
    TREE_CHECK(leaves == t->leaf_count, "%u leaves reachable, %u recorded", leaves, t->leaf_count);
    TREE_CHECK(count == t->node_count, "%u nodes reachable, %u recorded", count, t->node_count);
    TREE_CHECK(t->node_count == 2u * t->leaf_count - 1u, "%u nodes for %u leaves", t->node_count,
               t->leaf_count);
    return true;
}

#undef TREE_CHECK
