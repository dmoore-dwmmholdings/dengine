/* scratch.c: per-thread scratch arenas (SPEC §5.3).
 *
 * Each thread has two arenas, created on its first de_scratch_begin that needs them. Two are
 * enough for the usual pattern: a function gets an arena for its result (maybe the caller's
 * scratch) and needs temporary memory that must not alias it, so it passes the result arena as a
 * conflict and gets the other one.
 *
 * The arena pointers are in DE_THREAD_LOCAL storage (the fast path). Each arena is also stored in
 * a thread-specific key (POSIX pthread key, Windows FLS slot) whose destructor releases it when
 * the thread exits, so short-lived threads do not leak address space. Do not begin a scratch from
 * another thread-exit destructor that may run after ours: the arena would be created again and
 * released by the next destructor round (POSIX) or leaked (Windows).
 *
 * Size (DENG-921): every thread reserves its own arenas, so on an address-capped host (iOS) the
 * reservation comes from the VM budget (de__vm_budget_get) and a failed one is halved down to
 * DE__SCRATCH_MIN_RESERVE. The size that worked is shared, so later threads start from it and do
 * not probe the larger sizes again. Desktop hosts keep the 64 GiB arena default.
 */
#include <dengine/de_memory.h>

#include "core/de_compiler.h"
#include "core/mem_internal.h"
#include "core/vmem.h"
#include "platform/de_atomic.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#define DE__SCRATCH_COUNT 2
/* A scratch arena that grew past this keeps only this much committed after a reset, so one huge
 * temporary buffer does not pin its memory for the thread's lifetime. */
#define DE__SCRATCH_DECOMMIT_THRESHOLD ((size_t)64 << 20)
/* Desktop reservation per scratch arena (the arena default), and the floor of the fallback. */
#define DE__SCRATCH_DEFAULT_RESERVE ((size_t)64 << 30)
#define DE__SCRATCH_MIN_RESERVE     ((size_t)4 << 20)

/* Reservation for the next new scratch arena; 0 = not chosen yet. Only ever lowered (to the size
 * a fallback got), except by the test hook. */
static de_atomic_u64 de__scratch_reserve;

void de__scratch_set_reserve(size_t bytes) {
    de_atomic_store_u64(&de__scratch_reserve, bytes, DE_ATOMIC_RELEASE);
}

static size_t de__scratch_want(void) {
    size_t want = (size_t)de_atomic_load_u64(&de__scratch_reserve, DE_ATOMIC_ACQUIRE);
    if (want != 0)
        return want;
    const size_t budget = de__vm_budget_get().scratch;
    return budget ? budget : DE__SCRATCH_DEFAULT_RESERVE;
}

/* Lowers the shared size to `got` if it is below what is stored (or nothing is stored yet). */
static void de__scratch_lower(size_t got) {
    u64 cur = de_atomic_load_u64(&de__scratch_reserve, DE_ATOMIC_ACQUIRE);
    while (cur == 0 || got < cur) {
        if (de_atomic_cas_u64(&de__scratch_reserve, &cur, got, DE_ATOMIC_ACQ_REL,
                              DE_ATOMIC_ACQUIRE))
            return;
    }
}

static DE_THREAD_LOCAL de_arena *de__scratch[DE__SCRATCH_COUNT];

static void de__scratch_release(void *p) {
    de_arena *a = (de_arena *)p;
    if (a == NULL)
        return;
    for (u32 i = 0; i < DE__SCRATCH_COUNT; ++i)
        if (de__scratch[i] == a)
            de__scratch[i] = NULL;
    de_arena_destroy(a);
}

/* ---- Thread-exit cleanup ------------------------------------------------------------------- */

#if defined(_WIN32)
static DWORD de__scratch_fls[DE__SCRATCH_COUNT];
static bool de__scratch_fls_ok;
static INIT_ONCE de__scratch_once = INIT_ONCE_STATIC_INIT;

static void NTAPI de__scratch_fls_callback(void *p) {
    de__scratch_release(p);
}

static BOOL CALLBACK de__scratch_init_keys(PINIT_ONCE once, void *param, void **ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    bool ok = true;
    for (u32 i = 0; i < DE__SCRATCH_COUNT; ++i) {
        de__scratch_fls[i] = FlsAlloc(de__scratch_fls_callback);
        ok = ok && de__scratch_fls[i] != FLS_OUT_OF_INDEXES;
    }
    de__scratch_fls_ok = ok;
    return TRUE;
}

static void de__scratch_register(u32 i, de_arena *a) {
    InitOnceExecuteOnce(&de__scratch_once, de__scratch_init_keys, NULL, NULL);
    if (de__scratch_fls_ok)
        FlsSetValue(de__scratch_fls[i], a);
}
#else
static pthread_key_t de__scratch_key[DE__SCRATCH_COUNT];
static bool de__scratch_key_ok;
static pthread_once_t de__scratch_once = PTHREAD_ONCE_INIT;

static void de__scratch_init_keys(void) {
    bool ok = true;
    for (u32 i = 0; i < DE__SCRATCH_COUNT; ++i)
        ok = ok && pthread_key_create(&de__scratch_key[i], de__scratch_release) == 0;
    de__scratch_key_ok = ok;
}

static void de__scratch_register(u32 i, de_arena *a) {
    pthread_once(&de__scratch_once, de__scratch_init_keys);
    if (de__scratch_key_ok)
        pthread_setspecific(de__scratch_key[i], a);
}
#endif

/* ---- Scratch scopes ------------------------------------------------------------------------ */

static de_arena *de__scratch_get(u32 i) {
    de_arena *a = de__scratch[i];
    if (DE_LIKELY(a != NULL))
        return a;
    static const char *const names[DE__SCRATCH_COUNT] = {"scratch0", "scratch1"};
    de_arena_desc d = {0};
    d.tag = DE_MEM_SCRATCH;
    d.name = names[i];
    d.decommit_threshold = DE__SCRATCH_DECOMMIT_THRESHOLD;
    d.reserve_bytes = de__scratch_want();
    if (de__arena_create_min(&d, DE__SCRATCH_MIN_RESERVE, &a) != DE_OK)
        DE_PANIC("thread scratch: cannot create arena %u even at the %zu MiB floor (address "
                 "space exhausted): %s",
                 i, DE__SCRATCH_MIN_RESERVE >> 20, de_error_last()->message);
    const size_t got = de_arena_get_info(a).reserved;
    if (got < d.reserve_bytes)
        de__scratch_lower(got);
    de__scratch[i] = a;
    de__scratch_register(i, a);
    return a;
}

static bool de__in_conflicts(const de_arena *a, de_arena *const *conflicts, u32 n) {
    for (u32 k = 0; k < n; ++k)
        if (conflicts[k] == a)
            return true;
    return false;
}

de_scratch de_scratch_begin(de_arena *const *conflicts, u32 conflict_count) {
    if (conflicts == NULL)
        conflict_count = 0;
    for (u32 i = 0; i < DE__SCRATCH_COUNT; ++i) {
        /* A slot not created yet cannot be in `conflicts`. */
        const de_arena *cur = de__scratch[i];
        if (cur != NULL && de__in_conflicts(cur, conflicts, conflict_count))
            continue;
        de_scratch s;
        s.arena = de__scratch_get(i);
        s.mark = de_arena_mark_get(s.arena);
        return s;
    }
    DE_PANIC("de_scratch_begin: all %d scratch arenas of this thread are in conflicts",
             DE__SCRATCH_COUNT);
}

void de_scratch_end(de_scratch s) {
    DE_ASSERT(s.arena != NULL);
    DE_ASSERT(s.arena == de__scratch[0] || s.arena == de__scratch[1]);
    de_arena_reset_to(s.arena, s.mark);
}
