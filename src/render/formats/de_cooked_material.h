/*
 * de_cooked_material.h: the cooked standard material format DMAT, versions 1 to 3 (SPEC
 * §12.6; DENG-101, DENG-302, DENG-935).
 * Internal; include as "render/formats/de_cooked_material.h".
 *
 * A `material` asset holding the parameters of de_standard_material (de_render.h) with texture
 * asset IDs instead of handles. The model importer writes one per source material
 * (`<model>#material:<name>`), the `.mat.toml` importer one per file (DENG-302); the runtime
 * material loader (DENG-105) turns the IDs into handles. Version 1 covers glTF 2.0
 * metallic-roughness and the KHR_materials_* extensions of SPEC §12.6; version 2 (DENG-302) adds
 * the subsurface parameters and the material model; version 3 (DENG-935) adds the layer stack of
 * a layered material (DE_COOKED_MAT_LAYERED). Writers write version 2 unless the material has
 * layers, so a material without them stays readable by version 2 readers.
 *
 * Every field is little-endian (de_cooked_le.h). Layout:
 *
 *   header      DE_COOKED_MATERIAL_HEADER_SIZE (32) bytes:
 *                 0  u8[4] magic "DMAT"
 *                 4  u32   format version (DE_COOKED_MATERIAL_VERSION)
 *                 8  u32   flags (DE_COOKED_MAT_*)
 *                12  u32   alpha mode (de_cooked_alpha_mode)
 *                16  u32   parameter bytes P (DE_COOKED_MATERIAL_PARAMS_SIZE; version 1: 164)
 *                20  u32   texture count T (at most DE_COOKED_TEX_COUNT)
 *                24  u32   total size of the blob (32 + P + 16 T)
 *                28  u32   material model (version 2): 0 = the built-in model the flags select
 *                           (Standard, or Unlit with DE_COOKED_MAT_UNLIT); otherwise
 *                           de_cooked_material_model_hash of the model's name ("standard",
 *                           "unlit", ... or a game model's, de_material_model_register).
 *                           Version 1: reserved, 0.
 *   parameters  P bytes: the f32 fields of de_cooked_material_params, in declaration order
 *               (version 1: the first DE_COOKED_MATERIAL_PARAM_FLOATS_V1 of them; the parser fills
 *               the rest with their defaults).
 *   textures    T x 16: u32 slot (de_cooked_tex_slot), u32 texcoord word, u64 texture
 *               asset ID (never 0). Sorted by slot, each slot once. The texcoord word: bits 0-7
 *               the texcoord set (0 or 1); versions 2 and 3, bits 8-15 the channel code
 *               (DENG-1251, de_cooked_material_channels_*: 0 = the slot's own channels, so a
 *               material without a remap keeps its bytes); bits 16-31 zero.
 *
 *   layers      version 3 with DE_COOKED_MAT_LAYERED only (DENG-935):
 *               DE_COOKED_MATERIAL_LAYERED_SIZE (272) bytes after the textures:
 *                 0  u32   layer count (0 to DE_COOKED_MATERIAL_MAX_LAYERS)
 *                 4  f32   tilt x, tilt y (-1 to 1)
 *                12  f32   view weight (0 to 1)
 *                16  4 x 64 bytes, one record per layer (unused records zero): the 16 words of
 *                    de_cooked_material_layer in declaration order (f32, the last u32 blend)
 *               The layers use texture slots 5 (mask), 6..9 (layer colour) and 10..13 (pattern)
 *               under their Standard names (DE_COOKED_TEX_LAYER_*).
 *
 *   trailer     optional, version 2 and 3 (DENG-774): u64 model asset ID, 8 bytes after the
 *               textures (and the layers): the blob is then 8 bytes longer. It names the
 *               `material_graph` asset that registers the model; the loader makes it a runtime
 *               dependency, so the model exists before the material is READY. Never 0 when
 *               present.
 *
 * Bump DE_COOKED_MATERIAL_VERSION_MAX on any change that old parsers must refuse. The parser
 * reads versions 1 to 3.
 */
#ifndef DE_RENDER_FORMATS_COOKED_MATERIAL_H
#define DE_RENDER_FORMATS_COOKED_MATERIAL_H

#include "render/formats/de_cooked_le.h"

#include <dengine/de_base.h>

#include <math.h>
#include <stdio.h>

DE_EXTERN_C_BEGIN

#define DE_COOKED_MATERIAL_MAGIC       "DMAT"
#define DE_COOKED_MATERIAL_VERSION     2u /**< what a writer writes for a material without layers */
#define DE_COOKED_MATERIAL_VERSION_LAYERED 3u /**< what it writes with DE_COOKED_MAT_LAYERED */
#define DE_COOKED_MATERIAL_VERSION_MAX     3u /**< the newest version the parser reads */
#define DE_COOKED_MATERIAL_HEADER_SIZE 32u
#define DE_COOKED_MATERIAL_TEX_SIZE    16u
#define DE_COOKED_MATERIAL_TRAILER_SIZE 8u /**< the optional model asset ID (DENG-774) */

/** Material flags. The feature bits say which KHR_materials_* extension the source used. */
enum {
    DE_COOKED_MAT_DOUBLE_SIDED = 1u << 0,
    DE_COOKED_MAT_UNLIT = 1u << 1, /**< KHR_materials_unlit */
    /** version 3: the layer section follows the textures (DENG-935) */
    DE_COOKED_MAT_LAYERED = 1u << 2,
    DE_COOKED_MAT_EMISSIVE_STRENGTH = 1u << 8,
    DE_COOKED_MAT_IOR = 1u << 9,
    DE_COOKED_MAT_SPECULAR = 1u << 10,
    DE_COOKED_MAT_CLEARCOAT = 1u << 11,
    DE_COOKED_MAT_SHEEN = 1u << 12,
    DE_COOKED_MAT_TRANSMISSION = 1u << 13,
    DE_COOKED_MAT_VOLUME = 1u << 14,
    DE_COOKED_MAT_DIFFUSE_TRANSMISSION = 1u << 15,
    DE_COOKED_MAT_ANISOTROPY = 1u << 16,
    DE_COOKED_MAT_IRIDESCENCE = 1u << 17
};

/** de_standard_material.alpha_mode values. */
typedef enum de_cooked_alpha_mode {
    DE_COOKED_ALPHA_OPAQUE = 0,
    DE_COOKED_ALPHA_MASK = 1,
    DE_COOKED_ALPHA_BLEND = 2
} de_cooked_alpha_mode;

/** Texture slots, in table order. */
typedef enum de_cooked_tex_slot {
    DE_COOKED_TEX_BASE_COLOR = 0,             /**< sRGB colour */
    DE_COOKED_TEX_METAL_ROUGH,                /**< linear: G roughness, B metallic */
    DE_COOKED_TEX_NORMAL,                     /**< tangent-space normal map */
    DE_COOKED_TEX_OCCLUSION,                  /**< linear: R */
    DE_COOKED_TEX_EMISSIVE,                   /**< sRGB colour */
    DE_COOKED_TEX_CLEARCOAT,                  /**< linear: R */
    DE_COOKED_TEX_CLEARCOAT_ROUGHNESS,        /**< linear: G */
    DE_COOKED_TEX_CLEARCOAT_NORMAL,           /**< normal map */
    DE_COOKED_TEX_SHEEN_COLOR,                /**< sRGB colour */
    DE_COOKED_TEX_SHEEN_ROUGHNESS,            /**< linear: A */
    DE_COOKED_TEX_SPECULAR,                   /**< linear: A */
    DE_COOKED_TEX_SPECULAR_COLOR,             /**< sRGB colour */
    DE_COOKED_TEX_TRANSMISSION,               /**< linear: R */
    DE_COOKED_TEX_THICKNESS,                  /**< linear: G */
    DE_COOKED_TEX_DIFFUSE_TRANSMISSION,       /**< linear: A */
    DE_COOKED_TEX_DIFFUSE_TRANSMISSION_COLOR, /**< sRGB colour */
    DE_COOKED_TEX_ANISOTROPY,                 /**< linear: RG direction, B strength */
    DE_COOKED_TEX_IRIDESCENCE,                /**< linear: R */
    DE_COOKED_TEX_IRIDESCENCE_THICKNESS,      /**< linear: G */
    DE_COOKED_TEX_COUNT
} de_cooked_tex_slot;

/**
 * The scalar parameters (glTF factors). Only f32 fields, so there is no padding; the encoding is
 * the fields in this order. de_standard_material has no field yet for occlusion_strength,
 * clearcoat_normal_scale and diffuse_transmission_color (S12 maps them). Version 2 appends the
 * subsurface fields (DENG-302); version 1 ends at alpha_cutoff.
 */
typedef struct de_cooked_material_params {
    f32 base_color[4]; /**< linear RGBA */
    f32 metallic, roughness;
    f32 normal_scale;
    f32 occlusion_strength;
    f32 emissive[3]; /**< linear RGB */
    f32 emissive_strength;
    f32 ior;
    f32 specular;
    f32 specular_color[3];
    f32 clearcoat, clearcoat_roughness, clearcoat_normal_scale;
    f32 sheen_color[3];
    f32 sheen_roughness;
    f32 transmission;
    f32 thickness;
    f32 attenuation_color[3];
    f32 attenuation_distance; /**< +inf = no attenuation */
    f32 diffuse_transmission;
    f32 diffuse_transmission_color[3];
    f32 anisotropy, anisotropy_rotation;
    f32 iridescence, iridescence_ior, iridescence_thickness_min, iridescence_thickness_max;
    f32 alpha_cutoff;
    /* Version 2 (DENG-302): */
    f32 subsurface;
    f32 subsurface_radius[3]; /**< metres per channel */
} de_cooked_material_params;

#define DE_COOKED_MATERIAL_PARAM_FLOATS    45u
#define DE_COOKED_MATERIAL_PARAM_FLOATS_V1 41u
#define DE_COOKED_MATERIAL_PARAMS_SIZE     (DE_COOKED_MATERIAL_PARAM_FLOATS * 4u)
DE_STATIC_ASSERT(sizeof(de_cooked_material_params) == DE_COOKED_MATERIAL_PARAMS_SIZE,
                 "de_cooked_material_params must be packed f32 fields");

/** The glTF 2.0 defaults (core spec and each extension's defaults). */
static inline de_cooked_material_params de_cooked_material_params_default(void) {
    de_cooked_material_params m;
    memset(&m, 0, sizeof m);
    for (u32 i = 0; i < 4; ++i)
        m.base_color[i] = 1.0f;
    m.metallic = 1.0f;
    m.roughness = 1.0f;
    m.normal_scale = 1.0f;
    m.occlusion_strength = 1.0f;
    m.emissive_strength = 1.0f;
    m.ior = 1.5f;
    m.specular = 1.0f;
    m.clearcoat_normal_scale = 1.0f;
    for (u32 i = 0; i < 3; ++i) {
        m.specular_color[i] = 1.0f;
        m.attenuation_color[i] = 1.0f;
        m.diffuse_transmission_color[i] = 1.0f;
    }
    m.attenuation_distance = INFINITY;
    m.iridescence_ior = 1.3f;
    m.iridescence_thickness_min = 100.0f;
    m.iridescence_thickness_max = 400.0f;
    m.alpha_cutoff = 0.5f;
    for (u32 i = 0; i < 3; ++i)
        m.subsurface_radius[i] = 1.0f;
    return m;
}

/** The value of header word 28 for model `name` (DENG-302): the low 32 bits of FNV-1a 64 over
 * the name's bytes, never 0 (0 becomes 1). Pure. */
static inline u32 de_cooked_material_model_hash(const char *name) {
    u64 h = 0xcbf29ce484222325ull;
    for (const unsigned char *p = (const unsigned char *)name; p != NULL && *p != 0; ++p) {
        h ^= (u64)*p;
        h *= 0x100000001b3ull;
    }
    const u32 v = (u32)h;
    return v != 0 ? v : 1u;
}

/* ---- Layers (version 3, DENG-935) ---------------------------------------------------------- */

#define DE_COOKED_MATERIAL_MAX_LAYERS 4u
/** The texture slots a layered material uses (aliases of Standard slots it does not use). */
#define DE_COOKED_TEX_LAYER_MASK    5u  /**< linear: channel i is the coverage of layer i */
#define DE_COOKED_TEX_LAYER_COLOR0  6u  /**< + i: layer i's colour (sRGB), x its colour */
#define DE_COOKED_TEX_LAYER_PATTERN0 10u /**< + i: layer i's pattern: R film strength, G thickness */
/** The colour blends of a layer over what is below it (de_layer_blend in de_render.h). */
enum {
    DE_COOKED_LAYER_BLEND_MIX = 0,
    DE_COOKED_LAYER_BLEND_MULTIPLY = 1,
    DE_COOKED_LAYER_BLEND_ADD = 2,
    DE_COOKED_LAYER_BLEND_SCREEN = 3,
    DE_COOKED_LAYER_BLEND_COUNT = 4
};
/** The largest finite colour channel and film thickness (nm) a layer may have (the GPU block
 * stores them as half floats). */
#define DE_COOKED_LAYER_COLOR_MAX     65504.0f
#define DE_COOKED_LAYER_THICKNESS_MAX 2000.0f
#define DE_COOKED_LAYER_PATTERN_SCALE_MAX 1024.0f

/** One layer: 16 four-byte words (the cooked record, and the fields of de_material_layer). */
typedef struct de_cooked_material_layer {
    f32 color[4]; /**< linear RGB (0 .. DE_COOKED_LAYER_COLOR_MAX), A coverage 0..1 */
    f32 roughness, metallic, specular; /**< 0..1 */
    f32 coat, coat_roughness;          /**< 0..1: a clear coat over the layer */
    f32 opacity;                       /**< 0..1: scales the layer's coverage */
    f32 iridescence;                   /**< 0..1: the thin film's strength */
    f32 iridescence_ior;               /**< 1..3: the film's index of refraction */
    f32 thickness_min, thickness_max;  /**< nm, 0 <= min <= max <= DE_COOKED_LAYER_THICKNESS_MAX */
    f32 pattern_scale;                 /**< > 0 .. DE_COOKED_LAYER_PATTERN_SCALE_MAX: pattern UV x */
    u32 blend;                         /**< DE_COOKED_LAYER_BLEND_* */
} de_cooked_material_layer;
/** The layer section. */
typedef struct de_cooked_material_layered {
    u32 layer_count;
    f32 tilt[2];     /**< -1..1: the app's tilt, added to the view in the tangent frame */
    f32 view_weight; /**< 0..1: how much the real view direction counts (0 = tilt only) */
    de_cooked_material_layer layers[DE_COOKED_MATERIAL_MAX_LAYERS];
} de_cooked_material_layered;
#define DE_COOKED_MATERIAL_LAYER_SIZE   64u
#define DE_COOKED_MATERIAL_LAYERED_SIZE (16u + DE_COOKED_MATERIAL_MAX_LAYERS * 64u)
DE_STATIC_ASSERT(sizeof(de_cooked_material_layer) == DE_COOKED_MATERIAL_LAYER_SIZE &&
                     sizeof(de_cooked_material_layered) == DE_COOKED_MATERIAL_LAYERED_SIZE,
                 "de_cooked_material_layered must be packed 4-byte fields");

/** A layer with no effect but its colour: white, roughness 0.5, dielectric, full coverage, no
 * coat or film, the KHR film defaults (IOR 1.3, 100 to 400 nm), pattern scale 1, MIX. */
static inline de_cooked_material_layer de_cooked_material_layer_default(void) {
    de_cooked_material_layer l;
    memset(&l, 0, sizeof l);
    for (u32 i = 0; i < 4; ++i)
        l.color[i] = 1.0f;
    l.roughness = 0.5f;
    l.specular = 1.0f;
    l.opacity = 1.0f;
    l.iridescence_ior = 1.3f;
    l.thickness_min = 100.0f;
    l.thickness_max = 400.0f;
    l.pattern_scale = 1.0f;
    l.blend = DE_COOKED_LAYER_BLEND_MIX;
    return l;
}

/** No layers, no tilt, view weight 1; every record a default layer. */
static inline de_cooked_material_layered de_cooked_material_layered_default(void) {
    de_cooked_material_layered d;
    memset(&d, 0, sizeof d);
    d.view_weight = 1.0f;
    for (u32 i = 0; i < DE_COOKED_MATERIAL_MAX_LAYERS; ++i)
        d.layers[i] = de_cooked_material_layer_default();
    return d;
}

static inline bool de_cooked__in(f32 v, f32 lo, f32 hi) {
    return v >= lo && v <= hi; /* false for NaN */
}

/**
 * Checks a layer section: the count, every field of the first `layer_count` layers, the tilt and
 * the view weight (ranges as documented on the fields; NaN and infinities fail). False with the
 * first problem in `why` (`cap` bytes, nullable): "layer 2: roughness 1.5 is not in [0, 1]".
 * Pure, allocation-free.
 */
static inline bool de_cooked_material_layered_check(const de_cooked_material_layered *d, char *why,
                                                    size_t cap) {
#define DE_COOKED__LFAIL(...)                                                                      \
    do {                                                                                           \
        if (why != NULL && cap > 0)                                                                \
            snprintf(why, cap, __VA_ARGS__);                                                       \
        return false;                                                                              \
    } while (0)
    if (d == NULL)
        DE_COOKED__LFAIL("no layers");
    if (d->layer_count > DE_COOKED_MATERIAL_MAX_LAYERS)
        DE_COOKED__LFAIL("%u layers (at most %u)", d->layer_count, DE_COOKED_MATERIAL_MAX_LAYERS);
    for (u32 i = 0; i < 2; ++i)
        if (!de_cooked__in(d->tilt[i], -1.0f, 1.0f))
            DE_COOKED__LFAIL("tilt %c %g is not in [-1, 1]", i == 0 ? 'x' : 'y', (double)d->tilt[i]);
    if (!de_cooked__in(d->view_weight, 0.0f, 1.0f))
        DE_COOKED__LFAIL("view_weight %g is not in [0, 1]", (double)d->view_weight);
    for (u32 i = 0; i < d->layer_count; ++i) {
        const de_cooked_material_layer *l = &d->layers[i];
        for (u32 c = 0; c < 3; ++c)
            if (!de_cooked__in(l->color[c], 0.0f, DE_COOKED_LAYER_COLOR_MAX))
                DE_COOKED__LFAIL("layer %u: color[%u] %g is not in [0, %g]", i, c,
                                 (double)l->color[c], (double)DE_COOKED_LAYER_COLOR_MAX);
        if (!de_cooked__in(l->color[3], 0.0f, 1.0f))
            DE_COOKED__LFAIL("layer %u: color alpha %g is not in [0, 1]", i, (double)l->color[3]);
        const struct {
            const char *name;
            f32 v;
        } unit[] = {{"roughness", l->roughness},   {"metallic", l->metallic},
                    {"specular", l->specular},     {"coat", l->coat},
                    {"coat_roughness", l->coat_roughness}, {"opacity", l->opacity},
                    {"iridescence", l->iridescence}};
        for (u32 k = 0; k < sizeof unit / sizeof unit[0]; ++k)
            if (!de_cooked__in(unit[k].v, 0.0f, 1.0f))
                DE_COOKED__LFAIL("layer %u: %s %g is not in [0, 1]", i, unit[k].name,
                                 (double)unit[k].v);
        if (!de_cooked__in(l->iridescence_ior, 1.0f, 3.0f))
            DE_COOKED__LFAIL("layer %u: iridescence_ior %g is not in [1, 3]", i,
                             (double)l->iridescence_ior);
        if (!de_cooked__in(l->thickness_min, 0.0f, DE_COOKED_LAYER_THICKNESS_MAX) ||
            !de_cooked__in(l->thickness_max, l->thickness_min, DE_COOKED_LAYER_THICKNESS_MAX))
            DE_COOKED__LFAIL("layer %u: thickness %g..%g nm is not 0 <= min <= max <= %g", i,
                             (double)l->thickness_min, (double)l->thickness_max,
                             (double)DE_COOKED_LAYER_THICKNESS_MAX);
        if (!(l->pattern_scale > 0.0f) || !(l->pattern_scale <= DE_COOKED_LAYER_PATTERN_SCALE_MAX))
            DE_COOKED__LFAIL("layer %u: pattern_scale %g is not in (0, %g]", i,
                             (double)l->pattern_scale, (double)DE_COOKED_LAYER_PATTERN_SCALE_MAX);
        if (l->blend >= DE_COOKED_LAYER_BLEND_COUNT)
            DE_COOKED__LFAIL("layer %u: blend %u (0 mix, 1 multiply, 2 add, 3 screen)", i, l->blend);
    }
    return true;
#undef DE_COOKED__LFAIL
}

/** Writes section `d` (DE_COOKED_MATERIAL_LAYERED_SIZE bytes, little-endian) to `p`. */
static inline void de_cooked_material_layered_put(u8 *p, const de_cooked_material_layered *d) {
    de_cooked_put_u32(p, d->layer_count);
    de_cooked_put_f32(p + 4, d->tilt[0]);
    de_cooked_put_f32(p + 8, d->tilt[1]);
    de_cooked_put_f32(p + 12, d->view_weight);
    for (u32 i = 0; i < DE_COOKED_MATERIAL_MAX_LAYERS; ++i) {
        u8 *q = p + 16u + i * DE_COOKED_MATERIAL_LAYER_SIZE;
        if (i >= d->layer_count) {
            memset(q, 0, DE_COOKED_MATERIAL_LAYER_SIZE);
            continue;
        }
        f32 f[15];
        memcpy(f, &d->layers[i], sizeof f);
        for (u32 k = 0; k < 15u; ++k)
            de_cooked_put_f32(q + 4u * k, f[k]);
        de_cooked_put_u32(q + 60, d->layers[i].blend);
    }
}

/** Reads a section from `p` (unused records become default layers). */
static inline void de_cooked_material_layered_get(const u8 *p, de_cooked_material_layered *d) {
    *d = de_cooked_material_layered_default();
    d->layer_count = de_cooked_get_u32(p);
    d->tilt[0] = de_cooked_get_f32(p + 4);
    d->tilt[1] = de_cooked_get_f32(p + 8);
    d->view_weight = de_cooked_get_f32(p + 12);
    for (u32 i = 0; i < DE_COOKED_MATERIAL_MAX_LAYERS && i < d->layer_count; ++i) {
        const u8 *q = p + 16u + i * DE_COOKED_MATERIAL_LAYER_SIZE;
        f32 f[15];
        for (u32 k = 0; k < 15u; ++k)
            f[k] = de_cooked_get_f32(q + 4u * k);
        memcpy(&d->layers[i], f, sizeof f);
        d->layers[i].blend = de_cooked_get_u32(q + 60);
    }
}

/* ---- Channel keys (DENG-1251) -------------------------------------------------------------- */

/*
 * A texture slot's channel key: which channels of the texture the slot reads. Output channel i
 * (r, g, b, a) takes source channel (swizzle >> 2i) & 3. The cooked code is that swizzle XOR the
 * identity (0xE4, "rgba"), so code 0 is "the channels the slot always read" and a material
 * without a key cooks byte-identical. The GPU material block keeps the code in bits 22-29 of the
 * slot's texture word (DE__MATERIAL_TEXTURE_CHANNEL_SHIFT).
 *
 * Source spelling (`<slot>_channel` in a .mat.toml): one letter of "rgba" (that channel in every
 * output channel, e.g. "g" for an occlusion stored in green), or four (a swizzle, e.g. "bgra").
 */
#define DE_COOKED_CHANNELS_IDENTITY 0xE4u /**< the swizzle "rgba" */
#define DE_COOKED_CHANNELS_SHIFT    8u    /**< of the code in the texcoord word */
#define DE_COOKED_TEXCOORD_MASK     0xFFu

/** The code of channel key `key` ("r", "g", "b", "a" or four of them); false for anything else.
 * Pure. */
static inline bool de_cooked_material_channels_parse(const char *key, u32 *code) {
    if (key == NULL)
        return false;
    const size_t n = strlen(key);
    if (n != 1 && n != 4)
        return false;
    u32 swz = 0;
    for (u32 i = 0; i < 4; ++i) {
        const char c = key[n == 1 ? 0 : i];
        const char *at = c != 0 ? strchr("rgba", c) : NULL;
        if (at == NULL)
            return false;
        swz |= (u32)(at - "rgba") << (2u * i);
    }
    *code = swz ^ DE_COOKED_CHANNELS_IDENTITY;
    return true;
}

/** The key of `code` (< 256): four letters, or one when every channel is the same. `out` holds 5
 * bytes. Pure. */
static inline void de_cooked_material_channels_name(u32 code, char out[5]) {
    const u32 swz = (code & 0xFFu) ^ DE_COOKED_CHANNELS_IDENTITY;
    for (u32 i = 0; i < 4; ++i)
        out[i] = "rgba"[(swz >> (2u * i)) & 3u];
    out[4] = 0;
    if (out[0] == out[1] && out[0] == out[2] && out[0] == out[3])
        out[1] = 0;
}

/** One texture reference of a material. */
typedef struct de_cooked_material_tex {
    u32 slot;     /**< de_cooked_tex_slot */
    u32 texcoord; /**< 0 or 1 */
    u64 asset_id;
    u32 channels; /**< the channel code (DENG-1251), 0 = the slot's own channels */
} de_cooked_material_tex;

/** A checked, decoded DMAT blob. */
typedef struct de_cooked_material_view {
    u32 version; /**< 1 to 3 */
    u32 flags;
    u32 alpha_mode;
    u32 model_hash; /**< header word 28: 0, or de_cooked_material_model_hash of the model name */
    de_cooked_material_params params;
    u32 texture_count;
    de_cooked_material_tex textures[DE_COOKED_TEX_COUNT];
    u64 model_asset; /**< the trailer: the asset that registers the model, or 0 (DENG-774) */
    /** The layer section when flags has DE_COOKED_MAT_LAYERED (version 3), else the default. */
    de_cooked_material_layered layered;
} de_cooked_material_view;

/**
 * Checks and decodes a DMAT blob: magic, version, sizes, alpha mode, texture slots (known,
 * sorted, unique), texcoord sets and channel codes, IDs, the layer section
 * (de_cooked_material_layered_check). Allocation-free. False on any error, with a short reason in
 * `*why` (nullable).
 */
static inline bool de_cooked_material_parse(const void *data, u64 size,
                                            de_cooked_material_view *out, const char **why) {
    const char *w = NULL;
    const u8 *p = (const u8 *)data;
    memset(out, 0, sizeof *out);
    if (p == NULL || size < DE_COOKED_MATERIAL_HEADER_SIZE) {
        w = "shorter than the header";
        goto fail;
    }
    if (memcmp(p, DE_COOKED_MATERIAL_MAGIC, 4) != 0) {
        w = "not a cooked material (magic)";
        goto fail;
    }
    out->version = de_cooked_get_u32(p + 4);
    if (out->version < 1u || out->version > DE_COOKED_MATERIAL_VERSION_MAX) {
        w = "unsupported format version";
        goto fail;
    }
    const u32 nfloats =
        out->version == 1u ? DE_COOKED_MATERIAL_PARAM_FLOATS_V1 : DE_COOKED_MATERIAL_PARAM_FLOATS;
    out->model_hash = out->version == 1u ? 0u : de_cooked_get_u32(p + 28);
    out->flags = de_cooked_get_u32(p + 8);
    out->alpha_mode = de_cooked_get_u32(p + 12);
    u32 psize = de_cooked_get_u32(p + 16);
    out->texture_count = de_cooked_get_u32(p + 20);
    u32 total = de_cooked_get_u32(p + 24);
    if ((out->flags & DE_COOKED_MAT_LAYERED) != 0u && out->version < 3u) {
        w = "layers in a version 1 or 2 material";
        goto fail;
    }
    const u64 layers_at = (u64)DE_COOKED_MATERIAL_HEADER_SIZE + psize +
                          (u64)out->texture_count * DE_COOKED_MATERIAL_TEX_SIZE;
    const u64 base = layers_at + ((out->flags & DE_COOKED_MAT_LAYERED) != 0u
                                      ? (u64)DE_COOKED_MATERIAL_LAYERED_SIZE
                                      : 0u);
    const bool trailer = out->version != 1u && (u64)total == base + DE_COOKED_MATERIAL_TRAILER_SIZE;
    if (out->alpha_mode > DE_COOKED_ALPHA_BLEND || psize != nfloats * 4u ||
        out->texture_count > DE_COOKED_TEX_COUNT || ((u64)total != base && !trailer) ||
        (u64)total != size) {
        w = "bad sizes or alpha mode";
        goto fail;
    }
    out->layered = de_cooked_material_layered_default();
    if ((out->flags & DE_COOKED_MAT_LAYERED) != 0u) {
        de_cooked_material_layered_get(p + layers_at, &out->layered);
        if (!de_cooked_material_layered_check(&out->layered, NULL, 0)) {
            w = "bad layer section";
            goto fail;
        }
    }
    if (trailer) {
        out->model_asset = de_cooked_get_u64(p + base);
        if (out->model_asset == 0) {
            w = "bad model asset record";
            goto fail;
        }
    }
    out->params = de_cooked_material_params_default(); /* version 1: the v2 fields' defaults */
    f32 f[DE_COOKED_MATERIAL_PARAM_FLOATS];
    memcpy(f, &out->params, sizeof f);
    for (u32 i = 0; i < nfloats; ++i)
        f[i] = de_cooked_get_f32(p + DE_COOKED_MATERIAL_HEADER_SIZE + 4u * i);
    memcpy(&out->params, f, sizeof f);
    const u8 *t = p + DE_COOKED_MATERIAL_HEADER_SIZE + psize;
    for (u32 i = 0; i < out->texture_count; ++i, t += DE_COOKED_MATERIAL_TEX_SIZE) {
        de_cooked_material_tex *x = &out->textures[i];
        x->slot = de_cooked_get_u32(t);
        const u32 word = de_cooked_get_u32(t + 4);
        x->texcoord = word & DE_COOKED_TEXCOORD_MASK;
        x->channels = (word >> DE_COOKED_CHANNELS_SHIFT) & 0xFFu;
        x->asset_id = de_cooked_get_u64(t + 8);
        if (x->slot >= DE_COOKED_TEX_COUNT || (i > 0 && x->slot <= out->textures[i - 1].slot) ||
            x->texcoord > 1u || (word >> 16) != 0u || (out->version == 1u && x->channels != 0u) ||
            x->asset_id == 0) {
            w = "bad texture record";
            goto fail;
        }
    }
    return true;
fail:
    memset(out, 0, sizeof *out);
    if (why != NULL)
        *why = w;
    return false;
}

/** The texture of `slot` in a decoded material, or NULL. */
static inline const de_cooked_material_tex *
de_cooked_material_texture(const de_cooked_material_view *v, u32 slot) {
    for (u32 i = 0; i < v->texture_count; ++i)
        if (v->textures[i].slot == slot)
            return &v->textures[i];
    return NULL;
}

DE_EXTERN_C_END

#endif /* DE_RENDER_FORMATS_COOKED_MATERIAL_H */
