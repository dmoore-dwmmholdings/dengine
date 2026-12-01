/* image_internal.h — shared by the image module's files and its tests (DENG-936). */
#ifndef DE_IMAGE_INTERNAL_H
#define DE_IMAGE_INTERNAL_H
#include <dengine/de_image.h>

/* de_gpu copy layout rules (de_gpu_cmd_copy_buffer_to_texture). */
#define DE__IMAGE_ROW_ALIGN 256u
#define DE__IMAGE_MIP_ALIGN 512u

/* Linear-light conversion tables. `to_lin` maps an 8-bit code to [0, 1]; `from_lin` maps
 * round(v * DE__IMAGE_LUT_N) back to the nearest 8-bit code. For sRGB the curve is the sRGB
 * transfer function; for linear data both are the identity. from_lin(to_lin(k)) == k for all k. */
#define DE__IMAGE_LUT_N 16384u
typedef struct de__image_lut {
    float to_lin[256];
    u8 from_lin[DE__IMAGE_LUT_N + 1u];
} de__image_lut;

void de__image_lut_init(de__image_lut *lut, bool linear);

/* Resizes RGBA8 `src` (sw x sh, rows `spitch` bytes apart) to `dst` (dw x dh, rows `dpitch`
 * apart). Shrinking only: 1 <= dw <= sw and 1 <= dh <= sh. An exact area average in the LUT's
 * linear space with alpha-weighted colour; an exact 2x reduction takes a 2x2 fast path that gives
 * the same result. DE_ERR_OUT_OF_MEMORY when the scratch rows cannot be allocated
 * (de_heap_allocator). */
de_result de__image_resize(const u8 *src, u32 sw, u32 sh, u64 spitch, u8 *dst, u32 dw, u32 dh,
                           u64 dpitch, const de__image_lut *lut);

/* The EXIF Orientation (1 to 8) of the JPEG in `p[0, size)`, from the first APP1 "Exif" segment
 * before the scan. Untrusted input: every read is bounds-checked. 1 when the file is not a JPEG,
 * has no tag, or the tag or its TIFF structure is damaged or out of range (DENG-948). */
u32 de__image_exif_orientation(const u8 *p, u64 size);

/* Writes the upright version of RGBA8 `src` (sw x sh, tight rows) to `dst`, which holds sw * sh
 * texels: for orientations 5 to 8 it is sh x sw, otherwise sw x sh. `orientation` 1 to 8 (EXIF
 * values); anything else is copied as 1. `src` and `dst` must not overlap. */
void de__image_orient(const u8 *src, u32 sw, u32 sh, u32 orientation, u8 *dst);

/* The size `max_size` gives an sw x sh image (longer side max_size, aspect kept, at least 1). */
void de__image_fit(u32 sw, u32 sh, u32 max_size, u32 *dw, u32 *dh);

/* True when some alpha byte of the tight RGBA8 `pixels` is below 255. */
bool de__image_has_alpha(const u8 *pixels, u64 texels);

/* One mip in an upload buffer. */
typedef struct de__image_mip {
    u64 offset; /* multiple of DE__IMAGE_MIP_ALIGN */
    u32 width, height;
    u32 row_pitch; /* multiple of DE__IMAGE_ROW_ALIGN */
    u64 size;      /* row_pitch * height */
} de__image_mip;

/* Mips in the full chain of a w x h texture, at most DE_GPU_MAX_MIPS. */
u32 de__image_mip_count(u32 w, u32 h);

/* Fills `mips[0, mip_count)` and `*total` (the upload buffer size). DE_ERR_UNSUPPORTED when the
 * size does not fit in u32 pitches or u64 totals. */
de_result de__image_mip_layout(u32 w, u32 h, u32 mip_count, de__image_mip *mips, u64 *total);

/* Writes mip 0 (a copy of `img`) and each further mip (resized from the one before) into `dst`
 * at the layout `mips`. */
de_result de__image_write_mips(const de_image *img, bool linear, u32 mip_count,
                               const de__image_mip *mips, u8 *dst);

#endif /* DE_IMAGE_INTERNAL_H */
