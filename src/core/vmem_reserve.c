/* vmem_reserve.c: reservation with halving fallback, shared by every arena that reserves address
 * space (arena.c, heap.c), and the address-space budget of capped hosts. See vmem.h. */
#include "core/vmem.h"

#include <dengine/de_memory.h>
#include <dengine/de_platform.h>

#include "platform/de_atomic.h"

#include <stdio.h>

static void *(*de__reserve_hook)(size_t size);
static void (*de__log_hook)(const char *line);

void de__vmem_set_reserve_hook(void *(*fn)(size_t size)) {
    de__reserve_hook = fn;
}

void de__vmem_set_log_hook(void (*fn)(const char *line)) {
    de__log_hook = fn;
}

static void de__vmem_log(const char *line) {
    if (de__log_hook)
        de__log_hook(line);
    else
        fprintf(stderr, "%s\n", line);
}

static void *de__reserve_once(size_t size) {
    return de__reserve_hook ? de__reserve_hook(size) : de__vmem_reserve(size);
}

void *de__vmem_reserve_fallback(const char *what, size_t want, size_t min_bytes, size_t *got) {
    const size_t gran = de__vmem_reserve_granularity();
    if (min_bytes > want)
        min_bytes = want;
    size_t size = want;
    void *p = de__reserve_once(size);
    while (p == NULL && size > min_bytes) {
        size = (size / 2 + (gran - 1)) & ~(gran - 1);
        if (size < min_bytes)
            size = min_bytes;
        p = de__reserve_once(size);
    }
    if (p == NULL) {
        *got = 0;
        return NULL;
    }
    *got = size;
    if (size != want) {
        char line[160];
        snprintf(line, sizeof line, "dengine: %s reservation of %zu MiB failed; using %zu MiB",
                 what ? what : "arena", want >> 20, size >> 20);
        de__vmem_log(line);
    }
    return p;
}

/* ---- Budget ---------------------------------------------------------------------------------- */

#define DE__BUDGET_MIB ((size_t)1 << 20)

static size_t de__clamp(size_t v, size_t lo, size_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void de__vm_budget_split(size_t total, u32 frames, u32 threads, de__vm_budget *out) {
    if (frames == 0)
        frames = 1;
    if (threads == 0)
        threads = 1;
    const size_t slots = (size_t)threads * 2;
    size_t scratch = total / 4 / slots;
    size_t pow2 = 1;
    while (pow2 <= scratch / 2)
        pow2 *= 2;
    scratch = de__clamp(scratch ? pow2 : 0, 8 * DE__BUDGET_MIB, 64 * DE__BUDGET_MIB);
    size_t frame = (total / 8 * 3 / frames) & ~(DE__BUDGET_MIB - 1);
    frame = de__clamp(frame, 64 * DE__BUDGET_MIB, 1024 * DE__BUDGET_MIB);
    const size_t used = frame * frames + scratch * slots;
    size_t heap = used < total ? (total - used) & ~(DE__BUDGET_MIB - 1) : 0;
    if (heap < 256 * DE__BUDGET_MIB)
        heap = 256 * DE__BUDGET_MIB;
    out->heap = heap;
    out->frame_arena = frame;
    out->scratch = scratch;
    out->threads = threads;
}

de__vm_budget de__vm_budget_get(void) {
    de__vm_budget b = {0};
#if DE__VMEM_ADDRESS_CAPPED
    /* Cheap and the same on every call, so it is recomputed rather than cached; only the log is
     * once per process. */
    static de_atomic_u32 logged;
    const u32 cores = de_cpu_logical_cores();
    de__vm_budget_split((size_t)DE_VM_BUDGET_MIB * DE__BUDGET_MIB, DE_FRAME_ARENA_DEFAULT_COUNT,
                        cores + cores / 4 + 4, &b);
    u32 expected = 0;
    if (de_atomic_cas_u32(&logged, &expected, 1, DE_ATOMIC_ACQ_REL, DE_ATOMIC_RELAXED)) {
        char line[200];
        snprintf(line, sizeof line,
                 "dengine: VM budget %d MiB: heap %zu MiB, %d frame arenas x %zu MiB, %u threads "
                 "x 2 scratch x %zu MiB (logged once per process)",
                 DE_VM_BUDGET_MIB, b.heap >> 20, DE_FRAME_ARENA_DEFAULT_COUNT,
                 b.frame_arena >> 20, b.threads, b.scratch >> 20);
        de__vmem_log(line);
    }
#endif
    return b;
}
