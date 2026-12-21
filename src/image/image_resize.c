/* image_resize.c — area-average shrinking and mip chains for runtime images (DENG-936).
 *
 * The filter is an exact box coverage: every destination texel is the area-weighted average of
 * the source texels under it. It works in the linear space of a de__image_lut (linear light for
 * sRGB), with colour weighted by alpha so transparent texels do not bleed their colour into
 * opaque ones; a destination texel whose sources are all fully transparent keeps their plain
 * average colour. Source rows stream through once: each source row adds to at most two
 * destination rows (the scale is >= 1), so only three float rows are kept. */
#include "image/image_internal.h"

#include <math.h>
#include <string.h>

/* Per destination texel: colour * alpha (3), alpha, plain colour (3), padding. */
enum { ACC = 8 };

static float srgb_to_linear(float c) {
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static float linear_to_srgb(float l) {
    return l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
}

void de__image_lut_init(de__image_lut *lut, bool linear) {
    for (u32 k = 0; k < 256u; ++k) {
        float c = (float)k / 255.0f;
        lut->to_lin[k] = linear ? c : srgb_to_linear(c);
    }
    for (u32 i = 0; i <= DE__IMAGE_LUT_N; ++i) {
        float l = (float)i / (float)DE__IMAGE_LUT_N;
        float c = linear ? l : linear_to_srgb(l);
        float v = c * 255.0f + 0.5f;
        lut->from_lin[i] = v <= 0.0f ? 0u : v >= 255.0f ? 255u : (u8)v;
    }
}

static inline u8 enc(const de__image_lut *lut, float l) {
    if (!(l > 0.0f)) /* also NaN */
        return lut->from_lin[0];
    if (l >= 1.0f)
        return lut->from_lin[DE__IMAGE_LUT_N];
    return lut->from_lin[(u32)(l * (float)DE__IMAGE_LUT_N + 0.5f)];
}

static inline u8 enc_alpha(float a) {
    float v = a * 255.0f + 0.5f;
    return !(v > 0.0f) ? 0u : v >= 255.0f ? 255u : (u8)v;
}

/* Writes one destination texel from its accumulated sums (weights total 1). */
static inline void emit(const float *s, const de__image_lut *lut, u8 *out) {
    float a = s[3];
    if (a > 1e-6f) {
        float inv = 1.0f / a;
        out[0] = enc(lut, s[0] * inv);
        out[1] = enc(lut, s[1] * inv);
        out[2] = enc(lut, s[2] * inv);
    } else {
        out[0] = enc(lut, s[4]);
        out[1] = enc(lut, s[5]);
        out[2] = enc(lut, s[6]);
    }
    out[3] = enc_alpha(a);
}

/* Exact 2x reduction: each destination texel averages a 2x2 block. */
static void half_2x2(const u8 *src, u64 spitch, u8 *dst, u32 dw, u32 dh, u64 dpitch,
                     const de__image_lut *lut) {
    const float *L = lut->to_lin;
    for (u32 y = 0; y < dh; ++y) {
        const u8 *r0 = src + (u64)(2u * y) * spitch;
        const u8 *r1 = r0 + spitch;
        u8 *o = dst + (u64)y * dpitch;
        for (u32 x = 0; x < dw; ++x) {
            const u8 *p[4] = {r0 + 8u * x, r0 + 8u * x + 4u, r1 + 8u * x, r1 + 8u * x + 4u};
            float s[ACC] = {0};
            for (int k = 0; k < 4; ++k) {
                float a = (float)p[k][3] * (0.25f / 255.0f);
                float c0 = L[p[k][0]], c1 = L[p[k][1]], c2 = L[p[k][2]];
                s[0] += c0 * a;
                s[1] += c1 * a;
                s[2] += c2 * a;
                s[3] += a;
                s[4] += c0 * 0.25f;
                s[5] += c1 * 0.25f;
                s[6] += c2 * 0.25f;
            }
            emit(s, lut, o + 4u * x);
        }
    }
}

/* Source texel i of a span of n source texels shrunk to m covers [i*m, (i+1)*m) in units where
 * a destination texel is n wide: it adds to destination j0 with weight w0 and, when it straddles
 * a boundary, to j0 + 1 with weight w1 (weights already divided by n). */
typedef struct span {
    u32 j0;
    float w0, w1;
} span;

static void span_of(u64 i, u64 n, u64 m, span *s) {
    u64 lo = i * m, hi = lo + m;
    u64 j0 = lo / n;
    u64 b = (j0 + 1u) * n;
    s->j0 = (u32)j0;
    if (hi <= b) {
        s->w0 = (float)m / (float)n;
        s->w1 = 0.0f;
    } else {
        s->w0 = (float)(b - lo) / (float)n;
        s->w1 = (float)(hi - b) / (float)n;
    }
}

de_result de__image_resize(const u8 *src, u32 sw, u32 sh, u64 spitch, u8 *dst, u32 dw, u32 dh,
                           u64 dpitch, const de__image_lut *lut) {
    if (sw == 2u * dw && sh == 2u * dh) {
        half_2x2(src, spitch, dst, dw, dh, dpitch, lut);
        return DE_OK;
    }
    const de_allocator *a = de_heap_allocator();
    u64 row_floats = (u64)dw * ACC;
    u64 xs_bytes = (u64)sw * sizeof(span);
    u64 bytes = 3u * row_floats * sizeof(float) + xs_bytes;
    if (bytes > (u64)SIZE_MAX)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: resize scratch too large");
    u8 *mem = (u8 *)DE_ALLOC(a, (size_t)bytes, 16, DE_MEM_ASSET);
    if (mem == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory for %llu bytes of resize scratch",
                       (unsigned long long)bytes);
    float *h = (float *)mem;
    float *acc_lo = h + row_floats;
    float *acc_hi = acc_lo + row_floats;
    span *xs = (span *)(acc_hi + row_floats);
    for (u32 x = 0; x < sw; ++x)
        span_of(x, sw, dw, &xs[x]);
    memset(acc_lo, 0, (size_t)(2u * row_floats * sizeof(float)));

    const float *L = lut->to_lin;
    u32 row_lo = 0; /* destination row held in acc_lo; acc_hi holds row_lo + 1 */
    for (u32 y = 0; y < sh; ++y) {
        span ys;
        span_of(y, sh, dh, &ys);
        while (ys.j0 > row_lo) { /* advances by one at most, since sh >= dh */
            u8 *o = dst + (u64)row_lo * dpitch;
            for (u32 x = 0; x < dw; ++x)
                emit(acc_lo + (u64)x * ACC, lut, o + 4u * x);
            float *t = acc_lo;
            acc_lo = acc_hi;
            acc_hi = t;
            memset(acc_hi, 0, (size_t)(row_floats * sizeof(float)));
            ++row_lo;
        }
        /* Horizontal pass of this source row. */
        memset(h, 0, (size_t)(row_floats * sizeof(float)));
        const u8 *p = src + (u64)y * spitch;
        for (u32 x = 0; x < sw; ++x, p += 4) {
            float al = (float)p[3] * (1.0f / 255.0f);
            float c0 = L[p[0]], c1 = L[p[1]], c2 = L[p[2]];
            float v[7] = {c0 * al, c1 * al, c2 * al, al, c0, c1, c2};
            float *d0 = h + (u64)xs[x].j0 * ACC;
            float w0 = xs[x].w0;
            for (int k = 0; k < 7; ++k)
                d0[k] += v[k] * w0;
            if (xs[x].w1 > 0.0f) {
                float *d1 = d0 + ACC;
                float w1 = xs[x].w1;
                for (int k = 0; k < 7; ++k)
                    d1[k] += v[k] * w1;
            }
        }
        /* Vertical: into the destination rows this source row covers. */
        for (u64 i = 0; i < row_floats; ++i)
            acc_lo[i] += h[i] * ys.w0;
        if (ys.w1 > 0.0f)
            for (u64 i = 0; i < row_floats; ++i)
                acc_hi[i] += h[i] * ys.w1;
    }
    u8 *o = dst + (u64)row_lo * dpitch;
    for (u32 x = 0; x < dw; ++x)
        emit(acc_lo + (u64)x * ACC, lut, o + 4u * x);
    DE_FREE(a, mem, (size_t)bytes);
    return DE_OK;
}

void de__image_fit(u32 sw, u32 sh, u32 max_size, u32 *dw, u32 *dh) {
    u32 longest = sw > sh ? sw : sh;
    if (max_size == 0 || longest <= max_size) {
        *dw = sw;
        *dh = sh;
        return;
    }
    /* Round to nearest; the longer side is exactly max_size. */
    u64 w = ((u64)sw * max_size + longest / 2u) / longest;
    u64 h = ((u64)sh * max_size + longest / 2u) / longest;
    *dw = w ? (u32)w : 1u;
    *dh = h ? (u32)h : 1u;
}

bool de__image_has_alpha(const u8 *pixels, u64 texels) {
    /* ANDs blocks of 64 texels as little-endian u32s (alpha is the top byte), so the loop
     * vectorises and still stops early. */
    for (u64 i = 0; i < texels;) {
        const u64 end = texels - i > 64u ? i + 64u : texels;
        u32 all = 0xFFFFFFFFu;
        for (; i < end; ++i) {
            u32 t;
            memcpy(&t, pixels + 4u * i, sizeof t);
            all &= t;
        }
        if (all < 0xFF000000u)
            return true;
    }
    return false;
}

de_result de_image_downscale(const de_image *src, u32 max_size, const de_allocator *a,
                             de_image *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_downscale: NULL out");
    if (src == out) /* checked before `out` is cleared, so `src` keeps its pixels */
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_downscale: src and out are the same");
    memset(out, 0, sizeof *out);
    if (src == NULL || src->pixels == NULL || src->width == 0 || src->height == 0 || max_size == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_image_downscale: NULL or empty image, or max_size 0");
    if (a == NULL)
        a = de_heap_allocator();
    u32 dw, dh;
    de__image_fit(src->width, src->height, max_size, &dw, &dh);
    u64 size = (u64)dw * dh * 4u;
    if (size > (u64)SIZE_MAX)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_image_downscale: image too large");
    u8 *px = (u8 *)DE_ALLOC(a, (size_t)size, 16, DE_MEM_ASSET);
    if (px == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_image_downscale: no memory for %ux%u", dw, dh);
    if (dw == src->width && dh == src->height) {
        memcpy(px, src->pixels, (size_t)size);
    } else {
        de__image_lut *lut = DE_NEW(de_heap_allocator(), de__image_lut, DE_MEM_ASSET);
        if (lut == NULL) {
            DE_FREE(a, px, (size_t)size);
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_image_downscale: no memory");
        }
        de__image_lut_init(lut, false);
        de_result r = de__image_resize(src->pixels, src->width, src->height, (u64)src->width * 4u,
                                       px, dw, dh, (u64)dw * 4u, lut);
        DE_FREE(de_heap_allocator(), lut, sizeof *lut);
        if (r != DE_OK) {
            DE_FREE(a, px, (size_t)size);
            return r;
        }
    }
    out->width = dw;
    out->height = dh;
    out->source_width = src->source_width ? src->source_width : src->width;
    out->source_height = src->source_height ? src->source_height : src->height;
    out->format = src->format;
    out->has_alpha = src->has_alpha && de__image_has_alpha(px, (u64)dw * dh);
    out->pixels = px;
    out->size = size;
    out->allocator = a;
    return DE_OK;
}

/* ---- Mip chains -------------------------------------------------------------------------- */

u32 de__image_mip_count(u32 w, u32 h) {
    u32 longest = w > h ? w : h;
    u32 n = 1;
    while (longest > 1u && n < DE_GPU_MAX_MIPS) {
        longest >>= 1;
        ++n;
    }
    return n;
}

de_result de__image_mip_layout(u32 w, u32 h, u32 mip_count, de__image_mip *mips, u64 *total) {
    u64 at = 0;
    for (u32 m = 0; m < mip_count; ++m) {
        u32 mw = w >> m, mh = h >> m;
        mw = mw ? mw : 1u;
        mh = mh ? mh : 1u;
        u64 pitch = ((u64)mw * 4u + (DE__IMAGE_ROW_ALIGN - 1u)) & ~(u64)(DE__IMAGE_ROW_ALIGN - 1u);
        if (pitch > 0xFFFFFFFFull)
            return DE_FAIL(DE_ERR_UNSUPPORTED, "image: %ux%u is too large to upload", w, h);
        at = (at + (DE__IMAGE_MIP_ALIGN - 1u)) & ~(u64)(DE__IMAGE_MIP_ALIGN - 1u);
        u64 size = pitch * mh; /* < 2^32 * 2^32 cannot happen: mh < 2^32, pitch < 2^33 */
        if (size / mh != pitch || at > UINT64_MAX - size)
            return DE_FAIL(DE_ERR_UNSUPPORTED, "image: %ux%u is too large to upload", w, h);
        mips[m] = (de__image_mip){at, mw, mh, (u32)pitch, size};
        at += size;
    }
    *total = at;
    return DE_OK;
}

de_result de__image_write_mips(const de_image *img, bool linear, u32 mip_count,
                               const de__image_mip *mips, u8 *dst) {
    const u64 tight = (u64)img->width * 4u;
    for (u32 y = 0; y < img->height; ++y)
        memcpy(dst + mips[0].offset + (u64)y * mips[0].row_pitch, img->pixels + (u64)y * tight,
               (size_t)tight);
    if (mip_count <= 1u)
        return DE_OK;
    de__image_lut *lut = DE_NEW(de_heap_allocator(), de__image_lut, DE_MEM_ASSET);
    if (lut == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "image: no memory for the mip tables");
    de__image_lut_init(lut, linear);
    de_result r = DE_OK;
    for (u32 m = 1; m < mip_count && r == DE_OK; ++m) {
        const de__image_mip *s = &mips[m - 1u], *d = &mips[m];
        r = de__image_resize(dst + s->offset, s->width, s->height, s->row_pitch, dst + d->offset,
                             d->width, d->height, d->row_pitch, lut);
    }
    DE_FREE(de_heap_allocator(), lut, sizeof *lut);
    return r;
}
