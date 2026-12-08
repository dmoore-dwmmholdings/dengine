/* filepick_common.c: argument checks and the request and completion state machine shared by every
 * file picker backend (DENG-1352). Main thread only. */
#include "platform/filepick_internal.h"

#include <dengine/de_memory.h>

#include <stdio.h>
#include <string.h>

static bool g_busy;          /* a request is open: from present until its callback starts */
static de_filepick_fn g_fn;
static void *g_user;
static de_filepick_delivery g_delivery;
static const de__filepick_backend *g_override;

const char *de_filepick_outcome_name(de_filepick_outcome o) {
    switch (o) {
    case DE_FILEPICK_PICKED: return "picked";
    case DE_FILEPICK_CANCELLED: return "cancelled";
    case DE_FILEPICK_FAILED: return "failed";
    }
    return "?";
}

u8 *de__filepick_alloc(size_t size) {
    return (u8 *)DE_ALLOC(de_heap_allocator(), size ? size : 1, 16, DE_MEM_ASSET);
}

char *de__filepick_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)DE_ALLOC(de_heap_allocator(), n, 1, DE_MEM_ASSET);
    if (p)
        memcpy(p, s, n);
    return p;
}

void de_filepick_result_free(de_filepick_result *r) {
    if (r == NULL)
        return;
    if (r->bytes != NULL)
        DE_FREE(de_heap_allocator(), r->bytes, r->size ? r->size : 1);
    if (r->path != NULL) {
        (void)remove(r->path); /* the temp copy */
        DE_FREE(de_heap_allocator(), r->path, strlen(r->path) + 1);
    }
    r->bytes = NULL;
    r->size = 0;
    r->path = NULL;
}

u64 de__filepick_limit(const de_filepick_request *req) {
    return req->max_bytes ? req->max_bytes : DE_FILEPICK_MAX_BYTES_DEFAULT;
}

void de__filepick_each_type(const char *types, void (*fn)(void *, const char *), void *ctx) {
    if (types == NULL || types[0] == '\0') {
        fn(ctx, "public.image");
        return;
    }
    char buf[DE_FILEPICK_TYPES_MAX + 1];
    size_t n = strlen(types);
    if (n > DE_FILEPICK_TYPES_MAX)
        n = DE_FILEPICK_TYPES_MAX;
    memcpy(buf, types, n);
    buf[n] = '\0';
    char *p = buf;
    while (*p) {
        char *end = strchr(p, ',');
        if (end)
            *end = '\0';
        while (*p == ' ')
            p++;
        char *e = p + strlen(p);
        while (e > p && e[-1] == ' ')
            *--e = '\0';
        if (*p)
            fn(ctx, p);
        if (!end)
            break;
        p = end + 1;
    }
}

de_result de_filepick_validate(const de_filepick_request *req) {
    if (req == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: request is NULL");
    if (req->fn == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: fn is required");
    if (req->source != DE_FILEPICK_FILES && req->source != DE_FILEPICK_PHOTOS)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: bad source");
    if (req->delivery != DE_FILEPICK_BYTES && req->delivery != DE_FILEPICK_PATH)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: bad delivery");
    if (req->types != NULL) {
        if (strlen(req->types) > DE_FILEPICK_TYPES_MAX)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_filepick_present: types is longer than %u bytes",
                           (unsigned)DE_FILEPICK_TYPES_MAX);
        for (const char *c = req->types; *c; c++)
            if ((unsigned char)*c < 0x20 || *c == '/' || *c == '\\')
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "de_filepick_present: types has a bad character");
    }
    if (req->max_bytes > DE_FILEPICK_MAX_BYTES_DEFAULT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: max_bytes is above %u",
                       (unsigned)DE_FILEPICK_MAX_BYTES_DEFAULT);
    return DE_OK;
}

static const de__filepick_backend *de__backend(void) {
    return g_override ? g_override : de__filepick_system();
}

bool de_filepick_is_supported(void) {
    return de__backend() != NULL;
}

de_result de__filepick_set_backend(const de__filepick_backend *b) {
    if (g_busy)
        return DE_FAIL(DE_ERR_BUSY, "de__filepick_set_backend: a picker is open");
    g_override = b;
    return DE_OK;
}

de_result de_filepick_present(const de_filepick_request *req) {
    DE_TRY(de_filepick_validate(req));
    const de__filepick_backend *b = de__backend();
    if (b == NULL)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_filepick_present: no picker on this platform");
    if (g_busy)
        return DE_FAIL(DE_ERR_BUSY, "de_filepick_present: a picker is already open");
    g_busy = true;
    g_fn = req->fn;
    g_user = req->user;
    g_delivery = req->delivery;
    de_result r = b->present(b->user, req);
    if (r != DE_OK) {
        g_busy = false;
        g_fn = NULL;
        g_user = NULL;
        return r;
    }
    return DE_OK;
}

void de__filepick_finish(de_filepick_outcome outcome, de_result err, u8 *bytes, size_t size,
                         char *path, const char *name) {
    de_filepick_result res = {.outcome = outcome, .result = err, .name = name};
    if (outcome == DE_FILEPICK_PICKED) {
        res.result = DE_OK;
        if (g_delivery == DE_FILEPICK_BYTES) {
            res.bytes = bytes;
            res.size = size;
            bytes = NULL;
        } else {
            res.path = path;
            path = NULL;
        }
    } else if (outcome == DE_FILEPICK_CANCELLED) {
        res.result = DE_OK;
    } else if (err == DE_OK) {
        res.result = DE_ERR_INTERNAL;
    }
    /* Anything the backend passed that the outcome does not use is freed now. */
    de_filepick_result stray = {.bytes = bytes, .size = size, .path = path};
    de_filepick_result_free(&stray);
    if (!g_busy) {
        de_filepick_result_free(&res);
        return;
    }
    de_filepick_fn fn = g_fn;
    void *user = g_user;
    g_busy = false; /* the callback may open the next picker */
    g_fn = NULL;
    g_user = NULL;
    fn(&res, user);
}
