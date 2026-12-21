#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "de_test.h"
#if !defined(DE_SHIPPING)
#include "host/editor/editor_gizmo.h"
#include "host/editor/editor_internal.h"
#include "host/host_internal.h"
#include <dengine/de_ecs.h>
#include <dengine/de_math.h>
#include <dengine/de_platform.h>
#include <stdio.h>
#include <stdlib.h>

/* DENG-1414: editor scene membership is indexed (entity -> member). Membership results and the
 * saved scene text (bytes and entity order) must not change; the bench shows load and save time. */

void de__ed_session_shutdown(void);

#define BUF_CAP (24u << 20)

typedef struct mem_fx {
    de_engine engine;
    de__host host;
    de__editor ed;
    de_builtin_component_ids ids;
    unsigned char *arena;
    char note[32768];
    char *text; /* the last serialize result */
} mem_fx;

static void mem_fx_setup(mem_fx *f) {
    memset(f, 0, sizeof *f);
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    ASSERT_EQ(de_type_registry_create(NULL, &f->engine.types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.types = f->engine.types}, &f->engine.world), DE_OK);
    f->ids = de_builtin_components(f->engine.world);
    f->arena = (unsigned char *)malloc(BUF_CAP);
    f->text = (char *)malloc(BUF_CAP);
    ASSERT_TRUE(f->arena != NULL && f->text != NULL);
    f->ed.e = &f->engine;
    f->ed.h = &f->host;
    f->ed.mode = DE_EP_WORLD_MODE_EDIT;
    f->ed.arena = f->arena;
    f->ed.arena_cap = BUF_CAP;
    f->ed.note = f->note;
    f->ed.note_cap = sizeof f->note;
    de__ed_scene_register(&f->ed);
}
static void mem_fx_teardown(mem_fx *f) {
    for (u32 i = 0; i < f->ed.reset_count; ++i)
        f->ed.resets[i](&f->ed);
    de__ed_session_shutdown();
    de_world_destroy(f->engine.world);
    de_type_registry_destroy(f->engine.types);
    de_log_shutdown();
    free(f->arena);
    free(f->text);
}

typedef struct reply {
    mpack_tree_t tree;
    mpack_node_t root;
    char *buffer;
} reply;

static void call(mem_fx *f, de_ep_method method, const char *params, size_t size, reply *r) {
    const de_ep_request req = {.id = 1414,
                               .method = de_ep_cstr(de_ep_method_name(method)),
                               .params = (de_ep_raw){params, size}};
    de_ep_arena arena = {f->arena, BUF_CAP, 0};
    mpack_writer_t w;
    r->buffer = (char *)malloc(BUF_CAP);
    ASSERT_TRUE(r->buffer != NULL);
    mpack_writer_init(&w, r->buffer, BUF_CAP);
    ASSERT_TRUE(f->ed.handlers[method] != NULL);
    f->ed.handlers[method](&f->ed, &req, &arena, &w);
    const size_t used = mpack_writer_buffer_used(&w);
    ASSERT_EQ(mpack_writer_destroy(&w), mpack_ok);
    mpack_tree_init_data(&r->tree, r->buffer, used);
    mpack_tree_parse(&r->tree);
    ASSERT_EQ(mpack_tree_error(&r->tree), mpack_ok);
    r->root = mpack_tree_root(&r->tree);
}
static void done(reply *r) {
    EXPECT_EQ(mpack_tree_destroy(&r->tree), mpack_ok);
    free(r->buffer);
}

/* scene.serialize of scene 1 into f->text. */
static const char *serialize(mem_fx *f) {
    char p[32];
    mpack_writer_t w;
    mpack_writer_init(&w, p, sizeof p);
    const de_ep_scene_params q = {1};
    de_ep_write_scene_params(&w, &q);
    const size_t n = mpack_writer_buffer_used(&w);
    ASSERT_EQ(mpack_writer_destroy(&w), mpack_ok);
    reply r;
    call(f, DE_EP_METHOD_SCENE_SERIALIZE, p, n, &r);
    ASSERT_FALSE(mpack_node_map_contains_cstr(r.root, "error"));
    const mpack_node_t t = mpack_node_map_cstr(mpack_node_map_cstr(r.root, "result"), "text");
    const size_t len = mpack_node_strlen(t);
    ASSERT_TRUE(len < BUF_CAP);
    memcpy(f->text, mpack_node_str(t), len);
    f->text[len] = '\0';
    done(&r);
    return f->text;
}

/* scene.reloadFromText into scene 1; true if it was accepted. */
static bool reload(mem_fx *f, const char *text) {
    const size_t len = strlen(text);
    char *p = (char *)malloc(len + 64);
    ASSERT_TRUE(p != NULL);
    mpack_writer_t w;
    mpack_writer_init(&w, p, len + 64);
    const de_ep_scene_reload_params q = {1, de_ep_cstr(text)};
    de_ep_write_scene_reload_params(&w, &q);
    const size_t n = mpack_writer_buffer_used(&w);
    ASSERT_EQ(mpack_writer_destroy(&w), mpack_ok);
    reply r;
    call(f, DE_EP_METHOD_SCENE_RELOAD_FROM_TEXT, p, n, &r);
    const bool ok = !mpack_node_map_contains_cstr(r.root, "error");
    if (!ok) {
        const mpack_node_t e = mpack_node_map_cstr(r.root, "error");
        printf("reload error: %.200s\n", mpack_node_str(mpack_node_map_cstr(e, "message")));
    }
    done(&r);
    free(p);
    return ok;
}

static u64 g_rng;
static u32 rnd(void) {
    g_rng = g_rng * 6364136223846793005ull + 1442695040888963407ull;
    return (u32)(g_rng >> 33);
}

static u64 fnv(const char *s) {
    u64 h = 1469598103934665603ull;
    for (; *s; ++s)
        h = (h ^ (u8)*s) * 1099511628211ull;
    return h;
}

static de_entity spawn_at(mem_fx *f, u64 sid, f32 x) {
    const de_entity e = de_entity_spawn(f->engine.world);
    DeTransform *t = de_entity_add(f->engine.world, e, f->ids.transform);
    ASSERT_TRUE(t != NULL);
    t->position.x = x;
    ASSERT_TRUE(de__ed_scene_member_set(e.bits, 1, sid));
    return e;
}

/* A plain model of the membership table: the old linear behaviour. */
typedef struct model {
    u64 entity[4096], scene[4096], sid[4096];
    u32 n;
} model;
static int model_find(const model *m, u64 e) {
    for (u32 i = 0; i < m->n; ++i)
        if (m->entity[i] == e)
            return (int)i;
    return -1;
}

TEST_F(editor_scene_members, matches_a_linear_model_with_duplicates_and_removal, mem_fx) {
    model m;
    memset(&m, 0, sizeof m);
    g_rng = 1414;
    for (u32 step = 0; step < 20000; ++step) {
        const u64 e = 1 + rnd() % 900; /* few ids: many duplicate adds and drops */
        const u32 op = rnd() % 4;
        if (op <= 1) { /* add, or update when present */
            const u64 scene = 1 + rnd() % 2, sid = 1 + rnd() % 100000;
            ASSERT_TRUE(de__ed_scene_member_set(e, scene, sid));
            const int i = model_find(&m, e);
            if (i >= 0) {
                m.scene[i] = scene;
                m.sid[i] = sid;
            } else {
                m.entity[m.n] = e;
                m.scene[m.n] = scene;
                m.sid[m.n++] = sid;
            }
        } else if (op == 2) { /* drop: the last member takes the slot */
            de__ed_scene_member_drop(e);
            const int i = model_find(&m, e);
            if (i >= 0) {
                --m.n;
                m.entity[i] = m.entity[m.n];
                m.scene[i] = m.scene[m.n];
                m.sid[i] = m.sid[m.n];
            }
        }
        const u64 q = 1 + rnd() % 900;
        u64 scene = 0, sid = 0;
        const bool got = de__ed_scene_member(q, &scene, &sid);
        const int i = model_find(&m, q);
        ASSERT_EQ(got, i >= 0);
        if (got) {
            ASSERT_EQ(scene, m.scene[i]);
            ASSERT_EQ(sid, m.sid[i]);
        }
    }
    for (u64 e = 1; e <= 900; ++e) {
        u64 scene = 0, sid = 0;
        const int i = model_find(&m, e);
        ASSERT_EQ(de__ed_scene_member(e, &scene, &sid), i >= 0);
        if (i >= 0)
            ASSERT_EQ(sid, m.sid[i]);
    }
}

TEST_F(editor_scene_members, saved_text_is_in_scene_id_order_and_stable, mem_fx) {
    /* Spawn in a scrambled sid order, with a duplicate add and a despawned member. */
    enum { N = 400 };
    de_entity ents[N];
    g_rng = 7;
    for (u32 i = 0; i < N; ++i)
        ents[i] = spawn_at(f, 0x1000 + (u64)((i * 193u) % N), (f32)i);
    ASSERT_TRUE(de__ed_scene_member_set(ents[5].bits, 1, 0x1000 + (u64)((5 * 193u) % N)));
    de__ed_scene_member_drop(ents[7].bits);
    de_entity_despawn(f->engine.world, ents[9]); /* pruned by serialize */
    de_entity_despawn(f->engine.world, ents[11]);
    const char *t = serialize(f);
    /* Entity tables ascend by scene ID; the dropped member is saved too. */
    u64 prev = 0;
    u32 tables = 0;
    for (const char *p = t; (p = strstr(p, "[entity.0x")) != NULL; ++p) {
        if (p[26] != ']')
            continue; /* a component table */
        const u64 sid = strtoull(p + 10, NULL, 16);
        ASSERT_TRUE(sid >= prev);
        prev = sid;
        ++tables;
    }
    EXPECT_EQ(tables, (u32)N - 2);
    EXPECT_TRUE(strstr(t, "[entity.0x0000000000001000]") != NULL);
    u64 sid = 0, scene = 0;
    EXPECT_FALSE(de__ed_scene_member(ents[9].bits, &scene, &sid)); /* pruned */
    /* The dropped member is saved, and so joins the game scene again under a new scene ID. */
    EXPECT_TRUE(de__ed_scene_member(ents[7].bits, &scene, &sid));
    EXPECT_TRUE(de__ed_scene_member(ents[8].bits, &scene, &sid));
    /* A second save gives the same bytes. */
    const u64 h1 = fnv(t);
    EXPECT_EQ(fnv(serialize(f)), h1);
}

TEST_F(editor_scene_members, parents_are_saved_only_when_the_parent_is_saved, mem_fx) {
    enum { N = 200 };
    de_entity ents[N];
    for (u32 i = 0; i < N; ++i)
        ents[i] = spawn_at(f, 0x500 + (u64)((i * 71u) % N), (f32)i);
    for (u32 i = 1; i < N; ++i)
        if (i % 3 == 0)
            ASSERT_EQ(de_entity_set_parent(f->engine.world, ents[i], ents[i - 1]), DE_OK);
    de__ed_scene_member_drop(ents[2].bits); /* its sid is now its entity bits */
    const char *t = serialize(f);
    u32 parents = 0;
    for (const char *p = t; (p = strstr(p, "parent = ")) != NULL; ++p)
        ++parents;
    EXPECT_EQ(parents, (u32)(N - 1) / 3);
    EXPECT_TRUE(reload(f, t));
    char *again = (char *)malloc(strlen(t) + 1);
    ASSERT_TRUE(again != NULL);
    strcpy(again, t);
    EXPECT_STREQ(serialize(f), again);
    free(again);
}

/* The bench: save time of 20k entities, then load time. The scene text parser (tomlc17) holds at
 * most 16384 tables, so the load runs on 16000 entities. Run it with `ctest -L perf -V`. */
static void bench(mem_fx *f, u32 n, bool load) {
    for (u32 i = 0; i < n; ++i)
        (void)spawn_at(f, 0x100000 + (u64)(((u64)i * 7919u) % n), (f32)(i % 97));
    const u64 t0 = de_time_now_ns();
    const char *text = serialize(f);
    const u64 t1 = de_time_now_ns();
    const u64 hash = fnv(text);
    const size_t len = strlen(text);
    double load_ms = 0;
    if (load) {
        char *copy = (char *)malloc(len + 1);
        ASSERT_TRUE(copy != NULL);
        strcpy(copy, text);
        const u64 t2 = de_time_now_ns();
        ASSERT_TRUE(reload(f, copy));
        load_ms = (double)(de_time_now_ns() - t2) / 1e6;
        free(copy);
        EXPECT_EQ(fnv(serialize(f)), hash); /* the reload saves back to the same bytes */
        /* DENG-1442: the parse was O(n^2) in tomlc17's key lookup (518 ms release, about 1.9 s
         * debug before the table index). A generous bound, for load on the test machine. */
        EXPECT_TRUE(load_ms < 1000.0);
    }
    printf("DENG-1414 bench: %u entities, save %.1f ms, reloadFromText %.1f ms, text %zu bytes, "
           "fnv %016llx\n",
           n, (double)(t1 - t0) / 1e6, load_ms, len, (unsigned long long)hash);
}

TEST_F(editor_scene_members, bench_20k_save, mem_fx) {
    bench(f, 20000, false);
}

TEST_F(editor_scene_members, bench_16k_save_and_load, mem_fx) {
    bench(f, 16000, true);
}
#endif
