/* effect_registry.c: the bus effect registry and shared helpers (DENG-107). See dsp_internal.h. */
#include "audio/dsp/dsp_internal.h"

#include <math.h>

/* Indexed by de_effect_kind. DENG-108 fills REVERB and CONVOLUTION, DENG-109 added DUCKER. */
static const de__fx_vtable *const registry[DE__FX_KIND_COUNT] = {
    [DE_FX_EQ] = &de__fx_eq,
    [DE_FX_LOWPASS] = &de__fx_lowpass,
    [DE_FX_HIGHPASS] = &de__fx_highpass,
    [DE_FX_COMPRESSOR] = &de__fx_compressor,
    [DE_FX_LIMITER] = &de__fx_limiter,
    [DE_FX_REVERB] = NULL,
    [DE_FX_CONVOLUTION] = NULL,
    [DE_FX_DELAY] = &de__fx_delay,
    [DE_FX_DUCKER] = &de__fx_ducker,
};

const de__fx_vtable *de__fx_lookup(de_effect_kind kind) {
    if ((u32)kind >= DE__FX_KIND_COUNT)
        return NULL;
    return registry[kind];
}

i32 de__fx_param_find(const de__fx_vtable *vt, de_name name) {
    if (vt == NULL)
        return -1;
    for (u32 i = 0; i < vt->param_count; ++i)
        if (de_hash64_str(vt->params[i].name) == name.hash)
            return (i32)i;
    return -1;
}

f32 de__fx_db_to_gain(f32 db) {
    return powf(10.f, db * 0.05f);
}

static f32 gain_to_db(f32 g) {
    return 20.f * log10f(g > 1e-9f ? g : 1e-9f);
}

void de__fx_params_init(de__fx_params *p, const de__fx_param *table, u32 count, u32 rate) {
    DE_ASSERT(count <= DE__FX_MAX_PARAMS);
    p->table = table;
    p->count = count;
    p->dirty = true;
    p->k = (f32)(1.0 - exp(-(f64)DE__FX_CHUNK / ((f64)DE__FX_SMOOTH_SEC * (f64)rate)));
    for (u32 i = 0; i < DE__FX_MAX_PARAMS; ++i)
        p->cur[i] = p->target[i] = i < count ? table[i].def : 0.f;
}

void de__fx_params_set(de__fx_params *p, u32 index, f32 value) {
    if (index >= p->count || value != value)
        return;
    const de__fx_param *d = &p->table[index];
    value = value < d->min ? d->min : value > d->max ? d->max : value;
    p->target[index] = value;
    if (d->flags & DE__FXP_DISCRETE) {
        p->cur[index] = value;
        p->dirty = true;
    }
}

void de__fx_params_snap(de__fx_params *p) {
    for (u32 i = 0; i < p->count; ++i)
        p->cur[i] = p->target[i];
    p->dirty = true;
    p->snapped = true;
}

bool de__fx_params_step(de__fx_params *p) {
    bool moved = p->dirty;
    p->dirty = false;
    for (u32 i = 0; i < p->count; ++i) {
        f32 c = p->cur[i], t = p->target[i];
        if (c == t)
            continue;
        moved = true;
        if (p->table[i].flags & DE__FXP_DB) {
            f32 gc = de__fx_db_to_gain(c), gt = de__fx_db_to_gain(t);
            f32 g = gc + p->k * (gt - gc);
            f32 d = g - gt;
            c = (d < 0 ? -d : d) <= 1e-6f * gt ? t : gain_to_db(g);
        } else {
            c += p->k * (t - c);
            f32 d = c - t, at = t < 0 ? -t : t;
            if ((d < 0 ? -d : d) <= 1e-5f * (at > 1.f ? at : 1.f))
                c = t;
        }
        p->cur[i] = c;
    }
    return moved;
}

void de__fx_gain_ramp(f32 *buf, u32 frames, u32 channels, f32 g0, f32 g1) {
    if (g0 == g1) {
        if (g0 == 1.f)
            return;
        for (u32 i = 0; i < frames * channels; ++i)
            buf[i] *= g0;
        return;
    }
    const f32 step = (g1 - g0) / (f32)frames;
    for (u32 f = 0; f < frames; ++f) {
        const f32 g = g0 + step * (f32)(f + 1);
        for (u32 c = 0; c < channels; ++c)
            buf[f * channels + c] *= g;
    }
}
