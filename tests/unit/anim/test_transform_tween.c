/* test_transform_tween.c: DeTransformTween (DENG-1325). */
#include "de_test.h"
#include <dengine/de_anim.h>
#include <dengine/de_ecs.h>
#include <dengine/de_reflect.h>
#include <math.h>

static de_transform pose(f64 x, f64 y, f64 z, f32 yaw, f32 s) {
    de_transform t = de_transform_identity();
    t.position.x = x;
    t.position.y = y;
    t.position.z = z;
    t.rotation = de_quat_axis_angle((de_vec3){0, 0, 1}, yaw);
    t.scale = (de_vec3){s, s, s};
    return t;
}
static f32 pose_dist(const de_transform *a, const de_transform *b) {
    f32 d = (f32)fabs(a->position.x - b->position.x) + (f32)fabs(a->position.y - b->position.y) +
            (f32)fabs(a->position.z - b->position.z) + fabsf(a->scale.x - b->scale.x);
    f32 dot = fabsf(de_quat_dot(a->rotation, b->rotation));
    return d + (1 - dot);
}

TEST(transform_tween, reaches_target_and_holds_it) {
    de_transform a = pose(0, 0, 0, 0, 1), b = pose(4, -2, 1, 1.0f, 2);
    DeTransformTween t = de_transform_tween_make(&a, &b, .5f, DE_EASE_CUBIC_OUT);
    de_transform out;
    de_transform_tween_step(&t, .25f, &out);
    EXPECT_TRUE(t.active);
    EXPECT_FLOAT_EQ((f32)out.position.x, 4 * de_ease(DE_EASE_CUBIC_OUT, .5f), 1e-5f);
    de_transform_tween_step(&t, 1, &out);
    EXPECT_FALSE(t.active);
    EXPECT_FLOAT_EQ(pose_dist(&out, &b), 0, 1e-6f);
    de_transform_tween_step(&t, 1, &out);
    EXPECT_FLOAT_EQ(pose_dist(&out, &b), 0, 1e-6f);
}

TEST(transform_tween, frame_rate_independent_60_vs_120_hz_for_every_curve) {
    de_transform a = pose(0, 1, 2, 0, 1), b = pose(3, -2, 5, 2.0f, 1.5f);
    de_transform c = pose(-1, 4, 0, -1.0f, 0.5f);
    for (u32 curve = 0; curve < DE_EASE_CURVE_COUNT; ++curve) {
        DeTransformTween t60 = de_transform_tween_make(&a, &b, .5f, (de_ease_curve)curve);
        DeTransformTween t120 = t60;
        de_transform p60, p120;
        for (u32 i = 0; i < 15; ++i)
            de_transform_tween_step(&t60, 1.0f / 60, &p60);
        for (u32 i = 0; i < 30; ++i)
            de_transform_tween_step(&t120, 1.0f / 120, &p120);
        EXPECT_FLOAT_EQ(pose_dist(&p60, &p120), 0, 1e-4f);
        /* Retarget at the same instant, then compare again part way and at the end. */
        de_transform_tween_retarget(&t60, &c, .4f);
        de_transform_tween_retarget(&t120, &c, .4f);
        for (u32 i = 0; i < 12; ++i)
            de_transform_tween_step(&t60, 1.0f / 60, &p60);
        for (u32 i = 0; i < 24; ++i)
            de_transform_tween_step(&t120, 1.0f / 120, &p120);
        EXPECT_FLOAT_EQ(pose_dist(&p60, &p120), 0, 1e-4f);
    }
}

TEST(transform_tween, retarget_keeps_velocity_continuous) {
    de_transform a = pose(0, 0, 0, 0, 1), b = pose(10, 0, 0, 1.5f, 2);
    de_transform c = pose(-3, 6, 0, -1.0f, 1);
    const de_ease_curve curves[] = {DE_EASE_LINEAR, DE_EASE_CUBIC_OUT, DE_EASE_QUINT_IN_OUT,
                                    DE_EASE_BACK_OUT, DE_EASE_SPRING};
    for (u32 k = 0; k < sizeof curves / sizeof curves[0]; ++k) {
        DeTransformTween t = de_transform_tween_make(&a, &b, .6f, curves[k]);
        de_transform out;
        de_transform_tween_step(&t, .2f, &out);
        const de_transform before = de_transform_tween_sample(&t);
        de_dvec3 vp0;
        de_vec3 vs0, vw0;
        de_transform_tween_velocity(&t, &vp0, &vs0, &vw0);
        de_transform_tween_retarget(&t, &c, .5f);
        /* Same pose at the retarget instant: no snap. */
        const de_transform after = de_transform_tween_sample(&t);
        EXPECT_FLOAT_EQ(pose_dist(&before, &after), 0, 1e-6f);
        de_dvec3 vp1;
        de_vec3 vs1, vw1;
        de_transform_tween_velocity(&t, &vp1, &vs1, &vw1);
        const f64 tol = 1e-3 * (1 + fabs(vp0.x) + fabs(vp0.y));
        EXPECT_FLOAT_EQ(vp1.x, vp0.x, tol);
        EXPECT_FLOAT_EQ(vp1.y, vp0.y, tol);
        EXPECT_FLOAT_EQ(vs1.x, vs0.x, 1e-3f * (1 + fabsf(vs0.x)));
        EXPECT_FLOAT_EQ(vw1.z, vw0.z, 1e-2f * (1 + fabsf(vw0.z)));
        /* The new target is still reached exactly. */
        de_transform_tween_step(&t, 2, &out);
        EXPECT_FLOAT_EQ(pose_dist(&out, &c), 0, 1e-6f);
    }
}

TEST(transform_tween, retarget_of_a_finished_tween_starts_from_rest) {
    de_transform a = pose(0, 0, 0, 0, 1), b = pose(1, 0, 0, 0, 1), c = pose(5, 0, 0, 0, 1);
    DeTransformTween t = de_transform_tween_make(&a, &b, .1f, DE_EASE_LINEAR);
    de_transform out;
    de_transform_tween_step(&t, 1, &out);
    de_transform_tween_retarget(&t, &c, .5f);
    EXPECT_TRUE(t.active);
    de_dvec3 v;
    de_transform_tween_velocity(&t, &v, NULL, NULL);
    EXPECT_FLOAT_EQ((f32)v.x, 0, 1e-3f); /* from rest: no velocity to match, so no jump */
    de_transform_tween_step(&t, 1, &out);
    EXPECT_FLOAT_EQ((f32)out.position.x, 5, 1e-6f);
}

TEST(transform_tween, reduce_motion_swaps_the_move_for_a_fade) {
    de_transform a = pose(0, 0, 0, 0, 1), b = pose(8, 0, 0, 0, 1);
    DeTransformTween t = de_transform_tween_make(&a, &b, 1, DE_EASE_QUAD_IN);
    de_transform out;
    EXPECT_FALSE(de_tween_reduce_motion());
    de_transform_tween_step(&t, .25f, &out);
    EXPECT_TRUE(out.position.x < 8);
    EXPECT_FLOAT_EQ(t.fade, 1, 0);
    de_tween_set_reduce_motion(true);
    EXPECT_TRUE(de_tween_reduce_motion());
    de_transform_tween_step(&t, .25f, &out);
    EXPECT_FLOAT_EQ((f32)out.position.x, 8, 0);
    EXPECT_FLOAT_EQ(t.fade, .5f, 1e-6f);
    de_transform_tween_step(&t, 1, &out);
    EXPECT_FLOAT_EQ(t.fade, 1, 0);
    de_tween_set_reduce_motion(false);
}

TEST(transform_tween, system_writes_the_transform_before_propagation) {
    de_type_registry *types = NULL;
    de_world *w = NULL;
    ASSERT_EQ(de_type_registry_create(NULL, &types), DE_OK);
    de_world_desc wd = {0};
    wd.types = types;
    ASSERT_EQ(de_world_create(&wd, &w), DE_OK);
    de_component comp = de_tween_attach(w);
    ASSERT_TRUE(comp.id != 0);
    EXPECT_EQ(de_tween_attach(w).id, comp.id);
    const de_builtin_component_ids ids = de_builtin_components(w);
    de_entity e = de_entity_spawn(w);
    de_transform a = pose(0, 0, 0, 0, 1), b = pose(2, 0, 0, 0, 1);
    DeTransform *tr = de_entity_add(w, e, ids.transform);
    *tr = a;
    DeTransformTween *tw = de_entity_add(w, e, comp);
    *tw = de_transform_tween_make(&a, &b, 1, DE_EASE_LINEAR);
    for (u32 i = 0; i < 30; ++i)
        ASSERT_EQ(de_world_run_schedule(w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60, 0), DE_OK);
    const DeTransform *got = de_entity_get_const(w, e, ids.transform);
    const DeGlobalTransform *glob = de_entity_get_const(w, e, ids.global_transform);
    ASSERT_TRUE(got != NULL);
    EXPECT_FLOAT_EQ((f32)got->position.x, 1.0f, 1e-4f);
    ASSERT_TRUE(glob != NULL);
    EXPECT_FLOAT_EQ((f32)glob->position.x, 1.0f, 1e-4f); /* propagated the same run */
    for (u32 i = 0; i < 40; ++i)
        ASSERT_EQ(de_world_run_schedule(w, DE_SCHEDULE_POST_UPDATE, 1.0f / 60, 0), DE_OK);
    got = de_entity_get_const(w, e, ids.transform);
    EXPECT_FLOAT_EQ((f32)got->position.x, 2.0f, 1e-6f);
    de_world_destroy(w);
    de_type_registry_destroy(types);
}
