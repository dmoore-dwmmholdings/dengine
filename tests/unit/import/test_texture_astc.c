/*
 * test_texture_astc.c: ASTC compression of the texture importer for iOS cooks (DENG-895): the
 * BC-to-ASTC rule table, the `astc_block` setting, the encoder against astc-encoder's own decoder,
 * output identical for every worker count, and full cooks for DE_COOK_PLATFORM_IOS and
 * DE_COOK_PLATFORM_IOS_SIMULATOR next to an unchanged desktop cook. CTest names
 * import.texture_astc.<test>.
 *
 * Fixtures: data/texture_bc/ (mounted read-only as astd:/). Quality is measured on mip 0 against
 * the same source cooked with compression = "none".
 */
#include "de_test.h"

#include <dengine/de_asset.h>
#include <dengine/de_base.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_task.h>

#include "asset/manifest_internal.h"
#include "cook/importers/texture/texture_astc.h"
#include "cook/importers/texture/texture_import.h"
#include "cook/importers/texture/texture_internal.h"
#include "cook/lib/de_cooker.h"
#include "render/formats/de_cooked_texture.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define AS_COUNT(a) ((u32)(sizeof(a) / sizeof((a)[0])))

/* ---- Fixture --------------------------------------------------------------------------------- */

typedef struct astc_fx {
    de_tracking_allocator track;
    de_allocator alloc;
    de_cooker *c;
} astc_fx;

static void astc_mount(void) {
    static bool mounted;
    if (mounted)
        return;
    ASSERT_EQ(de_fs_mount("astd", DE_IMPORT_TEST_DATA_DIR "/texture_bc", 0, 0), DE_OK);
    mounted = true;
}

static void astc_fx_setup(astc_fx *f) {
    de_log_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.no_console_sink = true;
    ASSERT_EQ(de_log_init(&ld), DE_OK);
    astc_mount();
    f->alloc = de_tracking_allocator_init(&f->track, NULL, DE_MEM_ASSET);
}

static void astc_fx_teardown(astc_fx *f) {
    if (f->c != NULL)
        de_cooker_destroy(f->c);
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).bytes_live, 0u);
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).blocks_live, 0u);
    de_log_shutdown();
}

static void make_cooker(astc_fx *f, de_cook_platform platform, de_task_system *tasks) {
    if (f->c != NULL) {
        de_cooker_destroy(f->c);
        f->c = NULL;
    }
    ASSERT_EQ(de_cooker_create(&(de_cooker_desc){.allocator = &f->alloc,
                                                 .tasks = tasks,
                                                 .platform = platform,
                                                 .verify_determinism = DE_COOK_VERIFY_ON},
                               &f->c),
              DE_OK);
    de_asset_type_desc t = de_texture_import_type_desc();
    ASSERT_EQ(de_cooker_register_type(f->c, &t), DE_OK);
}

static de__manifest_kv kv_str(const char *k, const char *v) {
    de__manifest_kv kv;
    memset(&kv, 0, sizeof kv);
    kv.key = k;
    kv.value.type = DE__MANIFEST_STRING;
    kv.value.u.s = v;
    return kv;
}

static de__manifest_kv kv_bool(const char *k, bool v) {
    de__manifest_kv kv;
    memset(&kv, 0, sizeof kv);
    kv.key = k;
    kv.value.type = DE__MANIFEST_BOOL;
    kv.value.u.b = v;
    return kv;
}

static de_result cook(astc_fx *f, const char *source, const de__manifest_kv *kv, u32 n,
                      de_cook_result *out) {
    de__manifest_asset a;
    memset(&a, 0, sizeof a);
    a.id = "tex/astc";
    a.type = "texture";
    a.source = source;
    a.file = "astd:/assets.toml";
    a.settings = kv;
    a.setting_count = n;
    de_error_clear();
    return de_cooker_cook(f->c, &(de_cook_input){.asset = &a, .asset_root = "astd:/"}, out);
}

static bool view_of(const de_cook_result *r, de_cooked_texture_view *v) {
    const char *why = NULL;
    if (!de_cooked_texture_parse(r->data, r->size, v, &why)) {
        printf("  DTEX rejected: %s\n", why != NULL ? why : "?");
        return false;
    }
    return true;
}

/* ---- Decoding -------------------------------------------------------------------------------- */

typedef struct decoded {
    u32 w, h;
    u8 rgba8[64 * 64 * 4];
} decoded;

/* Decodes mip 0 (at most 64x64): ASTC through astc-encoder's decoder, RGBA8 by reading rows. */
static bool decode_mip0(const de_cooked_texture_view *v, decoded *d) {
    de_cooked_texture_subresource s;
    memset(&s, 0, sizeof s);
    if (!de_cooked_texture_subresource_at(v, 0, &s) || s.width > 64u || s.height > 64u)
        return false;
    memset(d, 0, sizeof *d);
    d->w = s.width;
    d->h = s.height;
    const u8 *base = v->blob + s.offset;
    if (v->block.width == 1u) {
        if (v->block.bytes != 4u)
            return false;
        for (u32 y = 0; y < s.height; ++y)
            memcpy(d->rgba8 + (u64)y * s.width * 4u, base + (u64)y * s.row_pitch,
                   (size_t)s.width * 4u);
        return true;
    }
    if (!de_tex_astc_is_astc((de_gpu_format)v->format))
        return false;
    u32 N = v->block.width;
    u32 bx = (s.width + N - 1u) / N, by = (s.height + N - 1u) / N;
    static u8 tight[64 * 64 * 16];
    for (u32 r = 0; r < by; ++r)
        memcpy(tight + (u64)r * bx * 16u, base + (u64)r * s.row_pitch, (size_t)bx * 16u);
    return de_tex_astc_shim_decompress(N, de_cooked_texture_format_is_srgb(v->format), tight,
                                       s.width, s.height, d->rgba8);
}

static f64 psnr8(const decoded *a, const decoded *b, u32 c0, u32 c1) {
    f64 se = 0.0;
    u64 n = 0;
    for (u32 i = 0; i < a->w * a->h; ++i)
        for (u32 c = c0; c < c1; ++c) {
            f64 e = (f64)a->rgba8[i * 4u + c] - (f64)b->rgba8[i * 4u + c];
            se += e * e;
            ++n;
        }
    if (se == 0.0)
        return 99.0;
    return 10.0 * log10(255.0 * 255.0 / (se / (f64)n));
}

/* Cooks `source` with `kv` (want_format expected) and with compression = "none" (RGBA8 on every
 * platform), and decodes mip 0 of both. */
static bool cook_pair(astc_fx *f, const char *source, const de__manifest_kv *kv, u32 n,
                      u32 want_format, decoded *got, decoded *ref) {
    de__manifest_kv none[8];
    u32 m = 0;
    for (u32 i = 0; i < n; ++i)
        if (strcmp(kv[i].key, "compression") != 0)
            none[m++] = kv[i];
    none[m++] = kv_str("compression", "none");
    de_cook_result r;
    de_cooked_texture_view v;
    memset(&v, 0, sizeof v);
    bool ok = cook(f, source, kv, n, &r) == DE_OK && view_of(&r, &v);
    if (ok) {
        if (v.format != want_format) {
            printf("  format %u, wanted %u\n", v.format, want_format);
            ok = false;
        }
        ok = ok && decode_mip0(&v, got);
        de_cook_result_free(&r);
    }
    if (!ok)
        return false;
    ok = cook(f, source, none, m, &r) == DE_OK && view_of(&r, &v) && decode_mip0(&v, ref);
    de_cook_result_free(&r);
    return ok;
}

/* ---- import.texture_astc.rules --------------------------------------------------------------- */

TEST(texture_astc, rules) {
    static const struct {
        de_gpu_format bc;
        u32 block;
        de_gpu_format want;
    } k[] = {
        {DE_FMT_BC1_SRGB, 4, DE_FMT_ASTC_4X4_SRGB},     {DE_FMT_BC3_SRGB, 6, DE_FMT_ASTC_6X6_SRGB},
        {DE_FMT_BC7_SRGB, 8, DE_FMT_ASTC_8X8_SRGB},     {DE_FMT_BC7_UNORM, 4, DE_FMT_ASTC_4X4_UNORM},
        {DE_FMT_BC4_UNORM, 6, DE_FMT_ASTC_6X6_UNORM},   {DE_FMT_BC5_UNORM, 8, DE_FMT_ASTC_8X8_UNORM},
        {DE_FMT_BC6H_UFLOAT, 4, DE_FMT_RGBA16_FLOAT},   {DE_FMT_RGBA8_SRGB, 4, DE_FMT_RGBA8_SRGB},
        {DE_FMT_RGBA16_FLOAT, 4, DE_FMT_RGBA16_FLOAT},
    };
    for (u32 i = 0; i < AS_COUNT(k); ++i) {
        de_tex_format_choice c;
        memset(&c, 0, sizeof c);
        c.format = k[i].bc;
        EXPECT_EQ((u32)de_tex_astc_remap(c, k[i].block).format, (u32)k[i].want);
    }
    u32 b = 0;
    EXPECT_TRUE(de_tex_astc_block_parse("4x4", &b) && b == 4u);
    EXPECT_TRUE(de_tex_astc_block_parse("6x6", &b) && b == 6u);
    EXPECT_TRUE(de_tex_astc_block_parse("8x8", &b) && b == 8u);
    EXPECT_FALSE(de_tex_astc_block_parse("5x5", &b));
    EXPECT_FALSE(de_tex_astc_block_parse("", &b));
    EXPECT_FALSE(de_tex_astc_block_parse(NULL, &b));
    EXPECT_EQ((u32)de_tex_astc_format(5, false), (u32)DE_FMT_UNKNOWN);
    EXPECT_EQ(de_tex_astc_channels(DE_TEX_COMPRESSION_BC4), 1u);
    EXPECT_EQ(de_tex_astc_channels(DE_TEX_COMPRESSION_BC5), 2u);
    EXPECT_EQ(de_tex_astc_channels(DE_TEX_COMPRESSION_BC1), 3u);
    EXPECT_EQ(de_tex_astc_channels(DE_TEX_COMPRESSION_BC7), 4u);
    /* DTEX block sizes of the new formats: 16 bytes per NxN block. */
    de_cooked_texture_block blk;
    ASSERT_TRUE(de_cooked_texture_format_block(DE_FMT_ASTC_6X6_SRGB, &blk));
    EXPECT_EQ(blk.width, 6u);
    EXPECT_EQ(blk.height, 6u);
    EXPECT_EQ(blk.bytes, 16u);
    EXPECT_TRUE(de_cooked_texture_format_is_srgb(DE_FMT_ASTC_8X8_SRGB));
    EXPECT_FALSE(de_cooked_texture_format_is_srgb(DE_FMT_ASTC_8X8_UNORM));
}

/* ---- import.texture_astc.encode_roundtrip ---------------------------------------------------- */

/* A 100x60 f32 RGBA test image (not a multiple of any block) with detail at every scale. */
static void make_image(f32 *rgba, u32 w, u32 h) {
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x) {
            f32 *p = rgba + ((u64)y * w + x) * 4u;
            u32 hsh = (x * 73856093u) ^ (y * 19349663u);
            hsh = (hsh ^ (hsh >> 13)) * 1274126177u;
            f32 n = (f32)(hsh & 0xFFFFu) / 65535.0f;
            p[0] = 0.5f + 0.4f * sinf((f32)x * 0.11f) * cosf((f32)y * 0.07f) + 0.04f * n;
            p[1] = (f32)y / (f32)h * 0.8f + 0.05f * n;
            p[2] = (f32)x / (f32)w * 0.7f + 0.05f * n;
            p[3] = 0.25f + 0.75f * (f32)((x / 10u) % 2u);
        }
}

TEST_F(texture_astc, encode_roundtrip, astc_fx) {
    enum { W = 100, H = 60 };
    static f32 src[W * H * 4];
    static u8 blocks[25 * 15 * 16], out[W * H * 4];
    make_image(src, W, H);
    de_fp_env_init_thread();
    static const struct {
        de_gpu_format format;
        f64 min_psnr;
    } k[] = {
        {DE_FMT_ASTC_4X4_UNORM, 38.0},
        {DE_FMT_ASTC_6X6_UNORM, 32.0},
        {DE_FMT_ASTC_8X8_UNORM, 28.0},
    };
    for (u32 i = 0; i < AS_COUNT(k); ++i) {
        de_cooked_texture_block blk;
        ASSERT_TRUE(de_cooked_texture_format_block(k[i].format, &blk));
        u32 bx = (W + blk.width - 1u) / blk.width;
        de_tex_encode_opts o;
        memset(&o, 0, sizeof o);
        o.quality = DE_TEX_QUALITY_FAST;
        o.channels = 4;
        memset(blocks, 0, sizeof blocks);
        ASSERT_EQ(de_tex_astc_encode(&f->alloc, k[i].format, src, W, H, blocks, bx * 16u, &o),
                  DE_OK);
        ASSERT_TRUE(de_tex_astc_shim_decompress(blk.width, false, blocks, W, H, out));
        f64 se = 0.0;
        for (u32 t = 0; t < W * H * 4u; ++t) {
            f32 v = src[t] < 0.0f ? 0.0f : src[t] > 1.0f ? 1.0f : src[t];
            f64 e = (f64)out[t] - (f64)(u8)(v * 255.0f + 0.5f);
            se += e * e;
        }
        f64 p = se == 0.0 ? 99.0 : 10.0 * log10(255.0 * 255.0 / (se / (W * H * 4.0)));
        printf("  ASTC %ux%u PSNR: %.2f dB\n", blk.width, blk.height, p);
        EXPECT_TRUE(p >= k[i].min_psnr);
    }
    /* Not an ASTC format: refused. */
    EXPECT_EQ(de_tex_astc_encode(&f->alloc, DE_FMT_BC7_UNORM, src, W, H, blocks, 400, NULL),
              DE_ERR_UNSUPPORTED);
}

/* ---- import.texture_astc.deterministic_threads ----------------------------------------------- */

TEST_F(texture_astc, deterministic_threads, astc_fx) {
    /* 256x160 at 4x4: 2560 blocks, 5 strips, so 5 chunks. */
    enum { W = 256, H = 160 };
    static f32 src[W * H * 4];
    static u8 want[64 * 40 * 16], got[64 * 40 * 16];
    make_image(src, W, H);
    de_fp_env_init_thread();
    de_tex_encode_opts o;
    memset(&o, 0, sizeof o);
    o.quality = DE_TEX_QUALITY_FAST;
    o.channels = 4;
    ASSERT_EQ(de_tex_astc_encode(&f->alloc, DE_FMT_ASTC_4X4_SRGB, src, W, H, want, 64u * 16u, &o),
              DE_OK);
    static const u32 workers[] = {1, 4, 16};
    for (u32 w = 0; w < AS_COUNT(workers); ++w) {
        de_task_system *ts = NULL;
        ASSERT_EQ(de_task_system_create(&(de_task_system_desc){.worker_count = workers[w],
                                                               .background_worker_count = 1,
                                                               .allocator = &f->alloc},
                                        &ts),
                  DE_OK);
        o.tasks = ts;
        memset(got, 0, sizeof got);
        EXPECT_EQ(de_tex_astc_encode(&f->alloc, DE_FMT_ASTC_4X4_SRGB, src, W, H, got, 64u * 16u,
                                     &o),
                  DE_OK);
        o.tasks = NULL;
        EXPECT_MEMEQ(want, got, sizeof want);
        de_task_system_destroy(ts);
    }
}

/* ---- import.texture_astc.ios_cook ------------------------------------------------------------ */

TEST_F(texture_astc, ios_cook, astc_fx) {
    static decoded got, ref;
    static const de_cook_platform plats[] = {DE_COOK_PLATFORM_IOS, DE_COOK_PLATFORM_IOS_SIMULATOR};
    for (u32 p = 0; p < AS_COUNT(plats); ++p) {
        make_cooker(f, plats[p], NULL);
        /* compression = "auto", colour, sRGB: BC7 sRGB on desktop, ASTC 4x4 sRGB on iOS. */
        ASSERT_TRUE(cook_pair(f, "photo.png", NULL, 0, DE_FMT_ASTC_4X4_SRGB, &got, &ref));
        f64 pc = psnr8(&got, &ref, 0, 3);
        printf("  iOS (%u) ASTC 4x4 photo RGB PSNR: %.2f dB\n", (u32)plats[p], pc);
        EXPECT_TRUE(pc >= 36.0);
    }
    make_cooker(f, DE_COOK_PLATFORM_IOS, NULL);
    /* astc_block = "8x8". */
    de__manifest_kv b8 = kv_str("astc_block", "8x8");
    ASSERT_TRUE(cook_pair(f, "photo.png", &b8, 1, DE_FMT_ASTC_8X8_SRGB, &got, &ref));
    EXPECT_TRUE(psnr8(&got, &ref, 0, 3) >= 26.0);
    /* Alpha kept. */
    ASSERT_TRUE(cook_pair(f, "cutout.png", NULL, 0, DE_FMT_ASTC_4X4_SRGB, &got, &ref));
    EXPECT_TRUE(psnr8(&got, &ref, 3, 4) >= 32.0);
    /* srgb = false: UNORM. */
    de__manifest_kv lin = kv_bool("srgb", false);
    ASSERT_TRUE(cook_pair(f, "photo.png", &lin, 1, DE_FMT_ASTC_4X4_UNORM, &got, &ref));
    /* Masks (BC4 on desktop) and normal maps (BC5): ASTC UNORM. */
    de__manifest_kv mask = kv_str("usage", "mask");
    ASSERT_TRUE(cook_pair(f, "mask.png", &mask, 1, DE_FMT_ASTC_4X4_UNORM, &got, &ref));
    EXPECT_TRUE(psnr8(&got, &ref, 0, 1) >= 38.0);
    de__manifest_kv nrm = kv_str("usage", "normal");
    ASSERT_TRUE(cook_pair(f, "normal.png", &nrm, 1, DE_FMT_ASTC_4X4_UNORM, &got, &ref));
    EXPECT_TRUE(psnr8(&got, &ref, 0, 2) >= 36.0);
    /* A size that is not a multiple of the block. */
    de_cook_result r;
    de_cooked_texture_view v;
    ASSERT_EQ(cook(f, "odd.png", &b8, 1, &r), DE_OK);
    ASSERT_TRUE(view_of(&r, &v));
    EXPECT_EQ((u32)v.format, (u32)DE_FMT_ASTC_8X8_SRGB);
    de_cook_result_free(&r);
    /* A bad astc_block fails the cook. */
    de__manifest_kv bad = kv_str("astc_block", "5x5");
    EXPECT_NE(cook(f, "photo.png", &bad, 1, &r), DE_OK);
}

/* ---- import.texture_astc.desktop_unchanged --------------------------------------------------- */

TEST_F(texture_astc, desktop_unchanged, astc_fx) {
    /* macOS still cooks BC7; astc_block is accepted and ignored there. */
    make_cooker(f, DE_COOK_PLATFORM_MACOS, NULL);
    de_cook_result a, b;
    de_cooked_texture_view v;
    ASSERT_EQ(cook(f, "photo.png", NULL, 0, &a), DE_OK);
    ASSERT_TRUE(view_of(&a, &v));
    EXPECT_EQ((u32)v.format, (u32)DE_FMT_BC7_SRGB);
    de__manifest_kv b8 = kv_str("astc_block", "8x8");
    ASSERT_EQ(cook(f, "photo.png", &b8, 1, &b), DE_OK);
    EXPECT_EQ(a.size, b.size);
    if (a.size == b.size)
        EXPECT_MEMEQ(a.data, b.data, (size_t)a.size);
    de_cook_result_free(&a);
    de_cook_result_free(&b);
}

/* ---- import.texture_astc.cook_deterministic -------------------------------------------------- */

TEST_F(texture_astc, cook_deterministic, astc_fx) {
    /* An iOS cook with a task system gives the bytes of one without (verify_determinism also
     * cooks each twice). */
    de_fp_env_init_thread();
    de_task_system *ts = NULL;
    ASSERT_EQ(de_task_system_create(&(de_task_system_desc){.worker_count = 4,
                                                           .background_worker_count = 1,
                                                           .allocator = &f->alloc},
                                    &ts),
              DE_OK);
    make_cooker(f, DE_COOK_PLATFORM_IOS, ts);
    de_cook_result a, b;
    ASSERT_EQ(cook(f, "photo.png", NULL, 0, &a), DE_OK);
    make_cooker(f, DE_COOK_PLATFORM_IOS, NULL);
    ASSERT_EQ(cook(f, "photo.png", NULL, 0, &b), DE_OK);
    ASSERT_EQ(a.size, b.size);
    EXPECT_MEMEQ(a.data, b.data, (size_t)a.size);
    de_cook_result_free(&a);
    de_cook_result_free(&b);
    de_cooker_destroy(f->c);
    f->c = NULL;
    de_task_system_destroy(ts);
}
