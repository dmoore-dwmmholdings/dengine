/*
 * graph_color_impl.inl: deterministic greedy graph coloring of the solver's constraint records and
 * the colored, chunked execution of the solver stages and per-body kernels, written once for the
 * 3D solver (solver/graph_color.c, DENG-218, DENG-398) and the 2D solver (2d/graph_color2d.c,
 * DENG-254). Each of those files defines the names below, then includes this file once
 * (DENG-1397), like sleep_impl.inl.
 *
 *   GC_SOLVER, GC_COLORING, GC_CONSTRAINT, GC_CLASS, GC_CLASS_SLOT, GC_CTX, GC_STAGE   types
 *   GC_STAGE_PREPARE .. GC_STAGE_STORE   the stages
 *   GC_CLASS_COUNT, GC_MAX_COLORS, GC_OVERFLOW, GC_STATIC_SLOT   counts and the static slot
 *   GC_WRITE_A, GC_WRITE_B  the constraint flags of a writable side
 *   GC_BODY_GRAIN, GC_DEFAULT_GRAIN, GC_GRAIN_CVAR   the grains and the grain cvar name
 *   GC_HELP                 the cvar help prefix ("Physics: " / "2D physics: ")
 *   GC_BYTES .. GC_FOR_BODIES   the functions this file defines
 *
 * Coloring. One pass over the records in record order. Color k has a bitset over the solver
 * slots; a record takes the first color whose bitset has none of its writable sides, and sets
 * them. A side the record may not write (the static slot, a kinematic or sleeping body, the
 * world) is only read during a stage and never conflicts. Records that fit none of the
 * GC_MAX_COLORS colors form the overflow set. A counting sort by color then gives `order`, each
 * color's records in record order.
 *
 * Execution. A stage runs color 0, 1, ... and then the overflow set (serially, on the calling
 * thread). The records of one color write disjoint solver bodies and their own data, so a
 * color's chunks (fixed `grain` records, independent of the worker count) may run on any worker
 * in any order and give the same bits; colors are separated by the join of de_task_parallel_for.
 * With tasks == NULL the same colored order runs inline. The per-body kernels run in fixed
 * ranges of `body_grain` slots.
 */

/* ================================ Layout =============================================== */

#define GC_ALIGN 16u

static size_t gc_align(size_t x) {
    return (x + (GC_ALIGN - 1u)) & ~(size_t)(GC_ALIGN - 1u);
}

static u32 gc_words(u32 slots) {
    return (slots + 63u) / 64u;
}

size_t GC_BYTES(u32 slot_capacity) {
    size_t off = gc_align(sizeof(GC_COLORING));
    off = gc_align(off + sizeof(u64) * (size_t)GC_MAX_COLORS * gc_words(slot_capacity));
    off = gc_align(off + sizeof(u32) * (size_t)slot_capacity);
    return off;
}

static u32 read_grain(void) {
    de_cvar_desc d;
    memset(&d, 0, sizeof d);
    d.name = GC_GRAIN_CVAR;
    d.help = GC_HELP "constraints per parallel chunk of a solver color (read when the solver is "
                     "created; never changes results)";
    d.type = DE_CVAR_INT;
    d.default_number = (f64)GC_DEFAULT_GRAIN;
    d.min = 1.0;
    d.max = 1048576.0;
    const de_cvar cv = de_cvar_register(&d);
    if (!DE_HANDLE_VALID(cv))
        return GC_DEFAULT_GRAIN;
    const i64 v = de_cvar_int(cv);
    return v >= 1 && v <= 1048576 ? (u32)v : GC_DEFAULT_GRAIN;
}

GC_COLORING *GC_INIT(void *mem, u32 slot_capacity) {
    u8 *m = (u8 *)mem;
    GC_COLORING *c = (GC_COLORING *)mem;
    memset(c, 0, sizeof *c);
    c->slot_capacity = slot_capacity;
    c->words = gc_words(slot_capacity);
    size_t off = gc_align(sizeof(GC_COLORING));
    c->bits = (u64 *)(void *)(m + off);
    off = gc_align(off + sizeof(u64) * (size_t)GC_MAX_COLORS * c->words);
    c->stamp = (u32 *)(void *)(m + off);
    c->grain = read_grain();
    c->body_grain = GC_BODY_GRAIN;
    return c;
}

/* ================================ Coloring ============================================= */

static bool bit_test(const u64 *bits, u32 slot) {
    return ((bits[slot >> 6] >> (slot & 63u)) & 1u) != 0u;
}

static void bit_set(u64 *bits, u32 slot) {
    bits[slot >> 6] |= (u64)1u << (slot & 63u);
}

void GC_COLOR(GC_SOLVER *s) {
    GC_COLORING *g = s->coloring;
    const u32 n = s->constraint_count;
    DE_ASSERT(n <= g->order_capacity);
    DE_ASSERT(s->body_count <= g->slot_capacity);
    const size_t used = gc_words(s->body_count);
    for (u32 k = 0; k < GC_MAX_COLORS; ++k)
        memset(g->bits + (size_t)k * g->words, 0, sizeof(u64) * used);

    u32 count[GC_MAX_COLORS + 1u];
    memset(count, 0, sizeof count);
    u32 colors = 0;
    for (u32 i = 0; i < n; ++i) {
        GC_CONSTRAINT *c = &s->constraints[i];
        const bool wa = (c->flags & GC_WRITE_A) != 0u;
        const bool wb = (c->flags & GC_WRITE_B) != 0u;
        u32 color = GC_OVERFLOW;
        for (u32 k = 0; k < GC_MAX_COLORS; ++k) {
            u64 *bk = g->bits + (size_t)k * g->words;
            if ((wa && bit_test(bk, c->solver_a)) || (wb && bit_test(bk, c->solver_b)))
                continue;
            if (wa)
                bit_set(bk, c->solver_a);
            if (wb)
                bit_set(bk, c->solver_b);
            color = k;
            colors = k + 1u > colors ? k + 1u : colors;
            break;
        }
        c->color = color;
        ++count[color];
    }

    g->start[0] = 0;
    u32 largest = 0;
    for (u32 k = 0; k <= GC_OVERFLOW; ++k) {
        g->start[k + 1u] = g->start[k] + count[k];
        if (k < GC_MAX_COLORS)
            largest = count[k] > largest ? count[k] : largest;
    }
    u32 next[GC_MAX_COLORS + 1u];
    memcpy(next, g->start, sizeof next);
    for (u32 i = 0; i < n; ++i)
        g->order[next[s->constraints[i].color]++] = i;

    g->color_count = colors;
    g->stats.colors = colors;
    g->stats.overflow = count[GC_OVERFLOW];
    g->stats.largest = largest;
    const u32 grain = g->grain > 0u ? g->grain : 1u;
    u32 chunks = 0;
    for (u32 k = 0; k < colors; ++k)
        chunks += (count[k] + grain - 1u) / grain;
    g->stats.chunks = chunks;
#if defined(DE_DEBUG)
    DE_ASSERT(GC_VALIDATE(s));
#endif
}

bool GC_VALIDATE(const GC_SOLVER *s) {
    const GC_COLORING *g = s->coloring;
    const u32 n = s->constraint_count;
    if (g->start[0] != 0u || g->start[GC_OVERFLOW + 1u] != n)
        return false;
    memset(g->stamp, 0, sizeof(u32) * (size_t)s->body_count);
    for (u32 k = 0; k <= GC_OVERFLOW; ++k) {
        if (g->start[k + 1u] < g->start[k])
            return false;
        u32 prev = 0;
        for (u32 j = g->start[k]; j < g->start[k + 1u]; ++j) {
            const u32 i = g->order[j];
            /* Ascending within a color: no record twice; with the color check and the total,
             * every record exactly once. */
            if (i >= n || (j > g->start[k] && i <= prev))
                return false;
            prev = i;
            const GC_CONSTRAINT *c = &s->constraints[i];
            if (c->color != k)
                return false;
            if (k == GC_OVERFLOW)
                continue; /* solved serially */
            const u32 sides[2] = {(c->flags & GC_WRITE_A) ? c->solver_a : 0u,
                                  (c->flags & GC_WRITE_B) ? c->solver_b : 0u};
            for (u32 e = 0; e < 2; ++e) {
                const u32 slot = sides[e];
                if (slot == GC_STATIC_SLOT)
                    continue;
                if (slot >= s->body_count || g->stamp[slot] == k + 1u)
                    return false;
                g->stamp[slot] = k + 1u;
            }
        }
    }
    return true;
}

/* ================================ Stage runner ========================================= */

static void run_one(const GC_CTX *ctx, const GC_CLASS_SLOT *k, GC_STAGE stage, GC_CONSTRAINT *c) {
    const GC_CLASS *cls = k->cls;
    switch (stage) {
    case GC_STAGE_PREPARE:
        if (cls->prepare != NULL)
            cls->prepare(ctx, k->state, c);
        break;
    case GC_STAGE_WARM_START:
        if (cls->warm_start != NULL)
            cls->warm_start(ctx, k->state, c);
        break;
    case GC_STAGE_SOLVE:
        cls->solve(ctx, k->state, c, true);
        break;
    case GC_STAGE_RELAX:
        if (cls->relax != NULL)
            cls->relax(ctx, k->state, c);
        else
            cls->solve(ctx, k->state, c, false);
        break;
    case GC_STAGE_RESTITUTION:
        if (cls->restitution != NULL)
            cls->restitution(ctx, k->state, c);
        break;
    case GC_STAGE_STORE:
        if (cls->store != NULL)
            cls->store(ctx, k->state, c);
        break;
    }
}

typedef struct sp_run {
    GC_SOLVER *s;
    const u32 *order; /**< the records to run */
    GC_STAGE stage;
} sp_run;

static void run_range(u32 begin, u32 end, void *user) {
    const sp_run *r = (const sp_run *)user;
    GC_SOLVER *s = r->s;
    const GC_CTX *ctx = &s->ctx;
    for (u32 j = begin; j < end; ++j) {
        GC_CONSTRAINT *c = &s->constraints[r->order[j]];
        run_one(ctx, &s->classes[c->class_id], r->stage, c);
    }
}

/* Runs order[0, n) of color k: chunked on the task system unless serial. */
static void run_records(GC_SOLVER *s, GC_STAGE stage, const u32 *order, u32 n, bool serial) {
    de_task_system *ts = s->p->tasks;
    const u32 grain = s->coloring->grain > 0u ? s->coloring->grain : 1u;
    sp_run r = {s, order, stage};
    if (ts != NULL && n > grain && !serial)
        de_task_parallel_for(ts, n, grain, run_range, &r);
    else
        run_range(0, n, &r);
}

void GC_RUN_STAGE(GC_SOLVER *s, GC_STAGE stage) {
    const GC_COLORING *g = s->coloring;
    for (u32 k = 0; k <= GC_OVERFLOW; ++k) {
        const u32 first = g->start[k];
        const u32 n = g->start[k + 1u] - first;
        if (n != 0u)
            run_records(s, stage, g->order + first, n, k == GC_OVERFLOW);
    }
}

/* First position in order[0, n) whose record's class id is >= class_id (class ids do not decrease
 * along a color: records are added classes ascending and colored in record order). */
static u32 class_lower_bound(const GC_SOLVER *s, const u32 *order, u32 n, u32 class_id) {
    u32 lo = 0, hi = n;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2u;
        if (s->constraints[order[mid]].class_id < class_id)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

void GC_RUN_STAGE_EXTRA(GC_SOLVER *s, GC_STAGE stage, u32 pass) {
    const GC_COLORING *g = s->coloring;
    for (u32 k = 0; k <= GC_OVERFLOW; ++k) {
        const u32 first = g->start[k];
        const u32 n = g->start[k + 1u] - first;
        if (n == 0u)
            continue;
        const u32 *order = g->order + first;
        for (u32 c = 0; c < GC_CLASS_COUNT; ++c) {
            const GC_CLASS_SLOT *cl = &s->classes[c];
            if (cl->cls == NULL || cl->count == 0u || cl->iterations <= pass)
                continue;
            const u32 lo = class_lower_bound(s, order, n, c);
            const u32 hi = class_lower_bound(s, order, n, c + 1u);
            if (hi > lo)
                run_records(s, stage, order + lo, hi - lo, k == GC_OVERFLOW);
        }
    }
}

typedef struct sp_bodies {
    GC_SOLVER *s;
    void (*fn)(GC_SOLVER *s, u32 begin, u32 end);
} sp_bodies;

static void body_range(u32 begin, u32 end, void *user) {
    const sp_bodies *r = (const sp_bodies *)user;
    r->fn(r->s, begin + 1u, end + 1u); /* slot 0 is the static slot */
}

void GC_FOR_BODIES(GC_SOLVER *s, void (*fn)(GC_SOLVER *s, u32 begin, u32 end)) {
    const u32 n = s->body_count - 1u;
    if (n == 0u)
        return;
    de_task_system *ts = s->p->tasks;
    const u32 grain = s->coloring->body_grain > 0u ? s->coloring->body_grain : 1u;
    if (ts != NULL && n > grain) {
        sp_bodies r = {s, fn};
        de_task_parallel_for(ts, n, grain, body_range, &r);
    } else {
        fn(s, 1u, s->body_count);
    }
}
