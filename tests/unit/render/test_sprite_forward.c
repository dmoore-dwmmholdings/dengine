/* DENG-1318: a sprite in the forward path at native resolution (scale 1, MSAA 4x, no upscaler).
 * Native backend, real renderer, on the pixel fixture's sprite and orthographic camera (1 world
 * unit is 1 output pixel). The checks are analytic, not stored images:
 *   - two identical static frames are byte-identical (no jitter, no temporal reconstruction);
 *   - the sprite is drawn (an unlit white quad reaches the output), not black;
 *   - turning the sprite about the camera's X axis by 0, 30 and 60 degrees foreshortens its ink
 *     (the sum of its coverage) by about cos(pitch);
 *   - the edge band is about one pixel wide (blur or temporal smear widen it).
 * Metal only (SKIPs without a device or below the Base tier). */
#include "pixel_fixture.h"

enum { OUT_W = 256, OUT_H = 256 };
/* Sizes with fractional pixel edges, so every edge pixel is partly covered (MSAA coverage). */
#define SPRITE_W 100.4f
#define SPRITE_H 60.3f

typedef struct sf_stats {
    f64 ink;         /* the sum of coverage, in pixels */
    u32 ink_pixels;  /* coverage above 0.1 */
    u32 edge_pixels; /* coverage in (0.1, 0.9) */
    u32 peak;        /* the brightest red code */
} sf_stats;

static sf_stats sf_measure(const u8 *rgba, u32 w, u32 h) {
    u32 lo = 255, hi = 0;
    for (u32 i = 0; i < w * h; ++i) {
        const u32 v = rgba[i * 4];
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
    }
    sf_stats s = {.peak = hi};
    if (hi <= lo + 32)
        return s;
    for (u32 i = 0; i < w * h; ++i) {
        const f32 c = ((f32)rgba[i * 4] - (f32)lo) / (f32)(hi - lo);
        s.ink += c;
        s.ink_pixels += c > .1f;
        s.edge_pixels += c > .1f && c < .9f;
    }
    return s;
}

static u32 sf_max_diff(const u8 *a, const u8 *b, size_t n) {
    u32 m = 0;
    for (size_t i = 0; i < n; ++i) {
        const u32 d = a[i] > b[i] ? (u32)(a[i] - b[i]) : (u32)(b[i] - a[i]);
        m = d > m ? d : m;
    }
    return m;
}

static void sf_start(pixel_fixture *f) {
    (void)make_pattern; /* the fixture's pattern helper, unused here */
    f->plain = true;
    f->msaa_samples = 4;
    start_pixel(f, DE_GPU_METAL, OUT_W, OUT_H, OUT_W, OUT_H, false);
    ASSERT_EQ(de_renderer_msaa_samples(f->r), 4u);
    de_render_settings settings = de_render_settings_preset_simple();
    settings.render_path = DE_RENDER_PATH_FORWARD;
    settings.upscaler = DE_UPSCALE_NONE;
    settings.render_scale = 1.0f;
    settings.dynamic_res_target_ms = 0;
    de_view_set_settings(f->r, f->view, &settings);
    de_render_set_2d_plane(f->r, DE_PLANE_TOP_XY); /* facing the identity camera */
    const DeRenderComponents *ids = de__render_components(f->world);
    DeSprite *s = de_entity_get(f->world, f->sprite, ids->sprite);
    s->size = (de_vec2){SPRITE_W, SPRITE_H};
    s->color = (de_vec4){1, 1, 1, 1};
    s->cast_shadows = false;
    s->unlit = true;
    DeCamera *camera = de_entity_get(f->world, f->camera, ids->camera);
    camera->tonemapper = de_tonemapper_builtin(f->r, DE_TM_NONE);
    camera->exposure_ev100 = -log2f(1.2f); /* exposure 1 / (1.2 x 2^EV100) = 1 */
    de_post_settings post = {.bloom_disable = true, .grading_disable = true};
    de_view_set_post(f->r, f->view, &post);
}

/* Turns the sprite about the X axis by `pitch`, renders `frames` frames and copies the output. */
static u8 *sf_capture(pixel_fixture *f, f32 pitch, u32 frames) {
    const de_builtin_component_ids bi = de_builtin_components(f->world);
    DeTransform *t = de_entity_get(f->world, f->sprite, bi.transform);
    t->position.z = -100; /* far enough that a turned sprite stays in front of the near plane */
    t->rotation = de_quat_axis_angle((de_vec3){1, 0, 0}, pitch);
    for (u32 i = 0; i < frames; ++i)
        pixel_frame(f);
    const u8 *out = read_output(f);
    u8 *copy = malloc((size_t)OUT_W * OUT_H * 4);
    if (copy != NULL && out != NULL)
        memcpy(copy, out, (size_t)OUT_W * OUT_H * 4);
    return copy;
}

TEST_F(sprite_forward, native_static_pitch_stable_and_sharp, pixel_fixture) {
    sf_start(f);
    u8 *a = sf_capture(f, 0, 4);
    ASSERT_TRUE(a != NULL);
    u8 *b = sf_capture(f, 0, 1);
    ASSERT_TRUE(b != NULL);
    const sf_stats flat = sf_measure(a, OUT_W, OUT_H);
    const u32 diff = sf_max_diff(a, b, (size_t)OUT_W * OUT_H * 4);
    const f64 perimeter = 2.0 * (SPRITE_W + SPRITE_H);
    printf("forward sprite: ink %.1f (area %.1f) pixels %u edge %u band %.2f peak %u diff %u\n",
           flat.ink, (f64)SPRITE_W * SPRITE_H, flat.ink_pixels, flat.edge_pixels,
           (f64)flat.edge_pixels / perimeter, flat.peak, diff);
    free(a);
    free(b);
    ASSERT_TRUE(flat.peak > 200u); /* drawn, not black */
    EXPECT_EQ(diff, 0u);
    /* Native resolution: the ink is the sprite's area in output pixels. */
    EXPECT_FLOAT_EQ(flat.ink, (f64)SPRITE_W * SPRITE_H, (f64)SPRITE_W * SPRITE_H * .02);
    /* One partly covered pixel along each edge: a band about one pixel wide. */
    const f64 band = (f64)flat.edge_pixels / perimeter;
    EXPECT_TRUE(band > .7 && band < 1.3);
    /* Pitch 0..60: the projected sprite foreshortens by cos(pitch) and stays static. */
    const f32 pitches[] = {0, DE_PI / 6, DE_PI / 3};
    for (u32 i = 0; i < 3; ++i) {
        u8 *p = sf_capture(f, pitches[i], 4);
        u8 *q = sf_capture(f, pitches[i], 1);
        ASSERT_TRUE(p != NULL && q != NULL);
        const sf_stats s = sf_measure(p, OUT_W, OUT_H);
        const u32 d = sf_max_diff(p, q, (size_t)OUT_W * OUT_H * 4);
        printf("forward sprite pitch %.0f: ink %.1f ratio %.3f (cos %.3f) edge %u diff %u\n",
               pitches[i] * 180 / DE_PI, s.ink, s.ink / flat.ink, cos(pitches[i]), s.edge_pixels,
               d);
        free(p);
        free(q);
        EXPECT_EQ(d, 0u);
        EXPECT_FLOAT_EQ(s.ink / flat.ink, cos(pitches[i]), .03);
    }
}
