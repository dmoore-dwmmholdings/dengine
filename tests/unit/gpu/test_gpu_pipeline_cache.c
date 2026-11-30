/* test_gpu_pipeline_cache.c — the pipeline-cache save trigger on the null backend (DENG-920). On
 * iOS the host saves the Metal binary archive when the app goes to the background or terminates,
 * and the renderer queues a background save after it creates its pipelines. The null backend
 * keeps a dirty flag and counts its "writes", so the trigger and its idempotence are checked
 * headless: a save writes only after new pipelines, a repeat save is clean, and every request is
 * counted in the pipeline stats. */
#include "de_test.h"

#include <dengine/de_gpu.h>
#include <dengine/de_platform.h>

#include "gpu/gpu_backend.h"

static const char k_code[4] = {1, 2, 3, 4};
static const de_gpu_shader_blob k_blob = {k_code, sizeof k_code, "main"};

typedef struct cache_fx {
    de_gpu_device *d;
} cache_fx;

static void cache_fx_setup(cache_fx *f) {
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &f->d), DE_OK);
}
static void cache_fx_teardown(cache_fx *f) {
    de_gpu_device_destroy(f->d);
}

static de_gpu_pipeline make_pipeline(de_gpu_device *d) {
    return de_gpu_pipeline_create(
        d, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE, .cs = k_blob, .name = "cache"});
}

static u64 save_count(de_gpu_device *d) {
    de__gpu_pipeline_stats st;
    de__gpu_pipeline_stats_get(d, &st);
    return st.cache_saves;
}

TEST(gpu, pipeline_cache_save_null_device) {
    EXPECT_EQ(de__gpu_pipeline_cache_save(NULL, false), DE__GPU_CACHE_NONE);
    EXPECT_EQ(de__gpu_pipeline_cache_save(NULL, true), DE__GPU_CACHE_NONE);
    EXPECT_EQ(de__gpu_null_cache_writes(NULL), 0u);
}

/* Before any pipeline there is nothing to write; after one there is, exactly once. */
TEST_F(gpu, pipeline_cache_save_idempotent, cache_fx) {
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_CLEAN);
    EXPECT_EQ(de__gpu_null_cache_writes(f->d), 0u);
    for (u32 i = 0; i < 3; ++i)
        EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_SAVED);
    EXPECT_EQ(de__gpu_null_cache_writes(f->d), 1u);
    /* Background, then terminate: the second and third saves have nothing new. */
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_CLEAN);
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_CLEAN);
    EXPECT_EQ(de__gpu_null_cache_writes(f->d), 1u);
    /* A new pipeline makes the cache dirty again. */
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_SAVED);
    EXPECT_EQ(de__gpu_null_cache_writes(f->d), 2u);
    EXPECT_EQ(save_count(f->d), 5u);
}

/* A background request is queued (the null backend does it at once) and writes only once. */
TEST_F(gpu, pipeline_cache_save_background, cache_fx) {
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, true), DE__GPU_CACHE_QUEUED);
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, true), DE__GPU_CACHE_QUEUED);
    EXPECT_EQ(de__gpu_null_cache_writes(f->d), 1u);
    EXPECT_EQ(de__gpu_pipeline_cache_save(f->d, false), DE__GPU_CACHE_CLEAN);
    EXPECT_EQ(save_count(f->d), 3u);
}

/* DENG-1001: de_gpu_device_destroy saves the cache before it destroys the pipelines, so the
 * backend's device_destroy finds nothing dirty (Metal serialized the archive after the objects
 * were gone and crashed on the iOS 26.5 simulator). */
TEST(gpu, pipeline_cache_saved_before_teardown) {
    de_gpu_device *d = NULL;
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &d), DE_OK);
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(d)));
    de_gpu_device_destroy(d);
    EXPECT_EQ(de__gpu_null_last_destroy_dirty(), 0u);
    /* A device with no pipelines is clean too. */
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &d), DE_OK);
    de_gpu_device_destroy(d);
    EXPECT_EQ(de__gpu_null_last_destroy_dirty(), 0u);
}
