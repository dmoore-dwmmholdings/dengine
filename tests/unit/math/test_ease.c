/* test_ease.c: de_ease, the standard easing curves (DENG-1325). */
#include "de_test.h"

#include <dengine/de_math.h>

#include <math.h>

#define EPS 1e-5f

static const char *const k_names[DE_EASE_CURVE_COUNT] = {
    "linear",     "quad_in",    "quad_out",   "quad_in_out", "cubic_in",    "cubic_out",
    "cubic_in_out", "quint_in", "quint_out",  "quint_in_out", "back_in",    "back_out",
    "back_in_out", "elastic_in", "elastic_out", "elastic_in_out", "spring", "smoothstep"};

/* Per curve: value at the ends, at .25, .5 and .75 (reference values from the closed forms). */
TEST(ease, endpoints_and_finite_for_every_curve) {
    for (u32 c = 0; c < DE_EASE_CURVE_COUNT; ++c) {
        EXPECT_FLOAT_EQ(de_ease((de_ease_curve)c, 0), 0, EPS);
        EXPECT_FLOAT_EQ(de_ease((de_ease_curve)c, 1), 1, EPS);
        EXPECT_FLOAT_EQ(de_ease((de_ease_curve)c, -3), 0, EPS);
        EXPECT_FLOAT_EQ(de_ease((de_ease_curve)c, 7), 1, EPS);
        EXPECT_FLOAT_EQ(de_ease((de_ease_curve)c, NAN), 0, EPS);
        for (u32 i = 1; i < 100; ++i)
            EXPECT_TRUE(isfinite(de_ease((de_ease_curve)c, (f32)i / 100)));
        (void)k_names[c];
    }
}

TEST(ease, linear) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_LINEAR, .3f), .3f, EPS);
    EXPECT_FLOAT_EQ(de_ease((de_ease_curve)999, .3f), .3f, EPS);
}
TEST(ease, quad) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUAD_IN, .5f), .25f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUAD_OUT, .5f), .75f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUAD_IN_OUT, .25f), .125f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUAD_IN_OUT, .5f), .5f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUAD_IN_OUT, .75f), .875f, EPS);
}
TEST(ease, cubic) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_CUBIC_IN, .5f), .125f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_CUBIC_OUT, .5f), .875f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_CUBIC_IN_OUT, .25f), .0625f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_CUBIC_IN_OUT, .75f), .9375f, EPS);
}
TEST(ease, quint) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUINT_IN, .5f), 1.0f / 32, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUINT_OUT, .5f), 31.0f / 32, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUINT_IN_OUT, .25f), 16.0f / 1024, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUINT_IN_OUT, .5f), .5f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_QUINT_IN_OUT, .75f), 1 - 16.0f / 1024, EPS);
}
TEST(ease, back) {
    /* BACK_IN dips below 0, BACK_OUT overshoots 1; the in-out form does both. */
    EXPECT_TRUE(de_ease(DE_EASE_BACK_IN, .2f) < 0);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_BACK_IN, .5f), 1.70158f * .5f * .5f * (-1) + 2.70158f * .125f,
                    EPS);
    EXPECT_TRUE(de_ease(DE_EASE_BACK_OUT, .8f) > 1);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_BACK_OUT, .5f), 1 - de_ease(DE_EASE_BACK_IN, .5f), EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_BACK_IN_OUT, .5f), .5f, EPS);
    EXPECT_TRUE(de_ease(DE_EASE_BACK_IN_OUT, .1f) < 0);
    EXPECT_TRUE(de_ease(DE_EASE_BACK_IN_OUT, .9f) > 1);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_BACK_IN_OUT, .3f), 1 - de_ease(DE_EASE_BACK_IN_OUT, .7f), EPS);
}
TEST(ease, elastic) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_ELASTIC_OUT, .5f), 1 + powf(2, -5) * sinf(4.25f * 2.0943951f),
                    EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_ELASTIC_IN, .5f), 1 - de_ease(DE_EASE_ELASTIC_OUT, .5f), EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_ELASTIC_IN_OUT, .5f), .5f, 1e-4f);
    bool over = false;
    for (u32 i = 1; i < 100; ++i)
        over = over || de_ease(DE_EASE_ELASTIC_OUT, (f32)i / 100) > 1;
    EXPECT_TRUE(over);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_ELASTIC_IN_OUT, .3f), 1 - de_ease(DE_EASE_ELASTIC_IN_OUT, .7f),
                    1e-4f);
}
TEST(ease, spring) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_SPRING, .5f), 1 - expf(-2.5f) * cosf(1.75f * 3.14159265f), EPS);
    bool over = false;
    for (u32 i = 1; i < 100; ++i)
        over = over || de_ease(DE_EASE_SPRING, (f32)i / 100) > 1;
    EXPECT_TRUE(over);
    EXPECT_TRUE(fabsf(de_ease(DE_EASE_SPRING, .999f) - 1) < .01f);
}
TEST(ease, monotonic_for_non_overshooting_curves) {
    const de_ease_curve mono[] = {DE_EASE_LINEAR,     DE_EASE_QUAD_IN,     DE_EASE_QUAD_OUT,
                                  DE_EASE_QUAD_IN_OUT, DE_EASE_CUBIC_IN,   DE_EASE_CUBIC_OUT,
                                  DE_EASE_CUBIC_IN_OUT, DE_EASE_QUINT_IN,  DE_EASE_QUINT_OUT,
                                  DE_EASE_QUINT_IN_OUT};
    for (u32 c = 0; c < sizeof mono / sizeof mono[0]; ++c) {
        f32 prev = 0;
        for (u32 i = 1; i <= 100; ++i) {
            f32 v = de_ease(mono[c], (f32)i / 100);
            EXPECT_TRUE(v >= prev - 1e-6f);
            prev = v;
        }
    }
}

/* DENG-1341 */
TEST(ease, smoothstep) {
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_SMOOTHSTEP, .25f), .15625f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_SMOOTHSTEP, .5f), .5f, EPS);
    EXPECT_FLOAT_EQ(de_ease(DE_EASE_SMOOTHSTEP, .75f), .84375f, EPS);
    EXPECT_TRUE(fabsf(de_ease(DE_EASE_SMOOTHSTEP, .25f) - de_ease(DE_EASE_CUBIC_IN_OUT, .25f)) > .01f);
    f32 prev = 0;
    for (u32 i = 1; i <= 100; ++i) {
        f32 v = de_ease(DE_EASE_SMOOTHSTEP, (f32)i / 100);
        EXPECT_TRUE(v >= prev && v <= 1);
        prev = v;
    }
}
TEST(ease, range) {
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 2, 6, 1), 0, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 2, 6, 3), .15625f, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 2, 6, 4), .5f, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 2, 6, 9), 1, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_LINEAR, 0, 10, 2.5f), .25f, EPS);
    /* Reversed range: 1 at or before a... runs backwards. */
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_LINEAR, 10, 0, 7.5f), .25f, EPS);
    /* Degenerate range is a step. */
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 3, 3, 2.9f), 0, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 3, 3, 3), 1, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, NAN, 3, 3), 0, EPS);
    EXPECT_FLOAT_EQ(de_ease_range(DE_EASE_SMOOTHSTEP, 0, 1, NAN), 0, EPS);
}
