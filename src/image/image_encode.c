/* image_encode.c — PNG encode (DENG-989). Uses the vendored stb_image_write
 * (stbi_write_png_to_func), which keeps no per-call global state. We never change
 * stbi_write_png_compression_level, so concurrent calls are safe. The encoded bytes are copied
 * into a buffer from the caller's allocator; stb's own working memory uses the C heap. */
#include "image/image_internal.h"

#include <dengine/de_platform.h>

#include <limits.h>
#include <stb_image_write.h>
#include <string.h>

typedef struct sink {
    u8 *data;
    u64 size;
    bool failed;
    const de_allocator *a;
} sink;

/* stbi_write_png_to_func calls this once with the whole PNG. */
static void sink_write(void *ctx, void *data, int n) {
    sink *s = (sink *)ctx;
    if (s->failed || n <= 0)
        return;
    u8 *buf = (u8 *)DE_ALLOC(s->a, (size_t)s->size + (size_t)n, 16, DE_MEM_ASSET);
    if (buf == NULL) {
        s->failed = true;
        return;
    }
    if (s->size)
        memcpy(buf, s->data, (size_t)s->size);
    memcpy(buf + s->size, data, (size_t)n);
    if (s->data)
        DE_FREE(s->a, s->data, (size_t)s->size);
    s->data = buf;
    s->size += (u64)n;
}

de_result de_image_encode_png(const void *pixels, u32 width, u32 height, de_image_pixels fmt,
                              const de_image_encode_desc *desc, de_image_png *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_encode_png: NULL out");
    memset(out, 0, sizeof *out);
    if (pixels == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_encode_png: NULL pixels");
    if (fmt != DE_IMAGE_PIXELS_RGBA8 && fmt != DE_IMAGE_PIXELS_RGB8)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_encode_png: bad pixel format %d",
                       (int)fmt);
    if (width == 0 || height == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_encode_png: empty image (%u x %u)",
                       width, height);
    u64 bpp = fmt == DE_IMAGE_PIXELS_RGBA8 ? 4u : 3u;
    /* width and height are u32, so these products fit in u64 without overflow. */
    u64 tight = (u64)width * bpp;
    u64 pitch = tight;
    if (desc != NULL && desc->row_pitch != 0) {
        if (desc->row_pitch < tight)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_image_encode_png: row_pitch %llu is below the row size %llu",
                           (unsigned long long)desc->row_pitch, (unsigned long long)tight);
        pitch = desc->row_pitch;
    }
    /* stb_image_write does its size arithmetic in int. */
    if (pitch > (u64)INT_MAX || tight > (u64)INT_MAX || width > (u64)INT_MAX ||
        height > (u64)INT_MAX || pitch > DE_IMAGE_ENCODE_MAX_BYTES / height)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "de_image_encode_png: %u x %u is over the limit of %llu raw bytes", width,
                       height, (unsigned long long)DE_IMAGE_ENCODE_MAX_BYTES);
    sink s = {0};
    s.a = desc != NULL && desc->allocator != NULL ? desc->allocator : de_heap_allocator();
    int ok = stbi_write_png_to_func(sink_write, &s, (int)width, (int)height, (int)bpp, pixels,
                                    (int)pitch);
    if (!ok || s.failed || s.data == NULL) {
        if (s.data)
            DE_FREE(s.a, s.data, (size_t)s.size);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_image_encode_png: no memory to encode %u x %u",
                       width, height);
    }
    out->data = s.data;
    out->size = s.size;
    out->allocator = s.a;
    return DE_OK;
}

de_result de_image_encode_png_file(const char *vpath, const void *pixels, u32 width, u32 height,
                                   de_image_pixels fmt, const de_image_encode_desc *desc) {
    if (vpath == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_encode_png_file: NULL path");
    de_image_png png;
    de_result r = de_image_encode_png(pixels, width, height, fmt, desc, &png);
    if (r != DE_OK)
        return r;
    r = de_file_write_all_atomic(vpath, png.data, png.size);
    if (r != DE_OK)
        r = DE_FAIL_WRAP(r, "image: writing %s", vpath);
    de_image_png_free(&png);
    return r;
}

void de_image_png_free(de_image_png *png) {
    if (png == NULL)
        return;
    if (png->data != NULL && png->allocator != NULL)
        DE_FREE(png->allocator, png->data, (size_t)png->size);
    memset(png, 0, sizeof *png);
}
