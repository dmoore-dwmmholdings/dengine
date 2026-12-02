#include "audio/audio_internal.h"
#include "audio/audio_preview.h"
#include "audio/audio_mixer.h" /* DENG-1223: re-parenting and meters */
#include <math.h>
#include <string.h>
static u32 id(de_bus b) {
    return b.id ? b.id - 1 : 0;
}
de_bus de_audio_master(de_audio *a) {
    return (de_bus){a ? 1u : 0u};
}
de_bus de_audio_bus_create(de_audio *a, const char *name, de_bus parent) {
    if (!a || !name || !name[0] || strlen(name) >= 64)
        return (de_bus){0};
    u32 count = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE), p = id(parent);
    if (p >= count)
        return (de_bus){0};
    while (count < 64 && !de_atomic_cas_u32(&a->bus_count, &count, count + 1, DE_ATOMIC_ACQ_REL,
                                            DE_ATOMIC_ACQUIRE)) {
    }
    if (count >= 64)
        return (de_bus){0};
    /* Unique reserved slot; only this creator writes the name, never read by the mixer. */
    memcpy(a->buses[count].name, name, strlen(name) + 1);
    de__audio_cmd c = {0};
    c.op = DE__ACMD_BUS_CREATE;
    c.voice = count;
    c.u.param.parent = p;
    if (!de__audio_cmd_push(a, &c))
        return (de_bus){0};
    de__ctl_bus_created(a, count, p); /* DENG-109: shadow state and the mix order */
    return (de_bus){count + 1};
}
void de_audio_bus_volume(de_audio *a, de_bus b, f32 gain, f32 fade) {
    if (!a || !(gain >= 0) || gain > 1000 || !(fade >= 0) || fade > 3600)
        return;
    de__audio_cmd c = {0};
    c.op = DE__ACMD_BUS_VOLUME;
    c.voice = id(b);
    c.u.param.value = gain;
    c.u.param.fade = fade;
    (void)de__audio_cmd_push(a, &c);
    de__ctl_bus_volume(a, id(b), gain); /* DENG-109: the base mix `default` returns to */
}
void de_audio_bus_mute(de_audio *a, de_bus b, bool mute) {
    if (!a)
        return;
    de__audio_cmd c = {0};
    c.op = DE__ACMD_BUS_MUTE;
    c.voice = id(b);
    c.u.param.value = mute ? 1.f : 0.f;
    (void)de__audio_cmd_push(a, &c);
    de__ctl_bus_mute(a, id(b), mute);
}
/* DENG-109: a bus created with no order yet goes first: it has no children, no key role and no
 * sidechain, and its parent comes later. The game thread's order command follows at once. */
static void order_insert_front(de_audio *a, u32 bus) {
    for (u32 i = 0; i < a->bus_order_count; ++i)
        if (a->bus_order[i] == bus)
            return;
    if (a->bus_order_count >= 64)
        return;
    memmove(a->bus_order + 1, a->bus_order, a->bus_order_count);
    a->bus_order[0] = (u8)bus;
    ++a->bus_order_count;
}
/* DENG-109: snapshot fade of one bus. Volume moves geometrically (linear in dB) from the gain
 * the bus has now, so a fade started in the middle of another one does not jump. */
static void snap_bus(de_audio *a, de__audio_bus *b, const de__audio_cmd *c) {
    const u32 fields = c->u.param.parent;
    const u32 samples = (u32)(c->u.param.fade * (f32)a->sample_rate);
    if (fields & DE_SNAPSHOT_VOLUME) {
        const f32 target = c->u.param.value;
        b->gain.remaining = 0;
        if (samples == 0) {
            b->gain.value = b->gain.target = target;
            b->snap_remaining = 0;
        } else {
            const f32 from = b->gain.value > 1e-4f ? b->gain.value : 1e-4f;
            const f32 to = target > 1e-4f ? target : 1e-4f;
            b->gain.target = target;
            b->snap_target = target;
            b->snap_ratio = powf(to / from, 1.f / (f32)samples);
            b->snap_remaining = samples;
        }
    }
    if (fields & DE_SNAPSHOT_MUTE) {
        if (!(fields & 4u)) { /* unmute at once */
            b->mute = false;
            b->snap_mute_frames = 0;
        } else if (samples == 0) {
            b->mute = true;
            b->snap_mute_frames = 0;
        } else {
            b->snap_mute_frames = samples; /* mute at the end of the fade */
        }
    }
}
void de__bus_on_control(de_audio *a, const de__audio_cmd *c) {
    if (c->op == DE__ACMD_BUS_ORDER) {
        if (c->voice > 0 && c->voice <= 64) {
            memcpy(a->bus_order, c->u.order.order, c->voice);
            a->bus_order_count = c->voice;
        }
        return;
    }
    if (c->voice >= 64)
        return;
    de__audio_bus *b = &a->buses[c->voice];
    if (c->op == DE__ACMD_BUS_CREATE) {
        b->active = true;
        b->parent = c->u.param.parent;
        b->gain.value = b->gain.target = 1;
        order_insert_front(a, c->voice);
    } else if (c->op == DE__ACMD_BUS_PARENT) {
        /* DENG-1223. Master has no parent; a parent out of range or the bus itself is refused.
         * The game thread sends the new mix order (bus_order.c). */
        if (c->voice != 0 && c->u.param.parent < 64 && c->u.param.parent != c->voice)
            b->parent = c->u.param.parent;
    } else if (c->op == DE__ACMD_BUS_MUTE) {
        b->mute = c->u.param.value != 0;
        b->snap_mute_frames = 0;
    } else if (c->op == DE__ACMD_SNAP_BUS) {
        if (b->active)
            snap_bus(a, b, c);
    } else {
        u32 samples = (u32)(c->u.param.fade * a->sample_rate);
        u32 minimum = a->sample_rate / 200;
        b->snap_remaining = 0;
        de__audio_ramp_set(&b->gain, c->u.param.value, samples > minimum ? samples : minimum);
    }
}
static f32 bits_f32(u32 u) {
    f32 f;
    memcpy(&f, &u, 4);
    return f;
}
static u32 f32_bits(f32 f) {
    u32 u;
    memcpy(&u, &f, 4);
    return u;
}
void de__bus_mix(de_audio *a, f32 *out, u32 frames) {
    de__snap_step(a, frames); /* DENG-109: snapshot ramps of effect parameters */
    for (u32 i = 0; i < a->bus_order_count; ++i) {
        u32 id = a->bus_order[i];
        de__audio_bus *b = &a->buses[id];
        if (!b->active)
            continue;
        f32 *source = a->bus_buf + (size_t)id * a->block_frames * a->channels;
        u32 parent = b->parent < 64 && a->buses[b->parent].active ? b->parent : 0;
        f32 *dest = id ? a->bus_buf + (size_t)parent * a->block_frames * a->channels : out;
        f32 peak = 0, sumsq = 0;
        if (b->fx_head != 0) /* DENG-107: sum, then the effect chain, then volume and mute */
            de__fx_chain_run(a, id, source, frames);
        if (b->snap_mute_frames != 0) { /* DENG-109: a snapshot mutes at the end of its fade */
            b->snap_mute_frames = b->snap_mute_frames > frames ? b->snap_mute_frames - frames : 0;
            if (b->snap_mute_frames == 0)
                b->mute = true;
        }
        for (u32 f = 0; f < frames; ++f) {
            f32 gain;
            if (b->snap_remaining != 0) {
                gain = b->gain.value;
                b->gain.value = --b->snap_remaining == 0 ? b->snap_target
                                                          : b->gain.value * b->snap_ratio;
            } else {
                gain = de__audio_ramp_next(&b->gain);
            }
            if (b->mute)
                gain = 0;
            for (u32 c = 0; c < a->channels; ++c) {
                f32 s = source[f * a->channels + c] * gain;
                dest[f * a->channels + c] += s;
                f32 m = s < 0 ? -s : s;
                peak = m > peak ? m : peak;
                sumsq += s * s;
            }
        }
        /* Post-fader meters (DENG-1223). Non-negative f32 bits order like the values. */
        u32 cur = de_atomic_load_u32(&b->meter_peak, DE_ATOMIC_RELAXED), want = f32_bits(peak);
        while (want > cur && !de_atomic_cas_u32(&b->meter_peak, &cur, want, DE_ATOMIC_RELAXED,
                                                DE_ATOMIC_RELAXED)) {
        }
        cur = de_atomic_load_u32(&b->meter_sumsq, DE_ATOMIC_RELAXED);
        while (!de_atomic_cas_u32(&b->meter_sumsq, &cur, f32_bits(bits_f32(cur) + sumsq),
                                  DE_ATOMIC_RELAXED, DE_ATOMIC_RELAXED)) {
        }
        (void)de_atomic_fetch_add_u32(&b->meter_samples, frames * a->channels, DE_ATOMIC_RELEASE);
    }
}
/* DENG-1222: buses are never removed. Call it on the thread that creates buses (the main
 * thread): a bus another thread is creating may not have its name yet. */
de_bus de__audio_bus_find(de_audio *a, const char *name) {
    if (!a || !name)
        return (de_bus){0};
    if (!name[0] || strcmp(name, "master") == 0)
        return de_audio_master(a);
    u32 count = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE);
    for (u32 i = 1; i < count && i < 64; ++i)
        if (strcmp(a->buses[i].name, name) == 0)
            return (de_bus){i + 1};
    return (de_bus){0};
}

/* DENG-1224: the name of bus `b` ("master" for the master bus), or NULL for an invalid bus.
 * Main thread, like de__audio_bus_find: the name is written once by the creator, never by the
 * mixer (`active` is the audio thread's and is not read here). */
const char *de__audio_bus_name(de_audio *a, de_bus b) {
    if (!a || b.id == 0 || b.id > 64)
        return NULL;
    if (b.id == de_audio_master(a).id)
        return "master";
    const u32 count = de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE);
    if (b.id - 1 >= count || a->buses[b.id - 1].name[0] == '\0')
        return NULL;
    return a->buses[b.id - 1].name;
}

/* ---- DENG-1223: editor mixer (audio.mixer) --------------------------------------------------- */

void de__audio_bus_parent(de_audio *a, de_bus b, de_bus parent) {
    if (!a || b.id < 2 || b.id > 64 || parent.id == 0 || parent.id > 64 || parent.id == b.id)
        return;
    if (!de__ctl_bus_reparent(a, id(b), id(parent))) /* DENG-109: refused, it would make a cycle */
        return;
    de__audio_cmd c = {0};
    c.op = DE__ACMD_BUS_PARENT;
    c.voice = id(b);
    c.u.param.parent = id(parent);
    (void)de__audio_cmd_push(a, &c);
}
bool de__audio_bus_meter_take(de_audio *a, de_bus b, de__audio_bus_meter *out) {
    if (!a || !out || b.id == 0 || b.id > 64)
        return false;
    de__audio_bus *bus = &a->buses[id(b)];
    u32 samples = de_atomic_exchange_u32(&bus->meter_samples, 0, DE_ATOMIC_ACQUIRE);
    out->peak = bits_f32(de_atomic_exchange_u32(&bus->meter_peak, 0, DE_ATOMIC_RELAXED));
    out->sum_squares = bits_f32(de_atomic_exchange_u32(&bus->meter_sumsq, 0, DE_ATOMIC_RELAXED));
    out->samples = samples;
    return true;
}
