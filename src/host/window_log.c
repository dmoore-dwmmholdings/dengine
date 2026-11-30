/* window_log.c: the drawable, window and safe-area log line (DENG-1000). See window_log.h. */
#include "host/window_log.h"

#include <stdio.h>

size_t de__window_format_metrics(char *buf, size_t cap, const de__window_metrics *m,
                                 const char *why) {
    if (buf == NULL || cap == 0)
        return 0;
    double scale = m->points_w > 0 ? (double)m->pixels_w / (double)m->points_w : 0.0;
    int n = snprintf(buf, cap,
                     "window: drawable %ux%u px, points %ux%u, scale %.2f, display scale %.2f, "
                     "safe px l%u t%u r%u b%u, safe pt l%u t%u r%u b%u%s%s%s",
                     (unsigned)m->pixels_w, (unsigned)m->pixels_h, (unsigned)m->points_w,
                     (unsigned)m->points_h, scale, (double)m->display_scale,
                     (unsigned)m->safe_pixels.left, (unsigned)m->safe_pixels.top,
                     (unsigned)m->safe_pixels.right, (unsigned)m->safe_pixels.bottom,
                     (unsigned)m->safe_points.left, (unsigned)m->safe_points.top,
                     (unsigned)m->safe_points.right, (unsigned)m->safe_points.bottom,
                     why != NULL ? " (" : "", why != NULL ? why : "", why != NULL ? ")" : "");
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

void de__window_read_metrics(de_window w, de__window_metrics *out) {
    *out = (de__window_metrics){0};
    de_window_size_pixels(w, &out->pixels_w, &out->pixels_h);
    de_window_size_points(w, &out->points_w, &out->points_h);
    out->safe_pixels = de_window_safe_area(w);
    out->safe_points = de_window_safe_area_points(w);
    out->display_scale = de_window_display(w).content_scale;
}

void de__window_log_metrics(de_log_category cat, de_window w, const char *why) {
    if (w.id == 0)
        return;
    de__window_metrics m;
    char line[256];
    de__window_read_metrics(w, &m);
    de__window_format_metrics(line, sizeof line, &m, why);
    DE_INFO(cat, "%s", line);
}
