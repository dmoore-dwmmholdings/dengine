/* test_view_ray.c: screen rays and world-to-screen (DENG-1326). */
#include "de_test.h"
#include <dengine/de_render.h>
#include <math.h>

#define W 2560.0f
#define H 1600.0f

static de_view_camera make_cam(de_projection proj) {
    de_view_camera c = {0};
    c.transform = de_transform_identity();
    /* Far from the origin, looking along world +Y with a roll and a tilt. */
    c.transform.position = (de_dvec3){48000.25, -31000.5, 120.125};
    c.transform.rotation =
        de_quat_mul(de_quat_axis_angle((de_vec3){0, 0, 1}, 0.7f),
                    de_quat_mul(de_quat_axis_angle((de_vec3){1, 0, 0}, 1.1f),
                                de_quat_axis_angle((de_vec3){0, 1, 0}, 0.2f)));
    c.projection = proj;
    c.fov_y = 0.9f;
    c.ortho_height = 12;
    c.near_z = 0.25f;
    c.viewport_width = W;
    c.viewport_height = H;
    c.render_scale = 1;
    c.content_scale = 1;
    return c;
}

static de_dvec3 at(const de_view_ray *r, f64 t) {
    return (de_dvec3){r->origin.x + r->direction.x * t, r->origin.y + r->direction.y * t,
                      r->origin.z + r->direction.z * t};
}

static f32 round_trip_max(const de_view_camera *c, f32 sx, f32 sy, f64 t) {
    f32 worst = 0;
    for (u32 j = 0; j <= 8; ++j)
        for (u32 i = 0; i <= 8; ++i) {
            const de_vec2 p = {(f32)i / 8 * W * sx, (f32)j / 8 * H * sy};
            de_view_ray ray;
            if (!de_view_screen_ray(c, p, &ray))
                return 1e9f;
            de_vec2 q;
            f32 depth;
            if (!de_view_world_to_screen(c, at(&ray, ray.t_near + t), &q, &depth))
                return 1e9f;
            worst = fmaxf(worst, fmaxf(fabsf(q.x - p.x), fabsf(q.y - p.y)));
        }
    return worst;
}

TEST(view_ray, perspective_round_trip_under_a_hundredth_of_a_pixel) {
    de_view_camera c = make_cam(DE_PROJ_PERSPECTIVE);
    EXPECT_TRUE(round_trip_max(&c, 1, 1, 0.5) < 0.01f);
    EXPECT_TRUE(round_trip_max(&c, 1, 1, 300) < 0.01f);
}
TEST(view_ray, orthographic_round_trip_under_a_hundredth_of_a_pixel) {
    de_view_camera c = make_cam(DE_PROJ_ORTHOGRAPHIC);
    EXPECT_TRUE(round_trip_max(&c, 1, 1, 0.5) < 0.01f);
    EXPECT_TRUE(round_trip_max(&c, 1, 1, 5000) < 0.01f);
}
TEST(view_ray, content_scale_and_render_scale_spaces) {
    for (u32 k = 0; k < 2; ++k) {
        de_view_camera c = make_cam(k ? DE_PROJ_ORTHOGRAPHIC : DE_PROJ_PERSPECTIVE);
        c.content_scale = 2;
        c.space = DE_VIEW_SPACE_POINTS; /* 1280 x 800 points on a 2560 x 1600 viewport */
        EXPECT_TRUE(round_trip_max(&c, 0.5f, 0.5f, 3) < 0.01f);
        de_view_ray a, b;
        de_view_camera one = make_cam(c.projection);
        ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){640, 400}, &a));
        ASSERT_TRUE(de_view_screen_ray(&one, (de_vec2){1280, 800}, &b));
        EXPECT_FLOAT_EQ((f32)(a.direction.x - b.direction.x), 0, 1e-9f);
        EXPECT_FLOAT_EQ((f32)(a.origin.y - b.origin.y), 0, 1e-9f);
        /* Render pixels at 0.75 scale: 1920 x 1200. */
        c.content_scale = 3; /* ignored in this space */
        c.render_scale = 0.75f;
        c.space = DE_VIEW_SPACE_RENDER_PIXELS;
        EXPECT_TRUE(round_trip_max(&c, 0.75f, 0.75f, 3) < 0.01f);
        ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){960, 600}, &a));
        EXPECT_FLOAT_EQ((f32)(a.direction.z - b.direction.z), 0, 1e-9f);
        c.space = DE_VIEW_SPACE_OUTPUT_PIXELS;
        ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){1280, 800}, &a));
        EXPECT_FLOAT_EQ((f32)(a.direction.z - b.direction.z), 0, 1e-9f);
    }
}
TEST(view_ray, rays_agree_with_the_reverse_z_matrices) {
    de_view_camera c = make_cam(DE_PROJ_PERSPECTIVE);
    for (u32 k = 0; k < 2; ++k) {
        if (k)
            c = make_cam(DE_PROJ_ORTHOGRAPHIC);
        /* Camera at the origin so f32 matrices are exact enough: compare projection only. */
        c.transform.position = (de_dvec3){0, 0, 0};
        const de_affine world = de_affine_from_trs((de_vec3){0, 0, 0}, c.transform.rotation,
                                                   c.transform.scale);
        const de_affine view_a = de_affine_inverse(&world);
        const de_mat4 view = de_affine_to_m4(&view_a);
        const f32 aspect = W / H;
        const de_mat4 proj = k ? de_m4_ortho_rz(-6 * aspect, 6 * aspect, -6, 6, 0.25f, 100000.0f)
                               : de_m4_perspective_rz(0.9f, aspect, 0.25f);
        const de_mat4 vp = de_m4_mul(&proj, &view);
        for (u32 i = 0; i < 5; ++i) {
            const de_vec2 p = {(f32)i * 600 + 100, (f32)i * 350 + 40};
            de_view_ray ray;
            ASSERT_TRUE(de_view_screen_ray(&c, p, &ray));
            const f64 t = ray.t_near + 2.5;
            const de_dvec3 w = at(&ray, t);
            const de_vec4 clip = de_m4_mul_v4(&vp, (de_vec4){(f32)w.x, (f32)w.y, (f32)w.z, 1});
            const f32 nx = clip.x / clip.w, ny = clip.y / clip.w, nz = clip.z / clip.w;
            de_vec2 q;
            f32 depth;
            ASSERT_TRUE(de_view_world_to_screen(&c, w, &q, &depth));
            EXPECT_FLOAT_EQ((nx + 1) * 0.5f * W, q.x, 0.05f);
            EXPECT_FLOAT_EQ((1 - ny) * 0.5f * H, q.y, 0.05f);
            EXPECT_FLOAT_EQ(nz, depth, 1e-4f);
            EXPECT_TRUE(depth > 0 && depth <= 1.0001f);
        }
    }
}
TEST(view_ray, reverse_z_depth_at_the_planes) {
    de_view_camera c = make_cam(DE_PROJ_PERSPECTIVE);
    de_view_ray r;
    ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){1280, 800}, &r));
    de_vec2 q;
    f32 d;
    ASSERT_TRUE(de_view_world_to_screen(&c, at(&r, r.t_near), &q, &d));
    EXPECT_FLOAT_EQ(d, 1, 1e-5f); /* near plane */
    ASSERT_TRUE(de_view_world_to_screen(&c, at(&r, r.t_near * 4), &q, &d));
    EXPECT_FLOAT_EQ(d, 0.25f, 1e-5f);
    EXPECT_TRUE(isinf(r.t_far));
    EXPECT_FLOAT_EQ(q.x, 1280, 0.01f);
    EXPECT_FLOAT_EQ(q.y, 800, 0.01f);

    c = make_cam(DE_PROJ_ORTHOGRAPHIC);
    ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){0, 0}, &r));
    EXPECT_FLOAT_EQ((f32)r.t_near, 0, 0);
    ASSERT_TRUE(de_view_world_to_screen(&c, at(&r, 0), &q, &d));
    EXPECT_FLOAT_EQ(d, 1, 1e-6f);
    ASSERT_TRUE(de_view_world_to_screen(&c, at(&r, r.t_far), &q, &d));
    EXPECT_FLOAT_EQ(d, 0, 1e-5f);
    /* Top left of the viewport: the near-plane corner. */
    EXPECT_FLOAT_EQ(q.x, 0, 0.01f);
    EXPECT_FLOAT_EQ(q.y, 0, 0.01f);
}
TEST(view_ray, defaults_behind_the_eye_and_invalid_input) {
    de_view_camera c = make_cam(DE_PROJ_PERSPECTIVE);
    c.fov_y = 0;
    c.near_z = 0;
    c.render_scale = 0;
    c.content_scale = 0;
    de_view_ray r;
    ASSERT_TRUE(de_view_screen_ray(&c, (de_vec2){1280, 800}, &r));
    EXPECT_FLOAT_EQ((f32)r.t_near, 0.1f, 1e-6f);
    /* A point behind the eye does not project. */
    de_dvec3 behind = at(&r, -5);
    de_vec2 q;
    EXPECT_FALSE(de_view_world_to_screen(&c, behind, &q, NULL));
    EXPECT_FALSE(de_view_screen_ray(NULL, (de_vec2){0, 0}, &r));
    EXPECT_FALSE(de_view_screen_ray(&c, (de_vec2){NAN, 0}, &r));
    EXPECT_FALSE(de_view_screen_ray(&c, (de_vec2){0, 0}, NULL));
    c.viewport_width = 0;
    EXPECT_FALSE(de_view_screen_ray(&c, (de_vec2){0, 0}, &r));
    EXPECT_FALSE(de_view_world_to_screen(&c, (de_dvec3){0, 0, 0}, &q, NULL));
}
