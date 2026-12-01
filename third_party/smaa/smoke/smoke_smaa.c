/* Smoke test for de_tp_smaa: the SMAA lookup tables (vendor.toml: iryoku/smaa 71c806a) compile
 * under the engine's flags and have the sizes and layout that src/render/post/smaa.c uploads. */
#include <Textures/AreaTex.h>
#include <Textures/SearchTex.h>

#include "de_test.h"

TEST(de_tp_smoke_smaa, sizes) {
    EXPECT_EQ(AREATEX_WIDTH, 160);
    EXPECT_EQ(AREATEX_HEIGHT, 560);
    EXPECT_EQ(AREATEX_PITCH, 320);
    EXPECT_EQ(sizeof areaTexBytes, (size_t)AREATEX_SIZE);
    EXPECT_EQ(SEARCHTEX_WIDTH, 64);
    EXPECT_EQ(SEARCHTEX_HEIGHT, 16);
    EXPECT_EQ(sizeof searchTexBytes, (size_t)SEARCHTEX_SIZE);
}

TEST(de_tp_smoke_smaa, contents) {
    /* No area for a pixel with no crossing edges at distance 0: the first texel is zero. The
     * search texture holds only the values 0, 127 and 254 (0, 0.5 and 1 after the 255/127
     * scale in the blend-weight pass). */
    EXPECT_EQ(areaTexBytes[0], 0u);
    EXPECT_EQ(areaTexBytes[1], 0u);
    unsigned nonzero = 0;
    for (size_t i = 0; i < sizeof areaTexBytes; ++i)
        nonzero += areaTexBytes[i] != 0;
    EXPECT_GT(nonzero, 1000u);
    for (size_t i = 0; i < sizeof searchTexBytes; ++i) {
        const unsigned v = searchTexBytes[i];
        EXPECT_TRUE(v == 0u || v == 127u || v == 254u);
    }
}
