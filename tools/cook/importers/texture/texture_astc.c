/*
 * texture_astc.c: the ASTC rules and encode stage of the texture importer for iOS cooks
 * (DENG-895; texture_astc.h). The encode stage gathers each block (edge texels repeated where the
 * mip ends inside a block) as RGBA8 (sRGB or UNORM bytes, with the rounding of texture_bc.c), lays
 * a strip of blocks out as one row of an image, and hands it to astc-encoder
 * (texture_astc_enc.cpp).
 *
 * Threads: the blocks split into at most DE_TEX_ASTC_CHUNKS chunks, which run through
 * de_task_parallel_for when a task system is given. A chunk reads only its own blocks, writes
 * only its own bytes, and has its own encoder; astc-encoder encodes each block from its texels
 * alone (an invariant build), so the output is the same for every worker count and chunk split.
 *
 * Built with the deterministic float flags (no FMA contraction; tools/cook/CMakeLists.txt).
 */
#include "texture_astc.h"

#include <dengine/de_base.h>
#include <dengine/de_memory.h>
#include <dengine/de_task.h>

#include <string.h>

/* ---- Rules ----------------------------------------------------------------------------------- */

bool de_tex_astc_block_parse(const char *s, u32 *out) {
    if (s == NULL)
        return false;
    if (strcmp(s, "4x4") == 0)
        *out = 4u;
    else if (strcmp(s, "6x6") == 0)
        *out = 6u;
    else if (strcmp(s, "8x8") == 0)
        *out = 8u;
    else
        return false;
    return true;
}

bool de_tex_astc_is_astc(de_gpu_format format) {
    switch (format) {
    case DE_FMT_ASTC_4X4_UNORM:
    case DE_FMT_ASTC_4X4_SRGB:
    case DE_FMT_ASTC_6X6_UNORM:
    case DE_FMT_ASTC_6X6_SRGB:
    case DE_FMT_ASTC_8X8_UNORM:
    case DE_FMT_ASTC_8X8_SRGB:
        return true;
    default:
        return false;
    }
}

de_gpu_format de_tex_astc_format(u32 block, bool srgb) {
    switch (block) {
    case 4u:
        return srgb ? DE_FMT_ASTC_4X4_SRGB : DE_FMT_ASTC_4X4_UNORM;
    case 6u:
        return srgb ? DE_FMT_ASTC_6X6_SRGB : DE_FMT_ASTC_6X6_UNORM;
    case 8u:
        return srgb ? DE_FMT_ASTC_8X8_SRGB : DE_FMT_ASTC_8X8_UNORM;
    default:
        return DE_FMT_UNKNOWN;
    }
}

de_tex_format_choice de_tex_astc_remap(de_tex_format_choice c, u32 block) {
    switch (c.format) {
    case DE_FMT_BC1_SRGB:
    case DE_FMT_BC3_SRGB:
    case DE_FMT_BC7_SRGB:
        c.format = de_tex_astc_format(block, true);
        break;
    case DE_FMT_BC4_UNORM:
    case DE_FMT_BC5_UNORM:
    case DE_FMT_BC7_UNORM:
        c.format = de_tex_astc_format(block, false);
        break;
    case DE_FMT_BC6H_UFLOAT:
        c.format = DE_FMT_RGBA16_FLOAT;
        break;
    default:
        break;
    }
    return c;
}

u32 de_tex_astc_channels(de_tex_compression c) {
    switch (c) {
    case DE_TEX_COMPRESSION_BC4:
        return 1u;
    case DE_TEX_COMPRESSION_BC5:
        return 2u;
    case DE_TEX_COMPRESSION_BC1:
        return 3u;
    default:
        return 4u;
    }
}

/* ---- Encode ---------------------------------------------------------------------------------- */

typedef struct astc_job {
    const f32 *rgba;
    u32 width, height;
    u32 block;
    u32 blocks_x;
    u32 count;  /**< blocks in the subresource */
    u32 chunks; /**< chunk c holds blocks [c * count / chunks, (c + 1) * count / chunks) */
    u8 *dst;
    u32 row_pitch;
    bool srgb;
    de_tex_astc_params params;
    f32 srgb_point[255]; /**< sRGB^-1((k + 0.5) / 255): the byte decision points */
    u8 *scratch;         /**< per chunk: strip texels, then strip blocks */
    u64 scratch_bytes;   /**< per chunk */
    u8 *failed;          /**< one flag per chunk */
} astc_job;

static u8 unorm8(f32 v) {
    if (!(v > 0.0f))
        return 0;
    if (v >= 1.0f)
        return 255;
    return (u8)(v * 255.0f + 0.5f);
}

/* Linear to an sRGB byte: the number of decision points at or below the value (texture_bc.c). */
static u8 srgb8(const f32 *point, f32 v) {
    u32 lo = 0, hi = 255;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2u;
        if (v >= point[mid])
            lo = mid + 1u;
        else
            hi = mid;
    }
    return (u8)lo;
}

/* The texels of block b into slot i of a strip of n blocks (one image row of blocks). */
static void gather(const astc_job *j, u32 b, u32 i, u32 n, u8 *strip) {
    u32 N = j->block;
    u32 bx = b % j->blocks_x, by = b / j->blocks_x;
    u32 channels = j->params.channels;
    for (u32 ty = 0; ty < N; ++ty) {
        u32 y = by * N + ty;
        y = y < j->height ? y : j->height - 1u;
        u8 *row = strip + ((u64)ty * n * N + (u64)i * N) * 4u;
        for (u32 tx = 0; tx < N; ++tx) {
            u32 x = bx * N + tx;
            x = x < j->width ? x : j->width - 1u;
            const f32 *s = j->rgba + ((u64)y * j->width + x) * 4u;
            u8 *d = row + tx * 4u;
            for (u32 c = 0; c < 3u; ++c)
                d[c] = j->srgb ? srgb8(j->srgb_point, s[c]) : unorm8(s[c]);
            d[3] = unorm8(s[3]);
            if (channels == 1u) {
                d[1] = d[0];
                d[2] = d[0];
                d[3] = 255;
            } else if (channels == 2u) {
                d[2] = 0;
                d[3] = 255;
            } else if (channels == 3u) {
                d[3] = 255;
            }
        }
    }
}

static void encode_chunk(u32 begin, u32 end, void *user) {
    astc_job *j = (astc_job *)user;
    for (u32 c = begin; c < end; ++c) {
        u32 first = (u32)((u64)c * j->count / j->chunks);
        u32 last = (u32)((u64)(c + 1u) * j->count / j->chunks);
        u8 *texels = j->scratch + (u64)c * j->scratch_bytes;
        u8 *blocks = texels + (u64)DE_TEX_ASTC_STRIP * j->block * j->block * 4u;
        de_tex_astc_ctx *ctx = de_tex_astc_shim_create(&j->params);
        if (ctx == NULL) {
            j->failed[c] = 1;
            continue;
        }
        for (u32 b = first; b < last; b += DE_TEX_ASTC_STRIP) {
            u32 n = last - b < DE_TEX_ASTC_STRIP ? last - b : DE_TEX_ASTC_STRIP;
            for (u32 i = 0; i < n; ++i)
                gather(j, b + i, i, n, texels);
            if (!de_tex_astc_shim_compress(ctx, texels, n, blocks)) {
                j->failed[c] = 1;
                break;
            }
            for (u32 i = 0; i < n; ++i) {
                u32 bx = (b + i) % j->blocks_x, by = (b + i) / j->blocks_x;
                memcpy(j->dst + (u64)by * j->row_pitch + (u64)bx * 16u, blocks + i * 16u, 16u);
            }
        }
        de_tex_astc_shim_destroy(ctx);
    }
}

de_result de_tex_astc_encode(const de_allocator *a, de_gpu_format format, const f32 *rgba,
                             u32 width, u32 height, u8 *dst, u32 row_pitch,
                             const de_tex_encode_opts *opts) {
    de_cooked_texture_block blk;
    if (!de_tex_astc_is_astc(format) || !de_cooked_texture_format_block(format, &blk))
        return DE_FAIL(DE_ERR_UNSUPPORTED, "texture: %u is not an ASTC format", (u32)format);
    if (width == 0 || height == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "texture: empty subresource");
    de_tex_encode_opts none;
    memset(&none, 0, sizeof none);
    if (opts == NULL)
        opts = &none;
    astc_job *j = (astc_job *)DE_ALLOC(a, sizeof *j, DE_ALIGNOF(astc_job), DE_MEM_ASSET);
    if (j == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "texture: out of memory");
    memset(j, 0, sizeof *j);
    j->rgba = rgba;
    j->width = width;
    j->height = height;
    j->block = blk.width;
    j->blocks_x = (width + blk.width - 1u) / blk.width;
    j->count = j->blocks_x * ((height + blk.height - 1u) / blk.height);
    u32 strips = (j->count + DE_TEX_ASTC_STRIP - 1u) / DE_TEX_ASTC_STRIP;
    j->chunks = strips < DE_TEX_ASTC_CHUNKS ? strips : DE_TEX_ASTC_CHUNKS;
    j->dst = dst;
    j->row_pitch = row_pitch;
    j->srgb = de_cooked_texture_format_is_srgb(format);
    j->params.block = blk.width;
    j->params.srgb = j->srgb;
    j->params.channels = opts->channels >= 1u && opts->channels <= 4u ? opts->channels : 4u;
    j->params.quality = opts->quality;
    if (j->srgb)
        for (u32 k = 0; k < 255u; ++k)
            j->srgb_point[k] = de_tex_srgb_to_linear(((f32)k + 0.5f) / 255.0f);
    j->scratch_bytes = (u64)DE_TEX_ASTC_STRIP * (blk.width * blk.height * 4u + 16u);
    u64 scratch = j->scratch_bytes * j->chunks;
    j->scratch = (u8 *)DE_ALLOC(a, (size_t)scratch, 16, DE_MEM_ASSET);
    j->failed = (u8 *)DE_ALLOC(a, j->chunks, 1, DE_MEM_ASSET);
    if (j->scratch == NULL || j->failed == NULL) {
        if (j->scratch != NULL)
            DE_FREE(a, j->scratch, (size_t)scratch);
        if (j->failed != NULL)
            DE_FREE(a, j->failed, j->chunks);
        DE_FREE(a, j, sizeof *j);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "texture: out of memory");
    }
    memset(j->scratch, 0, (size_t)scratch);
    memset(j->failed, 0, j->chunks);
    if (opts->tasks != NULL && j->chunks > 1u)
        de_task_parallel_for(opts->tasks, j->chunks, 1u, encode_chunk, j);
    else
        encode_chunk(0, j->chunks, j);
    bool failed = false;
    for (u32 c = 0; c < j->chunks; ++c)
        failed = failed || j->failed[c] != 0;
    DE_FREE(a, j->scratch, (size_t)scratch);
    DE_FREE(a, j->failed, j->chunks);
    DE_FREE(a, j, sizeof *j);
    if (failed)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "texture: the ASTC encoder failed");
    return DE_OK;
}
