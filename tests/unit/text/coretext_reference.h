#ifndef DE_TEXT_CORETEXT_REFERENCE_H
#define DE_TEXT_CORETEXT_REFERENCE_H
/* DENG-1315: CoreText grayscale coverage reference, rendered at test time (never checked in). */
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Draws `count` codepoints of the font file at `path`, size `px`, with each glyph's baseline origin
 * at (pen_x[i], pen_y[i]) in top-left-origin pixel coordinates, into a w*h 8-bit coverage image
 * (zero background, 255 = full ink). Unhinted, grayscale antialiasing, no font smoothing, fractional
 * glyph positions. Returns false when CoreText cannot load the font. */
bool de_test_coretext_coverage(const char *path, float px, const uint32_t *codepoints,
                               const float *pen_x, const float *pen_y, uint32_t count,
                               uint8_t *out, uint32_t w, uint32_t h);
#ifdef __cplusplus
}
#endif
#endif
