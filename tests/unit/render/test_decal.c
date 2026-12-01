/*
 * test_decal.c: DENG-1214 deferred decals, the CPU side (render/passes/decal/decal.h): the box
 * transform, the axes and angle fade, the material fields, the screen rectangle and culling, and
 * the frame packing order. No GPU.
 */
#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_math.h>
#include <dengine/de_render.h>

#include "render/passes/decal/decal.h"

#include <math.h>
#include <string.h>

static de_mat4 identity4(void) {
    de_mat4 m;
    memset(&m, 0, sizeof m);
    m.m[0] = m.m[5] = m.m[10] = m.m[15] = 1.0f;
    return m;
}

/* A decal at `pos`, rotated 90 degrees about z, uniform scale `s`. */
static de__decal_snapshot snapshot(f32 px, f32 py, f32 pz, f32 s) {
    de__decal_snapshot d;
    memset(&d, 0, sizeof d);
    d.entity = 1u;
    /* columns: x -> +y, y -> -x, z -> +z */
    d.transform.m[0] = 0.0f;
    d.transform.m[1] = s;
    d.transform.m[2] = 0.0f;
    d.transform.m[3] = -s;
    d.transform.m[4] = 0.0f;
    d.transform.m[5] = 0.0f;
    d.transform.m[6] = 0.0f;
    d.transform.m[7] = 0.0f;
    d.transform.m[8] = s;
    d.transform.m[9] = px;
    d.transform.m[10] = py;
    d.transform.m[11] = pz;
    d.decal.material.id = 3u;
    d.decal.extent = (de_vec3){0.4f, 0.2f, 0.1f};
    d.decal.angle_fade = 0.5f;
    return d;
}

static de__material_params ready_material(void) {
    de__material_params m;
    memset(&m, 0, sizeof m);
    m.flags = DE__MATERIAL_FLAG_READY;
    m.base_color = (de__gs_float4){{0.5f, 0.25f, 1.0f, 0.75f}};
    m.pbr = (de__gs_float4){{0.0f, 0.6f, 1.5f, 0.5f}};
    m.textures[0].v[0] = 11u | DE__MATERIAL_TEXTURE_POINT;
    m.textures[0].v[2] = 13u;
    return m;
}

static void local_of(const de__decal_gpu *g, const f32 p[3], f32 out[3]) {
    for (u32 r = 0; r < 3u; ++r)
        out[r] = g->to_local[r][0] * p[0] + g->to_local[r][1] * p[1] + g->to_local[r][2] * p[2] +
                 g->to_local[r][3];
}

TEST(decal, pack_box_axes_material) {
    const de__decal_snapshot s = snapshot(0.1f, 0.2f, 0.3f, 2.0f);
    const de__material_params m = ready_material();
    const de_mat4 vp = identity4();
    de__decal_gpu g;
    ASSERT_TRUE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    /* The centre maps to 0; the box's +x face (0.5 * extent.x * scale along world +y) to 0.5. */
    f32 l[3];
    const f32 centre[3] = {0.1f, 0.2f, 0.3f};
    local_of(&g, centre, l);
    EXPECT_FLOAT_EQ(l[0], 0.0f, 1e-5f);
    EXPECT_FLOAT_EQ(l[1], 0.0f, 1e-5f);
    EXPECT_FLOAT_EQ(l[2], 0.0f, 1e-5f);
    const f32 face_x[3] = {0.1f, 0.2f + 0.5f * 0.4f * 2.0f, 0.3f};
    local_of(&g, face_x, l);
    EXPECT_FLOAT_EQ(l[0], 0.5f, 1e-5f);
    EXPECT_FLOAT_EQ(l[1], 0.0f, 1e-5f);
    const f32 face_y[3] = {0.1f - 0.5f * 0.2f * 2.0f, 0.2f, 0.3f};
    local_of(&g, face_y, l);
    EXPECT_FLOAT_EQ(l[1], 0.5f, 1e-5f);
    const f32 face_z[3] = {0.1f, 0.2f, 0.3f - 0.5f * 0.1f * 2.0f};
    local_of(&g, face_z, l);
    EXPECT_FLOAT_EQ(l[2], -0.5f, 1e-5f);
    /* Unit axes, whatever the scale. */
    EXPECT_FLOAT_EQ(g.axis_x[0], 0.0f, 1e-6f);
    EXPECT_FLOAT_EQ(g.axis_x[1], 1.0f, 1e-6f);
    EXPECT_FLOAT_EQ(g.axis_z[2], 1.0f, 1e-6f);
    EXPECT_FLOAT_EQ(g.axis_z[3], 0.5f, 0.0f);
    EXPECT_FLOAT_EQ(g.base_color[3], 0.75f, 0.0f);
    EXPECT_FLOAT_EQ(g.pbr[1], 0.6f, 0.0f);
    EXPECT_EQ(g.tex[0], 11u); /* flag bits masked */
    EXPECT_EQ(g.tex[1], 0u);
    EXPECT_EQ(g.tex[2], 13u);
}

TEST(decal, pack_rejects) {
    const de_mat4 vp = identity4();
    de__decal_gpu g;
    de__decal_snapshot s = snapshot(0.0f, 0.0f, 0.5f, 1.0f);
    de__material_params m = ready_material();
    m.flags = 0u; /* not loaded */
    EXPECT_FALSE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    m = ready_material();
    s.decal.extent.y = 0.0f;
    EXPECT_FALSE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    s = snapshot(0.0f, 0.0f, 0.5f, 0.0f); /* degenerate transform */
    EXPECT_FALSE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    s = snapshot(10.0f, 0.0f, 0.5f, 1.0f); /* right of the view */
    EXPECT_FALSE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    s = snapshot(0.0f, 0.0f, 0.5f, 1.0f);
    EXPECT_FALSE(de__decal_pack(&s, &m, &vp, 0, 32, &g));
    EXPECT_TRUE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
}

TEST(decal, pack_angle_fade_clamped) {
    const de_mat4 vp = identity4();
    const de__material_params m = ready_material();
    de__decal_gpu g;
    de__decal_snapshot s = snapshot(0.0f, 0.0f, 0.5f, 1.0f);
    s.decal.angle_fade = 3.0f;
    ASSERT_TRUE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    EXPECT_FLOAT_EQ(g.axis_z[3], 1.0f, 0.0f);
    s.decal.angle_fade = -1.0f;
    ASSERT_TRUE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    EXPECT_FLOAT_EQ(g.axis_z[3], 0.0f, 0.0f);
    s.decal.angle_fade = NAN;
    ASSERT_TRUE(de__decal_pack(&s, &m, &vp, 64, 32, &g));
    EXPECT_FLOAT_EQ(g.axis_z[3], 1.0f, 0.0f);
}

TEST(decal, pack_screen_rect) {
    const de_mat4 vp = identity4(); /* clip = position: x, y in [-1, 1] fill the view */
    const de__material_params m = ready_material();
    de__decal_gpu g;
    /* Box spans x in [0.4, 0.6] and y in [-0.2, 0.2]; the rect is conservative (float rounding
     * may add a pixel past the 2 px slack). */
    const de__decal_snapshot s = snapshot(0.5f, 0.0f, 0.5f, 1.0f);
    ASSERT_TRUE(de__decal_pack(&s, &m, &vp, 100, 50, &g));
    EXPECT_TRUE(g.rect[0] <= 70.0f && g.rect[0] >= 66.0f);
    EXPECT_TRUE(g.rect[2] >= 80.0f && g.rect[2] <= 83.0f);
    EXPECT_TRUE(g.rect[1] <= 20.0f && g.rect[1] >= 18.0f);
    EXPECT_TRUE(g.rect[3] >= 30.0f && g.rect[3] <= 33.0f);
    /* A corner behind the eye (w <= 0): the whole view. */
    de_mat4 persp = identity4();
    persp.m[15] = 0.0f;
    persp.m[11] = 1.0f; /* w = z */
    const de__decal_snapshot near = snapshot(0.0f, 0.0f, 0.0f, 1.0f);
    ASSERT_TRUE(de__decal_pack(&near, &m, &persp, 100, 50, &g));
    EXPECT_FLOAT_EQ(g.rect[0], 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(g.rect[3], 49.0f, 0.0f);
}

typedef struct material_calls {
    u32 calls;
} material_calls;

static void material_cb(void *user, de_material h, de__material_params *out) {
    material_calls *c = user;
    c->calls++;
    *out = ready_material();
    if (h.id == 2u)
        out->flags = 0u; /* still loading */
}

TEST(decal, pack_frame_keeps_order) {
    de__decal_snapshot in[4];
    for (u32 i = 0; i < 4u; ++i) {
        in[i] = snapshot(0.0f, 0.0f, 0.5f, 1.0f);
        in[i].entity = 10u + i;
        in[i].decal.material.id = i + 1u;
        in[i].decal.angle_fade = 0.1f * (f32)(i + 1u);
    }
    in[3].decal.material.id = 0u; /* no material: skipped without a call */
    const de_mat4 vp = identity4();
    de__decal_gpu out[4];
    material_calls c = {0};
    const u32 n = de__decal_pack_frame(in, 4u, material_cb, &c, &vp, 64, 32, out, 4u);
    EXPECT_EQ(c.calls, 3u);
    ASSERT_EQ(n, 2u); /* material 2 not ready */
    EXPECT_FLOAT_EQ(out[0].axis_z[3], 0.1f, 1e-6f);
    EXPECT_FLOAT_EQ(out[1].axis_z[3], 0.3f, 1e-6f);
    EXPECT_EQ(de__decal_pack_frame(in, 4u, material_cb, &c, &vp, 64, 32, out, 1u), 1u);
}
