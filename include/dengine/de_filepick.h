/* de_filepick.h — async photo and file picker (DENG-1352). Part of the platform module (layer
 * foundation).
 *
 * Opens the system picker and hands the chosen file to a callback, as bytes or as a temp file
 * path, so a game imports a user's image the same way everywhere.
 *   - iOS and iPadOS (src/platform/filepick_uikit.m): DE_FILEPICK_PHOTOS uses PHPickerViewController
 *     (no permission prompt, no Info.plist key); DE_FILEPICK_FILES uses UIDocumentPickerViewController
 *     with a content-type filter. Files outside the sandbox are opened with security-scoped access
 *     and copied, so the result never needs scoped access.
 *   - macOS (src/platform/filepick_appkit.m): NSOpenPanel for both sources (Photos is the same
 *     panel there, filtered to the content types).
 *   - Every other platform (src/platform/filepick_stub.c): the calls check their arguments as on
 *     iOS, then return DE_ERR_UNSUPPORTED, and de_filepick_is_supported() gives false. The
 *     callback is never called.
 *
 *     static void on_pick(de_filepick_result *r, void *user) {
 *         if (r->outcome == DE_FILEPICK_PICKED)
 *             de_image_decode(r->bytes, r->size, &(de_image_decode_desc){.max_size = 2048}, &img);
 *         de_filepick_result_free(r);                   // always, whatever the outcome
 *     }
 *     de_filepick_request req = {.source = DE_FILEPICK_PHOTOS, .delivery = DE_FILEPICK_BYTES,
 *                                .types = "public.image", .fn = on_pick, .user = game};
 *     de_filepick_present(&req);
 *
 * Content types: `types` is a comma separated list of UTI identifiers ("public.image,
 * com.adobe.pdf") or bare file extensions ("png,jpg"). NULL or "" means images
 * ("public.image"). Photos always shows images (and video is not offered).
 *
 * Result. The callback runs once, on the main thread, never from inside de_filepick_present(),
 * with one of three outcomes: DE_FILEPICK_PICKED, DE_FILEPICK_CANCELLED or DE_FILEPICK_FAILED
 * (`result` has the reason). With DE_FILEPICK_BYTES, `bytes` and `size` hold the whole file. With
 * DE_FILEPICK_PATH, `path` is a copy of the file in the app's temporary directory, readable by the
 * sandbox. Both are owned by the engine until you call de_filepick_result_free(), which frees
 * the bytes or the path string and deletes the temp file. Do that inside the callback or keep a
 * copy of the struct and do it later; the struct itself is only valid during the callback.
 *
 * Threads: main thread only, like the rest of the platform module. One picker at a time: a second
 * call before the callback returns DE_ERR_BUSY.
 *
 * Info.plist: none is needed for PHPicker or the document picker. If a game also reads the
 * picked file with other APIs it needs no key either. (NSPhotoLibraryUsageDescription is only
 * needed for direct Photos library access, which this API does not use.)
 */
#ifndef DE_FILEPICK_H
#define DE_FILEPICK_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

/** Default and largest allowed `max_bytes`: 256 MiB. */
#define DE_FILEPICK_MAX_BYTES_DEFAULT (256u * 1024u * 1024u)
/** Longest `types` string, in bytes without the NUL. */
#define DE_FILEPICK_TYPES_MAX 511u

typedef enum de_filepick_source {
    DE_FILEPICK_FILES = 0, /**< Files app / document picker / open panel */
    DE_FILEPICK_PHOTOS     /**< Photos library (PHPicker on iOS) */
} de_filepick_source;

typedef enum de_filepick_delivery {
    DE_FILEPICK_BYTES = 0, /**< the file's bytes in memory */
    DE_FILEPICK_PATH       /**< a temp copy of the file on disk */
} de_filepick_delivery;

typedef enum de_filepick_outcome {
    DE_FILEPICK_PICKED = 0,
    DE_FILEPICK_CANCELLED,
    DE_FILEPICK_FAILED
} de_filepick_outcome;

/** What the callback gets. Valid during the callback only (the data it points to is yours to
 * free with de_filepick_result_free()). */
typedef struct de_filepick_result {
    de_filepick_outcome outcome;
    de_result result;     /**< DE_OK when picked or cancelled; the reason when failed */
    u8 *bytes;            /**< DE_FILEPICK_BYTES, picked: the file's bytes, else NULL */
    size_t size;          /**< size of bytes */
    char *path;           /**< DE_FILEPICK_PATH, picked: temp file path (UTF-8), else NULL */
    const char *name;     /**< the picked file's name, or NULL; valid during the callback only */
} de_filepick_result;

typedef void (*de_filepick_fn)(de_filepick_result *result, void *user);

typedef struct de_filepick_request {
    de_filepick_source source;
    de_filepick_delivery delivery;
    const char *types;  /**< content types, see above; NULL = images */
    u64 max_bytes;      /**< largest file accepted; 0 = DE_FILEPICK_MAX_BYTES_DEFAULT */
    de_filepick_fn fn;  /**< completion callback (required) */
    void *user;         /**< passed to fn */
} de_filepick_request;

/** Whether this platform has a picker. false on every platform without a backend. Cheap. */
DE_API bool de_filepick_is_supported(void);

/**
 * Opens the picker. DE_OK means it was queued for the main thread; the outcome comes to the
 * callback.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (see de_filepick_validate()), DE_ERR_BUSY (a picker is
 *         already open), DE_ERR_UNSUPPORTED (after the checks, when de_filepick_is_supported()
 *         is false) or the backend's error when it cannot open (nothing is called then).
 */
DE_API de_result de_filepick_present(const de_filepick_request *req);

/** Checks the arguments of de_filepick_present() without showing anything. Works on every
 * platform. @return DE_OK or DE_ERR_INVALID_ARGUMENT (with a message in de_error_last()). */
DE_API de_result de_filepick_validate(const de_filepick_request *req);

/** Frees the bytes or path of a result and deletes the temp file. Safe for any outcome and
 * for NULL. Clears the pointers in `*result`. */
DE_API void de_filepick_result_free(de_filepick_result *result);

/** The name of an outcome ("picked", "cancelled", "failed"). Never NULL; unknown gives "?". */
DE_API const char *de_filepick_outcome_name(de_filepick_outcome o);

DE_EXTERN_C_END
#endif /* DE_FILEPICK_H */
