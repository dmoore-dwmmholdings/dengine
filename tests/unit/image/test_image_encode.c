/* test_image_encode.c — PNG encode (DENG-989). Headless: round trip through de_image_decode. */
#include "../de_test.h"

#include <dengine/de_image.h>
#include <dengine/de_platform.h>

#include <string.h>

static u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* A 5 x 3 test pattern with distinct bytes. */
static void fill(u8 *p, u32 w, u32 h, u32 bpp) {
    for (u32 i = 0; i < w * h * bpp; ++i)
        p[i] = (u8)(i * 37u + 11u);
}

TEST(image_encode, rgba_signature_ihdr_and_round_trip) {
    u8 px[5 * 3 * 4];
    fill(px, 5, 3, 4);
    px[3] = 0; /* a transparent texel survives */
    de_image_png png;
    ASSERT_EQ(de_image_encode_png(px, 5, 3, DE_IMAGE_PIXELS_RGBA8, NULL, &png), DE_OK);
    ASSERT_TRUE(png.data != NULL);
    ASSERT_GT(png.size, (u64)33);
    EXPECT_TRUE(png.allocator == de_heap_allocator());
    EXPECT_EQ((int)de_image_sniff(png.data, png.size), (int)DE_IMAGE_FORMAT_PNG);
    EXPECT_EQ(be32(png.data + 8), 13u);
    EXPECT_MEMEQ(png.data + 12, "IHDR", 4);
    EXPECT_EQ(be32(png.data + 16), 5u);
    EXPECT_EQ(be32(png.data + 20), 3u);
    EXPECT_EQ((u32)png.data[24], 8u); /* bit depth */
    EXPECT_EQ((u32)png.data[25], 6u); /* colour type RGBA */
    de_image img;
    ASSERT_EQ(de_image_decode(png.data, png.size, NULL, &img), DE_OK);
    EXPECT_EQ(img.width, 5u);
    EXPECT_EQ(img.height, 3u);
    EXPECT_EQ(img.size, (u64)sizeof px);
    EXPECT_MEMEQ(img.pixels, px, sizeof px);
    de_image_free(&img);
    de_image_png_free(&png);
    EXPECT_TRUE(png.data == NULL);
    EXPECT_EQ(png.size, (u64)0);
}

TEST(image_encode, rgb_round_trip) {
    u8 px[7 * 4 * 3];
    fill(px, 7, 4, 3);
    de_image_png png;
    ASSERT_EQ(de_image_encode_png(px, 7, 4, DE_IMAGE_PIXELS_RGB8, NULL, &png), DE_OK);
    EXPECT_EQ((u32)png.data[25], 2u); /* colour type RGB */
    de_image img;
    ASSERT_EQ(de_image_decode(png.data, png.size, NULL, &img), DE_OK);
    EXPECT_FALSE(img.has_alpha);
    for (u32 i = 0; i < 7 * 4; ++i) {
        EXPECT_MEMEQ(img.pixels + 4u * i, px + 3u * i, 3);
        EXPECT_EQ((u32)img.pixels[4u * i + 3u], 255u);
    }
    de_image_free(&img);
    de_image_png_free(&png);
}

TEST(image_encode, row_pitch) {
    /* 3 x 2 RGBA with rows 16 bytes apart (4 bytes of padding that must not appear). */
    u8 px[32];
    memset(px, 0xEE, sizeof px);
    for (u32 y = 0; y < 2; ++y)
        for (u32 i = 0; i < 12; ++i)
            px[y * 16u + i] = (u8)(y * 100u + i * 9u);
    de_image_png png;
    de_image_encode_desc d = {.row_pitch = 16};
    ASSERT_EQ(de_image_encode_png(px, 3, 2, DE_IMAGE_PIXELS_RGBA8, &d, &png), DE_OK);
    de_image img;
    ASSERT_EQ(de_image_decode(png.data, png.size, NULL, &img), DE_OK);
    EXPECT_MEMEQ(img.pixels, px, 12);
    EXPECT_MEMEQ(img.pixels + 12, px + 16, 12);
    de_image_free(&img);
    de_image_png_free(&png);
}

TEST(image_encode, large_image_round_trip) {
    enum { W = 300, H = 200 };
    static u8 px[W * H * 4];
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) {
            u8 *p = px + 4u * (y * W + x);
            p[0] = (u8)x;
            p[1] = (u8)y;
            p[2] = (u8)(x ^ y);
            p[3] = 255;
        }
    de_image_png png;
    ASSERT_EQ(de_image_encode_png(px, W, H, DE_IMAGE_PIXELS_RGBA8, NULL, &png), DE_OK);
    EXPECT_LT(png.size, (u64)sizeof px);
    de_image img;
    ASSERT_EQ(de_image_decode(png.data, png.size, NULL, &img), DE_OK);
    EXPECT_MEMEQ(img.pixels, px, sizeof px);
    de_image_free(&img);
    de_image_png_free(&png);
}

TEST(image_encode, custom_allocator) {
    u8 px[4] = {1, 2, 3, 4};
    de_image_png png;
    de_image_encode_desc d = {.allocator = de_allocator_null()};
    EXPECT_EQ(de_image_encode_png(px, 1, 1, DE_IMAGE_PIXELS_RGBA8, &d, &png), DE_ERR_OUT_OF_MEMORY);
    EXPECT_TRUE(png.data == NULL);
    de_image_png_free(&png);
}

TEST(image_encode, invalid_arguments) {
    u8 px[64] = {0};
    de_image_png png;
    EXPECT_EQ(de_image_encode_png(NULL, 2, 2, DE_IMAGE_PIXELS_RGBA8, NULL, &png),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png(px, 2, 2, DE_IMAGE_PIXELS_RGBA8, NULL, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png(px, 0, 2, DE_IMAGE_PIXELS_RGBA8, NULL, &png),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png(px, 2, 0, DE_IMAGE_PIXELS_RGBA8, NULL, &png),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png(px, 2, 2, (de_image_pixels)0, NULL, &png),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png(px, 2, 2, (de_image_pixels)3, NULL, &png),
              DE_ERR_INVALID_ARGUMENT);
    de_image_encode_desc small = {.row_pitch = 7}; /* below 2 * 4 */
    EXPECT_EQ(de_image_encode_png(px, 2, 2, DE_IMAGE_PIXELS_RGBA8, &small, &png),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(png.data == NULL);
    /* Over the raw-size limit: refused before any pixel is read or allocated. */
    EXPECT_EQ(de_image_encode_png(px, 20000, 20000, DE_IMAGE_PIXELS_RGBA8, NULL, &png),
              DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_image_encode_png(px, 0xFFFFFFFFu, 1, DE_IMAGE_PIXELS_RGB8, NULL, &png),
              DE_ERR_UNSUPPORTED);
    de_image_png_free(NULL);
}

TEST(image_encode, to_file) {
    ASSERT_EQ(de_fs_mount("imgenc", DE_IMAGE_ENCODE_TMP_DIR, DE_MOUNT_WRITABLE, 0), DE_OK);
    u8 px[6 * 2 * 4];
    fill(px, 6, 2, 4);
    ASSERT_EQ(de_image_encode_png_file("imgenc:/out.png", px, 6, 2, DE_IMAGE_PIXELS_RGBA8, NULL),
              DE_OK);
    de_image img;
    ASSERT_EQ(de_image_decode_file("imgenc:/out.png", NULL, &img), DE_OK);
    EXPECT_EQ(img.width, 6u);
    EXPECT_EQ(img.height, 2u);
    EXPECT_MEMEQ(img.pixels, px, sizeof px);
    de_image_free(&img);
    EXPECT_EQ(de_image_encode_png_file(NULL, px, 6, 2, DE_IMAGE_PIXELS_RGBA8, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_encode_png_file("imgenc:/bad.png", NULL, 6, 2, DE_IMAGE_PIXELS_RGBA8, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_file_delete("imgenc:/out.png"), DE_OK);
    ASSERT_EQ(de_fs_unmount("imgenc", DE_IMAGE_ENCODE_TMP_DIR), DE_OK);
}
