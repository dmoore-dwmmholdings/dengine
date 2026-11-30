/* de_share.h — native share sheet (DENG-984). Part of the platform module (layer foundation).
 *
 * Opens the system share sheet with text, a URL and/or an image so the player can send it to
 * Messages, Mail, Photos, Files and so on. iOS and iPadOS use UIActivityViewController
 * (src/platform/share_uikit.m). Every other platform has the stub (src/platform/share_stub.c):
 * the calls check their arguments as on iOS, then return DE_ERR_UNSUPPORTED, and
 * de_share_is_supported() gives false. A game can therefore call the same code everywhere.
 *
 *     de_share_request req = {
 *         .text = "I opened a rare crate!",
 *         .url = "https://example.com/crate",
 *         .image_rgba = pixels, .image_width = w, .image_height = h,   // or .image_path
 *         .anchor = {.valid = true, .x = bx, .y = by, .w = bw, .h = bh}, // the share button
 *         .fn = on_shared, .user = game};
 *     de_share_present(&req);
 *
 * At least one of text, url and an image is required. An image is either tightly packed RGBA8
 * pixels (copied before the call returns) or the path of an image file (read by the OS when the
 * sheet is shown; the file must exist when you call).
 *
 * iPad: the sheet is a popover. `anchor` is the rectangle it points at, in points, in the
 * coordinates of the app's key window. Without an anchor the popover is centred on the window.
 * On iPhone the anchor is ignored.
 *
 * The completion callback reports DE_SHARE_COMPLETED (the user finished an activity, such as
 * sending the message) or DE_SHARE_CANCELLED (the sheet was dismissed, or the activity was
 * cancelled), with the activity type identifier (for example "com.apple.UIKit.activity.Message")
 * or NULL. The string is only valid during the callback. If the sheet cannot be shown (no
 * window), the callback is called with DE_SHARE_CANCELLED and a NULL activity type.
 *
 * Threads: main thread only, like the rest of the platform module. The iOS backend presents the
 * sheet on the main thread and calls the callback there, from the UIKit run loop (not from inside
 * de_platform_pump()). Only one sheet can be open at a time: a second call returns DE_ERR_BUSY.
 * On the stub the callback is never called.
 */
#ifndef DE_SHARE_H
#define DE_SHARE_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

/** Longest text, in bytes without the NUL. */
#define DE_SHARE_TEXT_MAX 16383u
/** Longest URL, in bytes without the NUL. */
#define DE_SHARE_URL_MAX 2047u
/** Longest image file path, in bytes without the NUL. */
#define DE_SHARE_PATH_MAX 1023u
/** Largest image side, in pixels (RGBA images). */
#define DE_SHARE_IMAGE_SIDE_MAX 16384u

/** How the share sheet ended. */
typedef enum de_share_outcome {
    DE_SHARE_COMPLETED, /**< the user finished an activity */
    DE_SHARE_CANCELLED  /**< dismissed or cancelled, or the sheet could not be shown */
} de_share_outcome;

/** The rectangle an iPad popover points at, in points, in key-window coordinates. */
typedef struct de_share_anchor {
    bool valid; /**< false: centre the popover on the window */
    f32 x, y, w, h;
} de_share_anchor;

/** Called once when the sheet closes. `activity_type` is NULL when cancelled; it is only valid
 * during the call. */
typedef void (*de_share_fn)(de_share_outcome outcome, const char *activity_type, void *user);

typedef struct de_share_request {
    const char *text;           /**< UTF-8, or NULL */
    const char *url;            /**< absolute URL with a scheme ("https://..."), or NULL */
    const u8 *image_rgba;       /**< tightly packed RGBA8 pixels (w * h * 4 bytes), or NULL */
    u32 image_width;            /**< with image_rgba: 1..DE_SHARE_IMAGE_SIDE_MAX */
    u32 image_height;           /**< with image_rgba: 1..DE_SHARE_IMAGE_SIDE_MAX */
    const char *image_path;     /**< path of an image file, or NULL; not with image_rgba */
    de_share_anchor anchor;     /**< iPad popover anchor */
    de_share_fn fn;             /**< completion callback, or NULL */
    void *user;                 /**< passed to fn */
} de_share_request;

/** Whether this platform has a share sheet. false on every platform without a backend. Cheap. */
DE_API bool de_share_is_supported(void);

/**
 * Shows the share sheet. DE_OK means it was queued for the main thread; the outcome comes to
 * the callback.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (see de_share_validate()), DE_ERR_NOT_FOUND (the image
 *         file does not exist), DE_ERR_BUSY (a sheet is already open) or DE_ERR_UNSUPPORTED
 *         (after the checks, when de_share_is_supported() is false).
 */
DE_API de_result de_share_present(const de_share_request *req);

/** Checks the arguments of de_share_present() without showing anything (and without touching the
 * file system). Works on every platform.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT (with a message in de_error_last()). */
DE_API de_result de_share_validate(const de_share_request *req);

/** The name of an outcome ("completed"). Never NULL; unknown values give "?". */
DE_API const char *de_share_outcome_name(de_share_outcome o);

DE_EXTERN_C_END
#endif /* DE_SHARE_H */
