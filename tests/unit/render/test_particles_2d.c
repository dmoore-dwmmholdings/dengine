/*
 * test_particles_2d.c: 2D particle emitters (DENG-987). Executable test_particles_2d, CTest names
 * particles_2d.<test>.
 *
 * Headless: the simulation tests need no renderer; the draw tests use the null GPU backend and
 * read the 2D frame packet. Covers curves, desc validation and defaults, seeded determinism,
 * pool limits, rate and burst emission, cycles, shapes, motion, atlas frames, no per-frame
 * allocation, and the draw path with built-in blend materials. No golden image.
 */
#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_ecs.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>

#include "render/renderer_internal.h"
#include "render/sprite/material_2d.h"

#include <math.h>
#include <string.h>

#define DT (1.0f / 60.0f)

static de_particles_2d *make(const de_particles_2d_desc *d) {
    de_particles_2d *p = NULL;
    if (de_particles_2d_create(NULL, d, &p) != DE_OK)
        return NULL;
    return p;
}

static de_particles_2d_desc fountain(u32 seed) {
    return (de_particles_2d_desc){
        .max_particles = 512,
        .seed = seed,
        .rate = 120.0f,
        .shape = DE_EMITTER_SHAPE_2D_CIRCLE,
        .shape_size = {10, 0},
        .lifetime_min = 0.5f,
        .lifetime_max = 1.5f,
        .speed_min = 50.0f,
        .speed_max = 200.0f,
        .direction = -1.5707963f,
        .spread = 0.8f,
        .gravity = {0, 300},
        .drag = 0.5f,
        .angular_velocity_min = -2.0f,
        .angular_velocity_max = 2.0f,
        .size_min = 4.0f,
        .size_max = 12.0f,
        .color_min = {1, 0.5f, 0, 1},
        .color_max = {1, 1, 0.2f, 1},
        .size_over_life = {.count = 2, .t = {0, 1}, .value = {1, 0.25f}},
        .color_over_life = {.count = 2, .t = {0, 1}, .color = {{1, 1, 1, 1}, {1, 1, 1, 0}}},
        .burst_count = 1,
        .bursts = {{.time = 0.0f, .count = 30}},
    };
}

/* ---- Curves ---------------------------------------------------------------------------------- */

TEST(particles_2d, curve_eval) {
    EXPECT_FLOAT_EQ(de_particle_curve_eval(NULL, 0.5f), 1.0f, 0.0f);
    const de_particle_curve empty = {0};
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&empty, 0.3f), 1.0f, 0.0f);
    const de_particle_curve one = {.count = 1, .t = {0.5f}, .value = {3.0f}};
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&one, 0.0f), 3.0f, 0.0f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&one, 1.0f), 3.0f, 0.0f);
    const de_particle_curve c = {.count = 3, .t = {0.25f, 0.5f, 1.0f}, .value = {0, 2, 1}};
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 0.0f), 0.0f, 0.0f);   /* holds before the first */
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 0.25f), 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 0.375f), 1.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 0.5f), 2.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 0.75f), 1.5f, 1e-6f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 1.0f), 1.0f, 0.0f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, 7.0f), 1.0f, 0.0f);   /* clamped */
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&c, -1.0f), 0.0f, 0.0f);
    /* A step: two keys at the same t jump there. */
    const de_particle_curve step = {.count = 3, .t = {0, 0.5f, 0.5f}, .value = {1, 1, 5}};
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&step, 0.4f), 1.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_particle_curve_eval(&step, 0.6f), 5.0f, 1e-6f);
}

TEST(particles_2d, gradient_eval) {
    const de_vec4 w = de_particle_gradient_eval(NULL, 0.5f);
    EXPECT_FLOAT_EQ(w.x + w.y + w.z + w.w, 4.0f, 0.0f);
    const de_particle_gradient g = {
        .count = 2, .t = {0, 1}, .color = {{1, 0, 0, 1}, {0, 0, 1, 0}}};
    const de_vec4 m = de_particle_gradient_eval(&g, 0.5f);
    EXPECT_FLOAT_EQ(m.x, 0.5f, 1e-6f);
    EXPECT_FLOAT_EQ(m.y, 0.0f, 1e-6f);
    EXPECT_FLOAT_EQ(m.z, 0.5f, 1e-6f);
    EXPECT_FLOAT_EQ(m.w, 0.5f, 1e-6f);
    const de_vec4 e = de_particle_gradient_eval(&g, 1.0f);
    EXPECT_FLOAT_EQ(e.z, 1.0f, 0.0f);
    EXPECT_FLOAT_EQ(e.w, 0.0f, 0.0f);
}

/* ---- Create ---------------------------------------------------------------------------------- */

TEST(particles_2d, zero_desc_is_valid) {
    de_particles_2d *p = make(&(de_particles_2d_desc){0});
    ASSERT_TRUE(p != NULL);
    de_particles_2d_stats s = de_particles_2d_get_stats(p);
    EXPECT_EQ(s.capacity, 256u);
    EXPECT_EQ(s.alive, 0u);
    EXPECT_TRUE(s.emitting);
    for (u32 i = 0; i < 60; ++i)
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 0u); /* no rate, no bursts */
    EXPECT_EQ(de_particles_2d_burst(p, 3), 3u);
    de_quad_2d q[4];
    ASSERT_EQ(de_particles_2d_build_quads(p, q, 4), 3u);
    for (u32 i = 0; i < 3; ++i) { /* defaults: 8 px white, at the origin, still */
        EXPECT_FLOAT_EQ(q[i].rect.z, 8.0f, 0.0f);
        EXPECT_FLOAT_EQ(q[i].rect.x, -4.0f, 0.0f);
        EXPECT_FLOAT_EQ(q[i].color.x + q[i].color.w, 2.0f, 0.0f);
        EXPECT_FLOAT_EQ(q[i].uv.z, 0.0f, 0.0f); /* whole texture */
    }
    /* They live 1 s. */
    for (u32 i = 0; i < 59; ++i)
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 3u);
    de_particles_2d_update(p, 2 * DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 0u);
    de_particles_2d_destroy(p);
    de_particles_2d_destroy(NULL);
}

TEST(particles_2d, create_rejects_bad_desc) {
    de_particles_2d *p = (de_particles_2d *)1;
    EXPECT_EQ(de_particles_2d_create(NULL, NULL, &p), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_particles_2d_create(NULL, &(de_particles_2d_desc){0}, NULL),
              DE_ERR_INVALID_ARGUMENT);
    const de_particles_2d_desc bad[] = {
        {.max_particles = DE_PARTICLES_2D_MAX_POOL + 1},
        {.shape = DE_EMITTER_SHAPE_2D_COUNT},
        {.frame_mode = DE_PARTICLE_FRAMES_2D_COUNT},
        {.blend = DE_BLEND_2D_COUNT},
        {.blend = DE_BLEND_2D_ADD}, /* no renderer to make its material */
        {.burst_count = DE_PARTICLES_2D_MAX_BURSTS + 1},
        {.burst_count = 1, .bursts = {{.time = -1.0f, .count = 1}}},
        {.burst_count = 1, .bursts = {{.count = 1, .cycles = 3}}}, /* repeats need an interval */
        {.rate = -1.0f},
        {.rate = NAN},
        {.lifetime_min = INFINITY},
        {.drag = -0.1f},
        {.direction = NAN},
        {.gravity = {0, INFINITY}},
        {.shape_size = {-1, 0}},
        {.color_min = {NAN, 0, 0, 0}},
        {.size_over_life = {.count = DE_PARTICLES_2D_CURVE_KEYS + 1}},
        {.size_over_life = {.count = 2, .t = {0.5f, 0.25f}}},
        {.size_over_life = {.count = 1, .t = {1.5f}}},
        {.color_over_life = {.count = 1, .t = {0}, .color = {{0, 0, NAN, 0}}}},
        {.atlas_cols = 2, .atlas_rows = 2, .frame_count = 5},
    };
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        p = (de_particles_2d *)1;
        EXPECT_EQ(de_particles_2d_create(NULL, &bad[i], &p), DE_ERR_INVALID_ARGUMENT);
        EXPECT_TRUE(p == NULL);
    }
}

TEST(particles_2d, out_of_memory_leaks_nothing) {
    de_tracking_allocator t;
    const de_allocator a = de_tracking_allocator_init(&t, NULL, DE_MEM_RENDER);
    for (i64 n = 0; n < 3; ++n) {
        de_tracking_allocator_fail_after(&t, n);
        de_particles_2d *p = NULL;
        EXPECT_EQ(de_particles_2d_create(NULL, &(de_particles_2d_desc){.allocator = &a}, &p),
                  DE_ERR_OUT_OF_MEMORY);
        EXPECT_TRUE(p == NULL);
        EXPECT_EQ(de_tracking_allocator_stats(&t).blocks_live, 0u);
    }
    de_tracking_allocator_fail_after(&t, -1);
}

/* ---- Determinism ----------------------------------------------------------------------------- */

static u64 run(u32 seed, u32 frames, de_vec2 *moves) {
    const de_particles_2d_desc d = fountain(seed);
    de_particles_2d *p = make(&d);
    if (p == NULL)
        return 0;
    for (u32 i = 0; i < frames; ++i) {
        if (moves != NULL)
            de_particles_2d_set_transform(p, moves[i % 4], (f32)i * 0.01f);
        /* Uneven frame times, including one long hitch that substeps. */
        de_particles_2d_update(p, (i % 7 == 3) ? 0.2f : DT * (1.0f + (f32)(i % 3) * 0.25f));
        if (i == 40)
            (void)de_particles_2d_burst(p, 50);
    }
    const u64 h = de_particles_2d_checksum(p);
    de_particles_2d_destroy(p);
    return h;
}

TEST(particles_2d, same_seed_same_simulation) {
    de_vec2 moves[4] = {{0, 0}, {100, 50}, {200, 0}, {50, 300}};
    const u64 a = run(1234, 240, moves), b = run(1234, 240, moves);
    EXPECT_NE(a, 0u);
    EXPECT_EQ(a, b);
    EXPECT_NE(a, run(1235, 240, moves));   /* another seed differs */
    EXPECT_NE(a, run(1234, 241, moves));   /* one more frame differs */
    EXPECT_NE(a, run(1234, 240, NULL));    /* the emitter's moves matter */
}

TEST(particles_2d, reset_replays_the_same_sequence) {
    const de_particles_2d_desc d = fountain(77);
    de_particles_2d *p = make(&d);
    ASSERT_TRUE(p != NULL);
    for (u32 i = 0; i < 90; ++i)
        de_particles_2d_update(p, DT);
    const u64 first = de_particles_2d_checksum(p);
    de_particles_2d_reset(p, 77);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 0u);
    EXPECT_EQ(de_particles_2d_get_stats(p).emitted, 0u);
    for (u32 i = 0; i < 90; ++i)
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_checksum(p), first);
    de_particles_2d_reset(p, 78);
    for (u32 i = 0; i < 90; ++i)
        de_particles_2d_update(p, DT);
    EXPECT_NE(de_particles_2d_checksum(p), first);
    de_particles_2d_destroy(p);
}

/* ---- Pool and emission ----------------------------------------------------------------------- */

TEST(particles_2d, pool_limit_drops_and_counts) {
    de_particles_2d *p = make(&(de_particles_2d_desc){.max_particles = 16, .lifetime_min = 10});
    ASSERT_TRUE(p != NULL);
    EXPECT_EQ(de_particles_2d_burst(p, 10), 10u);
    EXPECT_EQ(de_particles_2d_burst(p, 10), 6u);
    EXPECT_EQ(de_particles_2d_burst(p, 1), 0u);
    de_particles_2d_stats s = de_particles_2d_get_stats(p);
    EXPECT_EQ(s.alive, 16u);
    EXPECT_EQ(s.emitted, 16u);
    EXPECT_EQ(s.dropped, 5u);
    de_quad_2d q[32];
    EXPECT_EQ(de_particles_2d_build_quads(p, q, 32), 16u);
    EXPECT_EQ(de_particles_2d_build_quads(p, q, 5), 5u); /* respects the caller's capacity */
    de_particles_2d_destroy(p);

    /* The largest pool works; one more is refused (create_rejects_bad_desc). */
    p = make(&(de_particles_2d_desc){.max_particles = DE_PARTICLES_2D_MAX_POOL, .lifetime_min = 9});
    ASSERT_TRUE(p != NULL);
    EXPECT_EQ(de_particles_2d_burst(p, DE_PARTICLES_2D_MAX_POOL + 100), DE_PARTICLES_2D_MAX_POOL);
    EXPECT_EQ(de_particles_2d_get_stats(p).dropped, 100u);
    de_particles_2d_destroy(p);
}

TEST(particles_2d, rate_emits_the_expected_count) {
    de_particles_2d *p = make(&(de_particles_2d_desc){.rate = 30, .lifetime_min = 100,
                                                      .max_particles = 1024});
    ASSERT_TRUE(p != NULL);
    for (u32 i = 0; i < 120; ++i) /* 2 s */
        de_particles_2d_update(p, DT);
    const u32 alive = de_particles_2d_get_stats(p).alive;
    EXPECT_GE(alive, 59u);
    EXPECT_LE(alive, 60u);
    de_particles_2d_set_emitting(p, false);
    for (u32 i = 0; i < 60; ++i)
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, alive);
    EXPECT_FALSE(de_particles_2d_get_stats(p).emitting);
    de_particles_2d_destroy(p);
}

TEST(particles_2d, bursts_and_cycles) {
    /* A one-shot 1 s cycle: 5 at 0, then 3 x 2 every 0.2 s from 0.5. A burst at or after the
     * end of the cycle never fires. */
    de_particles_2d_desc d = {.duration = 1.0f,
                              .lifetime_min = 100,
                              .burst_count = 2,
                              .bursts = {{.time = 0, .count = 5},
                                         {.time = 0.5f, .count = 2, .cycles = 3,
                                          .interval = 0.2f}}};
    de_particles_2d *p = make(&d);
    ASSERT_TRUE(p != NULL);
    de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 5u);
    for (u32 i = 0; i < 30; ++i) /* to about 0.53 s */
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 7u);
    for (u32 i = 0; i < 60; ++i) /* past the end */
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 11u);
    EXPECT_FALSE(de_particles_2d_get_stats(p).emitting);
    /* Turning emission back on restarts a finished one-shot cycle. */
    de_particles_2d_set_emitting(p, true);
    de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 16u);
    de_particles_2d_destroy(p);

    /* Looping: the bursts fire every cycle. */
    d.loop = true;
    d.burst_count = 1;
    p = make(&d);
    ASSERT_TRUE(p != NULL);
    for (u32 i = 0; i < 150; ++i) /* 2.5 s: fires at 0, 1 and 2 */
        de_particles_2d_update(p, DT);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 15u);
    EXPECT_TRUE(de_particles_2d_get_stats(p).emitting);
    EXPECT_TRUE(de_particles_2d_get_stats(p).time < 1.0f);
    de_particles_2d_destroy(p);

    /* start_paused: nothing until emission is turned on; a manual burst still works. */
    p = make(&(de_particles_2d_desc){.rate = 100, .start_paused = true, .lifetime_min = 10});
    ASSERT_TRUE(p != NULL);
    de_particles_2d_update(p, 0.1f);
    EXPECT_EQ(de_particles_2d_get_stats(p).alive, 0u);
    EXPECT_EQ(de_particles_2d_burst(p, 2), 2u);
    de_particles_2d_set_emitting(p, true);
    de_particles_2d_update(p, 0.1f);
    EXPECT_GE(de_particles_2d_get_stats(p).alive, 11u);
    de_particles_2d_destroy(p);
}

/* ---- Shapes and motion ----------------------------------------------------------------------- */

static void centres(const de_particles_2d *p, de_vec2 *out, u32 *n) {
    static de_quad_2d q[512];
    *n = de_particles_2d_build_quads(p, q, 512);
    for (u32 i = 0; i < *n; ++i)
        out[i] = (de_vec2){q[i].rect.x + q[i].rect.z * 0.5f, q[i].rect.y + q[i].rect.w * 0.5f};
}

TEST(particles_2d, shapes_bound_the_spawn_points) {
    static de_vec2 c[512];
    u32 n = 0;
    const de_vec2 at = {100, 200};
    const struct {
        de_emitter_shape_2d shape;
        de_vec2 size;
        bool edge;
    } cases[] = {{DE_EMITTER_SHAPE_2D_POINT, {0, 0}, false},
                 {DE_EMITTER_SHAPE_2D_CIRCLE, {20, 0}, false},
                 {DE_EMITTER_SHAPE_2D_CIRCLE, {20, 0}, true},
                 {DE_EMITTER_SHAPE_2D_RECT, {30, 10}, false},
                 {DE_EMITTER_SHAPE_2D_RECT, {30, 10}, true},
                 {DE_EMITTER_SHAPE_2D_LINE, {40, 0}, false}};
    for (u32 k = 0; k < sizeof cases / sizeof cases[0]; ++k) {
        de_particles_2d *p = make(&(de_particles_2d_desc){.max_particles = 512,
                                                          .seed = k,
                                                          .shape = cases[k].shape,
                                                          .shape_size = cases[k].size,
                                                          .edge_only = cases[k].edge});
        ASSERT_TRUE(p != NULL);
        de_particles_2d_set_transform(p, at, 0.0f);
        ASSERT_EQ(de_particles_2d_burst(p, 500), 500u);
        centres(p, c, &n);
        ASSERT_EQ(n, 500u);
        f32 maxx = 0, maxy = 0;
        for (u32 i = 0; i < n; ++i) {
            const f32 dx = c[i].x - at.x, dy = c[i].y - at.y;
            maxx = fmaxf(maxx, fabsf(dx));
            maxy = fmaxf(maxy, fabsf(dy));
            switch (cases[k].shape) {
            case DE_EMITTER_SHAPE_2D_POINT:
                EXPECT_FLOAT_EQ(dx * dx + dy * dy, 0.0f, 0.0f);
                break;
            case DE_EMITTER_SHAPE_2D_CIRCLE: {
                const f32 r = sqrtf(dx * dx + dy * dy);
                EXPECT_TRUE(r <= 20.001f);
                if (cases[k].edge)
                    EXPECT_FLOAT_EQ(r, 20.0f, 1e-3f);
                break;
            }
            case DE_EMITTER_SHAPE_2D_RECT:
                EXPECT_TRUE(fabsf(dx) <= 30.001f);
                EXPECT_TRUE(fabsf(dy) <= 10.001f);
                if (cases[k].edge)
                    EXPECT_TRUE(fabsf(fabsf(dx) - 30.0f) < 1e-3f ||
                                fabsf(fabsf(dy) - 10.0f) < 1e-3f);
                break;
            case DE_EMITTER_SHAPE_2D_LINE:
                EXPECT_TRUE(fabsf(dx) <= 40.001f);
                EXPECT_FLOAT_EQ(dy, 0.0f, 0.0f);
                break;
            default:
                break;
            }
        }
        if (cases[k].shape != DE_EMITTER_SHAPE_2D_POINT)
            EXPECT_TRUE(maxx > cases[k].size.x * 0.8f); /* the shape is filled, not a point */
        de_particles_2d_destroy(p);
    }
    /* A rotated line runs along the rotated axis (90 degrees: screen y). */
    de_particles_2d *p = make(&(de_particles_2d_desc){.shape = DE_EMITTER_SHAPE_2D_LINE,
                                                      .shape_size = {40, 0}});
    ASSERT_TRUE(p != NULL);
    de_particles_2d_set_transform(p, at, 1.5707963f);
    (void)de_particles_2d_burst(p, 100);
    centres(p, c, &n);
    for (u32 i = 0; i < n; ++i)
        EXPECT_FLOAT_EQ(c[i].x, at.x, 1e-3f);
    de_particles_2d_destroy(p);
}

TEST(particles_2d, gravity_drag_and_direction) {
    /* Straight right at 100 px/s, no spread: after 1 s, x = 100. */
    de_particles_2d *p = make(&(de_particles_2d_desc){.speed_min = 100, .lifetime_min = 5});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    for (u32 i = 0; i < 60; ++i)
        de_particles_2d_update(p, DT);
    de_vec2 c[512];
    u32 n = 0;
    centres(p, c, &n);
    ASSERT_EQ(n, 1u);
    EXPECT_FLOAT_EQ(c[0].x, 100.0f, 0.05f);
    EXPECT_FLOAT_EQ(c[0].y, 0.0f, 1e-4f);
    de_particles_2d_destroy(p);

    /* Gravity down from rest: y grows and x stays. Drag slows a fast particle. */
    p = make(&(de_particles_2d_desc){.gravity = {0, 100}, .lifetime_min = 5});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    for (u32 i = 0; i < 60; ++i)
        de_particles_2d_update(p, DT);
    centres(p, c, &n);
    EXPECT_FLOAT_EQ(c[0].x, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(c[0].y, 50.0f, 1.5f); /* g t^2 / 2, semi-implicit Euler */
    de_particles_2d_destroy(p);

    p = make(&(de_particles_2d_desc){.speed_min = 100, .drag = 2.0f, .lifetime_min = 5});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    for (u32 i = 0; i < 60; ++i)
        de_particles_2d_update(p, DT);
    centres(p, c, &n);
    EXPECT_TRUE(c[0].x < 60.0f);
    EXPECT_TRUE(c[0].x > 30.0f);
    de_particles_2d_destroy(p);

    /* Radial: every particle moves away from the centre. */
    p = make(&(de_particles_2d_desc){.shape = DE_EMITTER_SHAPE_2D_CIRCLE,
                                     .shape_size = {5, 0},
                                     .edge_only = true,
                                     .radial = true,
                                     .speed_min = 50,
                                     .lifetime_min = 5});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 50);
    de_particles_2d_update(p, 0.2f);
    centres(p, c, &n);
    for (u32 i = 0; i < n; ++i)
        EXPECT_TRUE(sqrtf(c[i].x * c[i].x + c[i].y * c[i].y) > 10.0f);
    de_particles_2d_destroy(p);
}

TEST(particles_2d, local_space_follows_the_emitter) {
    de_particles_2d *p = make(&(de_particles_2d_desc){.local_space = true, .lifetime_min = 5});
    de_particles_2d *w = make(&(de_particles_2d_desc){.lifetime_min = 5});
    ASSERT_TRUE(p != NULL && w != NULL);
    (void)de_particles_2d_burst(p, 1);
    (void)de_particles_2d_burst(w, 1);
    de_particles_2d_set_transform(p, (de_vec2){50, 60}, 0);
    de_particles_2d_set_transform(w, (de_vec2){50, 60}, 0);
    de_vec2 c[512];
    u32 n = 0;
    centres(p, c, &n);
    EXPECT_FLOAT_EQ(c[0].x, 50.0f, 0.0f);
    EXPECT_FLOAT_EQ(c[0].y, 60.0f, 0.0f);
    centres(w, c, &n);
    EXPECT_FLOAT_EQ(c[0].x, 0.0f, 0.0f);
    de_particles_2d_destroy(p);
    de_particles_2d_destroy(w);
}

/* ---- Look ------------------------------------------------------------------------------------ */

TEST(particles_2d, size_and_colour_follow_their_curves) {
    de_particles_2d *p = make(&(de_particles_2d_desc){
        .lifetime_min = 1.0f,
        .size_min = 10.0f,
        .color_min = {0.5f, 0.5f, 0.5f, 1},
        .size_over_life = {.count = 2, .t = {0, 1}, .value = {1, 3}},
        .color_over_life = {.count = 2, .t = {0, 1}, .color = {{1, 1, 1, 1}, {0, 1, 1, 0}}}});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    for (u32 i = 0; i < 30; ++i)
        de_particles_2d_update(p, DT);
    de_quad_2d q[2];
    ASSERT_EQ(de_particles_2d_build_quads(p, q, 2), 1u);
    EXPECT_FLOAT_EQ(q[0].rect.z, 20.0f, 0.05f); /* 10 x curve(0.5) = 10 x 2 */
    EXPECT_FLOAT_EQ(q[0].color.x, 0.25f, 0.01f);
    EXPECT_FLOAT_EQ(q[0].color.y, 0.5f, 1e-5f);
    EXPECT_FLOAT_EQ(q[0].color.w, 0.5f, 0.01f);
    de_particles_2d_destroy(p);

    /* Zero size or zero alpha: no quad (de_render_2d_draw refuses empty rects). */
    p = make(&(de_particles_2d_desc){.size_over_life = {.count = 1, .t = {0}, .value = {0}}});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 4);
    EXPECT_EQ(de_particles_2d_build_quads(p, q, 2), 0u);
    de_particles_2d_destroy(p);
}

TEST(particles_2d, atlas_frames) {
    /* 4 x 2 atlas, 8 frames over a 1 s life: frame 4 at t = 0.5 is column 0, row 1. */
    de_particles_2d *p = make(&(de_particles_2d_desc){
        .lifetime_min = 1.0f, .atlas_cols = 4, .atlas_rows = 2, .nearest = true});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    de_quad_2d q[2];
    ASSERT_EQ(de_particles_2d_build_quads(p, q, 2), 1u);
    EXPECT_FLOAT_EQ(q[0].uv.x, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(q[0].uv.z, 0.25f, 0.0f);
    EXPECT_FLOAT_EQ(q[0].uv.w, 0.5f, 0.0f);
    EXPECT_TRUE(q[0].nearest);
    for (u32 i = 0; i < 3; ++i) /* 0.51 s; one update is clamped to DE_PARTICLES_2D_MAX_DT */
        de_particles_2d_update(p, 0.17f);
    ASSERT_EQ(de_particles_2d_build_quads(p, q, 2), 1u);
    EXPECT_FLOAT_EQ(q[0].uv.x, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(q[0].uv.y, 0.5f, 0.0f);
    EXPECT_FLOAT_EQ(q[0].uv.w, 1.0f, 0.0f);
    de_particles_2d_destroy(p);

    /* FPS mode, 3 of 4 frames, 10 fps: after 0.45 s, step 4 wraps to frame 1. */
    p = make(&(de_particles_2d_desc){.lifetime_min = 5.0f,
                                     .atlas_cols = 2,
                                     .atlas_rows = 2,
                                     .frame_count = 3,
                                     .frame_mode = DE_PARTICLE_FRAMES_2D_FPS,
                                     .frames_per_second = 10.0f});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 1);
    de_particles_2d_update(p, 0.2f);
    de_particles_2d_update(p, 0.2f);
    de_particles_2d_update(p, 0.05f);
    ASSERT_EQ(de_particles_2d_build_quads(p, q, 2), 1u);
    EXPECT_FLOAT_EQ(q[0].uv.x, 0.5f, 0.0f);
    EXPECT_FLOAT_EQ(q[0].uv.y, 0.0f, 0.0f);
    de_particles_2d_destroy(p);

    /* Random start frames use more than one frame. */
    p = make(&(de_particles_2d_desc){.atlas_cols = 4, .random_start_frame = true});
    ASSERT_TRUE(p != NULL);
    (void)de_particles_2d_burst(p, 32);
    de_quad_2d many[32];
    ASSERT_EQ(de_particles_2d_build_quads(p, many, 32), 32u);
    u32 seen = 0;
    for (u32 i = 0; i < 32; ++i)
        seen |= 1u << (u32)(many[i].uv.x * 4.0f + 0.5f);
    EXPECT_GT(seen & (seen - 1u), 0u); /* at least two bits */
    de_particles_2d_destroy(p);
}

TEST(particles_2d, update_and_burst_do_not_allocate) {
    de_tracking_allocator t;
    const de_allocator a = de_tracking_allocator_init(&t, NULL, DE_MEM_RENDER);
    de_particles_2d_desc d = fountain(9);
    d.allocator = &a;
    de_particles_2d *p = NULL;
    ASSERT_EQ(de_particles_2d_create(NULL, &d, &p), DE_OK);
    const de_tracking_stats before = de_tracking_allocator_stats(&t);
    de_quad_2d q[64];
    for (u32 i = 0; i < 300; ++i) {
        de_particles_2d_update(p, DT);
        (void)de_particles_2d_burst(p, 5);
        (void)de_particles_2d_build_quads(p, q, 64);
        (void)de_particles_2d_checksum(p);
    }
    const de_tracking_stats after = de_tracking_allocator_stats(&t);
    EXPECT_EQ(after.alloc_count, before.alloc_count);
    EXPECT_EQ(after.realloc_count, before.realloc_count);
    EXPECT_GT(de_particles_2d_get_stats(p).alive, 0u);
    de_particles_2d_destroy(p);
    EXPECT_EQ(de_tracking_allocator_stats(&t).blocks_live, 0u);
}

TEST(particles_2d, bad_inputs_are_ignored) {
    de_particles_2d *p = make(&(de_particles_2d_desc){.rate = 60});
    ASSERT_TRUE(p != NULL);
    const u64 h = de_particles_2d_checksum(p);
    de_particles_2d_update(p, NAN);
    de_particles_2d_update(p, -1.0f);
    de_particles_2d_update(p, 0.0f);
    EXPECT_EQ(de_particles_2d_checksum(p), h);
    de_particles_2d_set_transform(p, (de_vec2){NAN, 0}, 0);
    de_particles_2d_update(p, 10.0f); /* clamped to DE_PARTICLES_2D_MAX_DT */
    EXPECT_FLOAT_EQ(de_particles_2d_get_stats(p).time, DE_PARTICLES_2D_MAX_DT, 1e-5f);
    de_quad_2d q[64];
    const u32 n = de_particles_2d_build_quads(p, q, 64);
    for (u32 i = 0; i < n; ++i)
        EXPECT_TRUE(isfinite(q[i].rect.x));
    EXPECT_EQ(de_particles_2d_build_quads(NULL, q, 4), 0u);
    EXPECT_EQ(de_particles_2d_build_quads(p, NULL, 4), 0u);
    EXPECT_EQ(de_particles_2d_burst(NULL, 4), 0u);
    de_particles_2d_update(NULL, DT);
    EXPECT_EQ(de_particles_2d_draw(p, (de_view){0}, DE_2D_STAGE_OVERLAY, 0),
              DE_ERR_INVALID_ARGUMENT); /* no renderer */
    EXPECT_EQ(de_particles_2d_draw(NULL, (de_view){0}, DE_2D_STAGE_OVERLAY, 0),
              DE_ERR_INVALID_ARGUMENT);
    de_particles_2d_destroy(p);
}

/* ---- Draw path (null GPU backend) ------------------------------------------------------------ */

typedef struct pfx {
    de_tracking_allocator track, dev_track;
    de_allocator alloc, dev_alloc;
    de_type_registry *types;
    de_gpu_device *d;
    de_renderer *r;
} pfx;

static void pfx_setup(pfx *f) {
    memset(f, 0, sizeof *f);
}

static void pfx_teardown(pfx *f) {
    if (f->r != NULL)
        de_renderer_destroy(f->r);
    if (f->d != NULL)
        de_gpu_device_destroy(f->d);
    if (f->types != NULL)
        de_type_registry_destroy(f->types);
    f->r = NULL;
    f->d = NULL;
    f->types = NULL;
}

static void pfx_start(pfx *f) {
    f->alloc = de_tracking_allocator_init(&f->track, NULL, DE_MEM_RENDER);
    f->dev_alloc = de_tracking_allocator_init(&f->dev_track, NULL, DE_MEM_RENDER);
    de_fp_env_init_thread();
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL,
                                                         .allocator = &f->dev_alloc,
                                                         .pipeline_cache_dir = ""},
                                   &f->d),
              DE_OK);
    ASSERT_EQ(de_type_registry_create(&f->alloc, &f->types), DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d,
                                                     .types = f->types,
                                                     .allocator = &f->alloc,
                                                     .frames_in_flight = 2},
                                 &f->r),
              DE_OK);
}

TEST_F(particles_2d, draw_queues_quads_with_the_blend_material, pfx) {
    pfx_start(f);
    de_particles_2d *add = NULL, *alpha = NULL;
    de_particles_2d_desc d = fountain(5);
    d.blend = DE_BLEND_2D_ADD;
    ASSERT_EQ(de_particles_2d_create(f->r, &d, &add), DE_OK);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 1u); /* the emitter's ADD material */
    ASSERT_EQ(de_particles_2d_create(f->r, &(de_particles_2d_desc){0}, &alpha), DE_OK);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 1u); /* ALPHA uses the built-in one */
    de_particles_2d_update(add, DT);
    (void)de_particles_2d_burst(alpha, 3);
    const u32 n_add = de_particles_2d_get_stats(add).alive;
    ASSERT_GT(n_add, 0u);
    ASSERT_EQ(de_particles_2d_draw(add, (de_view){0}, DE_2D_STAGE_OVERLAY, 2), DE_OK);
    ASSERT_EQ(de_particles_2d_draw(alpha, (de_view){0}, DE_2D_STAGE_SCENE, 0), DE_OK);
    de__r2d_prepare(f->r);
    u32 nb = 0, nq = 0;
    const de__r2d_batch *b = de__r2d_packet(f->r, &nb);
    (void)de__r2d_packet_quads(f->r, &nq);
    ASSERT_EQ(nb, 2u);
    EXPECT_EQ(nq, n_add + 3u);
    /* Sorted by stage: the scene batch (ALPHA) first, then the overlay batch (ADD). */
    EXPECT_EQ(b[0].stage, (u8)DE_2D_STAGE_SCENE);
    EXPECT_EQ(b[0].count, 3u);
    EXPECT_EQ(b[1].stage, (u8)DE_2D_STAGE_OVERLAY);
    EXPECT_EQ(b[1].count, n_add);
    EXPECT_EQ(b[1].layer, 2);
    EXPECT_NE(b[0].material, b[1].material);
    /* An empty emitter queues nothing and is not an error. */
    de_particles_2d_reset(alpha, 1);
    EXPECT_EQ(de_particles_2d_draw(alpha, (de_view){0}, DE_2D_STAGE_SCENE, 0), DE_OK);
    de_particles_2d_destroy(add);
    EXPECT_EQ(de_render_2d_get_stats(f->r).materials, 0u);
    de_particles_2d_destroy(alpha);
    /* Every blend mode gets its material. */
    for (u32 blend = 0; blend < DE_BLEND_2D_COUNT; ++blend) {
        de_particles_2d *p = NULL;
        ASSERT_EQ(de_particles_2d_create(
                      f->r, &(de_particles_2d_desc){.blend = (de_blend_2d)blend}, &p),
                  DE_OK);
        de_particles_2d_destroy(p);
    }
    pfx_teardown(f);
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).blocks_live, 0u);
}
