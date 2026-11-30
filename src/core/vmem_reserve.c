/* vmem_reserve.c: reservation with halving fallback, shared by every arena that reserves address
 * space (arena.c, heap.c). See vmem.h. */
#include "core/vmem.h"

#include <stdio.h>

static void *(*de__reserve_hook)(size_t size);
static void (*de__log_hook)(const char *line);

void de__vmem_set_reserve_hook(void *(*fn)(size_t size)) {
    de__reserve_hook = fn;
}

void de__vmem_set_log_hook(void (*fn)(const char *line)) {
    de__log_hook = fn;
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
        if (de__log_hook)
            de__log_hook(line);
        else
            fprintf(stderr, "%s\n", line);
    }
    return p;
}
