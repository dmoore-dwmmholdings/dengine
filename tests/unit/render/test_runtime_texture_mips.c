/*
 * test_runtime_texture_mips.c: the CPU mip chain of runtime textures (DENG-1116;
 * src/render/loaders/runtime_texture_mips.c). Executable test_render_runtime_texture_mips, CTest
 * names render_runtime_texture_mips.mips.<test>. Pure: no device, no renderer.
 *
 *   level_count        de__mip_count: 1x1, 2x1, power-of-two, non-power-of-two and odd sizes,
 *                      the largest texture
 *   level_sizes        de__mip_level_size: max(1, floor(size / 2)) per level, down to 1x1,
 *                      for square, wide, tall and odd sizes
 *   box_even           a 4x4 R8 level averages each 2x2 block (rounded to nearest)
 *   box_odd            a 3x3 and a 5x1 level: the last texel takes the extra source texel
 *   box_channels       RGBA8 and RG8 average every channel on its own; the pitch is honoured
 *   box_srgb           sRGB colour averages in linear light, alpha as stored
 *   chain_to_1x1       a whole chain of an odd size ends at one texel: the mean of the image
 *   region_rebuild     DENG-1131: rebuilding only the dirty box of each level equals a full
 *                      rebuild, on random data, odd and non-power-of-two sizes, sRGB
 */
#include "de_test.h"

#include <dengine/de_base.h>

#include "render/loaders/runtime_texture_mips.h"

#include <stdlib.h>
#include <string.h>

static u32 sz(u32 w, u32 h, u32 l, bool want_w) {
    u32 lw, lh;
    de__mip_level_size(w, h, l, &lw, &lh);
    return want_w ? lw : lh;
}

TEST(mips, level_count) {
    EXPECT_EQ(de__mip_count(1, 1), 1u);
    EXPECT_EQ(de__mip_count(2, 1), 2u);
    EXPECT_EQ(de__mip_count(1, 2), 2u);
    EXPECT_EQ(de__mip_count(2, 2), 2u);
    EXPECT_EQ(de__mip_count(4, 4), 3u);
    EXPECT_EQ(de__mip_count(256, 256), 9u);
    EXPECT_EQ(de__mip_count(256, 16), 9u); /* the larger side counts */
    EXPECT_EQ(de__mip_count(3, 3), 2u);    /* 3 -> 1 */
    EXPECT_EQ(de__mip_count(5, 3), 3u);    /* 5x3 -> 2x1 -> 1x1 */
    EXPECT_EQ(de__mip_count(100, 37), 7u); /* 100 -> 50 -> 25 -> 12 -> 6 -> 3 -> 1 */
    EXPECT_EQ(de__mip_count(1023, 1), 10u);
    EXPECT_EQ(de__mip_count(16384, 16384), 15u);
}

TEST(mips, level_sizes) {
    /* 100x37: 100x37, 50x18, 25x9, 12x4, 6x2, 3x1, 1x1 */
    const u32 w[] = {100, 50, 25, 12, 6, 3, 1};
    const u32 h[] = {37, 18, 9, 4, 2, 1, 1};
    for (u32 l = 0; l < de__mip_count(100, 37); ++l) {
        EXPECT_EQ(sz(100, 37, l, true), w[l]);
        EXPECT_EQ(sz(100, 37, l, false), h[l]);
    }
    EXPECT_EQ(sz(1, 1, 0, true), 1u);
    EXPECT_EQ(sz(8, 2, 1, true), 4u);
    EXPECT_EQ(sz(8, 2, 1, false), 1u);
    EXPECT_EQ(sz(8, 2, 3, true), 1u);
    EXPECT_EQ(sz(8, 2, 3, false), 1u);
    /* The last level of every size is 1x1. */
    const u32 sizes[][2] = {{1, 1}, {7, 5}, {64, 64}, {129, 3}, {1, 4097}};
    for (u32 i = 0; i < 5; ++i) {
        const u32 last = de__mip_count(sizes[i][0], sizes[i][1]) - 1u;
        EXPECT_EQ(sz(sizes[i][0], sizes[i][1], last, true), 1u);
        EXPECT_EQ(sz(sizes[i][0], sizes[i][1], last, false), 1u);
    }
}

TEST(mips, box_even) {
    /* 4x4 R8, tight rows. */
    const u8 src[16] = {0,  4,  10, 10, /**/ 4,  8,  20, 30, /**/
                        100, 100, 255, 255, /**/ 100, 101, 255, 254};
    u8 dst[4] = {0};
    de__mip_downsample(1, false, src, 4, 4, 4, dst, 2, 2, 2);
    EXPECT_EQ(dst[0], 4u);   /* (0+4+4+8)/4 = 4 */
    EXPECT_EQ(dst[1], 18u);  /* (10+10+20+30)/4 = 17.5 -> 18 */
    EXPECT_EQ(dst[2], 100u); /* (100+100+100+101)/4 = 100.25 */
    EXPECT_EQ(dst[3], 255u); /* (255+255+255+254)/4 = 254.75 */
}

TEST(mips, box_odd) {
    /* 3x3 -> 1x1: the mean of all nine texels (0..8 -> 4). */
    const u8 s3[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    u8 d1 = 99;
    de__mip_downsample(1, false, s3, 3, 3, 3, &d1, 1, 1, 1);
    EXPECT_EQ(d1, 4u);
    /* 5x1 -> 2x1: [0,3) and [2,5): (0+10+20)/3 = 10, (20+30+40)/3 = 30. */
    const u8 s5[5] = {0, 10, 20, 30, 40};
    u8 d2[2] = {0};
    de__mip_downsample(1, false, s5, 5, 1, 5, d2, 2, 1, 2);
    EXPECT_EQ(d2[0], 10u);
    EXPECT_EQ(d2[1], 30u);
    /* 1x3 -> 1x1 (a column) and 3x1 -> 1x1 (a row). */
    const u8 col[3] = {30, 60, 90};
    de__mip_downsample(1, false, col, 1, 3, 1, &d1, 1, 1, 1);
    EXPECT_EQ(d1, 60u);
    /* 2x1 -> 1x1: just the pair. */
    const u8 pair[2] = {1, 2};
    de__mip_downsample(1, false, pair, 2, 1, 2, &d1, 1, 1, 1);
    EXPECT_EQ(d1, 2u); /* 1.5 rounds up */
    /* 1x1 -> 1x1 copies. */
    const u8 one = 77;
    de__mip_downsample(1, false, &one, 1, 1, 1, &d1, 1, 1, 1);
    EXPECT_EQ(d1, 77u);
}

TEST(mips, box_channels) {
    /* 2x2 RGBA8 UNORM with a 16-byte source pitch (padded), a 8-byte destination pitch. */
    u8 src[32];
    memset(src, 0xEE, sizeof src);
    const u8 px[4][4] = {{0, 100, 200, 255}, {4, 100, 0, 255}, {8, 100, 0, 0}, {8, 100, 0, 1}};
    memcpy(src + 0, px[0], 4);
    memcpy(src + 4, px[1], 4);
    memcpy(src + 16, px[2], 4);
    memcpy(src + 20, px[3], 4);
    u8 dst[8];
    memset(dst, 0x55, sizeof dst);
    de__mip_downsample(4, false, src, 2, 2, 16, dst, 1, 1, 8);
    EXPECT_EQ(dst[0], 5u);   /* (0+4+8+8)/4 = 5 */
    EXPECT_EQ(dst[1], 100u);
    EXPECT_EQ(dst[2], 50u);  /* 200/4 */
    EXPECT_EQ(dst[3], 128u); /* 511/4 = 127.75 */
    EXPECT_EQ(dst[4], 0x55u); /* nothing past the texel */
    /* RG8: two independent channels. */
    const u8 rg[8] = {10, 200, 20, 100, 30, 0, 40, 100};
    u8 o[2] = {0};
    de__mip_downsample(2, false, rg, 2, 2, 4, o, 1, 1, 2);
    EXPECT_EQ(o[0], 25u);
    EXPECT_EQ(o[1], 100u);
}

TEST(mips, box_srgb) {
    /* Black and white average to linear 0.5, which is sRGB 188, not the stored mean 128. */
    const u8 src[16] = {0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 255};
    u8 d[4] = {0};
    de__mip_downsample(4, true, src, 2, 2, 8, d, 1, 1, 4);
    EXPECT_TRUE(d[0] >= 187u && d[0] <= 189u);
    EXPECT_EQ(d[0], d[1]);
    EXPECT_EQ(d[1], d[2]);
    EXPECT_EQ(d[3], 255u);
    /* The same data as UNORM averages as stored. */
    de__mip_downsample(4, false, src, 2, 2, 8, d, 1, 1, 4);
    EXPECT_EQ(d[0], 128u);
    /* Alpha is not gamma coded: 0 and 255 give 128 in both. */
    const u8 a[8] = {9, 9, 9, 0, 9, 9, 9, 255};
    de__mip_downsample(4, true, a, 2, 1, 8, d, 1, 1, 4);
    EXPECT_EQ(d[3], 128u);
    EXPECT_EQ(d[0], 9u); /* a flat colour stays itself */
    /* The ends are exact. */
    const u8 w[4] = {255, 255, 255, 255};
    de__mip_downsample(4, true, w, 1, 1, 4, d, 1, 1, 4);
    EXPECT_EQ(d[0], 255u);
}

TEST(mips, chain_to_1x1) {
    /* A 5x3 R8 image whose texels are all 40 stays 40 on every level; a gradient ends at its
     * mean, within one step per level of rounding. */
    enum { W = 5, H = 3 };
    u8 lv[3][W * H];
    memset(lv[0], 40, sizeof lv[0]);
    u32 w = W, h = H;
    for (u32 l = 1; l < de__mip_count(W, H); ++l) {
        u32 nw, nh;
        de__mip_level_size(W, H, l, &nw, &nh);
        de__mip_downsample(1, false, lv[(l - 1) % 3], w, h, w, lv[l % 3], nw, nh, nw);
        w = nw;
        h = nh;
        for (u32 i = 0; i < nw * nh; ++i)
            EXPECT_EQ(lv[l % 3][i], 40u);
    }
    EXPECT_EQ(w, 1u);
    EXPECT_EQ(h, 1u);
    for (u32 i = 0; i < W * H; ++i)
        lv[0][i] = (u8)(i * 10u); /* 0..140, mean 70 */
    w = W;
    h = H;
    for (u32 l = 1; l < de__mip_count(W, H); ++l) {
        u32 nw, nh;
        de__mip_level_size(W, H, l, &nw, &nh);
        de__mip_downsample(1, false, lv[(l - 1) % 3], w, h, w, lv[l % 3], nw, nh, nw);
        w = nw;
        h = nh;
    }
    const u32 last = (de__mip_count(W, H) - 1u) % 3u;
    EXPECT_TRUE(lv[last][0] >= 65u && lv[last][0] <= 75u);
}

/* DENG-1131: a chain in one buffer (tight pitches), rebuilt in full or from a dirty box. */
static u32 g_rng = 12345u;
static u32 rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static size_t chain_bytes(u32 W, u32 H, u32 texel) {
    size_t n = 0;
    for (u32 l = 0; l < de__mip_count(W, H); ++l) {
        u32 w, h;
        de__mip_level_size(W, H, l, &w, &h);
        n += (size_t)w * h * texel;
    }
    return n;
}

/* box == NULL: full rebuild; else only the dirty box of mip 0 (x, y, w, h). */
static void chain_build(u8 *buf, u32 W, u32 H, u32 texel, bool srgb, const u32 *box) {
    u32 x = 0, y = 0, bw = 0, bh = 0;
    if (box != NULL) {
        x = box[0];
        y = box[1];
        bw = box[2];
        bh = box[3];
    }
    size_t off = 0;
    u32 sw, sh;
    de__mip_level_size(W, H, 0, &sw, &sh);
    for (u32 l = 1; l < de__mip_count(W, H); ++l) {
        u32 dw, dh;
        de__mip_level_size(W, H, l, &dw, &dh);
        const size_t doff = off + (size_t)sw * sh * texel;
        if (box == NULL) {
            de__mip_downsample(texel, srgb, buf + off, sw, sh, sw * texel, buf + doff, dw, dh,
                               dw * texel);
        } else {
            de__mip_dirty_box(&x, &y, &bw, &bh, sw, sh, dw, dh);
            EXPECT_TRUE(bw >= 1u && bh >= 1u && x + bw <= dw && y + bh <= dh);
            de__mip_downsample_rect(texel, srgb, buf + off, sw, sh, sw * texel, buf + doff, dw, dh,
                                    dw * texel, x, y, bw, bh);
        }
        off = doff;
        sw = dw;
        sh = dh;
    }
}

TEST(mips, region_rebuild) {
    static const u32 sizes[][2] = {{1, 1},  {2, 1},  {1, 9},   {3, 3},   {7, 5},   {13, 13},
                                   {33, 17}, {64, 64}, {255, 3}, {100, 37}, {129, 130}};
    static const u32 texels[] = {1, 2, 4, 4};
    static const bool srgbs[] = {false, false, false, true};
    for (u32 si = 0; si < sizeof sizes / sizeof sizes[0]; ++si) {
        const u32 W = sizes[si][0], H = sizes[si][1];
        for (u32 ti = 0; ti < 4; ++ti) {
            const u32 texel = texels[ti];
            const size_t n = chain_bytes(W, H, texel);
            u8 *a = (u8 *)malloc(n), *b = (u8 *)malloc(n);
            ASSERT_TRUE(a != NULL && b != NULL);
            for (size_t i = 0; i < (size_t)W * H * texel; ++i)
                a[i] = (u8)rnd();
            chain_build(a, W, H, texel, srgbs[ti], NULL);
            for (u32 iter = 0; iter < 24; ++iter) {
                u32 box[4];
                box[0] = rnd() % W;
                box[1] = rnd() % H;
                box[2] = 1u + rnd() % (W - box[0]);
                box[3] = 1u + rnd() % (H - box[1]);
                if (iter == 0) { /* the last texel only */
                    box[0] = W - 1u;
                    box[1] = H - 1u;
                    box[2] = box[3] = 1u;
                }
                for (u32 j = 0; j < box[3]; ++j)
                    for (u32 i = 0; i < box[2] * texel; ++i)
                        a[(size_t)(box[1] + j) * W * texel + (size_t)box[0] * texel + i] =
                            (u8)rnd();
                memcpy(b, a, n);
                chain_build(a, W, H, texel, srgbs[ti], box); /* region rebuild */
                /* the reference: a full rebuild from the same mip 0 */
                chain_build(b, W, H, texel, srgbs[ti], NULL);
                EXPECT_TRUE(memcmp(a, b, n) == 0);
            }
            free(a);
            free(b);
        }
    }
}
