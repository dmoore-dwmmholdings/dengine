/*
 * layered_material.h: the engine's "layered" material model (DENG-935), C side. Internal to
 * de_render; include as "render/materials/layered_material.h".
 *
 * The public API (de_render.h: de_layered_material, de_material_set_layered, ...) keeps a
 * material's layer stack on its record (render/loaders/render_assets.h: `layered`, `layers`);
 * de__material_pack (material_instances.c) calls de__layered_pack for a record whose model is the
 * registered "layered" one, which writes the layers into the 256-byte block over the Standard
 * rows the model does not use and sets DE__MATERIAL_FLAG_LAYERED. The Slang side, and the block
 * layout, are in shaders/materials/layered/layered.slang; every other reader of the block sees
 * its Standard view (de_material_standard_view, shaders/materials/material_params.slang).
 *
 * Block words (rows specular .. iridescence, 6 per layer, each DE__LAYERED_WORD_TAG | 23 bits so
 * each is a normal float the GPU copies bit-exact):
 *   w0 f16 r (no sign) | unorm8 alpha << 15     w3 unorm8 metallic | specular << 8 | blend << 16
 *   w1 f16 g | unorm8 opacity << 15              w4 unorm8 coat | coat roughness << 8
 *   w2 f16 b | unorm8 roughness << 15            w5 unorm8 iridescence | (ior - 1) / 2 << 8
 * Row subsurface: tilt x, tilt y, view weight, layer count (floats). Texture words 14, 15: the
 * pattern scales (f16, layers 0 | 1 << 16, 2 | 3 << 16); 16 + i: layer i's thickness (f16 min |
 * max << 16). Texture slots 5 (mask), 6 + i (colour), 10 + i (pattern) are the record's.
 */
#ifndef DE_RENDER_LAYERED_MATERIAL_H
#define DE_RENDER_LAYERED_MATERIAL_H

#include <dengine/de_base.h>
#include <dengine/de_render.h>

#include "render/formats/de_cooked_material.h"
#include "render/materials/material_params.h"

DE_EXTERN_C_BEGIN

/** The name of the model, and the engine shader of its resolve kernel. */
#define DE__LAYERED_MODEL_NAME  "layered"
#define DE__LAYERED_SHADER_NAME "material_layered"
#define DE__LAYERED_WORD_TAG    0x40000000u
#define DE__LAYERED_WORDS_PER_LAYER 6u
#define DE__LAYERED_PATTERN_SCALE_WORD 14u
#define DE__LAYERED_THICKNESS_WORD     16u

DE_STATIC_ASSERT(DE_LAYERED_MAX_LAYERS == DE_COOKED_MATERIAL_MAX_LAYERS,
                 "public and cooked layer limits agree");
DE_STATIC_ASSERT(DE__LAYERED_THICKNESS_WORD + DE_LAYERED_MAX_LAYERS <= 20u,
                 "the thickness words fit in the texture words");

/** f32 to IEEE half, round to nearest even; overflow and infinity saturate to +-65504, NaN to
 * 0 (never an infinity or NaN half). Pure. */
u16 de__layered_f16(f32 f);
/** IEEE half to f32. Pure. */
f32 de__layered_f16_to_f32(u16 h);
/** Round(saturate(v) x 255) (NaN 0). Pure. */
u32 de__layered_unorm8(f32 v);

/** The public stack as the cooked section (the same fields; textures excluded). Pure. */
void de__layered_to_cooked(const de_layered_material *m, de_cooked_material_layered *out);
/** The cooked section as the public stack (textures invalid). Pure. */
void de__layered_from_cooked(const de_cooked_material_layered *c, de_layered_material *out);

/**
 * Writes `m` (valid) into block `o`, which de__material_pack has filled as Standard: rows
 * specular .. subsurface, texture words 14 .. 19 and DE__MATERIAL_FLAG_LAYERED; features become
 * the routing bits alone (double sided, alpha mask, forward for blend). Texture slots 5 .. 13
 * are left as packed from the record. Pure.
 */
void de__layered_pack(const de_layered_material *m, de__material_params *o);

/** Decodes layer `i` of a block packed by de__layered_pack (what the shader reads; tests). */
void de__layered_unpack_layer(const de__material_params *o, u32 i, de_material_layer *out);

DE_EXTERN_C_END

#endif
