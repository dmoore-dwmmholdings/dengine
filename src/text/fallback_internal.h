#ifndef DE_TEXT_FALLBACK_INTERNAL_H
#define DE_TEXT_FALLBACK_INTERNAL_H
#include "font_runtime_internal.h"
#define DE_TEXT_MAX_CHAINS 64
#define DE_TEXT_CACHE      512
typedef struct de__text_cp_cache {
    u32 cp, glyph, font, epoch;
    bool found;
} de__text_cp_cache;
typedef struct de__text_chain {
    de_font primary, fonts[8];
    u32 count;
    de__text_cp_cache cache[DE_TEXT_CACHE];
} de__text_chain;
typedef struct de__text_watch {
    de_font handle;
    de_text_font *object;
    u64 identity; /* Decoded lifetime, including allocator address reuse. */
    u32 generation;
} de__text_watch;
struct de__text_runtime {
    atomic_flag lock;
    u32 epoch, chain_count, watch_count, watch_overflows;
    u64 font_type_hash; /* Immutable for this runtime; typed lookups need no repeated hash. */
    de__text_chain chains[DE_TEXT_MAX_CHAINS];
    de__text_watch watch[256];
};
/* A bounded itemization batch holds one runtime lock and validates its chain once.
 * The chain pointer is valid only until de__text_resolve_end. */
typedef struct de__text_resolver {
    de_text_system *text;
    de__text_chain *chain;
    de_font primary;
} de__text_resolver;
de__text_resolver de__text_resolve_begin(de_text_system *t, de_font primary);
bool de__text_resolve_next(const de__text_resolver *resolver, u32 cp, de_font *out, u32 *glyph);
void de__text_resolve_end(const de__text_resolver *resolver);
void de__text_watch_font(de_text_system *t, de_font f);
/* Runtime lock held; refresh an existing watch without another handle search. */
void de__text_refresh_watch(de_text_system *t, de__text_watch *watch);
static inline void de__text_lock(struct de__text_runtime *r) {
    while (atomic_flag_test_and_set_explicit(&r->lock, memory_order_acquire)) {
    }
}
static inline void de__text_unlock(struct de__text_runtime *r) {
    atomic_flag_clear_explicit(&r->lock, memory_order_release);
}
#endif
