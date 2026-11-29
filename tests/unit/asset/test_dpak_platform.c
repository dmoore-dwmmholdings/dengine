/*
 * test_dpak_platform.c: the iOS platform ids of the .dpak header (DENG-895). DPAK_PLATFORM_IOS (4)
 * and DPAK_PLATFORM_IOS_SIMULATOR (5) were added to format version 2 without a version bump: the
 * writer stamps them, the reader opens them only on that platform (or with no expected platform),
 * a desktop host rejects them with "cooked for", and desktop and platform-independent packs are
 * unchanged. Built into test_asset_pack.
 */
#include "de_test.h"
#include "pack_test_util.h"

#include <dengine/de_asset.h>
#include <dengine/de_base.h>
#include <dengine/de_memory.h>

#include "asset/dpak/dpak_format.h"
#include "asset/dpak/dpak_reader.h"
#include "dpak_writer.h"

#include <stdio.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

static u32 load_u32(const void *p) {
    const u8 *b = (const u8 *)p;
    return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}

static dpak_writer_desc plat_desc(u32 platform) {
    dpak_writer_desc d = {0};
    d.zstd_level = 3;
    d.include_names = true;
    d.platform = platform;
    return d;
}

static void plat_free(void *data, u64 size) {
    DE_FREE(de_heap_allocator(), data, (size_t)size);
}

/* ---- dpak_platform.ios_ids ------------------------------------------------------------------- */

TEST(dpak_platform, ios_ids) {
    /* The values are part of the format and match de_cook_platform. */
    EXPECT_EQ((u32)DPAK_PLATFORM_IOS, 4u);
    EXPECT_EQ((u32)DPAK_PLATFORM_IOS_SIMULATOR, 5u);
    EXPECT_EQ((u32)DPAK_PLATFORM_IOS, (u32)DE_COOK_PLATFORM_IOS);
    EXPECT_EQ((u32)DPAK_PLATFORM_IOS_SIMULATOR, (u32)DE_COOK_PLATFORM_IOS_SIMULATOR);
    EXPECT_EQ((u32)DPAK_PLATFORM_MACOS, (u32)DE_COOK_PLATFORM_MACOS);
    /* No version bump: the layout did not change. */
    EXPECT_EQ(DPAK_VERSION, 2u);
#if defined(__APPLE__) && !TARGET_OS_IOS
    EXPECT_EQ(dpak_platform_host(), (u32)DPAK_PLATFORM_MACOS);
#endif
}

/* ---- dpak_platform.ios_packs ----------------------------------------------------------------- */

TEST(dpak_platform, ios_packs) {
    pt_asset a[1];
    memset(a, 0, sizeof a);
    snprintf(a[0].path, sizeof a[0].path, "tex/a");
    a[0].type = "pk_big";
    a[0].size = 100;
    a[0].data = pt_make_bytes(PT_TEXT, 3, 100);
    static const u32 ios[] = {DPAK_PLATFORM_IOS, DPAK_PLATFORM_IOS_SIMULATOR};
    for (u32 i = 0; i < 2u; ++i) {
        dpak_writer_desc wd = plat_desc(ios[i]);
        void *data = NULL;
        u64 size = 0;
        pt_pack_memory(&wd, a, 1, &data, &size);
        /* The header: version 2, the iOS id at offset 12. */
        EXPECT_EQ(load_u32((const u8 *)data + 4), 2u);
        EXPECT_EQ(load_u32((const u8 *)data + 12), ios[i]);
        dpak_reader *r = NULL;
        /* Its own platform and "no expected platform" open it. */
        ASSERT_EQ(dpak_open_memory(data, size, &(dpak_open_desc){.platform = ios[i]}, &r), DE_OK);
        EXPECT_EQ(dpak_entry_count(r), 1u);
        dpak_close(r);
        ASSERT_EQ(dpak_open_memory(data, size, NULL, &r), DE_OK);
        dpak_close(r);
        /* macOS, the other iOS id and a desktop host reject it. */
        u32 others[] = {DPAK_PLATFORM_MACOS, ios[1u - i], DPAK_PLATFORM_LINUX};
        for (u32 k = 0; k < 3u; ++k) {
            r = NULL;
            EXPECT_EQ(dpak_open_memory(data, size, &(dpak_open_desc){.platform = others[k]}, &r),
                      DE_ERR_UNSUPPORTED);
            EXPECT_TRUE(r == NULL);
            EXPECT_TRUE(strstr(de_error_last()->message, "cooked for") != NULL);
        }
        plat_free(data, size);
    }
    /* A macOS pack does not open on iOS, and an ANY pack opens everywhere. */
    dpak_writer_desc wd = plat_desc(DPAK_PLATFORM_MACOS);
    void *data = NULL;
    u64 size = 0;
    pt_pack_memory(&wd, a, 1, &data, &size);
    dpak_reader *r = NULL;
    EXPECT_EQ(dpak_open_memory(data, size, &(dpak_open_desc){.platform = DPAK_PLATFORM_IOS}, &r),
              DE_ERR_UNSUPPORTED);
    plat_free(data, size);
    wd = plat_desc(DPAK_PLATFORM_ANY);
    pt_pack_memory(&wd, a, 1, &data, &size);
    ASSERT_EQ(dpak_open_memory(data, size,
                               &(dpak_open_desc){.platform = DPAK_PLATFORM_IOS_SIMULATOR}, &r),
              DE_OK);
    dpak_close(r);
    plat_free(data, size);
    /* Past the last id: still a damaged header. */
    wd = plat_desc(DPAK_PLATFORM_IOS);
    pt_pack_memory(&wd, a, 1, &data, &size);
    dpak_store_u32((u8 *)data + 12, DPAK_PLATFORM_COUNT_);
    EXPECT_EQ(dpak_open_memory(data, size, NULL, &r), DE_ERR_PARSE);
    plat_free(data, size);
    pt_asset_free(a, 1);
}
