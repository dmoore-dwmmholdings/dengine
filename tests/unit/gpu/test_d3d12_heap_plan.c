/* test_d3d12_heap_plan.c — the D3D12 heap size/alignment and placement rules, headless
 * (src/gpu/d3d12/d3d12_heap_plan.h, DENG-1362). CTest names: gpu.d3d12_heap_plan.<test>. */
#include "de_test.h"

#include "gpu/d3d12/d3d12_heap_plan.h"

#define KIB ((uint64_t)1 << 10)
#define MIB ((uint64_t)1 << 20)

/* A render-graph region of an odd size (not a multiple of 4 MiB) that holds MSAA depth. */
TEST(d3d12_heap_plan, rt_ds_heap_rounds_to_msaa_alignment) {
    const uint64_t sizes[] = {64 * KIB, 12 * MIB + 64 * KIB, 70 * MIB + 192 * KIB, 4 * MIB, 300 * MIB + 64 * KIB};
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        de__d3d12_heap_plan p = de__d3d12_plan_heap(sizes[i], true);
        EXPECT_EQ(p.alignment, 4 * MIB);
        EXPECT_EQ(p.size % (4 * MIB), 0u);
        EXPECT_TRUE(p.size >= sizes[i]);
        EXPECT_TRUE(p.size - sizes[i] < 4 * MIB);
    }
}

TEST(d3d12_heap_plan, buffer_and_non_rt_heaps_stay_small_aligned) {
    de__d3d12_heap_plan p = de__d3d12_plan_heap(70 * MIB + 64 * KIB, false);
    EXPECT_EQ(p.alignment, 0u);
    EXPECT_EQ(p.size, 70 * MIB + 64 * KIB);
}

/* The reported case: MSAA depth at 3 x 4 MiB in an odd-sized dedicated transient heap. */
TEST(d3d12_heap_plan, msaa_depth_at_12582912_places) {
    const uint64_t region = 12582912 + 33 * MIB + 64 * KIB;
    de__d3d12_heap_plan p = de__d3d12_plan_heap(region, true);
    EXPECT_EQ(de__d3d12_plan_place(p.size, p.alignment, 12582912, 33 * MIB + 64 * KIB, 4 * MIB),
              DE__D3D12_PLACE_OK);
    /* The old plan (no MSAA alignment on an odd size) is refused with the reason. */
    EXPECT_EQ(de__d3d12_plan_place(region, 0, 12582912, 33 * MIB, 4 * MIB),
              DE__D3D12_PLACE_HEAP_ALIGNMENT);
}

TEST(d3d12_heap_plan, mixed_msaa_and_plain_transients) {
    de__d3d12_heap_plan p = de__d3d12_plan_heap(40 * MIB + 128 * KIB, true);
    /* non-MSAA color target (64 KiB aligned) at a 64 KiB offset, MSAA depth at 4 MiB, a
     * non-MSAA texture right after it. */
    EXPECT_EQ(de__d3d12_plan_place(p.size, p.alignment, 64 * KIB, 8 * MIB, 64 * KIB), DE__D3D12_PLACE_OK);
    EXPECT_EQ(de__d3d12_plan_place(p.size, p.alignment, 4 * MIB, 16 * MIB, 4 * MIB), DE__D3D12_PLACE_OK);
    EXPECT_EQ(de__d3d12_plan_place(p.size, p.alignment, 20 * MIB + 64 * KIB, MIB, 64 * KIB), DE__D3D12_PLACE_OK);
    /* MSAA at a 64 KiB offset is misaligned. */
    EXPECT_EQ(de__d3d12_plan_place(p.size, p.alignment, 64 * KIB, MIB, 4 * MIB),
              DE__D3D12_PLACE_OFFSET_MISALIGNED);
}

TEST(d3d12_heap_plan, impossible_placements_are_named) {
    EXPECT_EQ(de__d3d12_plan_place(8 * MIB, 4 * MIB, 4 * MIB, 8 * MIB, 4 * MIB), DE__D3D12_PLACE_PAST_HEAP);
    EXPECT_EQ(de__d3d12_plan_place(8 * MIB, 4 * MIB, 16 * MIB, 0, 4 * MIB), DE__D3D12_PLACE_PAST_HEAP);
    EXPECT_EQ(de__d3d12_plan_place(8 * MIB, 4 * MIB, 0, MIB, 3 * MIB), DE__D3D12_PLACE_BAD_ALIGNMENT);
    EXPECT_EQ(de__d3d12_plan_place(8 * MIB, 0, 0, MIB, 64 * KIB), DE__D3D12_PLACE_OK);
    EXPECT_TRUE(de__d3d12_place_result_name(DE__D3D12_PLACE_HEAP_ALIGNMENT)[0] != 0);
}

/* DENG-1362 round 2: offset == alignment, offset == k * alignment, truly misaligned. */
TEST(d3d12_heap_plan, aligned_offsets_are_accepted) {
    EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, 4 * MIB, MIB, 4 * MIB), DE__D3D12_PLACE_OK);
    for (uint64_t k = 0; k < 15; ++k)
        EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, k * 4 * MIB, MIB, 4 * MIB), DE__D3D12_PLACE_OK);
    EXPECT_EQ(de__d3d12_plan_place(8 * MIB, 64 * KIB, 64 * KIB, KIB, 64 * KIB), DE__D3D12_PLACE_OK);
    EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, 4 * MIB, MIB, 0), DE__D3D12_PLACE_OK);
}

TEST(d3d12_heap_plan, misaligned_offsets_fail_loudly) {
    EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, 4 * MIB + 64 * KIB, MIB, 4 * MIB),
              DE__D3D12_PLACE_OFFSET_MISALIGNED);
    EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, 2 * MIB, MIB, 4 * MIB), DE__D3D12_PLACE_OFFSET_MISALIGNED);
    EXPECT_EQ(de__d3d12_plan_place(64 * MIB, 4 * MIB, 1, MIB, 64 * KIB), DE__D3D12_PLACE_OFFSET_MISALIGNED);
}
