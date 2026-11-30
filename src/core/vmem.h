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

#endif /* DE_CORE_VMEM_H */
