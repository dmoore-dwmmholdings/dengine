/*
 * window_log.h: the drawable, window and safe-area log line (DENG-1000). Internal to the host;
 * include as "host/window_log.h".
 *
 * On iOS a device log is the only way to confirm that the drawable fills the screen, so the host
 * logs one INFO line at startup and after a resize or a safe-area change. The formatter is pure
 * (no platform calls), so a headless unit test covers it.
 */
#ifndef DE_HOST_WINDOW_LOG_H
#define DE_HOST_WINDOW_LOG_H

#include <dengine/de_base.h>
#include <dengine/de_platform.h>

DE_EXTERN_C_BEGIN

/** What the line reports. Insets are in pixels, then in points. */
typedef struct de__window_metrics {
    u32 pixels_w, pixels_h;       /**< drawable size in pixels */
    u32 points_w, points_h;       /**< window size in points */
    f32 display_scale;            /**< de_display_info.content_scale; 0 = unknown */
    de_window_insets safe_pixels; /**< de_window_safe_area() */
    de_window_insets safe_points; /**< de_window_safe_area_points() */
} de__window_metrics;

/**
 * Writes `window: drawable 1320x2868 px, points 440x956, scale 3.00, display scale 1.00, safe
 * px l0 t177 r0 b102, safe pt l0 t59 r0 b34 (startup)` into `buf` (cut to `cap`, always
 * NUL-terminated for cap > 0). `scale` is drawable pixels per point (width), 0.00 when the
 * window has no points. `why` may be NULL. Returns the length that fits.
 */
size_t de__window_format_metrics(char *buf, size_t cap, const de__window_metrics *m,
                                 const char *why);

/** Reads the metrics of `w` from the platform. A stale or headless window gives zeros. */
void de__window_read_metrics(de_window w, de__window_metrics *out);

/** Reads `w` and logs the line at INFO on `cat`. Does nothing for a zero handle. */
void de__window_log_metrics(de_log_category cat, de_window w, const char *why);

DE_EXTERN_C_END

#endif /* DE_HOST_WINDOW_LOG_H */
