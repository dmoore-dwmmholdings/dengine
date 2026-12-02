#include "de_test.h"
#include "host/editor/editor_internal.h"
#include "host/host_internal.h"
#include "asset/slots_internal.h"
#include "cook/importers/model/model_import.h"
#include "render/formats/de_cooked_mesh.h"
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <stdio.h>

/* DENG-1242 (DIDE-R159): asset.list with the optional `platform` reports AssetInfo.cookedSize for
 * that platform; an unknown platform is invalid_params; assets.cookedSizePlatform is advertised.
 * Real model cook (as in test_editor_asset_dependencies.c): `hero` is loaded, `idle` is not. */
static de_result bytes_load(de_asset_load_ctx *ctx) {
    u64 size = 0;
    const void *data = de_asset_load_ctx_data(ctx, &size);
    if (de_asset_load_ctx_user(ctx)) {
        de_cooked_mesh_view mesh;
        if (!de_cooked_mesh_parse(data, size, &mesh, NULL))
            return DE_ERR_PARSE;
        for (u32 i = 0; i < mesh.submesh_count; ++i) {
            de_asset_id material = {de_cooked_mesh_submesh(&mesh, i).material_id};
            if (material.hash)
                DE_TRY(de_asset_load_ctx_add_dependency(ctx, material));
        }
    }
    void *copy = DE_ALLOC(de_heap_allocator(), (size_t)size + sizeof(u64), 16, DE_MEM_ASSET);
    if (!copy)
        return DE_ERR_OUT_OF_MEMORY;
    *(u64 *)copy = size;
    memcpy((u8 *)copy + sizeof(u64), data, (size_t)size);
    de_asset_load_ctx_set_object(ctx, copy, size + sizeof(u64));
    return DE_OK;
}
static void bytes_unload(void *object, void *user) {
    (void)user;
    DE_FREE(de_heap_allocator(), object, (size_t)*(u64 *)object + sizeof(u64));
}
typedef struct list_fx {
    de_engine engine;
    de__host host;
    de__editor editor;
    de_load_handle load;
    u64 arena[65536]; /* asset.list sizes a 2000-entry page; 8-byte aligned like production */
} list_fx;
static void list_fx_setup(list_fx *f) {
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    ASSERT_EQ(de_fs_mount("lpdata", DE_EDITOR_LP_DATA, DE_MOUNT_READ_ONLY, 0), DE_OK);
    ASSERT_EQ(de_fs_mount("lptmp", DE_EDITOR_LP_TMP, DE_MOUNT_WRITABLE, 0), DE_OK);
    void *source = NULL;
    u64 size = 0;
    ASSERT_EQ(
        de_file_read_all("lpdata:/output_selection.glb", de_heap_allocator(), &source, &size),
        DE_OK);
    ASSERT_EQ(de_file_write_all_atomic("lptmp:/model.glb", source, size), DE_OK);
    DE_FREE(de_heap_allocator(), source, (size_t)size);
    const char *manifest = "[project]\nasset_root=\".\"\nversion=1\n[assets]\nhero={type=\"model\","
                           "source=\"model.glb\"}\nidle={type=\"model\",source=\"model.glb\"}\n";
    ASSERT_EQ(de_file_write_all_atomic("lptmp:/assets.toml", manifest, strlen(manifest)), DE_OK);
    ASSERT_EQ(de_asset_system_create(&(de_asset_system_desc){.cache_dir = "lptmp:/cache",
                                                             .no_builtin_types = true,
                                                             .staging_ring_bytes = 1048576},
                                     &f->engine.assets),
              DE_OK);
    const char *types[] = {"model", "mesh", "material", "skeleton", "anim_clip", "prefab"};
    for (u32 i = 0; i < 6; ++i) {
        de_asset_type_desc type = {.name = types[i], .load = bytes_load, .unload = bytes_unload};
        if (!i) {
            type.import = de_model_import;
            type.importer_version = DE_MODEL_IMPORTER_VERSION;
        }
        if (i == 1)
            type.user = f; /* Mesh loader derives dependencies from the actual cooked bytes. */
        ASSERT_TRUE(DE_HANDLE_VALID(de_asset_type_register(f->engine.assets, &type)));
    }
    ASSERT_EQ(de_asset_manifest_load(f->engine.assets, "lptmp:/assets.toml"), DE_OK);
    f->load = de_asset_load(f->engine.assets, de_asset_id_from("hero"), 0);
    de_load_state state = de_asset_wait(f->engine.assets, f->load, 10000000000ULL);
    if (state != DE_LOAD_READY) {
        de_load_info info;
        de_asset_status(f->engine.assets, f->load, &info);
        fprintf(stderr, "model load: %s\n", info.first_error_msg);
    }
    ASSERT_EQ(state, DE_LOAD_READY);
    f->editor.e = &f->engine;
    f->editor.h = &f->host;
    de__ed_assets_register(&f->editor);
}
static void list_fx_teardown(list_fx *f) {
    de_asset_release(f->engine.assets, f->load);
    de_asset_system_destroy(f->engine.assets);
    de_log_shutdown();
}
/* asset.list {filter: "", platform?}: the response root, valid until the next call. */
static mpack_node_t list_call(list_fx *f, const char *platform, char *response, size_t cap,
                              mpack_tree_t *tree) {
    char params[256];
    mpack_writer_t writer;
    mpack_writer_init(&writer, params, sizeof params);
    mpack_start_map(&writer, platform ? 2 : 1);
    mpack_write_cstr(&writer, "filter");
    mpack_write_cstr(&writer, "");
    if (platform) {
        mpack_write_cstr(&writer, "platform");
        mpack_write_cstr(&writer, platform);
    }
    mpack_finish_map(&writer);
    const size_t params_size = mpack_writer_buffer_used(&writer);
    EXPECT_EQ(mpack_writer_destroy(&writer), mpack_ok);
    de_ep_request request = {.id = 5, .params = {params, params_size}};
    de_ep_arena arena = {(u8 *)f->arena, sizeof f->arena, 0};
    mpack_writer_init(&writer, response, cap);
    f->editor.handlers[DE_EP_METHOD_ASSET_LIST](&f->editor, &request, &arena, &writer);
    const size_t size = mpack_writer_buffer_used(&writer);
    EXPECT_EQ(mpack_writer_destroy(&writer), mpack_ok);
    mpack_tree_init_data(tree, response, size);
    mpack_tree_parse(tree);
    return mpack_tree_root(tree);
}

/* The cookedSize of asset `id`, or 0 with *present false when the key is absent. */
static u64 cooked_size_of(mpack_node_t root, const char *id, bool *present) {
    mpack_node_t assets = mpack_node_map_cstr(mpack_node_map_cstr(root, "result"), "assets");
    for (size_t i = 0; i < mpack_node_array_length(assets); ++i) {
        mpack_node_t a = mpack_node_array_at(assets, i);
        char got[64] = {0};
        mpack_node_copy_cstr(mpack_node_map_cstr(a, "id"), got, sizeof got);
        if (strcmp(got, id) != 0)
            continue;
        *present = mpack_node_map_contains_cstr(a, "cookedSize");
        return *present ? mpack_node_u64(mpack_node_map_cstr(a, "cookedSize")) : 0;
    }
    EXPECT_TRUE(false && "asset missing from asset.list");
    *present = false;
    return 0;
}

TEST_F(editor_asset_list_platform, advertises_the_capability, list_fx) {
    bool found = false;
    for (u32 i = 0; i < f->editor.cap_count; ++i)
        found = found || strcmp(f->editor.caps[i], "assets.cookedSizePlatform") == 0;
    EXPECT_TRUE(found);
}

/* DENG-1251: the engine offers per-slot texture channel keys in `.mat.toml` (DIDE-435). */
TEST_F(editor_asset_list_platform, advertises_material_texture_channels, list_fx) {
    bool found = false;
    for (u32 i = 0; i < f->editor.cap_count; ++i)
        found = found || strcmp(f->editor.caps[i], "assets.materialTextureChannels") == 0;
    EXPECT_TRUE(found);
}

TEST_F(editor_asset_list_platform, platform_reports_cooked_bytes_of_loaded_assets, list_fx) {
    char response[8192];
    mpack_tree_t tree;
    bool present = false;
    mpack_node_t root = list_call(f, NULL, response, sizeof response, &tree);
    ASSERT_FALSE(mpack_node_map_contains_cstr(root, "error"));
    const u64 session = cooked_size_of(root, "hero", &present);
    EXPECT_TRUE(present);
    EXPECT_GT(session, 0u);
    EXPECT_EQ(mpack_tree_destroy(&tree), mpack_ok);
    static const char *const k_platforms[] = {"macos", "windows", "ios"};
    for (u32 i = 0; i < 3; ++i) {
        root = list_call(f, k_platforms[i], response, sizeof response, &tree);
        ASSERT_FALSE(mpack_node_map_contains_cstr(root, "error"));
        /* No importer varies its output by platform yet, so the estimate is the cooked bytes. */
        EXPECT_EQ(cooked_size_of(root, "hero", &present), session);
        EXPECT_TRUE(present);
        EXPECT_EQ(mpack_tree_destroy(&tree), mpack_ok);
    }
}

TEST_F(editor_asset_list_platform, platform_omits_the_size_it_cannot_estimate, list_fx) {
    char response[8192];
    mpack_tree_t tree;
    bool present = true;
    mpack_node_t root = list_call(f, "ios", response, sizeof response, &tree);
    ASSERT_FALSE(mpack_node_map_contains_cstr(root, "error"));
    (void)cooked_size_of(root, "idle", &present); /* never loaded: nothing cooked to size */
    EXPECT_FALSE(present);
    EXPECT_EQ(mpack_tree_destroy(&tree), mpack_ok);
}

TEST_F(editor_asset_list_platform, unknown_platform_is_invalid_params, list_fx) {
    static const char *const k_bad[] = {"linux", "MacOS", "", "ios "};
    for (u32 i = 0; i < 4; ++i) {
        char response[1024];
        mpack_tree_t tree;
        mpack_node_t root = list_call(f, k_bad[i], response, sizeof response, &tree);
        ASSERT_TRUE(mpack_node_map_contains_cstr(root, "error"));
        EXPECT_EQ(mpack_node_i64(mpack_node_map_cstr(mpack_node_map_cstr(root, "error"), "code")),
                  (i64)DE_EP_ERR_INVALID_PARAMS);
        EXPECT_EQ(mpack_tree_destroy(&tree), mpack_ok);
    }
}
