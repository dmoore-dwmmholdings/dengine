/*
 * audio_mixer.h: the mixer asset (`*.mixer.toml`) and what the editor's live mixer (DENG-1223,
 * DIDE protocol 1.39 capability audio.mixer) needs from the bus graph: re-parenting a bus and
 * reading its post-fader meter. Internal to the engine (src/host/editor uses it).
 *
 * The file format is DIDE's (crates/dide-assets/src/mixer.rs):
 *
 *   [buses.<name>]        parent = "<bus>" (every bus but master), volume_db = -80..12,
 *                         effects = [{ kind = "reverb", decay = 1.5, bypass = false }, ...]
 *   [mixer] ducking = [{ target, key, depth_db, attack_ms, release_ms }, ...]
 *   [snapshots.<name>]    <bus> = { volume_db?, mute? }
 *
 * The engine has no effect, ducking or snapshot runtime yet (DENG-107, DENG-109). The parser
 * keeps them as data; only the bus tree and the volumes reach the mixer.
 *
 * Include as "audio/audio_mixer.h".
 */
#ifndef DE_AUDIO_MIXER_H
#define DE_AUDIO_MIXER_H

#include <dengine/de_audio.h>

DE_EXTERN_C_BEGIN

enum {
    DE__MIXER_NAME_MAX = 63,
    DE__MIXER_MAX_BUSES = 64, /* the engine's bus slots, master included */
    DE__MIXER_MAX_EFFECTS = 8,
    DE__MIXER_MAX_PARAMS = 6,
    DE__MIXER_MAX_DUCKS = 32,
    DE__MIXER_MAX_SNAPSHOTS = 32,
    DE__MIXER_MAX_OVERRIDES = 512,
};

typedef struct de__mixer_param_info {
    const char *name;
    f32 min, max, def;
} de__mixer_param_info;

typedef struct de__mixer_effect {
    de_effect_kind kind;
    bool bypass;
    f32 params[DE__MIXER_MAX_PARAMS]; /* in de__mixer_effect_params order; unset = default */
} de__mixer_effect;

typedef struct de__mixer_bus {
    char name[DE__MIXER_NAME_MAX + 1];
    u32 parent; /* index into de__mixer_desc.buses; 0 (itself) for master */
    f32 volume_db;
    u32 effect_count;
    de__mixer_effect effects[DE__MIXER_MAX_EFFECTS];
} de__mixer_bus;

typedef struct de__mixer_duck {
    u32 target, key; /* bus indices */
    f32 depth_db, attack_ms, release_ms;
} de__mixer_duck;

typedef struct de__mixer_override {
    u32 bus;
    bool has_volume, has_mute, mute;
    f32 volume_db;
} de__mixer_override;

typedef struct de__mixer_snapshot {
    char name[DE__MIXER_NAME_MAX + 1];
    u32 first, count; /* range of de__mixer_desc.overrides */
} de__mixer_snapshot;

/** A parsed mixer file. Buses are parents first: master is buses[0], then each wave of children
 * in name order (DIDE's order). */
typedef struct de__mixer_desc {
    u32 bus_count, duck_count, snapshot_count, override_count, effect_total;
    de__mixer_bus buses[DE__MIXER_MAX_BUSES];
    de__mixer_duck ducks[DE__MIXER_MAX_DUCKS];
    de__mixer_snapshot snapshots[DE__MIXER_MAX_SNAPSHOTS];
    de__mixer_override overrides[DE__MIXER_MAX_OVERRIDES];
} de__mixer_desc;

/** The parameters of an effect kind (DIDE's table), or NULL with *count 0 for a kind the file
 * format has no name for (convolution, ducker). */
const de__mixer_param_info *de__mixer_effect_params(de_effect_kind kind, u32 *count);

/** Parses `len` bytes of a mixer file. On a refusal returns DE_ERR_PARSE and writes the first
 * problem (DIDE's wording) to `err`; `out` is then undefined. */
de_result de__mixer_parse(const char *text, size_t len, de__mixer_desc *out, char *err,
                          size_t err_cap);

/** dB to linear gain (-80 dB and below give 0). */
f32 de__mixer_db_to_gain(f32 db);

/**
 * Makes the engine's bus graph hold the buses of `d`: a bus of the same name is kept (with its
 * voices) and re-parented, a missing one is created. `out[i]` gets the handle of d->buses[i].
 * Volumes are not set. Main thread, like de_audio_bus_create. DE_ERR_BUSY when the missing buses
 * do not fit in the engine's 64 slots; nothing is changed then.
 */
de_result de__mixer_apply_buses(de_audio *a, const de__mixer_desc *d, de_bus *out);

/** Re-parents bus `b` under `parent` (applied on the audio thread at the next block). Master
 * cannot be re-parented. Buses never form a loop through this when callers re-parent in a
 * parents-first order. */
void de__audio_bus_parent(de_audio *a, de_bus b, de_bus parent);

/** Post-fader signal of a bus since the last take: peak magnitude and the sum of squares of
 * `samples` channel samples. Taking resets it. Any thread. */
typedef struct de__audio_bus_meter {
    f32 peak, sum_squares;
    u32 samples;
} de__audio_bus_meter;
bool de__audio_bus_meter_take(de_audio *a, de_bus b, de__audio_bus_meter *out);

DE_EXTERN_C_END

#endif /* DE_AUDIO_MIXER_H */
