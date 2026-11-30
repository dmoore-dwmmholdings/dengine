#ifndef DE_SHAPE_CACHE_BENCH_H
#define DE_SHAPE_CACHE_BENCH_H
#include "runtime_test_util.h"
#include "text/shape/shape_state.h"
/* DENG-910: shared timing body of the shape cache budget. The default test checks the loaded
 * budget (text_import); the strict budget is text_shape_cache_strict (label bench,
 * Release/Shipping only, idle host). The shaping result checks run in both. */
#define SHAPE_CACHE_STRICT_COLD_NS 300000u
#define SHAPE_CACHE_STRICT_HIT_NS 2000u
#define SHAPE_CACHE_LOADED_FACTOR 10u
static inline bool shape_cache_bench_run(runtime_fx *f, u64 *cold_ns, u64 *hit_ns) {
    de_arena *arena;
    if (de_arena_create(NULL, &arena) != DE_OK)
        return false;
    de_allocator a = de_arena_allocator(arena);
    char text[1001];
    for (u32 i = 0; i < 1000; ++i)
        text[i] = "A quick brown fox jumps over the lazy dog. "[i % 42];
    text[1000] = 0;
    de_text_style s = {.font = f->latin, .size_px = 48};
    de_shaped_run run;
    bool ok = true;
    u64 start = de_time_now_ns();
    ok = ok && de_text__shape(f->t, (de_str){text, 1000}, &s, DE_DIR_LTR, &a, &run) == DE_OK;
    *cold_ns = de_time_now_ns() - start;
    de_arena_reset(arena);
    ok = ok && de_text__shape(f->t, (de_str){text, 100}, &s, DE_DIR_LTR, &a, &run) == DE_OK;
    de_arena_reset(arena);
    start = de_time_now_ns();
    for (u32 i = 0; ok && i < 1000; ++i) {
        ok = de_text__shape(f->t, (de_str){text, 100}, &s, DE_DIR_LTR, &a, &run) == DE_OK;
        de_arena_reset(arena);
    }
    *hit_ns = (de_time_now_ns() - start) / 1000;
    printf("Shape1000 cold %.3fms cache100 hit %.3fus\n", (double)*cold_ns / 1e6,
           (double)*hit_ns / 1e3);
    de_arena_destroy(arena);
    return ok;
}
#endif
