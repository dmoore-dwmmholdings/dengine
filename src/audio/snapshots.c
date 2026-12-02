/*
 * snapshots.c: the game-thread control state of the audio system (DENG-109; SPEC §14 "Graph",
 * "API: snapshots/mix states"): the sidechain graph and the bus mix order handed to the mixer, the
 * shadow of the base mix, effect names, and the mix snapshots with their audio-thread ramps.
 *
 * Game thread (any caller thread, under ctl->lock): de_audio_snapshot_define/apply/load, the hooks
 * from bus.c and bus_effects.c, and the mix order. Audio thread: de__snap_on_command and
 * de__snap_step run the per-parameter ramps of snapshot fades; bus volume fades are in bus.c.
 * Neither allocates nor locks. Applying a snapshot only turns its entries into commands.
 *
 * `default` is the base mix: the volume and mute of every bus and the parameters that a defined
 * snapshot names, as the API last set them (the shadow). It is built when it is applied, so it
 * also follows later calls of de_audio_bus_volume and de_audio_effect_param.
 */
#include "audio/snapshots_internal.h"
#include "audio/audio_preview.h"

#include "core/de_toml_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define FX_SLOT_BITS 12u
#define FX_GEN_MASK  ((1u << (32u - FX_SLOT_BITS)) - 1u)

static u64 default_name(void) {
    return de_name_from("default").hash;
}

static u32 fx_id_of(const de_audio *a, u32 slot) {
    return ((de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) & FX_GEN_MASK)
            << FX_SLOT_BITS) |
           (slot + 1u);
}

static u32 bus_count(const de_audio *a) {
    const u32 n = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE);
    return n < 64u ? n : 64u;
}

/* ---- Create and destroy ------------------------------------------------------------------------ */

de_result de__ctl_init(de_audio *a) {
    const de_allocator *al = &a->alloc;
    struct de__audio_ctl *c = DE_NEW(al, struct de__audio_ctl, DE_MEM_AUDIO);
    if (c == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "audio: cannot allocate the control state");
    memset(c, 0, sizeof *c);
    a->ctl = c;
    de_mutex_init(&c->lock);
    c->lock_ok = true;
    for (u32 i = 0; i < 64; ++i)
        c->bus_vol[i] = 1.f;
    const u32 n = a->fx_count ? a->fx_count : 1u;
    c->fx_host = (u8 *)DE_ALLOC(al, n, 1, DE_MEM_AUDIO);
    c->fx_key = (u8 *)DE_ALLOC(al, n, 1, DE_MEM_AUDIO);
    c->fx_val = (f32 *)DE_ALLOC(al, sizeof(f32) * DE__FX_MAX_PARAMS * n, DE_ALIGNOF(f32),
                                DE_MEM_AUDIO);
    c->fx_name = (char(*)[DE__CTL_NAME_MAX])DE_ALLOC(al, (size_t)DE__CTL_NAME_MAX * n, 1,
                                                     DE_MEM_AUDIO);
    a->snap_ramps = (de__snap_ramp *)DE_ALLOC(al, sizeof(de__snap_ramp) * DE__SNAP_RAMPS,
                                              DE_ALIGNOF(de__snap_ramp), DE_MEM_AUDIO);
    if (!c->fx_host || !c->fx_key || !c->fx_val || !c->fx_name || !a->snap_ramps)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "audio: cannot allocate the control state");
    memset(c->fx_host, 0, n);
    memset(c->fx_key, 0, n);
    memset(c->fx_val, 0, sizeof(f32) * DE__FX_MAX_PARAMS * n);
    memset(c->fx_name, 0, (size_t)DE__CTL_NAME_MAX * n);
    memset(a->snap_ramps, 0, sizeof(de__snap_ramp) * DE__SNAP_RAMPS);
    a->snap_ramp_count = 0;
    return DE_OK;
}

static void snapshot_free(de_audio *a, de__snapshot *s) {
    de_allocator *al = &a->alloc;
    if (s->buses != NULL)
        DE_FREE(al, s->buses, sizeof(de__snap_bus) * s->bus_count);
    if (s->params != NULL)
        DE_FREE(al, s->params, sizeof(de__snap_param) * s->param_count);
    memset(s, 0, sizeof *s);
}

void de__ctl_free(de_audio *a) {
    de_allocator *al = &a->alloc;
    struct de__audio_ctl *c = a->ctl;
    const u32 n = a->fx_count ? a->fx_count : 1u;
    if (c != NULL) {
        for (u32 i = 0; i < DE__SNAP_MAX; ++i)
            snapshot_free(a, &c->snaps[i]);
        if (c->fx_host)
            DE_FREE(al, c->fx_host, n);
        if (c->fx_key)
            DE_FREE(al, c->fx_key, n);
        if (c->fx_val)
            DE_FREE(al, c->fx_val, sizeof(f32) * DE__FX_MAX_PARAMS * n);
        if (c->fx_name)
            DE_FREE(al, c->fx_name, (size_t)DE__CTL_NAME_MAX * n);
        if (c->lock_ok)
            de_mutex_destroy(&c->lock);
        DE_FREE(al, c, sizeof *c);
        a->ctl = NULL;
    }
    if (a->snap_ramps != NULL) {
        DE_FREE(al, a->snap_ramps, sizeof(de__snap_ramp) * DE__SNAP_RAMPS);
        a->snap_ramps = NULL;
    }
}

/* ---- Mix order ----------------------------------------------------------------------------------- */

/* Computes the order from the shadow graph. Caller holds the lock. */
static bool order_compute(const de_audio *a, u8 out[64], u32 *count) {
    const struct de__audio_ctl *c = a->ctl;
    u8 key[1088], host[1088]; /* max_effects 1024 + max_large_effects 64 */
    u32 edges = 0;
    for (u32 i = 0; i < a->fx_count && edges < sizeof key; ++i)
        if (c->fx_key[i] != 0 && c->fx_host[i] != 0) {
            key[edges] = (u8)(c->fx_key[i] - 1u);
            host[edges] = (u8)(c->fx_host[i] - 1u);
            ++edges;
        }
    *count = bus_count(a);
    return de__bus_order_compute(*count, c->parent, key, host, edges, out);
}

/* Sends the order (computed or not). Caller holds the lock. */
static void order_push(de_audio *a, const u8 order[64], u32 count) {
    de__audio_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.op = DE__ACMD_BUS_ORDER;
    cmd.voice = count;
    memcpy(cmd.u.order.order, order, count);
    (void)de__audio_cmd_push(a, &cmd);
}

static void order_send(de_audio *a) {
    u8 order[64];
    u32 count;
    if (order_compute(a, order, &count))
        order_push(a, order, count);
}

void de__ctl_bus_created(de_audio *a, u32 bus, u32 parent) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || bus >= 64)
        return;
    de_mutex_lock(&c->lock);
    c->parent[bus] = (u8)parent;
    c->bus_vol[bus] = 1.f;
    c->bus_mute[bus] = false;
    order_send(a);
    de_mutex_unlock(&c->lock);
}

bool de__ctl_bus_reparent(de_audio *a, u32 bus, u32 parent) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || bus >= 64 || parent >= 64)
        return false;
    de_mutex_lock(&c->lock);
    const u8 old = c->parent[bus];
    c->parent[bus] = (u8)parent;
    u8 order[64];
    u32 count;
    const bool ok = order_compute(a, order, &count);
    if (ok)
        order_push(a, order, count);
    else
        c->parent[bus] = old;
    de_mutex_unlock(&c->lock);
    if (!ok)
        DE_WARN(a->log, "audio: bus %u cannot move under bus %u: the order would have a cycle",
                bus, parent);
    return ok;
}

void de__ctl_bus_volume(de_audio *a, u32 bus, f32 volume) {
    if (a->ctl == NULL || bus >= 64)
        return;
    de_mutex_lock(&a->ctl->lock);
    a->ctl->bus_vol[bus] = volume;
    de_mutex_unlock(&a->ctl->lock);
}

void de__ctl_bus_mute(de_audio *a, u32 bus, bool mute) {
    if (a->ctl == NULL || bus >= 64)
        return;
    de_mutex_lock(&a->ctl->lock);
    a->ctl->bus_mute[bus] = mute;
    de_mutex_unlock(&a->ctl->lock);
}

/* ---- Effects ------------------------------------------------------------------------------------- */

void de__ctl_fx_added(de_audio *a, u32 slot, u32 bus, const de__fx_vtable *vt) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || slot >= a->fx_count)
        return;
    de_mutex_lock(&c->lock);
    c->fx_host[slot] = (u8)(bus + 1u);
    c->fx_key[slot] = 0;
    c->fx_name[slot][0] = '\0';
    for (u32 i = 0; i < DE__FX_MAX_PARAMS; ++i)
        c->fx_val[(size_t)slot * DE__FX_MAX_PARAMS + i] = i < vt->param_count ? vt->params[i].def : 0.f;
    de_mutex_unlock(&c->lock);
}

void de__ctl_fx_param(de_audio *a, u32 slot, u32 param, f32 value) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || slot >= a->fx_count || param >= DE__FX_MAX_PARAMS)
        return;
    de_mutex_lock(&c->lock);
    c->fx_val[(size_t)slot * DE__FX_MAX_PARAMS + param] = value;
    de_mutex_unlock(&c->lock);
}

void de__ctl_fx_removed(de_audio *a, u32 slot) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || slot >= a->fx_count)
        return;
    de_mutex_lock(&c->lock);
    const bool had_key = c->fx_key[slot] != 0;
    c->fx_host[slot] = 0;
    c->fx_key[slot] = 0;
    c->fx_name[slot][0] = '\0';
    if (had_key)
        order_send(a);
    de_mutex_unlock(&c->lock);
}

void de__ctl_fx_name(de_audio *a, u32 slot, u32 effect_id, const char *name) {
    struct de__audio_ctl *c = a->ctl;
    (void)effect_id;
    if (c == NULL || slot >= a->fx_count)
        return;
    de_mutex_lock(&c->lock);
    for (u32 i = 0; i < a->fx_count; ++i)
        if (i != slot && c->fx_host[i] != 0 && strcmp(c->fx_name[i], name) == 0) {
            DE_WARN(a->log, "audio: effect name '%s' moves to another effect", name);
            c->fx_name[i][0] = '\0';
        }
    snprintf(c->fx_name[slot], DE__CTL_NAME_MAX, "%s", name);
    de_mutex_unlock(&c->lock);
}

bool de__ctl_sidechain(de_audio *a, u32 slot, u32 key_bus, u32 ducker_id) {
    struct de__audio_ctl *c = a->ctl;
    if (c == NULL || slot >= a->fx_count)
        return false;
    de_mutex_lock(&c->lock);
    const u8 old = c->fx_key[slot];
    c->fx_key[slot] = (u8)key_bus;
    u8 order[64];
    u32 count;
    const bool ok = order_compute(a, order, &count);
    if (ok) {
        /* The order first, then the key: a key is never read from a bus processed later. */
        order_push(a, order, count);
        de__audio_cmd cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.op = DE__ACMD_FX_SIDECHAIN;
        cmd.voice = ducker_id;
        cmd.u.fx.bus = key_bus;
        (void)de__audio_cmd_push(a, &cmd);
    } else {
        c->fx_key[slot] = old;
    }
    de_mutex_unlock(&c->lock);
    if (!ok) {
        DE_WARN(a->log, "audio: sidechain refused: bus %u as the key of effect %u would make a cycle",
                key_bus, ducker_id);
        DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                "de_audio_ducker_sidechain: key bus %u would make a cycle in the mix order",
                key_bus);
    }
    return ok;
}

/* ---- Snapshots: define --------------------------------------------------------------------------- */

static de__snapshot *snap_find(struct de__audio_ctl *c, u64 name) {
    for (u32 i = 0; i < DE__SNAP_MAX; ++i)
        if (c->snaps[i].name == name)
            return &c->snaps[i];
    return NULL;
}

static f32 clampf(f32 v, f32 lo, f32 hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

de_result de_audio_snapshot_define(de_audio *a, de_name name, const de_audio_snapshot_desc *desc) {
    if (a == NULL || a->ctl == NULL || desc == NULL || name.hash == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_snapshot_define: NULL argument");
    if (name.hash == default_name())
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_audio_snapshot_define: `default` is the base mix and cannot be defined");
    if (desc->bus_count > DE__SNAP_MAX_BUSES || desc->param_count > DE__SNAP_MAX_PARAMS ||
        (desc->bus_count && desc->buses == NULL) || (desc->param_count && desc->params == NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_audio_snapshot_define: more than %u buses or %u parameters, or a NULL list",
                       DE__SNAP_MAX_BUSES, DE__SNAP_MAX_PARAMS);
    const u32 buses = bus_count(a);
    for (u32 i = 0; i < desc->bus_count; ++i) {
        const de_audio_snapshot_bus *e = &desc->buses[i];
        if (e->bus.id == 0 || e->bus.id > buses)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_snapshot_define: invalid bus %u",
                           e->bus.id);
        if ((e->fields & DE_SNAPSHOT_VOLUME) && !(e->volume >= 0.f && e->volume <= 1000.f))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_audio_snapshot_define: volume %g of bus %u is outside 0 to 1000",
                           (double)e->volume, e->bus.id);
    }
    de__snap_param *params = NULL;
    de__snap_bus *bs = NULL;
    de_allocator *al = &a->alloc;
    if (desc->param_count) {
        params = (de__snap_param *)DE_ALLOC(al, sizeof(de__snap_param) * desc->param_count,
                                            DE_ALIGNOF(de__snap_param), DE_MEM_AUDIO);
        if (params == NULL)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_audio_snapshot_define: out of memory");
    }
    for (u32 i = 0; i < desc->param_count; ++i) {
        const de_audio_snapshot_param *e = &desc->params[i];
        const de__fx_vtable *vt = de__fx_resolve(a, e->effect, NULL);
        const i32 index = vt ? de__fx_param_find(vt, e->param) : -1;
        if (index < 0 || e->value != e->value) {
            if (params)
                DE_FREE(al, params, sizeof(de__snap_param) * desc->param_count);
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_audio_snapshot_define: entry %u: stale effect, unknown parameter or NaN",
                           i);
        }
        params[i].effect = e->effect.id;
        params[i].param = (u32)index;
        params[i].value = clampf(e->value, vt->params[index].min, vt->params[index].max);
    }
    if (desc->bus_count) {
        bs = (de__snap_bus *)DE_ALLOC(al, sizeof(de__snap_bus) * desc->bus_count,
                                      DE_ALIGNOF(de__snap_bus), DE_MEM_AUDIO);
        if (bs == NULL) {
            if (params)
                DE_FREE(al, params, sizeof(de__snap_param) * desc->param_count);
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_audio_snapshot_define: out of memory");
        }
    }
    for (u32 i = 0; i < desc->bus_count; ++i) {
        bs[i].bus = desc->buses[i].bus.id - 1u;
        bs[i].fields = desc->buses[i].fields & (DE_SNAPSHOT_VOLUME | DE_SNAPSHOT_MUTE);
        bs[i].volume = desc->buses[i].volume;
        bs[i].mute = desc->buses[i].mute;
    }
    struct de__audio_ctl *c = a->ctl;
    de_mutex_lock(&c->lock);
    de__snapshot *slot = snap_find(c, name.hash);
    if (slot == NULL)
        slot = snap_find(c, 0);
    if (slot == NULL) {
        de_mutex_unlock(&c->lock);
        if (params)
            DE_FREE(al, params, sizeof(de__snap_param) * desc->param_count);
        if (bs)
            DE_FREE(al, bs, sizeof(de__snap_bus) * desc->bus_count);
        return DE_FAIL(DE_ERR_BUSY, "de_audio_snapshot_define: %u snapshots exist", DE__SNAP_MAX);
    }
    snapshot_free(a, slot);
    slot->name = name.hash;
    slot->bus_count = desc->bus_count;
    slot->param_count = desc->param_count;
    slot->buses = bs;
    slot->params = params;
    de_mutex_unlock(&c->lock);
    return DE_OK;
}

/* ---- Snapshots: apply ---------------------------------------------------------------------------- */

static void push_bus(de_audio *a, const de__snap_bus *e, f32 fade) {
    de__audio_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.op = DE__ACMD_SNAP_BUS;
    cmd.voice = e->bus;
    cmd.u.param.value = e->volume;
    cmd.u.param.fade = fade;
    cmd.u.param.parent = e->fields | (e->mute ? DE__SNAP_MUTE_VALUE : 0u);
    (void)de__audio_cmd_push(a, &cmd);
}

static void push_param(de_audio *a, const de__snap_param *e, f32 fade) {
    const de__fx_vtable *vt = de__fx_resolve(a, (de_effect){e->effect}, NULL);
    if (vt == NULL || e->param >= vt->param_count)
        return; /* the effect was removed since */
    de__audio_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.op = DE__ACMD_SNAP_FX;
    cmd.voice = e->effect;
    cmd.u.fx.param = e->param;
    cmd.u.fx.value = e->value;
    cmd.u.fx.fade = fade;
    (void)de__audio_cmd_push(a, &cmd);
}

/* The base mix as a snapshot: every bus, and every (effect, parameter) a snapshot names. */
static void apply_default(de_audio *a, f32 fade) {
    struct de__audio_ctl *c = a->ctl;
    const u32 buses = bus_count(a);
    for (u32 i = 0; i < buses; ++i) {
        de__snap_bus e = {i, DE_SNAPSHOT_VOLUME | DE_SNAPSHOT_MUTE, c->bus_vol[i], c->bus_mute[i]};
        push_bus(a, &e, fade);
    }
    de__snap_param seen[DE__SNAP_MAX_PARAMS];
    u32 n = 0;
    for (u32 s = 0; s < DE__SNAP_MAX; ++s)
        for (u32 k = 0; k < c->snaps[s].param_count && n < DE__SNAP_MAX_PARAMS; ++k) {
            const de__snap_param *p = &c->snaps[s].params[k];
            bool dup = false;
            for (u32 j = 0; j < n && !dup; ++j)
                dup = seen[j].effect == p->effect && seen[j].param == p->param;
            const u32 slot = (p->effect & ((1u << FX_SLOT_BITS) - 1u)) - 1u;
            if (dup || slot >= a->fx_count || de__fx_resolve(a, (de_effect){p->effect}, NULL) == NULL)
                continue;
            seen[n] = *p;
            seen[n].value = c->fx_val[(size_t)slot * DE__FX_MAX_PARAMS + p->param];
            push_param(a, &seen[n], fade);
            ++n;
        }
}

void de_audio_snapshot_apply(de_audio *a, de_name snapshot, f32 fade_seconds) {
    if (a == NULL || a->ctl == NULL)
        return;
    f32 fade = fade_seconds;
    if (!(fade >= 0.f))
        fade = 0.f;
    if (fade > 3600.f)
        fade = 3600.f;
    struct de__audio_ctl *c = a->ctl;
    de_mutex_lock(&c->lock);
    if (snapshot.hash == default_name()) {
        apply_default(a, fade);
    } else {
        const de__snapshot *s = snap_find(c, snapshot.hash);
        if (s == NULL || snapshot.hash == 0) {
            de_mutex_unlock(&c->lock);
            DE_WARN(a->log, "audio: de_audio_snapshot_apply: no snapshot with this name (hash %016llx)",
                    (unsigned long long)snapshot.hash);
            return;
        }
        const u32 buses = bus_count(a);
        for (u32 i = 0; i < s->bus_count; ++i)
            if (s->buses[i].bus < buses)
                push_bus(a, &s->buses[i], fade);
        for (u32 i = 0; i < s->param_count; ++i)
            push_param(a, &s->params[i], fade);
    }
    de_mutex_unlock(&c->lock);
}

/* ---- Audio thread: parameter ramps --------------------------------------------------------------- */

void de__snap_cancel(de_audio *a, u32 effect_id, u32 param) {
    if (a->snap_ramp_count == 0)
        return;
    for (u32 i = 0; i < DE__SNAP_RAMPS; ++i) {
        de__snap_ramp *r = &a->snap_ramps[i];
        if (r->active && r->effect == effect_id && r->param == param) {
            r->active = false;
            --a->snap_ramp_count;
        }
    }
}

void de__snap_on_command(de_audio *a, const de__audio_cmd *cmd) {
    if (cmd->op != DE__ACMD_SNAP_FX || a->snap_ramps == NULL)
        return;
    const u32 id = cmd->voice, param = cmd->u.fx.param;
    const f32 target = cmd->u.fx.value;
    const u32 samples = (u32)(cmd->u.fx.fade * (f32)a->sample_rate);
    de__snap_ramp *ramp = NULL, *free_ramp = NULL;
    for (u32 i = 0; i < DE__SNAP_RAMPS; ++i) {
        de__snap_ramp *r = &a->snap_ramps[i];
        if (r->active && r->effect == id && r->param == param)
            ramp = r;
        else if (!r->active && free_ramp == NULL)
            free_ramp = r;
    }
    f32 now;
    if (!de__fx_param_rt(a, id, param, NULL, &now))
        return;
    if (samples == 0 || (ramp == NULL && free_ramp == NULL)) { /* at once (or no ramp left) */
        de__snap_cancel(a, id, param);
        (void)de__fx_param_rt(a, id, param, &target, NULL);
        return;
    }
    if (ramp == NULL) {
        ramp = free_ramp;
        ++a->snap_ramp_count;
    }
    /* `now` is the last value set, by the earlier ramp or the game: no jump when re-applied. */
    ramp->effect = id;
    ramp->param = param;
    ramp->from = now;
    ramp->to = target;
    ramp->total = samples;
    ramp->elapsed = 0;
    ramp->active = true;
}

void de__snap_step(de_audio *a, u32 frames) {
    if (a->snap_ramp_count == 0)
        return;
    for (u32 i = 0; i < DE__SNAP_RAMPS; ++i) {
        de__snap_ramp *r = &a->snap_ramps[i];
        if (!r->active)
            continue;
        r->elapsed = frames >= r->total - r->elapsed ? r->total : r->elapsed + frames;
        f32 v = r->to;
        if (r->elapsed < r->total)
            v = r->from + (r->to - r->from) * ((f32)r->elapsed / (f32)r->total);
        if (!de__fx_param_rt(a, r->effect, r->param, &v, NULL) || r->elapsed >= r->total) {
            r->active = false;
            --a->snap_ramp_count;
        }
    }
}

/* ---- TOML ---------------------------------------------------------------------------------------- */

static bool toml_num(const toml_datum_t *v, f32 *out) {
    if (v->type == TOML_FP64)
        *out = (f32)v->u.fp64;
    else if (v->type == TOML_INT64)
        *out = (f32)v->u.int64;
    else
        return false;
    return true;
}

/* Bus index by name; false when there is none. */
static bool find_bus(de_audio *a, const char *name, de_bus *out) {
    *out = de__audio_bus_find(a, name);
    return out->id != 0;
}

/* The effect named `name`, or an invalid handle. */
static de_effect find_effect(de_audio *a, const char *name) {
    struct de__audio_ctl *c = a->ctl;
    de_effect e = {0};
    de_mutex_lock(&c->lock);
    for (u32 i = 0; i < a->fx_count; ++i)
        if (c->fx_host[i] != 0 && strcmp(c->fx_name[i], name) == 0) {
            e.id = fx_id_of(a, i);
            break;
        }
    de_mutex_unlock(&c->lock);
    return e;
}

static void load_one(de_audio *a, const char *name, const toml_datum_t *snap) {
    de_audio_snapshot_bus buses[DE__SNAP_MAX_BUSES];
    de_audio_snapshot_param params[DE__SNAP_MAX_PARAMS];
    u32 nb = 0, np = 0;
    const toml_datum_t bt = toml_get(*snap, "buses"), ft = toml_get(*snap, "effects");
    if (bt.type == TOML_TABLE) {
        for (int32_t i = 0; i < bt.u.tab.size; ++i) {
            const char *bname = bt.u.tab.key[i];
            const toml_datum_t *v = &bt.u.tab.value[i];
            de_bus bus;
            if (!find_bus(a, bname, &bus)) {
                DE_WARN(a->log, "audio: snapshot '%s': unknown bus '%s'; entry skipped", name, bname);
                continue;
            }
            if (v->type != TOML_TABLE || nb == DE__SNAP_MAX_BUSES) {
                DE_WARN(a->log, "audio: snapshot '%s': bus '%s' is not a table of values; skipped",
                        name, bname);
                continue;
            }
            de_audio_snapshot_bus e = {bus, 0, 0.f, false};
            const toml_datum_t vol = toml_get(*v, "volume"), mute = toml_get(*v, "mute");
            if (vol.type != TOML_UNKNOWN) {
                if (toml_num(&vol, &e.volume) && e.volume >= 0.f && e.volume <= 1000.f)
                    e.fields |= DE_SNAPSHOT_VOLUME;
                else
                    DE_WARN(a->log, "audio: snapshot '%s': bus '%s' volume is not a number from 0 to "
                                    "1000; ignored", name, bname);
            }
            if (mute.type == TOML_BOOLEAN) {
                e.mute = mute.u.boolean;
                e.fields |= DE_SNAPSHOT_MUTE;
            } else if (mute.type != TOML_UNKNOWN) {
                DE_WARN(a->log, "audio: snapshot '%s': bus '%s' mute is not a boolean; ignored", name,
                        bname);
            }
            if (e.fields)
                buses[nb++] = e;
        }
    }
    if (ft.type == TOML_TABLE) {
        for (int32_t i = 0; i < ft.u.tab.size; ++i) {
            const char *ename = ft.u.tab.key[i];
            const toml_datum_t *v = &ft.u.tab.value[i];
            const de_effect fx = find_effect(a, ename);
            const de__fx_vtable *vt = de__fx_resolve(a, fx, NULL);
            if (vt == NULL) {
                DE_WARN(a->log, "audio: snapshot '%s': unknown effect '%s'; entry skipped", name, ename);
                continue;
            }
            if (v->type != TOML_TABLE)
                continue;
            for (int32_t k = 0; k < v->u.tab.size; ++k) {
                const char *pname = v->u.tab.key[k];
                f32 value;
                if (de__fx_param_find(vt, de_name_from(pname)) < 0 ||
                    !toml_num(&v->u.tab.value[k], &value) || np == DE__SNAP_MAX_PARAMS) {
                    DE_WARN(a->log, "audio: snapshot '%s': effect '%s' parameter '%s' is unknown or not "
                                    "a number; skipped", name, ename, pname);
                    continue;
                }
                params[np++] = (de_audio_snapshot_param){fx, de_name_from(pname), value};
            }
        }
    }
    const de_audio_snapshot_desc d = {buses, nb, params, np};
    if (de_audio_snapshot_define(a, de_name_from(name), &d) != DE_OK)
        DE_WARN(a->log, "audio: snapshot '%s' was not defined (%s)", name,
                de_error_last() ? de_error_last()->message : "error");
}

de_result de__audio_snapshots_load_text(de_audio *a, const char *text, u64 length) {
    if (a == NULL || a->ctl == NULL || (text == NULL && length != 0) || length > 4u * 1024u * 1024u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_snapshots_load: bad argument");
    toml_result_t doc = de__toml_parse(&a->alloc, text ? text : "", (int)length);
    if (!doc.ok) {
        const de_result r = DE_FAIL(DE_ERR_PARSE, "audio snapshots: %s", doc.errmsg);
        de__toml_free(doc);
        return r;
    }
    const toml_datum_t top = toml_get(doc.toptab, "snapshot");
    if (top.type != TOML_TABLE) {
        de__toml_free(doc);
        return DE_FAIL(DE_ERR_PARSE, "audio snapshots: no [snapshot.<name>] tables");
    }
    for (int32_t i = 0; i < top.u.tab.size; ++i) {
        const char *name = top.u.tab.key[i];
        if (top.u.tab.value[i].type != TOML_TABLE) {
            DE_WARN(a->log, "audio: snapshot '%s' is not a table; skipped", name);
            continue;
        }
        if (de_name_from(name).hash == default_name()) {
            DE_WARN(a->log, "audio: snapshot `default` is the base mix; skipped");
            continue;
        }
        load_one(a, name, &top.u.tab.value[i]);
    }
    de__toml_free(doc);
    return DE_OK;
}

de_result de_audio_snapshots_load(de_audio *a, de_blob blob) {
    if (a == NULL || !DE_HANDLE_VALID(blob))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_snapshots_load: NULL audio or blob");
    if (a->assets == NULL)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_audio_snapshots_load: the audio system has no assets");
    u64 size = 0;
    const void *data = de_blob_data(a->assets, blob, &size);
    if (data == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_snapshots_load: the blob is not loaded");
    return de__audio_snapshots_load_text(a, (const char *)data, size);
}
