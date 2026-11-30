/* test_image_gpu.c — de_image_texture_create on the null GPU device (DENG-936, PFL-R87). */
#include "../de_test.h"

#include "gpu/gpu_backend.h"

#include <dengine/de_image.h>

#include <string.h>

static de_gpu_device *null_device(void) {
    de_gpu_device *d = NULL;
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &d) != DE_OK)
        return NULL;
    return d;
}

static de_image solid(u32 w, u32 h) {
    de_image img = {0};
    img.width = img.source_width = w;
    img.height = img.source_height = h;
    img.size = (u64)w * h * 4u;
    img.allocator = de_heap_allocator();
    img.pixels = (u8 *)DE_ALLOC(img.allocator, (size_t)img.size, 16, DE_MEM_GENERAL);
    memset(img.pixels, 0x80, (size_t)img.size);
    return img;
}

TEST(image_gpu, upload_records_barriers_and_submit) {
    de_gpu_device *d = null_device();
    ASSERT_TRUE(d != NULL);
    de_gpu_fence f = de_gpu_fence_create(d, 0);
    ASSERT_NE(f.id, 0u);
    de_image img = solid(37, 19);
    de__gpu_null_log_enable(d, true);
    de_gpu_texture t;
    de_error_clear();
    ASSERT_EQ(
        de_image_texture_create(
            d, &img, &(de_image_texture_desc){.mips = true, .signal = f, .signal_value = 7}, &t),
        DE_OK);
    EXPECT_NE(t.id, 0u);
    u32 n = de__gpu_null_log_count(d);
    ASSERT_EQ(n, 3u); /* barriers, barriers, submit (copies are not logged) */
    const de__gpu_null_entry *e0 = de__gpu_null_log_entry(d, 0);
    const de__gpu_null_entry *e1 = de__gpu_null_log_entry(d, 1);
    const de__gpu_null_entry *e2 = de__gpu_null_log_entry(d, 2);
    EXPECT_EQ(e0->op, (u32)DE__GPU_NULL_OP_BARRIERS);
    EXPECT_EQ((int)de__gpu_null_log_barriers(d, e0)[0].after, (int)DE_ACCESS_COPY_DST);
    EXPECT_EQ(e1->op, (u32)DE__GPU_NULL_OP_BARRIERS);
    EXPECT_EQ((int)de__gpu_null_log_barriers(d, e1)[0].after, (int)DE_ACCESS_SHADER_READ);
    EXPECT_EQ(e2->op, (u32)DE__GPU_NULL_OP_SUBMIT);
    EXPECT_EQ(e2->a[2], (u64)f.id);
    EXPECT_EQ(e2->a[3], (u64)7);
    EXPECT_EQ(de_gpu_fence_value(d, f), (u64)7);
    de__gpu_null_log_enable(d, false);
    de_gpu_texture_destroy(d, t);

    /* Linear data, one mip. */
    ASSERT_EQ(de_image_texture_create(d, &img, &(de_image_texture_desc){.linear = true}, &t),
              DE_OK);
    EXPECT_NE(t.id, 0u);
    de_gpu_texture_destroy(d, t);

    de_image_free(&img);
    de_gpu_fence_destroy(d, f);
    de_gpu_device_destroy(d);
}

TEST(image_gpu, invalid_arguments) {
    de_gpu_device *d = null_device();
    ASSERT_TRUE(d != NULL);
    de_gpu_texture t;
    de_image img = solid(4, 4);
    EXPECT_EQ(de_image_texture_create(d, &img, NULL, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_image_texture_create(NULL, &img, NULL, &t), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(t.id, 0u);
    de_image bad = img;
    bad.size -= 1;
    EXPECT_EQ(de_image_texture_create(d, &bad, NULL, &t), DE_ERR_INVALID_ARGUMENT);
    de_image empty = {0};
    EXPECT_EQ(de_image_texture_create(d, &empty, NULL, &t), DE_ERR_INVALID_ARGUMENT);
    de_image_free(&img);
    de_gpu_device_destroy(d);
}
