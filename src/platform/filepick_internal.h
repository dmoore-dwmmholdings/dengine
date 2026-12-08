/* filepick_internal.h: shared parts of the file picker (de_filepick.h, DENG-1352). Not a public
 * header. filepick_common.c holds the argument checks and the request and completion state
 * machine. The system backend is filepick_uikit.m (iOS), filepick_appkit.m (macOS) or
 * filepick_stub.c (none). Tests inject their own backend. Main thread only. */
#ifndef DE_PLATFORM_FILEPICK_INTERNAL_H
#define DE_PLATFORM_FILEPICK_INTERNAL_H

#include <dengine/de_filepick.h>

/* A picker implementation. `present` shows the picker and returns DE_OK once it is queued (it
 * may not call back before it returns); any other result means nothing was shown and
 * de__filepick_finish() will not be called. After DE_OK the backend calls de__filepick_finish()
 * exactly once, on the main thread. `req` is only valid during the call. */
typedef struct de__filepick_backend {
    void *user;
    de_result (*present)(void *user, const de_filepick_request *req);
} de__filepick_backend;

/* The platform backend, or NULL where there is none (filepick_stub.c). */
const de__filepick_backend *de__filepick_system(void);

/* Test hook: use `b` instead of the system backend; NULL restores the system one. Fails with
 * DE_ERR_BUSY while a picker is open. */
de_result de__filepick_set_backend(const de__filepick_backend *b);

/* Heap blocks a backend hands to de__filepick_finish() (freed by de_filepick_result_free()).
 * de__filepick_alloc returns NULL on failure; de__filepick_strdup copies a NUL-terminated string. */
u8 *de__filepick_alloc(size_t size);
char *de__filepick_strdup(const char *s);

/* Ends the open request. On DE_FILEPICK_PICKED pass `bytes`+`size` (BYTES delivery) or `path`
 * (PATH delivery), made with the helpers above; the engine owns them from here (they are freed
 * at once for any other outcome). `name` is copied nowhere: it only has to live during the call.
 * `err` is the reason for DE_FILEPICK_FAILED. Ignored when no request is open. */
void de__filepick_finish(de_filepick_outcome outcome, de_result err, u8 *bytes, size_t size,
                         char *path, const char *name);

/* The largest file a request accepts (max_bytes, or the default when 0). */
u64 de__filepick_limit(const de_filepick_request *req);

/* The `types` list split into pieces: calls fn for each non-empty trimmed entry. NULL or empty
 * `types` gives "public.image". */
void de__filepick_each_type(const char *types, void (*fn)(void *ctx, const char *entry),
                            void *ctx);

#endif /* DE_PLATFORM_FILEPICK_INTERNAL_H */
