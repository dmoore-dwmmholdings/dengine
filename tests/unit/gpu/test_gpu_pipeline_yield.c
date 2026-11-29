/* test_gpu_pipeline_yield.c — pipeline-creation counters and the owner-thread yield on the null
 * backend (DENG-919). On iOS the Metal backend turns the UIKit run loop through this yield while
 * de_renderer_create compiles its pipelines on the main thread; here a counting yield stands in
 * for it, so the rule (when it runs, on which thread, how it is counted) is checked headless. */
#include "de_test.h"

#include <dengine/de_gpu.h>
#include <dengine/de_platform.h>

#include "gpu/gpu_backend.h"

static const char k_code[4] = {1, 2, 3, 4};
static const de_gpu_shader_blob k_blob = {k_code, sizeof k_code, "main"};

typedef struct yield_fx {
    de_gpu_device *d;
    u32 yields;
} yield_fx;

static void yield_fx_setup(yield_fx *f) {
    f->yields = 0;
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &f->d), DE_OK);
}
static void yield_fx_teardown(yield_fx *f) {
    de_gpu_device_destroy(f->d);
}

static void count_yield(void *user) {
    ++*(u32 *)user;
}

static de_gpu_pipeline make_pipeline(de_gpu_device *d) {
    return de_gpu_pipeline_create(
        d, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE, .cs = k_blob, .name = "yield"});
}

/* Without a yield (every desktop backend), creation only counts and times. */
TEST_F(gpu, pipeline_stats_count_without_yield, yield_fx) {
    for (u32 i = 0; i < 5; ++i)
        EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    /* A failed creation is timed but not counted as created. */
    EXPECT_FALSE(DE_HANDLE_VALID(
        de_gpu_pipeline_create(f->d, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE})));
    de_error_clear();
    de__gpu_pipeline_stats st;
    de__gpu_pipeline_stats_get(f->d, &st);
    EXPECT_EQ(st.created, 5u);
    EXPECT_EQ(st.owner, 5u);
    EXPECT_EQ(st.yields, 0u);
    EXPECT_EQ(f->yields, 0u);
}

/* A zero budget yields after every creation on the owner thread, failures included. */
TEST_F(gpu, pipeline_yield_each_creation, yield_fx) {
    de__gpu_set_owner_yield(f->d, count_yield, &f->yields, 0);
    for (u32 i = 0; i < 4; ++i)
        EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_FALSE(DE_HANDLE_VALID(
        de_gpu_pipeline_create(f->d, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE})));
    de_error_clear();
    de__gpu_pipeline_stats st;
    de__gpu_pipeline_stats_get(f->d, &st);
    EXPECT_EQ(f->yields, 5u);
    EXPECT_EQ(st.yields, 5u);
    EXPECT_EQ(st.created, 4u);
}

/* A long budget does not yield for quick creations: the run loop is not turned per pipeline. */
TEST_F(gpu, pipeline_yield_waits_for_budget, yield_fx) {
    de__gpu_set_owner_yield(f->d, count_yield, &f->yields, 3600ull * 1000000000ull);
    for (u32 i = 0; i < 20; ++i)
        EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(f->yields, 0u);
    /* Once the budget has passed (here: after a 2 ms sleep with a 1 ms budget) it yields. */
    de__gpu_set_owner_yield(f->d, count_yield, &f->yields, 1000000ull);
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d))); /* starts the clock */
    const u32 before = f->yields;
    de_sleep_ns(2000000ull);
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(f->yields, before + 1u);
    /* NULL turns it off again. */
    de__gpu_set_owner_yield(f->d, NULL, NULL, 0);
    EXPECT_TRUE(DE_HANDLE_VALID(make_pipeline(f->d)));
    EXPECT_EQ(f->yields, before + 1u);
}

typedef struct worker_arg {
    de_gpu_device *d;
    u32 made;
} worker_arg;

static i32 worker_make(void *user) {
    worker_arg *w = (worker_arg *)user;
    for (u32 i = 0; i < 3; ++i)
        if (DE_HANDLE_VALID(make_pipeline(w->d)))
            ++w->made;
    return 0;
}

/* Another thread (the render thread's lazy pipelines) counts as created, never yields and adds
 * no owner-thread time. */
TEST_F(gpu, pipeline_yield_owner_thread_only, yield_fx) {
    de__gpu_set_owner_yield(f->d, count_yield, &f->yields, 0);
    worker_arg w = {.d = f->d};
    de_thread *t = NULL;
    ASSERT_EQ(de_thread_create(worker_make, &w, "pipeline worker", DE_THREAD_NORMAL, 0, &t),
              DE_OK);
    EXPECT_EQ(de_thread_join(t), 0);
    EXPECT_EQ(w.made, 3u);
    de__gpu_pipeline_stats st;
    de__gpu_pipeline_stats_get(f->d, &st);
    EXPECT_EQ(st.created, 3u);
    EXPECT_EQ(st.owner, 0u);
    EXPECT_EQ(st.owner_ns, 0u);
    EXPECT_EQ(st.yields, 0u);
    EXPECT_EQ(f->yields, 0u);
}
