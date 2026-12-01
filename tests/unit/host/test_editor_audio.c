/* DENG-1222: audio.preview and audio.previewStop (DIDE protocol 1.39, DIDE-136) through the real
 * handlers and the generated protocol readers and writers, on the null audio backend pumped by
 * hand (no audio device). The sound is cooked in-process from a manifest. */
#include "de_test.h"
#if !defined(DE_SHIPPING) && DE_HAS_AUDIO
#include "host/editor/editor_internal.h"
#include "audio/audio_internal.h"
#include "audio/audio_mixer.h"   /* DENG-1223 */
#include "audio/audio_preview.h" /* DENG-1223 */
#include <dengine/de_asset.h>
#include <dengine/de_audio.h>
#include <dengine/de_ecs.h>     /* DENG-1224 */
#include <dengine/de_reflect.h> /* DENG-1224 */
#include <dengine/de_platform.h>
#include <math.h>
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
    switch (m) {
    case DE_EP_METHOD_AUDIO_PREVIEW:
        de_ep_write_audio_preview_params(&w, (const de_ep_audio_preview_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_LOAD_MIXER: /* DENG-1223 */
        de_ep_write_audio_load_mixer_params(&w, (const de_ep_audio_load_mixer_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM:
        de_ep_write_audio_effect_param_params(&w, (const de_ep_audio_effect_param_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_SET_BUS_STATE:
        de_ep_write_audio_bus_state_params(&w, (const de_ep_audio_bus_state_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT:
        de_ep_write_audio_snapshot_params(&w, (const de_ep_audio_snapshot_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE:
        de_ep_write_audio_meters_subscribe_params(
            &w, (const de_ep_audio_meters_subscribe_params *)params);
        break;
    case DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE: /* DENG-1224 */
        de_ep_write_audio_voices_subscribe_params(
            &w, (const de_ep_audio_voices_subscribe_params *)params);
        break;
    default:
        de_ep_write_audio_voice_params(&w, (const de_ep_audio_voice_params *)params);
        break;
    }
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


/* ---------- DENG-1223: audio.mixer (DIDE protocol 1.39) ---------- */

static const char MIXER[] =
    "[mixer]\nducking = [{ target = \"music\", key = \"dialogue\", depth_db = -12.0 }]\n"
    "[buses.master]\n"
    "[buses.music]\nparent = \"master\"\nvolume_db = -6.0\n"
    "effects = [{ kind = \"reverb\", wet = 0.2 }, { kind = \"lowpass\" }]\n"
    "[buses.sfx]\nparent = \"master\"\n"
    "[buses.dialogue]\nparent = \"master\"\n"
    "[snapshots.pause]\nmusic = { volume_db = -18.0 }\nsfx = { mute = true }\n";

static mpack_node_t load_text(au_fx *f, const char *text) {
    de_ep_audio_load_mixer_params p;
    memset(&p, 0, sizeof p);
    p.path = de_ep_cstr("audio/main.mixer.toml");
    p.has_text = true;
    p.text = de_ep_cstr(text);
    return call(f, DE_EP_METHOD_AUDIO_LOAD_MIXER, &p);
}

static mpack_node_t bus_state(au_fx *f, const char *bus, int solo, int mute) {
    de_ep_audio_bus_state_params p;
    memset(&p, 0, sizeof p);
    p.bus = de_ep_cstr(bus);
    p.has_solo = solo >= 0;
    p.solo = solo > 0;
    p.has_mute = mute >= 0;
    p.mute = mute > 0;
    return call(f, DE_EP_METHOD_AUDIO_SET_BUS_STATE, &p);
}

static u32 meters_subscribe(au_fx *f) {
    de_ep_audio_meters_subscribe_params p;
    memset(&p, 0, sizeof p);
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE, &p));
    return (u32)mpack_node_u64(mpack_node_map_cstr(r, "subscription"));
}

/* Mixes `frames` without the editor ticks, so the meter tick does not take the sample first. */
static void pump_audio(au_fx *f, u32 frames) {
    static f32 out[2 * 1024];
    for (; frames > 0; frames -= frames < 1024u ? frames : 1024u)
        de__audio_null_pump(f->audio, frames < 1024u ? frames : 1024u, out);
}

static const de_ep_audio_bus_meter *meter_of(const de_ep_audio_meter_sample *s, const char *bus) {
    for (u32 i = 0; i < s->buses.count; ++i)
        if (s->buses.items[i].bus.len == strlen(bus) &&
            memcmp(s->buses.items[i].bus.ptr, bus, s->buses.items[i].bus.len) == 0)
            return &s->buses.items[i];
    return NULL;
}

TEST_F(editor_audio, mixer_capability_is_offered_with_a_mixer, au_fx) {
    EXPECT_TRUE(has_cap(&f->editor, "audio.mixer"));
}

TEST(editor_audio, no_mixer_offers_no_mixer_capability) {
    de_engine engine;
    de__editor editor;
    memset(&engine, 0, sizeof engine);
    memset(&editor, 0, sizeof editor);
    editor.e = &engine;
    de__ed_audio_register(&editor);
    EXPECT_FALSE(has_cap(&editor, "audio.mixer"));
    EXPECT_TRUE(editor.handlers[DE_EP_METHOD_AUDIO_LOAD_MIXER] == NULL);
    EXPECT_TRUE(editor.handlers[DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE] == NULL);
}

TEST_F(editor_audio, load_mixer_returns_buses_parents_first, au_fx) {
    mpack_node_t r = result_of(load_text(f, MIXER));
    mpack_node_t buses = mpack_node_map_cstr(r, "buses");
    ASSERT_EQ(mpack_node_array_length(buses), 4u);
    char name[16];
    mpack_node_copy_cstr(mpack_node_array_at(buses, 0), name, sizeof name);
    EXPECT_STREQ(name, "master");
    mpack_node_copy_cstr(mpack_node_array_at(buses, 2), name, sizeof name);
    EXPECT_STREQ(name, "music");
    EXPECT_EQ(mpack_node_u64(mpack_node_map_cstr(r, "effects")), 2u);
    /* The buses exist in the game's mixer, by name. */
    de_ep_audio_preview_params p = click();
    p.has_bus = true;
    p.bus = de_ep_cstr("dialogue");
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
}

TEST_F(editor_audio, refused_mixer_text_is_invalid_params_and_keeps_the_mix, au_fx) {
    (void)result_of(load_text(f, MIXER));
    mpack_node_t root = load_text(f, "[buses.music]\nparent = \"master\"\n");
    expect_error(root, DE_EP_ERR_INVALID_PARAMS);
    char msg[128];
    mpack_node_copy_cstr(mpack_node_map_cstr(mpack_node_map_cstr(root, "error"), "message"), msg,
                         sizeof msg);
    EXPECT_TRUE(strstr(msg, "audio/main.mixer.toml: no master bus") != NULL);
    (void)result_of(bus_state(f, "dialogue", -1, 1)); /* the first mixer still runs */
}

TEST_F(editor_audio, missing_mixer_file_is_not_found, au_fx) {
    de_ep_audio_load_mixer_params p;
    memset(&p, 0, sizeof p);
    p.path = de_ep_cstr("audio/none.mixer.toml");
    expect_error(call(f, DE_EP_METHOD_AUDIO_LOAD_MIXER, &p), DE_EP_ERR_NOT_FOUND);
}

TEST_F(editor_audio, reload_keeps_a_same_name_bus_and_its_voice, au_fx) {
    const de_bus music = de_audio_bus_create(f->audio, "music", de_audio_master(f->audio));
    ASSERT_TRUE(DE_HANDLE_VALID(music));
    (void)result_of(load_text(f, MIXER));
    de_ep_audio_preview_params p = click();
    p.has_bus = true;
    p.bus = de_ep_cstr("music");
    p.loop = true;
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    const u64 voice = mpack_node_u64(mpack_node_map_cstr(r, "voice"));
    pump(f, 512);
    /* music moves under a new group bus; the game's handle and the voice stay. */
    (void)result_of(load_text(f, "[buses.master]\n[buses.group]\nparent = \"master\"\n"
                                 "[buses.music]\nparent = \"group\"\n"));
    pump(f, 512);
    EXPECT_TRUE(de__audio_bus_find(f->audio, "music").id == music.id);
    de_ep_audio_voice_params v = {.voice = (u32)voice};
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW_STOP, &v));
}

TEST_F(editor_audio, solo_and_mute_set_the_audible_flags, au_fx) {
    EXPECT_EQ(meters_subscribe(f) != 0, true);
    expect_error(bus_state(f, "music", 1, -1), DE_EP_ERR_INVALID_PARAMS); /* no mixer yet */
    (void)result_of(load_text(f, MIXER));
    const u32 sub = meters_subscribe(f);
    expect_error(bus_state(f, "nope", 1, -1), DE_EP_ERR_INVALID_PARAMS);
    (void)result_of(bus_state(f, "music", 1, -1));
    (void)result_of(bus_state(f, "sfx", -1, 1));
    de_ep_audio_meter_sample s;
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    ASSERT_EQ(s.buses.count, 4u);
    EXPECT_TRUE(meter_of(&s, "master")->audible); /* parent of the soloed bus */
    EXPECT_TRUE(meter_of(&s, "music")->audible);
    EXPECT_TRUE(meter_of(&s, "music")->solo);
    EXPECT_FALSE(meter_of(&s, "dialogue")->audible); /* silenced by the solo */
    EXPECT_FALSE(meter_of(&s, "sfx")->audible);
    EXPECT_TRUE(meter_of(&s, "sfx")->mute);
    EXPECT_FALSE(s.has_snapshot);
    /* A reload clears solo and mute. */
    (void)result_of(load_text(f, MIXER));
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    EXPECT_FALSE(meter_of(&s, "music")->solo);
    EXPECT_FALSE(meter_of(&s, "sfx")->mute);
    EXPECT_TRUE(meter_of(&s, "dialogue")->audible);
}

TEST_F(editor_audio, snapshot_preview, au_fx) {
    de_ep_audio_snapshot_params p;
    memset(&p, 0, sizeof p);
    p.has_name = true;
    p.name = de_ep_cstr("pause");
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, &p), DE_EP_ERR_INVALID_PARAMS);
    (void)result_of(load_text(f, MIXER));
    const u32 sub = meters_subscribe(f);
    p.name = de_ep_cstr("nope");
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, &p), DE_EP_ERR_INVALID_PARAMS);
    p.name = de_ep_cstr("pause");
    p.has_fade_seconds = true;
    p.fade_seconds = 61.0f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, &p), DE_EP_ERR_INVALID_PARAMS);
    p.fade_seconds = 0.0f;
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, &p));
    de_ep_audio_meter_sample s;
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    ASSERT_TRUE(s.has_snapshot);
    EXPECT_EQ(s.snapshot.len, 5u);
    EXPECT_FALSE(meter_of(&s, "sfx")->audible); /* the snapshot mutes it */
    EXPECT_FALSE(meter_of(&s, "sfx")->mute);    /* but the live mute is off */
    p.has_name = false; /* back to the base mix */
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, &p));
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    EXPECT_FALSE(s.has_snapshot);
    EXPECT_TRUE(meter_of(&s, "sfx")->audible);
}

TEST_F(editor_audio, effect_param_checks, au_fx) {
    de_ep_audio_effect_param_params p;
    memset(&p, 0, sizeof p);
    p.bus = de_ep_cstr("music");
    p.param = de_ep_cstr("wet");
    p.value = 0.5f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p), DE_EP_ERR_INVALID_PARAMS);
    (void)result_of(load_text(f, MIXER));
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p));
    p.value = 2.0f; /* wet is 0 to 1 */
    expect_error(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p), DE_EP_ERR_INVALID_PARAMS);
    p.value = 0.5f;
    p.param = de_ep_cstr("size");
    expect_error(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p), DE_EP_ERR_INVALID_PARAMS);
    p.param = de_ep_cstr("wet");
    p.effect = 2;
    expect_error(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p), DE_EP_ERR_INVALID_PARAMS);
    p.effect = 0;
    p.bus = de_ep_cstr("nope");
    expect_error(call(f, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, &p), DE_EP_ERR_INVALID_PARAMS);
}

TEST_F(editor_audio, meters_follow_the_signal, au_fx) {
    (void)result_of(load_text(f, MIXER));
    const u32 sub = meters_subscribe(f);
    EXPECT_GE(sub, 0x40000u);
    de_ep_audio_preview_params p = click();
    p.has_bus = true;
    p.bus = de_ep_cstr("sfx");
    p.loop = true;
    (void)result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    pump_audio(f, 2048);
    de_ep_audio_meter_sample s;
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    EXPECT_EQ(s.subscription, sub);
    EXPECT_TRUE(meter_of(&s, "sfx")->peak_db > -120.0f);
    EXPECT_TRUE(meter_of(&s, "sfx")->rms_db > -120.0f);
    EXPECT_TRUE(meter_of(&s, "sfx")->rms_db <= meter_of(&s, "sfx")->peak_db);
    EXPECT_TRUE(meter_of(&s, "master")->peak_db > -120.0f);
    EXPECT_FLOAT_EQ(meter_of(&s, "dialogue")->peak_db, -120.0f, 1e-6);
    EXPECT_FLOAT_EQ(meter_of(&s, "dialogue")->rms_db, -120.0f, 1e-6);
    EXPECT_FLOAT_EQ(meter_of(&s, "sfx")->gain_reduction_db, 0.0f, 1e-6);
    /* Muted: the bus meters silence. */
    (void)result_of(bus_state(f, "sfx", -1, 1));
    pump_audio(f, 2048);
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    pump_audio(f, 2048);
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    EXPECT_FLOAT_EQ(meter_of(&s, "sfx")->peak_db, -120.0f, 1e-6);
}

TEST_F(editor_audio, meters_rate_and_unsubscribe, au_fx) {
    de_ep_audio_meters_subscribe_params p = {.has_rate_hz = true, .rate_hz = 0.5f};
    expect_error(call(f, DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE, &p), DE_EP_ERR_INVALID_PARAMS);
    p.rate_hz = 61.0f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE, &p), DE_EP_ERR_INVALID_PARAMS);
    p.rate_hz = 60.0f;
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE, &p));
    const u32 sub = (u32)mpack_node_u64(mpack_node_map_cstr(r, "subscription"));
    de_ep_audio_meter_sample s;
    ASSERT_TRUE(de__ed_audio_meter_sample(&f->editor, sub, &s));
    EXPECT_EQ(s.buses.count, 0u); /* no mixer loaded: no rows */
    EXPECT_TRUE(de__ed_audio_unsubscribe(sub));
    EXPECT_FALSE(de__ed_audio_unsubscribe(sub));
    EXPECT_FALSE(de__ed_audio_meter_sample(&f->editor, sub, &s));
}

/* ---- DENG-1224: audio.spatial (audio.voices) ---------------------------------------------- */

TEST_F(editor_audio, spatial_capability_is_offered_with_a_mixer, au_fx) {
    EXPECT_TRUE(has_cap(&f->editor, "audio.spatial"));
    EXPECT_TRUE(f->editor.handlers[DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE] != NULL);
}

TEST(editor_audio, no_mixer_offers_no_spatial_capability) {
    de_engine engine;
    de__editor editor;
    memset(&engine, 0, sizeof engine);
    memset(&editor, 0, sizeof editor);
    editor.e = &engine;
    de__ed_audio_register(&editor);
    EXPECT_FALSE(has_cap(&editor, "audio.spatial"));
    EXPECT_TRUE(editor.handlers[DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE] == NULL);
}

static u32 voices_subscribe(au_fx *f) {
    de_ep_audio_voices_subscribe_params p;
    memset(&p, 0, sizeof p);
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE, &p));
    return (u32)mpack_node_u64(mpack_node_map_cstr(r, "subscription"));
}

static bool str_is(de_ep_str s, const char *c) {
    return s.len == strlen(c) && memcmp(s.ptr, c, s.len) == 0;
}

TEST_F(editor_audio, voices_rate_busy_and_unsubscribe, au_fx) {
    de_ep_audio_voices_subscribe_params p = {.has_rate_hz = true, .rate_hz = 0.5f};
    expect_error(call(f, DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE, &p), DE_EP_ERR_INVALID_PARAMS);
    p.rate_hz = 61.0f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE, &p), DE_EP_ERR_INVALID_PARAMS);
    u32 subs[4];
    for (u32 i = 0; i < 4; ++i)
        subs[i] = voices_subscribe(f);
    EXPECT_TRUE(subs[0] != subs[1]);
    EXPECT_FALSE(de__ed_audio_unsubscribe(subs[0])); /* not a meter subscription */
    p.rate_hz = 30.0f;
    expect_error(call(f, DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE, &p), DE_EP_ERR_BUSY);
    de_ep_audio_voice_sample s;
    ASSERT_TRUE(de__ed_audio_voices_sample(&f->editor, subs[0], &s));
    EXPECT_EQ(s.subscription, subs[0]);
    EXPECT_EQ(s.voices.count, 0u);
    EXPECT_EQ(s.active, 0u);
    EXPECT_TRUE(de__ed_audio_voices_unsubscribe(subs[0]));
    EXPECT_FALSE(de__ed_audio_voices_unsubscribe(subs[0]));
    EXPECT_FALSE(de__ed_audio_voices_sample(&f->editor, subs[0], &s));
    EXPECT_EQ(s.subscription, subs[0]); /* untouched on failure */
    for (u32 i = 0; i < f->editor.reset_count; ++i) /* a disconnect drops the rest */
        f->editor.resets[i](&f->editor);
    EXPECT_FALSE(de__ed_audio_voices_unsubscribe(subs[1]));
}

TEST_F(editor_audio, voices_list_previews, au_fx) {
    de_ep_audio_preview_params p = click();
    mpack_node_t r = result_of(call(f, DE_EP_METHOD_AUDIO_PREVIEW, &p));
    const u32 voice = mpack_node_u32(mpack_node_map_cstr(r, "voice"));
    const u32 sub = voices_subscribe(f);
    de_ep_audio_voice_sample s;
    ASSERT_TRUE(de__ed_audio_voices_sample(&f->editor, sub, &s));
    ASSERT_EQ(s.voices.count, 1u);
    const de_ep_audio_voice_row *v = &s.voices.items[0];
    EXPECT_EQ(v->voice, voice);
    EXPECT_TRUE(str_is(v->sound, "sfx/click"));
    EXPECT_TRUE(str_is(v->bus, "master"));
    EXPECT_EQ(v->priority, 255u);
    EXPECT_FALSE(v->has_entity);
    EXPECT_FALSE(v->has_distance);
    EXPECT_FLOAT_EQ(v->gain_db, 0.0f, 1e-6);
    EXPECT_EQ(s.active, 1u);
    EXPECT_EQ(s.virtualized, 0u);
}

static de_entity spawn_at(de_world *w, f64 x) {
    const de_entity e = de_entity_spawn(w);
    de_transform *t = de_entity_add(w, e, de_builtin_components(w).transform);
    t->position = (de_dvec3){x, 0, 0};
    t->rotation = (de_quat){0, 0, 0, 1};
    t->scale = (de_vec3){1, 1, 1};
    return e;
}

static DeAudioSource *add_source(de_world *w, de_entity e, u32 sound) {
    DeAudioSource *s = de_entity_add(w, e, de_component_find(w, "DeAudioSource"));
    s->sound.id = sound;
    s->min_distance = 2.0f;
    s->max_distance = 10.0f;
    s->attenuation = DE_ATTEN_LINEAR;
    return s;
}

TEST_F(editor_audio, voices_list_world_sources_in_play, au_fx) {
    de_type_registry *types = NULL;
    ASSERT_EQ(de_type_registry_create(de_heap_allocator(), &types), DE_OK);
    de_world *w = NULL;
    ASSERT_EQ(de_world_create(&(de_world_desc){.allocator = de_heap_allocator(), .types = types},
                              &w),
              DE_OK);
    f->engine.world = w;
    ASSERT_EQ(de_audio_register_components(w), DE_OK);
    const u32 sound = de__ed_asset_handle(&f->editor, "sfx/click", NULL);
    EXPECT_TRUE(sound != 0);

    const de_entity listener = spawn_at(w, 100.0);
    DeAudioListener *l = de_entity_add(w, listener, de_component_find(w, "DeAudioListener"));
    l->active = true;
    const de_entity near = spawn_at(w, 104.0); /* 4 m: linear 0.75 */
    add_source(w, near, sound)->volume = 1.0f;
    const de_entity far = spawn_at(w, 120.0); /* 20 m: past max, virtual */
    add_source(w, far, sound)->volume = 1.0f;
    const de_entity silent = spawn_at(w, 101.0); /* no sound: no voice */
    add_source(w, silent, 0)->volume = 1.0f;

    const u32 sub = voices_subscribe(f);
    de_ep_audio_voice_sample s;
    ASSERT_TRUE(de__ed_audio_voices_sample(&f->editor, sub, &s));
    EXPECT_EQ(s.voices.count, 0u); /* Edit mode: no world voices */

    f->editor.mode = DE_EP_WORLD_MODE_PLAY;
    ASSERT_TRUE(de__ed_audio_voices_sample(&f->editor, sub, &s));
    ASSERT_EQ(s.voices.count, 2u);
    const de_ep_audio_voice_row *a = &s.voices.items[0], *b = &s.voices.items[1];
    EXPECT_EQ(a->voice, 0x80000000u | (u32)(near.bits & 0x7fffffffu));
    EXPECT_TRUE(a->has_entity && a->entity == near.bits);
    EXPECT_TRUE(a->has_distance);
    EXPECT_FLOAT_EQ(a->distance, 4.0f, 1e-4);
    EXPECT_FLOAT_EQ(a->gain_db, 20.0f * log10f(0.75f), 1e-3);
    EXPECT_EQ(a->priority, 128u);
    EXPECT_TRUE(str_is(a->sound, "sfx/click"));
    EXPECT_TRUE(str_is(a->bus, "master"));
    EXPECT_FALSE(a->virtualized);
    EXPECT_EQ(b->entity, far.bits);
    EXPECT_TRUE(b->virtualized);
    EXPECT_FLOAT_EQ(b->gain_db, -120.0f, 1e-6);
    EXPECT_EQ(s.active, 1u);
    EXPECT_EQ(s.virtualized, 1u);

    l->active = false; /* no active listener: distances from the origin */
    ASSERT_TRUE(de__ed_audio_voices_sample(&f->editor, sub, &s));
    ASSERT_EQ(s.voices.count, 2u);
    EXPECT_EQ(s.virtualized, 2u);

    f->engine.world = NULL;
    de_world_destroy(w);
    de_type_registry_destroy(types);
}

#else
TEST(editor_audio, skipped_without_audio) {
    EXPECT_TRUE(true);
}
#endif
