#include "audio/audio_internal.h"
#include "audio/audio_preview.h"
#include "audio/audio_mixer.h" /* DENG-1223: re-parenting and meters */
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
}
void de_audio_bus_mute(de_audio *a, de_bus b, bool mute) {
    if (!a)
        return;
    de__audio_cmd c = {0};
    c.op = DE__ACMD_BUS_MUTE;
    c.voice = id(b);
    c.u.param.value = mute ? 1.f : 0.f;
    (void)de__audio_cmd_push(a, &c);
}
void de__bus_on_control(de_audio *a, const de__audio_cmd *c) {
    if (c->voice >= 64)
        return;
    de__audio_bus *b = &a->buses[c->voice];
    if (c->op == DE__ACMD_BUS_CREATE) {
        b->active = true;
        b->parent = c->u.param.parent;
        b->gain.value = b->gain.target = 1;
        a->bus_order_count = 0;
    } else if (c->op == DE__ACMD_BUS_PARENT) {
        /* DENG-1223. Master has no parent; a parent out of range or the bus itself is refused. */
        if (c->voice != 0 && c->u.param.parent < 64 && c->u.param.parent != c->voice) {
            b->parent = c->u.param.parent;
            a->bus_order_count = 0;
        }
    } else if (c->op == DE__ACMD_BUS_MUTE)
        b->mute = c->u.param.value != 0;
    else {
        u32 samples = (u32)(c->u.param.fade * a->sample_rate);
        u32 minimum = a->sample_rate / 200;
        de__audio_ramp_set(&b->gain, c->u.param.value, samples > minimum ? samples : minimum);
    }
}
/* DENG-1223: children before parents, by depth (deepest first), then by id descending. A
 * parent chain that loops (never made by the API, guarded anyway) counts as depth 64. */
static void bus_order(de_audio *a) {
    u32 depth[64], n = 0;
    for (u32 id = 64; id-- > 0;) {
        if (!a->buses[id].active)
            continue;
        u32 d = 0;
        for (u32 p = id; p != 0 && d < 64; p = a->buses[p].parent)
            ++d;
        depth[id] = d;
        u32 at = n++;
        while (at > 0 && depth[a->bus_order[at - 1]] < d) {
            a->bus_order[at] = a->bus_order[at - 1];
            --at;
        }
        a->bus_order[at] = (u8)id;
    }
    a->bus_order_count = n;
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
    if (a->bus_order_count == 0)
        bus_order(a);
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
        for (u32 f = 0; f < frames; ++f) {
            f32 gain = de__audio_ramp_next(&b->gain);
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
