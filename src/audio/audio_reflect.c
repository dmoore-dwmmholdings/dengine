/*
 * src/audio/audio_reflect.c: reflection of the audio components (DENG-1224).
 *
 * Registers the enum de_attenuation and the components DeAudioSource, DeAudioListener and
 * DeReverbZone with editor metadata (units m / rad, ranges), so DIDE can show and edit them and
 * scenes can save them. DENG-114 (audio ECS systems) builds on this file.
 */
#include <dengine/de_audio.h>
#include <dengine/de_reflect.h>

#include <string.h>

#define AUTHORED   DE_FIELD_DEFAULT                        /* serialize + snapshot */
#define ASSET_REF  (DE_FIELD_DEFAULT | DE_FIELD_ASSET_REF) /* written as the asset ID */
#define RUNTIME    (DE_FIELD_SNAPSHOT | DE_FIELD_EDITOR_HIDDEN | DE_FIELD_READONLY)
#define COMP_FLAGS (DE_COMP_SNAPSHOT | DE_COMP_SERIALIZE)
#define TAU        6.28318530717958647692f
#define WHO        "de_audio_register_components"

static de_result last_error_or(de_result fallback) {
    const de_error *e = de_error_last();
    return e != NULL && e->result != DE_OK ? e->result : fallback;
}

static de_result ensure_type(de_type_registry *reg, const de_type_desc *d, de_type_id *out) {
    *out = de_type_find(reg, d->name);
    if (DE_HANDLE_VALID(*out)) {
        const de_type_desc *cur = de_type_get(reg, *out);
        if (cur == NULL || cur->size != d->size || cur->align != d->align ||
            cur->version != d->version || cur->field_count != d->field_count)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, WHO ": the type registry has another type "
                                                      "called %s",
                           d->name);
        return DE_OK;
    }
    const de_result r = de_type_register_ex(reg, d, out, NULL);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, WHO ": registering %s", d->name);
    return DE_OK;
}

static de_result ensure_attenuation(de_type_registry *reg) {
    static const de_enum_value k_values[] = {
        {"DE_ATTEN_INVERSE", DE_ATTEN_INVERSE},
        {"DE_ATTEN_LINEAR", DE_ATTEN_LINEAR},
        {"DE_ATTEN_EXPONENTIAL", DE_ATTEN_EXPONENTIAL},
        {"DE_ATTEN_CURVE", DE_ATTEN_CURVE},
    };
    const u32 n = (u32)(sizeof k_values / sizeof k_values[0]);
    const de_type_id id = de_type_find(reg, "de_attenuation");
    if (DE_HANDLE_VALID(id)) {
        const de_enum_info *e = de_enum_get(reg, id);
        if (e == NULL || e->count != n || e->is_flags)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS,
                           WHO ": the type registry has another type called de_attenuation");
        return DE_OK;
    }
    const de_result r = de_enum_register(reg, "de_attenuation", k_values, n, false);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, WHO ": registering de_attenuation");
    return DE_OK;
}

static de_result register_component(de_world *w, de_type_desc d, void (*construct)(void *)) {
    d.hooks.construct = construct;
    de_type_id t;
    DE_TRY(ensure_type(de_world_types(w), &d, &t));
    if (!DE_HANDLE_VALID(de_component_register(w, t, COMP_FLAGS)))
        return DE_FAIL_WRAP(last_error_or(DE_ERR_INTERNAL), WHO ": component %s", d.name);
    return DE_OK;
}

static void construct_source(void *obj) {
    DeAudioSource *s = (DeAudioSource *)obj;
    memset(s, 0, sizeof *s);
    s->volume = 1.0f;
    s->pitch = 1.0f;
    s->min_distance = 1.0f;
    s->max_distance = 30.0f;
    s->attenuation = DE_ATTEN_INVERSE;
    s->cone_inner = TAU;
    s->cone_outer = TAU;
    s->cone_outer_gain = 1.0f;
    s->doppler = 1.0f;
    for (u32 i = 0; i < DE_AUDIO_CURVE_POINTS; ++i) {
        const f32 t = (f32)i / (f32)(DE_AUDIO_CURVE_POINTS - 1);
        s->gain_curve[i] = 1.0f - t;
        s->lowpass_curve[i] = 1.0f - 0.5f * t;
        s->spread_curve[i] = 1.0f - t;
    }
}

static void construct_listener(void *obj) {
    DeAudioListener *l = (DeAudioListener *)obj;
    memset(l, 0, sizeof *l);
    l->active = true;
}

static void construct_zone(void *obj) {
    DeReverbZone *z = (DeReverbZone *)obj;
    memset(z, 0, sizeof *z);
    z->extent = (de_vec3){5.0f, 3.0f, 5.0f};
    z->blend_distance = 2.0f;
    z->wet = 1.0f;
}

static de_result reg_source(de_world *w) {
    static const de_field_info k_fields[] = {
        DE_FIELD_EX(DeAudioSource, sound, DE_FK_ASSET, ASSET_REF, {0, 0, 0, 0, "sound", 0}),
        DE_FIELD(DeAudioSource, bus, DE_FK_U32, RUNTIME),
        DE_FIELD_EX(DeAudioSource, volume, DE_FK_F32, AUTHORED, {0, 4, 0, "Linear gain", 0, 0}),
        DE_FIELD_EX(DeAudioSource, pitch, DE_FK_F32, AUTHORED, {0.1, 4, 0, "Playback rate", 0, 0}),
        DE_FIELD_EX(DeAudioSource, min_distance, DE_FK_F32, AUTHORED,
                    {0, 10000, "m", "Full volume inside this distance", 0, 0}),
        DE_FIELD_EX(DeAudioSource, max_distance, DE_FK_F32, AUTHORED,
                    {0.01, 10000, "m", "Attenuation ends at this distance", 0, 0}),
        DE_FIELD_EX(DeAudioSource, attenuation, DE_FK_ENUM, AUTHORED,
                    {0, 0, 0, "Distance model", "de_attenuation", 0}),
        DE_FIELD_EX(DeAudioSource, cone_inner, DE_FK_F32, AUTHORED,
                    {0, TAU, "rad", "Full volume inside this cone angle", 0, 0}),
        DE_FIELD_EX(DeAudioSource, cone_outer, DE_FK_F32, AUTHORED,
                    {0, TAU, "rad", "cone_outer_gain outside this cone angle", 0, 0}),
        DE_FIELD_EX(DeAudioSource, cone_outer_gain, DE_FK_F32, AUTHORED, {0, 1, 0, 0, 0, 0}),
        DE_FIELD_EX(DeAudioSource, doppler, DE_FK_F32, AUTHORED, {0, 4, 0, "Doppler scale", 0, 0}),
        DE_FIELD(DeAudioSource, play_on_spawn, DE_FK_BOOL, AUTHORED),
        DE_FIELD(DeAudioSource, loop, DE_FK_BOOL, AUTHORED),
        DE_FIELD(DeAudioSource, occlusion, DE_FK_BOOL, AUTHORED),
        DE_FIELD(DeAudioSource, voice, DE_FK_U32, RUNTIME),
        DE_FIELD_EX(DeAudioSource, gain_curve, DE_FK_FIXED_ARRAY, AUTHORED,
                    {0, 1, 0, "Gain from min to max distance (curve attenuation)", "f32",
                     DE_AUDIO_CURVE_POINTS}),
        DE_FIELD_EX(DeAudioSource, lowpass_curve, DE_FK_FIXED_ARRAY, AUTHORED,
                    {0, 1, 0, "Low-pass openness from min to max distance (curve attenuation)",
                     "f32", DE_AUDIO_CURVE_POINTS}),
        DE_FIELD_EX(DeAudioSource, spread_curve, DE_FK_FIXED_ARRAY, AUTHORED,
                    {0, 1, 0, "Stereo spread from min to max distance (curve attenuation)", "f32",
                     DE_AUDIO_CURVE_POINTS}),
    };
    return register_component(w, DE_TYPE_DESC(DeAudioSource, 1, k_fields), construct_source);
}

static de_result reg_listener(de_world *w) {
    static const de_field_info k_fields[] = {
        DE_FIELD(DeAudioListener, active, DE_FK_BOOL, AUTHORED),
    };
    return register_component(w, DE_TYPE_DESC(DeAudioListener, 1, k_fields), construct_listener);
}

static de_result reg_zone(de_world *w) {
    static const de_field_info k_fields[] = {
        DE_FIELD_EX(DeReverbZone, extent, DE_FK_VEC3, AUTHORED,
                    {0.01, 10000, "m", "Half size of the zone box", 0, 0}),
        DE_FIELD_EX(DeReverbZone, blend_distance, DE_FK_F32, AUTHORED,
                    {0, 100, "m", "Fade-in distance outside the box", 0, 0}),
        DE_FIELD(DeReverbZone, preset, DE_FK_NAME, AUTHORED),
        DE_FIELD_EX(DeReverbZone, wet, DE_FK_F32, AUTHORED, {0, 1, 0, 0, 0, 0}),
    };
    return register_component(w, DE_TYPE_DESC(DeReverbZone, 1, k_fields), construct_zone);
}

de_result de_audio_register_components(de_world *w) {
    if (w == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, WHO ": world is NULL");
    DE_TRY(ensure_attenuation(de_world_types(w)));
    DE_TRY(reg_source(w));
    DE_TRY(reg_listener(w));
    DE_TRY(reg_zone(w));
    return DE_OK;
}
