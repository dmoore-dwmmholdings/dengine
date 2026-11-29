#pragma once
/* Shared by test_sprite_sort.c (loaded budget) and test_sprite_sort_strict.c (1 ms budget). */
#include <dengine/de_platform.h>
#include <stdio.h>
#include <stdlib.h>
#include "render/passes/forward/forward.h"
#include "render/sprite/sprite_sort.h"

#define SPRITE_SORT_BENCH_STRICT_BUDGET_MS 1.0
#define SPRITE_SORT_BENCH_LOADED_BUDGET_MS 5.0

/* Sorts 50k mixed items 20 times, checks the order, returns the average ms; negative on failure. */
static double sprite_sort_bench_run(void) {
    const u32 n = 50000;
    de__transparent_item *items = calloc(n, sizeof *items), *scratch = calloc(n, sizeof *scratch);
    if (items == NULL || scratch == NULL) { free(items); free(scratch); return -1.0; }
    u64 elapsed = 0;
    for (u32 trial = 0; trial < 20; ++trial) {
        for (u32 i = 0; i < n; ++i)
            items[i] = (de__transparent_item){.entity = n - i,
                                              .layer = (i16)((i * 71) % 11 - 5),
                                              .order = (i16)((i * 13) % 17 - 8),
                                              .depth = (f32)((i * 1709) % 100000) / 100};
        u64 t = de_time_now_ns();
        de__transparent_sort(items, n, scratch);
        elapsed += de_time_now_ns() - t;
        for (u32 i = 1; i < n; ++i)
            if (de__transparent_before(&items[i], &items[i - 1])) { free(items); free(scratch); return -1.0; }
    }
    double ms = (double)elapsed / 20e6;
    printf("50k mixed layer/order/depth sprites: %.4f ms average (20 trials)\n", ms);
    free(items);
    free(scratch);
    return ms;
}
