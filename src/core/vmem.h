/*
 * vmem.h: virtual memory shim (internal to core; include as "core/vmem.h").
 *
 * Reserve address space, commit and decommit pages inside it, release it. POSIX uses
 * mmap(PROT_NONE) + mprotect (vmem_posix.c); Windows uses VirtualAlloc/VirtualFree
 * (vmem_win32.c). Both files are always in the source list and compile to nothing on the other
 * platform.
 *
 * Addresses and sizes passed to commit/decommit/release must be multiples of
 * de__vmem_page_size() and lie inside one reservation. Freshly committed memory reads as zero,
 * also after a decommit + commit of the same range.
 */
#ifndef DE_CORE_VMEM_H
#define DE_CORE_VMEM_H

#include <dengine/de_base.h>

/** OS page size: the commit granularity. A power of two. */
size_t de__vmem_page_size(void);

/** Granularity of reservation addresses and sizes (64 KiB on Windows, the page size elsewhere). */
size_t de__vmem_reserve_granularity(void);

/** Reserves `size` bytes of inaccessible address space. NULL on failure. No error context. */
void *de__vmem_reserve(size_t size);

/** Makes [p, p + size) readable and writable. false on failure. No error context. */
bool de__vmem_commit(void *p, size_t size);

/** Gives the pages of [p, p + size) back to the OS and makes them inaccessible again. */
void de__vmem_decommit(void *p, size_t size);

/** Releases a whole reservation made by de__vmem_reserve(size). */
void de__vmem_release(void *p, size_t size);

/* ---- Reservation with fallback (vmem_reserve.c) ---- */

/* iOS caps the virtual address space of a process unless the app has the extended-virtual-
 * addressing entitlement, so the large default reservations of desktop hosts fail there. */
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#define DE__VMEM_ADDRESS_CAPPED 1
#endif
#endif
#ifndef DE__VMEM_ADDRESS_CAPPED
#define DE__VMEM_ADDRESS_CAPPED 0
#endif

/**
 * Reserves `want` bytes. If the OS refuses, the size is halved (rounded up to
 * de__vmem_reserve_granularity()) until a reservation succeeds or `min_bytes` has been tried.
 * `*got` is the size reserved; release with de__vmem_release(p, *got). Returns NULL, and sets
 * `*got` to 0, when even `min_bytes` fails. `min_bytes` above `want` means `want`.
 * When the size is smaller than `want`, logs "<what> reservation of N MiB failed; using M MiB"
 * (`what` may be NULL). The single place that implements this for every reserving arena.
 */
void *de__vmem_reserve_fallback(const char *what, size_t want, size_t min_bytes, size_t *got);

/** Test hooks. A reserve hook replaces de__vmem_reserve inside de__vmem_reserve_fallback, a log
 * hook receives the fallback message instead of stderr. NULL restores the default. */
void de__vmem_set_reserve_hook(void *(*fn)(size_t size));
void de__vmem_set_log_hook(void (*fn)(const char *line));

/* ---- Address-space budget (vmem_reserve.c, DENG-921) ----
 *
 * On an address-capped host the heap, the frame arenas and every thread's scratch arenas share
 * one total, DE_VM_BUDGET_MIB, so their sum stays well under the OS cap (the rest of the cap is
 * left to the renderer, other arenas, large heap blocks and system libraries). Desktop hosts do
 * not use a budget: their defaults are unchanged. */

#ifndef DE_VM_BUDGET_MIB
#define DE_VM_BUDGET_MIB 3072
#endif

/** Per-item reservation sizes in bytes. 0 means "use the module's own default". */
typedef struct de__vm_budget {
    size_t heap;        /* the default heap's reservation */
    size_t frame_arena; /* each frame arena */
    size_t scratch;     /* each thread scratch arena (two per thread) */
    u32 threads;        /* threads the scratch share was split over */
} de__vm_budget;

/**
 * Splits `total` bytes (pure; no logging):
 * - scratch: a quarter of `total` over `threads` x 2 arenas, rounded down to a power of two,
 *   clamped to [8 MiB, 64 MiB];
 * - frame_arena: three eighths of `total` over `frames` arenas, rounded down to 1 MiB, clamped to
 *   [64 MiB, 1 GiB];
 * - heap: what is left, at least 256 MiB (so the sum can exceed a very small `total`).
 * `frames` and `threads` of 0 count as 1.
 */
void de__vm_budget_split(size_t total, u32 frames, u32 threads, de__vm_budget *out);

/**
 * The process budget. On an address-capped host: de__vm_budget_split(DE_VM_BUDGET_MIB MiB,
 * DE_FRAME_ARENA_DEFAULT_COUNT, cores + cores / 4 + 4), which covers the frame workers, the main
 * thread, the background workers and a few host threads; the sizes are logged once per process.
 * Elsewhere every field is 0. Safe to call from any thread.
 */
de__vm_budget de__vm_budget_get(void);

#endif /* DE_CORE_VMEM_H */
