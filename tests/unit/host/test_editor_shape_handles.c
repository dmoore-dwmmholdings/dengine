#include "de_test.h"
#if !defined(DE_SHIPPING)
#include "host/editor/editor_gizmo.h"
#include "host/host_internal.h"
#include <dengine/de_audio.h>
#include <dengine/de_ecs.h>
#include <dengine/de_math.h>
#include <dengine/de_platform.h>
#include <dengine/de_render.h>
#include <math.h>
#include <string.h>

/* DENG-1210 (protocol 1.38, DIDE-126): the light and decal tools' shape handles, driven through
 * the CPU gizmo input with no renderer, window or transport.
 *
 * The camera is orthographic, at y = -10 looking along +Y, 60 px per metre: the world point
 * (x, _, z) is at pixel (400 + 60 x, 300 - 60 z). */
typedef struct shape_fx {
    de_engine engine;
    de__host host;
    de__editor ed;
    de_builtin_component_ids ids;
    de_component light, decal;
    unsigned char arena[65536];
    char note[32768];
    unsigned char read_arena[16384];
} shape_fx;

static void shape_fx_setup(shape_fx *f) {
    memset(f, 0, sizeof *f);
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    ASSERT_EQ(de_type_registry_create(NULL, &f->engine.types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.types = f->engine.types}, &f->engine.world), DE_OK);
    ASSERT_EQ(de_render_register_components(f->engine.world), DE_OK);
    f->ids = de_builtin_components(f->engine.world);
    f->light = de_component_find(f->engine.world, "DeLight");
    f->decal = de_component_find(f->engine.world, "DeDecal");
    ASSERT_TRUE(f->light.id != 0 && f->decal.id != 0);
    f->ed.e = &f->engine;
    f->ed.h = &f->host;
    f->ed.arena = f->arena;
    f->ed.arena_cap = sizeof f->arena;
    f->ed.note = f->note;
    f->ed.note_cap = sizeof f->note;
    de__ed_gizmo_reset(&f->ed);
}
static void shape_fx_teardown(shape_fx *f) {
    de__ed_gizmo_reset(&f->ed);
    de_world_destroy(f->engine.world);
    de_type_registry_destroy(f->engine.types);
    de_log_shutdown();
}

static de_entity spawn_at(shape_fx *f) {
    const de_entity e = de_entity_spawn(f->engine.world);
    DeTransform *t = de_entity_add(f->engine.world, e, f->ids.transform);
    ASSERT_TRUE(t != NULL);
    *t = de_transform_identity();
    return e;
}
static DeLight *add_light(shape_fx *f, de_entity e, de_light_kind kind) {
    DeLight *l = de_entity_add(f->engine.world, e, f->light);
    ASSERT_TRUE(l != NULL);
    memset(l, 0, sizeof *l);
    l->kind = kind;
    l->intensity = 100;
    return l;
}
static DeLight *light_of(shape_fx *f, de_entity e) {
    return (DeLight *)de_entity_get(f->engine.world, e, f->light);
}
static DeDecal *decal_of(shape_fx *f, de_entity e) {
    return (DeDecal *)de_entity_get(f->engine.world, e, f->decal);
}

static void use(const char *tool, de_entity e) {
    const de_ep_gizmo_tool_params q = {
        .tool = de_ep_cstr(tool), .space = de_ep_cstr("local"), .pivot = de_ep_cstr("pivot")};
    de__ed_gizmo_set_tool(&q);
    de__ed_gizmo_set_selection(&e.bits, 1);
}
static de__ed_cam camera(void) {
    return (de__ed_cam){.pos = {0, -10, 0}, .rot = {0, 0, 0, 1}, .ortho_h = 10, .w = 800, .h = 600};
}
static void pointer(shape_fx *f, const char *action, f32 x, f32 y, bool shift) {
    const de__ed_cam c = camera();
    de_ep_str mod = de_ep_cstr("shift");
    de_ep_input_event e = {
        .type = de_ep_cstr("pointer"), .has_action = true, .action = de_ep_cstr(action)};
    if (shift) {
        e.has_modifiers = true;
        e.modifiers.items = &mod;
        e.modifiers.count = 1;
    }
    de__ed_gizmo_input(&f->ed, 1, &c, &e, x, y);
}
static void key(shape_fx *f, const char *k) {
    const de__ed_cam c = camera();
    const de_ep_input_event e = {.type = de_ep_cstr("key"),
                                 .has_key = true,
                                 .key = de_ep_cstr(k),
                                 .has_action = true,
                                 .action = de_ep_cstr("down")};
    de__ed_gizmo_input(&f->ed, 1, &c, &e, 0, 0);
}

/* The last notification's topic, and for gizmo.dragEnd its op count (else -1). */
static i64 last_note(shape_fx *f, char *topic, size_t cap) {
    mpack_reader_t r;
    mpack_reader_init_data(&r, f->note, f->ed.note_cap);
    de_ep_arena a = {f->read_arena, sizeof f->read_arena, 0};
    i64 ops = -1;
    topic[0] = '\0';
    const u32 n = mpack_expect_map(&r);
    for (u32 i = 0; i < n && mpack_reader_error(&r) == mpack_ok; ++i) {
        char k[16];
        mpack_expect_cstr(&r, k, sizeof k);
        if (strcmp(k, "topic") == 0) {
            mpack_expect_cstr(&r, topic, cap);
        } else if (strcmp(k, "data") == 0 && strcmp(topic, "gizmo.dragEnd") == 0) {
            de_ep_gizmo_drag_end d;
            memset(&d, 0, sizeof d);
            de_ep_read_gizmo_drag_end(&r, &a, &d);
            ops = (i64)d.ops.count;
            if (d.ops.count == 1) {
                EXPECT_TRUE(de_ep_str_eq(d.ops.items[0].op, "set"));
                EXPECT_TRUE(d.ops.items[0].has_value && d.ops.items[0].value.len > 0);
            }
        } else {
            mpack_discard(&r);
        }
    }
    return ops;
}

TEST(editor_shape_handles, pins_protocol_138_schema) {
    EXPECT_STREQ(DE_EP_PROTOCOL_VERSION, "1.43"); /* DENG-1252 */
    EXPECT_STREQ(DE_EP_SCHEMA_HASH, "7c24023cf8990700");
}

TEST_F(editor_shape_handles, spot_cone_widens_and_clamps_to_inner, shape_fx) {
    const de_entity e = spawn_at(f);
    DeLight *l = add_light(f, e, DE_LIGHT_SPOT);
    l->range = 2;
    l->spot_inner = 0.3f;
    l->spot_outer = 0.5f;
    use("light", e);
    /* The cone handle: the cone's tip (0, 0, -2) plus tan(0.5) * 2 to the right. */
    const f32 hx = (f32)(400 + 60 * tan(0.5) * 2), hy = 420;
    char topic[32];
    pointer(f, "down", hx, hy, false);
    pointer(f, "move", hx + 60, hy, false);
    EXPECT_FLOAT_EQ(light_of(f, e)->spot_outer, atan2(tan(0.5) * 2 + 1, 2), 1e-4);
    EXPECT_EQ(last_note(f, topic, sizeof topic), -1);
    EXPECT_STREQ(topic, "gizmo.dragUpdate");
    pointer(f, "move", hx - 400, hy, false); /* past the axis: the outer cone stops at inner */
    EXPECT_FLOAT_EQ(light_of(f, e)->spot_outer, 0.3f, 1e-6);
    pointer(f, "move", hx + 4000, hy, false); /* never wider than pi/2 */
    EXPECT_TRUE(light_of(f, e)->spot_outer <= (f32)(DE_PI / 2) + 1e-6f);
    EXPECT_TRUE(light_of(f, e)->spot_outer > 1.5f);
    const u64 seq = f->ed.seq;
    pointer(f, "up", hx + 4000, hy, false);
    EXPECT_EQ(f->ed.seq, seq + 1);
    EXPECT_EQ(last_note(f, topic, sizeof topic), 1);
    EXPECT_STREQ(topic, "gizmo.dragEnd");
    /* The IDE commits the op; the engine puts the start value back until it does. */
    EXPECT_FLOAT_EQ(light_of(f, e)->spot_outer, 0.5f, 1e-6);
    EXPECT_FLOAT_EQ(light_of(f, e)->range, 2.0f, 1e-6);
}

TEST_F(editor_shape_handles, spot_inner_past_pi_over_2_holds_outer_at_pi_over_2, shape_fx) {
    const de_entity e = spawn_at(f);
    DeLight *l = add_light(f, e, DE_LIGHT_SPOT);
    l->range = 2;
    l->spot_inner = 2.0f;
    l->spot_outer = 0.5f;
    use("light", e);
    const f32 hx = (f32)(400 + 60 * tan(0.5) * 2), hy = 420;
    pointer(f, "down", hx, hy, false);
    pointer(f, "move", hx + 30, hy, false);
    EXPECT_FLOAT_EQ(light_of(f, e)->spot_outer, (f32)(DE_PI / 2), 1e-6);
    key(f, "Escape");
    EXPECT_FLOAT_EQ(light_of(f, e)->spot_outer, 0.5f, 1e-6);
}

TEST_F(editor_shape_handles, point_range_follows_the_pointer, shape_fx) {
    const de_entity e = spawn_at(f);
    add_light(f, e, DE_LIGHT_POINT)->range = 2;
    use("light", e);
    char topic[32];
    pointer(f, "down", 520, 300, false); /* on the range sphere, to the camera's right */
    pointer(f, "move", 580, 300, false);
    EXPECT_FLOAT_EQ(light_of(f, e)->range, 3.0f, 1e-4);
    pointer(f, "move", 100, 300, false); /* through the centre: the range stops at 0.01 */
    EXPECT_FLOAT_EQ(light_of(f, e)->range, 0.01f, 1e-6);
    pointer(f, "move", 640, 300, false);
    pointer(f, "up", 640, 300, false);
    EXPECT_EQ(last_note(f, topic, sizeof topic), 1);
    EXPECT_FLOAT_EQ(light_of(f, e)->range, 2.0f, 1e-6);
}

TEST_F(editor_shape_handles, rect_area_width_and_disk_size, shape_fx) {
    const de_entity r = spawn_at(f);
    DeLight *l = add_light(f, r, DE_LIGHT_RECT);
    l->range = 5;
    l->area_size = (de_vec2){2, 1};
    use("light", r);
    pointer(f, "down", 460, 300, false); /* the width handle, half the width to the right */
    pointer(f, "move", 490, 300, false);
    EXPECT_FLOAT_EQ(light_of(f, r)->area_size.x, 3.0f, 1e-4);
    EXPECT_FLOAT_EQ(light_of(f, r)->area_size.y, 1.0f, 1e-6);
    key(f, "Escape");
    EXPECT_FLOAT_EQ(light_of(f, r)->area_size.x, 2.0f, 1e-6);

    const de_entity d = spawn_at(f);
    l = add_light(f, d, DE_LIGHT_DISK);
    l->range = 5;
    l->area_size = (de_vec2){2, 2};
    use("light", d);
    pointer(f, "down", 460, 300, false);
    pointer(f, "move", 520, 300, false); /* twice the radius: twice the size */
    EXPECT_FLOAT_EQ(light_of(f, d)->area_size.x, 4.0f, 1e-4);
    EXPECT_FLOAT_EQ(light_of(f, d)->area_size.y, 4.0f, 1e-4);
    pointer(f, "cancel", 520, 300, false);
    EXPECT_FLOAT_EQ(light_of(f, d)->area_size.x, 2.0f, 1e-6);
}

TEST_F(editor_shape_handles, decal_size_and_depth_with_shift, shape_fx) {
    const de_entity e = spawn_at(f);
    DeDecal *dc = de_entity_add(f->engine.world, e, f->decal);
    ASSERT_TRUE(dc != NULL);
    memset(dc, 0, sizeof *dc);
    dc->extent = (de_vec3){2, 2, 1};
    /* Turned to face the camera: local +Y is world +Z, the depth (+Z) world -Y. */
    DeTransform *t = de_entity_get(f->engine.world, e, f->ids.transform);
    ASSERT_TRUE(t != NULL);
    t->rotation = (de_quat){(f32)sin(DE_PI / 4), 0, 0, (f32)cos(DE_PI / 4)};
    use("decal", e);
    char topic[32];
    /* The corner handle at (1, _, 1) on screen: it scales width and height. */
    pointer(f, "down", 460, 240, false);
    pointer(f, "move", 520, 180, false);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.x, 4.0f, 1e-3);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.y, 4.0f, 1e-3);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.z, 1.0f, 1e-6);
    /* Shift: the same drag scales the depth instead. */
    pointer(f, "move", 520, 180, true);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.x, 2.0f, 1e-6);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.z, 2.0f, 1e-3);
    pointer(f, "up", 520, 180, true);
    EXPECT_EQ(last_note(f, topic, sizeof topic), 1);
    EXPECT_FLOAT_EQ(decal_of(f, e)->extent.z, 1.0f, 1e-6);
}

TEST_F(editor_shape_handles, directional_has_no_handle_and_a_still_press_sends_no_ops, shape_fx) {
    const de_entity e = spawn_at(f);
    add_light(f, e, DE_LIGHT_DIRECTIONAL);
    use("light", e);
    pointer(f, "down", 400, 300, false);
    pointer(f, "move", 460, 300, false);
    pointer(f, "up", 460, 300, false);
    EXPECT_EQ(f->ed.seq, 0u);

    /* A press on a handle that never moves ends with no ops. */
    const de_entity p = spawn_at(f);
    add_light(f, p, DE_LIGHT_POINT)->range = 2;
    use("light", p);
    char topic[32];
    pointer(f, "down", 520, 300, false);
    pointer(f, "up", 520, 300, false);
    EXPECT_EQ(f->ed.seq, 1u);
    EXPECT_EQ(last_note(f, topic, sizeof topic), 0);

    /* The move tool does not grab shape handles. */
    use("move", p);
    pointer(f, "down", 520, 300, false);
    pointer(f, "move", 580, 300, false);
    pointer(f, "up", 580, 300, false);
    EXPECT_FLOAT_EQ(light_of(f, p)->range, 2.0f, 1e-6);
}

TEST_F(editor_shape_handles, escape_cancels_and_restores, shape_fx) {
    const de_entity e = spawn_at(f);
    add_light(f, e, DE_LIGHT_POINT)->range = 2;
    use("light", e);
    char topic[32];
    pointer(f, "down", 520, 300, false);
    pointer(f, "move", 580, 300, false);
    EXPECT_EQ(f->ed.seq, 1u);
    key(f, "Escape");
    EXPECT_EQ(f->ed.seq, 2u); /* the preview and its cancellation */
    EXPECT_EQ(last_note(f, topic, sizeof topic), 0);
    EXPECT_FLOAT_EQ(light_of(f, e)->range, 2.0f, 1e-6);
    pointer(f, "up", 580, 300, false); /* the drag is over: nothing more */
    EXPECT_EQ(f->ed.seq, 2u);
}


/* ---- DENG-1224 (protocol 1.39, DIDE-136): the audioSource and reverbZone tools ----------- */

#if DE_HAS_AUDIO
static void pointer_mod(shape_fx *f, const char *action, f32 x, f32 y, const char *mod) {
    const de__ed_cam c = camera();
    de_ep_str m = de_ep_cstr(mod != NULL ? mod : "");
    de_ep_input_event e = {
        .type = de_ep_cstr("pointer"), .has_action = true, .action = de_ep_cstr(action)};
    if (mod != NULL) {
        e.has_modifiers = true;
        e.modifiers.items = &m;
        e.modifiers.count = 1;
    }
    de__ed_gizmo_input(&f->ed, 1, &c, &e, x, y);
}
static void *audio_comp(shape_fx *f, de_entity e, const char *name) {
    return de_entity_get(f->engine.world, e, de_component_find(f->engine.world, name));
}

TEST_F(editor_shape_handles, audio_source_max_min_and_cone, shape_fx) {
    ASSERT_EQ(de_audio_register_components(f->engine.world), DE_OK);
    const de_entity e = spawn_at(f);
    DeAudioSource *s = de_entity_add(f->engine.world, e,
                                     de_component_find(f->engine.world, "DeAudioSource"));
    ASSERT_TRUE(s != NULL);
    s->min_distance = 1;
    s->max_distance = 2;
    s->cone_inner = 1;
    s->cone_outer = 2;
    use("audioSource", e);
    char topic[32];
    /* The handle sits on the max sphere to the camera's right, at (2, _, 0). */
    pointer_mod(f, "down", 520, 300, NULL);
    pointer_mod(f, "move", 580, 300, NULL);
    const DeAudioSource *now = audio_comp(f, e, "DeAudioSource");
    EXPECT_FLOAT_EQ(now->max_distance, 3.0f, 1e-3);
    EXPECT_FLOAT_EQ(now->min_distance, 1.0f, 1e-6);
    /* Shift: the same drag scales min_distance instead. */
    pointer_mod(f, "move", 580, 300, "shift");
    EXPECT_FLOAT_EQ(now->max_distance, 2.0f, 1e-6);
    EXPECT_FLOAT_EQ(now->min_distance, 1.5f, 1e-3);
    /* Shift can not take min past max. */
    pointer_mod(f, "move", 700, 300, "shift");
    EXPECT_FLOAT_EQ(now->min_distance, 2.0f, 1e-6);
    /* Alt: horizontal motion widens the outer cone, 0.005 rad per pixel. */
    pointer_mod(f, "move", 580, 300, "alt");
    EXPECT_FLOAT_EQ(now->min_distance, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(now->cone_outer, 2.3f, 1e-4);
    /* ...and never below the inner cone. */
    pointer_mod(f, "move", 0, 300, "alt");
    EXPECT_FLOAT_EQ(now->cone_outer, 1.0f, 1e-6);
    pointer_mod(f, "move", 580, 300, "alt");
    pointer_mod(f, "up", 580, 300, "alt");
    EXPECT_EQ(last_note(f, topic, sizeof topic), 1);
    EXPECT_STREQ(topic, "gizmo.dragEnd");
    EXPECT_FLOAT_EQ(now->cone_outer, 2.0f, 1e-6); /* the IDE applies the op */
}

TEST_F(editor_shape_handles, reverb_zone_extent_and_blend_with_shift, shape_fx) {
    ASSERT_EQ(de_audio_register_components(f->engine.world), DE_OK);
    const de_entity e = spawn_at(f);
    DeReverbZone *z = de_entity_add(f->engine.world, e,
                                    de_component_find(f->engine.world, "DeReverbZone"));
    ASSERT_TRUE(z != NULL);
    z->extent = (de_vec3){1, 1, 1};
    z->blend_distance = 2;
    use("reverbZone", e);
    char topic[32];
    /* The corner handle at (1, 1, 1): (1, _, 1) on screen. */
    pointer_mod(f, "down", 460, 240, NULL);
    pointer_mod(f, "move", 520, 180, NULL);
    const DeReverbZone *now = audio_comp(f, e, "DeReverbZone");
    EXPECT_FLOAT_EQ(now->extent.x, 2.0f, 1e-3);
    EXPECT_FLOAT_EQ(now->extent.y, 2.0f, 1e-3);
    EXPECT_FLOAT_EQ(now->extent.z, 2.0f, 1e-3);
    EXPECT_FLOAT_EQ(now->blend_distance, 2.0f, 1e-6);
    pointer_mod(f, "move", 520, 180, "shift");
    EXPECT_FLOAT_EQ(now->extent.x, 1.0f, 1e-6);
    EXPECT_FLOAT_EQ(now->blend_distance, 4.0f, 1e-3);
    pointer_mod(f, "up", 520, 180, "shift");
    EXPECT_EQ(last_note(f, topic, sizeof topic), 1);
    EXPECT_FLOAT_EQ(now->blend_distance, 2.0f, 1e-6);

    /* The tool grabs nothing on an entity without the component. */
    const de_entity bare = spawn_at(f);
    use("audioSource", bare);
    const u64 seq = f->ed.seq;
    pointer_mod(f, "down", 520, 300, NULL);
    pointer_mod(f, "move", 580, 300, NULL);
    pointer_mod(f, "up", 580, 300, NULL);
    EXPECT_EQ(f->ed.seq, seq);
}
#endif /* DE_HAS_AUDIO */

#endif
