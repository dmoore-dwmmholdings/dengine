/* image_decode.c — PNG and JPEG decode for untrusted runtime input (DENG-936, PFL-R87).
 *
 * Decoding is stb_image, the decoder the cooker uses (tools/cook/importers/texture/
 * texture_decode.c), with the same hardening (DENG-106): the header is read first and the size
 * checked before anything large is allocated, every PNG chunk must fit in the file, and the
 * decoded size must match the header. The runtime cannot include the cooker, so the checks are
 * repeated here with configurable limits. stb_image keeps no global state that we change (we
 * never call its stbi_set_* functions) and its failure reason is thread-local in C11, so several
 * threads can decode at once. */
#include "image/image_internal.h"

#include <dengine/de_platform.h>

#include <limits.h>
#include <stb_image.h>
#include <string.h>

typedef struct limits {
    u64 max_input;
    u32 max_dim;
    u64 max_decoded;
} limits;

static limits resolve(const de_image_limits *l) {
    limits r = {DE_IMAGE_DEFAULT_MAX_INPUT_BYTES, DE_IMAGE_DEFAULT_MAX_DIMENSION,
                DE_IMAGE_DEFAULT_MAX_DECODED_BYTES};
    if (l != NULL) {
        if (l->max_input_bytes)
            r.max_input = l->max_input_bytes;
        if (l->max_dimension)
            r.max_dim = l->max_dimension;
        if (l->max_decoded_bytes)
            r.max_decoded = l->max_decoded_bytes;
    }
    return r;
}

de_image_format de_image_sniff(const void *data, u64 size) {
    static const u8 png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const u8 *p = (const u8 *)data;
    if (p == NULL)
        return DE_IMAGE_FORMAT_UNKNOWN;
    if (size >= 8u && memcmp(p, png, 8) == 0)
        return DE_IMAGE_FORMAT_PNG;
    if (size >= 3u && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF)
        return DE_IMAGE_FORMAT_JPEG;
    return DE_IMAGE_FORMAT_UNKNOWN;
}

/* stb_image grows its IDAT buffer to the length a chunk header claims before it reads the chunk,
 * so a 100-byte file could make it allocate up to 1 GiB. Every chunk of the PNG must fit in what
 * is left of the file (DENG-106). */
static de_result png_chunks_fit(const u8 *p, u64 size) {
    u64 at = 8;               /* the signature */
    while (at + 8u <= size) { /* stb_image reads a chunk once its length and type are there */
        u64 len = ((u64)p[at] << 24) | ((u64)p[at + 1] << 16) | ((u64)p[at + 2] << 8) | p[at + 3];
        if (len > size - at - 8u)
            return DE_FAIL(DE_ERR_PARSE,
                           "image: a PNG chunk claims %llu bytes, more than the file has left",
                           (unsigned long long)len);
        if (memcmp(p + at + 4, "IEND", 4) == 0)
            break;
        at += 12u + len;
    }
    return DE_OK;
}

/* The size the file claims, read straight from the PNG IHDR or the first JPEG SOF marker, so that
 * a file over the limits gives DE_ERR_UNSUPPORTED even when stb_image would refuse its header
 * (stb_image gives up on images over 2^30 bytes). False when no size is found; stb_image then
 * reports the damage. */
static bool claimed_size(de_image_format fmt, const u8 *p, u64 size, u64 *w, u64 *h) {
    if (fmt == DE_IMAGE_FORMAT_PNG) {
        if (size < 24u || memcmp(p + 12, "IHDR", 4) != 0)
            return false;
        *w = ((u64)p[16] << 24) | ((u64)p[17] << 16) | ((u64)p[18] << 8) | p[19];
        *h = ((u64)p[20] << 24) | ((u64)p[21] << 16) | ((u64)p[22] << 8) | p[23];
        return true;
    }
    u64 at = 2; /* after SOI */
    while (at + 4u <= size) {
        if (p[at] != 0xFF)
            return false;
        u8 m = p[at + 1];
        if (m == 0xFF) { /* fill byte */
            at += 1u;
            continue;
        }
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) { /* markers without a length */
            at += 2u;
            continue;
        }
        if (m == 0xD9 || m == 0xDA) /* EOI, or SOS before any frame header */
            return false;
        u64 len = ((u64)p[at + 2] << 8) | p[at + 3];
        if (len < 2u)
            return false;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) { /* SOFn */
            if (at + 9u > size)
                return false;
            *h = ((u64)p[at + 5] << 8) | p[at + 6];
            *w = ((u64)p[at + 7] << 8) | p[at + 8];
            return true;
        }
        at += 2u + len;
    }
    return false;
}

/* Everything before the pixels: input size, signature, header, limits. */
static de_result check_header(const void *data, u64 size, const limits *l, de_image_info *info) {
    memset(info, 0, sizeof *info);
    if (size == 0)
        return DE_FAIL(DE_ERR_PARSE, "image: the input is empty");
    if (size > l->max_input)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "image: the input is %llu bytes, more than the limit of %llu",
                       (unsigned long long)size, (unsigned long long)l->max_input);
    if (size > (u64)INT_MAX)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "image: the input is larger than 2 GiB");
    de_image_format fmt = de_image_sniff(data, size);
    if (fmt == DE_IMAGE_FORMAT_UNKNOWN)
        return DE_FAIL(DE_ERR_PARSE, "image: not a PNG or JPEG file");
    const stbi_uc *p = (const stbi_uc *)data;
    int len = (int)size;
    if (fmt == DE_IMAGE_FORMAT_PNG)
        DE_TRY(png_chunks_fit(p, size));
    u64 cw = 0, ch = 0;
    if (claimed_size(fmt, p, size, &cw, &ch) &&
        (cw > l->max_dim || ch > l->max_dim ||
         cw * ch > l->max_decoded / 4u) /* no overflow: each < 2^32 */)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "image: the file claims %llux%llu, more than the limits allow (%u per side, "
                       "%llu bytes decoded)",
                       (unsigned long long)cw, (unsigned long long)ch, l->max_dim,
                       (unsigned long long)l->max_decoded);
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(p, len, &w, &h, &comp))
        return DE_FAIL(DE_ERR_PARSE, "image: damaged %s header (%s)",
                       fmt == DE_IMAGE_FORMAT_PNG ? "PNG" : "JPEG", stbi_failure_reason());
    if (w <= 0 || h <= 0)
        return DE_FAIL(DE_ERR_PARSE, "image: the image is empty (%dx%d)", w, h);
    if ((u32)w > l->max_dim || (u32)h > l->max_dim)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "image: %dx%d is larger than the limit of %u per side",
                       w, h, l->max_dim);
    u64 bytes = (u64)(u32)w * (u64)(u32)h * 4u; /* < 2^64: each side < 2^31 */
    if (bytes > l->max_decoded || bytes > (u64)SIZE_MAX)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "image: %dx%d needs %llu bytes decoded, more than the limit of %llu", w, h,
                       (unsigned long long)bytes, (unsigned long long)l->max_decoded);
    info->format = fmt;
    info->width = (u32)w;
    info->height = (u32)h;
    info->channels = comp >= 1 && comp <= 4 ? (u32)comp : 4u;
    info->sixteen_bit = fmt == DE_IMAGE_FORMAT_PNG && stbi_is_16_bit_from_memory(p, len) != 0;
    info->orientation = fmt == DE_IMAGE_FORMAT_JPEG ? de__image_exif_orientation(p, size) : 1u;
    return DE_OK;
}

de_result de_image_probe(const void *data, u64 size, const de_image_limits *limits_,
                         de_image_info *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_probe: NULL out");
    memset(out, 0, sizeof *out);
    if (data == NULL && size != 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_probe: NULL data");
    limits l = resolve(limits_);
    return check_header(data, size, &l, out);
}

de_result de_image_decode(const void *data, u64 size, const de_image_decode_desc *desc,
                          de_image *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_decode: NULL out");
    memset(out, 0, sizeof *out);
    if (data == NULL && size != 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_decode: NULL data");
    static const de_image_decode_desc zero = {0};
    if (desc == NULL)
        desc = &zero;
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    limits l = resolve(&desc->limits);
    de_image_info info;
    DE_TRY(check_header(data, size, &l, &info));

    int dw = 0, dh = 0, dc = 0;
    stbi_uc *px = stbi_load_from_memory((const stbi_uc *)data, (int)size, &dw, &dh, &dc, 4);
    if (px == NULL)
        return DE_FAIL(DE_ERR_PARSE, "image: decoding the %s failed (%s)",
                       info.format == DE_IMAGE_FORMAT_PNG ? "PNG" : "JPEG", stbi_failure_reason());
    if ((u32)dw != info.width || (u32)dh != info.height) {
        stbi_image_free(px);
        return DE_FAIL(DE_ERR_PARSE, "image: the decoded size differs from the header");
    }

    /* DENG-948: orient first (sizes swap for 5 to 8), then shrink. When the result is the same
     * size as the oriented image, the oriented texels go straight into the output. */
    u32 orient = desc->keep_orientation ? 1u : info.orientation;
    u32 sw = orient >= 5u ? info.height : info.width; /* the upright size */
    u32 sh = orient >= 5u ? info.width : info.height;
    u32 ow, oh;
    de__image_fit(sw, sh, desc->max_size, &ow, &oh);
    u64 osize = (u64)ow * oh * 4u;
    u8 *pixels = (u8 *)DE_ALLOC(a, (size_t)osize, 16, DE_MEM_ASSET);
    if (pixels == NULL) {
        stbi_image_free(px);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory for %ux%u RGBA8", ow, oh);
    }
    de_result r = DE_OK;
    const u8 *up = px; /* the upright image, sw x sh */
    u8 *tmp = NULL;
    u64 upsize = (u64)sw * sh * 4u;
    if (orient != 1u) {
        if (ow == sw && oh == sh) {
            de__image_orient(px, info.width, info.height, orient, pixels);
            up = NULL;
        } else {
            tmp = (u8 *)DE_ALLOC(de_heap_allocator(), (size_t)upsize, 16, DE_MEM_ASSET);
            if (tmp == NULL) {
                r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory to orient %ux%u", sw, sh);
            } else {
                de__image_orient(px, info.width, info.height, orient, tmp);
                up = tmp;
            }
        }
    }
    if (r != DE_OK) {
        /* fall through to the clean-up */
    } else if (up == NULL) {
        /* already written */
    } else if (ow == sw && oh == sh) {
        memcpy(pixels, up, (size_t)osize);
    } else {
        de__image_lut *lut = DE_NEW(de_heap_allocator(), de__image_lut, DE_MEM_ASSET);
        if (lut == NULL) {
            r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory for the resize tables");
        } else {
            de__image_lut_init(lut, false);
            r = de__image_resize(up, sw, sh, (u64)sw * 4u, pixels, ow, oh, (u64)ow * 4u, lut);
            DE_FREE(de_heap_allocator(), lut, sizeof *lut);
        }
    }
    if (tmp != NULL)
        DE_FREE(de_heap_allocator(), tmp, (size_t)upsize);
    stbi_image_free(px);
    if (r != DE_OK) {
        DE_FREE(a, pixels, (size_t)osize);
        return r;
    }
    out->width = ow;
    out->height = oh;
    out->source_width = info.width;
    out->source_height = info.height;
    out->format = info.format;
    out->orientation = orient;
    out->has_alpha =
        (info.channels == 2u || info.channels == 4u) && de__image_has_alpha(pixels, (u64)ow * oh);
    out->pixels = pixels;
    out->size = osize;
    out->allocator = a;
    return DE_OK;
}

de_result de_image_decode_file(const char *vpath, const de_image_decode_desc *desc, de_image *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_decode_file: NULL out");
    memset(out, 0, sizeof *out);
    if (vpath == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_decode_file: NULL path");
    limits l = resolve(desc ? &desc->limits : NULL);
    de_file *f = NULL;
    de_result r = de_file_open(vpath, DE_FILE_READ, &f);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "image: opening %s", vpath);
    u64 size = de_file_size(f);
    if (size == 0) {
        de_file_close(f);
        return DE_FAIL(DE_ERR_PARSE, "image: %s is empty", vpath);
    }
    if (size > l.max_input || size > (u64)SIZE_MAX) {
        de_file_close(f);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "image: %s is %llu bytes, more than the limit of %llu",
                       vpath, (unsigned long long)size, (unsigned long long)l.max_input);
    }
    const de_allocator *heap = de_heap_allocator();
    void *buf = DE_ALLOC(heap, (size_t)size, 16, DE_MEM_ASSET);
    if (buf == NULL) {
        de_file_close(f);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory to read %s", vpath);
    }
    u64 got = 0;
    r = de_file_read(f, buf, 0, size, &got);
    de_file_close(f);
    if (r == DE_OK && got != size)
        r = DE_FAIL(DE_ERR_IO, "image: %s changed size while it was read", vpath);
    if (r == DE_OK) {
        r = de_image_decode(buf, size, desc, out);
        if (r != DE_OK)
            r = DE_FAIL_WRAP(r, "image: %s", vpath);
    }
    DE_FREE(heap, buf, (size_t)size);
    return r;
}

void de_image_free(de_image *img) {
    if (img == NULL)
        return;
    if (img->pixels != NULL && img->allocator != NULL)
        DE_FREE(img->allocator, img->pixels, (size_t)img->size);
    memset(img, 0, sizeof *img);
}
