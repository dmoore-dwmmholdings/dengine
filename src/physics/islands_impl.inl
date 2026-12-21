/*
 * islands_impl.inl: the awake set, wake requests and the islands of each step, written once for
 * the 3D world (islands.c, DENG-218, DENG-222) and the 2D world (2d/islands2d.c, DENG-254). Each
 * of those files defines the names below, then includes this file once (DENG-1397), like
 * sleep_impl.inl. Code that only one dimension has is under "#if IS_DIM == 3".
 *
 *   IS_DIM                  2 or 3
 *   IS_WORLD, IS_BODIES     the world and body pool types
 *   IS_ISLANDS, IS_ISLAND, IS_SOLVER, IS_SOLVER_BODY, IS_CONSTRAINT, IS_CONTACT_END   types
 *   IS_POSITION, IS_ROTATION   the f64 position and the rotation types of a body
 *   IS_NONE, IS_KEEP_AWAKE  the "no island" id and the keep-awake island flag
 *   IS_BODY_DYNAMIC, IS_BODY_KINEMATIC, IS_WRITE_A, IS_WRITE_B, IS_END_REMOVED   flags
 *   IS_READ_SETTINGS, IS_BODY_ALIVE, IS_CONTACTS_ENDED, IS_ADD_AWAKE   helpers
 *   IS_BYTES .. IS_BUILD    the functions this file defines
 *
 * Islands are rebuilt every step after the gather (IS_BUILD): a union-find over the solver slots
 * of the awake bodies, visiting the constraint records in record order. Only records whose two
 * sides are writable (awake dynamic bodies) link. The lower root always wins, so the root is the
 * lowest slot and the island id is the lowest body index of the island, whatever the union
 * order. Each island's solve origin is the f64 position of its lowest body (DENG-222).
 *
 * Determinism (SPEC §5.7): bodies in ascending index, records in record order.
 */

/* ================================ Layout =============================================== */

#define IS_ALIGN 16u

static size_t is_align(size_t x) {
    return (x + (IS_ALIGN - 1u)) & ~(size_t)(IS_ALIGN - 1u);
}

typedef struct is_layout {
    size_t sleeping, sleep_island, timer, rest_position, rest_rotation, wake_mark, wake_list,
        parent, island_of_slot, islands, island_bodies, size;
} is_layout;

static is_layout is_layout_of(u32 cap) {
    const size_t n = cap, slots = (size_t)cap + 1u;
    is_layout l;
    size_t off = is_align(sizeof(IS_ISLANDS));
    l.sleeping = off;
    off = is_align(off + n);
    l.sleep_island = off;
    off = is_align(off + sizeof(u32) * n);
    l.timer = off;
    off = is_align(off + sizeof(f32) * n);
    l.rest_position = off;
    off = is_align(off + sizeof(IS_POSITION) * n);
    l.rest_rotation = off;
    off = is_align(off + sizeof(IS_ROTATION) * n);
    l.wake_mark = off;
    off = is_align(off + n);
    l.wake_list = off;
    off = is_align(off + sizeof(u32) * n);
    l.parent = off;
    off = is_align(off + sizeof(u32) * slots);
    l.island_of_slot = off;
    off = is_align(off + sizeof(u32) * slots);
    l.islands = off;
    off = is_align(off + sizeof(IS_ISLAND) * n);
    l.island_bodies = off;
    off = is_align(off + sizeof(u32) * n);
    l.size = off;
    return l;
}

size_t IS_BYTES(u32 capacity) {
    return is_layout_of(capacity).size;
}

IS_ISLANDS *IS_INIT(void *mem, u32 capacity) {
    const is_layout l = is_layout_of(capacity);
    u8 *m = (u8 *)mem;
    IS_ISLANDS *is = (IS_ISLANDS *)mem;
    memset(is, 0, sizeof *is);
    is->capacity = capacity;
    is->sleeping = m + l.sleeping;
    is->sleep_island = (u32 *)(void *)(m + l.sleep_island);
    is->timer = (f32 *)(void *)(m + l.timer);
    is->rest_position = (IS_POSITION *)(void *)(m + l.rest_position);
    is->rest_rotation = (IS_ROTATION *)(void *)(m + l.rest_rotation);
    is->wake_mark = m + l.wake_mark;
    is->wake_list = (u32 *)(void *)(m + l.wake_list);
    is->parent = (u32 *)(void *)(m + l.parent);
    is->island_of_slot = (u32 *)(void *)(m + l.island_of_slot);
    is->islands = (IS_ISLAND *)(void *)(m + l.islands);
    is->island_bodies = (u32 *)(void *)(m + l.island_bodies);
    for (u32 i = 0; i < capacity; ++i)
        is->sleep_island[i] = IS_NONE;
    IS_READ_SETTINGS(is);
    return is;
}

/* ================================ Awake set ============================================ */

/* A sleeping body that the user changed since it fell asleep: a velocity (it had zero) or another
 * pose (de_body_set_transform). Bit compare, so only a real change wakes it. */
static bool user_changed(const IS_WORLD *p, const IS_ISLANDS *is, u32 i) {
    const IS_BODIES *b = &p->bodies;
#if IS_DIM == 3
    const de_vec3 v = b->linear_velocity[i], w = b->angular_velocity[i];
    if (v.x != 0.0f || v.y != 0.0f || v.z != 0.0f || w.x != 0.0f || w.y != 0.0f || w.z != 0.0f)
        return true;
#else
    const de_vec2 v = b->linear_velocity[i];
    if (v.x != 0.0f || v.y != 0.0f || b->angular_velocity[i] != 0.0f)
        return true;
#endif
    return memcmp(&b->position[i], &is->rest_position[i], sizeof(IS_POSITION)) != 0 ||
           memcmp(&b->rotation[i], &is->rest_rotation[i], sizeof(IS_ROTATION)) != 0;
}

/* The surviving side of a contact that ended because the other body was destroyed (or its index
 * reused): the end record still names that side's generation. */
static void wake_survivor(IS_WORLD *p, IS_ISLANDS *is, u32 body, u32 gen) {
    if (body < is->capacity && IS_BODY_ALIVE(p, body) && p->bodies.generation[body] == gen &&
        is->sleeping[body])
        IS_REQUEST_WAKE(is, body);
}

void IS_UPDATE(IS_WORLD *p, IS_SOLVER *s) {
    IS_ISLANDS *is = s->islands;
    const u32 sleeping_before = is->stats.sleeping_bodies;
    memset(&is->stats, 0, sizeof is->stats);
    is->stats.sleeping_bodies = sleeping_before;
    is->island_count = 0;
    if (sleeping_before != 0u) {
        const IS_CONTACT_END *ends = NULL;
        u32 n = 0;
        IS_CONTACTS_ENDED(p, &ends, &n);
        for (u32 k = 0; k < n; ++k) {
            if ((ends[k].flags & IS_END_REMOVED) == 0u)
                continue;
            wake_survivor(p, is, ends[k].key.a, ends[k].gen_a);
            wake_survivor(p, is, ends[k].key.b, ends[k].gen_b);
        }
        const IS_BODIES *b = &p->bodies;
        for (u32 i = 0; i < b->high_water; ++i)
            if (is->sleeping[i] && !is->wake_mark[is->sleep_island[i]] && user_changed(p, is, i))
                IS_REQUEST_WAKE(is, i);
    }
    IS_COLLECT_AWAKE(p, s);
}

void IS_REQUEST_WAKE(IS_ISLANDS *is, u32 body) {
    if (body >= is->capacity || !is->sleeping[body])
        return;
    const u32 id = is->sleep_island[body];
    DE_ASSERT(id < is->capacity);
    if (is->wake_mark[id])
        return;
    is->wake_mark[id] = 1u;
    is->wake_list[is->wake_count++] = id;
}

void IS_COLLECT_AWAKE(IS_WORLD *p, IS_SOLVER *s) {
    IS_ISLANDS *is = s->islands;
    const IS_BODIES *b = &p->bodies;
    if (is->wake_count != 0u) {
        u32 woken = 0;
        for (u32 i = 0; i < b->high_water; ++i) {
            if (!is->sleeping[i] || !is->wake_mark[is->sleep_island[i]])
                continue;
            is->sleeping[i] = 0u;
            is->sleep_island[i] = IS_NONE;
            is->timer[i] = 0.0f;
            ++woken;
        }
        for (u32 k = 0; k < is->wake_count; ++k)
            is->wake_mark[is->wake_list[k]] = 0u;
        is->stats.woken_islands += is->wake_count;
        is->wake_count = 0;
        DE_ASSERT(woken <= is->stats.sleeping_bodies);
        is->stats.sleeping_bodies -= woken;
    }
    for (u32 i = 0; i < b->high_water; ++i)
        if (b->alive[i] && b->type[i] != (u8)DE_BODY_STATIC && !is->sleeping[i])
            (void)IS_ADD_AWAKE(s, i);
}

/* ================================ Islands of this step ================================= */

static u32 uf_find(u32 *parent, u32 x) {
    while (parent[x] != x) {
        parent[x] = parent[parent[x]]; /* path halving: parents only move toward the root */
        x = parent[x];
    }
    return x;
}

/* The lower root wins, so the root is the lowest slot of the set whatever the order. */
static void uf_union(u32 *parent, u32 a, u32 b) {
    const u32 ra = uf_find(parent, a), rb = uf_find(parent, b);
    if (ra < rb)
        parent[rb] = ra;
    else if (rb < ra)
        parent[ra] = rb;
}

static bool kinematic_moving(const IS_SOLVER_BODY *sb) {
    if ((sb->flags & IS_BODY_KINEMATIC) == 0u)
        return false;
#if IS_DIM == 3
    return sb->v.x != 0.0f || sb->v.y != 0.0f || sb->v.z != 0.0f || sb->w.x != 0.0f ||
           sb->w.y != 0.0f || sb->w.z != 0.0f;
#else
    return sb->v.x != 0.0f || sb->v.y != 0.0f || sb->w != 0.0f;
#endif
}

void IS_BUILD(IS_SOLVER *s) {
    IS_ISLANDS *is = s->islands;
    u32 *parent = is->parent;
    const u32 slots = s->body_count;
    const u32 both = IS_WRITE_A | IS_WRITE_B;
    for (u32 k = 0; k < slots; ++k)
        parent[k] = k;
    for (u32 r = 0; r < s->constraint_count; ++r) {
        const IS_CONSTRAINT *c = &s->constraints[r];
        if ((c->flags & both) == both)
            uf_union(parent, c->solver_a, c->solver_b);
    }

    /* Islands in ascending root slot = ascending lowest body index. */
    u32 count = 0;
    is->island_of_slot[0] = IS_NONE;
    for (u32 k = 1; k < slots; ++k) {
        if ((s->bodies[k].flags & IS_BODY_DYNAMIC) == 0u) {
            is->island_of_slot[k] = IS_NONE;
            continue;
        }
        const u32 root = uf_find(parent, k);
        if (root == k) {
            IS_ISLAND *isl = &is->islands[count];
            memset(isl, 0, sizeof *isl);
            isl->id = s->awake[k - 1u];
            /* DENG-222: the solve origin is the f64 position of the lowest-index body (the
             * root), so constraint setup forms world points near zero (large_world.h). */
            isl->origin = s->p->bodies.position[isl->id];
            is->island_of_slot[k] = count++;
        } else {
            is->island_of_slot[k] = is->island_of_slot[root]; /* root < k: already numbered */
        }
        ++is->islands[is->island_of_slot[k]].body_count;
    }
    u32 first = 0, largest = 0;
    for (u32 i = 0; i < count; ++i) {
        is->islands[i].first = first;
        first += is->islands[i].body_count;
        largest = is->islands[i].body_count > largest ? is->islands[i].body_count : largest;
        is->islands[i].body_count = 0; /* refilled below */
    }
    for (u32 k = 1; k < slots; ++k) {
        const u32 isl = is->island_of_slot[k];
        if (isl == IS_NONE)
            continue;
        IS_ISLAND *I = &is->islands[isl];
        is->island_bodies[I->first + I->body_count++] = s->awake[k - 1u];
    }

    /* Constraints per island; a moving kinematic body keeps the island it touches awake. */
    for (u32 r = 0; r < s->constraint_count; ++r) {
        const IS_CONSTRAINT *c = &s->constraints[r];
        const bool wa = (c->flags & IS_WRITE_A) != 0u;
        const u32 mine = wa ? c->solver_a : c->solver_b;
        const u32 other = wa ? c->solver_b : c->solver_a;
        IS_ISLAND *I = &is->islands[is->island_of_slot[mine]];
        ++I->constraint_count;
        if ((c->flags & both) != both && kinematic_moving(&s->bodies[other]))
            I->flags |= IS_KEEP_AWAKE;
    }
    is->island_count = count;
    is->stats.islands = count;
    is->stats.largest = largest;
}
