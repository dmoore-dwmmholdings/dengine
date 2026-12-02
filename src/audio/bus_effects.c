/*
 * bus_effects.c: bus effect chains (DENG-107; SPEC §14 "Mixer"). The pool, the game-thread API
 * (de_audio_effect_*) and the audio-thread side (commands, chain run).
 *
 * Every effect state lives in a slot allocated at create: max_effects slots for kinds whose state
 * is at most DE__FX_SMALL_STATE bytes, max_large_effects for the bigger ones (the delay line).
 * Free slots wait in two de_mpmc queues. de_audio_effect_add pops a slot, initialises the state on
 * the calling thread and sends DE__ACMD_FX_INSERT; the mixer links the slot at the tail of the
 * bus's chain. Remove bumps the slot's generation at once (the handle is stale) and sends
 * DE__ACMD_FX_REMOVE; the mixer unlinks the slot and returns it to its free queue. The audio
 * thread only links, unlinks, runs and pushes slot numbers: no allocation, lock or syscall.
 *
 * Handle: (generation << 12) | (slot + 1), like voices.
 */
#include "audio/audio_internal.h"
#include "audio/dsp/dsp_internal.h"

#include <string.h>

#define FX_SLOT_BITS 12u
#define FX_SLOT_MASK ((1u << FX_SLOT_BITS) - 1u)
#define FX_GEN_MASK  ((1u << (32u - FX_SLOT_BITS)) - 1u)

typedef struct de__fx_slot {
    const de__fx_vtable *vt; /* written by the adding thread before FX_INSERT */
    void *state;
    u32 bus;  /* bus index (audio thread) */
    u32 next; /* next slot + 1 in the chain, 0 = end (audio thread) */
    bool linked, bypass, processed;
    u32 key; /* DENG-109: sidechain key bus index + 1 of a ducker, 0 = none (audio thread) */
    de_atomic_u32 latency;
} de__fx_slot;

static size_t round_up(size_t n, size_t a) {
    return (n + a - 1u) / a * a;
}

static u32 pow2_at_least(u32 n) {
    u32 p = 1;
    while (p < n)
        p <<= 1;
    return p;
}

static size_t kind_size(const de_audio *a, const de__fx_vtable *vt) {
    return round_up(vt->state_size(a->sample_rate, a->block_frames, a->channels), 64u);
}

de_result de__fx_pool_init(de_audio *a, u32 max_effects, u32 max_large_effects) {
    size_t small = 0, large = 0;
    for (u32 k = 0; k < DE__FX_KIND_COUNT; ++k) {
        const de__fx_vtable *vt = de__fx_lookup((de_effect_kind)k);
        if (vt == NULL)
            continue;
        const size_t sz = kind_size(a, vt);
        if (sz <= DE__FX_SMALL_STATE)
            small = sz > small ? sz : small;
        else
            large = sz > large ? sz : large;
    }
    a->fx_small = max_effects;
    a->fx_count = max_effects + max_large_effects;
    a->fx_small_size = (u32)small;
    a->fx_large_size = (u32)large;
    de_allocator *al = &a->alloc;
    const size_t mem = small * max_effects + large * max_large_effects;
    a->fx_slots = (de__fx_slot *)DE_ALLOC(al, sizeof(de__fx_slot) * a->fx_count,
                                          DE_ALIGNOF(de__fx_slot), DE_MEM_AUDIO);
    a->fx_gen = (de_atomic_u32 *)DE_ALLOC(al, sizeof(de_atomic_u32) * a->fx_count,
                                          DE_ALIGNOF(de_atomic_u32), DE_MEM_AUDIO);
    a->fx_state_mem = mem ? DE_ALLOC(al, mem, 64, DE_MEM_AUDIO) : NULL;
    if (a->fx_slots == NULL || a->fx_gen == NULL || (mem && a->fx_state_mem == NULL))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "audio: cannot allocate %u bus effects (%zu bytes)",
                       a->fx_count, mem);
    memset(a->fx_slots, 0, sizeof(de__fx_slot) * a->fx_count);
    de_mpmc_desc qd;
    memset(&qd, 0, sizeof qd);
    qd.elem_size = (u32)sizeof(u32);
    qd.tag = DE_MEM_AUDIO;
    qd.allocator = al;
    qd.capacity = pow2_at_least(max_effects ? max_effects : 1u);
    de_result r = de_mpmc_init(&a->fx_free_small, &qd);
    if (r != DE_OK)
        return r;
    qd.capacity = pow2_at_least(max_large_effects ? max_large_effects : 1u);
    if ((r = de_mpmc_init(&a->fx_free_large, &qd)) != DE_OK)
        return r;
    u8 *base = (u8 *)a->fx_state_mem;
    for (u32 i = 0; i < a->fx_count; ++i) {
        de__fx_slot *s = &a->fx_slots[i];
        s->state = i < a->fx_small ? base + small * i
                                   : base + small * a->fx_small + large * (i - a->fx_small);
        de_atomic_init_u32(&s->latency, 0);
        de_atomic_init_u32(&a->fx_gen[i], 1);
        bool ok = de_mpmc_try_push(i < a->fx_small ? &a->fx_free_small : &a->fx_free_large, &i);
        DE_ASSERT(ok);
        (void)ok;
    }
    return DE_OK;
}

void de__fx_pool_free(de_audio *a) {
    de_allocator *al = &a->alloc;
    if (a->fx_state_mem != NULL)
        DE_FREE(al, a->fx_state_mem,
                (size_t)a->fx_small_size * a->fx_small +
                    (size_t)a->fx_large_size * (a->fx_count - a->fx_small));
    if (a->fx_slots != NULL)
        DE_FREE(al, a->fx_slots, sizeof(de__fx_slot) * a->fx_count);
    if (a->fx_gen != NULL)
        DE_FREE(al, a->fx_gen, sizeof(de_atomic_u32) * a->fx_count);
    a->fx_state_mem = NULL;
    a->fx_slots = NULL;
    a->fx_gen = NULL;
    de_mpmc_destroy(&a->fx_free_small);
    de_mpmc_destroy(&a->fx_free_large);
}

/* The slot of a live handle, or NULL (stale, foreign or out of range). */
static de__fx_slot *slot_of(const de_audio *a, de_effect e, u32 *slot_out) {
    if (a == NULL || a->fx_slots == NULL || e.id == 0)
        return NULL;
    const u32 slot = (e.id & FX_SLOT_MASK) - 1u;
    if ((e.id & FX_SLOT_MASK) == 0 || slot >= a->fx_count)
        return NULL;
    if ((de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) & FX_GEN_MASK) !=
        e.id >> FX_SLOT_BITS)
        return NULL;
    if (slot_out != NULL)
        *slot_out = slot;
    return &a->fx_slots[slot];
}

static de_mpmc *free_queue(de_audio *a, u32 slot) {
    return slot < a->fx_small ? &a->fx_free_small : &a->fx_free_large;
}

de_effect de_audio_effect_add(de_audio *a, de_bus b, de_effect_kind kind) {
    if (a == NULL) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_effect_add: audio is NULL");
        return (de_effect){0};
    }
    const u32 buses = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE);
    if (b.id == 0 || b.id > buses || b.id > 64) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_effect_add: invalid bus %u", b.id);
        return (de_effect){0};
    }
    if ((u32)kind >= DE__FX_KIND_COUNT) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_effect_add: invalid kind %d", (int)kind);
        return (de_effect){0};
    }
    const de__fx_vtable *vt = de__fx_lookup(kind);
    if (vt == NULL) {
        DE_FAIL(DE_ERR_UNSUPPORTED, "de_audio_effect_add: effect kind %d is not implemented yet",
                (int)kind);
        return (de_effect){0};
    }
    const bool large = kind_size(a, vt) > DE__FX_SMALL_STATE;
    de_mpmc *q = large ? &a->fx_free_large : &a->fx_free_small;
    u32 slot;
    if (!de_mpmc_try_pop(q, &slot)) {
        DE_FAIL(DE_ERR_BUSY, "de_audio_effect_add: no free %s effect slot (max_%seffects)",
                large ? "large" : "small", large ? "large_" : "");
        return (de_effect){0};
    }
    de__fx_slot *s = &a->fx_slots[slot];
    s->vt = vt;
    vt->init(s->state, a->sample_rate, a->block_frames, a->channels);
    de_atomic_store_u32(&s->latency, vt->latency ? vt->latency(s->state) : 0u,
                        DE_ATOMIC_RELAXED);
    const u32 gen = de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) & FX_GEN_MASK;
    const de_effect e = {(gen << FX_SLOT_BITS) | (slot + 1u)};
    de__ctl_fx_added(a, slot, b.id - 1u, vt); /* DENG-109: shadow state and the sidechain graph */
    de__audio_cmd c;
    memset(&c, 0, sizeof c);
    c.op = DE__ACMD_FX_INSERT;
    c.voice = e.id;
    c.u.fx.bus = b.id - 1u;
    if (!de__audio_cmd_push(a, &c)) {
        bool ok = de_mpmc_try_push(q, &slot);
        DE_ASSERT(ok);
        (void)ok;
        DE_FAIL(DE_ERR_BUSY, "de_audio_effect_add: the command queue is full");
        return (de_effect){0};
    }
    return e;
}

void de_audio_effect_param(de_audio *a, de_effect e, de_name param, f32 value) {
    de__fx_slot *s = slot_of(a, e, NULL);
    if (s == NULL)
        return;
    const i32 index = de__fx_param_find(s->vt, param);
    if (index < 0) {
        DE_WARN(a->log, "audio: unknown effect parameter (hash %016llx) for effect '%s'; ignored",
                (unsigned long long)param.hash, s->vt->name);
        return;
    }
    if (value != value) {
        DE_WARN(a->log, "audio: effect '%s' parameter '%s' is NaN; ignored", s->vt->name,
                s->vt->params[index].name);
        return;
    }
    const de__fx_param *def = &s->vt->params[index];
    value = value < def->min ? def->min : value > def->max ? def->max : value;
    de__ctl_fx_param(a, (u32)((e.id & FX_SLOT_MASK) - 1u), (u32)index, value); /* DENG-109 */
    de__audio_cmd c;
    memset(&c, 0, sizeof c);
    c.op = DE__ACMD_FX_PARAM;
    c.voice = e.id;
    c.u.fx.param = (u32)index;
    c.u.fx.value = value;
    (void)de__audio_cmd_push(a, &c); /* a full queue counts cmds_dropped */
}

void de_audio_effect_bypass(de_audio *a, de_effect e, bool bypass) {
    if (slot_of(a, e, NULL) == NULL)
        return;
    de__audio_cmd c;
    memset(&c, 0, sizeof c);
    c.op = DE__ACMD_FX_BYPASS;
    c.voice = e.id;
    c.u.fx.param = bypass ? 1u : 0u;
    (void)de__audio_cmd_push(a, &c);
}

void de_audio_effect_remove(de_audio *a, de_effect e) {
    u32 slot;
    if (slot_of(a, e, &slot) == NULL)
        return;
    u32 cur = de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE);
    if ((cur & FX_GEN_MASK) != e.id >> FX_SLOT_BITS)
        return;
    const u32 next = ((cur + 1u) & FX_GEN_MASK) ? cur + 1u : cur + 2u; /* skip generation 0 */
    if (!de_atomic_cas_u32(&a->fx_gen[slot], &cur, next, DE_ATOMIC_ACQ_REL, DE_ATOMIC_ACQUIRE))
        return; /* another thread removed it */
    de__ctl_fx_removed(a, slot); /* DENG-109: drops its sidechain and name */
    de__audio_cmd c;
    memset(&c, 0, sizeof c);
    c.op = DE__ACMD_FX_REMOVE;
    c.voice = e.id;
    if (!de__audio_cmd_push(a, &c)) {
        u32 expect = next; /* the handle stays valid: the caller may retry */
        (void)de_atomic_cas_u32(&a->fx_gen[slot], &expect, cur, DE_ATOMIC_ACQ_REL,
                                DE_ATOMIC_ACQUIRE);
        DE_WARN(a->log, "audio: de_audio_effect_remove: the command queue is full; not removed");
    }
}

const de__fx_vtable *de__fx_resolve(const de_audio *a, de_effect e, u32 *slot_out) {
    u32 slot;
    const de__fx_slot *s = slot_of(a, e, &slot);
    if (s == NULL)
        return NULL;
    if (slot_out != NULL)
        *slot_out = slot;
    return s->vt;
}

/* DENG-109: pushes the sidechain, then the mix order. A refused (cyclic) key changes nothing. */
void de_audio_ducker_sidechain(de_audio *a, de_effect ducker, de_bus key) {
    u32 slot;
    const de__fx_vtable *vt = de__fx_resolve(a, ducker, &slot);
    if (vt == NULL || vt->kind != DE_FX_DUCKER) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                "de_audio_ducker_sidechain: effect %u is stale or not a DE_FX_DUCKER", ducker.id);
        return;
    }
    const u32 buses = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE);
    if (key.id > buses || key.id > 64) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_audio_ducker_sidechain: invalid key bus %u", key.id);
        return;
    }
    if (!de__ctl_sidechain(a, slot, key.id, ducker.id))
        return;
}

void de_audio_effect_set_name(de_audio *a, de_effect e, const char *name) {
    u32 slot;
    if (de__fx_resolve(a, e, &slot) == NULL || name == NULL || name[0] == '\0' ||
        strlen(name) >= DE__CTL_NAME_MAX) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                "de_audio_effect_set_name: stale effect, or a name that is empty or too long");
        return;
    }
    de__ctl_fx_name(a, slot, e.id, name);
}

u32 de_audio_effect_latency(const de_audio *a, de_effect e) {
    const de__fx_slot *s = slot_of(a, e, NULL);
    return s ? de_atomic_load_u32(&s->latency, DE_ATOMIC_RELAXED) : 0u;
}

/* ---- Audio thread ---------------------------------------------------------------------------- */

static void unlink_slot(de_audio *a, u32 slot) {
    de__fx_slot *s = &a->fx_slots[slot];
    if (!s->linked || s->bus >= 64)
        return;
    u32 *link = &a->buses[s->bus].fx_head;
    while (*link != 0 && *link != slot + 1u)
        link = &a->fx_slots[*link - 1u].next;
    if (*link == slot + 1u)
        *link = s->next;
    s->next = 0;
    s->linked = false;
}

static void apply_param(de__fx_slot *s, u32 param, f32 value) {
    s->vt->set_param(s->state, param, value);
    if (!s->processed) /* not heard yet: start at the value, no glide from the default */
        de__fx_params_snap((de__fx_params *)s->state);
    if (s->vt->latency != NULL)
        de_atomic_store_u32(&s->latency, s->vt->latency(s->state), DE_ATOMIC_RELAXED);
}

bool de__fx_param_rt(de_audio *a, u32 id, u32 param, const f32 *set, f32 *get) {
    const u32 slot = (id & FX_SLOT_MASK) - 1u;
    if ((id & FX_SLOT_MASK) == 0 || slot >= a->fx_count)
        return false;
    de__fx_slot *s = &a->fx_slots[slot];
    if (!s->linked || (de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) & FX_GEN_MASK) !=
                          id >> FX_SLOT_BITS ||
        param >= s->vt->param_count)
        return false;
    if (get != NULL)
        *get = ((de__fx_params *)s->state)->target[param];
    if (set != NULL)
        apply_param(s, param, *set);
    return true;
}

void de__fx_on_command(de_audio *a, const de__audio_cmd *cmd) {
    const u32 slot = (cmd->voice & FX_SLOT_MASK) - 1u;
    if ((cmd->voice & FX_SLOT_MASK) == 0 || slot >= a->fx_count)
        return;
    de__fx_slot *s = &a->fx_slots[slot];
    switch (cmd->op) {
    case DE__ACMD_FX_INSERT: {
        if (s->linked || cmd->u.fx.bus >= 64)
            return;
        s->bus = cmd->u.fx.bus;
        s->next = 0;
        s->bypass = false;
        s->processed = false;
        s->key = 0;
        u32 *link = &a->buses[s->bus].fx_head;
        while (*link != 0)
            link = &a->fx_slots[*link - 1u].next;
        *link = slot + 1u;
        s->linked = true;
        break;
    }
    case DE__ACMD_FX_REMOVE: {
        unlink_slot(a, slot);
        bool ok = de_mpmc_try_push(free_queue(a, slot), &slot);
        DE_ASSERT(ok);
        (void)ok;
        break;
    }
    case DE__ACMD_FX_BYPASS:
    case DE__ACMD_FX_PARAM:
        /* A command for a handle that was removed since is dropped. */
        if (!s->linked || (de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) &
                           FX_GEN_MASK) != cmd->voice >> FX_SLOT_BITS)
            return;
        if (cmd->op == DE__ACMD_FX_BYPASS) {
            s->bypass = cmd->u.fx.param != 0;
            break;
        }
        apply_param(s, cmd->u.fx.param, cmd->u.fx.value);
        de__snap_cancel(a, cmd->voice, cmd->u.fx.param); /* DENG-109 */
        break;
    case DE__ACMD_FX_SIDECHAIN:
        if (s->linked && (de_atomic_load_u32(&a->fx_gen[slot], DE_ATOMIC_ACQUIRE) &
                          FX_GEN_MASK) == cmd->voice >> FX_SLOT_BITS)
            s->key = cmd->u.fx.bus <= 64 ? cmd->u.fx.bus : 0;
        break;
    default:
        break;
    }
}

void de__fx_chain_run(de_audio *a, u32 bus, f32 *buf, u32 frames) {
    for (u32 i = a->buses[bus].fx_head; i != 0; i = a->fx_slots[i - 1u].next) {
        de__fx_slot *s = &a->fx_slots[i - 1u];
        if (s->bypass)
            continue;
        if (s->vt->kind == DE_FX_DUCKER) { /* DENG-109: the key bus's block, post-effects */
            const f32 *key = NULL;
            if (s->key != 0 && a->buses[s->key - 1u].active)
                key = a->bus_buf + (size_t)(s->key - 1u) * a->block_frames * a->channels;
            de__fx_ducker_bind(s->state, key);
        }
        s->vt->process(s->state, buf, frames, a->channels);
        s->processed = true;
    }
}
