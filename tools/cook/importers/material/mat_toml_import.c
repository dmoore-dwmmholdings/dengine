/*
 * mat_toml_import.c: `.mat.toml` materials to DMAT (mat_toml_import.h; DENG-302).
 */
#include "cook/importers/material/mat_toml_import.h"

#include "core/de_toml_internal.h"
#include "render/formats/de_cooked_material.h"

#include <dengine/de_debug.h>

#include <stddef.h>
#include <stdio.h>
#include <string.h>

de_asset_type_desc de_mat_toml_import_type_desc(void) {
    de_asset_type_desc t;
    memset(&t, 0, sizeof t);
    t.name = "material";
    t.importer_version = DE_MAT_TOML_IMPORTER_VERSION;
    t.import = de_mat_toml_import;
    return t;
}

/* ---- Keys ------------------------------------------------------------------------------------ */

typedef enum mt_kind { MT_FLOAT, MT_VEC3, MT_COLOR4 } mt_kind;

/* A parameter key: where it goes in de_cooked_material_params, and the KHR extension it uses. */
typedef struct mt_param {
    const char *key;
    mt_kind kind;
    size_t offset;
    u32 ext; /* DE_COOKED_MAT_* feature bit, 0 = core glTF */
} mt_param;

#define P(key, kind, field, ext) {key, kind, offsetof(de_cooked_material_params, field), ext}
static const mt_param k_params[] = {
    P("base_color", MT_COLOR4, base_color, 0),
    P("metallic", MT_FLOAT, metallic, 0),
    P("roughness", MT_FLOAT, roughness, 0),
    P("normal_scale", MT_FLOAT, normal_scale, 0),
    P("occlusion_strength", MT_FLOAT, occlusion_strength, 0),
    P("emissive", MT_VEC3, emissive, 0),
    P("emissive_strength", MT_FLOAT, emissive_strength, DE_COOKED_MAT_EMISSIVE_STRENGTH),
    P("ior", MT_FLOAT, ior, DE_COOKED_MAT_IOR),
    P("specular", MT_FLOAT, specular, DE_COOKED_MAT_SPECULAR),
    P("specular_color", MT_VEC3, specular_color, DE_COOKED_MAT_SPECULAR),
    P("clearcoat", MT_FLOAT, clearcoat, DE_COOKED_MAT_CLEARCOAT),
    P("clearcoat_roughness", MT_FLOAT, clearcoat_roughness, DE_COOKED_MAT_CLEARCOAT),
    P("clearcoat_normal_scale", MT_FLOAT, clearcoat_normal_scale, DE_COOKED_MAT_CLEARCOAT),
    P("sheen_color", MT_VEC3, sheen_color, DE_COOKED_MAT_SHEEN),
    P("sheen_roughness", MT_FLOAT, sheen_roughness, DE_COOKED_MAT_SHEEN),
    P("transmission", MT_FLOAT, transmission, DE_COOKED_MAT_TRANSMISSION),
    P("thickness", MT_FLOAT, thickness, DE_COOKED_MAT_VOLUME),
    P("attenuation_color", MT_VEC3, attenuation_color, DE_COOKED_MAT_VOLUME),
    P("attenuation_distance", MT_FLOAT, attenuation_distance, DE_COOKED_MAT_VOLUME),
    P("diffuse_transmission", MT_FLOAT, diffuse_transmission, DE_COOKED_MAT_DIFFUSE_TRANSMISSION),
    P("diffuse_transmission_color", MT_VEC3, diffuse_transmission_color,
      DE_COOKED_MAT_DIFFUSE_TRANSMISSION),
    P("anisotropy", MT_FLOAT, anisotropy, DE_COOKED_MAT_ANISOTROPY),
    P("anisotropy_rotation", MT_FLOAT, anisotropy_rotation, DE_COOKED_MAT_ANISOTROPY),
    P("iridescence", MT_FLOAT, iridescence, DE_COOKED_MAT_IRIDESCENCE),
    P("iridescence_ior", MT_FLOAT, iridescence_ior, DE_COOKED_MAT_IRIDESCENCE),
    P("iridescence_thickness_min", MT_FLOAT, iridescence_thickness_min, DE_COOKED_MAT_IRIDESCENCE),
    P("iridescence_thickness_max", MT_FLOAT, iridescence_thickness_max, DE_COOKED_MAT_IRIDESCENCE),
    P("alpha_cutoff", MT_FLOAT, alpha_cutoff, 0),
    P("subsurface", MT_FLOAT, subsurface, 0),
    P("subsurface_radius", MT_VEC3, subsurface_radius, 0),
};
#undef P

/* The texture slots by name (de_cooked_tex_slot order): keys `<name>_tex`, `<name>_texcoord`. */
static const char *const k_slots[DE_COOKED_TEX_COUNT] = {"base_color",
                                                         "metal_rough",
                                                         "normal",
                                                         "occlusion",
                                                         "emissive",
                                                         "clearcoat",
                                                         "clearcoat_roughness",
                                                         "clearcoat_normal",
                                                         "sheen_color",
                                                         "sheen_roughness",
                                                         "specular",
                                                         "specular_color",
                                                         "transmission",
                                                         "thickness",
                                                         "diffuse_transmission",
                                                         "diffuse_transmission_color",
                                                         "anisotropy",
                                                         "iridescence",
                                                         "iridescence_thickness"};

static const char *const k_alpha_modes[3] = {"opaque", "mask", "blend"};

#define DE__MAT_TOML_LAYERED "layered" /* the engine's layered model (DENG-935) */

/* ---- Import ---------------------------------------------------------------------------------- */

typedef struct mt_state {
    de_asset_import_ctx *ctx;
    const char *source;
    de_cooked_material_params params;
    u32 flags, alpha_mode;
    const char *model; /* NULL = "standard" */
    bool unlit_key, unlit;
    const char *tex[DE_COOKED_TEX_COUNT];
    u32 texcoord[DE_COOKED_TEX_COUNT];
    u32 channels[DE_COOKED_TEX_COUNT]; /* DENG-1251: the channel codes, 0 = the slot's own */
    /* DENG-935: which slots a layer key (`mask_tex`, `layer<i>_tex`, `pattern<i>_tex`) or a
     * Standard key set, and the layer section (`[[layers]]`, `tilt`, `view_weight`). */
    bool tex_layer[DE_COOKED_TEX_COUNT], tex_standard[DE_COOKED_TEX_COUNT];
    bool layered;
    int layers_line;
    de_cooked_material_layered layers;
    char unknown[512];
    u32 unknown_count;
} mt_state;

static bool is_number(const toml_datum_t *v) {
    return v->type == TOML_FP64 || v->type == TOML_INT64;
}
static f32 number(const toml_datum_t *v) {
    return v->type == TOML_FP64 ? (f32)v->u.fp64 : (f32)v->u.int64;
}

static de_result bad_value(mt_state *m, const char *key, int line, const char *want) {
    return de_asset_import_fail(m->ctx, DE_ERR_PARSE, "%s:%d: `%s` must be %s", m->source, line,
                                key, want);
}

/* A parameter key; false when `key` is not one. */
static bool param_key(mt_state *m, const char *key, const toml_datum_t *v, de_result *r) {
    for (size_t i = 0; i < sizeof k_params / sizeof k_params[0]; ++i) {
        const mt_param *p = &k_params[i];
        if (strcmp(p->key, key) != 0)
            continue;
        f32 *dst = (f32 *)(void *)((u8 *)&m->params + p->offset);
        if (p->kind == MT_FLOAT) {
            if (!is_number(v)) {
                *r = bad_value(m, key, v->lineno, "a number");
                return true;
            }
            dst[0] = number(v);
        } else {
            const int32_t n = v->type == TOML_ARRAY ? v->u.arr.size : -1;
            bool ok = n == 3 || (p->kind == MT_COLOR4 && n == 4);
            for (int32_t k = 0; ok && k < n; ++k)
                ok = is_number(&v->u.arr.elem[k]);
            if (!ok) {
                *r = bad_value(m, key, v->lineno,
                               p->kind == MT_COLOR4 ? "an array of 3 or 4 numbers"
                                                    : "an array of 3 numbers");
                return true;
            }
            for (int32_t k = 0; k < n; ++k)
                dst[k] = number(&v->u.arr.elem[k]);
            if (p->kind == MT_COLOR4 && n == 3)
                dst[3] = 1.0f;
        }
        m->flags |= p->ext;
        return true;
    }
    return false;
}

/* DENG-935: the layer texture names, slots 5 to 13 of a layered material. */
static const char *const k_layer_slots[DE_COOKED_TEX_LAYER_PATTERN0 + DE_COOKED_MATERIAL_MAX_LAYERS -
                                       DE_COOKED_TEX_LAYER_MASK] = {
    "mask",   "layer0",   "layer1",   "layer2",  "layer3",
    "pattern0", "pattern1", "pattern2", "pattern3"};

/* `rest` of a texture key of slot `s`; false when it is not `_tex`, `_texcoord` or `_channel`. */
static bool texture_rest(mt_state *m, const char *key, u32 s, const char *rest, bool layer,
                         const toml_datum_t *v, de_result *r) {
    if (strcmp(rest, "_tex") != 0 && strcmp(rest, "_texcoord") != 0 &&
        strcmp(rest, "_channel") != 0)
        return false;
    if (layer)
        m->tex_layer[s] = true;
    else
        m->tex_standard[s] = true;
    if (strcmp(rest, "_tex") == 0) {
        if (v->type != TOML_STRING) {
            *r = bad_value(m, key, v->lineno, "a texture asset ID (a string)");
            return true;
        }
        de_error_clear();
        if (de_asset_id_from(v->u.s).hash == 0) {
            *r = de_asset_import_fail(m->ctx, DE_ERR_PARSE,
                                      "%s:%d: `%s`: \"%s\" is not a valid asset ID", m->source,
                                      v->lineno, key, v->u.s);
            return true;
        }
        m->tex[s] = v->u.s;
        return true;
    }
    if (strcmp(rest, "_texcoord") == 0) {
        if (v->type != TOML_INT64 || v->u.int64 < 0 || v->u.int64 > 1) {
            *r = bad_value(m, key, v->lineno, "0 or 1");
            return true;
        }
        m->texcoord[s] = (u32)v->u.int64;
        return true;
    }
    if (strcmp(rest, "_channel") == 0) { /* DENG-1251 */
        if (v->type != TOML_STRING || !de_cooked_material_channels_parse(v->u.s, &m->channels[s])) {
            *r = bad_value(m, key, v->lineno,
                           "\"r\", \"g\", \"b\", \"a\" or a swizzle of four of them (\"bgra\")");
            return true;
        }
        return true;
    }
    return false;
}

/* A texture key (`<slot>_tex`, `<slot>_texcoord`, `<slot>_channel`, or a layer one); false when
 * `key` is not one. */
static bool texture_key(mt_state *m, const char *key, const toml_datum_t *v, de_result *r) {
    const size_t n = strlen(key);
    for (u32 i = 0; i < sizeof k_layer_slots / sizeof k_layer_slots[0]; ++i) {
        const size_t sl = strlen(k_layer_slots[i]);
        if (n > sl && strncmp(key, k_layer_slots[i], sl) == 0 &&
            texture_rest(m, key, DE_COOKED_TEX_LAYER_MASK + i, key + sl, true, v, r))
            return true;
    }
    for (u32 s = 0; s < DE_COOKED_TEX_COUNT; ++s) {
        const size_t sl = strlen(k_slots[s]);
        if (n > sl && strncmp(key, k_slots[s], sl) == 0 &&
            texture_rest(m, key, s, key + sl, false, v, r))
            return true;
    }
    return false;
}

/* ---- DENG-935: the layer section -------------------------------------------------------------- */

static const char *const k_blends[DE_COOKED_LAYER_BLEND_COUNT] = {"mix", "multiply", "add",
                                                                   "screen"};

typedef struct mt_layer_param {
    const char *key;
    size_t offset;
} mt_layer_param;
#define LP(field) {#field, offsetof(de_cooked_material_layer, field)}
static const mt_layer_param k_layer_params[] = {
    LP(roughness), LP(metallic),        LP(specular),      LP(coat),
    LP(coat_roughness), LP(opacity),    LP(iridescence),   LP(iridescence_ior),
    LP(thickness_min),  LP(thickness_max), LP(pattern_scale)};
#undef LP

/* A `[[layers]]` table into `l`. */
static de_result layer_table(mt_state *m, u32 index, const toml_datum_t *t,
                             de_cooked_material_layer *l) {
    for (int32_t k = 0; k < t->u.tab.size; ++k) {
        const char *key = t->u.tab.key[k];
        const toml_datum_t *v = &t->u.tab.value[k];
        bool known = false;
        for (size_t i = 0; i < sizeof k_layer_params / sizeof k_layer_params[0]; ++i) {
            if (strcmp(key, k_layer_params[i].key) != 0)
                continue;
            if (!is_number(v))
                return bad_value(m, key, v->lineno, "a number");
            *(f32 *)(void *)((u8 *)l + k_layer_params[i].offset) = number(v);
            known = true;
            break;
        }
        if (known)
            continue;
        if (strcmp(key, "color") == 0) {
            const bool ok = v->type == TOML_ARRAY && (v->u.arr.size == 3 || v->u.arr.size == 4);
            for (int32_t i = 0; ok && i < v->u.arr.size; ++i)
                if (!is_number(&v->u.arr.elem[i]))
                    return bad_value(m, key, v->lineno, "an array of 3 or 4 numbers");
            if (!ok)
                return bad_value(m, key, v->lineno, "an array of 3 or 4 numbers");
            for (int32_t i = 0; i < v->u.arr.size; ++i)
                l->color[i] = number(&v->u.arr.elem[i]);
            continue;
        }
        if (strcmp(key, "blend") == 0) {
            for (u32 i = 0; v->type == TOML_STRING && i < DE_COOKED_LAYER_BLEND_COUNT; ++i)
                if (strcmp(v->u.s, k_blends[i]) == 0) {
                    l->blend = i;
                    known = true;
                }
            if (!known)
                return bad_value(m, key, v->lineno,
                                 "\"mix\", \"multiply\", \"add\" or \"screen\"");
            continue;
        }
        return de_asset_import_fail(m->ctx, DE_ERR_PARSE,
                                    "%s:%d: unknown key `%s` in layer %u (keys are the "
                                    "de_material_layer fields)",
                                    m->source, v->lineno, key, index);
    }
    return DE_OK;
}

/* The layer keys: `layers`, `tilt`, `view_weight`; false when `key` is not one. */
static bool layer_key(mt_state *m, const char *key, const toml_datum_t *v, de_result *r) {
    if (strcmp(key, "layers") == 0) {
        if (v->type != TOML_ARRAY || v->u.arr.size < 1 ||
            v->u.arr.size > (int32_t)DE_COOKED_MATERIAL_MAX_LAYERS) {
            *r = bad_value(m, key, v->lineno, "1 to 4 `[[layers]]` tables");
            return true;
        }
        m->layered = true;
        m->layers_line = v->lineno;
        m->layers.layer_count = (u32)v->u.arr.size;
        for (int32_t i = 0; i < v->u.arr.size && *r == DE_OK; ++i) {
            const toml_datum_t *t = &v->u.arr.elem[i];
            if (t->type != TOML_TABLE)
                *r = bad_value(m, key, v->lineno, "1 to 4 `[[layers]]` tables");
            else
                *r = layer_table(m, (u32)i, t, &m->layers.layers[i]);
        }
        return true;
    }
    if (strcmp(key, "tilt") == 0) {
        if (v->type != TOML_ARRAY || v->u.arr.size != 2 || !is_number(&v->u.arr.elem[0]) ||
            !is_number(&v->u.arr.elem[1])) {
            *r = bad_value(m, key, v->lineno, "an array of 2 numbers");
            return true;
        }
        m->layers.tilt[0] = number(&v->u.arr.elem[0]);
        m->layers.tilt[1] = number(&v->u.arr.elem[1]);
        return true;
    }
    if (strcmp(key, "view_weight") == 0) {
        if (!is_number(v)) {
            *r = bad_value(m, key, v->lineno, "a number");
            return true;
        }
        m->layers.view_weight = number(v);
        return true;
    }
    return false;
}

/* The other keys: model, alpha_mode, double_sided, unlit; false when `key` is not one. */
static bool other_key(mt_state *m, const char *key, const toml_datum_t *v, de_result *r) {
    if (strcmp(key, "model") == 0) {
        if (v->type != TOML_STRING || v->u.str.len == 0 || v->u.str.len > 31) {
            *r = bad_value(m, key, v->lineno, "a model name (1 to 31 bytes)");
            return true;
        }
        m->model = v->u.s;
        return true;
    }
    if (strcmp(key, "alpha_mode") == 0) {
        for (u32 i = 0; v->type == TOML_STRING && i < 3u; ++i)
            if (strcmp(v->u.s, k_alpha_modes[i]) == 0) {
                m->alpha_mode = i;
                return true;
            }
        *r = bad_value(m, key, v->lineno, "\"opaque\", \"mask\" or \"blend\"");
        return true;
    }
    if (strcmp(key, "double_sided") == 0 || strcmp(key, "unlit") == 0) {
        if (v->type != TOML_BOOLEAN) {
            *r = bad_value(m, key, v->lineno, "true or false");
            return true;
        }
        if (key[0] == 'd') {
            m->flags = v->u.boolean ? m->flags | DE_COOKED_MAT_DOUBLE_SIDED
                                    : m->flags & ~(u32)DE_COOKED_MAT_DOUBLE_SIDED;
        } else {
            m->unlit_key = true;
            m->unlit = v->u.boolean;
        }
        return true;
    }
    return false;
}

static void put_u32(u8 *p, u32 v) {
    de_cooked_put_u32(p, v);
}

/* A source that is already a cooked material (DMAT, any version the runtime reads): checked and
 * passed through, its textures declared as dependencies. */
static de_result pass_through(de_asset_import_ctx *ctx, const char *source, const void *data,
                              u64 size) {
    de_cooked_material_view v;
    const char *why = NULL;
    if (!de_cooked_material_parse(data, size, &v, &why))
        return de_asset_import_fail(ctx, DE_ERR_PARSE, "%s: not a valid cooked material: %s",
                                    source, why);
    for (u32 i = 0; i < v.texture_count; ++i) {
        const de_result r =
            de_asset_import_add_dependency(ctx, (de_asset_id){v.textures[i].asset_id});
        if (r != DE_OK)
            return de_asset_import_fail(ctx, r, "%s: texture dependency", source);
    }
    const de_result r = de_asset_import_write(ctx, data, size);
    return r == DE_OK ? DE_OK : de_asset_import_fail(ctx, r, "%s: writing", source);
}

de_result de_mat_toml_import(de_asset_import_ctx *ctx) {
    mt_state m;
    memset(&m, 0, sizeof m);
    m.ctx = ctx;
    m.source = de_asset_import_source_path(ctx);
    m.params = de_cooked_material_params_default();
    m.layers = de_cooked_material_layered_default();
    u64 len = 0;
    const char *src = (const char *)de_asset_import_source(ctx, &len);
    if (len >= 4u && memcmp(src, DE_COOKED_MATERIAL_MAGIC, 4) == 0)
        return pass_through(ctx, m.source, src, len);
    if (len > (u64)INT32_MAX)
        return de_asset_import_fail(ctx, DE_ERR_PARSE, "%s is too large", m.source);
    toml_result_t tr = de__toml_parse(de_asset_import_allocator(ctx), src, (int)len);
    if (!tr.ok) {
        const de_result fr = de_asset_import_fail(ctx, DE_ERR_PARSE, "%s: %s", m.source, tr.errmsg);
        de__toml_free(tr);
        return fr;
    }

    /* Every key once, in any order: the output depends only on the values. */
    de_result r = DE_OK;
    const toml_datum_t *top = &tr.toptab;
    for (int32_t k = 0; k < top->u.tab.size && r == DE_OK; ++k) {
        const char *key = top->u.tab.key[k];
        const toml_datum_t *v = &top->u.tab.value[k];
        if (param_key(&m, key, v, &r) || texture_key(&m, key, v, &r) ||
            other_key(&m, key, v, &r) || layer_key(&m, key, v, &r))
            continue;
        /* Unknown: collected, so the error names them all. */
        const size_t used = strlen(m.unknown);
        snprintf(m.unknown + used, sizeof m.unknown - used, "%s`%s` (line %d)",
                 m.unknown_count != 0 ? ", " : "", key, v->lineno);
        m.unknown_count++;
    }
    if (r == DE_OK && m.unknown_count != 0)
        r = de_asset_import_fail(
            ctx, DE_ERR_PARSE,
            "%s: unknown key%s %s (keys are the de_standard_material fields, "
            "`model`, `<slot>_tex`, `<slot>_texcoord`, `<slot>_channel` and the "
            "layer keys)",
            m.source, m.unknown_count == 1 ? "" : "s", m.unknown);

    /* DENG-935: a layered material is the "layered" model; slots 5 to 13 are its textures. */
    if (r == DE_OK && m.layered) {
        char why[160];
        if (m.model != NULL && strcmp(m.model, DE__MAT_TOML_LAYERED) != 0)
            r = de_asset_import_fail(ctx, DE_ERR_PARSE,
                                     "%s:%d: `[[layers]]` with `model = \"%s\"` (layers are the "
                                     "\"layered\" model)",
                                     m.source, m.layers_line, m.model);
        else if (m.unlit_key && m.unlit)
            r = de_asset_import_fail(ctx, DE_ERR_PARSE, "%s: `unlit = true` with `[[layers]]`",
                                     m.source);
        else if (!de_cooked_material_layered_check(&m.layers, why, sizeof why))
            r = de_asset_import_fail(ctx, DE_ERR_PARSE, "%s:%d: %s", m.source, m.layers_line, why);
        for (u32 s = DE_COOKED_TEX_LAYER_MASK;
             r == DE_OK && s < DE_COOKED_TEX_LAYER_PATTERN0 + DE_COOKED_MATERIAL_MAX_LAYERS; ++s)
            if (m.tex_standard[s])
                r = de_asset_import_fail(ctx, DE_ERR_PARSE,
                                         "%s: `%s_tex` on a layered material (slot %u is `%s_tex` "
                                         "there)",
                                         m.source, k_slots[s], s,
                                         k_layer_slots[s - DE_COOKED_TEX_LAYER_MASK]);
        m.model = DE__MAT_TOML_LAYERED;
        m.flags |= DE_COOKED_MAT_LAYERED;
    }
    for (u32 s = 0; r == DE_OK && !m.layered && s < DE_COOKED_TEX_COUNT; ++s)
        if (m.tex_layer[s])
            r = de_asset_import_fail(ctx, DE_ERR_PARSE, "%s: `%s_tex` needs `[[layers]]`",
                                     m.source, k_layer_slots[s - DE_COOKED_TEX_LAYER_MASK]);

    /* The model: "standard" and "unlit" by the flags (readable by every DMAT reader), the others
     * by name hash, resolved at run time against the registered models. */
    u32 model_hash = 0;
    if (r == DE_OK) {
        const bool unlit_model = m.model != NULL && strcmp(m.model, "unlit") == 0;
        const bool standard_model = m.model == NULL || strcmp(m.model, "standard") == 0;
        if (m.unlit_key && m.unlit && !unlit_model && !standard_model)
            r = de_asset_import_fail(ctx, DE_ERR_PARSE,
                                     "%s: `unlit = true` with `model = \"%s\"`; use one of them",
                                     m.source, m.model);
        else if (m.unlit_key && m.unlit && m.model != NULL && standard_model)
            r = de_asset_import_fail(ctx, DE_ERR_PARSE,
                                     "%s: `unlit = true` with `model = \"standard\"`", m.source);
        else if (unlit_model && m.unlit_key && !m.unlit)
            r = de_asset_import_fail(ctx, DE_ERR_PARSE,
                                     "%s: `unlit = false` with `model = \"unlit\"`", m.source);
        if (unlit_model || (m.unlit_key && m.unlit))
            m.flags |= DE_COOKED_MAT_UNLIT;
        if (!unlit_model && !standard_model)
            model_hash = de_cooked_material_model_hash(m.model);
    }

    /* Textures: dependencies, then the DMAT bytes. */
    u32 tex_count = 0;
    for (u32 s = 0; s < DE_COOKED_TEX_COUNT && r == DE_OK; ++s) {
        if (m.tex[s] == NULL)
            continue;
        ++tex_count;
        r = de_asset_import_add_dependency(ctx, de_asset_id_from(m.tex[s]));
        if (r != DE_OK)
            r = de_asset_import_fail(ctx, r, "%s: texture \"%s\"", m.source, m.tex[s]);
    }
    if (r == DE_OK) {
        const u32 total = DE_COOKED_MATERIAL_HEADER_SIZE + DE_COOKED_MATERIAL_PARAMS_SIZE +
                          tex_count * DE_COOKED_MATERIAL_TEX_SIZE +
                          (m.layered ? DE_COOKED_MATERIAL_LAYERED_SIZE : 0u);
        u8 head[DE_COOKED_MATERIAL_HEADER_SIZE];
        memcpy(head, DE_COOKED_MATERIAL_MAGIC, 4);
        put_u32(head + 4, m.layered ? DE_COOKED_MATERIAL_VERSION_LAYERED
                                    : DE_COOKED_MATERIAL_VERSION);
        put_u32(head + 8, m.flags);
        put_u32(head + 12, m.alpha_mode);
        put_u32(head + 16, DE_COOKED_MATERIAL_PARAMS_SIZE);
        put_u32(head + 20, tex_count);
        put_u32(head + 24, total);
        put_u32(head + 28, model_hash);
        r = de_asset_import_write(ctx, head, sizeof head);
        f32 f[DE_COOKED_MATERIAL_PARAM_FLOATS];
        memcpy(f, &m.params, sizeof f);
        u8 pb[DE_COOKED_MATERIAL_PARAMS_SIZE];
        for (u32 i = 0; i < DE_COOKED_MATERIAL_PARAM_FLOATS; ++i)
            de_cooked_put_f32(pb + 4u * i, f[i]);
        if (r == DE_OK)
            r = de_asset_import_write(ctx, pb, sizeof pb);
        for (u32 s = 0; s < DE_COOKED_TEX_COUNT && r == DE_OK; ++s) {
            if (m.tex[s] == NULL)
                continue;
            u8 t[DE_COOKED_MATERIAL_TEX_SIZE];
            put_u32(t, s);
            put_u32(t + 4, m.texcoord[s] | m.channels[s] << DE_COOKED_CHANNELS_SHIFT);
            de_cooked_put_u64(t + 8, de_asset_id_from(m.tex[s]).hash);
            r = de_asset_import_write(ctx, t, sizeof t);
        }
        if (r == DE_OK && m.layered) { /* DENG-935: the layer section, after the textures */
            u8 lb[DE_COOKED_MATERIAL_LAYERED_SIZE];
            de_cooked_material_layered_put(lb, &m.layers);
            r = de_asset_import_write(ctx, lb, sizeof lb);
        }
        if (r != DE_OK)
            r = de_asset_import_fail(ctx, r, "%s: writing the cooked material", m.source);
    }
    de__toml_free(tr);
    return r;
}
