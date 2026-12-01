/*
 * runtime_texture_mips.h: the CPU mip chain of runtime textures (DENG-1116). Pure functions, no
 * device. The level sizes are the GPU convention: max(1, floor(size / 2)) down to 1x1.
 */
#ifndef DE_RENDER_RUNTIME_TEXTURE_MIPS_H
#define DE_RENDER_RUNTIME_TEXTURE_MIPS_H

#include <dengine/de_base.h>

/** Levels of a full chain for a width x height texture (1 for 1x1). */
u32 de__mip_count(u32 width, u32 height);
/** Size of level `level` (0 = the base). */
void de__mip_level_size(u32 width, u32 height, u32 level, u32 *out_w, u32 *out_h);
/**
 * Box-filters a `sw` x `sh` level into a `dw` x `dh` level (dw = max(1, sw / 2), same for dh).
 * Each destination texel is the rounded mean of the source texels it covers: 2x2 for even sizes,
 * a 3-wide (or tall) box for the last texel of an odd size, so no source texel is dropped. Rows
 * are `spitch` / `dpitch` bytes apart. `texel` is 1, 2 or 4 bytes (one byte per channel). When
 * `srgb` is set (4 bytes: RGBA8 sRGB) the colour channels average in linear light and alpha
 * averages as stored.
 */
void de__mip_downsample(u32 texel, bool srgb, const u8 *src, u32 sw, u32 sh, u32 spitch, u8 *dst,
                        u32 dw, u32 dh, u32 dpitch);

/**
 * Like de__mip_downsample, but writes only the destination texels in the box (rx, ry, rw, rh)
 * (clamped to the level). Each texel it writes is bit-identical to the full downsample.
 */
void de__mip_downsample_rect(u32 texel, bool srgb, const u8 *src, u32 sw, u32 sh, u32 spitch,
                             u8 *dst, u32 dw, u32 dh, u32 dpitch, u32 rx, u32 ry, u32 rw, u32 rh);
/**
 * The box of a `dw` x `dh` level that depends on the box (x, y, w, h) of the `sw` x `sh` level
 * above it: every destination texel whose box filter reads the box, so whole parent boxes, and
 * the last texel of an odd size (which takes the extra source texel) is included when the
 * box touches it. The result replaces (x, y, w, h) and is never empty.
 */
void de__mip_dirty_box(u32 *x, u32 *y, u32 *w, u32 *h, u32 sw, u32 sh, u32 dw, u32 dh);

#endif
