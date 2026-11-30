/* arena.c: the backend's request arena (DENG-938). A list of heap chunks with a total byte cap,
 * so one request can never take more than its share of memory. Freed whole after each request. */
#include "backend/backend_internal.h"

#include <string.h>

struct de__bchunk {
    de__bchunk *next;
    size_t size; /* usable bytes after the header */
    size_t used;
};

#define DE__BCHUNK_MIN ((size_t)16 * 1024)

static size_t align_up(size_t v, size_t a) {
    return (v + (a - 1)) & ~(a - 1);
}

u32 de__backend_tag(void) {
    return de_mem_register_tag("backend"); /* idempotent and thread-safe; called at create */
}

void de__barena_init(de__barena *a, const de_allocator *alloc, size_t cap, u32 tag) {
    memset(a, 0, sizeof *a);
    a->alloc = alloc;
    a->cap = cap;
    a->tag = tag;
}

void *de__barena_push(de__barena *a, size_t size, size_t align) {
    if (align == 0)
        align = 1;
    if (size == 0)
        size = 1;
    de__bchunk *c = a->head;
    if (c) {
        const size_t base = (size_t)(c + 1);
        const size_t at = align_up(base + c->used, align) - base;
        if (at <= c->size && size <= c->size - at) {
            c->used = at + size;
            void *p = (char *)(c + 1) + at;
            memset(p, 0, size);
            return p;
        }
    }
    if (size > ((size_t)-1) / 4)
        return NULL;
    size_t want = size + align;
    if (want < DE__BCHUNK_MIN)
        want = DE__BCHUNK_MIN;
    if (c && want < c->size * 2 && c->size * 2 <= (size_t)4 * 1024 * 1024)
        want = c->size * 2;
    const size_t total = sizeof(de__bchunk) + want;
    if (a->cap && (a->used_total + total > a->cap))
        return NULL;
    de__bchunk *n = (de__bchunk *)DE_ALLOC(a->alloc, total, 16, a->tag);
    if (!n)
        return NULL;
    n->next = a->head;
    n->size = want;
    n->used = 0;
    a->head = n;
    a->used_total += total;
    return de__barena_push(a, size, align);
}

void de__barena_reset(de__barena *a) {
    de__bchunk *c = a->head;
    while (c) {
        de__bchunk *next = c->next;
        DE_FREE(a->alloc, c, sizeof(de__bchunk) + c->size);
        c = next;
    }
    a->head = NULL;
    a->used_total = 0;
}
