/* test_image.c — runtime PNG/JPEG decode, limits, downscale and mip chains (DENG-936, PFL-R87).
 * Fixtures: tests/unit/image/data/, written by make_fixtures.py. Headless: no GPU device. */
#include "../de_test.h"

#include "image/image_internal.h"

#include <dengine/de_platform.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct blob {
    u8 *data;
    u64 size;
} blob;

static blob load(const char *name) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", DE_IMAGE_DATA_DIR, name);
    blob b = {0};
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return b;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b.data = (u8 *)malloc(n > 0 ? (size_t)n : 1u);
    b.size = n > 0 && fread(b.data, 1, (size_t)n, f) == (size_t)n ? (u64)n : 0u;
    fclose(f);
    return b;
}

static de_result decode_fixture(const char *name, const de_image_decode_desc *desc, de_image *out) {
    blob b = load(name);
    de_result r = b.size ? de_image_decode(b.data, b.size, desc, out) : DE_ERR_NOT_FOUND;
    free(b.data);
    return r;
}

/* ---- Sniff and probe ------------------------------------------------------------------------ */

TEST(image_decode, sniff) {
    static const u8 png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    static const u8 jpg[4] = {0xFF, 0xD8, 0xFF, 0xE0};
    EXPECT_EQ((int)de_image_sniff(png, 8), (int)DE_IMAGE_FORMAT_PNG);
    EXPECT_EQ((int)de_image_sniff(png, 7), (int)DE_IMAGE_FORMAT_UNKNOWN);
    EXPECT_EQ((int)de_image_sniff(jpg, 4), (int)DE_IMAGE_FORMAT_JPEG);
    EXPECT_EQ((int)de_image_sniff("GIF89a", 6), (int)DE_IMAGE_FORMAT_UNKNOWN);
    EXPECT_EQ((int)de_image_sniff(NULL, 8), (int)DE_IMAGE_FORMAT_UNKNOWN);
}

TEST(image_decode, probe) {
    blob b = load("tiny_rgba.png");
    ASSERT_GT(b.size, (u64)0);
    de_image_info info;
    ASSERT_EQ(de_image_probe(b.data, b.size, NULL, &info), DE_OK);
    EXPECT_EQ((int)info.format, (int)DE_IMAGE_FORMAT_PNG);
    EXPECT_EQ(info.width, 4u);
    EXPECT_EQ(info.height, 3u);
    EXPECT_EQ(info.channels, 4u);
    EXPECT_FALSE(info.sixteen_bit);
    free(b.data);

    b = load("gray16.png");
    ASSERT_EQ(de_image_probe(b.data, b.size, NULL, &info), DE_OK);
    EXPECT_EQ(info.channels, 1u);
    EXPECT_TRUE(info.sixteen_bit);
    free(b.data);

    b = load("tiny.jpg");
    ASSERT_EQ(de_image_probe(b.data, b.size, NULL, &info), DE_OK);
    EXPECT_EQ((int)info.format, (int)DE_IMAGE_FORMAT_JPEG);
    EXPECT_EQ(info.width, 16u);
    EXPECT_EQ(info.height, 16u);
    EXPECT_EQ(info.channels, 3u);
    free(b.data);

    EXPECT_EQ(de_image_probe(NULL, 0, NULL, NULL), DE_ERR_INVALID_ARGUMENT);
}

/* ---- Decoding valid files ------------------------------------------------------------------- */

TEST(image_decode, png_rgba_exact) {
    de_image img;
    ASSERT_EQ(decode_fixture("tiny_rgba.png", NULL, &img), DE_OK);
    ASSERT_EQ(img.width, 4u);
    ASSERT_EQ(img.height, 3u);
    EXPECT_EQ(img.source_width, 4u);
    EXPECT_EQ(img.size, (u64)48);
    EXPECT_EQ((int)img.format, (int)DE_IMAGE_FORMAT_PNG);
    EXPECT_TRUE(img.has_alpha);
    for (u32 y = 0; y < 3; ++y)
        for (u32 x = 0; x < 4; ++x) {
            const u8 *p = img.pixels + 4u * (y * 4u + x);
            EXPECT_EQ((u32)p[0], x * 60u);
            EXPECT_EQ((u32)p[1], y * 100u);
            EXPECT_EQ((u32)p[2], 200u);
            EXPECT_EQ((u32)p[3], 255u - x * 50u - y * 20u);
        }
    de_image_free(&img);
    EXPECT_TRUE(img.pixels == NULL);
    de_image_free(&img); /* a zeroed image is ignored */
    de_image_free(NULL);
}

TEST(image_decode, png_rgb_opaque) {
    de_image img;
    ASSERT_EQ(decode_fixture("tiny_rgb.png", NULL, &img), DE_OK);
    EXPECT_FALSE(img.has_alpha);
    static const u8 want[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    ASSERT_MEMEQ(img.pixels, want, 16);
    de_image_free(&img);
}

TEST(image_decode, png_16bit_to_8bit) {
    de_image img;
    ASSERT_EQ(decode_fixture("gray16.png", NULL, &img), DE_OK);
    ASSERT_EQ(img.width, 2u);
    /* stb_image keeps the high byte. */
    static const u8 grey[4] = {0x12, 0xAB, 0x00, 0xFF};
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ((u32)img.pixels[4 * i + 0], (u32)grey[i]);
        EXPECT_EQ((u32)img.pixels[4 * i + 1], (u32)grey[i]);
        EXPECT_EQ((u32)img.pixels[4 * i + 3], 255u);
    }
    EXPECT_FALSE(img.has_alpha);
    de_image_free(&img);
}

TEST(image_decode, jpeg) {
    de_image img;
    ASSERT_EQ(decode_fixture("tiny.jpg", NULL, &img), DE_OK);
    EXPECT_EQ(img.width, 16u);
    EXPECT_EQ(img.height, 16u);
    EXPECT_EQ((int)img.format, (int)DE_IMAGE_FORMAT_JPEG);
    EXPECT_FALSE(img.has_alpha);
    for (u32 i = 0; i < 256u; ++i)
        EXPECT_EQ((u32)img.pixels[4u * i + 3u], 255u);
    de_image_free(&img);
}

TEST(image_decode, custom_allocator_and_max_size) {
    de_image img;
    de_image_decode_desc d = {.max_size = 8, .allocator = de_heap_allocator()};
    ASSERT_EQ(decode_fixture("tiny.jpg", &d, &img), DE_OK);
    EXPECT_EQ(img.width, 8u);
    EXPECT_EQ(img.height, 8u);
    EXPECT_EQ(img.source_width, 16u);
    EXPECT_EQ(img.source_height, 16u);
    EXPECT_EQ(img.size, (u64)8 * 8 * 4);
    EXPECT_TRUE(img.allocator == de_heap_allocator());
    de_image_free(&img);
}

TEST(image_decode, from_vfs) {
    ASSERT_EQ(de_fs_mount("imgfixtures", DE_IMAGE_DATA_DIR, 0, 0), DE_OK);
    de_image img;
    ASSERT_EQ(de_image_decode_file("imgfixtures:/tiny_rgba.png", NULL, &img), DE_OK);
    EXPECT_EQ(img.width, 4u);
    de_image_free(&img);
    EXPECT_EQ(de_image_decode_file("imgfixtures:/missing.png", NULL, &img), DE_ERR_NOT_FOUND);
    EXPECT_TRUE(img.pixels == NULL);
    /* The file size is checked before the read. */
    de_image_decode_desc small = {.limits = {.max_input_bytes = 100}};
    EXPECT_EQ(de_image_decode_file("imgfixtures:/tiny.jpg", &small, &img), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_image_decode_file("imgfixtures:/truncated.png", NULL, &img), DE_ERR_PARSE);
    EXPECT_EQ(de_image_decode_file(NULL, NULL, &img), DE_ERR_INVALID_ARGUMENT);
    ASSERT_EQ(de_fs_unmount("imgfixtures", DE_IMAGE_DATA_DIR), DE_OK);
}

/* ---- Malformed and hostile input (PFL-R87.AC2) --------------------------------------------- */

static void expect_rejected(const char *name, de_result want) {
    de_image img;
    memset(&img, 0xAB, sizeof img);
    de_error_clear();
    de_result r = decode_fixture(name, NULL, &img);
    EXPECT_EQ(r, want);
    EXPECT_TRUE(img.pixels == NULL);
    EXPECT_EQ(img.width, 0u);
    const de_error *e = de_error_last();
    EXPECT_TRUE(e != NULL && e->message[0] != '\0');
}

TEST(image_malformed, rejected_with_codes) {
    expect_rejected("truncated.png", DE_ERR_PARSE);
    expect_rejected("corrupt_idat.png", DE_ERR_PARSE);
    expect_rejected("bad_chunk_length.png", DE_ERR_PARSE);
    expect_rejected("huge_ihdr.png", DE_ERR_UNSUPPORTED);
    expect_rejected("huge_sof.jpg", DE_ERR_UNSUPPORTED);
    expect_rejected("not_an_image.bin", DE_ERR_PARSE);
}

TEST(image_malformed, truncated_jpeg_is_safe) {
    /* stb_image pads a short JPEG scan with zeros, so a cut JPEG may decode to grey; it must
     * either decode at the header's size or fail with DE_ERR_PARSE. */
    de_image img;
    de_result r = decode_fixture("truncated.jpg", NULL, &img);
    EXPECT_TRUE(r == DE_OK || r == DE_ERR_PARSE);
    if (r == DE_OK) {
        EXPECT_EQ(img.width, 16u);
        EXPECT_EQ(img.height, 16u);
    }
    de_image_free(&img);
}

TEST(image_malformed, every_prefix_is_safe) {
    static const char *names[] = {"tiny_rgba.png", "gray16.png", "tiny.jpg"};
    for (size_t n = 0; n < sizeof names / sizeof names[0]; ++n) {
        blob b = load(names[n]);
        ASSERT_GT(b.size, (u64)0);
        for (u64 len = 0; len < b.size; ++len) {
            u8 *copy = (u8 *)malloc(len ? (size_t)len : 1u); /* exact size: ASan sees overreads */
            memcpy(copy, b.data, (size_t)len);
            de_image img;
            de_result r = de_image_decode(copy, len, NULL, &img);
            EXPECT_TRUE(r == DE_OK || r == DE_ERR_PARSE);
            de_image_free(&img);
            free(copy);
        }
        free(b.data);
    }
}

TEST(image_malformed, empty_and_null) {
    de_image img;
    EXPECT_EQ(de_image_decode(NULL, 0, NULL, &img), DE_ERR_PARSE);
    EXPECT_EQ(de_image_decode(NULL, 10, NULL, &img), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_decode("x", 1, NULL, NULL), DE_ERR_INVALID_ARGUMENT);
}

TEST(image_limits, configurable) {
    de_image img;
    de_image_decode_desc d = {.limits = {.max_dimension = 3}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_ERR_UNSUPPORTED);
    d = (de_image_decode_desc){.limits = {.max_dimension = 4}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_OK);
    de_image_free(&img);
    d = (de_image_decode_desc){.limits = {.max_decoded_bytes = 47}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_ERR_UNSUPPORTED);
    d = (de_image_decode_desc){.limits = {.max_decoded_bytes = 48}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_OK);
    de_image_free(&img);
    d = (de_image_decode_desc){.limits = {.max_input_bytes = 118}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_ERR_UNSUPPORTED);
    d = (de_image_decode_desc){.limits = {.max_input_bytes = 119}};
    EXPECT_EQ(decode_fixture("tiny_rgba.png", &d, &img), DE_OK);
    de_image_free(&img);
}

/* ---- Downscale ------------------------------------------------------------------------------ */

static de_image make_image(u32 w, u32 h) {
    de_image img = {0};
    img.width = img.source_width = w;
    img.height = img.source_height = h;
    img.size = (u64)w * h * 4u;
    img.pixels = (u8 *)DE_ALLOC(de_heap_allocator(), (size_t)img.size, 16, DE_MEM_GENERAL);
    img.allocator = de_heap_allocator();
    img.format = DE_IMAGE_FORMAT_PNG;
    return img;
}

TEST(image_downscale, lut_round_trip) {
    static de__image_lut lut;
    for (int linear = 0; linear < 2; ++linear) {
        de__image_lut_init(&lut, linear != 0);
        for (u32 k = 0; k < 256u; ++k) {
            u32 i = (u32)(lut.to_lin[k] * (float)DE__IMAGE_LUT_N + 0.5f);
            EXPECT_EQ((u32)lut.from_lin[i], k);
        }
    }
}

TEST(image_downscale, fit) {
    u32 w, h;
    de__image_fit(4096, 2048, 1000, &w, &h);
    EXPECT_EQ(w, 1000u);
    EXPECT_EQ(h, 500u);
    de__image_fit(1, 5000, 1000, &w, &h);
    EXPECT_EQ(w, 1u);
    EXPECT_EQ(h, 1000u);
    de__image_fit(3, 10000, 10, &w, &h);
    EXPECT_EQ(w, 1u);
    EXPECT_EQ(h, 10u);
    de__image_fit(640, 480, 0, &w, &h);
    EXPECT_EQ(w, 640u);
    de__image_fit(640, 480, 640, &w, &h);
    EXPECT_EQ(w, 640u);
    EXPECT_EQ(h, 480u);
}

TEST(image_downscale, uniform_stays_uniform) {
    de_image src = make_image(7, 5);
    for (u64 i = 0; i < 35u; ++i) {
        src.pixels[4 * i + 0] = 17;
        src.pixels[4 * i + 1] = 128;
        src.pixels[4 * i + 2] = 250;
        src.pixels[4 * i + 3] = 99;
    }
    src.has_alpha = true;
    de_image out;
    ASSERT_EQ(de_image_downscale(&src, 3, NULL, &out), DE_OK);
    ASSERT_EQ(out.width, 3u);
    ASSERT_EQ(out.height, 2u);
    for (u64 i = 0; i < 6u; ++i) {
        EXPECT_EQ((u32)out.pixels[4 * i + 0], 17u);
        EXPECT_EQ((u32)out.pixels[4 * i + 1], 128u);
        EXPECT_EQ((u32)out.pixels[4 * i + 2], 250u);
        EXPECT_EQ((u32)out.pixels[4 * i + 3], 99u);
    }
    EXPECT_TRUE(out.has_alpha);
    de_image_free(&out);
    de_image_free(&src);
}

TEST(image_downscale, linear_light_average) {
    /* Black and white average to linear 0.5, which is sRGB 188, not 128. */
    de_image src = make_image(2, 1);
    static const u8 px[8] = {0, 0, 0, 255, 255, 255, 255, 255};
    memcpy(src.pixels, px, 8);
    de_image out;
    ASSERT_EQ(de_image_downscale(&src, 1, NULL, &out), DE_OK);
    ASSERT_EQ(out.width, 1u);
    EXPECT_EQ((u32)out.pixels[0], 188u);
    EXPECT_EQ((u32)out.pixels[3], 255u);
    EXPECT_FALSE(out.has_alpha);
    de_image_free(&out);
    de_image_free(&src);
}

TEST(image_downscale, no_alpha_bleed) {
    /* Opaque red beside fully transparent green: the result is red at half alpha. */
    de_image src = make_image(2, 2);
    static const u8 px[16] = {255, 0, 0, 255, 0, 255, 0, 0, 255, 0, 0, 255, 0, 255, 0, 0};
    memcpy(src.pixels, px, 16);
    src.has_alpha = true;
    de_image out;
    ASSERT_EQ(de_image_downscale(&src, 1, NULL, &out), DE_OK);
    EXPECT_EQ((u32)out.pixels[0], 255u);
    EXPECT_EQ((u32)out.pixels[1], 0u);
    EXPECT_EQ((u32)out.pixels[2], 0u);
    EXPECT_EQ((u32)out.pixels[3], 128u);
    de_image_free(&out);
    de_image_free(&src);
}

TEST(image_downscale, area_weights) {
    /* 3 -> 2 in linear data: [0, 255, 0] -> each output covers 1.5 inputs, (0 + 0.5) / 1.5. */
    static de__image_lut lut;
    de__image_lut_init(&lut, true);
    static const u8 src[12] = {0, 0, 0, 255, 255, 255, 255, 255, 0, 0, 0, 255};
    u8 dst[8] = {0};
    ASSERT_EQ(de__image_resize(src, 3, 1, 12, dst, 2, 1, 8, &lut), DE_OK);
    EXPECT_EQ((u32)dst[0], 85u);
    EXPECT_EQ((u32)dst[4], 85u);
    EXPECT_EQ((u32)dst[3], 255u);
}

/* Double-precision reference of the same filter (area coverage, alpha-weighted, linear light). */
static double ref_lin(u8 v) {
    double c = v / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
static double ref_srgb(double l) {
    l = l < 0 ? 0 : l > 1 ? 1 : l;
    double c = l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1.0 / 2.4) - 0.055;
    return c * 255.0;
}
static double overlap(double a0, double a1, double b0, double b1) {
    double lo = a0 > b0 ? a0 : b0, hi = a1 < b1 ? a1 : b1;
    return hi > lo ? hi - lo : 0.0;
}

TEST(image_downscale, matches_reference) {
    const u32 sw = 37, sh = 23, dw = 10, dh = 7;
    de_image src = make_image(sw, sh);
    u32 seed = 12345u;
    for (u64 i = 0; i < src.size; ++i) {
        seed = seed * 1664525u + 1013904223u;
        src.pixels[i] = (u8)(seed >> 24);
    }
    static de__image_lut lut;
    de__image_lut_init(&lut, false);
    u8 *dst = (u8 *)malloc((size_t)dw * dh * 4u);
    ASSERT_EQ(de__image_resize(src.pixels, sw, sh, (u64)sw * 4u, dst, dw, dh, (u64)dw * 4u, &lut),
              DE_OK);
    const double sx = (double)sw / dw, sy = (double)sh / dh;
    int worst = 0;
    for (u32 y = 0; y < dh; ++y)
        for (u32 x = 0; x < dw; ++x) {
            double s[7] = {0};
            for (u32 j = 0; j < sh; ++j) {
                double wy = overlap(j, j + 1.0, y * sy, (y + 1) * sy) / sy;
                if (wy == 0.0)
                    continue;
                for (u32 i = 0; i < sw; ++i) {
                    double wx = overlap(i, i + 1.0, x * sx, (x + 1) * sx) / sx;
                    if (wx == 0.0)
                        continue;
                    const u8 *p = src.pixels + 4u * ((u64)j * sw + i);
                    double a = p[3] / 255.0, w = wx * wy;
                    for (int c = 0; c < 3; ++c) {
                        s[c] += ref_lin(p[c]) * a * w;
                        s[4 + c] += ref_lin(p[c]) * w;
                    }
                    s[3] += a * w;
                }
            }
            const u8 *o = dst + 4u * ((u64)y * dw + x);
            for (int c = 0; c < 3; ++c) {
                double want = ref_srgb(s[3] > 1e-6 ? s[c] / s[3] : s[4 + c]);
                int d = abs((int)o[c] - (int)lround(want));
                worst = d > worst ? d : worst;
            }
            int da = abs((int)o[3] - (int)lround(s[3] * 255.0));
            worst = da > worst ? da : worst;
        }
    EXPECT_LE(worst, 1);
    free(dst);
    de_image_free(&src);
}

TEST(image_downscale, bad_arguments) {
    de_image src = make_image(4, 4);
    de_image out;
    EXPECT_EQ(de_image_downscale(&src, 0, NULL, &out), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_downscale(NULL, 2, NULL, &out), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_downscale(&src, 2, NULL, &src), DE_ERR_INVALID_ARGUMENT);
    /* Already small enough: a copy. */
    memset(src.pixels, 7, (size_t)src.size);
    ASSERT_EQ(de_image_downscale(&src, 100, NULL, &out), DE_OK);
    EXPECT_EQ(out.width, 4u);
    EXPECT_MEMEQ(out.pixels, src.pixels, (size_t)src.size);
    de_image_free(&out);
    de_image_free(&src);
}

/* ---- Mip chains ----------------------------------------------------------------------------- */

TEST(image_mips, layout) {
    EXPECT_EQ(de__image_mip_count(1, 1), 1u);
    EXPECT_EQ(de__image_mip_count(5, 3), 3u);
    EXPECT_EQ(de__image_mip_count(4096, 4096), 13u);
    EXPECT_EQ(de__image_mip_count(1u << 20, 1), DE_GPU_MAX_MIPS);
    de__image_mip m[DE_GPU_MAX_MIPS];
    u64 total = 0;
    ASSERT_EQ(de__image_mip_layout(100, 3, de__image_mip_count(100, 3), m, &total), DE_OK);
    u64 end = 0;
    for (u32 i = 0; i < de__image_mip_count(100, 3); ++i) {
        EXPECT_EQ(m[i].offset % DE__IMAGE_MIP_ALIGN, (u64)0);
        EXPECT_EQ(m[i].row_pitch % DE__IMAGE_ROW_ALIGN, 0u);
        EXPECT_GE((u64)m[i].row_pitch, (u64)m[i].width * 4u);
        EXPECT_GE(m[i].offset, end);
        end = m[i].offset + m[i].size;
    }
    EXPECT_EQ(m[0].width, 100u);
    EXPECT_EQ(m[1].width, 50u);
    EXPECT_EQ(m[1].height, 1u);
    EXPECT_EQ(m[6].width, 1u);
    EXPECT_EQ(total, end);
}

TEST(image_mips, write_chain) {
    de_image img = make_image(6, 4);
    for (u64 i = 0; i < 24u; ++i) {
        img.pixels[4 * i + 0] = (u8)(i * 10u);
        img.pixels[4 * i + 1] = 60;
        img.pixels[4 * i + 2] = 200;
        img.pixels[4 * i + 3] = 255;
    }
    u32 n = de__image_mip_count(6, 4);
    ASSERT_EQ(n, 3u);
    de__image_mip m[DE_GPU_MAX_MIPS];
    u64 total = 0;
    ASSERT_EQ(de__image_mip_layout(6, 4, n, m, &total), DE_OK);
    u8 *buf = (u8 *)calloc(1, (size_t)total);
    ASSERT_EQ(de__image_write_mips(&img, false, n, m, buf), DE_OK);
    /* Mip 0 is the image, row by row. */
    for (u32 y = 0; y < 4; ++y)
        EXPECT_MEMEQ(buf + m[0].offset + (u64)y * m[0].row_pitch, img.pixels + 24u * y, 24);
    /* Constant channels stay constant down the chain (3x2, then 1x1). */
    for (u32 i = 1; i < n; ++i)
        for (u32 y = 0; y < m[i].height; ++y)
            for (u32 x = 0; x < m[i].width; ++x) {
                const u8 *p = buf + m[i].offset + (u64)y * m[i].row_pitch + 4u * x;
                EXPECT_EQ((u32)p[1], 60u);
                EXPECT_EQ((u32)p[2], 200u);
                EXPECT_EQ((u32)p[3], 255u);
            }
    free(buf);
    de_image_free(&img);
}

TEST(image_texture, null_device_rejected) {
    de_gpu_texture t;
    de_image img = {0};
    EXPECT_NE(de_image_texture_create(NULL, &img, NULL, &t), DE_OK);
    EXPECT_EQ(t.id, 0u);
}
