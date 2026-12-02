/*
 * snapshots_internal.h: the game-thread control state of the audio system (DENG-109): the shadow
 * of what the API set (bus volume and mute, effect parameters), the sidechain graph, effect names
 * and the mix snapshots. Include as "audio/snapshots_internal.h"; the tests use it too.
 *
 * Everything here belongs to callers (any thread but the audio thread) and is guarded by `lock`,
 * which the audio thread never takes. The audio thread only sees commands: DE__ACMD_BUS_ORDER,
 * DE__ACMD_FX_SIDECHAIN, DE__ACMD_SNAP_BUS and DE__ACMD_SNAP_FX. Its own part is `de__snap_ramp`
 * (allocated at create): one linear ramp per effect parameter that a snapshot fades.
 */
#ifndef DE_AUDIO_SNAPSHOTS_INTERNAL_H
#define DE_AUDIO_SNAPSHOTS_INTERNAL_H

#include "audio/audio_internal.h"
#include "audio/dsp/dsp_internal.h"

#define DE__SNAP_MAX         32u
#define DE__SNAP_MAX_BUSES   64u
#define DE__SNAP_MAX_PARAMS  256u
#define DE__SNAP_RAMPS       256u /* effect parameters that fade at once */
#define DE__SNAP_MUTE_VALUE  4u   /* DE__ACMD_SNAP_BUS u.param.parent: the mute value */

typedef struct de__snap_bus {
    u32 bus; /* bus index */
    u32 fields;
    f32 volume;
    bool mute;
} de__snap_bus;

typedef struct de__snap_param {
    u32 effect; /* de_effect.id */
    u32 param;  /* index into the kind's parameter table */
    f32 value;
} de__snap_param;

typedef struct de__snapshot {
    u64 name; /* de_name hash; 0 = free */
    u32 bus_count, param_count;
    de__snap_bus *buses;
    de__snap_param *params;
} de__snapshot;

/* Audio thread: one ramp of an effect parameter. */
typedef struct de__snap_ramp {
    u32 effect, param;
    u32 total, elapsed;
    f32 from, to;
    bool active;
} de__snap_ramp;

struct de__audio_ctl {
    de_mutex lock;
    bool lock_ok;
    u8 parent[64];       /* parent of each bus, as the game thread set it */
    f32 bus_vol[64];     /* the base mix: what de_audio_bus_volume / _mute last set */
    bool bus_mute[64];
    /* Per effect slot. */
    u8 *fx_host;         /* host bus index + 1 */
    u8 *fx_key;          /* sidechain key bus index + 1 (= de_bus.id), 0 = none */
    f32 *fx_val;         /* [slot][DE__FX_MAX_PARAMS] the base value of each parameter */
    char (*fx_name)[DE__CTL_NAME_MAX];
    de__snapshot snaps[DE__SNAP_MAX];
};

#endif /* DE_AUDIO_SNAPSHOTS_INTERNAL_H */
