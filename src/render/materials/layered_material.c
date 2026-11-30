/*
 * layered_material.c: the "layered" material model's packing and registration (DENG-935;
 * layered_material.h).
 */
#include "render/materials/layered_material.h"

#include "render/materials/material_instances.h"
#include "render/materials/material_models.h"
#include "render/renderer_internal.h"
#include "render/shaders/engine_shaders.h"

#include <dengine/de_debug.h>
#include <dengine/de_shader.h>

#include <math.h>
#include <string.h>

/* ---- Scalars ---------------------------------------------------------------------------------- */

u16 de__layered_f16(f32 f) {
    u32 x;
    memcpy(&x, &f, sizeof x);
    const u32 sign = (x >> 16) & 0x8000u;
    const u32 exp = (x >> 23) & 0xFFu;
    u32 man = x & 0x7FFFFFu;
    if (exp == 0xFFu && man != 0u)
        return 0u; /* NaN: 0 (the block never holds a NaN half) */
    const i32 e = (i32)exp - 127 + 15;
    if (e >= 31)
        return (u16)(sign | 0x7BFFu); /* saturate: the largest finite half */
    if (e <= 0) { /* a half denormal or 0 */
        if (e < -10)
            return (u16)sign;
        man |= 0x800000u;
        const u32 shift = (u32)(14 - e);
        u32 h = man >> shift;
        const u32 rem = man & ((1u << shift) - 1u), half = 1u << (shift - 1u);
        if (rem > half || (rem == half && (h & 1u) != 0u))
            ++h;
        return (u16)(sign | h);
    }
    u32 h = ((u32)e << 10) | (man >> 13);
    const u32 rem = man & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1u) != 0u))
        ++h; /* may carry into the exponent: still correct */
    return (u16)(sign | (h > 0x7BFFu ? 0x7BFFu : h));
}

f32 de__layered_f16_to_f32(u16 h) {
    const u32 sign = ((u32)h & 0x8000u) << 16;
    const u32 exp = ((u32)h >> 10) & 0x1Fu;
    const u32 man = (u32)h & 0x3FFu;
    u32 x;
    if (exp == 0u) {
        const f32 v = (f32)man * (1.0f / 16777216.0f); /* man x 2^-24 */
        return sign != 0u ? -v : v;
    }
    if (exp == 31u)
        x = sign | 0x7F800000u | (man << 13);
    else
        x = sign | ((exp - 15u + 127u) << 23) | (man << 13);
    f32 f;
    memcpy(&f, &x, sizeof f);
    return f;
}

u32 de__layered_unorm8(f32 v) {
    if (!(v > 0.0f))
        return 0u;
    if (v >= 1.0f)
        return 255u;
    return (u32)(v * 255.0f + 0.5f);
}

/* ---- Conversions -------------------------------------------------------------------------------- */

void de__layered_to_cooked(const de_layered_material *m, de_cooked_material_layered *out) {
    *out = de_cooked_material_layered_default();
    out->layer_count = m->layer_count;
    out->tilt[0] = m->tilt.x;
    out->tilt[1] = m->tilt.y;
    out->view_weight = m->view_weight;
    for (u32 i = 0; i < DE_LAYERED_MAX_LAYERS; ++i) {
        const de_material_layer *l = &m->layers[i];
        de_cooked_material_layer *c = &out->layers[i];
        c->color[0] = l->color.x;
        c->color[1] = l->color.y;
        c->color[2] = l->color.z;
        c->color[3] = l->color.w;
        c->roughness = l->roughness;
        c->metallic = l->metallic;
        c->specular = l->specular;
        c->coat = l->coat;
        c->coat_roughness = l->coat_roughness;
        c->opacity = l->opacity;
        c->iridescence = l->iridescence;
        c->iridescence_ior = l->iridescence_ior;
        c->thickness_min = l->thickness_min;
        c->thickness_max = l->thickness_max;
        c->pattern_scale = l->pattern_scale;
        c->blend = l->blend;
    }
}

void de__layered_from_cooked(const de_cooked_material_layered *c, de_layered_material *out) {
    memset(out, 0, sizeof *out);
    out->layer_count = c->layer_count;
    out->tilt.x = c->tilt[0];
    out->tilt.y = c->tilt[1];
    out->view_weight = c->view_weight;
    for (u32 i = 0; i < DE_LAYERED_MAX_LAYERS; ++i) {
        const de_cooked_material_layer *s = &c->layers[i];
        de_material_layer *l = &out->layers[i];
        l->color.x = s->color[0];
        l->color.y = s->color[1];
        l->color.z = s->color[2];
        l->color.w = s->color[3];
        l->roughness = s->roughness;
        l->metallic = s->metallic;
        l->specular = s->specular;
        l->coat = s->coat;
        l->coat_roughness = s->coat_roughness;
        l->opacity = s->opacity;
        l->iridescence = s->iridescence;
        l->iridescence_ior = s->iridescence_ior;
        l->thickness_min = s->thickness_min;
        l->thickness_max = s->thickness_max;
        l->pattern_scale = s->pattern_scale;
        l->blend = s->blend;
    }
}

/* ---- Public pure functions --------------------------------------------------------------------- */

de_layered_material de_layered_material_default(void) {
    const de_cooked_material_layered c = de_cooked_material_layered_default();
    de_layered_material m;
    de__layered_from_cooked(&c, &m);
    return m;
}

bool de_layered_material_validate(const de_layered_material *m, char *why, size_t cap) {
    if (m == NULL) {
        if (why != NULL && cap > 0)
            snprintf(why, cap, "no layers");
        return false;
    }
    de_cooked_material_layered c;
    de__layered_to_cooked(m, &c);
    return de_cooked_material_layered_check(&c, why, cap);
}

/* ---- Packing ------------------------------------------------------------------------------------ */

static f32 tagged(u32 payload) {
    const u32 x = DE__LAYERED_WORD_TAG | (payload & 0x7FFFFFu);
    f32 f;
    memcpy(&f, &x, sizeof f);
    return f;
}

static u32 untag(f32 f) {
    u32 x;
    memcpy(&x, &f, sizeof x);
    return x & 0x7FFFFFu;
}

/* Word k (0..23) of the layer rows: specular, clearcoat, sheen, volume, extra, iridescence. */
static f32 *layer_word(de__material_params *o, u32 k) {
    de__gs_float4 *rows[6] = {&o->specular, &o->clearcoat, &o->sheen,
                              &o->volume,   &o->extra,     &o->iridescence};
    return &rows[k / 4u]->v[k % 4u];
}

static f32 layer_word_get(const de__material_params *o, u32 k) {
    const de__gs_float4 *rows[6] = {&o->specular, &o->clearcoat, &o->sheen,
                                    &o->volume,   &o->extra,     &o->iridescence};
    return rows[k / 4u]->v[k % 4u];
}

static u32 *tex_word(de__material_params *o, u32 k) {
    return &o->textures[k / 4u].v[k % 4u];
}

void de__layered_pack(const de_layered_material *m, de__material_params *o) {
    const u32 n = m->layer_count < DE_LAYERED_MAX_LAYERS ? m->layer_count : DE_LAYERED_MAX_LAYERS;
    for (u32 k = 0; k < 24u; ++k)
        *layer_word(o, k) = tagged(0u);
    for (u32 k = DE__LAYERED_PATTERN_SCALE_WORD; k < 20u; ++k)
        *tex_word(o, k) = 0u;
    for (u32 i = 0; i < n; ++i) {
        const de_material_layer *l = &m->layers[i];
        const u32 b = i * DE__LAYERED_WORDS_PER_LAYER;
        /* Valid colours are >= 0, so the half's sign bit is 0 and 15 bits hold it. */
        *layer_word(o, b + 0u) =
            tagged((de__layered_f16(l->color.x) & 0x7FFFu) | de__layered_unorm8(l->color.w) << 15);
        *layer_word(o, b + 1u) =
            tagged((de__layered_f16(l->color.y) & 0x7FFFu) | de__layered_unorm8(l->opacity) << 15);
        *layer_word(o, b + 2u) = tagged((de__layered_f16(l->color.z) & 0x7FFFu) |
                                        de__layered_unorm8(l->roughness) << 15);
        *layer_word(o, b + 3u) = tagged(de__layered_unorm8(l->metallic) |
                                        de__layered_unorm8(l->specular) << 8 | (l->blend & 3u) << 16);
        *layer_word(o, b + 4u) =
            tagged(de__layered_unorm8(l->coat) | de__layered_unorm8(l->coat_roughness) << 8);
        *layer_word(o, b + 5u) = tagged(de__layered_unorm8(l->iridescence) |
                                        de__layered_unorm8((l->iridescence_ior - 1.0f) * 0.5f) << 8);
        *tex_word(o, DE__LAYERED_THICKNESS_WORD + i) =
            (u32)de__layered_f16(l->thickness_min) | (u32)de__layered_f16(l->thickness_max) << 16;
        u32 *sw = tex_word(o, DE__LAYERED_PATTERN_SCALE_WORD + i / 2u);
        *sw |= (u32)de__layered_f16(l->pattern_scale) << (16u * (i & 1u));
    }
    o->subsurface.v[0] = m->tilt.x;
    o->subsurface.v[1] = m->tilt.y;
    o->subsurface.v[2] = m->view_weight;
    o->subsurface.v[3] = (f32)n;
    o->flags |= DE__MATERIAL_FLAG_LAYERED;
    o->flags &= ~(u32)DE__MATERIAL_FLAG_UNLIT;
    o->features &= DE__MATERIAL_FEATURE_FORWARD | DE__MATERIAL_FEATURE_DOUBLE_SIDED |
                   DE__MATERIAL_FEATURE_ALPHA_MASK;
}

void de__layered_unpack_layer(const de__material_params *o, u32 i, de_material_layer *out) {
    memset(out, 0, sizeof *out);
    if (i >= DE_LAYERED_MAX_LAYERS)
        return;
    const u32 b = i * DE__LAYERED_WORDS_PER_LAYER;
    u32 w[6];
    for (u32 k = 0; k < 6u; ++k)
        w[k] = untag(layer_word_get(o, b + k));
    out->color.x = de__layered_f16_to_f32((u16)(w[0] & 0x7FFFu));
    out->color.y = de__layered_f16_to_f32((u16)(w[1] & 0x7FFFu));
    out->color.z = de__layered_f16_to_f32((u16)(w[2] & 0x7FFFu));
    out->color.w = (f32)((w[0] >> 15) & 0xFFu) / 255.0f;
    out->opacity = (f32)((w[1] >> 15) & 0xFFu) / 255.0f;
    out->roughness = (f32)((w[2] >> 15) & 0xFFu) / 255.0f;
    out->metallic = (f32)(w[3] & 0xFFu) / 255.0f;
    out->specular = (f32)((w[3] >> 8) & 0xFFu) / 255.0f;
    out->blend = (w[3] >> 16) & 3u;
    out->coat = (f32)(w[4] & 0xFFu) / 255.0f;
    out->coat_roughness = (f32)((w[4] >> 8) & 0xFFu) / 255.0f;
    out->iridescence = (f32)(w[5] & 0xFFu) / 255.0f;
    out->iridescence_ior = 1.0f + 2.0f * (f32)((w[5] >> 8) & 0xFFu) / 255.0f;
    const u32 tw = o->textures[(DE__LAYERED_THICKNESS_WORD + i) / 4u]
                       .v[(DE__LAYERED_THICKNESS_WORD + i) % 4u];
    out->thickness_min = de__layered_f16_to_f32((u16)(tw & 0xFFFFu));
    out->thickness_max = de__layered_f16_to_f32((u16)(tw >> 16));
    const u32 sk = DE__LAYERED_PATTERN_SCALE_WORD + i / 2u;
    const u32 sw = o->textures[sk / 4u].v[sk % 4u];
    out->pattern_scale = de__layered_f16_to_f32((u16)(sw >> (16u * (i & 1u))));
}

/* ---- Registration ------------------------------------------------------------------------------- */

de_material_model de_material_model_layered(de_renderer *r) {
    if (r == NULL || r->material_models == NULL) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_model_layered: %s",
                      r == NULL ? "NULL renderer" : "the renderer has no material models");
        return (de_material_model){0};
    }
    const u32 found = de__material_models_find(r->material_models, DE__LAYERED_MODEL_NAME);
    if (found < DE__MATERIAL_MODEL_MAX)
        return (de_material_model){found + 1u};
    const char *entries[] = {DE__MATERIAL_MODEL_RESOLVE_ENTRY};
    de__engine_shader_code code;
    char why[256] = "";
    if (de__engine_shader_load(r->dev, r->alloc, DE__LAYERED_SHADER_NAME, 0, entries, 1, &code,
                               why, sizeof why) != DE_OK) {
        (void)DE_FAIL(DE_ERR_UNSUPPORTED, "material model \"%s\": engine shader %s: %s",
                      DE__LAYERED_MODEL_NAME, DE__LAYERED_SHADER_NAME, why);
        return (de_material_model){0};
    }
    de_shader_reflection refl;
    memset(&refl, 0, sizeof refl);
    const de__engine_shader_entry *e = &code.entries[0];
    if (e->stage == 0u) { /* the null backend's placeholder: the kernel's declared shape */
        refl.stage = DE_SHADER_STAGE_COMPUTE;
        refl.threadgroup[0] = DE__MATERIAL_MODEL_RESOLVE_GROUP;
        refl.threadgroup[1] = 1u;
        refl.threadgroup[2] = 1u;
        refl.push_constant_bytes = 0u;
    } else {
        refl.stage = (de_shader_stage)e->stage;
        memcpy(refl.threadgroup, e->threadgroup, sizeof refl.threadgroup);
        refl.push_constant_bytes = e->push_constant_bytes;
    }
    u32 id = 0;
    const de_result res =
        de__material_models_add(r->material_models, DE__LAYERED_MODEL_NAME, &e->blob, &refl, &id);
    de__engine_shader_code_free(&code);
    if (res != DE_OK)
        return (de_material_model){0};
    DE_INFO(r->log, "material model \"%s\" registered with id %u", DE__LAYERED_MODEL_NAME, id);
    de__material_instances_touch(r->material_instances);
    return (de_material_model){id + 1u};
}
