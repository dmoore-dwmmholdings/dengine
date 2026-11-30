/*
 * particles_2d.c: CPU 2D particle emitters drawn through the 2D material quad path (DENG-987).
 *
 * One emitter owns one fixed pool, allocated with its quad scratch at create: update, burst and
 * draw never allocate. The simulation is a fixed sequence of steps of at most
 * DE_PARTICLES_2D_MAX_STEP seconds; every random number comes from the emitter's own PCG32
 * stream and is drawn in a fixed order, so a seed and a call sequence give one result. Expired
 * particles are swap-removed while iterating forward, which is also deterministic.
 */
#include <dengine/de_base.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_render.h>

#include <math.h>
#include <string.h>

#define P2D_DEFAULT_POOL     256u
#define P2D_DEFAULT_LIFETIME 1.0f
#define P2D_DEFAULT_SIZE     8.0f
#define P2D_RNG_STREAM       0x2D9A271Cu /* fixed stream id: the seed alone picks the sequence */
#define P2D_PI               3.14159265358979323846f

/* One particle. The explicit `pad` fills the 16-byte alignment of de_vec4 and is always zero, so
 * the struct has no unnamed padding and the checksum can hash it as bytes. */
typedef struct p2d_particle {
    de_vec4 color;
    de_vec2 pos; /* screen px, or the offset from the emitter in local space */
    de_vec2 vel;
    f32 age, life, size, rot, angvel;
    u32 frame0;
    u32 pad[2];
} p2d_particle;
DE_STATIC_ASSERT(sizeof(p2d_particle) == 64, "p2d_particle has no unnamed padding");

struct de_particles_2d {
    de_allocator alloc;
    de_renderer *renderer;
    de_particles_2d_desc desc; /* normalised copy (defaults applied) */
    de_material_2d owned_material;
    de_material_2d material;
    p2d_particle *pool;
    de_quad_2d *quads;
    u32 capacity, alive, frames;
    de_rng rng;
    de_vec2 position;
    f32 rotation;
    f32 time;       /* seconds into the current cycle */
    f32 rate_accum; /* fractional continuous particles carried between steps */
    bool emitting, finished;
    u64 emitted, dropped;
};

/* ---- Curves ---------------------------------------------------------------------------------- */

static f32 clamp01(f32 t) {
    return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
}

/* Index i of the segment [t[i], t[i+1]] holding t and the blend factor; count >= 1. */
static u32 curve_segment(const f32 *keys, u32 count, f32 t, f32 *f) {
    *f = 0.0f;
    if (count == 1 || t <= keys[0])
        return 0;
    if (t >= keys[count - 1]) {
        *f = 0.0f;
        return count - 1;
    }
    u32 i = 0;
    while (i + 1 < count && t > keys[i + 1])
        ++i;
    const f32 span = keys[i + 1] - keys[i];
    *f = span > 0.0f ? (t - keys[i]) / span : 1.0f;
    return i;
}

f32 de_particle_curve_eval(const de_particle_curve *c, f32 t) {
    if (c == NULL || c->count == 0)
        return 1.0f;
    const u32 n = c->count < DE_PARTICLES_2D_CURVE_KEYS ? c->count : DE_PARTICLES_2D_CURVE_KEYS;
    f32 f;
    const u32 i = curve_segment(c->t, n, clamp01(t), &f);
    if (f == 0.0f || i + 1 >= n)
        return c->value[i];
    return c->value[i] + (c->value[i + 1] - c->value[i]) * f;
}

de_vec4 de_particle_gradient_eval(const de_particle_gradient *g, f32 t) {
    if (g == NULL || g->count == 0)
        return (de_vec4){1.0f, 1.0f, 1.0f, 1.0f};
    const u32 n = g->count < DE_PARTICLES_2D_CURVE_KEYS ? g->count : DE_PARTICLES_2D_CURVE_KEYS;
    f32 f;
    const u32 i = curve_segment(g->t, n, clamp01(t), &f);
    if (f == 0.0f || i + 1 >= n)
        return g->color[i];
    const de_vec4 a = g->color[i], b = g->color[i + 1];
    return (de_vec4){a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f,
                     a.w + (b.w - a.w) * f};
}

/* ---- Validation ------------------------------------------------------------------------------ */

static bool fin(f32 v) {
    return isfinite(v) != 0;
}

static bool fin_nonneg(f32 v) {
    return isfinite(v) && v >= 0.0f;
}

static bool fin2(de_vec2 v) {
    return fin(v.x) && fin(v.y);
}

static bool fin4(de_vec4 v) {
    return fin(v.x) && fin(v.y) && fin(v.z) && fin(v.w);
}

static bool keys_ok(const f32 *t, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        if (!fin(t[i]) || t[i] < 0.0f || t[i] > 1.0f)
            return false;
        if (i > 0 && t[i] < t[i - 1])
            return false;
    }
    return true;
}

static de_result validate(const de_renderer *r, const de_particles_2d_desc *d) {
    const char *fn = "de_particles_2d_create";
    if (d->max_particles > DE_PARTICLES_2D_MAX_POOL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: max_particles %u over %u", fn,
                       d->max_particles, DE_PARTICLES_2D_MAX_POOL);
    if ((u32)d->shape >= DE_EMITTER_SHAPE_2D_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: unknown shape %u", fn, (u32)d->shape);
    if ((u32)d->frame_mode >= DE_PARTICLE_FRAMES_2D_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: unknown frame mode %u", fn,
                       (u32)d->frame_mode);
    if ((u32)d->blend >= DE_BLEND_2D_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: unknown blend %u", fn, (u32)d->blend);
    if (d->burst_count > DE_PARTICLES_2D_MAX_BURSTS)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: %u bursts, at most %u", fn, d->burst_count,
                       DE_PARTICLES_2D_MAX_BURSTS);
    for (u32 i = 0; i < d->burst_count; ++i) {
        const de_particle_burst_2d *b = &d->bursts[i];
        if (!fin_nonneg(b->time) || !fin_nonneg(b->interval) || (b->cycles > 1 && b->interval <= 0))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: burst %u: bad time or interval", fn, i);
    }
    const f32 nonneg[] = {d->rate,      d->duration,  d->lifetime_min, d->lifetime_max,
                          d->speed_min, d->speed_max, d->drag,         d->size_min,
                          d->size_max,  d->frames_per_second};
    for (u32 i = 0; i < (sizeof nonneg / sizeof nonneg[0]); ++i)
        if (!fin_nonneg(nonneg[i]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "%s: rate, duration, lifetime, speed, drag, size and frames_per_second "
                           "must be finite and not negative",
                           fn);
    const f32 any[] = {d->direction,    d->spread,       d->rotation_min, d->rotation_max,
                       d->angular_velocity_min, d->angular_velocity_max};
    for (u32 i = 0; i < (sizeof any / sizeof any[0]); ++i)
        if (!fin(any[i]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: non-finite angle", fn);
    if (!fin2(d->gravity) || !fin2(d->shape_size) || d->shape_size.x < 0 || d->shape_size.y < 0 ||
        !fin4(d->color_min) || !fin4(d->color_max))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: bad gravity, shape_size or colour", fn);
    if (d->size_over_life.count > DE_PARTICLES_2D_CURVE_KEYS ||
        d->color_over_life.count > DE_PARTICLES_2D_CURVE_KEYS)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: more than %u curve keys", fn,
                       DE_PARTICLES_2D_CURVE_KEYS);
    if (!keys_ok(d->size_over_life.t, d->size_over_life.count) ||
        !keys_ok(d->color_over_life.t, d->color_over_life.count))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%s: curve keys must be finite, ascending and in [0, 1]", fn);
    for (u32 i = 0; i < d->size_over_life.count; ++i)
        if (!fin(d->size_over_life.value[i]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: non-finite size key", fn);
    for (u32 i = 0; i < d->color_over_life.count; ++i)
        if (!fin4(d->color_over_life.color[i]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: non-finite colour key", fn);
    const u64 cells = (u64)(d->atlas_cols ? d->atlas_cols : 1u) *
                      (u64)(d->atlas_rows ? d->atlas_rows : 1u);
    if (cells > 65536u || d->frame_count > cells)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: frame_count %u over the atlas's %llu cells",
                       fn, d->frame_count, (unsigned long long)cells);
    if (r == NULL && d->material.id == 0 && d->blend != DE_BLEND_2D_ALPHA)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%s: a non-ALPHA blend needs a renderer to create its material", fn);
    return DE_OK;
}

/* Applies the documented defaults of a zero desc. */
static de_particles_2d_desc normalise(const de_particles_2d_desc *in) {
    de_particles_2d_desc d = *in;
    if (d.max_particles == 0)
        d.max_particles = P2D_DEFAULT_POOL;
    if (d.lifetime_min == 0.0f)
        d.lifetime_min = P2D_DEFAULT_LIFETIME;
    if (d.lifetime_max < d.lifetime_min)
        d.lifetime_max = d.lifetime_min;
    if (d.speed_max < d.speed_min)
        d.speed_max = d.speed_min;
    if (d.rotation_max < d.rotation_min)
        d.rotation_max = d.rotation_min;
    if (d.angular_velocity_max < d.angular_velocity_min)
        d.angular_velocity_max = d.angular_velocity_min;
    if (d.size_min == 0.0f)
        d.size_min = P2D_DEFAULT_SIZE;
    if (d.size_max < d.size_min)
        d.size_max = d.size_min;
    const de_vec4 zero = {0, 0, 0, 0};
    const bool min_zero = memcmp(&d.color_min, &zero, sizeof zero) == 0;
    if (memcmp(&d.color_max, &zero, sizeof zero) == 0) { /* no max: a single colour */
        if (min_zero)
            d.color_min = (de_vec4){1, 1, 1, 1};
        d.color_max = d.color_min;
    }
    if (d.atlas_cols == 0)
        d.atlas_cols = 1;
    if (d.atlas_rows == 0)
        d.atlas_rows = 1;
    if (d.frame_count == 0)
        d.frame_count = d.atlas_cols * d.atlas_rows;
    return d;
}

/* ---- Lifetime -------------------------------------------------------------------------------- */

de_result de_particles_2d_create(de_renderer *r, const de_particles_2d_desc *desc,
                                 de_particles_2d **out) {
    if (out == NULL || desc == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_particles_2d_create: NULL argument");
    *out = NULL;
    DE_TRY(validate(r, desc));
    const de_allocator *a = desc->allocator != NULL ? desc->allocator : de_heap_allocator();
    de_particles_2d *p = DE_NEW(a, de_particles_2d, DE_MEM_RENDER);
    if (p == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_particles_2d_create: emitter");
    memset(p, 0, sizeof *p);
    p->alloc = *a;
    p->renderer = r;
    p->desc = normalise(desc);
    p->desc.allocator = NULL; /* copied into p->alloc; the caller's pointer may go away */
    p->capacity = p->desc.max_particles;
    p->frames = p->desc.frame_count;
    p->pool = (p2d_particle *)DE_ALLOC(a, sizeof(p2d_particle) * p->capacity,
                                       DE_ALIGNOF(p2d_particle), DE_MEM_RENDER);
    p->quads = (de_quad_2d *)DE_ALLOC(a, sizeof(de_quad_2d) * p->capacity,
                                      DE_ALIGNOF(de_quad_2d), DE_MEM_RENDER);
    if (p->pool == NULL || p->quads == NULL) {
        de_particles_2d_destroy(p);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_particles_2d_create: pool of %u", p->capacity);
    }
    p->material = p->desc.material;
    if (p->material.id == 0 && p->desc.blend != DE_BLEND_2D_ALPHA) {
        p->owned_material = de_material_2d_create(
            r, &(de_material_2d_desc){.blend = p->desc.blend, .name = "particles2d"});
        if (p->owned_material.id == 0) {
            de_particles_2d_destroy(p);
            return DE_FAIL_WRAP(DE_ERR_INTERNAL, "de_particles_2d_create: blend material");
        }
        p->material = p->owned_material;
    }
    de_particles_2d_reset(p, p->desc.seed);
    *out = p;
    return DE_OK;
}

void de_particles_2d_destroy(de_particles_2d *p) {
    if (p == NULL)
        return;
    if (p->owned_material.id != 0)
        de_material_2d_destroy(p->renderer, p->owned_material);
    const de_allocator a = p->alloc;
    if (p->pool != NULL)
        DE_FREE(&a, p->pool, sizeof(p2d_particle) * p->capacity);
    if (p->quads != NULL)
        DE_FREE(&a, p->quads, sizeof(de_quad_2d) * p->capacity);
    DE_FREE(&a, p, sizeof *p);
}

void de_particles_2d_set_transform(de_particles_2d *p, de_vec2 position, f32 rotation) {
    if (p == NULL || !fin2(position) || !fin(rotation))
        return;
    p->position = position;
    p->rotation = rotation;
}

void de_particles_2d_set_emitting(de_particles_2d *p, bool emitting) {
    if (p == NULL)
        return;
    p->emitting = emitting;
    if (emitting && p->finished) { /* a finished one-shot cycle starts over */
        p->finished = false;
        p->time = 0.0f;
        p->rate_accum = 0.0f;
    }
}

void de_particles_2d_reset(de_particles_2d *p, u32 seed) {
    if (p == NULL)
        return;
    p->alive = 0;
    p->time = 0.0f;
    p->rate_accum = 0.0f;
    p->emitted = 0;
    p->dropped = 0;
    p->finished = false;
    p->emitting = !p->desc.start_paused;
    p->desc.seed = seed;
    p->rng = de_rng_seed(seed, P2D_RNG_STREAM);
}

/* ---- Spawning -------------------------------------------------------------------------------- */

static f32 range(de_rng *rng, f32 lo, f32 hi) {
    const f32 u = de_rng_f32(rng); /* always drawn, so the stream does not depend on the range */
    return lo + (hi - lo) * u;
}

/* A point of the emitter shape in its unrotated frame. */
static de_vec2 shape_point(const de_particles_2d_desc *d, de_rng *rng) {
    switch (d->shape) {
    case DE_EMITTER_SHAPE_2D_CIRCLE: {
        const f32 a = de_rng_f32(rng) * 2.0f * P2D_PI;
        const f32 u = de_rng_f32(rng);
        const f32 rad = d->shape_size.x * (d->edge_only ? 1.0f : sqrtf(u));
        return (de_vec2){cosf(a) * rad, sinf(a) * rad};
    }
    case DE_EMITTER_SHAPE_2D_RECT: {
        const f32 hx = d->shape_size.x, hy = d->shape_size.y;
        const f32 u = de_rng_f32(rng), v = de_rng_f32(rng);
        if (!d->edge_only)
            return (de_vec2){(u * 2.0f - 1.0f) * hx, (v * 2.0f - 1.0f) * hy};
        /* Walk the outline: top, right, bottom, left, each as long as its side. */
        f32 s = u * 4.0f * (hx + hy);
        if (s < 2.0f * hx)
            return (de_vec2){-hx + s, -hy};
        s -= 2.0f * hx;
        if (s < 2.0f * hy)
            return (de_vec2){hx, -hy + s};
        s -= 2.0f * hy;
        if (s < 2.0f * hx)
            return (de_vec2){hx - s, hy};
        s -= 2.0f * hx;
        return (de_vec2){-hx, hy - s};
    }
    case DE_EMITTER_SHAPE_2D_LINE: {
        const f32 u = de_rng_f32(rng);
        return (de_vec2){(u * 2.0f - 1.0f) * d->shape_size.x, 0.0f};
    }
    case DE_EMITTER_SHAPE_2D_POINT:
    case DE_EMITTER_SHAPE_2D_COUNT:
    default:
        return (de_vec2){0.0f, 0.0f};
    }
}

static de_vec2 rotate(de_vec2 v, f32 c, f32 s) {
    return (de_vec2){v.x * c - v.y * s, v.x * s + v.y * c};
}

/* Spawns up to n particles; returns how many fit. */
static u32 spawn(de_particles_2d *p, u32 n) {
    const de_particles_2d_desc *d = &p->desc;
    const u32 room = p->capacity - p->alive;
    const u32 fit = n < room ? n : room;
    p->dropped += n - fit;
    const f32 ec = cosf(p->rotation), es = sinf(p->rotation);
    for (u32 k = 0; k < fit; ++k) {
        de_rng *rng = &p->rng;
        const de_vec2 local = shape_point(d, rng);
        f32 dir;
        if (d->radial) {
            const f32 u = de_rng_f32(rng); /* drawn either way: one stream layout */
            dir = (local.x != 0.0f || local.y != 0.0f) ? atan2f(local.y, local.x)
                                                       : u * 2.0f * P2D_PI;
        } else {
            dir = d->direction;
        }
        dir += (de_rng_f32(rng) - 0.5f) * d->spread + p->rotation;
        const f32 speed = range(rng, d->speed_min, d->speed_max);
        const de_vec2 off = rotate(local, ec, es);
        p2d_particle *q = &p->pool[p->alive++];
        q->pos = d->local_space ? off : (de_vec2){p->position.x + off.x, p->position.y + off.y};
        q->vel = (de_vec2){cosf(dir) * speed, sinf(dir) * speed};
        q->age = 0.0f;
        q->life = range(rng, d->lifetime_min, d->lifetime_max);
        q->size = range(rng, d->size_min, d->size_max);
        q->rot = range(rng, d->rotation_min, d->rotation_max);
        q->angvel = range(rng, d->angular_velocity_min, d->angular_velocity_max);
        const f32 cu = de_rng_f32(rng); /* one factor: colours between min and max stay on a line */
        q->color = (de_vec4){d->color_min.x + (d->color_max.x - d->color_min.x) * cu,
                             d->color_min.y + (d->color_max.y - d->color_min.y) * cu,
                             d->color_min.z + (d->color_max.z - d->color_min.z) * cu,
                             d->color_min.w + (d->color_max.w - d->color_min.w) * cu};
        const u32 fr = de_rng_range(rng, 0, p->frames);
        q->frame0 = d->random_start_frame ? fr : 0u;
        q->pad[0] = q->pad[1] = 0u;
    }
    p->emitted += fit;
    return fit;
}

u32 de_particles_2d_burst(de_particles_2d *p, u32 count) {
    return p != NULL ? spawn(p, count) : 0u;
}

/* Particles of the bursts whose fire times fall in [t0, t1) of the cycle. */
static u32 bursts_in(const de_particles_2d_desc *d, f32 t0, f32 t1) {
    u32 n = 0;
    for (u32 i = 0; i < d->burst_count; ++i) {
        const de_particle_burst_2d *b = &d->bursts[i];
        const u32 cycles = b->cycles ? b->cycles : 1u;
        for (u32 c = 0; c < cycles; ++c) {
            const f32 ft = b->time + (f32)c * b->interval;
            if (ft >= t1)
                break;
            if (ft >= t0)
                n += b->count;
        }
    }
    return n;
}

/* Emission for one step of length dt; advances the cycle clock. */
static void emit_step(de_particles_2d *p, f32 dt) {
    const de_particles_2d_desc *d = &p->desc;
    if (!p->emitting || p->finished)
        return;
    const f32 t0 = p->time;
    f32 t1 = t0 + dt;
    u32 n = 0;
    if (d->duration > 0.0f && t1 >= d->duration) {
        n += bursts_in(d, t0, d->duration);
        if (d->loop) {
            t1 -= d->duration;
            if (t1 >= d->duration) /* a step longer than the cycle: keep the clock in range */
                t1 = fmodf(t1, d->duration);
            n += bursts_in(d, 0.0f, t1);
        } else {
            /* Rate particles for the part of the step inside the cycle only. */
            p->rate_accum += d->rate * (d->duration - t0);
            t1 = d->duration;
            p->finished = true;
        }
    } else {
        n += bursts_in(d, t0, t1);
    }
    if (!p->finished)
        p->rate_accum += d->rate * dt;
    const f32 whole = floorf(p->rate_accum);
    p->rate_accum -= whole;
    n += (u32)whole;
    p->time = t1;
    if (n)
        (void)spawn(p, n);
}

/* Moves and ages the live particles by dt; frees the expired ones. */
static void sim_step(de_particles_2d *p, f32 dt) {
    const de_particles_2d_desc *d = &p->desc;
    const f32 damp = 1.0f / (1.0f + d->drag * dt);
    u32 i = 0;
    while (i < p->alive) {
        p2d_particle *q = &p->pool[i];
        q->age += dt;
        if (q->age >= q->life) {
            p->pool[i] = p->pool[--p->alive]; /* swap-remove; revisit index i */
            continue;
        }
        q->vel.x = (q->vel.x + d->gravity.x * dt) * damp;
        q->vel.y = (q->vel.y + d->gravity.y * dt) * damp;
        q->pos.x += q->vel.x * dt;
        q->pos.y += q->vel.y * dt;
        q->rot += q->angvel * dt;
        ++i;
    }
}

void de_particles_2d_update(de_particles_2d *p, f32 dt) {
    if (p == NULL || !fin(dt) || dt <= 0.0f)
        return;
    if (dt > DE_PARTICLES_2D_MAX_DT)
        dt = DE_PARTICLES_2D_MAX_DT;
    const u32 steps = (u32)ceilf(dt / DE_PARTICLES_2D_MAX_STEP - 1e-4f);
    const f32 h = dt / (f32)(steps ? steps : 1u);
    for (u32 s = 0; s < (steps ? steps : 1u); ++s) {
        sim_step(p, h);
        emit_step(p, h);
    }
}

/* ---- Output ---------------------------------------------------------------------------------- */

u32 de_particles_2d_build_quads(const de_particles_2d *p, de_quad_2d *out, u32 capacity) {
    if (p == NULL || out == NULL)
        return 0;
    const de_particles_2d_desc *d = &p->desc;
    const bool atlas = p->frames > 1 || d->atlas_cols > 1 || d->atlas_rows > 1;
    const f32 cw = 1.0f / (f32)d->atlas_cols, ch = 1.0f / (f32)d->atlas_rows;
    const de_vec2 origin = d->local_space ? p->position : (de_vec2){0.0f, 0.0f};
    u32 n = 0;
    for (u32 i = 0; i < p->alive && n < capacity; ++i) {
        const p2d_particle *q = &p->pool[i];
        const f32 t = q->life > 0.0f ? q->age / q->life : 1.0f;
        const f32 size = q->size * de_particle_curve_eval(&d->size_over_life, t);
        const de_vec4 g = de_particle_gradient_eval(&d->color_over_life, t);
        const de_vec4 c = {q->color.x * g.x, q->color.y * g.y, q->color.z * g.z, q->color.w * g.w};
        if (!(size > 0.0f) || !(c.w > 0.0f) || !fin(size) || !fin4(c))
            continue;
        de_vec4 uv = {0, 0, 0, 0};
        if (atlas) {
            u32 step;
            if (d->frame_mode == DE_PARTICLE_FRAMES_2D_FPS)
                step = (u32)(q->age * d->frames_per_second);
            else
                step = (u32)(clamp01(t) * (f32)p->frames);
            const u32 idx = (q->frame0 + step) % p->frames;
            const u32 col = idx % d->atlas_cols, row = idx / d->atlas_cols;
            uv = (de_vec4){(f32)col * cw, (f32)row * ch, (f32)(col + 1) * cw, (f32)(row + 1) * ch};
        }
        const f32 cx = origin.x + q->pos.x, cy = origin.y + q->pos.y;
        out[n++] = (de_quad_2d){.rect = {cx - size * 0.5f, cy - size * 0.5f, size, size},
                                .uv = uv,
                                .color = c,
                                .rotation = q->rot,
                                .texture = d->texture,
                                .nearest = d->nearest};
    }
    return n;
}

de_result de_particles_2d_draw(de_particles_2d *p, de_view view, de_2d_stage stage, i32 layer) {
    if (p == NULL || p->renderer == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_particles_2d_draw: NULL emitter or created without a renderer");
    const u32 n = de_particles_2d_build_quads(p, p->quads, p->capacity);
    if (n == 0)
        return DE_OK;
    return de_render_2d_draw(p->renderer, &(de_draw_2d){.view = view,
                                                        .stage = stage,
                                                        .layer = layer,
                                                        .material = p->material,
                                                        .quads = p->quads,
                                                        .count = n});
}

de_particles_2d_stats de_particles_2d_get_stats(const de_particles_2d *p) {
    if (p == NULL)
        return (de_particles_2d_stats){0};
    return (de_particles_2d_stats){.alive = p->alive,
                                   .capacity = p->capacity,
                                   .emitted = p->emitted,
                                   .dropped = p->dropped,
                                   .time = p->time,
                                   .emitting = p->emitting && !p->finished};
}

static u64 fnv(u64 h, const void *data, size_t n) {
    const u8 *b = (const u8 *)data;
    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

u64 de_particles_2d_checksum(const de_particles_2d *p) {
    u64 h = 0xCBF29CE484222325ull;
    if (p == NULL)
        return h;
    h = fnv(h, &p->alive, sizeof p->alive);
    h = fnv(h, p->pool, sizeof(p2d_particle) * p->alive);
    h = fnv(h, &p->emitted, sizeof p->emitted);
    h = fnv(h, &p->dropped, sizeof p->dropped);
    h = fnv(h, &p->time, sizeof p->time);
    h = fnv(h, &p->rate_accum, sizeof p->rate_accum);
    h = fnv(h, &p->rng, sizeof p->rng);
    return h;
}
