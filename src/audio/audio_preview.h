/*
 * audio_preview.h: what the editor's sound preview (DENG-1222, DIDE protocol 1.39 audio.preview)
 * needs from the mixer: the facts of a cooked sound, a voice with its own loop region and start
 * frame, and a bus by name. Internal to the engine (src/host/editor uses it).
 *
 * Include as "audio/audio_preview.h".
 */
#ifndef DE_AUDIO_PREVIEW_H
#define DE_AUDIO_PREVIEW_H

#include <dengine/de_audio.h>

DE_EXTERN_C_BEGIN

/** A cooked sound's length and format. Loop points are sample frames at the sound's own rate:
 * the asset's import settings when it has them, else the whole sound. */
typedef struct de__sound_preview_info {
    u64 frames;
    u32 sample_rate, channels;
    bool has_loop;
    u64 loop_start, loop_end;
} de__sound_preview_info;

/** Fills `out` for a ready sound. DE_ERR_NOT_FOUND when the sound is stale or not loaded. */
de_result de__audio_sound_info(de_audio *a, de_sound sound, de__sound_preview_info *out);

/**
 * de_audio_play() that starts at frame `start_frame` and, when `desc->loop`, loops
 * [`loop_start`, `loop_end`) instead of the asset's loop points. `loop_end` 0 keeps the asset's.
 * The caller validates against de__audio_sound_info: loop_start < loop_end <= frames and
 * start_frame <= frames (out-of-range values fall back to the asset's region and the end).
 */
de_voice de__audio_play_region(de_audio *a, const de_play_desc *desc, u64 start_frame,
                               u64 loop_start, u64 loop_end);

/** The bus named `name` ("master" or "" for the master bus), or an invalid handle. Main thread,
 * like de_audio_bus_create. */
de_bus de__audio_bus_find(de_audio *a, const char *name);

/** DENG-1224: the name of bus `b` ("master" for the master bus), or NULL for an invalid bus.
 * The string lives as long as `a`. Main thread. */
const char *de__audio_bus_name(de_audio *a, de_bus b);

DE_EXTERN_C_END

#endif /* DE_AUDIO_PREVIEW_H */
