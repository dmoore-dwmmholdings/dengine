/*
 * fuzz_image_decode.c: fuzz target fuzz_image_decode (DENG-936, PFL-R87.AC2).
 *
 * Untrusted PNG and JPEG bytes through the runtime decoder: de_image_probe, de_image_decode
 * (with a max_size picked from a hash of the input, so the resize path runs too), and the mip
 * chain writer that de_image_texture_create uses, all without a GPU. Tighter limits than the
 * defaults keep each run fast. A rejected input must leave the output empty.
 *
 * The EXIF orientation parser reads the same bytes (seeds: corpus/tiny_exif*.jpg, exif_bad_tag.jpg).
 *
 * Seed corpus: corpus/ (the importer's PNG and JPEG seeds plus the unit-test fixtures);
 * dictionary: tests/fuzz/import/dict/image.dict.
 */
#include "de_fuzz.h"

#include "image/image_internal.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const de_image_limits lim = {
        .max_input_bytes = 8u << 20, .max_dimension = 4096u, .max_decoded_bytes = 64u << 20};
    u32 h = 2166136261u;
    for (size_t i = 0; i < size && i < 64u; ++i)
        h = (h ^ data[i]) * 16777619u;
    static const u32 sizes[4] = {0u, 1u, 7u, 64u};

    de_image_info info;
    de_result pr = de_image_probe(data, size, &lim, &info);

    de_image img;
    de_image_decode_desc d = {.limits = lim, .max_size = sizes[h & 3u]};
    de_result r = de_image_decode(data, size, &d, &img);
    if (r != DE_OK) {
        if (img.pixels != NULL || img.width != 0)
            abort();
        return 0;
    }
    if (pr != DE_OK || img.source_width != info.width ||
        img.size != (u64)img.width * img.height * 4u)
        abort();
    /* DENG-948: the EXIF orientation is 1 to 8 and the sizes follow it */
    if (img.orientation < 1u || img.orientation > 8u || info.orientation < 1u ||
        info.orientation > 8u || img.orientation != info.orientation)
        abort();

    u32 n = de__image_mip_count(img.width, img.height);
    de__image_mip mips[DE_GPU_MAX_MIPS];
    u64 total = 0;
    if (img.width <= 256u && img.height <= 256u &&
        de__image_mip_layout(img.width, img.height, n, mips, &total) == DE_OK) {
        u8 *buf = (u8 *)malloc((size_t)total);
        if (buf != NULL) {
            (void)de__image_write_mips(&img, (h >> 2) & 1u, n, mips, buf);
            free(buf);
        }
    }
    de_image_free(&img);
    return 0;
}
