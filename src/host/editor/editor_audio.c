/* editor_audio.c: audio.preview (DENG-1222; DIDE protocol 1.39, DIDE-136).
 *
 * Methods audio.preview and audio.previewStop. A preview plays a cooked sound on the game's mixer
 * (de_engine.audio), on the bus the IDE names (master when absent). The capability is offered only
 * when the build has audio and the game created a mixer and an asset system: headless and no-audio
 * builds never offer it.
 *
 * Loop points are sample frames at the sound's own rate. An absent loopStart or loopEnd takes the
 * asset's import loop point (else 0 or the end). loopEnd <= loopStart, a loopEnd past the end, a
 * start past the end or a negative startSeconds is invalid_params. An unknown asset, an asset that
 * does not load and an unknown bus are not_found; an asset of another type is invalid_params.
 *
 * Session state: the service keeps each preview voice and the asset load that holds its sound.
 * Ended voices are dropped every frame; a disconnect stops every preview. audio.previewStop of an
 * unknown or ended voice is not_found.
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS /* snprintf */
#endif
#include "host/editor/editor_internal.h"

#if DE_HAS_AUDIO

#include "audio/audio_preview.h"
#include <dengine/de_asset.h>
#include <dengine/de_audio.h>
#include <dengine/de_debug.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define AU_CAP          "audio.preview"
#define AU_MAX_PREVIEWS 32u
#define AU_STOP_FADE    0.005f                 /* 5 ms, as the IDL says */
#define AU_LOAD_WAIT_NS 10000000000ull         /* 10 s, as scene.open waits */

typedef struct au_preview {
    de_voice voice;
    de_load_handle load;
    char sound[256]; /* DENG-1224: the asset path, for audio.voices */
    char bus[64];
} au_preview;

static struct {
    au_preview items[AU_MAX_PREVIEWS];
    u32 count;
} g_au;

static bool au_available(const de__editor *ed) {
    return ed->e != NULL && ed->e->audio != NULL && ed->e->assets != NULL;
}

static void au_drop(de__editor *ed, u32 i) {
    if (DE_HANDLE_VALID(g_au.items[i].load))
        de_asset_release(ed->e->assets, g_au.items[i].load);
    g_au.items[i] = g_au.items[--g_au.count];
}

static void au_sweep(de__editor *ed) {
    if (!au_available(ed))
        return;
    for (u32 i = 0; i < g_au.count;) {
        if (de_audio_playing(ed->e->audio, g_au.items[i].voice))
            ++i;
        else
            au_drop(ed, i);
    }
}

static void au_tick(de__editor *ed) {
    au_sweep(ed);
}

static void au_reset(de__editor *ed) {
    if (!au_available(ed)) {
        g_au.count = 0;
        return;
    }
    while (g_au.count > 0) {
        de_audio_stop(ed->e->audio, g_au.items[g_au.count - 1].voice, AU_STOP_FADE);
        au_drop(ed, g_au.count - 1);
    }
}

static void h_preview(de__editor *ed, const de_ep_request *req, de_ep_arena *a, mpack_writer_t *w) {
    DE__ED_PARAMS(audio_preview, de_ep_audio_preview_params, q);
    if (!au_available(ed)) {
        de__ed_error(w, req->id, DE_EP_ERR_UNSUPPORTED, "audio.preview: no mixer");
        return;
    }
    de_audio *au = ed->e->audio;
    de_asset_system *as = ed->e->assets;
    const char *path = de__ed_cstr(a, q.asset);
    if (path == NULL || path[0] == '\0') {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "audio.preview: empty asset");
        return;
    }
    if (q.has_start_seconds && (!isfinite(q.start_seconds) || q.start_seconds < 0.0f)) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "audio.preview: bad startSeconds");
        return;
    }
    if (q.has_loop_start && q.has_loop_end && q.loop_end <= q.loop_start) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS,
                     "audio.preview: loopEnd %u <= loopStart %u", q.loop_end, q.loop_start);
        return;
    }
    de_bus bus = de_audio_master(au);
    if (q.has_bus) {
        const char *name = de__ed_cstr(a, q.bus);
        bus = de__audio_bus_find(au, name != NULL ? name : "");
        if (!DE_HANDLE_VALID(bus)) {
            de__ed_error(w, req->id, DE_EP_ERR_NOT_FOUND, "audio.preview: no bus '%s'",
                         name != NULL ? name : "");
            return;
        }
    }

    au_sweep(ed);
    if (g_au.count >= AU_MAX_PREVIEWS) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "audio.preview: %u previews playing",
                     AU_MAX_PREVIEWS);
        return;
    }

    const de_asset_id id = de_asset_id_from(path);
    const de_sound sound = de_asset_sound(as, id);
    if (!DE_HANDLE_VALID(sound)) {
        const de_error *err = de_error_last();
        const bool wrong_type = err != NULL && err->result == DE_ERR_INVALID_ARGUMENT;
        de_error_clear();
        de__ed_error(w, req->id, wrong_type ? DE_EP_ERR_INVALID_PARAMS : DE_EP_ERR_NOT_FOUND,
                     wrong_type ? "audio.preview: '%s' is not a sound"
                                : "audio.preview: no sound '%s'",
                     path);
        return;
    }
    const de_load_handle load = de_asset_load(as, id, 0);
    if (!DE_HANDLE_VALID(load) || de_asset_wait(as, load, AU_LOAD_WAIT_NS) != DE_LOAD_READY) {
        if (DE_HANDLE_VALID(load))
            de_asset_release(as, load);
        de_error_clear();
        de__ed_error(w, req->id, DE_EP_ERR_NOT_FOUND, "audio.preview: '%s' did not load", path);
        return;
    }

    de__sound_preview_info info;
    if (de__audio_sound_info(au, sound, &info) != DE_OK || info.sample_rate == 0) {
        de_asset_release(as, load);
        de_error_clear();
        de__ed_error(w, req->id, DE_EP_ERR_NOT_FOUND, "audio.preview: '%s' has no sound data",
                     path);
        return;
    }
    const u64 loop_start = q.has_loop_start ? q.loop_start : info.loop_start;
    const u64 loop_end = q.has_loop_end ? q.loop_end : info.loop_end;
    const char *bad = NULL;
    if (loop_end <= loop_start)
        bad = "loopEnd <= loopStart";
    else if (loop_end > info.frames)
        bad = "loopEnd past the end";
    u64 start = 0;
    if (bad == NULL && q.has_start_seconds) {
        const f64 f = (f64)q.start_seconds * (f64)info.sample_rate;
        if (f > (f64)info.frames)
            bad = "startSeconds past the end";
        else
            start = (u64)f;
    }
    if (bad != NULL) {
        de_asset_release(as, load);
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "audio.preview: %s", bad);
        return;
    }

    const de_play_desc desc = {.sound = sound, .bus = bus, .volume = 1.0f, .pitch = 1.0f,
                               .loop = q.loop};
    const de_voice v = de__audio_play_region(au, &desc, start, loop_start, loop_end);
    if (!DE_HANDLE_VALID(v)) {
        const de_error *err = de_error_last();
        de__ed_error(w, req->id, DE_EP_ERR_INTERNAL, "audio.preview: %s",
                     err != NULL && err->message[0] != '\0' ? err->message : "play failed");
        de_error_clear();
        de_asset_release(as, load);
        return;
    }
    au_preview *p = &g_au.items[g_au.count++];
    *p = (au_preview){.voice = v, .load = load};
    snprintf(p->sound, sizeof p->sound, "%s", path);
    const char *bus_name = de__audio_bus_name(au, bus);
    snprintf(p->bus, sizeof p->bus, "%s", bus_name != NULL ? bus_name : "master");

    const de_ep_audio_preview out = {
        .voice = v.id,
        .duration_seconds = (float)((f64)info.frames / (f64)info.sample_rate),
        .sample_rate = info.sample_rate,
        .channels = info.channels,
    };
    de_ep_write_response_audio_preview(w, req->id, &out);
}

static void h_preview_stop(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                           mpack_writer_t *w) {
    DE__ED_PARAMS(audio_preview_stop, de_ep_audio_voice_params, q);
    if (!au_available(ed)) {
        de__ed_error(w, req->id, DE_EP_ERR_UNSUPPORTED, "audio.previewStop: no mixer");
        return;
    }
    au_sweep(ed);
    for (u32 i = 0; i < g_au.count; ++i) {
        if (g_au.items[i].voice.id != q.voice)
            continue;
        de_audio_stop(ed->e->audio, g_au.items[i].voice, AU_STOP_FADE);
        au_drop(ed, i);
        const de_ep_empty out = {0};
        de_ep_write_response_audio_preview_stop(w, req->id, &out);
        return;
    }
    de__ed_error(w, req->id, DE_EP_ERR_NOT_FOUND, "audio.previewStop: no voice %u", q.voice);
}

u32 de__ed_audio_previews(de__editor *ed, de__ed_audio_voice_ref *out, u32 max) {
    if (!au_available(ed))
        return 0;
    au_sweep(ed);
    u32 n = 0;
    for (u32 i = 0; i < g_au.count && n < max; ++i)
        out[n++] = (de__ed_audio_voice_ref){g_au.items[i].voice.id, g_au.items[i].sound,
                                            g_au.items[i].bus};
    for (u32 i = 1; i < n; ++i) /* by voice id, as the mock lists them */
        for (u32 j = i; j > 0 && out[j - 1].voice > out[j].voice; --j) {
            const de__ed_audio_voice_ref t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

void de__ed_audio_register(de__editor *ed) {
    memset(&g_au, 0, sizeof g_au);
    de__ed_audio_mixer_register(ed);   /* DENG-1223: audio.mixer needs only the mixer */
    de__ed_audio_spatial_register(ed); /* DENG-1224: audio.spatial, the same */
    if (!au_available(ed))
        return; /* no mixer: the capability is not offered and its methods answer unsupported */
    de__ed_add_capability(ed, AU_CAP);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_PREVIEW, h_preview);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_PREVIEW_STOP, h_preview_stop);
    de__ed_on_tick(ed, au_tick);
    de__ed_on_reset(ed, au_reset);
}

#else
typedef int de__ed_audio_unused; /* ISO C: a translation unit is never empty */
#endif /* DE_HAS_AUDIO */
