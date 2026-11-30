#ifndef DE_PIXEL_INTERNAL_H
#define DE_PIXEL_INTERNAL_H
#include "render/views_internal.h"
#include <dengine/de_platform.h>
typedef struct de__pixel_layout {
    f32 scale, x, y, width, height;
} de__pixel_layout;
de__pixel_layout de__pixel_layout_make(u32 iw, u32 ih, u32 ow, u32 oh, bool integer);
/** DENG-917: the same fit, centred in `rect` (x, y, w, h in output pixels) instead of the whole
 * output. A zero-size rect gives a zero layout. */
de__pixel_layout de__pixel_layout_in(u32 iw, u32 ih, const u32 rect[4], bool integer);
/** DENG-917: the part of `viewport_px` (x, y, w, h on a tw x th target) inside the target less
 * `insets`, relative to the viewport's origin, in `out`. False (and the whole viewport, origin
 * 0, 0) when nothing of the viewport is inside. */
bool de__pixel_safe_rect(const u32 viewport_px[4], u32 tw, u32 th, de_window_insets insets,
                         u32 out[4]);
de_dvec3 de__pixel_snap(de_dvec3 position, de_plane_2d plane, f64 texel, de_vec2 *residual);
typedef struct de__pixel de__pixel;
de_result de__pixel_create(de_renderer *r, de__pixel **out);
void de__pixel_destroy(de_renderer *r, de__pixel *p);
u32 de__palette_nearest(const de_vec4 *colors, u32 count, de_vec3 rgb);
void de__palette_build(const de_vec4 *colors, u32 count, de_vec4 *lut);
u32 de__pixel_bayer(u32 x, u32 y);
typedef struct de__pixel_snapshots de__pixel_snapshots;
de_result de__pixel_snapshots_create(de_renderer *, de__pixel_snapshots **);
void de__pixel_snapshots_destroy(de_renderer *, de__pixel_snapshots *);
typedef struct de__palette_runtime de__palette_runtime;
de_result de__palette_runtime_create(de_renderer *, de__palette_runtime **);
void de__palette_runtime_destroy(de_renderer *, de__palette_runtime *);
void de__palette_prepare(de__palette_runtime *, de_texture);
void de__pixel_prepare_palette(de__pixel *, de_texture);
#endif
