/* runtime_texture_mips.c: the CPU mip chain of runtime textures (DENG-1116). See the header. */

#include "render/loaders/runtime_texture_mips.h"

#include <math.h>

u32 de__mip_count(u32 width, u32 height) {
    u32 n = 1u;
    u32 m = width > height ? width : height;
    while (m > 1u) {
        m >>= 1;
        ++n;
    }
    return n;
}

void de__mip_level_size(u32 width, u32 height, u32 level, u32 *out_w, u32 *out_h) {
    u32 w = width >> (level < 31u ? level : 31u);
    u32 h = height >> (level < 31u ? level : 31u);
    if (out_w != NULL)
        *out_w = w != 0u ? w : 1u;
    if (out_h != NULL)
        *out_h = h != 0u ? h : 1u;
}

/* sRGB byte <-> linear float, built once (a table of 256 floats; the build is idempotent). */
static float g_srgb_to_lin[256];
static bool g_srgb_ready;

static void srgb_init(void) {
    if (g_srgb_ready)
        return;
    for (u32 i = 0; i < 256u; ++i) {
        const float c = (float)i / 255.0f;
        g_srgb_to_lin[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    }
    g_srgb_ready = true;
}

static u8 lin_to_srgb(float l) {
    if (l <= 0.0f)
        return 0u;
    if (l >= 1.0f)
        return 255u;
    const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
    const float v = c * 255.0f + 0.5f;
    return v >= 255.0f ? 255u : (u8)v;
}

/* The source range of destination index `i`: [floor(i * s / d), max(first + 1, ceil((i+1) * s / d))). */
static void span(u32 i, u32 s, u32 d, u32 *first, u32 *end) {
    const u64 a = ((u64)i * s) / d;
    u64 b = (((u64)i + 1u) * s + d - 1u) / d;
    if (b < a + 1u)
        b = a + 1u;
    if (b > s)
        b = s;
    *first = (u32)a;
    *end = (u32)b;
}

void de__mip_downsample_rect(u32 texel, bool srgb, const u8 *src, u32 sw, u32 sh, u32 spitch,
                             u8 *dst, u32 dw, u32 dh, u32 dpitch, u32 rx, u32 ry, u32 rw,
                             u32 rh) {
    if (src == NULL || dst == NULL || texel == 0u || texel > 4u || sw == 0u || sh == 0u ||
        dw == 0u || dh == 0u || rx >= dw || ry >= dh)
        return;
    const u32 ex = (u64)rx + rw > dw ? dw : rx + rw;
    const u32 ey = (u64)ry + rh > dh ? dh : ry + rh;
    const bool lin = srgb && texel == 4u;
    if (lin)
        srgb_init();
    for (u32 y = ry; y < ey; ++y) {
        u32 y0, y1;
        span(y, sh, dh, &y0, &y1);
        for (u32 x = rx; x < ex; ++x) {
            u32 x0, x1;
            span(x, sw, dw, &x0, &x1);
            const u32 n = (x1 - x0) * (y1 - y0);
            for (u32 c = 0; c < texel; ++c) {
                if (lin && c < 3u) {
                    float sum = 0.0f;
                    for (u32 j = y0; j < y1; ++j)
                        for (u32 i = x0; i < x1; ++i)
                            sum += g_srgb_to_lin[src[(size_t)j * spitch + (size_t)i * texel + c]];
                    dst[(size_t)y * dpitch + (size_t)x * texel + c] = lin_to_srgb(sum / (float)n);
                } else {
                    u64 sum = 0u;
                    for (u32 j = y0; j < y1; ++j)
                        for (u32 i = x0; i < x1; ++i)
                            sum += src[(size_t)j * spitch + (size_t)i * texel + c];
                    dst[(size_t)y * dpitch + (size_t)x * texel + c] = (u8)((sum + n / 2u) / n);
                }
            }
        }
    }
}

void de__mip_downsample(u32 texel, bool srgb, const u8 *src, u32 sw, u32 sh, u32 spitch, u8 *dst,
                        u32 dw, u32 dh, u32 dpitch) {
    de__mip_downsample_rect(texel, srgb, src, sw, sh, spitch, dst, dw, dh, dpitch, 0u, 0u, dw, dh);
}

void de__mip_dirty_box(u32 *x, u32 *y, u32 *w, u32 *h, u32 sw, u32 sh, u32 dw, u32 dh) {
    const u64 x0 = ((u64)*x * dw) / sw, y0 = ((u64)*y * dh) / sh;
    u64 x1 = (((u64)*x + *w) * dw + sw - 1u) / sw, y1 = (((u64)*y + *h) * dh + sh - 1u) / sh;
    x1 = x1 > dw ? dw : x1;
    y1 = y1 > dh ? dh : y1;
    *x = (u32)x0;
    *y = (u32)y0;
    *w = (u32)(x1 > x0 ? x1 - x0 : 1u);
    *h = (u32)(y1 > y0 ? y1 - y0 : 1u);
}
