#ifndef DE_AUDIO_STREAMING_PLAYBACK_H
#define DE_AUDIO_STREAMING_PLAYBACK_H
#include "source_test_util.h"
/* Paced playback of a cooked streamed sound: pumps the null device at `speed` times realtime
 * and checks that the streaming worker kept up (no underruns, no RT guard hits).
 * DENG-906: 8x leaves the worker ~6 ms of decode per 48 ms of audio, which a loaded host
 * (parallel ctest, GPU goldens) does not always give it. The default tests use the loaded speed;
 * the strict 8x check is audio_streaming_strict (label bench, Release/Shipping only). */
#define STREAMING_STRICT_SPEED 8u
#define STREAMING_LOADED_SPEED 2u
static inline void streaming_playback(bool opus, bool loop, u32 speed) {
    de__sound_asset *asset = source_cooked(opus, 48000 * 60, loop);
    EXPECT_TRUE(asset->resident == NULL);
    EXPECT_TRUE(asset->metadata_size < asset->view.data_size);
    de_audio *a = test_audio_manual(4, 0);
    de__audio_source *source = NULL;
    ASSERT_EQ(de__source_stream(a, asset, &source), DE_OK);
    f32 boundary[256 * 8] = {0};
    if (loop) {
        de__sound_decoder *reference = NULL;
        ASSERT_EQ(de__decoder_create(de_heap_allocator(), asset, &reference), DE_OK);
        f32 discard[1024 * 8];
        for (u32 at = 0; at < 48000;) {
            u32 n = 48000 - at;
            if (n > 1024)
                n = 1024;
            ASSERT_EQ(de__decoder_read(reference, discard, n), n);
            at += n;
        }
        ASSERT_EQ(de__decoder_read(reference, boundary, 256), 256u);
        de__decoder_destroy(reference);
    }
    u32 source_channels = asset->view.channels;
    de__sound_asset_release(asset);
    de_play_desc desc = {0};
    desc.loop = loop;
    de_voice v = de__voice_play_source(a, source, &desc);
    ASSERT_TRUE(v.id != 0);
    u32 before = de_audio_get_stats(a).underruns;
    u64 hits = de__rt_guard_hits();
    u32 frames = loop ? 48000 * 4 : 48000 * 60;
    u64 start = de_time_now_ns();
    for (u32 done = 0; done < frames;) {
        u32 n = frames - done;
        if (n > 256)
            n = 256;
        f32 capture[512];
        de__audio_null_pump(a, n, capture);
        if (loop && done <= 96000 && done + n > 96000) {
            u32 offset = 96000 - done;
            for (u32 f = offset; f < n; ++f) {
                f32 expected = boundary[(f - offset) * source_channels];
                if (source_channels == 1)
                    expected *= 0.70710678118f;
                EXPECT_FLOAT_EQ(capture[f * 2], expected, 0.002);
            }
        }
        done += n;
        u64 due = start + (u64)done * 1000000000ull / (48000u * speed);
        u64 now = de_time_now_ns();
        if (due > now)
            de_sleep_ns(due - now);
    }
    EXPECT_EQ(de_audio_get_stats(a).underruns, before);
    EXPECT_EQ(de__rt_guard_hits(), hits);
    if (loop)
        EXPECT_TRUE(de_audio_playing(a, v));
    else {
        de__audio_null_pump(a, 256, NULL);
        EXPECT_FALSE(de_audio_playing(a, v));
    }
    de_audio_destroy(a);
    de_io_shutdown();
}
#endif
