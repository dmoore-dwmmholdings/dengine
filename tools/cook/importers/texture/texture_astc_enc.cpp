// texture_astc_enc.cpp: the C++ ASTC encoder behind the texture importer's C interface (DENG-895;
// texture_astc.h). Wraps Arm's astc-encoder (de_tp_astcenc, an invariant build), LDR profiles
// only: ASTCENC_PRF_LDR_SRGB for the sRGB formats, ASTCENC_PRF_LDR for the UNORM formats.
//
// One encoder context per de_tex_astc_shim_create, with one thread: astcenc's own threading
// shares a context across threads compressing one image, and the importer threads by chunks of
// blocks instead (texture_astc.c). Each block's encoding depends only on its texels and the
// configuration, so any split of the blocks gives the same bytes.
#include "texture_astc.h"

#include <astcenc.h>

#include <cstddef>
#include <cstdint>
#include <new>

struct de_tex_astc_ctx {
    astcenc_context *ctx;
    unsigned block;
};

namespace {

float preset_of(de_tex_quality q) {
    switch (q) {
    case DE_TEX_QUALITY_FAST:
        return ASTCENC_PRE_FAST;
    case DE_TEX_QUALITY_HIGH:
        return ASTCENC_PRE_THOROUGH;
    case DE_TEX_QUALITY_NORMAL:
    default:
        return ASTCENC_PRE_MEDIUM;
    }
}

} // namespace

extern "C" de_tex_astc_ctx *de_tex_astc_shim_create(const de_tex_astc_params *p) {
    if (p == nullptr || (p->block != 4u && p->block != 6u && p->block != 8u))
        return nullptr;
    astcenc_config cfg;
    astcenc_profile profile = p->srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
    // The GPU decodes LDR ASTC to 8 bits a channel (Metal; Vulkan without
    // VK_EXT_astc_decode_mode), so the encoder measures its error against that decode.
    unsigned flags = ASTCENC_FLG_USE_DECODE_UNORM8;
    if (astcenc_config_init(profile, p->block, p->block, 1, preset_of(p->quality), flags, &cfg) !=
        ASTCENC_SUCCESS)
        return nullptr;
    // Channels the format keeps: the others hold constants (texture_astc.c fills them), and get
    // no weight in the error.
    switch (p->channels) {
    case 1u:
        cfg.cw_r_weight = 1.0f;
        cfg.cw_g_weight = 0.0f;
        cfg.cw_b_weight = 0.0f;
        cfg.cw_a_weight = 0.0f;
        break;
    case 2u:
        cfg.cw_r_weight = 1.0f;
        cfg.cw_g_weight = 1.0f;
        cfg.cw_b_weight = 0.0f;
        cfg.cw_a_weight = 0.0f;
        break;
    case 3u:
        cfg.cw_a_weight = 0.0f;
        break;
    default:
        break;
    }
    astcenc_context *ctx = nullptr;
    if (astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS)
        return nullptr;
    de_tex_astc_ctx *c = new (std::nothrow) de_tex_astc_ctx;
    if (c == nullptr) {
        astcenc_context_free(ctx);
        return nullptr;
    }
    c->ctx = ctx;
    c->block = p->block;
    return c;
}

extern "C" bool de_tex_astc_shim_compress(de_tex_astc_ctx *c, const uint8_t *strip, uint32_t count,
                                          uint8_t *out) {
    if (c == nullptr || strip == nullptr || out == nullptr || count == 0)
        return false;
    // The strip is one row of `count` blocks: (count * block) x block texels of RGBA8.
    void *slices[1] = {const_cast<uint8_t *>(strip)};
    astcenc_image img;
    img.dim_x = count * c->block;
    img.dim_y = c->block;
    img.dim_z = 1;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = slices;
    const astcenc_swizzle swz = {ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    astcenc_error e =
        astcenc_compress_image(c->ctx, &img, &swz, out, std::size_t(count) * 16u, 0);
    astcenc_compress_reset(c->ctx);
    return e == ASTCENC_SUCCESS;
}

extern "C" void de_tex_astc_shim_destroy(de_tex_astc_ctx *c) {
    if (c == nullptr)
        return;
    astcenc_context_free(c->ctx);
    delete c;
}

extern "C" bool de_tex_astc_shim_decompress(uint32_t block, bool srgb, const uint8_t *blocks,
                                            uint32_t width, uint32_t height, uint8_t *rgba) {
    if (blocks == nullptr || rgba == nullptr || width == 0 || height == 0)
        return false;
    astcenc_config cfg;
    astcenc_profile profile = srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
    if (astcenc_config_init(profile, block, block, 1, ASTCENC_PRE_FASTEST,
                            ASTCENC_FLG_DECOMPRESS_ONLY | ASTCENC_FLG_USE_DECODE_UNORM8,
                            &cfg) != ASTCENC_SUCCESS)
        return false;
    astcenc_context *ctx = nullptr;
    if (astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS)
        return false;
    void *slices[1] = {rgba};
    astcenc_image img;
    img.dim_x = width;
    img.dim_y = height;
    img.dim_z = 1;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = slices;
    const astcenc_swizzle swz = {ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    std::size_t bx = (width + block - 1u) / block, by = (height + block - 1u) / block;
    astcenc_error e = astcenc_decompress_image(ctx, blocks, bx * by * 16u, &img, &swz, 0);
    astcenc_context_free(ctx);
    return e == ASTCENC_SUCCESS;
}
