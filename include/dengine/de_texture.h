/* de_texture.h — cooked textures (DTEX) for code that uploads with de_gpu directly (DENG-901).
 * SPEC.md §11.6, §12.1.
 *
 * A cooked `texture` asset is a DTEX blob in upload-ready layout: a header, a subresource table,
 * and every mip of every layer at a DE_TEXTURE_SUBRESOURCE_ALIGN offset with a
 * DE_TEXTURE_ROW_ALIGN row pitch, so each subresource can go to de_gpu_cmd_copy_buffer_to_texture
 * as it is. The renderer's own `texture` asset type reads it internally. This header lets code
 * that has no renderer (a game that registers its own `texture` asset type, a tool) read the
 * blob it gets from de_asset_load_ctx_data:
 *
 *     de_texture_info t;
 *     DE_TRY(de_texture_parse(data, size, &t));
 *     de_gpu_texture_desc td;
 *     de_texture_gpu_desc(&t, DE_USAGE_SAMPLED | DE_USAGE_COPY_DST, "my texture", &td);
 *     de_gpu_texture tex = de_gpu_texture_create(gpu, &td);
 *     ... an upload buffer of de_texture_upload_size(&t) bytes ...
 *     for (u32 layer = 0; layer < t.layer_count; ++layer)
 *         for (u32 mip = 0; mip < t.mip_count; ++mip) {
 *             de_texture_subresource sr;
 *             DE_TRY(de_texture_subresource_get(&t, layer, mip, &sr));
 *             ... copy sr.size bytes from sr.data, then de_gpu_cmd_copy_buffer_to_texture(c, tex,
 *                 mip, layer, buffer, offset, sr.row_pitch) ...
 *         }
 *
 * The functions only read the blob: they do not copy it, allocate or touch a GPU device. A
 * de_texture_info points into the blob and is valid while the blob is (for an asset, during the
 * load callback). Any thread. Not available without a renderer module (DE_HEADLESS): the
 * functions are not linked there.
 */
#ifndef DE_TEXTURE_H
#define DE_TEXTURE_H
#include "de_base.h"
#include "de_gpu.h"
DE_EXTERN_C_BEGIN

/** Every subresource row pitch is a multiple of this (bytes). */
#define DE_TEXTURE_ROW_ALIGN 256u
/** Every subresource starts at a multiple of this from the start of the blob (bytes). */
#define DE_TEXTURE_SUBRESOURCE_ALIGN 512u

/** de_texture_info.flags. */
enum {
    DE_TEXTURE_FLAG_SRGB = 1u << 0,      /**< the format is an sRGB format */
    DE_TEXTURE_FLAG_CUBE = 1u << 1,      /**< a cube map (dim DE_TEX_CUBE) */
    DE_TEXTURE_FLAG_PIXEL_ART = 1u << 2, /**< sample with nearest filtering */
    DE_TEXTURE_FLAG_HAS_ALPHA = 1u << 3  /**< some texel of mip 0 has alpha below 1 */
};

/** What the texture holds (the importer's `usage` setting). */
typedef enum de_texture_usage {
    DE_TEXTURE_USAGE_COLOR = 0,
    DE_TEXTURE_USAGE_NORMAL = 1,     /**< tangent-space normal map, xyz in rgb */
    DE_TEXTURE_USAGE_MASK = 2,       /**< linear data (roughness, occlusion, masks) */
    DE_TEXTURE_USAGE_ENVIRONMENT = 3 /**< HDR environment cube; the renderer's IBL data follows */
} de_texture_usage;

/** A cooked texture that de_texture_parse accepted. Points into the blob. */
typedef struct de_texture_info {
    de_gpu_texture_dim dim; /**< DE_TEX_2D, DE_TEX_2D_ARRAY or DE_TEX_CUBE */
    de_gpu_format format;
    u32 width, height;
    u32 layer_count; /**< array layers; 6 per cube for DE_TEX_CUBE; 1 for 2D */
    u32 mip_count;   /**< 1 .. the full chain */
    u32 flags;       /**< DE_TEXTURE_FLAG_* */
    de_texture_usage usage;
    u32 max_aniso;   /**< sampler override (DENG-1266): 0 = inherit the renderer's, else 1..16 */
    f32 mip_bias;    /**< sampler mip LOD bias (DENG-1266): -2..2, 0 = none */
    u32 block_width, block_height; /**< texels per block: 1 x 1 unless block-compressed */
    u32 block_bytes;               /**< bytes per block (or per texel) */
    u64 size;                      /**< the blob size in bytes */
    const void *data;              /**< the blob */
} de_texture_info;

/** One mip of one layer. `data` points into the blob. */
typedef struct de_texture_subresource {
    const void *data;
    u64 offset;    /**< of `data` from the start of the blob; a multiple of 512 */
    u64 size;      /**< row_pitch x row_count bytes */
    u32 row_pitch; /**< a multiple of DE_TEXTURE_ROW_ALIGN */
    u32 row_count; /**< pixel rows, or block rows for block-compressed formats */
    u32 width, height; /**< texels */
} de_texture_subresource;

/**
 * Checks the DTEX blob `data` (`size` bytes) and describes it in `out`: the magic, the format
 * version, the dimension, format, sizes and flags, and that every subresource lies inside the
 * blob, in order, aligned and big enough. On failure `out` is zeroed.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (`data` or `out` NULL); DE_ERR_PARSE (not a valid
 *         cooked texture: de_error_last() says why).
 */
DE_API de_result de_texture_parse(const void *data, u64 size, de_texture_info *out);

/**
 * Mip `mip` of layer `layer` (a cube face counts as a layer) of a parsed texture.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (a NULL argument, `layer` or `mip` out of range).
 */
DE_API de_result de_texture_subresource_get(const de_texture_info *t, u32 layer, u32 mip,
                                            de_texture_subresource *out);

/**
 * The bytes an upload buffer needs to hold every subresource of `t`, each at the next multiple
 * of DE_TEXTURE_SUBRESOURCE_ALIGN, in layer-major then mip order (the order of the blob). 0 when
 * `t` is NULL.
 */
DE_API u64 de_texture_upload_size(const de_texture_info *t);

/**
 * Fills `out` for de_gpu_texture_create: the dimension, format, size, layers and mips of `t`,
 * with `usage` (DE_USAGE_*; usually SAMPLED | COPY_DST) and `name` (not copied here). Does
 * nothing when `t` or `out` is NULL.
 */
DE_API void de_texture_gpu_desc(const de_texture_info *t, u32 usage, const char *name,
                                de_gpu_texture_desc *out);

/**
 * Fills `out` for de_gpu_sampler_create with the texture's sampler settings (DENG-1266): linear
 * filters (nearest for DE_TEXTURE_FLAG_PIXEL_ART), wrap, `mip_bias` clamped to +-2, and
 * `max_aniso` = the texture's override clamped to `renderer_max_aniso`, or `renderer_max_aniso`
 * when the texture has none (0). `renderer_max_aniso` is clamped to 1..16 (NaN: 1); the device
 * limit is applied by the backend. Does nothing when `t` or `out` is NULL.
 */
DE_API void de_texture_sampler_desc(const de_texture_info *t, f32 renderer_max_aniso,
                                    de_gpu_sampler_desc *out);

DE_EXTERN_C_END
#endif /* DE_TEXTURE_H */
