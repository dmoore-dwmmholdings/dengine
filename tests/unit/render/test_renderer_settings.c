/*
 * test_renderer_settings.c: de_renderer create/destroy, settings, Base/RT tiers, quality presets,
 * cvars and the frame loop (DENG-174; SPEC §12.8, §3.3, §5.8, R7). CTest names renderer.<test>.
 *
 *   - Pure settings tests on synthetic de_gpu_caps: the clamp to the device, the preset tables,
 *     the caps-only auto selection (Apple M1/M2, Steam Deck, RTX 3070, M3).
 *   - The renderer on the null backend: create/destroy with an asset system (tracking allocators,
 *     nothing leaks), argument checks, a device below the Base tier, cvars applied at the next
 *     frame, 100 frames without heap allocation.
 *   - The renderer on Metal (macOS host): create/destroy, and 100 frames of clear + "present"
 *     into the offscreen target without engine heap allocation, then the clear colour read back.
 *     They SKIP without a Metal device, or on one below the Base tier (the hosted CI runners'
 *     paravirtual device), with the renderer's reason.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "de_test.h"

#include "de_alloc_guard.h"

#include <dengine/de_asset.h>
#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_ecs.h>
#include <dengine/de_gpu.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>
#include <dengine/de_task.h>

#include "gpu/gpu_backend.h" /* de__gpu_pipeline_stats (DENG-919) */
#include "render/dynres.h"
#include "render/loaders/render_assets.h"
#include "render/loaders/upload_ring.h"
#include "render/renderer_internal.h"
#include "render/rt/rt_internal.h"
#include "render/world/render_world.h"
#if defined(DE_RENDER_PUMP_PACK_TEST)
#include "loader_test_util.h"
#include "dpak_writer.h"
#include "data/light_isolation_fixture.h"
#include "render/shadows/shadows_internal.h"
#if defined(_WIN32)
#include <process.h>
#define pump_test_pid _getpid
#else
#include <unistd.h>
#define pump_test_pid getpid
#endif
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DE_RR_TEST_TMP_DIR
#error "DE_RR_TEST_TMP_DIR must be defined by tests/unit/render/CMakeLists.txt"
#endif

#define WAIT_NS (30ull * 1000000000ull)

/* ---- Synthetic caps -------------------------------------------------------------------------- */

/* A device that meets the Base tier on Vulkan, without ray tracing. */
static de_gpu_caps base_caps(u32 vendor, u32 device, const char *name) {
    de_gpu_caps c;
    memset(&c, 0, sizeof c);
    c.backend = DE_GPU_VULKAN;
    snprintf(c.device_name, sizeof c.device_name, "%s", name);
    c.vendor_id = vendor;
    c.device_id = device;
    c.raytracing = DE_RT_NONE;
    c.max_bindless_textures = 500000;
    c.max_bindless_buffers = 500000;
    c.max_bindless_storage_textures = 500000;
    c.max_bindless_samplers = 2048;
    c.max_push_constant_bytes = DE_GPU_MAX_PUSH_CONSTANT_BYTES;
    c.base_tier_ok = true;
    return c;
}

static de_gpu_caps rt_caps(u32 vendor, u32 device, const char *name, de_rt_support rt) {
    de_gpu_caps c = base_caps(vendor, device, name);
    c.raytracing = rt;
    c.ray_query = true;
    c.rt_pipelines = true;
    c.max_bindless_accels = 1024;
    return c;
}

static de_gpu_caps apple_caps(const char *name, de_rt_support rt) {
    de_gpu_caps c = rt_caps(0x106Bu, 0, name, rt);
    c.backend = DE_GPU_METAL;
    c.unified_memory = true;
    c.rt_pipelines = false;
    return c;
}

static de_render_settings clamped(const de_gpu_caps *caps, de_render_settings s) {
    de_gpu_tier_report rep;
    de_gpu_evaluate_tier(caps, &rep);
    de__render_settings_clamp(caps, &rep, &s);
    return s;
}

static void auto_select(const de_gpu_caps *caps, de_tier *t, de_quality *q) {
    de_gpu_tier_report rep;
    de_gpu_evaluate_tier(caps, &rep);
    de__render_auto_select(caps, &rep, t, q);
}

static bool any_rt(const de_render_settings *s) {
    return s->rt_shadows || s->rt_ao || s->rt_reflections || s->rt_gi || s->rt_refraction ||
           s->path_tracer;
}

/* ---- Clamp ----------------------------------------------------------------------------------- */

TEST(renderer, settings_clamp_caps) {
    /* RT requested on a device without ray tracing: Base, every RT effect off. */
    const de_gpu_caps none = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    de_render_settings s = de_render_settings_preset(DE_TIER_RT, DE_QUALITY_ULTRA);
    s.path_tracer = true;
    s.render_scale = 2.0f;
    de_render_settings c = clamped(&none, s);
    EXPECT_EQ(c.tier, DE_TIER_BASE);
    EXPECT_FALSE(any_rt(&c));
    EXPECT_FLOAT_EQ(c.render_scale, 1.0f, 0.0);
    EXPECT_EQ(c.shadows, DE_QUALITY_ULTRA); /* qualities stay */
    /* RT Ultra at scale 2.0, clamped to Base at scale 1.0: Base Ultra. */
    const de_render_settings base_ultra = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_ULTRA);
    EXPECT_TRUE(de__render_settings_equal(&c, &base_ultra));
    /* RT Ultra's own render scale (0.77) at Base is not a Base preset. */
    c = clamped(&none, de_render_settings_preset(DE_TIER_RT, DE_QUALITY_ULTRA));
    EXPECT_EQ(c.tier, DE_TIER_BASE);
    EXPECT_FALSE(de_render_settings_is_preset(&c));

    /* Ray tracing without inline ray queries: Base too. */
    de_gpu_caps no_query = rt_caps(0x10DEu, 0x2484u, "NVIDIA GeForce RTX 3070", DE_RT_HARDWARE);
    no_query.ray_query = false;
    EXPECT_EQ(clamped(&no_query, s).tier, DE_TIER_BASE);

    /* A device below Base never gets RT. */
    de_gpu_caps below = rt_caps(0x10DEu, 0x2484u, "NVIDIA GeForce RTX 3070", DE_RT_HARDWARE);
    below.base_tier_ok = false;
    EXPECT_EQ(clamped(&below, s).tier, DE_TIER_BASE);

    /* Hardware RT keeps it; API-only RT (M1/M2) keeps it too when asked for (SPEC §3.3). */
    const de_gpu_caps hw = rt_caps(0x10DEu, 0x2484u, "NVIDIA GeForce RTX 3070", DE_RT_HARDWARE);
    c = clamped(&hw, s);
    EXPECT_EQ(c.tier, DE_TIER_RT);
    EXPECT_TRUE(c.rt_refraction);
    EXPECT_TRUE(c.path_tracer);
    const de_gpu_caps m1 = apple_caps("Apple M1", DE_RT_API_ONLY);
    EXPECT_EQ(clamped(&m1, s).tier, DE_TIER_RT);

    /* Ranges. */
    s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.render_scale = 0.1f;
    EXPECT_FLOAT_EQ(clamped(&hw, s).render_scale, 0.33f, 0.0);
    s.render_scale = NAN;
    EXPECT_FLOAT_EQ(clamped(&hw, s).render_scale, 1.0f, 0.0);
    s.render_scale = 0.5f;
    EXPECT_FLOAT_EQ(clamped(&hw, s).render_scale, 0.5f, 0.0);
    s.path_max_bounces = 0;
    EXPECT_EQ(clamped(&hw, s).path_max_bounces, 1u);
    s.path_max_bounces = 1000;
    EXPECT_EQ(clamped(&hw, s).path_max_bounces, 64u);
    s.dynamic_res_target_ms = -4.0f;
    EXPECT_FLOAT_EQ(clamped(&hw, s).dynamic_res_target_ms, 0.0f, 0.0);
    s.shadows = (de_quality)42;
    s.upscaler = (de_upscaler)42;
    s.tier = (de_tier)7;
    c = clamped(&hw, s);
    EXPECT_EQ(c.shadows, DE_QUALITY_OFF);
    EXPECT_EQ(c.upscaler, DE_UPSCALE_AUTO);
    EXPECT_EQ(c.tier, DE_TIER_BASE);

    /* A zeroed desc is valid. */
    c = clamped(&hw, (de_render_settings){0});
    EXPECT_EQ(c.tier, DE_TIER_BASE);
    EXPECT_FLOAT_EQ(c.render_scale, 0.33f, 0.0);
    EXPECT_EQ(c.path_max_bounces, 1u);

    /* Every preset survives the clamp on a device that can run it. */
    for (int t = DE_TIER_BASE; t <= DE_TIER_RT; ++t)
        for (int q = DE_QUALITY_LOW; q <= DE_QUALITY_ULTRA; ++q) {
            const de_render_settings p = de_render_settings_preset((de_tier)t, (de_quality)q);
            const de_render_settings pc = clamped(&hw, p);
            EXPECT_TRUE(de_render_settings_is_preset(&pc));
            EXPECT_EQ(pc.tier, p.tier);
        }
}

/* ---- Presets --------------------------------------------------------------------------------- */

/* DENG-1113: supersampling (render_scale above 1) and the opt-in spatial AA. */
TEST(renderer, settings_render_scale_supersample) {
    const de_gpu_caps caps = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    EXPECT_EQ(s.aa, DE_AA_NONE); /* defaults unchanged */
    s.upscaler = DE_UPSCALE_NONE;
    s.render_scale = 2.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, s).render_scale, 2.0f, 0.0);
    s.render_scale = 1.5f;
    EXPECT_FLOAT_EQ(clamped(&caps, s).render_scale, 1.5f, 0.0);
    s.render_scale = 3.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, s).render_scale, DE_RENDER_SCALE_MAX, 0.0);
    /* A temporal upscaler's input is never larger than its output. */
    s.upscaler = DE_UPSCALE_AUTO;
    EXPECT_FLOAT_EQ(clamped(&caps, s).render_scale, 1.0f, 0.0);
    s.upscaler = DE_UPSCALE_TAA;
    EXPECT_FLOAT_EQ(clamped(&caps, s).render_scale, 1.0f, 0.0);
    /* aa: in range stays, out of range is off; it is part of equality. */
    s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_render_settings a = s;
    a.aa = DE_AA_FXAA;
    EXPECT_EQ(clamped(&caps, a).aa, DE_AA_FXAA);
    EXPECT_FALSE(de__render_settings_equal(&s, &a));
    EXPECT_FALSE(de_render_settings_is_preset(&a));
    /* DENG-1118: SMAA is in range, differs from FXAA, and the value after it is off. */
    de_render_settings b = a;
    b.aa = DE_AA_SMAA;
    EXPECT_EQ(clamped(&caps, b).aa, DE_AA_SMAA);
    EXPECT_FALSE(de__render_settings_equal(&a, &b));
    EXPECT_FALSE(de__render_settings_equal(&s, &b));
    b.aa = (de_antialias)(DE_AA_SMAA + 1);
    EXPECT_EQ(clamped(&caps, b).aa, DE_AA_NONE);
    a.aa = (de_antialias)9;
    EXPECT_EQ(clamped(&caps, a).aa, DE_AA_NONE);
    /* DENG-1303: SMAA quality; zero is High, a preset has it, out of range becomes High. */
    EXPECT_EQ(s.smaa_quality, DE_SMAA_HIGH);
    EXPECT_EQ((int)DE_SMAA_HIGH, 0);
    b.smaa_quality = DE_SMAA_ULTRA;
    EXPECT_EQ(clamped(&caps, b).smaa_quality, DE_SMAA_ULTRA);
    de_render_settings c = s;
    c.smaa_quality = DE_SMAA_LOW;
    EXPECT_FALSE(de__render_settings_equal(&s, &c));
    EXPECT_FALSE(de_render_settings_is_preset(&c));
    b.smaa_quality = (de_smaa_quality)(DE_SMAA_ULTRA + 1);
    EXPECT_EQ(clamped(&caps, b).smaa_quality, DE_SMAA_HIGH);
    for (u32 t = 0; t <= (u32)DE_TIER_RT; ++t)
        for (u32 q = 0; q <= (u32)DE_QUALITY_ULTRA; ++q)
            EXPECT_EQ(de_render_settings_preset((de_tier)t, (de_quality)q).aa, DE_AA_NONE);
}

/* DENG-1114: max_anisotropy is 1 by default, clamped to 1..16 and part of equality. */
TEST(renderer, settings_max_anisotropy_clamp) {
    const de_gpu_caps caps = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    for (u32 t = 0; t <= (u32)DE_TIER_RT; ++t)
        for (u32 q = 0; q <= (u32)DE_QUALITY_ULTRA; ++q)
            EXPECT_FLOAT_EQ(de_render_settings_preset((de_tier)t, (de_quality)q).max_anisotropy,
                            1.0f, 0.0);
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_render_settings a = s;
    a.max_anisotropy = 8.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, a).max_anisotropy, 8.0f, 0.0);
    EXPECT_FALSE(de__render_settings_equal(&s, &a));
    EXPECT_FALSE(de_render_settings_is_preset(&a));
    a.max_anisotropy = 64.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, a).max_anisotropy, 16.0f, 0.0);
    a.max_anisotropy = 0.0f; /* a zeroed struct */
    EXPECT_FLOAT_EQ(clamped(&caps, a).max_anisotropy, 1.0f, 0.0);
    a.max_anisotropy = -3.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, a).max_anisotropy, 1.0f, 0.0);
    a.max_anisotropy = NAN;
    EXPECT_FLOAT_EQ(clamped(&caps, a).max_anisotropy, 1.0f, 0.0);
    EXPECT_FLOAT_EQ(de__render_material_aniso(NULL), 1.0f, 0.0);
}

/* DENG-1276: disabled_passes is 0 in every preset, clamped to the known bits, part of equality, and
 * the simple preset is the low-cost one. */
TEST(renderer, settings_disabled_passes_clamp) {
    const de_gpu_caps caps = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    for (u32 t = 0; t <= (u32)DE_TIER_RT; ++t)
        for (u32 q = 0; q <= (u32)DE_QUALITY_ULTRA; ++q)
            EXPECT_EQ(de_render_settings_preset((de_tier)t, (de_quality)q).disabled_passes, 0u);
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_render_settings a = s;
    a.disabled_passes = DE_RENDER_PASS_OFF_CONTACT_SHADOWS;
    EXPECT_EQ(clamped(&caps, a).disabled_passes, (u32)DE_RENDER_PASS_OFF_CONTACT_SHADOWS);
    EXPECT_FALSE(de__render_settings_equal(&s, &a));
    EXPECT_FALSE(de_render_settings_is_preset(&a));
    a.disabled_passes = 0xFFFFFFFFu;
    EXPECT_EQ(clamped(&caps, a).disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
    const de_render_settings simple = de_render_settings_preset_simple();
    EXPECT_EQ(simple.tier, DE_TIER_BASE);
    EXPECT_EQ(simple.ao, DE_QUALITY_OFF);
    EXPECT_EQ(simple.upscaler, DE_UPSCALE_NONE);
    EXPECT_FLOAT_EQ(simple.render_scale, 1.0f, 0.0);
    EXPECT_EQ(simple.disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
    EXPECT_FALSE(de_render_settings_is_preset(&simple));
    EXPECT_EQ(clamped(&caps, simple).disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
}

/* DENG-1311: render_path is deferred in every preset, clamped to the known paths, part of equality,
 * and the forward path turns off every effect that reads the G-buffer or motion vectors. */
TEST(renderer, settings_render_path_clamp) {
    const de_gpu_caps caps = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    for (u32 t = 0; t <= (u32)DE_TIER_RT; ++t)
        for (u32 q = 0; q <= (u32)DE_QUALITY_ULTRA; ++q)
            EXPECT_EQ(de_render_settings_preset((de_tier)t, (de_quality)q).render_path,
                      DE_RENDER_PATH_DEFERRED);
    EXPECT_EQ(de_render_settings_preset_simple().render_path, DE_RENDER_PATH_DEFERRED);
    const de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_render_settings a = s;
    a.render_path = (de_render_path)7;
    EXPECT_EQ(clamped(&caps, a).render_path, DE_RENDER_PATH_DEFERRED);
    a.render_path = DE_RENDER_PATH_FORWARD;
    EXPECT_FALSE(de__render_settings_equal(&s, &a));
    EXPECT_FALSE(de_render_settings_is_preset(&a));
    a = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_ULTRA);
    a.render_path = DE_RENDER_PATH_FORWARD;
    a.upscaler = DE_UPSCALE_TAA;
    a.dynamic_res_target_ms = 8.0f;
    const de_render_settings c = clamped(&caps, a);
    EXPECT_EQ(c.render_path, DE_RENDER_PATH_FORWARD);
    EXPECT_EQ(c.tier, DE_TIER_BASE);
    EXPECT_EQ(c.ao, DE_QUALITY_OFF);
    EXPECT_EQ(c.sss, DE_QUALITY_OFF);
    EXPECT_EQ(c.gi_mode, DE_GI_STATIC_PROBES);
    EXPECT_EQ(c.upscaler, DE_UPSCALE_NONE);
    EXPECT_FLOAT_EQ(c.dynamic_res_target_ms, 0.0f, 0.0);
    EXPECT_EQ(c.disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
    EXPECT_FALSE(c.path_tracer);
    /* Clamping is stable: a clamped forward setting clamps to itself. */
    const de_render_settings c2 = clamped(&caps, c);
    EXPECT_TRUE(de__render_settings_equal(&c, &c2));
}

TEST(renderer, settings_render_scale_budget) {
    /* At or below 1: unchanged, bit for bit. */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 3840, 2160, 0.67f), 0.67f, 0.0);
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 3840, 2160, 1.0f), 1.0f, 0.0);
    /* Within the budget (4K at 2x is exactly 8K UHD). */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 1920, 1080, 2.0f), 2.0f, 0.0);
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 3840, 2160, 2.0f), 2.0f, 0.0);
    /* 5K at 2x is over: 1.5x fills the budget. */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 5120, 2880, 2.0f), 1.5f, 1e-5);
    /* 16384 per side. */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 10000, 100, 2.0f), 1.6384f, 1e-5);
    /* Never below 1. */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(NULL, 8000, 8000, 2.0f), 1.0f, 0.0);
    /* Less than 8 GiB of GPU memory: half the pixels. */
    de_gpu_caps small = {0};
    small.dedicated_vram = 4ull << 30;
    EXPECT_FLOAT_EQ(de__render_supersample_scale(&small, 3840, 2160, 2.0f), 1.41421356f, 1e-5);
    EXPECT_FLOAT_EQ(de__render_supersample_scale(&small, 1920, 1080, 2.0f), 2.0f, 0.0);
    de_gpu_caps unified = {0};
    unified.unified_memory = true;
    unified.shared_memory = 16ull << 30;
    EXPECT_FLOAT_EQ(de__render_supersample_scale(&unified, 3840, 2160, 2.0f), 2.0f, 0.0);
    unified.shared_memory = 0; /* unknown: the full budget */
    EXPECT_FLOAT_EQ(de__render_supersample_scale(&unified, 3840, 2160, 2.0f), 2.0f, 0.0);
}

TEST(renderer, presets_roundtrip) {
    for (int t = DE_TIER_BASE; t <= DE_TIER_RT; ++t) {
        u32 prev_rt = 0;
        for (int q = DE_QUALITY_LOW; q <= DE_QUALITY_ULTRA; ++q) {
            const de_render_settings p = de_render_settings_preset((de_tier)t, (de_quality)q);
            EXPECT_TRUE(de_render_settings_is_preset(&p));
            de_quality m = DE_QUALITY_OFF;
            EXPECT_TRUE(de__render_settings_match(&p, &m));
            EXPECT_EQ(m, (de_quality)q);
            EXPECT_EQ(p.tier, (de_tier)t);
            EXPECT_EQ(p.upscaler, DE_UPSCALE_AUTO);
            EXPECT_FALSE(p.path_tracer);
            EXPECT_FLOAT_EQ(p.dynamic_res_target_ms, 0.0f, 0.0);
            EXPECT_TRUE(p.render_scale >= 0.33f);
            EXPECT_TRUE(p.render_scale <= 1.0f);
            /* Base presets have no RT effect; RT presets add effects as quality rises. */
            const u32 rt = (u32)p.rt_shadows + (u32)p.rt_ao + (u32)p.rt_reflections + (u32)p.rt_gi +
                           (u32)p.rt_refraction;
            if (t == DE_TIER_BASE) {
                EXPECT_EQ(rt, 0u);
            } else {
                EXPECT_GT(rt, prev_rt);
                EXPECT_TRUE(p.rt_shadows);
            }
            prev_rt = rt;
            /* Any change of a field makes it Custom. */
            de_render_settings c = p;
            c.render_scale -= 0.01f;
            EXPECT_FALSE(de_render_settings_is_preset(&c));
            c = p;
            c.path_max_bounces += 1;
            EXPECT_FALSE(de_render_settings_is_preset(&c));
            c = p;
            c.sss = c.sss == DE_QUALITY_OFF ? DE_QUALITY_LOW : DE_QUALITY_OFF;
            EXPECT_FALSE(de_render_settings_is_preset(&c));
            c = p;
            c.dynamic_res_target_ms = 16.6f;
            EXPECT_FALSE(de_render_settings_is_preset(&c));
            /* Presets differ from each other. */
            for (int q2 = DE_QUALITY_LOW; q2 < q; ++q2) {
                const de_render_settings o = de_render_settings_preset((de_tier)t, (de_quality)q2);
                EXPECT_TRUE(o.render_scale != p.render_scale || o.shadows != p.shadows);
            }
        }
    }
    /* Out-of-range arguments clamp. */
    de_render_settings a = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_OFF);
    de_render_settings b = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    EXPECT_TRUE(de__render_settings_equal(&a, &b));
    a = de_render_settings_preset(DE_TIER_RT, (de_quality)99);
    b = de_render_settings_preset(DE_TIER_RT, DE_QUALITY_ULTRA);
    EXPECT_TRUE(de__render_settings_equal(&a, &b));
    a = de_render_settings_preset((de_tier)5, DE_QUALITY_HIGH);
    EXPECT_EQ(a.tier, DE_TIER_BASE);
    EXPECT_FALSE(de_render_settings_is_preset(NULL));
    /* A settings struct with a bad tier is never a preset. */
    a = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    a.tier = (de_tier)9;
    EXPECT_FALSE(de_render_settings_is_preset(&a));
    /* Auto without a renderer: Base Medium. */
    a = de_render_settings_auto(NULL);
    b = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_MEDIUM);
    EXPECT_TRUE(de__render_settings_equal(&a, &b));
}

/* ---- Auto selection -------------------------------------------------------------------------- */

TEST(renderer, auto_tier_api_only) {
    de_tier t = DE_TIER_RT;
    de_quality q = DE_QUALITY_OFF;
    /* Apple M1 and M2: Metal ray tracing without hardware acceleration. */
    const char *const names[] = {"Apple M1", "Apple M1 Pro", "Apple M2 Max"};
    for (u32 i = 0; i < 3; ++i) {
        const de_gpu_caps c = apple_caps(names[i], DE_RT_API_ONLY);
        auto_select(&c, &t, &q);
        EXPECT_EQ(t, DE_TIER_BASE);
        EXPECT_EQ(q, DE_QUALITY_MEDIUM);
    }
    /* API-only RT on any device (not on the list, discrete): Base Medium. */
    de_gpu_caps soft = rt_caps(0x8086u, 0x56A0u, "Intel Arc A770", DE_RT_API_ONLY);
    auto_select(&soft, &t, &q);
    EXPECT_EQ(t, DE_TIER_BASE);
    EXPECT_EQ(q, DE_QUALITY_MEDIUM);
    /* M3 (Apple9: hardware RT, unified memory): RT Medium. */
    const de_gpu_caps m3 = apple_caps("Apple M3 Pro", DE_RT_HARDWARE);
    auto_select(&m3, &t, &q);
    EXPECT_EQ(t, DE_TIER_RT);
    EXPECT_EQ(q, DE_QUALITY_MEDIUM);
    /* A discrete GPU with hardware RT: RT High. */
    const de_gpu_caps rtx = rt_caps(0x10DEu, 0x2484u, "NVIDIA GeForce RTX 3070", DE_RT_HARDWARE);
    auto_select(&rtx, &t, &q);
    EXPECT_EQ(t, DE_TIER_RT);
    EXPECT_EQ(q, DE_QUALITY_HIGH);
    /* A discrete Base-only GPU: Base High (desktop Base: 1080p60, DENG-2 Q4). */
    const de_gpu_caps gtx = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    auto_select(&gtx, &t, &q);
    EXPECT_EQ(t, DE_TIER_BASE);
    EXPECT_EQ(q, DE_QUALITY_HIGH);
}

TEST(renderer, auto_tier_deck) {
    /* Steam Deck LCD (Van Gogh) and OLED: RDNA2 ray queries, Base Medium by device ID (R7). The
     * caps say "discrete" on purpose: the device ID decides, not the memory kind. */
    const u32 ids[] = {0x163Fu, 0x1435u};
    for (u32 i = 0; i < 2; ++i) {
        const de_gpu_caps deck = rt_caps(0x1002u, ids[i], "AMD Custom GPU 0405", DE_RT_HARDWARE);
        de_tier t = DE_TIER_RT;
        de_quality q = DE_QUALITY_OFF;
        auto_select(&deck, &t, &q);
        EXPECT_EQ(t, DE_TIER_BASE);
        EXPECT_EQ(q, DE_QUALITY_MEDIUM);
        /* RT stays available by choice. */
        EXPECT_EQ(clamped(&deck, de_render_settings_preset(DE_TIER_RT, DE_QUALITY_LOW)).tier,
                  DE_TIER_RT);
    }
    /* Another AMD RDNA2 device is not the Deck. */
    const de_gpu_caps rx = rt_caps(0x1002u, 0x73BFu, "AMD Radeon RX 6800", DE_RT_HARDWARE);
    de_tier t;
    de_quality q;
    auto_select(&rx, &t, &q);
    EXPECT_EQ(t, DE_TIER_RT);
    EXPECT_EQ(q, DE_QUALITY_HIGH);
}

/* ---- Renderer fixture ------------------------------------------------------------------------ */

typedef struct rfx {
    de_tracking_allocator track, dev_track;
    de_allocator alloc, dev_alloc;
    de_task_system *tasks;
    de_asset_system *assets;
    de_type_registry *types;
    de_gpu_device *d;
    de_renderer *r;
    de_world *world;
    de_load_handle isolation_load;
    char upload_pack_path[160];
    char why[1200];
    u32 msaa_samples; /**< de_renderer_desc.msaa_samples for start() (DENG-1343) */
} rfx;

/* Puts the selection cvars back to "auto", so tests do not see each other's choices. */
static void reset_cvars(void) {
    static const char *const names[] = {"r.tier", "r.quality"};
    for (u32 i = 0; i < 2; ++i) {
        const de_cvar cv = de_cvar_find(names[i]);
        if (DE_HANDLE_VALID(cv))
            (void)de_cvar_set(cv, "auto");
    }
    const de_cvar path = de_cvar_find("r.render_path"); /* DENG-1322 */
    if (DE_HANDLE_VALID(path))
        (void)de_cvar_set(path, "deferred");
}

static void rfx_setup(rfx *f) {
    static bool mounted;
    if (!mounted) {
        ASSERT_EQ(de_fs_mount("rr", DE_RR_TEST_TMP_DIR, DE_MOUNT_WRITABLE, 0), DE_OK);
        mounted = true;
    }
    f->alloc = de_tracking_allocator_init(&f->track, NULL, DE_MEM_RENDER);
    f->dev_alloc = de_tracking_allocator_init(&f->dev_track, NULL, DE_MEM_RENDER);
    de_fp_env_init_thread(); /* the task system checks the main thread's FP mode */
    reset_cvars();
}

static void rfx_teardown(rfx *f) {
    if (f->assets && f->isolation_load.id)
        de_asset_release(f->assets, f->isolation_load);
    if (f->assets != NULL)
        de_asset_system_destroy(f->assets); /* first: its unloads use the renderer's uploader */
    de_renderer_destroy(f->r);
    if (f->world != NULL)
        de_world_destroy(f->world);
    if (f->upload_pack_path[0])
        EXPECT_EQ(de_file_delete(f->upload_pack_path), DE_OK);
    if (f->d != NULL)
        de_gpu_device_destroy(f->d);
    if (f->types != NULL)
        de_type_registry_destroy(f->types);
    if (f->tasks != NULL)
        de_task_system_destroy(f->tasks);
    reset_cvars();
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).bytes_live, 0u);
    EXPECT_EQ(de_tracking_allocator_stats(&f->track).blocks_live, 0u);
    EXPECT_EQ(de_tracking_allocator_stats(&f->dev_track).bytes_live, 0u);
}

static bool backend_built(de_gpu_backend b) {
    switch (b) {
    case DE_GPU_NULL:
        return true;
#if DE_HAS_GPU_METAL
    case DE_GPU_METAL:
        return true;
#endif
    default:
        return false;
    }
}

static void error_chain(char *buf, size_t cap) {
    size_t n = 0;
    buf[0] = '\0';
    for (const de_error *e = de_error_last(); e != NULL && n + 1 < cap; e = e->cause) {
        const int w = snprintf(buf + n, cap - n, "%s%s", n ? ": " : "", e->message);
        if (w < 0)
            break;
        n += (size_t)w < cap - n ? (size_t)w : cap - n - 1;
    }
}

/* The device, the asset system (with a type registry) and the renderer; SKIPs without the device
 * or when the device is below the Base tier. */
static void start(rfx *f, de_gpu_backend b, bool with_assets) {
    if (!backend_built(b)) {
        snprintf(f->why, sizeof f->why, "the %s backend is not in this build",
                 de_gpu_backend_name(b));
        SKIP(f->why);
    }
#if !defined(_WIN32)
    if (b == DE_GPU_METAL)
        setenv("MTL_DEBUG_LAYER", "1", 0);
#endif
    de_gpu_device_desc dd = {.backend = b,
                             .debug_layer = b != DE_GPU_NULL,
                             .allocator = &f->dev_alloc,
                             .pipeline_cache_dir = ""};
    if (de_gpu_device_create(&dd, &f->d) != DE_OK) {
        char err[900];
        error_chain(err, sizeof err);
        snprintf(f->why, sizeof f->why, "no usable %s device: %s", de_gpu_backend_name(b), err);
        SKIP(f->why);
    }
    printf("device: \"%s\" (%s)\n", de_gpu_get_caps(f->d)->device_name, de_gpu_backend_name(b));
    if (with_assets) {
        ASSERT_EQ(de_task_system_create(&(de_task_system_desc){.worker_count = 2}, &f->tasks),
                  DE_OK);
        ASSERT_EQ(de_type_registry_create(&f->alloc, &f->types), DE_OK);
        ASSERT_EQ(de_asset_system_create(&(de_asset_system_desc){.allocator = &f->alloc,
                                                                 .tasks = f->tasks,
                                                                 .io_threads = 1,
                                                                 .cache_dir = "rr:/decache",
                                                                 .types = f->types},
                                         &f->assets),
                  DE_OK);
    }
    const de_result r = de_renderer_create(
        &(de_renderer_desc){
            .device = f->d,
            .assets = f->assets,
            .types = f->types,
            .allocator = &f->alloc,
            .msaa_samples = f->msaa_samples},
        &f->r);
    if (r == DE_ERR_UNSUPPORTED) {
        char err[900];
        error_chain(err, sizeof err);
        snprintf(f->why, sizeof f->why, "%s", err);
        SKIP(f->why); /* below the Base tier: the hosted CI runners' paravirtual Metal device */
    }
    ASSERT_EQ(r, DE_OK);
    ASSERT_TRUE(f->r != NULL);
}

static void run_create_destroy(rfx *f, de_gpu_backend b) {
    start(f, b, true);
    de_renderer *r = f->r;
    EXPECT_EQ(r->frames_in_flight, 2u);
    /* DENG-919: create reports the pipelines it made on this fresh device; no desktop device
     * turns an event loop between them (only the Metal backend on iOS does). */
    {
        const de_render_stats *cs = de_renderer_stats(r);
        de__gpu_pipeline_stats ps;
        de__gpu_pipeline_stats_get(f->d, &ps);
        EXPECT_EQ((u64)cs->create_pipelines, ps.created);
        EXPECT_EQ(cs->create_yields, 0u);
        EXPECT_EQ(ps.yields, 0u);
        EXPECT_TRUE(cs->create_pipeline_ms >= 0.0f);
        if (b == DE_GPU_METAL)
            EXPECT_TRUE(cs->create_pipelines > 0u);
        printf("renderer create: %u pipelines, %.1f ms on the device's thread\n",
               cs->create_pipelines, (double)cs->create_pipeline_ms);
    }
    EXPECT_TRUE(de__renderer_uploader(r) != NULL);
    EXPECT_TRUE(DE_HANDLE_VALID(de__renderer_offscreen(r)));
    /* The settings start at auto, clamped: a preset of the device's recommended tier. */
    const de_render_settings s = de_renderer_get_settings(r);
    const de_render_settings a = de_render_settings_auto(r);
    EXPECT_TRUE(de__render_settings_equal(&s, &a));
    EXPECT_TRUE(de_render_settings_is_preset(&s));
    de_gpu_tier_report rep;
    de_gpu_evaluate_tier(de_gpu_get_caps(f->d), &rep);
    EXPECT_EQ(s.tier == DE_TIER_RT, rep.recommended == DE_GPU_TIER_RT);
    /* The render asset types are registered: a second renderer on the same asset system is
     * refused. */
    de_renderer *r2 = NULL;
    EXPECT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d, .assets = f->assets}, &r2),
              DE_ERR_ALREADY_EXISTS);
    EXPECT_TRUE(r2 == NULL);
    /* A few frames, then destroy (the fixture checks that nothing leaks). */
    for (u32 i = 0; i < 4; ++i)
        ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    u64 frames = 0;
    (void)de__renderer_frame_fence(r, &frames);
    EXPECT_EQ(frames, 4u);
}

TEST_F(renderer, create_destroy_null, rfx) {
    run_create_destroy(f, DE_GPU_NULL);
}

TEST_F(renderer, create_destroy_metal, rfx) {
    run_create_destroy(f, DE_GPU_METAL);
}

#if defined(DE_RENDER_PUMP_PACK_TEST)
/* Real asset loads must progress without a view/frame; copy fences still gate publication.
 * Readback deliberately supplies no uploader, so it cannot repair a missing queue acquire. */
static void pump_uploads_without_frames(rfx *f, de_gpu_backend backend) {
    start(f, backend, true);
    de_renderer_pump_uploads(NULL);
    const de_render_stats initial_stats = *de_renderer_stats(f->r);
    snprintf(f->upload_pack_path, sizeof f->upload_pack_path, "rr:/pump-%lu-%llu.dpak",
             (unsigned long)pump_test_pid(), (unsigned long long)de_time_now_ns());
    lt_blob texture = lt_dtex(DE_TEX_2D, DE_FMT_RGBA8_UNORM, 64, 32, 1, 1, 0, 7, false);
    lt_blob mesh = lt_dmsh(300, 0, 11);
    ASSERT_TRUE(texture.data != NULL && mesh.data != NULL);
    dpak_writer *writer = NULL;
    ASSERT_EQ(dpak_writer_create(&(dpak_writer_desc){.include_names = true}, &writer), DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, de_asset_id_from("pump/t").hash, "texture", texture.data,
                              texture.size, NULL, 0, "pump/t"),
              DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, de_asset_id_from("pump/m").hash, "mesh", mesh.data, mesh.size,
                              NULL, 0, "pump/m"),
              DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, de_asset_id_from("pump/bad").hash, "texture", "broken", 6,
                              NULL, 0, "pump/bad"),
              DE_OK);
    const u64 ids[] = {de_asset_id_from("pump/t").hash, de_asset_id_from("pump/m").hash};
    ASSERT_EQ(dpak_writer_add_bundle(writer, "pump", ids, 2, NULL, 0, false, 0), DE_OK);
    ASSERT_EQ(dpak_writer_finish(writer, f->upload_pack_path), DE_OK);
    dpak_writer_destroy(writer);
    ASSERT_EQ(de_asset_pack_mount(f->assets, f->upload_pack_path, 0), DE_OK);
    de_render_uploader *u = de__renderer_uploader(f->r);
    de__uploader_test_hold_fence(u, 0);
    de_load_handle load = de_asset_load_bundle(f->assets, "pump", 0);
    u64 deadline = de_time_now_ns() + WAIT_NS;
    while (de_render_uploader_stats(u).submitted == 0 && de_time_now_ns() < deadline) {
        de_renderer_pump_uploads(f->r);
        (void)de_asset_wait(f->assets, load, 1000000);
    }
    ASSERT_GT(de_render_uploader_stats(u).submitted, 0u);
    for (u32 i = 0; i < 10; ++i) {
        de_renderer_pump_uploads(f->r);
        EXPECT_EQ(de_asset_wait(f->assets, load, 1000000), DE_LOAD_LOADING);
    }
    de__uploader_test_hold_fence(u, UINT64_MAX);
    de_load_state state = DE_LOAD_LOADING;
    deadline = de_time_now_ns() + WAIT_NS;
    /* A timed wait can still be PENDING before its worker reports progress. */
    while ((state == DE_LOAD_PENDING || state == DE_LOAD_LOADING) && de_time_now_ns() < deadline) {
        de_renderer_pump_uploads(f->r);
        state = de_asset_wait(f->assets, load, 1000000);
    }
    de_load_info info;
    (void)de_asset_status(f->assets, load, &info);
    printf("upload bundle: ready %u failed %u first %s\n", info.assets_ready, info.assets_failed,
           info.first_error_msg);
    ASSERT_EQ(state, DE_LOAD_READY);
    u64 frames = UINT64_MAX;
    (void)de__renderer_frame_fence(f->r, &frames);
    EXPECT_EQ(frames, 0u);
    EXPECT_MEMEQ(&initial_stats, de_renderer_stats(f->r), sizeof initial_stats);
    EXPECT_EQ(de_render_uploader_stats(u).pending_acquires, 0u);
    const de_render_texture *t =
        de_render_texture_get(f->assets, de_asset_texture(f->assets, de_asset_id_from("pump/t")));
    const de_render_mesh *m =
        de_render_mesh_get(f->assets, de_asset_mesh(f->assets, de_asset_id_from("pump/m")));
    ASSERT_TRUE(t != NULL && m != NULL);
    EXPECT_EQ(t->width, 64u);
    EXPECT_EQ(m->vertex_count, 300u);
    if (backend != DE_GPU_NULL) {
        lt_tex_read read = {.row_pitch = 256, .rows = 32};
        u64 offsets[DE_RENDER_MESH_BUFFER_COUNT], size;
        u8 *pixels = NULL;
        ASSERT_TRUE(lt_readback(f->d, NULL, t->texture, &read, 1, m->buffers, m->buffer_bytes,
                                offsets, DE_RENDER_MESH_BUFFER_COUNT, &pixels, &size));
        de_cooked_texture_subresource sub = lt_dtex_sub(&texture, 0);
        EXPECT_MEMEQ(pixels + read.dst_off, texture.data + sub.offset, 256u * 32u);
        de_cooked_mesh_view view;
        ASSERT_TRUE(de_cooked_mesh_parse(mesh.data, mesh.size, &view, NULL));
        for (u32 i = 0; i < DE_COOKED_STREAM_COUNT; ++i)
            if (view.streams[i] != NULL)
                EXPECT_MEMEQ(pixels + offsets[DE_RENDER_MESH_VERTICES] + m->stream_offset[i],
                             view.streams[i],
                             (size_t)view.vertex_count *
                                 de_cooked_vertex_format_size(view.stream_format[i]));
        EXPECT_MEMEQ(pixels + offsets[DE_RENDER_MESH_MESHLETS], view.meshlets,
                     (size_t)m->buffer_bytes[DE_RENDER_MESH_MESHLETS]);
        EXPECT_MEMEQ(pixels + offsets[DE_RENDER_MESH_MESHLET_VERTICES], view.meshlet_vertices,
                     (size_t)m->buffer_bytes[DE_RENDER_MESH_MESHLET_VERTICES]);
        EXPECT_MEMEQ(pixels + offsets[DE_RENDER_MESH_MESHLET_TRIANGLES], view.meshlet_triangles,
                     (size_t)m->buffer_bytes[DE_RENDER_MESH_MESHLET_TRIANGLES]);
        EXPECT_MEMEQ(pixels + offsets[DE_RENDER_MESH_INDICES], view.indices,
                     (size_t)m->buffer_bytes[DE_RENDER_MESH_INDICES]);
        free(pixels);
    }
    de_load_handle bad = de_asset_load(f->assets, de_asset_id_from("pump/bad"), 0);
    state = DE_LOAD_LOADING;
    deadline = de_time_now_ns() + WAIT_NS;
    while ((state == DE_LOAD_PENDING || state == DE_LOAD_LOADING) && de_time_now_ns() < deadline) {
        de_renderer_pump_uploads(f->r);
        state = de_asset_wait(f->assets, bad, 1000000);
    }
    EXPECT_EQ(state, DE_LOAD_FAILED);
    (void)de__renderer_frame_fence(f->r, &frames);
    EXPECT_EQ(frames, 0u);
    de_asset_release(f->assets, bad);
    /* A pending CPU render is consumed before the next pump. in_flight is cleared only by
     * the main-thread wait, even if the worker already finished. No timing threshold needed. */
    ASSERT_EQ(de_world_create(
                  &(de_world_desc){.types = f->types, .tasks = f->tasks, .allocator = &f->alloc},
                  &f->world),
              DE_OK);
    de_renderer_attach(f->r, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->world), DE_OK);
    ASSERT_TRUE(de__rw_of(f->r)->rt.in_flight);
    de_renderer_pump_uploads(f->r);
    EXPECT_FALSE(de__rw_of(f->r)->rt.in_flight);
    (void)de__renderer_frame_fence(f->r, &frames);
    EXPECT_EQ(frames, 1u);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
    (void)de__renderer_frame_fence(f->r, &frames);
    EXPECT_EQ(frames, 2u);
    de_asset_release(f->assets, load);
    lt_free(&texture);
    lt_free(&mesh);
}
TEST_F(renderer, pump_uploads_without_frames_null, rfx) {
    pump_uploads_without_frames(f, DE_GPU_NULL);
}
TEST_F(renderer, pump_uploads_without_frames_metal, rfx) {
    pump_uploads_without_frames(f, DE_GPU_METAL);
}

/* Hold real load requests through teardown. No frame/view is needed: a direct main-thread
 * RT prepare also leaves published BLAS records referring to the asset's mesh object. */
static void pump_mesh_teardown(rfx *f, de_gpu_backend backend, bool renderer_first,
                               bool pending_upload) {
    start(f, backend, true);
    snprintf(f->upload_pack_path, sizeof f->upload_pack_path, "rr:/lifetime-%lu-%llu.dpak",
             (unsigned long)pump_test_pid(), (unsigned long long)de_time_now_ns());
    lt_blob mesh = lt_dmsh(300, 0, 11);
    ASSERT_TRUE(mesh.data != NULL);
    const de_asset_id id = de_asset_id_from("lifetime/mesh");
    dpak_writer *writer = NULL;
    ASSERT_EQ(dpak_writer_create(&(dpak_writer_desc){.include_names = true}, &writer), DE_OK);
    ASSERT_EQ(
        dpak_writer_add(writer, id.hash, "mesh", mesh.data, mesh.size, NULL, 0, "lifetime/mesh"),
        DE_OK);
    ASSERT_EQ(dpak_writer_finish(writer, f->upload_pack_path), DE_OK);
    dpak_writer_destroy(writer);
    lt_free(&mesh);
    ASSERT_EQ(de_asset_pack_mount(f->assets, f->upload_pack_path, 0), DE_OK);
    de_render_uploader *u = de__renderer_uploader(f->r);
    if (pending_upload)
        de__uploader_test_hold_fence(u, 0);
    f->isolation_load = de_asset_load(f->assets, id, 0);
    ASSERT_TRUE(f->isolation_load.id);
    const u64 deadline = de_time_now_ns() + WAIT_NS;
    de_load_state state = DE_LOAD_LOADING;
    do {
        de_renderer_pump_uploads(f->r);
        state = de_asset_wait(f->assets, f->isolation_load, 1000000);
        if (pending_upload && de_render_uploader_stats(u).submitted)
            break;
    } while ((state == DE_LOAD_PENDING || state == DE_LOAD_LOADING) && de_time_now_ns() < deadline);
    u64 base_bytes = 0;
    if (pending_upload) {
        ASSERT_GT(de_render_uploader_stats(u).submitted, 0u);
        ASSERT_EQ(state, DE_LOAD_LOADING);
    } else {
        ASSERT_EQ(state, DE_LOAD_READY);
        const de_render_mesh *m = de_render_mesh_get(f->assets, de_asset_mesh(f->assets, id));
        ASSERT_TRUE(m != NULL);
        base_bytes = m->gpu_bytes;
        de_render_settings settings = de_renderer_get_settings(f->r);
        settings.tier = DE_TIER_RT;
        de_renderer_set_settings(f->r, &settings);
        ASSERT_EQ(de__rt_prepare(f->r), DE_OK);
        de_asset_stats stats = de_asset_get_stats(f->assets);
        if (f->r->caps.ray_query && f->r->caps.max_bindless_accels) {
            ASSERT_TRUE(f->r->rt_scene != NULL);
            ASSERT_EQ(f->r->rt_scene->mesh_count, 1u);
            ASSERT_GT(f->r->rt_scene->blas_count, 0u);
            ASSERT_GT(f->r->rt_scene->value, 0u);
            EXPECT_EQ(stats.bytes_resident[DE_ASSET_BYTES_GPU_MESH],
                      base_bytes + f->r->rt_scene->bytes);
        } else {
            EXPECT_EQ(stats.bytes_resident[DE_ASSET_BYTES_GPU_MESH], base_bytes);
        }
    }
    u64 frames = UINT64_MAX;
    (void)de__renderer_frame_fence(f->r, &frames);
    EXPECT_EQ(frames, 0u);
    if (renderer_first) {
        de_renderer_destroy(f->r);
        f->r = NULL;
        if (!pending_upload) {
            /* Live assets retain their loader owner; RT bytes have been removed exactly once. */
            de_asset_stats stats = de_asset_get_stats(f->assets);
            EXPECT_EQ(stats.bytes_resident[DE_ASSET_BYTES_GPU_MESH], base_bytes);
            EXPECT_TRUE(de_render_mesh_get(f->assets, de_asset_mesh(f->assets, id)) != NULL);
        }
    }
    de_asset_system_destroy(f->assets);
    f->assets = NULL;
    f->isolation_load = (de_load_handle){0};
    if (f->r) {
        EXPECT_TRUE(f->r->assets == NULL);
        de_renderer_destroy(f->r);
        f->r = NULL;
    }
}
TEST_F(renderer, pump_mesh_asset_first_null, rfx) {
    pump_mesh_teardown(f, DE_GPU_NULL, false, false);
}
TEST_F(renderer, pump_mesh_renderer_first_null, rfx) {
    pump_mesh_teardown(f, DE_GPU_NULL, true, false);
}
TEST_F(renderer, pump_mesh_asset_first_metal, rfx) {
    pump_mesh_teardown(f, DE_GPU_METAL, false, false);
}
TEST_F(renderer, pump_mesh_renderer_first_metal, rfx) {
    pump_mesh_teardown(f, DE_GPU_METAL, true, false);
}
TEST_F(renderer, pending_upload_asset_first_null, rfx) {
    pump_mesh_teardown(f, DE_GPU_NULL, false, true);
}
TEST_F(renderer, pending_upload_renderer_first_null, rfx) {
    pump_mesh_teardown(f, DE_GPU_NULL, true, true);
}
TEST_F(renderer, pending_upload_asset_first_metal, rfx) {
    pump_mesh_teardown(f, DE_GPU_METAL, false, true);
}
TEST_F(renderer, pending_upload_renderer_first_metal, rfx) {
    pump_mesh_teardown(f, DE_GPU_METAL, true, true);
}

/* The authored scene above uses public headers only. These helpers create ordinary loaded
 * mesh/material assets and observe the production pipeline, including the full target image. */
#define ISOLATION_SIZE                                                                             \
    128u /* RGBA8 row pitch is a multiple of the portable 256-byte alignment.                      \
          */
static lt_blob isolation_plane(u64 material) {
    lt_blob b = lt_dmsh(4, material, 0);
    de_cooked_put_f32(b.data + 160, 1.f / 65535);
    de_cooked_put_f32(b.data + 164, 1.f / 65535);
    const u32 streams = de_cooked_get_u32(b.data + 56);
    for (u32 s = 0; s < 3; ++s) {
        u8 *record = b.data + streams + s * DE_COOKED_MESH_STREAM_SIZE;
        const u32 offset = de_cooked_get_u32(record + 8), bytes = de_cooked_get_u32(record + 12);
        memset(b.data + offset, 0, bytes);
        for (u32 i = 0; i < 4; ++i) {
            const u16 values[4] = {(i & 1) ? 65535 : 0, (i & 2) ? 65535 : 0, 32768, 0};
            if (s == 1)
                continue; // oct (0,0) is +Z
            for (u32 c = 0; c < (s == 0 ? 4u : 2u); ++c) {
                const u32 at = offset + i * (s == 0 ? 8 : 4) + c * 2;
                b.data[at] = (u8)values[c];
                b.data[at + 1] = (u8)(values[c] >> 8);
            }
        }
    }
    const u8 indices[] = {0, 1, 2, 2, 1, 3};
    const u32 index_offset = de_cooked_get_u32(b.data + 84);
    for (u32 i = 0; i < 6; ++i)
        de_cooked_put_u32(b.data + index_offset + i * 4, indices[i]);
    memcpy(b.data + de_cooked_get_u32(b.data + 80), indices, sizeof indices);
    de_cooked_put_f32(b.data + de_cooked_get_u32(b.data + 72) + 28, 2);
    de_cooked_mesh_view decoded;
    ASSERT_TRUE(de_cooked_mesh_parse(b.data, b.size, &decoded, NULL));
    f32 uv[2];
    ASSERT_TRUE(de_cooked_mesh_uv(&decoded, 0, 3, uv));
    EXPECT_FLOAT_EQ(uv[0], 1, 1e-6);
    EXPECT_FLOAT_EQ(uv[1], 1, 1e-6);
    return b;
}
static void isolation_assets(rfx *f, de_mesh *mesh_out, de_material *material_out) {
    const de_asset_id mesh_id = de_asset_id_from("isolation/plane"),
                      material_id = de_asset_id_from("isolation/white");
    lt_blob mesh = isolation_plane(material_id.hash), material = lt_dmat(NULL, NULL, 0, 1);
    snprintf(f->upload_pack_path, sizeof f->upload_pack_path, "rr:/isolation-%lu-%llu.dpak",
             (unsigned long)pump_test_pid(), (unsigned long long)de_time_now_ns());
    dpak_writer *writer = NULL;
    ASSERT_EQ(dpak_writer_create(&(dpak_writer_desc){.include_names = true}, &writer), DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, mesh_id.hash, "mesh", mesh.data, mesh.size, &material_id.hash,
                              1, "isolation/plane"),
              DE_OK);
    ASSERT_EQ(dpak_writer_add(writer, material_id.hash, "material", material.data, material.size,
                              NULL, 0, "isolation/white"),
              DE_OK);
    const u64 ids[] = {mesh_id.hash, material_id.hash};
    ASSERT_EQ(dpak_writer_add_bundle(writer, "isolation", ids, 2, NULL, 0, false, 0), DE_OK);
    ASSERT_EQ(dpak_writer_finish(writer, f->upload_pack_path), DE_OK);
    dpak_writer_destroy(writer);
    lt_free(&mesh);
    lt_free(&material);
    ASSERT_EQ(de_asset_pack_mount(f->assets, f->upload_pack_path, 0), DE_OK);
    de_load_handle load = de_asset_load_bundle(f->assets, "isolation", 0);
    f->isolation_load = load;
    de_load_state state = DE_LOAD_LOADING;
    const u64 deadline = de_time_now_ns() + WAIT_NS;
    while (state == DE_LOAD_LOADING && de_time_now_ns() < deadline) {
        de_renderer_pump_uploads(f->r);
        state = de_asset_wait(f->assets, load, 1000000);
    }
    ASSERT_EQ(state, DE_LOAD_READY);
    *mesh_out = de_asset_mesh(f->assets, mesh_id);
    *material_out = de_asset_material(f->assets, material_id);
}
static void isolation_frame(rfx *f) {
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_POST_UPDATE, .016f, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, .016f, 0), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->world), DE_OK);
    de__render_world_wait_idle(f->r);
    de_gpu_wait_idle(f->d);
}
static void isolation_read(rfx *f, de_gpu_texture texture, u8 *pixels) {
    const u32 pitch = ISOLATION_SIZE * 4, bytes = pitch * ISOLATION_SIZE;
    de_gpu_buffer rb = de_gpu_buffer_create(f->d, &(de_gpu_buffer_desc){.size = bytes,
                                                                        .usage = DE_USAGE_COPY_DST,
                                                                        .memory = DE_MEM_READBACK});
    ASSERT_TRUE(rb.id != 0);
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->d, DE_QUEUE_GRAPHICS, "isolation readback");
    de_gpu_barrier barrier = {
        .texture = texture, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, rb, 0, pitch, texture, 0, 0);
    barrier.before = DE_ACCESS_COPY_SRC;
    barrier.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_fence fence = de_gpu_fence_create(f->d, 0);
    de_gpu_submit submit = {.cmds = &cmd, .cmd_count = 1, .signal = fence, .signal_value = 1};
    ASSERT_EQ(de_gpu_queue_submit(f->d, DE_QUEUE_GRAPHICS, &submit), DE_OK);
    ASSERT_EQ(de_gpu_fence_wait(f->d, fence, 1, WAIT_NS), DE_OK);
    memcpy(pixels, de_gpu_buffer_map(f->d, rb), bytes);
    de_gpu_fence_destroy(f->d, fence);
    de_gpu_buffer_destroy(f->d, rb);
}
static u64 isolation_depth_hash(rfx *f, de_gpu_texture texture, u32 size, u32 minimum_covered) {
    const u32 pitch = size * 4;
    de_gpu_buffer rb = de_gpu_buffer_create(f->d, &(de_gpu_buffer_desc){.size = (u64)pitch * size,
                                                                        .usage = DE_USAGE_COPY_DST,
                                                                        .memory = DE_MEM_READBACK});
    ASSERT_TRUE(rb.id != 0);
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->d, DE_QUEUE_GRAPHICS, "isolation shadow readback");
    de_gpu_barrier barrier = {
        .texture = texture, .before = DE_ACCESS_SHADER_READ, .after = DE_ACCESS_COPY_SRC};
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_cmd_copy_texture_to_buffer(cmd, rb, 0, pitch, texture, 0, 0);
    barrier.before = DE_ACCESS_COPY_SRC;
    barrier.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(cmd, &barrier, 1);
    de_gpu_fence fence = de_gpu_fence_create(f->d, 0);
    de_gpu_submit submit = {.cmds = &cmd, .cmd_count = 1, .signal = fence, .signal_value = 1};
    ASSERT_EQ(de_gpu_queue_submit(f->d, DE_QUEUE_GRAPHICS, &submit), DE_OK);
    ASSERT_EQ(de_gpu_fence_wait(f->d, fence, 1, WAIT_NS), DE_OK);
    const u32 *bits = de_gpu_buffer_map(f->d, rb);
    u64 hash = UINT64_C(1469598103934665603);
    u32 covered = 0;
    for (u64 i = 0; i < (u64)size * size; ++i) {
        covered += bits[i] != 0;
        hash = (hash ^ bits[i]) * UINT64_C(1099511628211);
    }
    printf("isolation depth size=%u covered=%u hash=%016llx\n", size, covered,
           (unsigned long long)hash);
    EXPECT_GE(covered, minimum_covered);
    de_gpu_fence_destroy(f->d, fence);
    de_gpu_buffer_destroy(f->d, rb);
    return hash;
}
static u64 isolation_shadow(rfx *f, de_view view, de_light_kind kind, u64 expected) {
    if (kind == DE_LIGHT_DIRECTIONAL) {
        de__csm_info info;
        ASSERT_TRUE(de__csm_get(f->r->csm, view, &info));
        ASSERT_TRUE(info.ready);
        ASSERT_EQ(info.lights, 1u);
        EXPECT_EQ(info.data[1].identity[0] | ((u64)info.data[1].identity[1] << 32), expected);
        u64 hash = 0;
        for (u32 i = 0; i < info.cascades; ++i) {
            // The two-metre plane spans resolution/radius texels. Use its guaranteed interior
            // footprint, allowing one edge texel per side, rather than a fixed far-cascade area.
            const u32 interior =
                (u32)fmaxf(1, floorf(info.resolution / info.data[1 + i].sphere[3]) - 2);
            hash ^=
                isolation_depth_hash(f, info.mirrors[i], info.resolution, interior * interior) + i;
        }
        return hash;
    }
    de__atlas_info info;
    ASSERT_TRUE(de__shadow_atlas_get(f->r->shadow_atlas, view, &info));
    ASSERT_TRUE(info.ready);
    ASSERT_EQ(info.lights, 1u);
    EXPECT_EQ(info.data[1].identity[0] | ((u64)info.data[1].identity[1] << 32), expected);
    return isolation_depth_hash(f, info.mirror, info.size, 100);
}
static void public_light_isolation(rfx *f, de_light_kind kind) {
    start(f, DE_GPU_METAL, true);
    de_mesh mesh;
    de_material material;
    isolation_assets(f, &mesh, &material);
    ASSERT_EQ(
        de_world_create(&(de_world_desc){.allocator = &f->alloc, .types = f->types}, &f->world),
        DE_OK);
    de_renderer_attach(f->r, f->world);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.pipelined"), "1"), DE_OK);
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.ambient_fallback"), "0"), DE_OK);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    /* The isolation oracle compares complete images bit-for-bit across different frames. */
    settings.upscaler = DE_UPSCALE_NONE;
    settings.ao = settings.reflections = settings.gi = settings.sss = settings.volumetrics =
        DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &settings);
    const de_cvar emissive_threshold = de_cvar_find("r.emissive_light_threshold");
    const f64 old_emissive_threshold = de_cvar_float(emissive_threshold);
    ASSERT_EQ(de_cvar_set(emissive_threshold, "0"), DE_OK);
    de_gpu_texture targets[2];
    for (u32 i = 0; i < 2; ++i) {
        targets[i] = de_gpu_texture_create(
            f->d, &(de_gpu_texture_desc){.width = ISOLATION_SIZE,
                                         .height = ISOLATION_SIZE,
                                         .format = DE_FMT_RGBA8_UNORM,
                                         .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                  DE_USAGE_COPY_SRC});
        ASSERT_TRUE(targets[i].id != 0);
    }
    de_test_light_scene scene = {0};
    ASSERT_EQ(de_test_light_scene_create(f->r, f->world, mesh, material, targets, kind, &scene),
              DE_OK);
    /* This oracle measures channel isolation before a creative display transform. */
    for (u32 i = 0; i < 2; ++i)
        ((DeCamera *)de_entity_get(f->world, scene.cameras[i],
                                   de_component_find(f->world, "DeCamera")))
            ->tonemapper = de_tonemapper_builtin(f->r, DE_TM_NONE);
    for (u32 i = 0; i < 8; ++i)
        isolation_frame(f);
    const u64 office_shadow = isolation_shadow(f, scene.views[0], kind, scene.lights[0].bits);
    (void)isolation_shadow(f, scene.views[1], kind, scene.lights[1].bits);
    u8 before[2][ISOLATION_SIZE * ISOLATION_SIZE * 4], after[sizeof before[0]];
    for (u32 i = 0; i < 2; ++i) {
        isolation_read(f, targets[i], before[i]);
        u32 colored = 0, leaked = 0;
        for (u32 p = 0; p < ISOLATION_SIZE * ISOLATION_SIZE; ++p) {
            colored += before[i][4 * p + i] > 10;
            leaked += before[i][4 * p + (1 - i)] > 1;
        }
        printf("public light isolation kind=%u view=%u lit=%u leaked=%u\n", kind, i, colored,
               leaked);
        EXPECT_GT(colored, 100u);
        EXPECT_EQ(leaked, 0u);
    }
    // N's selection must survive a new mask written after Extract and before render recording.
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_POST_UPDATE, .016f, 0), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_EXTRACT, .016f, 0), DE_OK);
    ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[1], 1), DE_OK);
    ASSERT_EQ(de__render_extract_and_kick(f->r, f->world), DE_OK);
    de__render_world_wait_idle(f->r);
    de_gpu_wait_idle(f->d);
    isolation_read(f, targets[1], after);
    EXPECT_MEMEQ(after, before[1], sizeof after);
    isolation_frame(f);
    EXPECT_EQ(isolation_shadow(f, scene.views[0], kind, scene.lights[0].bits), office_shadow);
    isolation_read(f, targets[0], after);
    EXPECT_MEMEQ(after, before[0], sizeof after);
    isolation_read(f, targets[1], after);
    EXPECT_MEMEQ(after, before[0], sizeof after);
    ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[1], 0), DE_OK);
    isolation_frame(f);
    isolation_read(f, targets[0], after);
    EXPECT_MEMEQ(after, before[0], sizeof after);
    isolation_read(f, targets[1], after);
    u32 lit = 0;
    for (u32 p = 0; p < ISOLATION_SIZE * ISOLATION_SIZE; ++p)
        lit += after[4 * p] || after[4 * p + 1] || after[4 * p + 2];
    EXPECT_EQ(lit, 0u);
    ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[1], 2), DE_OK);
    de_entity monitor;
    de_material monitor_material;
    ASSERT_EQ(de_test_light_scene_monitor(f->r, f->world, mesh, material, targets[1], &monitor,
                                          &monitor_material),
              DE_OK);
    isolation_frame(f);
    u8 monitored[sizeof after];
    isolation_read(f, targets[0], monitored);
    u32 green_monitor = 0, outside_changed = 0;
    for (u32 y = 0; y < ISOLATION_SIZE; ++y)
        for (u32 x = 0; x < ISOLATION_SIZE; ++x) {
            const u32 at = (y * ISOLATION_SIZE + x) * 4;
            if (x < 40 && y < 40)
                green_monitor += monitored[at + 1] > 10;
            else
                outside_changed += memcmp(monitored + at, before[0] + at, 4) != 0;
        }
    EXPECT_GT(green_monitor, 10u);
    EXPECT_EQ(outside_changed, 0u);
    ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[1], 1), DE_OK);
    isolation_frame(f);
    isolation_read(f, targets[0], after);
    u32 monitor_changed = 0, green_remaining = 0;
    outside_changed = 0;
    for (u32 y = 0; y < ISOLATION_SIZE; ++y)
        for (u32 x = 0; x < ISOLATION_SIZE; ++x) {
            const u32 at = (y * ISOLATION_SIZE + x) * 4;
            if (x < 40 && y < 40) {
                monitor_changed += memcmp(monitored + at, after + at, 4) != 0;
                green_remaining += after[at + 1] > 1;
            } else
                outside_changed += memcmp(monitored + at, after + at, 4) != 0;
        }
    EXPECT_GT(monitor_changed, 10u);
    EXPECT_EQ(green_remaining, 0u);
    EXPECT_EQ(outside_changed, 0u);
    EXPECT_EQ(isolation_shadow(f, scene.views[0], kind, scene.lights[0].bits), office_shadow);
    de_entity_despawn(f->world, monitor);
    ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[1], 2), DE_OK);
    isolation_frame(f);
    de_material_destroy_instance(f->r, monitor_material);
    const de_component camera_component = de_component_find(f->world, "DeCamera");
    for (u32 i = 0; i < 2; ++i) {
        const de_view old = scene.views[i];
        de_view_destroy(f->r, old);
        scene.views[i] = de_view_create(
            f->r, &(de_view_desc){.target = targets[i], .order = (i32)i, .name = "reordered"});
        ASSERT_TRUE(scene.views[i].id != 0 && scene.views[i].id != old.id);
        EXPECT_EQ(de_view_set_light_mask(f->r, old, 1), DE_ERR_INVALID_ARGUMENT);
        de_error_clear();
        de_view_set_layer_mask(f->r, scene.views[i], 1u << i);
        ASSERT_EQ(de_view_set_light_mask(f->r, scene.views[i], 1u << i), DE_OK);
        ((DeCamera *)de_entity_get(f->world, scene.cameras[i], camera_component))->view =
            scene.views[i];
    }
    isolation_frame(f);
    isolation_read(f, targets[0], after);
    EXPECT_MEMEQ(after, before[0], sizeof after);
    isolation_read(f, targets[1], after);
    EXPECT_MEMEQ(after, before[1], sizeof after);
    for (u32 i = 0; i < 2; ++i) {
        de_view_destroy(f->r, scene.views[i]);
        de_gpu_texture_destroy(f->d, targets[i]);
    }
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.ambient_fallback"), ".03"), DE_OK);
    char threshold[64];
    snprintf(threshold, sizeof threshold, "%.17g", old_emissive_threshold);
    ASSERT_EQ(de_cvar_set(emissive_threshold, threshold), DE_OK);
}
TEST_F(renderer, public_light_isolation_directional_metal, rfx) {
    public_light_isolation(f, DE_LIGHT_DIRECTIONAL);
}
TEST_F(renderer, public_light_isolation_point_metal, rfx) {
    public_light_isolation(f, DE_LIGHT_POINT);
}

#endif

TEST_F(renderer, create_args, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer_pump_uploads(f->r);
    de_renderer *r = NULL;
    EXPECT_EQ(de_renderer_create(NULL, &r), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d}, NULL),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_renderer_create(&(de_renderer_desc){0}, &r), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(r == NULL);
    /* frames_in_flight: 0 = 2, clamped to 2..3. */
    const u32 asked[] = {1, 3, 7};
    const u32 got[] = {2, 3, 3};
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = f->d,
                                                         .allocator = &f->alloc,
                                                         .frames_in_flight = asked[i]},
                                     &r),
                  DE_OK);
        EXPECT_EQ(r->frames_in_flight, got[i]);
        EXPECT_TRUE(de__renderer_uploader(r) == NULL); /* no asset system */
        for (u32 k = 0; k < 5; ++k)
            EXPECT_EQ(de_renderer_render_frame(r), DE_OK);
        de_renderer_destroy(r);
        r = NULL;
    }
    /* NULL is harmless everywhere. */
    de_renderer_destroy(NULL);
    de_renderer_attach(NULL, NULL);
    de_renderer_set_settings(NULL, NULL);
    EXPECT_EQ(de_renderer_render_frame(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(de_renderer_stats(NULL) == NULL);
    EXPECT_TRUE(de_renderer_stats(f->r) != NULL);
    EXPECT_EQ(de_renderer_stats(f->r)->pass_count, 0u);
    /* DENG-176: the pass list is the render graphs' published timings, one frame late on the
     * null device. No view has a camera, so the frame is the output graph's clear. */
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
    EXPECT_EQ(de_renderer_stats(f->r)->pass_count, 1u);
    ASSERT_TRUE(de_renderer_stats(f->r)->pass_names != NULL);
    EXPECT_STREQ(de_renderer_stats(f->r)->pass_names[0], "output");
}

TEST_F(renderer, below_base_refused, rfx) {
    start(f, DE_GPU_NULL, false);
    /* Make the null device look like one that fails the backend's Base check. */
    de_gpu_caps *caps = (de_gpu_caps *)de_gpu_get_caps(f->d);
    const de_gpu_caps saved = *caps;
    caps->base_tier_ok = false;
    snprintf(caps->base_tier_reason, sizeof caps->base_tier_reason, "%s",
             "paravirtual device without argument buffers tier 2");
    caps->max_push_constant_bytes = 64;
    de_renderer *r = NULL;
    const de_result res =
        de_renderer_create(&(de_renderer_desc){.device = f->d, .allocator = &f->alloc}, &r);
    *caps = saved;
    EXPECT_EQ(res, DE_ERR_UNSUPPORTED);
    EXPECT_TRUE(r == NULL);
    const de_error *e = de_error_last();
    ASSERT_TRUE(e != NULL);
    printf("refused: %s\n", e->message);
    EXPECT_TRUE(strstr(e->message, "below the Base tier") != NULL);
    EXPECT_TRUE(strstr(e->message, "paravirtual device without argument buffers tier 2") != NULL);
    EXPECT_TRUE(strstr(e->message, "push constants are 64 bytes") != NULL);
}

/* ---- Settings through the renderer ----------------------------------------------------------- */

static const char *cvar_text(const char *name) {
    const de_cvar cv = de_cvar_find(name);
    const char *s = DE_HANDLE_VALID(cv) ? de_cvar_string(cv) : NULL;
    return s != NULL ? s : "?";
}

static void set_cvar(const char *name, const char *value) {
    const de_cvar cv = de_cvar_find(name);
    ASSERT_TRUE(DE_HANDLE_VALID(cv));
    ASSERT_EQ(de_cvar_set(cv, value), DE_OK);
}

static bool same(de_render_settings a, de_render_settings b) {
    return de__render_settings_equal(&a, &b);
}

TEST_F(renderer, set_settings_clamps, rfx) {
    start(f, DE_GPU_NULL, false); /* null: no ray tracing */
    de_render_settings s = de_render_settings_preset(DE_TIER_RT, DE_QUALITY_HIGH);
    s.render_scale = 2.0f;
    de_renderer_set_settings(f->r, &s);
    const de_render_settings g = de_renderer_get_settings(f->r);
    EXPECT_EQ(g.tier, DE_TIER_BASE);
    EXPECT_FALSE(any_rt(&g));
    EXPECT_FLOAT_EQ(g.render_scale, 1.0f, 0.0);
    EXPECT_EQ(g.shadows, DE_QUALITY_HIGH);
    /* The cvars show what is in effect: the explicit tier, and RT High clamped to Base at scale
     * 1.0 is the Base High preset. */
    EXPECT_STREQ(cvar_text("r.tier"), "base");
    EXPECT_STREQ(cvar_text("r.quality"), "high");
    EXPECT_STREQ(cvar_text("r.shadow_quality"), "high");
    EXPECT_EQ(de_cvar_bool(de_cvar_find("r.rt_shadows")), false);
    /* Anything else is Custom. */
    s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.ao = DE_QUALITY_ULTRA;
    de_renderer_set_settings(f->r, &s);
    EXPECT_STREQ(cvar_text("r.quality"), "custom");
    EXPECT_STREQ(cvar_text("r.ao_quality"), "ultra");
    /* A preset is named. */
    const de_render_settings low = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    de_renderer_set_settings(f->r, &low);
    EXPECT_STREQ(cvar_text("r.quality"), "low");
    EXPECT_STREQ(cvar_text("r.volumetric_quality"), "off");
    EXPECT_FLOAT_EQ((f32)de_cvar_float(de_cvar_find("r.render_scale")), 0.67f, 0.0);
    ASSERT_EQ(de_renderer_render_frame(f->r), DE_OK);
    EXPECT_TRUE(same(de_renderer_get_settings(f->r), low)); /* the frame did not undo it */
    EXPECT_TRUE(same(f->r->frame, low));
}

/* DENG-1113: r.aa and r.render_scale above 1 by cvar. */
TEST_F(renderer, settings_aa_cvar, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    ASSERT_TRUE(r->cvars.owner);
    EXPECT_STREQ(cvar_text("r.aa"), "none");
    set_cvar("r.aa", "fxaa");
    set_cvar("r.upscaler", "none");
    set_cvar("r.render_scale", "2");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    de_render_settings g = de_renderer_get_settings(r);
    EXPECT_EQ(g.aa, DE_AA_FXAA);
    EXPECT_EQ(g.upscaler, DE_UPSCALE_NONE);
    EXPECT_FLOAT_EQ(g.render_scale, 2.0f, 0.0);
    /* Set through the API: written back to the cvar. */
    g.aa = DE_AA_NONE;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.aa"), "none");
    /* DENG-1118: smaa by cvar, and written back from the API. */
    set_cvar("r.aa", "smaa");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    g = de_renderer_get_settings(r);
    EXPECT_EQ(g.aa, DE_AA_SMAA);
    g.aa = DE_AA_FXAA;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.aa"), "fxaa");
    g.aa = DE_AA_SMAA;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.aa"), "smaa");
    g.aa = DE_AA_NONE;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.aa"), "none");
    /* DENG-1303: r.smaa_quality defaults to high; set by cvar and written back from the API. */
    EXPECT_STREQ(cvar_text("r.smaa_quality"), "high");
    EXPECT_EQ(g.smaa_quality, DE_SMAA_HIGH);
    set_cvar("r.smaa_quality", "low");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    g = de_renderer_get_settings(r);
    EXPECT_EQ(g.smaa_quality, DE_SMAA_LOW);
    g.smaa_quality = DE_SMAA_ULTRA;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.smaa_quality"), "ultra");
    g.smaa_quality = DE_SMAA_HIGH;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.smaa_quality"), "high");
    /* A temporal upscaler: the scale is clamped to 1 and written back. */
    set_cvar("r.upscaler", "taa");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(r).render_scale, 1.0f, 0.0);
    EXPECT_FLOAT_EQ(de_cvar_float(de_cvar_find("r.render_scale")), 1.0, 0.0);
}

/* DENG-1276: r.disabled_passes by cvar and by the API. */
TEST_F(renderer, settings_disabled_passes_cvar, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    ASSERT_TRUE(r->cvars.owner);
    EXPECT_EQ(de_cvar_int(de_cvar_find("r.disabled_passes")), 0);
    EXPECT_EQ(de_renderer_get_settings(r).disabled_passes, 0u);
    set_cvar("r.disabled_passes", "1");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_EQ(de_renderer_get_settings(r).disabled_passes, 1u);
    de_render_settings g = de_render_settings_preset_simple();
    de_renderer_set_settings(r, &g);
    EXPECT_EQ(de_cvar_int(de_cvar_find("r.disabled_passes")), (i64)DE_RENDER_PASS_OFF_ALL);
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_EQ(de_renderer_get_settings(r).disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
}

/* DENG-1311: r.render_path by cvar and by the API. */
TEST_F(renderer, settings_render_path_cvar, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    ASSERT_TRUE(r->cvars.owner);
    EXPECT_STREQ(cvar_text("r.render_path"), "deferred");
    EXPECT_EQ(de_renderer_get_settings(r).render_path, DE_RENDER_PATH_DEFERRED);
    set_cvar("r.render_path", "forward");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    de_render_settings g = de_renderer_get_settings(r);
    EXPECT_EQ(g.render_path, DE_RENDER_PATH_FORWARD);
    EXPECT_EQ(g.upscaler, DE_UPSCALE_NONE);
    EXPECT_EQ(g.disabled_passes, (u32)DE_RENDER_PASS_OFF_ALL);
    /* Through the API: written back to the cvar. */
    g.render_path = DE_RENDER_PATH_DEFERRED;
    de_renderer_set_settings(r, &g);
    EXPECT_STREQ(cvar_text("r.render_path"), "deferred");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_EQ(de_renderer_get_settings(r).render_path, DE_RENDER_PATH_DEFERRED);
}

/* DENG-1322: forward-path prewarm. `r.render_path` as a startup value (game.toml [cvars], or
 * "+r.render_path forward") makes de_renderer_create prewarm only what the forward path uses. The
 * device logs the name of every pipeline it makes (de__gpu_pipeline_log_name). */
static bool prewarm_has(rfx *f, const char *prefix) {
    for (u32 i = 0; de__gpu_pipeline_log_name(f->d, i) != NULL; ++i)
        if (strncmp(de__gpu_pipeline_log_name(f->d, i), prefix, strlen(prefix)) == 0)
            return true;
    return false;
}

static u32 prewarm_count(rfx *f) {
    u32 n = 0;
    while (de__gpu_pipeline_log_name(f->d, n) != NULL)
        ++n;
    return n;
}

/* The families the forward path never draws: the visibility buffer, screen-space AO, reflections
 * and GI, decals, subsurface scattering, ray tracing and the path tracer. */
static const char *const k_not_forward[] = {"vis ",   "cs_gi_",  "cs_ssgi", "cs_gtao", "cs_ssr",
                                            "cs_decal", "sss ",  "RT ",     "rt ",     "rt_",
                                            "cs_rt",   "restir",  "pt ",     "pt_",    "path ",
                                            /* DENG-1342 */
                                            "lighting deferred", "lighting clear split",
                                            "lighting cluster heatmap", "lighting shadow cascades",
                                            "lighting material records", "cs_contact"};

static void start_with_path(rfx *f, const char *path) {
    char a0[] = "test", a1[] = "+r.render_path", a2[16];
    snprintf(a2, sizeof a2, "%s", path);
    char *argv[] = {a0, a1, a2};
    ASSERT_EQ(de_cvar_apply_args(3, argv), DE_OK);
    start(f, DE_GPU_METAL, false);
    ASSERT_TRUE(de_renderer_stats(f->r)->create_pipelines > 0u);
    ASSERT_EQ((u64)prewarm_count(f), (u64)de_renderer_stats(f->r)->create_pipelines);
}

TEST_F(renderer, prewarm_forward_pipelines, rfx) {
    start_with_path(f, "forward");
    de_renderer *r = f->r;
    EXPECT_EQ(de_renderer_get_settings(r).render_path, DE_RENDER_PATH_FORWARD);
    const u32 forward_count = prewarm_count(f);
    printf("forward prewarm: %u pipelines\n", forward_count);
    for (u32 i = 0; i < forward_count; ++i) {
        const char *name = de__gpu_pipeline_log_name(f->d, i);
        EXPECT_TRUE(strcmp(name, "(unnamed)") != 0);
        for (u32 k = 0; k < sizeof k_not_forward / sizeof k_not_forward[0]; ++k)
            if (strncmp(name, k_not_forward[k], strlen(k_not_forward[k])) == 0)
            {
                snprintf(f->why, sizeof f->why, "pipeline \"%s\" is not a forward-path pipeline",
                         name);
                FAIL(f->why);
            }
    }
    /* What the forward path draws with is made. */
    EXPECT_TRUE(prewarm_has(f, "forward opaque depth"));
    EXPECT_TRUE(prewarm_has(f, "forward opaque"));
    EXPECT_TRUE(prewarm_has(f, "forward opaque finish")); /* DENG-1317: 30 -> 31 pipelines */
    EXPECT_TRUE(prewarm_has(f, "forward transparent"));
    EXPECT_TRUE(prewarm_has(f, "lighting lights fill"));
    EXPECT_TRUE(prewarm_has(f, "agx"));
    EXPECT_TRUE(prewarm_has(f, "output basic"));
    /* No vis-buffer, GI or RT pipeline, whichever device this is. */
    EXPECT_FALSE(prewarm_has(f, "vis "));
    EXPECT_FALSE(prewarm_has(f, "cs_gi_"));
    EXPECT_FALSE(prewarm_has(f, "cs_ssgi"));
    EXPECT_FALSE(prewarm_has(f, "RT refraction surface capture"));
    EXPECT_FALSE(prewarm_has(f, "rt_"));
    EXPECT_FALSE(prewarm_has(f, "restir"));
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_EQ(prewarm_count(f), forward_count); /* a forward frame makes none */

    /* A view that takes the deferred path makes the rest before its first frame. */
    de_render_settings g = de_renderer_get_settings(r);
    g.render_path = DE_RENDER_PATH_DEFERRED;
    de_renderer_set_settings(r, &g);
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_TRUE(prewarm_count(f) > forward_count);
    EXPECT_TRUE(prewarm_has(f, "vis cull instances"));
    EXPECT_TRUE(prewarm_has(f, "vis resolve clear"));
    EXPECT_TRUE(prewarm_has(f, "cs_gtao"));
    EXPECT_TRUE(prewarm_has(f, "cs_ssgi_trace"));
    EXPECT_TRUE(prewarm_has(f, "cs_gi_integrate"));
    EXPECT_TRUE(prewarm_has(f, "sss tiles"));
    EXPECT_TRUE(prewarm_has(f, "cs_decal"));
    /* DENG-1342: the deferred lighting kernels and the contact-shadow kernel. */
    EXPECT_TRUE(prewarm_has(f, "lighting deferred standard"));
    EXPECT_TRUE(prewarm_has(f, "lighting deferred standard b3"));
    EXPECT_TRUE(prewarm_has(f, "lighting clear split"));
    EXPECT_TRUE(prewarm_has(f, "lighting material records"));
    EXPECT_TRUE(prewarm_has(f, "cs_contact_shadows"));
    EXPECT_EQ((u64)prewarm_count(f), (u64)de_renderer_stats(r)->create_pipelines);
    set_cvar("r.render_path", "deferred");
}

/* DENG-1343: de_renderer_msaa_samples is the count in use on the active path, also on a renderer
 * started on the forward path (no vis-buffer state). */
TEST_F(renderer, msaa_samples_reported_on_forward_start, rfx) {
    f->msaa_samples = 4;
    start_with_path(f, "forward");
    EXPECT_EQ(de_renderer_get_settings(f->r).render_path, DE_RENDER_PATH_FORWARD);
    EXPECT_EQ(de_renderer_msaa_samples(f->r), de__renderer_msaa_clamp(4, de_gpu_get_caps(f->d)));
    EXPECT_EQ(de_renderer_msaa_samples(NULL), 1u);
}
TEST_F(renderer, msaa_samples_forward_start_off, rfx) {
    start_with_path(f, "forward"); /* no MSAA requested */
    EXPECT_EQ(de_renderer_msaa_samples(f->r), 1u);
}

/* The default path is unchanged: the visibility buffer and the deferred effects are prewarmed at
 * create, in the same count as the forward renderer has after its first deferred frame. */
TEST_F(renderer, prewarm_deferred_pipelines, rfx) {
    start_with_path(f, "deferred");
    EXPECT_EQ(de_renderer_get_settings(f->r).render_path, DE_RENDER_PATH_DEFERRED);
    EXPECT_TRUE(prewarm_has(f, "vis cull instances"));
    EXPECT_TRUE(prewarm_has(f, "vis resolve standard 0"));
    EXPECT_TRUE(prewarm_has(f, "cs_gtao"));
    EXPECT_TRUE(prewarm_has(f, "cs_ssr_trace"));
    EXPECT_TRUE(prewarm_has(f, "sss tiles"));
    EXPECT_TRUE(prewarm_has(f, "forward opaque"));
    EXPECT_TRUE(prewarm_has(f, "lighting deferred standard"));
    EXPECT_TRUE(prewarm_has(f, "lighting shadow cascades"));
    EXPECT_TRUE(prewarm_has(f, "cs_contact_shadows"));
    printf("deferred prewarm: %u pipelines\n", prewarm_count(f));
}

/* DENG-1114: r.anisotropy by cvar and by the API, and the material sampler rebuild. */
TEST_F(renderer, settings_anisotropy_cvar, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    ASSERT_TRUE(r->cvars.owner);
    EXPECT_FLOAT_EQ(de_cvar_float(de_cvar_find("r.anisotropy")), 1.0, 0.0);
    EXPECT_FLOAT_EQ(de__render_material_aniso(r), 1.0f, 0.0);
    set_cvar("r.anisotropy", "4");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(r).max_anisotropy, 4.0f, 0.0);
    EXPECT_FLOAT_EQ(de__render_material_aniso(r), 4.0f, 0.0);
    /* Through the API: clamped and written back to the cvar. */
    de_render_settings g = de_renderer_get_settings(r);
    g.max_anisotropy = 100.0f;
    de_renderer_set_settings(r, &g);
    EXPECT_FLOAT_EQ(de_cvar_float(de_cvar_find("r.anisotropy")), 16.0, 0.0);
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_FLOAT_EQ(de__render_material_aniso(r), 16.0f, 0.0);

    /* The sampler follows the value: kept while equal, replaced when it changes. */
    de_gpu_sampler smp = {0};
    u32 bindless = 0;
    f32 applied = 0.0f;
    ASSERT_TRUE(de__material_sampler_sync(r->dev, 1.0f, &smp, &bindless, &applied));
    ASSERT_TRUE(DE_HANDLE_VALID(smp));
    const de_gpu_sampler first = smp;
    ASSERT_TRUE(de__material_sampler_sync(r->dev, 1.0f, &smp, &bindless, &applied));
    EXPECT_EQ(smp.id, first.id);
    ASSERT_TRUE(de__material_sampler_sync(r->dev, 8.0f, &smp, &bindless, &applied));
    EXPECT_TRUE(DE_HANDLE_VALID(smp));
    EXPECT_NE(smp.id, first.id);
    EXPECT_FLOAT_EQ(applied, 8.0f, 0.0);
    de_gpu_sampler_destroy(r->dev, smp);
}

TEST_F(renderer, cvars_apply, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    ASSERT_TRUE(r->cvars.owner);
    const de_render_settings start_s = de_renderer_get_settings(r);
    EXPECT_STREQ(cvar_text("r.quality"), "auto");
    EXPECT_STREQ(cvar_text("r.shadow_quality"),
                 start_s.shadows == DE_QUALITY_HIGH ? "high" : "medium"); /* written back */

    /* A preset by cvar: applied at the next frame, not before. */
    set_cvar("r.quality", "low");
    EXPECT_TRUE(same(de_renderer_get_settings(r), start_s));
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_TRUE(
        same(de_renderer_get_settings(r), de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW)));
    EXPECT_TRUE(same(r->frame, de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW)));
    EXPECT_STREQ(cvar_text("r.shadow_quality"), "low");

    /* One effect changed under a preset: Custom, and r.quality says so. */
    set_cvar("r.shadow_quality", "ultra");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    de_render_settings g = de_renderer_get_settings(r);
    EXPECT_EQ(g.shadows, DE_QUALITY_ULTRA);
    EXPECT_EQ(g.ao, DE_QUALITY_LOW);
    EXPECT_FALSE(de_render_settings_is_preset(&g));
    EXPECT_STREQ(cvar_text("r.quality"), "custom");

    /* Back to the preset's value: the preset is named again. */
    set_cvar("r.shadow_quality", "low");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_STREQ(cvar_text("r.quality"), "low");

    /* Custom values stay custom; render scale by cvar. */
    set_cvar("r.render_scale", "0.5");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    g = de_renderer_get_settings(r);
    EXPECT_FLOAT_EQ(g.render_scale, 0.5f, 0.0);
    EXPECT_STREQ(cvar_text("r.quality"), "custom");
    set_cvar("r.path_max_bounces", "12");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_EQ(de_renderer_get_settings(r).path_max_bounces, 12u);

    /* RT effects and the RT tier on a device without ray tracing: clamped, and written back. */
    set_cvar("r.rt_shadows", "1");
    set_cvar("r.tier", "rt");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    g = de_renderer_get_settings(r);
    EXPECT_EQ(g.tier, DE_TIER_BASE);
    EXPECT_FALSE(g.rt_shadows);
    EXPECT_EQ(de_cvar_bool(de_cvar_find("r.rt_shadows")), false);
    EXPECT_STREQ(cvar_text("r.tier"), "rt"); /* the selection stays */

    /* A preset selection replaces custom values. */
    set_cvar("r.quality", "high");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_TRUE(same(de_renderer_get_settings(r),
                     de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH)));
    EXPECT_STREQ(cvar_text("r.shadow_quality"), "high");
    EXPECT_FLOAT_EQ(de_cvar_float(de_cvar_find("r.render_scale")), 1.0, 0.0);

    /* Only the first renderer owns the cvars. */
    de_renderer *other = NULL;
    ASSERT_EQ(
        de_renderer_create(&(de_renderer_desc){.device = f->d, .allocator = &f->alloc}, &other),
        DE_OK);
    EXPECT_FALSE(other->cvars.owner);
    const de_render_settings other_s = de_renderer_get_settings(other);
    set_cvar("r.quality", "ultra");
    ASSERT_EQ(de_renderer_render_frame(other), DE_OK);
    EXPECT_TRUE(same(de_renderer_get_settings(other), other_s));
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_TRUE(same(de_renderer_get_settings(r),
                     de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_ULTRA)));
    de_renderer_destroy(other);

    /* Created with the cvars set: the renderer starts from them. */
    de_renderer_destroy(f->r);
    f->r = NULL;
    set_cvar("r.tier", "base");
    set_cvar("r.quality", "custom");
    set_cvar("r.gi_quality", "off");
    ASSERT_EQ(
        de_renderer_create(&(de_renderer_desc){.device = f->d, .allocator = &f->alloc}, &f->r),
        DE_OK);
    EXPECT_TRUE(f->r->cvars.owner);
    g = de_renderer_get_settings(f->r);
    EXPECT_EQ(g.gi, DE_QUALITY_OFF);
    EXPECT_EQ(g.shadows, DE_QUALITY_ULTRA); /* from the "ultra" preset written back above */
    EXPECT_FALSE(de_render_settings_is_preset(&g));
}

/* ---- Frame loop ------------------------------------------------------------------------------ */

#define WARMUP_FRAMES   10u
#define MEASURED_FRAMES 100u

static void run_frame_loop(rfx *f, de_gpu_backend b) {
    start(f, b, true);
    de_renderer *r = f->r;
    r->clear_color[0] = 0.25f;
    r->clear_color[1] = 0.5f;
    r->clear_color[2] = 0.75f;
    r->clear_color[3] = 1.0f;
    /* Warm-up: pools, the graph's size hints, the first log line of each thread. */
    for (u32 i = 0; i < WARMUP_FRAMES; ++i) {
        ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
        de_asset_system_update(f->assets, NULL);
    }
    de_alloc_guard guard = {0};
    /* The Metal driver and the Objective-C runtime call malloc inside Apple's frameworks for each
     * command buffer and encoder; the engine itself must not allocate. */
    if (b == DE_GPU_METAL)
        de_alloc_guard_allow(&guard, DE_ALLOC_GUARD_TAG_RAW);
    const de_tracking_stats before = de_tracking_allocator_stats(&f->track);
    const de_tracking_stats dev_before = de_tracking_allocator_stats(&f->dev_track);
    de_alloc_guard_begin(&guard);
    de_result res = DE_OK;
    for (u32 i = 0; i < MEASURED_FRAMES && res == DE_OK; ++i) {
        res = de_renderer_render_frame(r);
        de_asset_system_update(f->assets, NULL);
    }
    de_alloc_guard_end(&guard);
    ASSERT_EQ(res, DE_OK);
    printf("%u frames: %llu engine frees, %llu allowed raw allocations, raw counted: %s\n",
           MEASURED_FRAMES, (unsigned long long)guard.engine_frees,
           (unsigned long long)guard.allowed_allocs, de_alloc_guard_counts_raw() ? "yes" : "no");
    DE_ALLOC_GUARD_ASSERT_ZERO(&guard);
    const de_tracking_stats after = de_tracking_allocator_stats(&f->track);
    const de_tracking_stats dev_after = de_tracking_allocator_stats(&f->dev_track);
    EXPECT_EQ(after.alloc_count, before.alloc_count);
    EXPECT_EQ(after.realloc_count, before.realloc_count);
    EXPECT_EQ(dev_after.alloc_count, dev_before.alloc_count);
    EXPECT_EQ(dev_after.realloc_count, dev_before.realloc_count);
    u64 frames = 0;
    (void)de__renderer_frame_fence(r, &frames);
    EXPECT_EQ(frames, (u64)(WARMUP_FRAMES + MEASURED_FRAMES));

    /* The target holds the clear colour (read back on real devices). */
    if (b == DE_GPU_NULL)
        return;
    const de_gpu_texture target = de__renderer_offscreen(r);
    const u32 pitch = DE__RENDER_OFFSCREEN_WIDTH * 4u; /* a multiple of 256 */
    de_gpu_buffer rb = de_gpu_buffer_create(
        f->d, &(de_gpu_buffer_desc){.size = (u64)pitch * DE__RENDER_OFFSCREEN_HEIGHT,
                                    .usage = DE_USAGE_COPY_DST,
                                    .memory = DE_MEM_READBACK,
                                    .name = "renderer readback"});
    ASSERT_TRUE(DE_HANDLE_VALID(rb));
    de_gpu_cmd *c = de_gpu_cmd_begin(f->d, DE_QUEUE_GRAPHICS, "readback");
    ASSERT_TRUE(c != NULL);
    de_gpu_cmd_copy_texture_to_buffer(c, rb, 0, pitch, target, 0, 0); /* left in COPY_SRC */
    const de_gpu_fence fence = de_gpu_fence_create(f->d, 0);
    ASSERT_TRUE(DE_HANDLE_VALID(fence));
    const de_gpu_submit s = {.cmds = &c, .cmd_count = 1, .signal = fence, .signal_value = 1};
    ASSERT_EQ(de_gpu_queue_submit(f->d, DE_QUEUE_GRAPHICS, &s), DE_OK);
    ASSERT_EQ(de_gpu_fence_wait(f->d, fence, 1, WAIT_NS), DE_OK);
    const u8 *px = (const u8 *)de_gpu_buffer_map(f->d, rb);
    ASSERT_TRUE(px != NULL);
    const u8 want[4] = {64, 128, 191, 255};
    u32 bad = 0;
    const u32 xs[] = {0, DE__RENDER_OFFSCREEN_WIDTH / 2, DE__RENDER_OFFSCREEN_WIDTH - 1};
    const u32 ys[] = {0, DE__RENDER_OFFSCREEN_HEIGHT / 2, DE__RENDER_OFFSCREEN_HEIGHT - 1};
    for (u32 yi = 0; yi < 3; ++yi)
        for (u32 xi = 0; xi < 3; ++xi)
            for (u32 k = 0; k < 4; ++k) {
                const int got = px[(size_t)ys[yi] * pitch + (size_t)xs[xi] * 4u + k];
                if (abs(got - (int)want[k]) > 1)
                    ++bad;
            }
    EXPECT_EQ(bad, 0u);
    de_gpu_buffer_destroy(f->d, rb);
    de_gpu_fence_destroy(f->d, fence);
}

TEST_F(renderer, frame_loop_no_heap_null, rfx) {
    run_frame_loop(f, DE_GPU_NULL);
}

TEST_F(renderer, frame_loop_no_heap_metal, rfx) {
    run_frame_loop(f, DE_GPU_METAL);
}

/* ---------- DENG-1280: the dynamic-resolution controller ---------- */

/* A synthetic GPU: frame time = fixed + var * scale^2 (ms), as the controller models it. */
static f32 dr_time(f32 fixed, f32 var, f32 scale) {
    return fixed + var * scale * scale;
}

/* Runs `frames` frames of the trace; returns the scale after them. `scales` (optional) gets every
 * frame's scale. */
static f32 dr_run(de__dynres *d, f32 target, f32 mn, f32 mx, f32 fixed, f32 var, u32 frames,
                  f32 *scales) {
    f32 sc = de__dynres_scale(d, mn, mx);
    for (u32 i = 0; i < frames; ++i) {
        de__dynres_update(d, target, mn, mx, dr_time(fixed, var, sc));
        sc = de__dynres_scale(d, mn, mx);
        if (scales)
            scales[i] = sc;
    }
    return sc;
}

TEST(renderer, dynres_converges) {
    /* 28 ms at scale 1 (fixed 4 + var 24); a 16.6 ms target settles near sqrt((16.6-4)/24). */
    de__dynres d = {0};
    f32 scales[120];
    const f32 sc = dr_run(&d, 16.6f, 0.5f, 1.0f, 4.0f, 24.0f, 120, scales);
    const f32 t = dr_time(4.0f, 24.0f, sc);
    EXPECT_TRUE(t <= 16.6f);
    EXPECT_TRUE(t >= 16.6f * 0.85f);
    EXPECT_TRUE(sc >= 0.5f && sc < 1.0f);
    /* Within 30 frames it is already within a step or two of where it ends. */
    EXPECT_TRUE(fabsf(scales[29] - sc) <= 2.0f / 32.0f + 1e-5f);
    /* The scale is on the 1/32 grid. */
    EXPECT_FLOAT_EQ(sc * 32.0f, floorf(sc * 32.0f + 0.5f), 1e-3);
}

TEST(renderer, dynres_steady_load_no_oscillation) {
    for (u32 k = 0; k < 6; ++k) {
        const f32 fixed = 1.0f + (f32)k, var = 10.0f + 6.0f * (f32)k;
        de__dynres d = {0};
        f32 scales[300];
        dr_run(&d, 16.6f, 0.4f, 1.0f, fixed, var, 300, scales);
        /* After warm-up the scale changes by at most one step between frames, never reverses, and
         * is constant for the last 100 frames. */
        u32 reversals = 0;
        for (u32 i = 100; i < 300; ++i) {
            const f32 dl = scales[i] - scales[i - 1];
            EXPECT_TRUE(fabsf(dl) <= 1.0f / 32.0f + 1e-5f);
            if (i > 100 && dl * (scales[i - 1] - scales[i - 2]) < 0.0f)
                ++reversals;
        }
        EXPECT_EQ(reversals, 0u);
        EXPECT_FLOAT_EQ(scales[299], scales[200], 0.0);
    }
}

TEST(renderer, dynres_hysteresis) {
    /* A frame time a little under the target does not raise the scale; a frame well under does,
     * one step at a time and only after the hold. */
    de__dynres d = {0};
    de__dynres_update(&d, 16.0f, 0.5f, 1.0f, 20.0f);
    const f32 low = de__dynres_scale(&d, 0.5f, 1.0f);
    EXPECT_TRUE(low < 1.0f);
    /* 0.95 of the target (in the dead band): the scale does not move for 200 frames. Feed times
     * that already include the model so the filters stay at 0.95 of the target. */
    f32 sc = low;
    for (u32 i = 0; i < 200; ++i) {
        de__dynres_update(&d, 16.0f, 0.5f, 1.0f, 15.2f);
        sc = de__dynres_scale(&d, 0.5f, 1.0f);
    }
    EXPECT_TRUE(sc <= low + 1e-5f);
    /* Far under the target: it rises, one step per change. */
    f32 prev = sc;
    for (u32 i = 0; i < 100; ++i) {
        de__dynres_update(&d, 16.0f, 0.5f, 1.0f, 6.0f);
        sc = de__dynres_scale(&d, 0.5f, 1.0f);
        EXPECT_TRUE(sc - prev <= 1.0f / 32.0f + 1e-5f);
        EXPECT_TRUE(sc >= prev - 1e-5f);
        prev = sc;
    }
    EXPECT_TRUE(sc > low);
}

/* DENG-1292: seed, hold and release. */
TEST(renderer, dynres_seed_starts_at_the_scale) {
    de__dynres d = {0};
    /* Before the controller starts: it starts at the seed (a step: 0.75 = 24/32). */
    de__dynres_seed(&d, 0.75f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 0.75f, 0.0);
    /* Clamped to the limits and rounded to a step; bad values are ignored. */
    de__dynres_reset(&d);
    de__dynres_seed(&d, 0.1f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 0.5f, 0.0);
    de__dynres_reset(&d);
    de__dynres_seed(&d, 4.0f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 1.0f, 0.0);
    de__dynres_reset(&d);
    de__dynres_seed(&d, 0.0f, 0.5f, 1.0f);
    de__dynres_seed(&d, -1.0f, 0.5f, 1.0f);
    de__dynres_seed(&d, NAN, 0.5f, 1.0f);
    EXPECT_FALSE(d.active);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 1.0f, 0.0); /* the default start */
    /* A seeded controller then adapts: a fast GPU walks it up from the seed, one step at a time. */
    de__dynres_reset(&d);
    de__dynres_seed(&d, 0.5f, 0.5f, 1.0f);
    f32 sc = de__dynres_scale(&d, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(sc, 0.5f, 0.0);
    sc = dr_run(&d, 16.6f, 0.5f, 1.0f, 0.5f, 1.0f, 200, NULL);
    EXPECT_FLOAT_EQ(sc, 1.0f, 0.0);
    /* A running controller moves to the seed at once, keeps its filters and settles. */
    de__dynres_reset(&d);
    (void)dr_run(&d, 16.6f, 0.5f, 1.0f, 4.0f, 24.0f, 60, NULL);
    const f32 ema = d.ema_ms;
    const u32 n = d.ring_n;
    de__dynres_seed(&d, 0.9f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 29.0f / 32.0f, 0.0);
    EXPECT_EQ(d.ring_n, n);
    EXPECT_TRUE(d.ema_ms > 0.0f && ema > 0.0f);
    EXPECT_EQ(d.wait, (u32)DE__DYNRES_SETTLE);
}

TEST(renderer, dynres_hold_and_release) {
    de__dynres d = {0};
    /* Hold the scale the controller has reached, under a load that would move it. */
    f32 sc = dr_run(&d, 16.6f, 0.5f, 1.0f, 4.0f, 24.0f, 120, NULL);
    EXPECT_TRUE(sc < 1.0f);
    de__dynres_hold(&d, true, 0.5f, 1.0f);
    EXPECT_TRUE(d.hold);
    const f32 held = sc;
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.5f, 1.0f, 40.0f, 200.0f, 100, NULL), held, 0.0); /* slow */
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.5f, 1.0f, 0.5f, 1.0f, 100, NULL), held, 0.0);    /* fast */
    /* The filters kept following the timings: no reset (the scale and the samples are still there). */
    EXPECT_TRUE(d.active);
    EXPECT_EQ(d.ring_n, (u32)DE__DYNRES_WINDOW);
    /* Release: the controller adapts again from where it was held (a fast GPU: it rises). */
    de__dynres_hold(&d, false, 0.5f, 1.0f);
    EXPECT_FALSE(d.hold);
    EXPECT_TRUE(dr_run(&d, 16.6f, 0.5f, 1.0f, 0.5f, 1.0f, 200, NULL) > held);
    /* Hold at a given scale: seed, then hold. Holding before the start starts at the maximum. */
    de__dynres_reset(&d);
    de__dynres_hold(&d, true, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 1.0f, 0.0);
    de__dynres_seed(&d, 0.625f, 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.5f, 1.0f, 40.0f, 200.0f, 100, NULL), 0.625f, 0.0);
    EXPECT_TRUE(d.hold); /* a seed does not release it */
    /* A reset (the old behaviour of a target of 0) forgets the hold in the controller. */
    de__dynres_reset(&d);
    EXPECT_FALSE(d.hold);
}

TEST(renderer, dynres_clamps) {
    /* Never below the minimum, however slow the GPU. */
    de__dynres d = {0};
    const f32 floor_scale = dr_run(&d, 16.6f, 0.6f, 1.0f, 40.0f, 200.0f, 200, NULL);
    EXPECT_TRUE(floor_scale >= 0.6f && floor_scale < 0.6f + 1.0f / 32.0f); /* the next step up */
    /* Never above the configured scale, however fast. */
    de__dynres_reset(&d);
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.5f, 0.8f, 0.5f, 1.0f, 200, NULL), 0.8f, 0.0);
    /* A minimum above the maximum collapses to the maximum. */
    de__dynres_reset(&d);
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.9f, 0.7f, 40.0f, 200.0f, 50, NULL), 0.7f, 0.0);
    /* Supersampling range (render_scale above 1) is allowed as the maximum. */
    de__dynres_reset(&d);
    EXPECT_FLOAT_EQ(dr_run(&d, 16.6f, 0.5f, 2.0f, 0.5f, 1.0f, 10, NULL), 2.0f, 0.0);
    /* Bad samples are ignored. */
    de__dynres_reset(&d);
    const f32 s0 = de__dynres_scale(&d, 0.5f, 1.0f);
    de__dynres_update(&d, 16.6f, 0.5f, 1.0f, 0.0f);
    de__dynres_update(&d, 16.6f, 0.5f, 1.0f, -3.0f);
    de__dynres_update(&d, 16.6f, 0.5f, 1.0f, NAN);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), s0, 0.0);
}

TEST(renderer, dynres_off_at_zero) {
    /* Target 0 feeds nothing: the controller never leaves the configured scale. */
    de__dynres d = {0};
    for (u32 i = 0; i < 50; ++i)
        de__dynres_update(&d, 0.0f, 0.5f, 1.0f, 90.0f);
    EXPECT_FLOAT_EQ(de__dynres_scale(&d, 0.5f, 1.0f), 1.0f, 0.0);
    /* The default settings are off, with the minimum at 0.5, and clamp keeps both. */
    const de_gpu_caps caps = base_caps(0x10DEu, 0x1C03u, "NVIDIA GeForce GTX 1060");
    for (u32 t = 0; t <= (u32)DE_TIER_RT; ++t)
        for (u32 q = 0; q <= (u32)DE_QUALITY_ULTRA; ++q) {
            const de_render_settings p = de_render_settings_preset((de_tier)t, (de_quality)q);
            EXPECT_FLOAT_EQ(p.dynamic_res_target_ms, 0.0f, 0.0);
            EXPECT_FLOAT_EQ(p.dynamic_res_min_scale, 0.5f, 0.0);
        }
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.dynamic_res_min_scale = 0.1f;
    EXPECT_FLOAT_EQ(clamped(&caps, s).dynamic_res_min_scale, 0.33f, 0.0);
    s.dynamic_res_min_scale = 7.0f;
    EXPECT_FLOAT_EQ(clamped(&caps, s).dynamic_res_min_scale, 1.0f, 0.0);
    s.dynamic_res_min_scale = NAN;
    EXPECT_FLOAT_EQ(clamped(&caps, s).dynamic_res_min_scale, 0.5f, 0.0);
    de_render_settings a = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    de_render_settings b = a;
    b.dynamic_res_min_scale = 0.6f;
    EXPECT_FALSE(de__render_settings_equal(&a, &b));
    EXPECT_FALSE(de_render_settings_is_preset(&b));
}

/* The per-view target survives (Games, PFL-213), the cvar sets the renderer-wide one and the
 * frame's stats show the scale only while a view runs the controller. */
TEST_F(renderer, dynres_per_view_value_kept, rfx) {
    start(f, DE_GPU_NULL, false);
    de_renderer *r = f->r;
    const de_view v = de_renderer_main_view(r);
    de_render_settings s = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_HIGH);
    s.dynamic_res_target_ms = 16.6f;
    s.dynamic_res_min_scale = 0.6f;
    de_view_set_settings(r, v, &s);
    de_render_settings g = de_view_get_settings(r, v);
    EXPECT_FLOAT_EQ(g.dynamic_res_target_ms, 16.6f, 0.0);
    EXPECT_FLOAT_EQ(g.dynamic_res_min_scale, 0.6f, 0.0);
    /* The renderer's own target stays off. */
    EXPECT_FLOAT_EQ(de_renderer_get_settings(r).dynamic_res_target_ms, 0.0f, 0.0);
    /* After frames it is still there (nothing zeroes it). */
    for (u32 i = 0; i < 4; ++i)
        ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    g = de_view_get_settings(r, v);
    EXPECT_FLOAT_EQ(g.dynamic_res_target_ms, 16.6f, 0.0);
    /* A view that follows the renderer takes the renderer's target. */
    de_view_set_settings(r, v, NULL);
    EXPECT_FLOAT_EQ(de_view_get_settings(r, v).dynamic_res_target_ms, 0.0f, 0.0);
    de_render_settings rs = de_renderer_get_settings(r);
    rs.dynamic_res_target_ms = 8.3f;
    de_renderer_set_settings(r, &rs);
    EXPECT_FLOAT_EQ(de_view_get_settings(r, v).dynamic_res_target_ms, 8.3f, 1e-6);
    /* The cvars. */
    set_cvar("r.dynamic_res_min_scale", "0.4");
    set_cvar("r.dynamic_res_target_ms", "12");
    ASSERT_EQ(de_renderer_render_frame(r), DE_OK);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(r).dynamic_res_target_ms, 12.0f, 1e-6);
    EXPECT_FLOAT_EQ(de_renderer_get_settings(r).dynamic_res_min_scale, 0.4f, 1e-6);
}
