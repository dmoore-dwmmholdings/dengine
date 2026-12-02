/* de_audio.h — own audio: OS backends, mixer, buses, DSP, 3D spatialization. SPEC.md §14.
 *
 * Threading (DENG-308). Every function here may be called from any thread, unless it says
 * otherwise, and returns at once: calls that change what plays become fixed-size commands in a
 * bounded lock-free queue that the mixer drains at the start of each block. The mixer runs on its
 * own real-time thread and never allocates, locks or waits on the caller. When the queue is full,
 * the command is dropped and counted (de_audio_stats.commands_dropped); a call never blocks.
 *
 * Timeline. The mixer renders float32 blocks of `block_frames` frames at `sample_rate`. Sample
 * numbers count mixer frames since de_audio_create (the first frame is sample 0). A command with a
 * sample time (de_play_desc.start_at_sample) takes effect on exactly that sample; the mixer splits
 * the block there. A time that has already been rendered applies at the start of the next block.
 * de_audio_clock() is the sample number of the next frame the device will play. */
#ifndef DE_AUDIO_H
#define DE_AUDIO_H
#include "de_base.h"
#include "de_math.h"
#include "de_ecs.h"
#include "de_asset.h"
DE_EXTERN_C_BEGIN

typedef struct de_audio de_audio;
DE_HANDLE(de_voice);
DE_HANDLE(de_bus);
DE_HANDLE(de_effect);

/** Output backend. Only the backends compiled in (DE_AUDIO_HAS_<X>, src/audio/CMakeLists.txt)
 * can be chosen; DE_AUDIO_NULL is always there. */
typedef enum de_audio_backend {
    /** The OS backend: WASAPI (Windows), PipeWire then ALSA (Linux), Core Audio (macOS: the HAL
     * output unit; iOS and iPadOS: the RemoteIO unit with an AVAudioSession). Falls
     * back to DE_AUDIO_NULL, with a warning, when none is compiled in or none can be opened. */
    DE_AUDIO_DEFAULT,
    DE_AUDIO_WASAPI,
    DE_AUDIO_PIPEWIRE,
    DE_AUDIO_ALSA,
    DE_AUDIO_COREAUDIO,
    /** No device: a timer thread consumes the output at the real-time rate and drops it. For
     * headless runs, servers and tests. */
    DE_AUDIO_NULL
} de_audio_backend;

/* ---------- Audio session (iOS and iPadOS, DENG-892) ---------- */

/** How the app's audio relates to other apps and to the silent switch (AVAudioSession category).
 * Desktop platforms ignore it. */
typedef enum de_audio_session_category {
    /** The default. Mixes with other apps' audio (music keeps playing). The silent switch and the
     * screen lock silence it. For games whose sound is not essential.
     * (AVAudioSessionCategoryAmbient) */
    DE_AUDIO_SESSION_AMBIENT,
    /** Solo: other apps' audio stops while the game plays. The silent switch and the screen lock
     * silence it. (AVAudioSessionCategorySoloAmbient) */
    DE_AUDIO_SESSION_SOLO_AMBIENT,
    /** Playback: plays with the silent switch on. Solo unless `mix_with_others`. The only category
     * that can keep playing in the background (`background_audio`).
     * (AVAudioSessionCategoryPlayback) */
    DE_AUDIO_SESSION_PLAYBACK
} de_audio_session_category;

/** AVAudioSession mode: a hint for the OS's signal processing. */
typedef enum de_audio_session_mode {
    DE_AUDIO_SESSION_MODE_DEFAULT,        /**< AVAudioSessionModeDefault */
    DE_AUDIO_SESSION_MODE_MOVIE_PLAYBACK, /**< AVAudioSessionModeMoviePlayback */
    DE_AUDIO_SESSION_MODE_SPOKEN_AUDIO    /**< AVAudioSessionModeSpokenAudio */
} de_audio_session_mode;

/** de_audio_desc.session. `{0}` gives ambient, mixing, paused in the background. */
typedef struct de_audio_session_desc {
    de_audio_session_category category;
    de_audio_session_mode mode;
    /** DE_AUDIO_SESSION_PLAYBACK only: mix with other apps instead of stopping them. The other
     * categories decide this themselves (ambient mixes, solo ambient does not). */
    bool mix_with_others;
    /** Keep playing when the app goes to the background. Needs DE_AUDIO_SESSION_PLAYBACK (else
     * de_audio_create returns DE_ERR_INVALID_ARGUMENT) and the `audio` entry in the app's
     * UIBackgroundModes (Info.plist). Without it the output stops in the background. */
    bool background_audio;
    /** Keep playing when the current route goes away (headphones unplugged): the sound then comes
     * out of the speaker. By default the output pauses until de_audio_resume_output() or a new
     * route is plugged in, as Apple's guidelines ask. */
    bool keep_playing_on_route_loss;
} de_audio_session_desc;

/** Bits of de_audio_output_paused(): why the output is paused. */
typedef enum de_audio_pause_reason {
    DE_AUDIO_PAUSED_BACKGROUND = 1u << 0,  /**< the app is in the background */
    DE_AUDIO_PAUSED_INTERRUPTED = 1u << 1, /**< a call, Siri, an alarm or another app took audio */
    DE_AUDIO_PAUSED_ROUTE = 1u << 2,       /**< the headphones (or another route) went away */
} de_audio_pause_reason;

/** de_audio_create() settings. `(de_audio_desc){0}` gives the defaults. */
typedef struct de_audio_desc {
    const de_allocator *allocator; /**< every allocation of the system; NULL = the heap */
    de_asset_system *assets;       /**< where de_audio_play finds sounds (DENG-313); may be NULL */
    de_audio_backend backend;
    u32 sample_rate;  /**< mixer rate in Hz; 0 = 48000; 8000 .. 192000 */
    u32 block_frames; /**< frames per mixer block; 0 = 256; 16 .. 4096 */
    u32 max_voices;   /**< real voices mixed; full pools steal lowest priority then oldest. 0 = 128;
                         max 4095 */
    bool hrtf;        /**< S26; ignored until then */
    u32 command_capacity; /**< commands in flight to the mixer; 0 = 4096; rounded up to a power of 2
                           */
    /** iOS and iPadOS audio session (DENG-892); desktop ignores it */
    de_audio_session_desc session;
    /** DENG-107: bus effects that can exist at once (de_audio_effect_add). Their state is
     * allocated here, at create. 0 = 64; max 1024. */
    u32 max_effects;
    /** DENG-107: effects with a large state (more than 16 KiB: DE_FX_DELAY's 2 s line, reverb,
     * convolution) that can exist at once, in addition to `max_effects`. 0 = 8; max 64. */
    u32 max_large_effects;
} de_audio_desc;

/**
 * Creates the audio system: allocates everything it will ever use (command queue, voices, pending
 * list, output ring), opens the output device and starts the mixer thread (`de-audio-mix`,
 * DE_THREAD_REALTIME) and the device control thread (`de-audio-ctl`).
 *
 * The output ring holds `audio.buffer_blocks` blocks (cvar, default 3, read here). Output latency
 * is about that many blocks plus the device's own buffer.
 *
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (`desc` or `out` NULL, a setting out of range),
 *         DE_ERR_UNSUPPORTED (an explicit backend that is not compiled in), DE_ERR_OUT_OF_MEMORY,
 *         DE_ERR_INTERNAL (a thread could not start), or the backend's error.
 */
DE_API de_result de_audio_create(const de_audio_desc *desc, de_audio **out);
/** Stops the threads, closes the device and every source still playing or queued, and frees all
 * memory. NULL is ignored. Not thread-safe against other calls on `a`. */
DE_API void de_audio_destroy(de_audio *a);

/** The ECS resource that de_audio_attach() inserts: struct type "de_audio_resource" in the
 * world's type registry. Systems find it with de_resource_find(). */
typedef struct de_audio_resource {
    de_audio *audio;
} de_audio_resource;

/**
 * Inserts `a` into `w` as the resource de_audio_resource (registering that type in the world's
 * registry first), replacing an earlier one. The DeAudioSource / DeAudioListener systems come in
 * S26. Single-threaded, like de_resource_insert().
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT, or the error of the registration or insert.
 */
DE_API de_result de_audio_attach(de_audio *a, de_world *w);

typedef struct de_audio_device_info {
    char name[128];
    char id[128];
    u32 channels;
    bool is_default;
} de_audio_device_info;
/** Writes up to `max` output devices of the backend to `out` (may be NULL when `max` is 0) and
 * returns how many there are, which may be more than `max`. Not for the audio thread. */
DE_API u32 de_audio_list_devices(de_audio *a, de_audio_device_info *out, u32 max);
/**
 * Switches the output to device `id` (an id from de_audio_list_devices), or to the system default
 * when `id` is NULL; with NULL the output also follows later default changes. The switch is done
 * when the call returns. The mixer keeps running, the audio still in the output ring is dropped
 * and de_audio_clock() jumps forward over it (it never goes back). When the chosen device goes
 * away the output moves to the default and comes back when the device returns. Not for the audio
 * thread.
 * @return DE_OK, DE_ERR_NOT_FOUND (no device has that id), or the backend's error when the device
 *         cannot be opened (the output then stays on, or falls back to, the default).
 */
DE_API de_result de_audio_set_device(de_audio *a, const char *id);

/* ---------- App lifecycle and pausing (DENG-892) ---------- */
struct de_app_event;
/**
 * Passes an app event (de_platform.h) to the audio system. On iOS and iPadOS, DE_EV_APP_BACKGROUND
 * with `a` = 1 stops the output and deactivates the audio session before the call returns (unless
 * `session.background_audio`); `a` = 0 starts it again. Call it from the de_app_event_fn callback
 * (de_platform_set_app_event_callback); the engine host does this for de_engine.audio. Other
 * events, and every event on desktop platforms, are ignored. Main thread. NULL `a` or `ev` is
 * ignored.
 */
DE_API void de_audio_app_event(de_audio *a, const struct de_app_event *ev);
/**
 * Why the output is paused: a set of de_audio_pause_reason bits, 0 when it plays. While paused, the
 * device is stopped, the mixer sleeps and de_audio_clock() stands still; commands still queue and
 * apply when it plays again. Only iOS and iPadOS pause; elsewhere this is always 0. Any thread.
 */
DE_API u32 de_audio_output_paused(const de_audio *a);
/**
 * Asks to play again after an interruption or a lost route (for example, when the player taps
 * "resume"). Clears DE_AUDIO_PAUSED_INTERRUPTED and DE_AUDIO_PAUSED_ROUTE; the background reason
 * stays until the app is back in the foreground. Returns at once; the control thread restarts the
 * output. Any thread except the audio thread.
 */
DE_API void de_audio_resume_output(de_audio *a);

/* ---------- Buses and effects ---------- */
DE_API de_bus de_audio_master(de_audio *a);
DE_API de_bus de_audio_bus_create(de_audio *a, const char *name, de_bus parent);
DE_API void de_audio_bus_volume(de_audio *a, de_bus b, f32 linear, f32 fade_seconds);
DE_API void de_audio_bus_mute(de_audio *a, de_bus b, bool mute);

typedef enum de_effect_kind {
    DE_FX_EQ,
    DE_FX_LOWPASS,
    DE_FX_HIGHPASS,
    DE_FX_COMPRESSOR,
    DE_FX_LIMITER,
    DE_FX_REVERB,
    DE_FX_CONVOLUTION,
    DE_FX_DELAY,
    DE_FX_DUCKER
} de_effect_kind;
/**
 * DENG-107: appends an effect of `kind` to the effect chain of bus `b`. A bus sums its inputs, runs
 * its chain in insertion order, in place, then applies its volume and mute. The effect state comes
 * from the pool allocated at create (de_audio_desc.max_effects, max_large_effects) and is set to
 * the kind's defaults here; the mixer links it in at the start of its next block. Parameters set
 * before the effect first runs apply at once (no smoothing). Not for the audio thread.
 *
 * Kinds and their parameters (de_name of the string; ranges are clamped):
 * - DE_FX_EQ: 4 bands (band 0 low shelf, 1 and 2 peak, 3 high shelf). `gain_db` (output, -60..24,
 *   0), and per band n = 0..3: `bn_gain_db` (-24..24, 0), `bn_freq_hz` (20..20000; 100, 500, 2000,
 *   8000), `bn_q` (0.1..20; 0.707, 1, 1, 0.707).
 * - DE_FX_LOWPASS, DE_FX_HIGHPASS: `cutoff_hz` (10..22000; 20000 low-pass, 20 high-pass), `q`
 *   (0.1..20, 0.707), `slope` (12 or 24 dB/octave, 12), `gain_db` (-60..24, 0).
 * - DE_FX_COMPRESSOR: feed-forward, stereo-linked. `threshold_db` (-60..0, -20), `ratio` (1..50,
 *   4), `knee_db` (0..24, 6), `attack_ms` (0.1..500, 10), `release_ms` (1..5000, 100),
 *   `makeup_db` (0..40, 0), `rms` (0 = peak detector, 1 = RMS, 0).
 * - DE_FX_LIMITER: lookahead peak limiter. `ceiling_db` (-40..0, -1; no output sample exceeds
 *   it), `lookahead_ms` (0..5, 5; a change clears the lookahead buffer), `release_ms` (1..5000, 50).
 *   Its latency is de_audio_effect_latency().
 * - DE_FX_DELAY: `time_ms` (1..2000, 250), `feedback` (0..0.99, 0.3), `damping_hz` (low-pass in
 *   the feedback loop, 0 = off, else 20..20000; 0), `wet` (0..1, 0.5), `dry` (0..1, 1),
 *   `ping_pong` (0 or 1, 0).
 * - DE_FX_DUCKER (DENG-109): sidechain ducking. It lowers the host bus by up to `depth_db` while
 *   the key bus (de_audio_ducker_sidechain) is louder than `threshold_db`. `threshold_db`
 *   (-80..0, -30; peak of the key signal), `depth_db` (-60..0, -12; the largest reduction),
 *   `attack_ms` (0.1..1000, 10; time constant to reach the depth), `hold_ms` (0..2000, 50; the
 *   duck is held this long after the key falls below the threshold) and `release_ms`
 *   (1..5000, 250; time constant back to 0 dB). Parameters apply at once. Without a key bus it
 *   does nothing.
 * - DE_FX_REVERB, DE_FX_CONVOLUTION: not implemented yet (DENG-108).
 *
 * @return the effect, or an invalid handle with the error context set: DE_ERR_INVALID_ARGUMENT
 *         (`a` NULL, an invalid bus or kind), DE_ERR_UNSUPPORTED (a kind not implemented yet),
 *         DE_ERR_BUSY (the pool is full, or the command queue is full).
 */
DE_API de_effect de_audio_effect_add(de_audio *a, de_bus b, de_effect_kind kind);
/**
 * Sets parameter `param` of effect `e` (names: de_audio_effect_add). The mixer applies it at the
 * start of its next block and moves continuous values there over about 10 ms (one-pole), so a
 * change makes no click. An unknown name logs a warning on the calling thread and is ignored; a
 * stale handle is ignored. Not for the audio thread.
 */
DE_API void de_audio_effect_param(de_audio *a, de_effect e, de_name param, f32 value);
/** DENG-107: removes effect `e` from its bus at the start of the mixer's next block; its slot
 * goes back to the pool. The handle is stale at once. A stale handle is ignored. */
DE_API void de_audio_effect_remove(de_audio *a, de_effect e);
/** DENG-107: a bypassed effect stays in the chain with its state frozen and passes the signal
 * through unchanged. A stale handle is ignored. */
DE_API void de_audio_effect_bypass(de_audio *a, de_effect e, bool bypass);
/** DENG-107: the delay the effect adds to the signal, in mixer frames (DE_FX_LIMITER: its
 * lookahead; every other kind so far: 0). 0 for a stale handle. Any thread. */
DE_API u32 de_audio_effect_latency(const de_audio *a, de_effect e);
/**
 * DENG-109: sets the key bus of ducker `ducker` (a DE_FX_DUCKER effect). The key signal is the key
 * bus of the same block, after its effects and before its volume and mute. The mixer processes
 * every key bus before the buses it ducks (a key bus created later too); without sidechains the
 * order is the S25 one: children before parents, deepest first, then higher bus id first. An
 * invalid `key` (id 0) removes the key. A sidechain that would make a cycle (the key bus ducks,
 * directly or through the bus tree, the bus that hosts the ducker) is refused: the call does
 * nothing, the previous sidechain and mix order stay, and the error context is
 * DE_ERR_INVALID_ARGUMENT (also for a stale handle, an effect that is not a ducker, or an invalid
 * bus). Any thread except the audio thread.
 */
DE_API void de_audio_ducker_sidechain(de_audio *a, de_effect ducker, de_bus key);
/**
 * DENG-109: names effect `e` for mix snapshots loaded from TOML (de_audio_snapshots_load). Names
 * are at most 31 bytes; a name already used by another effect moves to `e`. The name is dropped
 * with the effect. Stale handles and too long names are ignored (error context
 * DE_ERR_INVALID_ARGUMENT). Any thread except the audio thread.
 */
DE_API void de_audio_effect_set_name(de_audio *a, de_effect e, const char *name);

/* ---------- Voices ---------- */
typedef struct de_play_desc {
    de_sound sound;
    de_bus bus;        /* zero = master */
    f32 volume, pitch; /* 0 → 1.0 */
    f32 fade_in;
    bool loop;
    u8 priority; /* Lower number = higher priority; ties steal the oldest voice. */
    bool spatial;
    de_dvec3 position;
    u64 start_at_sample; /* 0 = immediately; sample-accurate scheduling */
} de_play_desc;

/** Register before asset loads; audio creation also registers when desc.assets is set. */
DE_API de_result de_audio_register_sound_type(de_asset_system *assets);
/**
 * Starts sound `desc->sound` and returns its voice at once; the mixer starts it at the start of
 * its next block, or on sample `desc->start_at_sample` exactly. Returns an invalid handle (error
 * context set) when the sound cannot be opened, no voice can be reserved, or the command queue is
 * full. Full pools steal the lowest priority (largest number), then oldest voice with a 5 ms
 * outgoing fade. Bus, volume, pitch, fade and looping are handled by the audio thread; spatial
 * parameters are retained for S26. Sound assets must be ready before playback.
 */
DE_API de_voice de_audio_play(de_audio *a, const de_play_desc *desc);
/** Starts a stop fade at the next block. At least 5 ms prevents discontinuities. A stale handle
 * is ignored; the voice becomes inactive at the end of the fade. */
DE_API void de_audio_stop(de_audio *a, de_voice v, f32 fade_seconds);
DE_API void de_audio_set_volume(de_audio *a, de_voice v, f32 linear, f32 fade_seconds);
DE_API void de_audio_set_pitch(de_audio *a, de_voice v, f32 pitch);
DE_API void de_audio_set_position(de_audio *a, de_voice v, de_dvec3 pos, de_vec3 velocity);
/** True from de_audio_play until the voice has ended or been stopped (a scheduled voice counts as
 * playing). False for an invalid or stale handle. */
DE_API bool de_audio_playing(de_audio *a, de_voice v);
/** The sample number of the next frame the device will play (samples since start): the A/V sync
 * master. Monotonic, also across device switches; it stands still during an underrun. */
DE_API u64 de_audio_clock(const de_audio *a);

/* Procedural source: called on the audio thread. No allocation or locks allowed. */
typedef void (*de_audio_gen_fn)(f32 *interleaved, u32 frames, u32 channels, void *user);
DE_API de_voice de_audio_play_procedural(de_audio *a, de_audio_gen_fn fn, void *user, u32 channels,
                                         de_bus bus);

/* ---------- 3D ---------- */
typedef enum de_attenuation {
    DE_ATTEN_INVERSE,
    DE_ATTEN_LINEAR,
    DE_ATTEN_EXPONENTIAL,
    DE_ATTEN_CURVE
} de_attenuation;

typedef struct DeAudioListener {
    bool active;
} DeAudioListener;

typedef struct DeAudioSource {
    de_sound sound;
    de_bus bus;
    f32 volume, pitch;
    f32 min_distance, max_distance;
    de_attenuation attenuation;
    f32 cone_inner, cone_outer, cone_outer_gain;
    f32 doppler;
    bool play_on_spawn, loop, occlusion; /* occlusion uses physics raycasts */
    de_voice voice;                      /* internal */
    /* DENG-1224: DE_ATTEN_CURVE shapes. Each curve has DE_AUDIO_CURVE_POINTS values spaced
     * evenly from min_distance (point 0) to max_distance (the last point), linearly interpolated.
     * gain_curve is linear gain 0..1, lowpass_curve the low-pass cutoff as a fraction of the dry
     * signal (1 = open), spread_curve the stereo spread 0..1. de_audio_register_components()
     * defaults them to 1-t, 1-0.5t and 1-t. Only DE_ATTEN_CURVE reads them. */
    f32 gain_curve[8], lowpass_curve[8], spread_curve[8];
} DeAudioSource;

/** Points per DeAudioSource curve (gain_curve, lowpass_curve, spread_curve). */
#define DE_AUDIO_CURVE_POINTS 8

typedef struct DeReverbZone {
    de_vec3 extent;
    f32 blend_distance;
    de_name preset;
    f32 wet;
} DeReverbZone;

/**
 * DENG-1224: registers the reflected components DeAudioSource, DeAudioListener and DeReverbZone
 * (and the enum de_attenuation) in `w`, with these construct defaults:
 * - DeAudioSource: volume 1, pitch 1, min_distance 1 m, max_distance 30 m, DE_ATTEN_INVERSE,
 *   cones 2*pi rad (omnidirectional), cone_outer_gain 1, doppler 1, curves 1-t, 1-0.5t and 1-t.
 *   `bus` and `voice` are runtime handles: editor-hidden and not serialized.
 * - DeAudioListener: active.
 * - DeReverbZone: extent (5, 3, 5) m (half size), blend_distance 2 m, wet 1.
 * Idempotent per world; worlds that share a registry share the types. Main thread.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (`w` NULL); DE_ERR_ALREADY_EXISTS (the registry has
 *         another type of one of the names); the registry's and the ECS's errors.
 */
DE_API de_result de_audio_register_components(de_world *w);

/* ---------- Mix snapshots (DENG-109) ---------- */
/* Which values of a de_audio_snapshot_bus entry the snapshot sets. */
enum {
    DE_SNAPSHOT_VOLUME = 1u << 0, /* `volume` */
    DE_SNAPSHOT_MUTE = 1u << 1    /* `mute` */
};
typedef struct de_audio_snapshot_bus {
    de_bus bus;
    u32 fields; /* DE_SNAPSHOT_VOLUME | DE_SNAPSHOT_MUTE; 0 = the entry sets nothing */
    f32 volume; /* linear gain, 0 to 1000 */
    bool mute;
} de_audio_snapshot_bus;
typedef struct de_audio_snapshot_param {
    de_effect effect;
    de_name param; /* a parameter name of the effect's kind (see de_audio_effect_add) */
    f32 value;     /* clamped to the parameter's range */
} de_audio_snapshot_param;
typedef struct de_audio_snapshot_desc {
    const de_audio_snapshot_bus *buses;
    u32 bus_count; /* at most 64 */
    const de_audio_snapshot_param *params;
    u32 param_count; /* at most 256 */
} de_audio_snapshot_desc;
/**
 * Defines (or replaces) the mix snapshot `name`: values for buses and effect parameters. Values
 * the snapshot does not list are not touched when it is applied. The effect handles are checked
 * here and again when the snapshot is applied (an effect removed since is skipped). The name
 * `default` is reserved for the base mix (de_audio_snapshot_apply). The desc is copied. At most
 * 32 snapshots. Game thread; takes a lock that the audio thread never takes.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL, the name `default`, too many entries, an invalid
 *         bus or effect, an unknown parameter, a volume that is NaN, negative or above 1000);
 *         DE_ERR_BUSY (32 snapshots exist); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_audio_snapshot_define(de_audio *a, de_name name, const de_audio_snapshot_desc *desc);
/**
 * Moves every value of snapshot `snapshot` from its current value to the snapshot's over
 * `fade_seconds` (0 = at once; at most 3600). Bus volumes move linearly in dB (from the gain the
 * bus has now, even in the middle of an earlier fade, so there is no jump; a gain of 0 is treated
 * as -80 dB for the interpolation and the fade ends exactly on the target); effect parameters
 * move linearly in their own unit; a mute turns off at the start of the fade and on at its end.
 * Applying a snapshot while another fades starts from the current values. Values the snapshot
 * does not list keep running to wherever they were going. One snapshot is active at a time: there
 * is no stacking.
 *
 * `default` (de_name_from("default")) is the base mix: at the first apply of any snapshot the
 * system captures the volume and mute of every bus and every effect parameter named by a defined
 * snapshot, as last set through the API (de_audio_bus_volume, de_audio_bus_mute,
 * de_audio_effect_param), and `default` returns to them. An unknown name logs a warning and does
 * nothing. The fade is counted in mixer samples from the block that applies the commands, so
 * fade_seconds * sample_rate samples later (give or take one block) every value is at its target.
 * Any thread except the audio thread; the commands are dropped and counted when the queue is full.
 */
DE_API void de_audio_snapshot_apply(de_audio *a, de_name snapshot, f32 fade_seconds);
/**
 * Defines the snapshots of a TOML blob asset (de_asset_blob; needs de_audio_desc.assets):
 *
 *     [snapshot.pause]
 *     buses.music = { volume = 0.3 }          # volume (linear) and/or mute (bool)
 *     effects.music_lp.cutoff_hz = 800        # effect name (de_audio_effect_set_name).param
 *
 * Entries that name an unknown bus or effect or parameter, or have the wrong type, are skipped
 * with a warning; the rest of the snapshot is kept. A name in `default` is refused.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL, an invalid blob); DE_ERR_UNSUPPORTED (no asset
 *         system); DE_ERR_PARSE (not valid TOML or no `snapshot` table of tables); and the errors
 *         of de_audio_snapshot_define.
 */
DE_API de_result de_audio_snapshots_load(de_audio *a, de_blob blob);

typedef struct de_audio_stats {
    u32 voices_real, voices_virtual; /**< voices mixed in the last block; virtualized ones (S26) */
    f32 dsp_load;         /**< mixer time / block time, moving average (1.0 = no headroom) */
    u32 underruns;        /**< device reads that found the output ring empty (silence played) */
    u32 commands_dropped; /**< commands dropped because the queue or the pending list was full */
} de_audio_stats;
/** Counters since create. Any thread. */
DE_API de_audio_stats de_audio_get_stats(const de_audio *a);

DE_EXTERN_C_END
#endif
