/*
 * texture_astc.h: ASTC compression of the texture importer for iOS cooks (DENG-895). The format
 * rules map the BC choice of texture_bc_rules.c to ASTC (de_tex_astc_remap); texture_astc.c
 * encodes subresources, with Arm's astc-encoder behind texture_astc_enc.cpp. Private to
 * tools/cook/importers/texture/ and its tests.
 *
 * Why ASTC on iOS: every Apple GPU since the A8 (MTLGPUFamilyApple2) samples ASTC LDR, and none
 * samples BC. That includes the iOS simulator on Apple silicon, whose Metal device is the Mac's
 * GPU (Apple7 and up). See the Trama page "Module: cook" and docs/building.md.
 */
#ifndef DE_TEXTURE_ASTC_H
#define DE_TEXTURE_ASTC_H

#include <dengine/de_base.h>
#include <dengine/de_gpu.h>
#include <dengine/de_memory.h>

#include "texture_bc.h"
#include "texture_internal.h"

DE_EXTERN_C_BEGIN

/** The default `astc_block` (texels a block edge): 4x4, 8 bits a texel, the quality of BC7. */
#define DE_TEX_ASTC_BLOCK_DEFAULT 4u

/** Parses an `astc_block` value ("4x4", "6x6", "8x8") into the edge (4, 6, 8). */
bool de_tex_astc_block_parse(const char *s, u32 *out);

/** True for the ASTC formats of de_gpu.h. */
bool de_tex_astc_is_astc(de_gpu_format format);
/** The ASTC format with `block` (4, 6, 8) texels an edge; DE_FMT_UNKNOWN for another size. */
de_gpu_format de_tex_astc_format(u32 block, bool srgb);

/**
 * The format choice for an iOS cook: the BC choice `c` mapped to ASTC with `block` texels an edge.
 *   BC1, BC3, BC7 sRGB      -> ASTC sRGB
 *   BC7 UNORM, BC4, BC5     -> ASTC UNORM (BC4 stores r in r, g and b; BC5 stores r and g)
 *   BC6H (float, environments) -> RGBA16F (ASTC HDR is not in every Apple GPU family)
 *   none                    -> unchanged
 * The compression and the notes stay as the BC rules gave them (a BC4 choice still reads "bc4").
 * Pure; any thread.
 */
de_tex_format_choice de_tex_astc_remap(de_tex_format_choice c, u32 block);

/** The channels an ASTC encode keeps for a BC compression (de_tex_encode_opts.channels): 1 for
 * BC4, 2 for BC5, 3 for BC1, else 4. */
u32 de_tex_astc_channels(de_tex_compression c);

/**
 * Encodes one subresource into ASTC blocks: `rgba` is width x height f32 RGBA (linear; the sRGB
 * formats encode sRGB bytes). Edges that do not fill a block repeat the last column and row.
 * `opts->channels` (de_tex_astc_channels) fixes the channels the format does not keep: 1 stores
 * (r, r, r, 1), 2 stores (r, g, 0, 1), 3 stores alpha 1. Row r of blocks goes to
 * `dst + r * row_pitch`. Blocks go to at most DE_TEX_ASTC_CHUNKS chunks, on `opts->tasks` when it
 * is not NULL; each chunk has its own encoder, and blocks do not depend on each other, so the
 * output is the same for any worker count. Scratch comes from `a`.
 * @return DE_OK; DE_ERR_UNSUPPORTED (not an ASTC format, or the encoder refused the settings);
 *         DE_ERR_OUT_OF_MEMORY.
 */
de_result de_tex_astc_encode(const de_allocator *a, de_gpu_format format, const f32 *rgba,
                             u32 width, u32 height, u8 *dst, u32 row_pitch,
                             const de_tex_encode_opts *opts);

/** Chunks of de_tex_astc_encode: each one sets up an encoder context (a few milliseconds). */
#define DE_TEX_ASTC_CHUNKS 8u
/** Blocks of one encoder call inside a chunk. */
#define DE_TEX_ASTC_STRIP 512u

/* ---- C++ encoder (texture_astc_enc.cpp) ------------------------------------------------------ */

typedef struct de_tex_astc_params {
    u32 block; /**< 4, 6 or 8 */
    bool srgb;
    u32 channels; /**< 1, 2, 3 or 4: the channels with weight in the error */
    de_tex_quality quality;
} de_tex_astc_params;

typedef struct de_tex_astc_ctx de_tex_astc_ctx;

/** An encoder for one chunk; NULL when astcenc refuses the settings or memory runs out. */
de_tex_astc_ctx *de_tex_astc_shim_create(const de_tex_astc_params *p);
/** Encodes `count` blocks from `strip`, one row of blocks: (count * block) x block RGBA8 texels.
 * `out` gets count blocks of 16 bytes, tight. */
bool de_tex_astc_shim_compress(de_tex_astc_ctx *c, const u8 *strip, u32 count, u8 *out);
void de_tex_astc_shim_destroy(de_tex_astc_ctx *c);
/** Decodes width x height texels of tight blocks to RGBA8 (8-bit decode; tests). */
bool de_tex_astc_shim_decompress(u32 block, bool srgb, const u8 *blocks, u32 width, u32 height,
                                 u8 *rgba);

DE_EXTERN_C_END

#endif
