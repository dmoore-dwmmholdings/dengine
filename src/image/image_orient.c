/* image_orient.c — JPEG EXIF orientation: tag parse and the 8 transforms (DENG-948, PFL-R87).
 *
 * The file is untrusted. The parser walks the JPEG segments from SOI to the first SOS and reads
 * the first APP1 "Exif" segment with every offset and count checked against the segment before it
 * is used (u64 arithmetic, no value from the file is trusted as a size). Anything unexpected gives
 * orientation 1. */
#include "image/image_internal.h"

#include <string.h>

typedef struct rd {
    const u8 *p;
    u64 size;
    bool big;
} rd;

static bool rd_u16(const rd *r, u64 at, u32 *v) {
    if (at > r->size || r->size - at < 2u)
        return false;
    *v = r->big ? ((u32)r->p[at] << 8) | r->p[at + 1] : ((u32)r->p[at + 1] << 8) | r->p[at];
    return true;
}

static bool rd_u32(const rd *r, u64 at, u64 *v) {
    if (at > r->size || r->size - at < 4u)
        return false;
    const u8 *b = r->p + at;
    *v = r->big ? ((u64)b[0] << 24) | ((u64)b[1] << 16) | ((u64)b[2] << 8) | b[3]
                : ((u64)b[3] << 24) | ((u64)b[2] << 16) | ((u64)b[1] << 8) | b[0];
    return true;
}

/* `t[0, size)` is the TIFF block (the bytes after "Exif\0\0"). */
static u32 tiff_orientation(const u8 *t, u64 size) {
    if (size < 8u)
        return 1u;
    rd r = {t, size, false};
    if (t[0] == 'M' && t[1] == 'M')
        r.big = true;
    else if (!(t[0] == 'I' && t[1] == 'I'))
        return 1u;
    u32 magic = 0;
    u64 ifd = 0;
    if (!rd_u16(&r, 2, &magic) || magic != 42u || !rd_u32(&r, 4, &ifd))
        return 1u;
    u32 n = 0;
    if (ifd > size || !rd_u16(&r, ifd, &n))
        return 1u;
    u64 at = ifd + 2u;
    for (u32 i = 0; i < n; ++i, at += 12u) {
        if (at > size || size - at < 12u) /* the entry is not all in the block */
            return 1u;
        u32 tag = 0, type = 0, v = 0;
        u64 count = 0;
        (void)rd_u16(&r, at, &tag);
        if (tag != 0x0112u)
            continue;
        (void)rd_u16(&r, at + 2u, &type);
        (void)rd_u32(&r, at + 4u, &count);
        if (type != 3u || count != 1u) /* SHORT, one value; it sits in the entry itself */
            return 1u;
        (void)rd_u16(&r, at + 8u, &v);
        return v >= 1u && v <= 8u ? v : 1u;
    }
    return 1u;
}

u32 de__image_exif_orientation(const u8 *p, u64 size) {
    if (p == NULL || size < 4u || p[0] != 0xFF || p[1] != 0xD8)
        return 1u;
    u64 at = 2;
    while (at + 4u <= size) {
        if (p[at] != 0xFF)
            return 1u;
        u8 m = p[at + 1];
        if (m == 0xFF) { /* fill byte */
            at += 1u;
            continue;
        }
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) { /* markers without a length */
            at += 2u;
            continue;
        }
        if (m == 0xD9 || m == 0xDA) /* EOI, SOS: the metadata is before the scan */
            return 1u;
        u64 len = ((u64)p[at + 2] << 8) | p[at + 3];
        if (len < 2u || len > size - at - 2u) /* the segment must fit in the file */
            return 1u;
        if (m == 0xE1 && len >= 2u + 6u + 8u && memcmp(p + at + 4, "Exif\0\0", 6) == 0)
            return tiff_orientation(p + at + 10, len - 2u - 6u);
        at += 2u + len;
    }
    return 1u;
}

void de__image_orient(const u8 *src, u32 sw, u32 sh, u32 orientation, u8 *dst) {
    if (orientation < 1u || orientation > 8u)
        orientation = 1u;
    u32 dw = orientation >= 5u ? sh : sw;
    u32 dh = orientation >= 5u ? sw : sh;
    for (u32 y = 0; y < dh; ++y) {
        for (u32 x = 0; x < dw; ++x) {
            u32 sx, sy; /* the source texel that lands on (x, y) */
            switch (orientation) {
            case 2: sx = sw - 1u - x; sy = y; break;
            case 3: sx = sw - 1u - x; sy = sh - 1u - y; break;
            case 4: sx = x; sy = sh - 1u - y; break;
            case 5: sx = y; sy = x; break;
            case 6: sx = y; sy = sh - 1u - x; break;
            case 7: sx = sw - 1u - y; sy = sh - 1u - x; break;
            case 8: sx = sw - 1u - y; sy = x; break;
            default: sx = x; sy = y; break;
            }
            memcpy(dst + ((u64)y * dw + x) * 4u, src + ((u64)sy * sw + sx) * 4u, 4u);
        }
    }
}
