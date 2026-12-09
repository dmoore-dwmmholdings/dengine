/* d3d12_heap_plan.h — pure heap size/alignment and placement rules of the D3D12 backend
 * (DENG-1362). No D3D12 types, so unit tests run it headless on any host.
 *
 * Why: a placed MSAA texture needs a heap created with the 4 MiB MSAA placement alignment, and
 * a heap created with that alignment must be a multiple of it. Dedicated heaps and oversized
 * block heaps (transient regions of the render graph) have the size of the request, rounded to
 * 64 KiB only. Without this plan they got alignment 0, and CreatePlacedResource refused the MSAA
 * depth target (render graph "forward.depth_msaa" at offset 3 x 4 MiB): a black frame.
 */
#ifndef DE_GPU_D3D12_HEAP_PLAN_H
#define DE_GPU_D3D12_HEAP_PLAN_H

#include <stdbool.h>
#include <stdint.h>

#define DE__D3D12_PLAN_MSAA_ALIGN ((uint64_t)4 << 20) /* D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT */
#define DE__D3D12_PLAN_DEFAULT_ALIGN ((uint64_t)64 << 10)

typedef struct de__d3d12_heap_plan {
    uint64_t size;      /* SizeInBytes of the D3D12_HEAP_DESC */
    uint64_t alignment; /* Alignment of the D3D12_HEAP_DESC; 0 is 64 KiB */
} de__d3d12_heap_plan;

/* The heap for `request` bytes. `holds_rt_ds`: a DEFAULT heap that may hold render targets and
 * depth buffers, the only textures that can be multisampled (tier 2 all-resources heaps and the
 * tier 1 RT/DS heaps). Those heaps always get MSAA alignment, and a size rounded up to it. */
static inline de__d3d12_heap_plan de__d3d12_plan_heap(uint64_t request, bool holds_rt_ds) {
    de__d3d12_heap_plan p;
    p.size = request;
    p.alignment = 0;
    if (holds_rt_ds) {
        p.size = (request + DE__D3D12_PLAN_MSAA_ALIGN - 1) & ~(DE__D3D12_PLAN_MSAA_ALIGN - 1);
        p.alignment = DE__D3D12_PLAN_MSAA_ALIGN;
    }
    return p;
}

/* Why a placement is impossible, or DE__D3D12_PLACE_OK. */
typedef enum de__d3d12_place_result {
    DE__D3D12_PLACE_OK = 0,
    DE__D3D12_PLACE_OFFSET_MISALIGNED, /* offset is not a multiple of the resource alignment */
    DE__D3D12_PLACE_PAST_HEAP,         /* offset + size ends past the heap */
    DE__D3D12_PLACE_HEAP_ALIGNMENT,    /* the heap's alignment is below the resource's */
    DE__D3D12_PLACE_BAD_ALIGNMENT,     /* resource alignment is not a power of two */
} de__d3d12_place_result;

static inline de__d3d12_place_result de__d3d12_plan_place(uint64_t heap_size,
                                                          uint64_t heap_alignment, uint64_t offset,
                                                          uint64_t size, uint64_t res_align) {
    if (!heap_alignment)
        heap_alignment = DE__D3D12_PLAN_DEFAULT_ALIGN;
    if (!res_align)
        res_align = DE__D3D12_PLAN_DEFAULT_ALIGN;
    if (res_align & (res_align - 1))
        return DE__D3D12_PLACE_BAD_ALIGNMENT;
    if (res_align > heap_alignment)
        return DE__D3D12_PLACE_HEAP_ALIGNMENT;
    if (offset & (res_align - 1))
        return DE__D3D12_PLACE_OFFSET_MISALIGNED;
    if (offset > heap_size || size > heap_size - offset)
        return DE__D3D12_PLACE_PAST_HEAP;
    return DE__D3D12_PLACE_OK;
}

static inline const char *de__d3d12_place_result_name(de__d3d12_place_result r) {
    switch (r) {
    case DE__D3D12_PLACE_OK: return "ok";
    case DE__D3D12_PLACE_OFFSET_MISALIGNED: return "the offset is not aligned to the resource";
    case DE__D3D12_PLACE_PAST_HEAP: return "the resource ends past the heap";
    case DE__D3D12_PLACE_HEAP_ALIGNMENT:
        return "the heap alignment is below the resource alignment (an MSAA texture needs a "
               "4 MiB aligned heap)";
    case DE__D3D12_PLACE_BAD_ALIGNMENT: return "the resource alignment is not a power of two";
    }
    return "unknown";
}

#endif
