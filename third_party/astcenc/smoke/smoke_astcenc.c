/* Smoke test for de_tp_astcenc: the codec links, and a smooth 8x8 image survives ASTC 4x4 with a
 * small error. Quality on real images is tested by the texture importer
 * (tests/unit/import/test_texture_astc.c, import.texture_astc.*). */
#include <stdint.h>

#include "de_test.h"

int de_smoke_astcenc_roundtrip(const uint8_t *rgba);

TEST(de_tp_smoke_astcenc, roundtrip_4x4) {
    uint8_t rgba[8 * 8 * 4];
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            uint8_t *p = rgba + (y * 8 + x) * 4;
            p[0] = (uint8_t)(x * 36);
            p[1] = (uint8_t)(y * 36);
            p[2] = 64;
            p[3] = 255;
        }
    EXPECT_LE(de_smoke_astcenc_roundtrip(rgba), 8);
}
