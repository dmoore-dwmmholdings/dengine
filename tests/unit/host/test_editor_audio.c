/* DENG-1222: audio.preview and audio.previewStop (DIDE protocol 1.39, DIDE-136) through the real
 * handlers and the generated protocol readers and writers, on the null audio backend pumped by
 * hand (no audio device). The sound is cooked in-process from a manifest. */
#include "de_test.h"
#if !defined(DE_SHIPPING) && DE_HAS_AUDIO
#include "host/editor/editor_internal.h"
#include "audio/audio_internal.h"
#include <dengine/de_asset.h>
#include <dengine/de_audio.h>
#include <dengine/de_platform.h>
#include <stdlib.h>
#include <string.h>

#define STORAGE  (1u << 20)
#define RESPONSE (16u << 10)
#define PARAMS   (16u << 10)
#define FRAMES   4800u
#define RATE     48000u

typedef struct au_fx {
    de_engine engine;
    de__editor editor;
    de_asset_system *assets;
    de_audio *audio;
    unsigned char *storage;
    char *response;
    char *params;
    mpack_tree_t tree;
    bool parsed;
} au_fx;

static void put32(u8 *p, u32 v) {
    p[0] = (u8)v, p[1] = (u8)(v >> 8), p[2] = (u8)(v >> 16), p[3] = (u8)(v >> 24);
}

/* A mono 16-bit wave of `frames` frames (a ramp, so it is never silent). */
static void write_wave(const char *path, u32 frames) {
    const u32 size = 44u + frames * 2u;
    u8 *b = (u8 *)calloc(1, size);
    ASSERT_TRUE(b != NULL);
    memcpy(b, "RIFF", 4);
    put32(b + 4, size - 8u);
    memcpy(b + 8, "WAVEfmt ", 8);
    put32(b + 16, 16);
    b[20] = 1;
    b[22] = 1;
    put32(b + 24, RATE);
    put32(b + 28, RATE * 2u);
    b[32] = 2;
    b[34] = 16;
    memcpy(b + 36, "data", 4);
    put32(b + 40, frames * 2u);
    for (u32 i = 0; i < frames; ++i) {
        const i16 s = (i16)(1000 + (i % 1000));
        b[44 + 2 * i] = (u8)s;
        b[45 + 2 * i] = (u8)((u16)s >> 8);
    }
    ASSERT_EQ(de_file_write_all_atomic(path, b, size), DE_OK);
    free(b);
}

static void au_mount(void) {
    static bool mounted;
    if (!mounted) {
        ASSERT_EQ(de_fs_mount("edaudio", DE_EDITOR_AUDIO_TMP, DE_MOUNT_WRITABLE, 0), DE_OK);
        mounted = true;
    }
}

static void au_fx_setup(au_fx *f) {
    memset(f, 0, sizeof *f);
    de_fp_env_init_thread();
    au_mount();
    write_wave("edaudio:/click.wav", FRAMES);
    static const char manifest[] =
        "[assets]\n\"sfx/click\"={type=\"sound\",source=\"click.wav\"}\n";
    ASSERT_EQ(de_file_write_all_atomic("edaudio:/assets.toml", manifest, sizeof manifest - 1),
              DE_OK);
    de_asset_system_desc desc = {0};
    desc.cache_dir = "edaudio:/cache";
    ASSERT_EQ(de_asset_system_create(&desc, &f->assets), DE_OK);
    ASSERT_EQ(de_audio_register_sound_type(f->assets), DE_OK);
    ASSERT_EQ(de_asset_manifest_load(f->assets, "edaudio:/assets.toml"), DE_OK);
    de_audio_desc ad = {0};
    ad.backend = DE_AUDIO_NULL;
    ad.assets = f->assets;
    ad.max_voices = 8;
    de__audio_create_opts opts = {.null_manual = true};
    ASSERT_EQ(de__audio_create_ex(&ad, &opts, &f->audio), DE_OK);
    f->engine.assets = f->assets;
    f->engine.audio = f->audio;
    f->editor.e = &f->engine;
    f->editor.mode = DE_EP_WORLD_MODE_EDIT;
    f->storage = (unsigned char *)malloc(STORAGE);
    f->response = (char *)malloc(RESPONSE);
    f->params = (char *)malloc(PARAMS);
    ASSERT_TRUE(f->storage != NULL && f->response != NULL && f->params != NULL);
    de__ed_audio_register(&f->editor);
}
static void au_fx_teardown(au_fx *f) {
    if (f->parsed)
        mpack_tree_destroy(&f->tree);
    for (u32 i = 0; i < f->editor.reset_count; ++i)
        f->editor.resets[i](&f->editor);
    if (f->audio != NULL)
        de_audio_destroy(f->audio);
    if (f->assets != NULL)
        de_asset_system_destroy(f->assets);
    free(f->storage);
    free(f->response);
    free(f->params);
}

static void pump(au_fx *f, u32 frames) {
    static f32 out[2 * 1024];
    while (frames > 0) {
        const u32 n = frames < 1024u ? frames : 1024u;
        de__audio_null_pump(f->audio, n, out);
        frames -= n;
    }
    for (u32 i = 0; i < f->editor.tick_count; ++i)
        f->editor.ticks[i](&f->editor);
}

static mpack_node_t call(au_fx *f, de_ep_method m, const void *params) {
    mpack_writer_t w;
    mpack_writer_init(&w, f->params, PARAMS);
    if (m == DE_EP_METHOD_AUDIO_PREVIEW)
        de_ep_write_audio_preview_params(&w, (const de_ep_audio_preview_params *)params);
    else
        de_ep_write_audio_voice_params(&w, (const de_ep_audio_voice_params *)params);
    const size_t psize = mpack_writer_buffer_used(&w);
    ASSERT_EQ(mpack_writer_destroy(&w), mpack_ok);
    const de_ep_request req = {.id = 7, .method = de_ep_cstr("audio"), .params = {f->params, psize}};
    ASSERT_TRUE(f->editor.handlers[m] != NULL);
    de_ep_arena a = {f->storage, STORAGE, 0};
    mpack_writer_init(&w, f->response, RESPONSE);
    f->editor.handlers[m](&f->editor, &req, &a, &w);
    const size_t size = mpack_writer_buffer_used(&w);
    ASSERT_EQ(mpack_writer_destroy(&w), mpack_ok);
    if (f->parsed)
        mpack_tree_destroy(&f->tree);
    mpack_tree_init_data(&f->tree, f->response, size);
    mpack_tree_parse(&f->tree);
    f->parsed = true;
    ASSERT_EQ(mpack_tree_error(&f->tree), mpack_ok);
    mpack_node_t root = mpack_tree_root(&f->tree);
    ASSERT_EQ(mpack_node_u64(mpack_node_map_cstr(root, "id")), 7u);
    return root;
}
static mpack_node_t result_of(mpack_node_t root) {
    ASSERT_FALSE(mpack_node_map_contains_cstr(root, "error"));
    return mpack_node_map_cstr(root, "result");
}
static void expect_error(mpack_node_t root, de_ep_error code) {
    EXPECT_FALSE(mpack_node_map_contains_cstr(root, "result"));
    mpack_node_t error = mpack_node_map_cstr(root, "error");
    EXPECT_EQ(mpack_node_i32(mpack_node_map_cstr(error, "code")), (i32)code);
}

static de_ep_audio_preview_params click(void) {
    de_ep_audio_preview_params p;
    memset(&p, 0, sizeof p);
    p.asset = de_ep_cstr("sfx/click");
    return p;
}

static bool has_cap(const de__editor *ed, const char *cap) {
    for (u32 i = 0; i < ed->cap_count; ++i)
        if (strcmp(ed->caps[i], cap) == 0)
            return true;
    return false;
}

TEST_F(editor_audio, capability_is_offered_with_a_mixer, au_fx) {
    EXPECT_TRUE(has_cap(&f->editor, "audio.preview"));
}

TEST(editor_audio, no_mixer_offers_no_capability) {
    de_engine engine;
    de__editor editor;
    memset(&engine, 0, sizeof engine);
    memset(&editor, 0, sizeof editor);
    editor.e = &engine;
    de__ed_audio_register(&editor);
    EXPECT_FALSE(has_cap(&editor, "audio.preview"));
    EXPECT_TRUE(editor.handlers[DE_EP_METHOD_AUDIO_PREVIEW] == NULL);
    EXPECT_TRUE(editor.handlers[DE_EP_METHOD_AUDIO_PREVIEW_STOP] == NULL);
}

TEST_F(editor_audio, preview_plays_and_reports_the_sound, au_fx) {
    de_ep_audio_preview_params p = click();
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    const u32 voice = mpack_node_u32(mpack_node_map_cstr(r, "voice"));
    EXPECT_TRUE(voice != 0);
    EXPECT_EQ(mpack_node_u32(mpack_node_map_cstr(r, "sampleRate")), RATE);
    EXPECT_EQ(mpack_node_u32(mpack_node_map_cstr(r, "channels")), 1u);
    EXPECT_FLOAT_EQ(mpack_node_float(mpack_node_map_cstr(r, "durationSeconds")),
                    (f32)FRAMES / (f32)RATE, 1e-6);
    EXPECT_TRUE(de_audio_playing(f->audio, (de_voice){voice}));
}

TEST_F(editor_audio, unknown_asset_is_not_found, au_fx) {
    de_ep_audio_preview_params p = click();
    p.asset = de_ep_cstr("sfx/missing");
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_NOT_FOUND);
}

TEST_F(editor_audio, bad_loop_points_are_invalid_params, au_fx) {
    de_ep_audio_preview_params p = click();
    p.loop = true;
    p.has_loop_start = p.has_loop_end = true;
    p.loop_start = 100;
    p.loop_end = 100;
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
    p.loop_end = 50;
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
    p.loop_start = 0;
    p.loop_end = FRAMES + 1u; /* past the end */
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
    p.has_loop_start = false; /* loopEnd 0 with the default loopStart 0 */
    p.loop_end = 0;
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
}

TEST_F(editor_audio, bad_start_is_invalid_params, au_fx) {
    de_ep_audio_preview_params p = click();
    p.has_start_seconds = true;
    p.start_seconds = -1.0f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
    p.start_seconds = 1.0f; /* the sound is 0.1 s */
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_INVALID_PARAMS);
}

TEST_F(editor_audio, bus_by_name, au_fx) {
    const de_bus music = de_audio_bus_create(f->audio, "music", de_audio_master(f->audio));
    ASSERT_TRUE(DE_HANDLE_VALID(music));
    de_ep_audio_preview_params p = click();
    p.has_bus = true;
    p.bus = de_ep_cstr("music");
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    p.bus = de_ep_cstr("master");
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    p.bus = de_ep_cstr("nope");
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p), DE_EP_ERR_NOT_FOUND);
}

TEST_F(editor_audio, looping_preview_keeps_playing_until_stopped, au_fx) {
    de_ep_audio_preview_params p = click();
    p.loop = true;
    p.has_loop_start = p.has_loop_end = true;
    p.loop_start = 100;
    p.loop_end = 600;
    p.has_start_seconds = true;
    p.start_seconds = 0.001f;
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    const u32 voice = mpack_node_u32(mpack_node_map_cstr(r, "voice"));
    pump(f, 4u * FRAMES);
    EXPECT_TRUE(de_audio_playing(f->audio, (de_voice){voice}));
    de_ep_audio_voice_params s = {.voice = voice};
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW_STOP, &s));
    pump(f, 2048);
    EXPECT_FALSE(de_audio_playing(f->audio, (de_voice){voice}));
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_STOP, &s), DE_EP_ERR_NOT_FOUND);
}

TEST_F(editor_audio, stop_of_an_unknown_or_ended_voice_is_not_found, au_fx) {
    de_ep_audio_voice_params s = {.voice = 12345};
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_STOP, &s), DE_EP_ERR_NOT_FOUND);
    de_ep_audio_preview_params p = click();
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    s.voice = mpack_node_u32(mpack_node_map_cstr(r, "voice"));
    pump(f, 2u * FRAMES); /* a one-shot of FRAMES frames ends */
    EXPECT_FALSE(de_audio_playing(f->audio, (de_voice){s.voice}));
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_STOP, &s), DE_EP_ERR_NOT_FOUND);
}

TEST_F(editor_audio, disconnect_stops_every_preview, au_fx) {
    de_ep_audio_preview_params p = click();
    p.loop = true;
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    const u32 voice = mpack_node_u32(mpack_node_map_cstr(r, "voice"));
    for (u32 i = 0; i < f->editor.reset_count; ++i)
        f->editor.resets[i](&f->editor);
    pump(f, 2048);
    EXPECT_FALSE(de_audio_playing(f->audio, (de_voice){voice}));
}

#else
TEST(editor_audio, skipped_without_audio) {
    EXPECT_TRUE(true);
}
#endif
