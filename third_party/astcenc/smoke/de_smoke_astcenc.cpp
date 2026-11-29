// C++ half of the de_tp_astcenc smoke test (DENG-895): includes <astcenc.h> with the engine's
// strict flags, compresses an 8x8 RGBA8 image to 4x4 blocks (LDR, medium preset, one thread),
// decompresses it again, and returns the largest channel error (1000 when a call fails).
#include <astcenc.h>

#include <cstdint>
#include <cstdlib>

extern "C" int de_smoke_astcenc_roundtrip(const std::uint8_t *rgba);

extern "C" int de_smoke_astcenc_roundtrip(const std::uint8_t *rgba) {
    astcenc_config cfg;
    if (astcenc_config_init(ASTCENC_PRF_LDR, 4, 4, 1, ASTCENC_PRE_MEDIUM, 0, &cfg) !=
        ASTCENC_SUCCESS)
        return 1000;
    astcenc_context *ctx = nullptr;
    if (astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS)
        return 1000;
    const astcenc_swizzle swz = {ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    void *in_slice[1] = {const_cast<std::uint8_t *>(rgba)};
    astcenc_image in = {8, 8, 1, ASTCENC_TYPE_U8, in_slice};
    std::uint8_t blocks[4 * 16];
    std::uint8_t out[8 * 8 * 4] = {};
    void *out_slice[1] = {out};
    astcenc_image dec = {8, 8, 1, ASTCENC_TYPE_U8, out_slice};
    int worst = 1000;
    if (astcenc_compress_image(ctx, &in, &swz, blocks, sizeof blocks, 0) == ASTCENC_SUCCESS &&
        astcenc_decompress_image(ctx, blocks, sizeof blocks, &dec, &swz, 0) == ASTCENC_SUCCESS) {
        worst = 0;
        for (int i = 0; i < 8 * 8 * 4; ++i) {
            int d = std::abs(int(rgba[i]) - int(out[i]));
            worst = d > worst ? d : worst;
        }
    }
    astcenc_context_free(ctx);
    return worst;
}
