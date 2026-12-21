/*
 * broadphase_impl.inl: static + dynamic AABB trees and the sorted pair list, written once for the
 * 3D broadphase (broadphase/broadphase.c, DENG-133) and the 2D broadphase (2d/broadphase2d.c,
 * DENG-253). Each of those files defines the names and box helpers below, then includes this file
 * once (DENG-1397). Code that only one dimension has is under "#if BP_DIM == 3".
 *
 *   BP_DIM                  2 or 3
 *   BP_T, BP_DESC, BP_PAIR, BP_STATS_T, BP_QUERY_FN, BP_RAY_FN   the broadphase's types
 *   BP_NAME                 the public prefix as a string ("de__broadphase"), for error messages
 *   BP_LOG_NAME, BP_RAISE_HINT   the overflow warning's subject and its "raise ..." advice
 *   BP_WORLD, BP_BODIES     the world and body pool types
 *   BP_BOX, BP_VEC          the box and vector types (de_aabb / de_aabb2d, de_vec3 / de_vec2)
 *   BP_TREE_COUNT, BP_TREE_STATIC, BP_TREE_DYNAMIC, BP_MIN_PAIRS   the header's constants
 *   BP_EXT_VTBL, BP_EXT_SET, BP_EXT_ID   the world extension slot
 *   BP_GET, BP_SHOULD_COLLIDE, BP_FILTER_TEST   the header's state and filter helpers
 *   BP_OVERLAP, BP_CONTAINS, BP_GROW, BP_WITHIN   box helpers (BP_GROW: grown by a distance and
 *                           rounded outward; BP_WITHIN: overlap or within a distance)
 *   BP_TREE*                the tree's types and functions (de__tree_* / de__tree2d_*)
 *   BP_CREATE .. BP_RAYCAST the public functions this file defines
 * and the static helper box_valid (the box is ordered on every axis: the body has a shape).
 */

/* ---- State -------------------------------------------------------------------------------- */

struct BP_T {
    const de_allocator *alloc;
    u32 capacity;  /**< max_bodies */
    u32 max_pairs; /**< capacity of every pair buffer */
    f32 margin;
    f32 pair_distance; /**< DENG-135: output pairs whose boxes are this close (0..margin) */

    BP_TREE_POOL pool;
    BP_TREE trees[BP_TREE_COUNT];

    u32 *proxy; /**< [capacity] leaf of body i, or BP_TREE_NULL */
    /* DENG-219: predictive growth of body i's box (set_predict). */
    BP_VEC *grow_lo; /**< [capacity] subtracted from world_aabb.min */
    BP_VEC *grow_hi; /**< [capacity] added to world_aabb.max */
    u8 *grown;       /**< [capacity] 1 when body i has a non-zero growth */
    u8 *moved;       /**< [capacity] 1 when the proxy was (re)inserted since the last pair pass */
    u32 moved_count;

    u64 *cand[2]; /**< [max_pairs] sorted unique candidate keys; cand[cur] is live */
    u32 cur;
    u32 cand_count;

    de_sort_key64 *fresh; /**< [max_pairs] keys found by this update's queries */
    u32 fresh_count;
    bool fresh_overflow;

    BP_PAIR *pairs; /**< [max_pairs] output */
    u32 pair_count;

    /* de_radix_sort_u64 scratch: a fixed buffer behind an allocator interface. */
    u8 *sort_buf;
    size_t sort_buf_size;
    bool sort_busy;
    de_allocator sort_alloc;

    bool requery_all;     /**< after an overflow: query every proxy on the next update */
    bool overflow_logged; /**< warned since the last update that fit */
    u32 queried;
    u32 overflows;

    /* Query context of the pair pass. */
    const BP_WORLD *qp;
    u32 qbody;

    void *block; /**< the one allocation behind proxy .. sort_buf */
    size_t block_size;
};

static u64 pair_key(u32 a, u32 b) {
    return a < b ? ((u64)a << 32) | (u64)b : ((u64)b << 32) | (u64)a;
}
static u32 key_a(u64 k) {
    return (u32)(k >> 32);
}
static u32 key_b(u64 k) {
    return (u32)(k & 0xFFFFFFFFu);
}

static u32 tree_of(const BP_WORLD *p, u32 i) {
    return p->bodies.type[i] == (u8)DE_BODY_STATIC ? (u32)BP_TREE_STATIC : (u32)BP_TREE_DYNAMIC;
}

/* DENG-219: body i's world box grown by its predictive growth, rounded outward (f64). */
static BP_BOX predict_box(const BP_T *bp, const BP_BODIES *b, u32 i) {
    const BP_BOX *w = &b->world_aabb[i];
    if (!bp->grown[i])
        return *w;
    const BP_VEC lo = bp->grow_lo[i], hi = bp->grow_hi[i];
    BP_BOX r;
    r.min.x = de__f32_round_down((f64)w->min.x - (f64)lo.x);
    r.min.y = de__f32_round_down((f64)w->min.y - (f64)lo.y);
#if BP_DIM == 3
    r.min.z = de__f32_round_down((f64)w->min.z - (f64)lo.z);
#endif
    r.max.x = de__f32_round_up((f64)w->max.x + (f64)hi.x);
    r.max.y = de__f32_round_up((f64)w->max.y + (f64)hi.y);
#if BP_DIM == 3
    r.max.z = de__f32_round_up((f64)w->max.z + (f64)hi.z);
#endif
    return r;
}

static void clear_predict(BP_T *bp, u32 i) {
#if BP_DIM == 3
    const de_vec3 zero = {0.0f, 0.0f, 0.0f};
    bp->grow_lo[i] = zero;
    bp->grow_hi[i] = zero;
#else
    bp->grow_lo[i] = de__v2(0.0f, 0.0f);
    bp->grow_hi[i] = de__v2(0.0f, 0.0f);
#endif
    bp->grown[i] = 0;
}

/* ---- Fixed scratch allocator for the radix sort ------------------------------------------- */

static void *sort_scratch_alloc(void *user, size_t size, size_t align, u32 tag) {
    BP_T *bp = (BP_T *)user;
    (void)tag;
    if (bp->sort_busy || size > bp->sort_buf_size || align > 16u)
        return NULL;
    bp->sort_busy = true;
    return bp->sort_buf;
}
static void *sort_scratch_realloc(void *user, void *ptr, size_t old_size, size_t new_size,
                                  size_t align, u32 tag) {
    (void)user;
    (void)ptr;
    (void)old_size;
    (void)new_size;
    (void)align;
    (void)tag;
    return NULL;
}
static void sort_scratch_free(void *user, void *ptr, size_t size) {
    BP_T *bp = (BP_T *)user;
    (void)ptr;
    (void)size;
    bp->sort_busy = false;
}

/* ---- Proxies ------------------------------------------------------------------------------ */

static void mark_moved(BP_T *bp, u32 i) {
    if (!bp->moved[i]) {
        bp->moved[i] = 1;
        ++bp->moved_count;
    }
}

static void proxy_insert(BP_WORLD *p, BP_T *bp, u32 i) {
    if (!box_valid(&p->bodies.world_aabb[i])) /* no shape: no proxy */
        return;
    const BP_BOX pbox = predict_box(bp, &p->bodies, i);
    const u32 leaf = BP_TREE_INSERT(&bp->trees[tree_of(p, i)], BP_GROW(&pbox, bp->margin), i);
    /* The pool holds 2 * max_bodies nodes: one leaf and at most one internal node per body. */
    DE_ASSERT(leaf != BP_TREE_NULL);
    bp->proxy[i] = leaf;
    if (leaf != BP_TREE_NULL)
        mark_moved(bp, i);
}

static void proxy_remove(BP_WORLD *p, BP_T *bp, u32 i) {
    if (bp->proxy[i] == BP_TREE_NULL)
        return;
    BP_TREE_REMOVE(&bp->trees[tree_of(p, i)], bp->proxy[i]);
    bp->proxy[i] = BP_TREE_NULL;
    if (bp->moved[i]) {
        bp->moved[i] = 0;
        --bp->moved_count;
    }
}

/* ---- Slot callbacks ----------------------------------------------------------------------- */

static void bp_free(BP_T *bp) {
    const de_allocator *a = bp->alloc;
    BP_TREE_POOL_FREE(&bp->pool, a);
    if (bp->block != NULL)
        DE_FREE(a, bp->block, bp->block_size);
    DE_FREE(a, bp, sizeof *bp);
}

static void ext_destroy(BP_WORLD *p, void *state) {
    (void)p;
    bp_free((BP_T *)state);
}

static void ext_body_added(BP_WORLD *p, void *state, u32 index) {
    BP_T *bp = (BP_T *)state;
    clear_predict(bp, index);
    proxy_insert(p, bp, index);
}

static void ext_body_removed(BP_WORLD *p, void *state, u32 index) {
    BP_T *bp = (BP_T *)state;
    proxy_remove(p, bp, index);
    clear_predict(bp, index);
}

static const BP_EXT_VTBL k_bp_vtbl = {ext_destroy, ext_body_added, ext_body_removed};

/* ---- Create ------------------------------------------------------------------------------- */

#define BP_ALIGN 16u

static size_t align_up(size_t x) {
    return (x + (BP_ALIGN - 1u)) & ~(size_t)(BP_ALIGN - 1u);
}

de_result BP_CREATE(BP_WORLD *p, const BP_DESC *desc) {
    if (p == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, BP_NAME "_create: world is NULL");
    if (BP_GET(p) != NULL)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, BP_NAME "_create: broadphase exists");
    BP_DESC d;
    if (desc != NULL)
        d = *desc;
    else
        memset(&d, 0, sizeof d);
    if (!de__f32_finite(d.margin) || d.margin < 0.0f)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, BP_NAME "_create: bad margin");

#if BP_DIM == 3
    /* The 3D margin and pair capacity fall back to cvars. */
    const de_cvar mcv = margin_cvar();
    const de_cvar pcv = max_pairs_cvar();
    f32 margin = d.margin;
    if (margin == 0.0f)
        margin = DE_HANDLE_VALID(mcv) ? (f32)de_cvar_float(mcv) : DE__BP_DEFAULT_MARGIN;
    if (!de__f32_finite(margin) || margin < 0.0f)
        margin = DE__BP_DEFAULT_MARGIN;
#else
    const f32 margin = d.margin == 0.0f ? DE__BP2D_DEFAULT_MARGIN : d.margin;
#endif
    const u32 capacity = p->bodies.capacity;
    u64 max_pairs = d.max_pairs;
#if BP_DIM == 3
    if (max_pairs == 0 && DE_HANDLE_VALID(pcv) && de_cvar_int(pcv) > 0)
        max_pairs = (u64)de_cvar_int(pcv);
#endif
    if (max_pairs == 0) {
        max_pairs = 4u * (u64)capacity;
        if (max_pairs < BP_MIN_PAIRS)
            max_pairs = BP_MIN_PAIRS;
    }
    if (max_pairs > 0x7FFFFFFFu)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, BP_NAME "_create: max_pairs too large");

    const de_allocator *a = p->alloc;
    BP_T *bp = (BP_T *)DE_ALLOC(a, sizeof *bp, DE_ALIGNOF(BP_T), DE_MEM_PHYSICS);
    if (bp == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, BP_NAME "_create: state");
    memset(bp, 0, sizeof *bp);
    bp->alloc = a;
    bp->capacity = capacity;
    bp->max_pairs = (u32)max_pairs;
    bp->margin = margin;
    bp->pool.free_head = BP_TREE_NULL;

    /* One block: proxy, moved, cand[0], cand[1], fresh, pairs, sort scratch, and (DENG-219)
     * grow_lo, grow_hi, grown. */
    const size_t mp = (size_t)max_pairs;
    enum { NB = 10 };
    size_t off[NB], size = 0;
    const size_t bytes[NB] = {sizeof(u32) * capacity,     sizeof(u8) * capacity,
                              sizeof(u64) * mp,           sizeof(u64) * mp,
                              sizeof(de_sort_key64) * mp, sizeof(BP_PAIR) * mp,
                              sizeof(de_sort_key64) * mp, sizeof(BP_VEC) * capacity,
                              sizeof(BP_VEC) * capacity,  sizeof(u8) * capacity};
    for (u32 k = 0; k < NB; ++k) {
        off[k] = align_up(size);
        size = off[k] + bytes[k];
    }
    size = align_up(size);
    u8 *block = (u8 *)DE_ALLOC(a, size, BP_ALIGN, DE_MEM_PHYSICS);
    if (block == NULL) {
        DE_FREE(a, bp, sizeof *bp);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, BP_NAME "_create: %zu bytes of pair buffers", size);
    }
    memset(block, 0, size);
    bp->block = block;
    bp->block_size = size;
    bp->proxy = (u32 *)(block + off[0]);
    bp->moved = block + off[1];
    bp->cand[0] = (u64 *)(block + off[2]);
    bp->cand[1] = (u64 *)(block + off[3]);
    bp->fresh = (de_sort_key64 *)(block + off[4]);
    bp->pairs = (BP_PAIR *)(block + off[5]);
    bp->sort_buf = block + off[6];
    bp->sort_buf_size = bytes[6];
    bp->grow_lo = (BP_VEC *)(block + off[7]); /* zeroed with the block: no growth */
    bp->grow_hi = (BP_VEC *)(block + off[8]);
    bp->grown = block + off[9];
    bp->sort_alloc.alloc = sort_scratch_alloc;
    bp->sort_alloc.realloc = sort_scratch_realloc;
    bp->sort_alloc.free = sort_scratch_free;
    bp->sort_alloc.user = bp;
    for (u32 i = 0; i < capacity; ++i)
        bp->proxy[i] = BP_TREE_NULL;

    /* Each body has one leaf and adds at most one internal node to its tree. */
    const de_result r = BP_TREE_POOL_INIT(&bp->pool, a, 2u * capacity);
    if (r != DE_OK) {
        bp_free(bp);
        return r;
    }
    for (u32 t = 0; t < BP_TREE_COUNT; ++t)
        BP_TREE_INIT(&bp->trees[t], &bp->pool);

    for (u32 i = 0; i < p->bodies.high_water; ++i)
        if (p->bodies.alive[i])
            proxy_insert(p, bp, i);

    BP_EXT_SET(p, BP_EXT_ID, bp, &k_bp_vtbl);
    return DE_OK;
}

de_result BP_ENSURE(BP_WORLD *p, BP_T **out) {
    if (p == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, BP_NAME "_ensure: world is NULL");
    BP_T *bp = BP_GET(p);
    if (bp == NULL) {
        DE_TRY(BP_CREATE(p, NULL));
        bp = BP_GET(p);
    }
    if (out != NULL)
        *out = bp;
    return DE_OK;
}

/* ---- Update ------------------------------------------------------------------------------- */

static void sync(BP_WORLD *p, BP_T *bp) {
    const BP_BODIES *b = &p->bodies;
    for (u32 i = 0; i < b->high_water; ++i) {
        const u32 leaf = bp->proxy[i];
        if (!b->alive[i] || leaf == BP_TREE_NULL)
            continue;
        BP_TREE *t = &bp->trees[tree_of(p, i)];
        const BP_BOX fat = BP_TREE_BOX(t, leaf);
        /* The fat box holds the predictive box (DENG-219; the world box without growth), and
         * with a pair distance d (DENG-135) that box grown by d, so two predictive boxes within
         * d of each other always have overlapping fat boxes. */
        const BP_BOX pbox = predict_box(bp, b, i);
        const BP_BOX need = bp->pair_distance > 0.0f ? BP_GROW(&pbox, bp->pair_distance) : pbox;
        if (BP_CONTAINS(&fat, &need))
            continue;
        BP_TREE_MOVE(t, leaf, BP_GROW(&pbox, bp->margin));
        mark_moved(bp, i);
    }
}

void BP_SYNC(BP_WORLD *p) {
    BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp != NULL)
        sync(p, bp);
}

/* Fat boxes of live bodies a and b overlap (both have proxies). */
static bool fat_overlap(const BP_WORLD *p, const BP_T *bp, u32 a, u32 b) {
    const BP_BOX ba = BP_TREE_BOX(&bp->trees[tree_of(p, a)], bp->proxy[a]);
    const BP_BOX bb = BP_TREE_BOX(&bp->trees[tree_of(p, b)], bp->proxy[b]);
    return BP_OVERLAP(&ba, &bb);
}

/* Pair pass query callback: body `qbody` (moved) found body `j`. */
static bool pair_query_cb(void *user, u32 leaf, u32 j) {
    BP_T *bp = (BP_T *)user;
    const u32 i = bp->qbody;
    (void)leaf;
    if (j == i)
        return true;
    /* Both moved: j's own query records the pair when j < i (each query that can find the
     * other does: a dynamic body searches both trees, the others the dynamic tree). */
    if (bp->moved[j] && j < i)
        return true;
    if (!BP_SHOULD_COLLIDE(bp->qp, i, j))
        return true;
    if (bp->fresh_count >= bp->max_pairs) {
        bp->fresh_overflow = true;
        return false;
    }
    de_sort_key64 *k = &bp->fresh[bp->fresh_count++];
    k->key = pair_key(i, j);
    k->index = 0;
    return true;
}

static void log_overflow(BP_T *bp, u32 needed) {
    ++bp->overflows;
    if (bp->overflow_logged)
        return;
    bp->overflow_logged = true;
    DE_WARN(de__physics_log(),
            BP_LOG_NAME ": more than %u candidate pairs (at least %u); pairs are missing until "
                        "the count drops (raise " BP_RAISE_HINT ")",
            bp->max_pairs, needed);
}

de_result BP_UPDATE(BP_WORLD *p) {
    BP_T *bp = NULL;
    DE_TRY(BP_ENSURE(p, &bp));
    const BP_BODIES *b = &p->bodies;

    /* 1. Proxies follow their bodies. */
    sync(p, bp);

    /* 2. Drop candidates that no longer apply (a body died, its index was reused by a body that
     *    may not collide, or the fat boxes separated). Order is kept. */
    u64 *cand = bp->cand[bp->cur];
    u32 n = 0;
    for (u32 k = 0; k < bp->cand_count; ++k) {
        const u64 key = cand[k];
        const u32 a = key_a(key), c = key_b(key);
        if (!b->alive[a] || !b->alive[c] || bp->proxy[a] == BP_TREE_NULL ||
            bp->proxy[c] == BP_TREE_NULL || !BP_SHOULD_COLLIDE(p, a, c) ||
            !fat_overlap(p, bp, a, c))
            continue;
        cand[n++] = key;
    }
    bp->cand_count = n;

    /* 3. Query the moved proxies for new candidates, in ascending body index. A dynamic body
     *    searches both trees, the others the dynamic tree only (static-static, kinematic-static
     *    and kinematic-kinematic pairs never collide). */
    bool overflow = false;
    if (bp->requery_all) {
        bp->requery_all = false;
        for (u32 i = 0; i < b->high_water; ++i)
            if (b->alive[i] && bp->proxy[i] != BP_TREE_NULL)
                mark_moved(bp, i);
    }
    bp->fresh_count = 0;
    bp->fresh_overflow = false;
    bp->queried = 0;
    bp->qp = p;
    if (bp->moved_count > 0) {
        for (u32 i = 0; i < b->high_water && !bp->fresh_overflow; ++i) {
            if (!bp->moved[i])
                continue;
            ++bp->queried;
            const u32 leaf = bp->proxy[i];
            const u32 ti = tree_of(p, i);
            const BP_BOX fat = BP_TREE_BOX(&bp->trees[ti], leaf);
            bp->qbody = i;
            if (b->type[i] == (u8)DE_BODY_DYNAMIC &&
                !BP_TREE_QUERY(&bp->trees[BP_TREE_STATIC], fat, pair_query_cb, bp))
                break;
            if (!BP_TREE_QUERY(&bp->trees[BP_TREE_DYNAMIC], fat, pair_query_cb, bp))
                break;
        }
        memset(bp->moved, 0, b->high_water);
        bp->moved_count = 0;
    }
    if (bp->fresh_overflow)
        overflow = true;

    /* 4. Sort the new keys, then merge them into the candidates without duplicates. */
    if (bp->fresh_count > 0) {
        const de_result sr = de_radix_sort_u64(bp->fresh, bp->fresh_count, &bp->sort_alloc);
        DE_ASSERT(sr == DE_OK); /* the scratch buffer holds max_pairs keys */
        (void)sr;
        u64 *out = bp->cand[bp->cur ^ 1u];
        const de_sort_key64 *fr = bp->fresh;
        u32 i = 0, j = 0, m = 0;
        const u32 nc = bp->cand_count, nf = bp->fresh_count;
        while (i < nc || j < nf) {
            u64 key;
            if (j >= nf || (i < nc && cand[i] < fr[j].key)) {
                key = cand[i++];
            } else if (i >= nc || fr[j].key < cand[i]) {
                key = fr[j++].key;
            } else {
                key = cand[i++];
                ++j;
            }
            while (j < nf && fr[j].key == key) /* duplicates in the new keys */
                ++j;
            if (m >= bp->max_pairs) {
                overflow = true;
                break;
            }
            out[m++] = key;
        }
        bp->cur ^= 1u;
        bp->cand_count = m;
        cand = out;
    }

    /* 5. Output: the candidates whose predictive boxes (DENG-219; world AABBs without growth)
     *    overlap (or are within pair_distance), already sorted. */
    u32 np = 0;
    for (u32 k = 0; k < bp->cand_count; ++k) {
        const u32 a = key_a(cand[k]), c = key_b(cand[k]);
        const BP_BOX ba = predict_box(bp, b, a), bb = predict_box(bp, b, c);
        if (!BP_WITHIN(&ba, &bb, bp->pair_distance))
            continue;
        bp->pairs[np].a = a;
        bp->pairs[np].b = c;
        ++np;
    }
    bp->pair_count = np;

#if defined(DE_DEBUG)
    DE_ASSERT(BP_VALIDATE(p));
#endif

    if (overflow) {
        bp->requery_all = true;
        log_overflow(bp, bp->cand_count + bp->fresh_count);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, BP_NAME "_update: more than %u pairs", bp->max_pairs);
    }
    bp->overflow_logged = false;
    return DE_OK;
}

void BP_SET_PAIR_DISTANCE(BP_WORLD *p, f32 distance) {
    BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp == NULL)
        return;
    if (!de__f32_finite(distance) || !(distance > 0.0f))
        distance = 0.0f;
    bp->pair_distance = de__minf(distance, bp->margin);
}

BP_BOX BP_PREDICT_BOX(const BP_WORLD *p, u32 index) {
    const BP_T *bp = BP_GET(p);
    if (bp == NULL)
        return p->bodies.world_aabb[index];
    return predict_box(bp, &p->bodies, index);
}

void BP_PAIRS(const BP_WORLD *p, const BP_PAIR **pairs, u32 *count) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (pairs != NULL)
        *pairs = bp != NULL ? bp->pairs : NULL;
    if (count != NULL)
        *count = bp != NULL ? bp->pair_count : 0u;
}

void BP_STATS(const BP_WORLD *p, BP_STATS_T *out) {
    memset(out, 0, sizeof *out);
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp == NULL)
        return;
    for (u32 t = 0; t < BP_TREE_COUNT; ++t) {
        out->proxies[t] = bp->trees[t].leaf_count;
        out->nodes[t] = bp->trees[t].node_count;
        out->height[t] = BP_TREE_HEIGHT(&bp->trees[t]);
    }
    out->moved = bp->moved_count;
    out->queried = bp->queried;
    out->candidates = bp->cand_count;
    out->pairs = bp->pair_count;
    out->max_pairs = bp->max_pairs;
    out->overflows = bp->overflows;
    out->margin = bp->margin;
}

/* ---- Validation --------------------------------------------------------------------------- */

#define BP_CHECK(cond, ...)                                                                        \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            DE_WARN(de__physics_log(), BP_NAME "_validate: " __VA_ARGS__);                         \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

bool BP_VALIDATE(const BP_WORLD *p) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp == NULL)
        return true;
    for (u32 t = 0; t < BP_TREE_COUNT; ++t)
        if (!BP_TREE_VALIDATE(&bp->trees[t]))
            return false;
    const BP_BODIES *b = &p->bodies;
    u32 proxies[BP_TREE_COUNT] = {0, 0};
    for (u32 i = 0; i < bp->capacity; ++i) {
        const u32 leaf = bp->proxy[i];
        const bool want = i < b->high_water && b->alive[i] && box_valid(&b->world_aabb[i]);
        if (!want) {
            BP_CHECK(leaf == BP_TREE_NULL, "body %u has a proxy but no live shape", i);
            continue;
        }
        BP_CHECK(leaf != BP_TREE_NULL, "body %u has no proxy", i);
        const u32 ti = tree_of(p, i);
        const BP_TREE *t = &bp->trees[ti];
        BP_CHECK(leaf < bp->pool.high_water, "body %u leaf %u out of range", i, leaf);
        const BP_TREE_NODE *x = &bp->pool.nodes[leaf];
        BP_CHECK(x->height == 0 && x->value == i, "body %u leaf %u is not its leaf", i, leaf);
        u32 r = leaf;
        while (bp->pool.nodes[r].parent != BP_TREE_NULL)
            r = bp->pool.nodes[r].parent;
        BP_CHECK(r == t->root, "body %u is in the wrong tree", i);
#if BP_DIM == 3
        /* 3D checks the world box, 2D the predictive box. */
        BP_CHECK(BP_CONTAINS(&x->box, &b->world_aabb[i]),
                 "body %u fat box does not contain its world box (sync missing)", i);
#else
        const BP_BOX pbox = predict_box(bp, b, i);
        BP_CHECK(BP_CONTAINS(&x->box, &pbox),
                 "body %u fat box does not contain its box (sync missing)", i);
#endif
        ++proxies[ti];
    }
    for (u32 t = 0; t < BP_TREE_COUNT; ++t)
        BP_CHECK(proxies[t] == bp->trees[t].leaf_count, "tree %u has %u leaves, %u proxies", t,
                 bp->trees[t].leaf_count, proxies[t]);
    BP_CHECK(bp->pool.used == bp->trees[0].node_count + bp->trees[1].node_count,
             "pool uses %u nodes, trees hold %u", bp->pool.used,
             bp->trees[0].node_count + bp->trees[1].node_count);
    return true;
}

/* ---- Queries ------------------------------------------------------------------------------ */

const BP_TREE *BP_TREE_GET(const BP_WORLD *p, u32 tree) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    return bp != NULL && tree < BP_TREE_COUNT ? &bp->trees[tree] : NULL;
}

#ifdef BP_PROXY /* 3D only: no 2D caller */
u32 BP_PROXY(const BP_WORLD *p, u32 index) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    return bp != NULL && index < bp->capacity ? bp->proxy[index] : BP_TREE_NULL;
}
#endif

typedef struct query_ctx {
    const BP_WORLD *p;
    const de_collision_filter *filter;
    BP_QUERY_FN fn;
    BP_RAY_FN ray_fn;
    void *user;
    bool stopped; /**< the ray callback returned <= 0 */
} query_ctx;

static bool query_cb(void *user, u32 leaf, u32 body) {
    const query_ctx *c = (const query_ctx *)user;
    (void)leaf;
    if (c->filter != NULL && !BP_FILTER_TEST(*c->filter, c->p->bodies.filter[body]))
        return true;
    return c->fn(c->user, body);
}

bool BP_QUERY_AABB(const BP_WORLD *p, BP_BOX box, const de_collision_filter *filter, BP_QUERY_FN fn,
                   void *user) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp == NULL || fn == NULL)
        return true;
    query_ctx c = {p, filter, fn, NULL, user, false};
    for (u32 t = 0; t < BP_TREE_COUNT; ++t)
        if (!BP_TREE_QUERY(&bp->trees[t], box, query_cb, &c))
            return false;
    return true;
}

static f32 ray_cb(void *user, const BP_TREE_RAY *ray, u32 leaf, u32 body, f32 max_fraction) {
    query_ctx *c = (query_ctx *)user;
    (void)leaf;
    if (c->filter != NULL && !BP_FILTER_TEST(*c->filter, c->p->bodies.filter[body]))
        return max_fraction;
    const f32 r = c->ray_fn(c->user, ray, body, max_fraction);
    if (!(r > 0.0f))
        c->stopped = true;
    return r;
}

f32 BP_RAYCAST(const BP_WORLD *p, const BP_TREE_RAY *ray, const de_collision_filter *filter,
               BP_RAY_FN fn, void *user) {
    const BP_T *bp = p != NULL ? BP_GET(p) : NULL;
    if (bp == NULL || fn == NULL || ray == NULL)
        return ray != NULL ? ray->max_fraction : 0.0f;
    query_ctx c = {p, filter, NULL, fn, user, false};
    BP_TREE_RAY r = *ray;
    for (u32 t = 0; t < BP_TREE_COUNT; ++t) {
        r.max_fraction = BP_TREE_RAYCAST(&bp->trees[t], &r, ray_cb, &c);
        if (c.stopped)
            return 0.0f;
    }
    return r.max_fraction;
}
