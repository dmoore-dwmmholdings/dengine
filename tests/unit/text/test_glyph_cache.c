#include "runtime_test_util.h"
#include "text/glyph_cache_internal.h"
#include <stdlib.h>
static u32 unbaked(runtime_fx *f, u32 *glyphs, u32 max) {
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    u32 count = 0;
    for (u32 cp = 0x4e00; cp < 0x4e00 + 550 && count < max; ++cp) {
        u32 gid = de_text__codepoint(font, cp);
        if (!gid)
            continue;
        bool baked = false;
        for (u32 j = 0; j < font->count; ++j)
            if (font->glyphs[j].index == gid)
                baked = true;
        if (!baked)
            glyphs[count++] = gid;
    }
    return count;
}
TEST_F(glyph_cache, generation_survives_first_lookup_and_eviction, runtime_fx) {
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    const u64 identity = font->identity;
    const u32 initial = font->generation;
    u32 glyphs[4];
    ASSERT_EQ(unbaked(f, glyphs, 4), 4u);
    for (u32 i = 0; i < 3; ++i)
        de_text__glyph_miss(f->t, f->cjk, glyphs[i]);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    const u32 integrated = font->generation;
    ASSERT_GT(integrated, initial);
    de_text_glyph_entry entry;
    ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyphs[0], &entry));
    EXPECT_EQ(font->generation, integrated);
    EXPECT_EQ(entry.generation, integrated);
    de_font_atlas_info info;
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, entry.page, 0, NULL, 0, &info), DE_OK);
    EXPECT_EQ(info.generation, integrated);
    EXPECT_EQ(info.source_revision, identity);
    de_text__glyph_miss(f->t, f->cjk, glyphs[3]);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    const u32 latest = font->generation;
    EXPECT_GT(latest, integrated);
    de_text_update(f->t);
    EXPECT_EQ(font->generation, latest);
    de__slot *slot = de__slot_get(f->assets, f->cjk.id);
    de__slot_set_object(slot, NULL);
    de_text_update(f->t);
    de__slot_set_object(slot, font);
    de_text_update(f->t);
    EXPECT_GT(font->generation, latest);
    ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyphs[3], &entry));
    EXPECT_EQ(entry.generation, font->generation);
    EXPECT_EQ(font->identity, identity);
}
TEST_F(glyph_cache, integrated_generation_survives_real_reload, runtime_fx) {
#if !defined(DE_DEBUG) && !defined(DE_DEV)
    SKIP("hot reload is a Debug/Dev feature");
#else
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    const u64 identity = font->identity;
    u32 glyphs[3];
    ASSERT_EQ(unbaked(f, glyphs, 3), 3u);
    de_font_metrics metrics;
    ASSERT_EQ(de_text_font_metrics(f->t, f->cjk, 16, &metrics), DE_OK);
    for (u32 i = 0; i < 3; ++i)
        de_text__glyph_miss(f->t, f->cjk, glyphs[i]);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    const u32 integrated = font->generation;
    EXPECT_GT(integrated, metrics.generation);
    de__asset_reload_on_change(f->assets, "fontall:/cjk/test.ttf", DE_WATCH_MODIFIED, false);
    const u64 deadline = de_time_now_ns() + 5ULL * 1000000000;
    while (de_time_now_ns() < deadline) {
        de_asset_system_update(f->assets, NULL);
        de_text_update(f->t);
        font = de_text__font_get(f->t, f->cjk);
        if (font && font->identity != identity)
            break;
        de_sleep_ns(1000000);
    }
    ASSERT_TRUE(font != NULL);
    ASSERT_NE(font->identity, identity);
    EXPECT_GT(font->generation, integrated);
    de_font_atlas_info info;
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, NULL, 0, &info), DE_OK);
    EXPECT_EQ(info.source_revision, font->identity);
    EXPECT_EQ(info.generation, font->generation);
    const u32 reloaded = font->generation;
    ASSERT_EQ(de_text_font_metrics(f->t, f->cjk, 16, &metrics), DE_OK);
    EXPECT_EQ(metrics.generation, reloaded);
    de_text_update(f->t);
    EXPECT_EQ(font->generation, reloaded);
#endif
}
TEST_F(glyph_cache, generation_advances_for_redecoded_font_at_same_address, runtime_fx) {
    const char *ranges[] = {"65-65"};
    de__manifest_kv setting = {.key = "ranges",
                               .value = {.type = DE__MANIFEST_STRING_ARRAY, .u.arr = {ranges, 1}}};
    de_cook_result cooked = {0};
    ASSERT_EQ(font_cook("NotoSans.ttf", &setting, 1, &cooked), DE_OK);
    de_arena *arena = NULL;
    ASSERT_EQ(de_arena_create(&(de_arena_desc){.reserve_bytes = cooked.size * 2 + 65536}, &arena),
              DE_OK);
    de_allocator alloc = de_arena_allocator(arena);
    de_text_font *decoded = NULL;
    ASSERT_EQ(de_text__font_decode(&alloc, cooked.data, cooked.size, &decoded), DE_OK);
    de__slot *slot = de__slot_get(f->assets, f->latin.id);
    de_text_font *original = de_text__font_get(f->t, f->latin);
    de__slot_set_object(slot, decoded);
    de_font_metrics metrics;
    ASSERT_EQ(de_text_font_metrics(f->t, f->latin, 16, &metrics), DE_OK);
    const u32 generation = metrics.generation;
    const u64 identity = decoded->identity;
    const uintptr_t address = (uintptr_t)decoded;

    /* End the real decoded lifetime, then reuse its storage without an intervening watch.
     * The arena owns both object and source; no shaping lease or glyph job retains either. */
    de__slot_set_object(slot, NULL);
    de_text__font_free(decoded);
    de_arena_reset(arena);
    ASSERT_EQ(de_text__font_decode(&alloc, cooked.data, cooked.size, &decoded), DE_OK);
    EXPECT_EQ((uintptr_t)decoded, address);
    EXPECT_NE(decoded->identity, identity);
    de__slot_set_object(slot, decoded);
    de_text_update(f->t);
    ASSERT_EQ(de_text_font_metrics(f->t, f->latin, 16, &metrics), DE_OK);
    EXPECT_GT(metrics.generation, generation);
    de_font_atlas_info info;
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->latin, 0, 0, NULL, 0, &info), DE_OK);
    EXPECT_EQ(info.source_revision, decoded->identity);
    EXPECT_EQ(info.generation, metrics.generation);

    /* Restore asset ownership before releasing the temporary decoded object and arena. */
    de__slot_set_object(slot, original);
    de_text_update(f->t);
    de_text__font_free(decoded);
    de_arena_destroy(arena);
    de_cook_result_free(&cooked);
}
TEST_F(glyph_cache, atlas_snapshots_copy_baked_runtime_and_survive_eviction, runtime_fx) {
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    de_font_atlas_info info;
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, NULL, 0, &info), DE_OK);
    ASSERT_EQ(info.width, font->width);
    ASSERT_EQ(info.height, font->height);
    ASSERT_EQ(info.page_count, font->pages);
    ASSERT_EQ(info.baked_page_count, font->pages);
    size_t bytes = (size_t)info.width * info.height * 4;
    u8 *copy = malloc(bytes + 16);
    ASSERT_TRUE(copy != NULL);
    memset(copy, 0xd3, bytes + 16);
    de_font_atlas_info untouched;
    memset(&untouched, 0xd3, sizeof untouched);
    de_font_atlas_info failed = untouched;
    EXPECT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, copy, bytes - 1, &failed),
              DE_ERR_INVALID_ARGUMENT);
    ASSERT_MEMEQ(&failed, &untouched, sizeof failed);
    for (size_t i = 0; i < bytes + 16; ++i)
        ASSERT_EQ(copy[i], 0xd3u);
    EXPECT_EQ(de_text_copy_font_atlas(f->t, f->cjk, info.page_count, 8, copy, bytes, &failed),
              DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_text_copy_font_atlas(NULL, f->cjk, 0, 8, copy, bytes, &failed),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 16385, copy, bytes, &failed),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, NULL, 1, &failed),
              DE_ERR_INVALID_ARGUMENT);
    ASSERT_MEMEQ(&failed, &untouched, sizeof failed);
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, copy, bytes, &info), DE_OK);
    ASSERT_MEMEQ(copy, font->pixels[0], bytes);
    for (size_t i = bytes; i < bytes + 16; ++i)
        ASSERT_EQ(copy[i], 0xd3u);
    u64 original_hash = de_hash64(copy, bytes, 0);
    u64 source_revision = info.source_revision;
    u8 preview[8 * 8 * 4];
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 8, preview, sizeof preview, &info), DE_OK);
    EXPECT_EQ(info.width, 8u);
    EXPECT_EQ(info.height, 8u);
    EXPECT_EQ(info.atlas_width, font->width);
    for (u32 y = 0; y < 8; ++y)
        for (u32 x = 0; x < 8; ++x) {
            size_t source =
                ((size_t)(y * font->height / 8) * font->width + x * font->width / 8) * 4;
            ASSERT_MEMEQ(preview + (y * 8 + x) * 4, font->pixels[0] + source, 4);
        }
    u32 glyph = 0;
    ASSERT_EQ(unbaked(f, &glyph, 1), 1u);
    de_text__glyph_miss(f->t, f->cjk, glyph);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    de_text_glyph_entry entry;
    ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyph, &entry));
    ASSERT_GE(entry.page, font->pages);
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, entry.page, 0, copy, bytes, &info), DE_OK);
    EXPECT_GT(info.page_count, info.baked_page_count);
    EXPECT_EQ(info.source_revision, source_revision);
    EXPECT_EQ(info.generation, font->generation); /* Diagnostic counter; DENG-690. */
    ASSERT_MEMEQ(copy, de_text__page_data(f->t, f->cjk, entry.page), bytes);
    de__slot *slot = de__slot_get(f->assets, f->cjk.id);
    de__slot_set_object(slot, NULL);
    u64 snapshot_hash = de_hash64(copy, bytes, 0);
    EXPECT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, copy, bytes, &failed), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_hash64(copy, bytes, 0), snapshot_hash);
    ASSERT_MEMEQ(&failed, &untouched, sizeof failed);
    de__slot_set_object(slot, font);
    ASSERT_EQ(de_text_copy_font_atlas(f->t, f->cjk, 0, 0, copy, bytes, &info), DE_OK);
    EXPECT_EQ(de_hash64(copy, bytes, 0), original_hash);
    free(copy);
}
TEST_F(glyph_cache, cjk500_dedupe_and_frame_budget, runtime_fx) {
    u32 glyphs[500];
    ASSERT_EQ(unbaked(f, glyphs, 500), 500u);
    for (u32 i = 0; i < 500; ++i) {
        de_text_glyph_entry entry;
        EXPECT_FALSE(de_text__glyph(f->t, f->cjk, glyphs[i], &entry));
        EXPECT_TRUE(entry.missing);
        EXPECT_FALSE(de_text__glyph(f->t, f->cjk, glyphs[i], &entry));
    }
    de_text__glyph_jobs_wait(f->t);
    EXPECT_EQ(de_text_get_stats(f->t).background_jobs, 500u);
#if defined(__APPLE__)
    for (u32 i = 0; i < 500; ++i)
        EXPECT_TRUE(strncmp(f->t->glyph_cache->chunks[0][i].thread_name, "de-bg-", 6) == 0);
#endif
    u32 frames = 0;
    while (de_text_get_stats(f->t).runtime_pending && frames < 10) {
        de_text_stats before = de_text_get_stats(f->t);
        de_text_update(f->t);
        de_text_stats after = de_text_get_stats(f->t);
        EXPECT_LE(after.runtime_generated - before.runtime_generated, 64u);
        ++frames;
    }
    de_text_stats stats = de_text_get_stats(f->t);
    EXPECT_EQ(stats.runtime_generated, 500u);
    EXPECT_EQ(stats.runtime_pending, 0u);
    EXPECT_LE(frames, 10u);
    for (u32 i = 0; i < 500; ++i) {
        de_text_glyph_entry entry;
        ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyphs[i], &entry));
        EXPECT_FALSE(entry.missing);
    }
    printf("500 CJK generated in %u integration frames\n", frames);
}
static void cook_runtime_glyph_equal(runtime_fx *f, u32 codepoint) {
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    u32 glyph = de_text__codepoint(font, codepoint);
    de__font_glyph *old = NULL;
    for (u32 i = 0; i < font->count; ++i)
        if (font->glyphs[i].index == glyph)
            old = &font->glyphs[i];
    ASSERT_TRUE(old != NULL);
    de_text__glyph_miss(f->t, f->cjk, glyph);
    de_text__glyph_jobs_wait(f->t);
    u32 generation = font->generation;
    de_text_update(f->t);
    EXPECT_GT(font->generation, generation);
    de_text_glyph_entry now;
    ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyph, &now));
    ASSERT_EQ(old->w, now.w);
    ASSERT_EQ(old->h, now.h);
    const u8 *page = de_text__page_data(f->t, f->cjk, now.page);
    ASSERT_TRUE(page != NULL);
    for (u32 y = 0; y < now.h; ++y)
        ASSERT_MEMEQ(font->pixels[old->page] + 4 * ((u64)(old->y + y) * font->width + old->x),
                     page + 4 * ((u64)(now.y + y) * font->width + now.x), now.w * 4);
}
TEST_F(glyph_cache, cook_runtime_byte_equal, runtime_fx) {
    cook_runtime_glyph_equal(f, 0x6f22);
    cook_runtime_glyph_equal(f, 0x4e16);
    cook_runtime_glyph_equal(f, 0x754c);
}
TEST_F(glyph_cache, saturated_dirty_list_preserves_first_runtime_page_update, runtime_fx) {
    de_text_font *font = de_text__font_get(f->t, f->cjk);
    u32 glyph = 0;
    ASSERT_EQ(unbaked(f, &glyph, 1), 1u);
    /* Simulate deferred uploads filling the list on already existing baked pages. */
    font->dirty_count = (u32)(sizeof font->dirty / sizeof *font->dirty);
    for (u32 i = 0; i < font->dirty_count; ++i)
        font->dirty[i] = (de_text_dirty_rect){i % font->pages, 0, 0, 1, 1};
    de_text__glyph_miss(f->t, f->cjk, glyph);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    de_text_glyph_entry entry;
    ASSERT_TRUE(de_text__glyph(f->t, f->cjk, glyph, &entry));
    ASSERT_FALSE(entry.missing);
    ASSERT_GE(entry.page, font->pages);
    EXPECT_LE(font->dirty_count, (u32)(sizeof font->dirty / sizeof *font->dirty));
    for (u32 page = 0; page <= entry.page; ++page) {
        bool covered = false;
        for (u32 i = 0; i < font->dirty_count; ++i) {
            const de_text_dirty_rect *r = &font->dirty[i];
            if (r->page != page)
                continue;
            if (page < font->pages)
                covered |= r->x == 0 && r->y == 0 && r->w >= 1 && r->h >= 1;
            else
                covered |= r->x <= entry.x && r->y <= entry.y && r->x + r->w >= entry.x + entry.w &&
                           r->y + r->h >= entry.y + entry.h;
        }
        EXPECT_TRUE(covered);
    }
}
TEST(glyph_cache, all_baked_and_runtime_pages_remain_dirty_at_capacity) {
    de_text_font font = {.width = 128, .height = 64};
    for (u32 page = 0; page < DE_FONT_PAGES_MAX; ++page)
        de_text__font_dirty(&font, (de_text_dirty_rect){page, 1, 2, 3, 4});
    /* Repeated writes after saturation must retain coverage of every other page. */
    for (u32 repeat = 0; repeat < 2; ++repeat)
        for (u32 page = 0; page < DE_FONT_PAGES_MAX; ++page)
            de_text__font_dirty(&font, (de_text_dirty_rect){page, 20, 30, 5, 6});
    ASSERT_EQ(font.dirty_count, (u32)DE_FONT_PAGES_MAX);
    for (u32 page = 0; page < DE_FONT_PAGES_MAX; ++page) {
        bool covered = false;
        for (u32 i = 0; i < font.dirty_count; ++i) {
            const de_text_dirty_rect *r = &font.dirty[i];
            covered |= r->page == page && r->x == 0 && r->y == 0 && r->w == font.width &&
                       r->h == font.height;
        }
        EXPECT_TRUE(covered);
    }
}
TEST_F(glyph_cache, page_cap_warns_once, runtime_fx) {
    ASSERT_EQ(de_cvar_set(f->t->glyph_cache->pages_max, "0"), DE_OK);
    u32 ids[2];
    ASSERT_EQ(unbaked(f, ids, 2), 2u);
    for (u32 i = 0; i < 2; ++i)
        de_text__glyph_miss(f->t, f->cjk, ids[i]);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    EXPECT_EQ(de_text_get_stats(f->t).cap_warnings, 1u);
    EXPECT_EQ(de_text_get_stats(f->t).runtime_pages, 0u);
    de_text_glyph_entry entry;
    EXPECT_TRUE(de_text__glyph(f->t, f->cjk, ids[0], &entry));
    EXPECT_FALSE(entry.missing);
    ASSERT_EQ(de_cvar_set(f->t->glyph_cache->pages_max, "8"), DE_OK);
}
typedef struct glyph_requests {
    de_text_system *t;
    de_font font;
    u32 ids[50];
} glyph_requests;
static i32 request_thread(void *user) {
    glyph_requests *r = user;
    for (u32 j = 0; j < 10; ++j)
        for (u32 i = 0; i < 50; ++i) {
            de_text_glyph_entry entry;
            (void)de_text__glyph(r->t, r->font, r->ids[i], &entry);
        }
    return 0;
}
TEST_F(glyph_cache, concurrent_request_dedupe, runtime_fx) {
    glyph_requests requests = {.t = f->t, .font = f->cjk};
    ASSERT_EQ(unbaked(f, requests.ids, 50), 50u);
    de_thread *threads[4];
    for (u32 i = 0; i < 4; ++i)
        ASSERT_EQ(de_thread_create(request_thread, &requests, "glyph requester", DE_THREAD_NORMAL,
                                   0, &threads[i]),
                  DE_OK);
    for (u32 i = 0; i < 4; ++i)
        EXPECT_EQ(de_thread_join(threads[i]), 0);
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    EXPECT_EQ(de_text_get_stats(f->t).background_jobs, 50u);
    EXPECT_EQ(de_text_get_stats(f->t).runtime_generated, 50u);
}
TEST_F(glyph_cache, bitmap_does_not_enqueue, runtime_fx) {
    de_asset_id id = de_asset_id_from("font/bitmap");
    de_font font = de_asset_font(f->assets, id);
    de_load_handle h = de_asset_load(f->assets, id, 0);
    ASSERT_EQ(de_asset_wait(f->assets, h, 60ULL * 1000000000), (int)DE_LOAD_READY);
    de_text_glyph_entry entry;
    EXPECT_FALSE(de_text__glyph(f->t, font, 999, &entry));
    de_text__glyph_miss(f->t, font, 999);
    EXPECT_EQ(de_text_get_stats(f->t).runtime_pending, 0u);
    de_font_atlas_info info;
    ASSERT_EQ(de_text_copy_font_atlas(f->t, font, 0, 0, NULL, 0, &info), DE_OK);
    EXPECT_TRUE(info.bitmap);
    EXPECT_FALSE(info.pixel);
    de_text_font *decoded = de_text__font_get(f->t, font);
    size_t bytes = (size_t)info.width * info.height * 4;
    u8 *copy = malloc(bytes);
    ASSERT_TRUE(copy != NULL);
    ASSERT_EQ(de_text_copy_font_atlas(f->t, font, 0, 0, copy, bytes, &info), DE_OK);
    ASSERT_MEMEQ(copy, decoded->pixels[0], bytes);
    /* A single-channel pixel page has coverage, not alpha. Exercise this supported
     * decoded layout with the first coverage plane of the same owned allocation. */
    u32 channels = decoded->channels;
    de__font_mode mode = decoded->mode;
    decoded->channels = 1;
    decoded->mode = DE_FONT_PIXEL;
    de_result result = de_text_copy_font_atlas(f->t, font, 0, 0, copy, bytes, &info);
    decoded->channels = channels;
    decoded->mode = mode;
    ASSERT_EQ(result, DE_OK);
    EXPECT_TRUE(info.bitmap && info.pixel);
    for (size_t i = 0; i < bytes / 4; ++i) {
        EXPECT_EQ(copy[i * 4], decoded->pixels[0][i]);
        EXPECT_EQ(copy[i * 4 + 1], copy[i * 4]);
        EXPECT_EQ(copy[i * 4 + 2], copy[i * 4]);
        EXPECT_EQ(copy[i * 4 + 3], 255u);
    }
    free(copy);
    de_asset_release(f->assets, h);
}

typedef struct glyph_oom_context {
    runtime_fx *fixture;
    u32 glyph;
    u64 before_background, before_generated, pending, warnings, failures, bytes_live;
    u64 after_background, after_generated, after_pending;
    bool inline_pixels;
} glyph_oom_context;
static void hold_task_record(void *user) {
    (void)user;
}
static void exhaust_initial_task_records(de_task_system *tasks) {
    /* Creation now reserves 256 records per submitting slot. Keep those records
     * queued on the main thread so this slot's next submit must allocate. */
    for (u32 i = 0; i < 256; ++i)
        de_task_submit(tasks, DE_TASK_POOL_MAIN_THREAD, hold_task_record, NULL, NULL);
}
static i32 external_glyph_oom(void *user) {
    glyph_oom_context *c = user;
    exhaust_initial_task_records(c->fixture->t->glyph_cache->tasks);
    de_text__glyph_miss(c->fixture->t, c->fixture->cjk, c->glyph);
    return 0;
}
static i32 glyph_oom_owner(void *user) {
    glyph_oom_context *c = user;
    de_fp_env_init_thread();
    de_tracking_allocator tracking;
    de_allocator a = de_tracking_allocator_init(&tracking, NULL, DE_MEM_GENERAL);
    de_task_system *tasks = NULL;
    de_result r = de_task_system_create(
        &(de_task_system_desc){.allocator = &a, .worker_count = 1, .background_worker_count = 1},
        &tasks);
    if (r != DE_OK)
        return 1;
    struct de__glyph_cache *cache = c->fixture->t->glyph_cache;
    de_task_system *original = cache->tasks;
    cache->tasks = tasks;
    /* Exhaust the owner and external reserves; only the task allocator fails. */
    exhaust_initial_task_records(tasks);
    de_tracking_allocator_fail_after(&tracking, 0);
    de_thread *external = NULL;
    i32 result = de_thread_create(external_glyph_oom, c, "glyph-external", DE_THREAD_NORMAL, 0,
                                  &external) == DE_OK
                     ? de_thread_join(external)
                     : 2;
    c->inline_pixels = cache->chunks[0][0].pixels != NULL;
    /* Repeated frame-owner retries must also defer while record allocation still fails. */
    de_text_update(c->fixture->t);
    de_text_update(c->fixture->t);
    de_text_stats before = de_text_get_stats(c->fixture->t);
    c->before_background = before.background_jobs;
    c->before_generated = before.runtime_generated;
    c->pending = before.runtime_pending;
    c->warnings = before.cap_warnings;
    c->failures = de_tracking_allocator_stats(&tracking).fail_count;
    de_task_pump_main(tasks, 0);
    de_tracking_allocator_fail_after(&tracking, -1);
    for (u32 i = 0; i < 4 && de_text_get_stats(c->fixture->t).runtime_pending; ++i) {
        de_text_update(c->fixture->t);
        de_text__glyph_jobs_wait(c->fixture->t);
    }
    de_text_update(c->fixture->t);
    de_text_stats after = de_text_get_stats(c->fixture->t);
    c->after_background = after.background_jobs;
    c->after_generated = after.runtime_generated;
    c->after_pending = after.runtime_pending;
    cache->tasks = original;
    de_task_system_destroy(tasks);
    c->bytes_live = de_tracking_allocator_stats(&tracking).bytes_live;
    return result;
}
TEST_F(glyph_cache, task_record_oom_on_external_thread_defers_msdf_and_recovers, runtime_fx) {
    glyph_oom_context context = {.fixture = f};
    ASSERT_EQ(unbaked(f, &context.glyph, 1), 1u);
    de_thread *owner = NULL;
    ASSERT_EQ(
        de_thread_create(glyph_oom_owner, &context, "glyph-owner", DE_THREAD_NORMAL, 0, &owner),
        DE_OK);
    EXPECT_EQ(de_thread_join(owner), 0);
    EXPECT_FALSE(context.inline_pixels);
    EXPECT_EQ(context.before_background, 0u);
    EXPECT_EQ(context.before_generated, 0u);
    EXPECT_EQ(context.pending, 1u);
    EXPECT_EQ(context.warnings, 0u);
    EXPECT_TRUE(context.failures >= 3);
    EXPECT_EQ(context.after_background, 1u);
    EXPECT_EQ(context.after_generated, 1u);
    EXPECT_EQ(context.after_pending, 0u);
    EXPECT_EQ(context.bytes_live, 0u);
    de_text_glyph_entry entry;
    EXPECT_TRUE(de_text__glyph(f->t, f->cjk, context.glyph, &entry));
    EXPECT_FALSE(entry.missing);
}
TEST_F(glyph_cache, requests_never_dropped_past_old_limit, runtime_fx) {
    /* DENG-1377: the request table used to hold 8192 entries for the whole session. */
    struct de__glyph_cache *c = f->t->glyph_cache;
    enum { N = 20000 };
    const u32 first = c->count;
    de__glyph_job *pinned = NULL;
    for (u32 g = 0; g < N; ++g) {
        u32 idx = de_text__glyph_lookup(c, 0, g + 100000u, true);
        ASSERT_NE(idx, UINT32_MAX);
        EXPECT_EQ(idx, first + g);
        if (g == 0)
            pinned = de_text__glyph_job_at(c, idx);
    }
    EXPECT_EQ(c->count, first + N);
    EXPECT_TRUE(pinned == de_text__glyph_job_at(c, first)); /* Job addresses stay stable. */
    for (u32 g = 0; g < N; ++g) {
        u32 idx = de_text__glyph_lookup(c, 0, g + 100000u, false);
        ASSERT_EQ(idx, first + g);
        EXPECT_EQ(de_text__glyph_job_at(c, idx)->glyph, g + 100000u);
    }
    EXPECT_EQ(de_text__glyph_lookup(c, 0, 99999u, false), UINT32_MAX);
    EXPECT_EQ(de_text__glyph_lookup(c, 0, 100000u, true), first); /* Deduplicated. */
    EXPECT_EQ(c->count, first + N);
}
/* DENG-1382: accented Latin outside the baked ASCII set must come back with real glyph boxes. */
TEST_F(glyph_cache, accented_latin_runtime_glyphs_are_not_blank, runtime_fx) {
    const u32 text[] = {0x015c, 0x00fd, 0x00f1, 0x00e7, ' ',    0x00c7, 0x00f6,
                        0x00f1, 0x0192, 0x013c, 0x00ee, 0x00e7, 0x0163};
    de_text_font *font = de_text__font_get(f->t, f->latin);
    ASSERT_TRUE(font != NULL);
    de_font owner[16];
    u32 glyph[16], n = 0;
    for (u32 i = 0; i < sizeof text / sizeof *text; ++i) {
        if (text[i] == ' ')
            continue;
        ASSERT_TRUE(de_text__resolve(f->t, f->latin, text[i], &owner[n], &glyph[n]));
        de_text_glyph_entry entry;
        if (!de_text__glyph(f->t, owner[n], glyph[n], &entry))
            ASSERT_TRUE(entry.missing);
        ++n;
    }
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    for (u32 i = 0; i < n; ++i) {
        de_text_glyph_entry entry;
        ASSERT_TRUE(de_text__glyph(f->t, owner[i], glyph[i], &entry));
        EXPECT_FALSE(entry.missing);
        EXPECT_GT(entry.w, 0u);
        EXPECT_GT(entry.h, 0u);
        EXPECT_TRUE(entry.advance > 0.0f);
        const u8 *page = de_text__page_data(f->t, owner[i], entry.page);
        ASSERT_TRUE(page != NULL);
        bool ink = false;
        for (u32 y = 0; y < entry.h && !ink; ++y)
            for (u32 x = 0; x < entry.w && !ink; ++x) {
                const u8 *px = page + 4 * ((u64)(entry.y + y) * font->width + entry.x + x);
                ink = px[0] || px[1] || px[2];
            }
        EXPECT_TRUE(ink);
    }
}
/* DENG-1382: the UI rebuilds a layout whenever the font generation moves; after the runtime
 * glyphs land, every letter of the pseudo-localized line must have a drawn quad. */
TEST_F(glyph_cache, accented_latin_layout_gets_a_quad_per_letter, runtime_fx) {
    const char *text = "\xc5\x9c\xc3\xbd\xc3\xb1\xc3\xa7 \xc3\x87\xc3\xb6\xc3\xb1\xc6\x92\xc4\xbc"
                       "\xc3\xae\xc3\xa7\xc5\xa3";
    de_text_style style = {.font = f->latin, .size_px = 20, .color = {1, 1, 1, 1}};
    de_text_layout_desc desc = {.utf8 = {text, strlen(text)}, .style = &style, .max_width = 400};
    de_glyph_quad quads[32];
    u32 count = 0, first = UINT32_MAX;
    for (u32 frame = 0; frame < 8; ++frame) {
        de_text_layout *l = NULL;
        ASSERT_EQ(de_text_layout_build(f->t, &desc, NULL, &l), DE_OK);
        count = de_text_layout_quads(l, quads, 32);
        de_text_layout_free(l);
        if (first == UINT32_MAX)
            first = count;
        if (count == 12)
            break;
        de_text__glyph_jobs_wait(f->t);
        de_text_update(f->t);
    }
    /* The font bakes ASCII only, so the first layout has no quads for these letters: they are
     * generated in the background and appear once de_text_update integrates them. A caller that
     * captures a frame before de_text_get_stats().runtime_pending is zero sees blanks. */
    EXPECT_LT(first, 12u);
    EXPECT_EQ(count, 12u);
}
/* The pseudo-localizer's whole alphabet (src/text/loc/pseudo_loc.c): every letter must resolve in
 * the primary font and come back with ink once its runtime glyph is integrated. */
TEST_F(glyph_cache, pseudo_loc_alphabet_renders_without_blanks, runtime_fx) {
    static const u32 alphabet[] = {
        0xe1,   0x180,  0xe7,   0x10f,  0xeb,   0x192,  0x11f,  0x127,  0xef,   0x135,
        0x137,  0x13e,  0x271,  0xf1,   0xf6,   0xfe,   0x24b,  0x159,  0x161,  0x165,
        0xfc,   0x1e7d, 0x175,  0x1e8b, 0xff,   0x17e,  0xc1,   0x181,  0xc7,   0x10e,
        0xcb,   0x191,  0x11e,  0x126,  0xcf,   0x134,  0x136,  0x13d,  0x1e40, 0xd1,
        0xd6,   0xde,   0x24a,  0x158,  0x160,  0x164,  0xdc,   0x1e7c, 0x174,  0x1e8a,
        0x178,  0x17d};
    const u32 total = (u32)(sizeof alphabet / sizeof *alphabet);
    de_font owner[64];
    u32 glyph[64];
    for (u32 i = 0; i < total; ++i) {
        ASSERT_TRUE(de_text__resolve(f->t, f->latin, alphabet[i], &owner[i], &glyph[i]));
        de_text_glyph_entry entry;
        (void)de_text__glyph(f->t, owner[i], glyph[i], &entry);
    }
    de_text__glyph_jobs_wait(f->t);
    de_text_update(f->t);
    for (u32 i = 0; i < total; ++i) {
        de_text_glyph_entry entry;
        ASSERT_TRUE(de_text__glyph(f->t, owner[i], glyph[i], &entry));
        EXPECT_FALSE(entry.missing);
        if (entry.w == 0 || entry.h == 0)
            printf("blank glyph for U+%04X\n", alphabet[i]);
        EXPECT_TRUE(entry.w > 0 && entry.h > 0);
    }
}
