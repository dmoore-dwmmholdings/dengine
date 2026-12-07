/*
 * renderer_internal.h: the de_renderer object and the settings internals (SPEC §12.8, §3.3;
 * DENG-174). Internal to de_render; include as "render/renderer_internal.h".
 *
 * renderer.c: create / destroy / attach / the frame skeleton. settings.c: the preset tables, the
 * clamp to the device caps, the caps-only auto selection and the r.* cvars.
 *
 * One frame (de_renderer_render_frame), in this order:
 *   1. wait until the frame that used this frame's slot (frame N - frames_in_flight) is done on
 *      the GPU (the frame fence), then reset that slot's arena: nothing touches per-frame storage
 *      before this;
 *   2. apply settings (a de_renderer_set_settings request and cvar changes);
 *   3. (DENG-176) the main-thread part, de__renderer_kick_prepare: de_render_uploader_flush (the
 *      copy-queue list of this frame's uploads), then de_render_uploader_acquire_submit (their
 *      acquire barriers on a graphics list of their own, waiting for the uploader's fence, so
 *      they precede every graph of the frame in queue order), and the window's size. The host
 *      path runs it on the main thread at the kick (de__render_extract_and_kick), before the
 *      frame goes to the render thread; a direct call of de_renderer_render_frame runs it here;
 *   4. resize the swapchain when the window's size changed, then acquire the swapchain image
 *      (or take the offscreen target);
 *   5. + 6. (DENG-176) de__views_render (src/render/views.c): every view's graph, then the
 *      output graph (clear + composite into the target), each compiled and executed through the
 *      render graph; then an empty graphics submit signals the frame fence with N + 1; present.
 */
#ifndef DE_RENDER_RENDERER_INTERNAL_H
#define DE_RENDER_RENDERER_INTERNAL_H

#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_gpu.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_render.h>
#include "asset/asset_internal.h"
#include "platform/de_atomic.h"

DE_EXTERN_C_BEGIN

typedef struct de_rg de_rg;
typedef struct de_render_uploader de_render_uploader;

/** Most frames in flight (de_renderer_desc.frames_in_flight is clamped to 2..this). */
#define DE__RENDER_MAX_FRAMES_IN_FLIGHT 3u
/** Graphics command lists the renderer reserves at create (de_gpu_cmd_reserve). The pool only
 * recycles a list once the RHI has seen its work complete, which can lag the frame fence by a few
 * frames when the CPU is busy; a pool this deep keeps the frame loop from growing it. */
#define DE__RENDER_CMD_PRIME (2u * DE__RENDER_MAX_FRAMES_IN_FLIGHT + 2u)
/** Address space reserved per frame arena. */
#define DE__RENDER_FRAME_ARENA_RESERVE ((size_t)256 << 20)
/** Size and format of the offscreen target of a renderer without a window. */
#define DE__RENDER_OFFSCREEN_WIDTH  1280u
#define DE__RENDER_OFFSCREEN_HEIGHT 720u
#define DE__RENDER_OFFSCREEN_FORMAT DE_FMT_RGBA8_UNORM
/** The access the offscreen target is left in at the end of a frame (its "present"): readable
 * by a copy (screenshots, golden images, tests). */
#define DE__RENDER_OFFSCREEN_FINAL_ACCESS DE_ACCESS_COPY_SRC
/** How long a frame waits for the GPU before it fails with DE_ERR_TIMEOUT. */
#define DE__RENDER_FENCE_TIMEOUT_NS (10ull * 1000000000ull)

/* ---------- Cvars (settings.c) ---------- */

/** Selections of `r.tier`. */
typedef enum de__render_tier_sel {
    DE__RENDER_TIER_AUTO,
    DE__RENDER_TIER_SEL_BASE,
    DE__RENDER_TIER_SEL_RT,
    DE__RENDER_TIER_SEL_COUNT
} de__render_tier_sel;

/** Selections of `r.quality`: auto, then DE_QUALITY_LOW..ULTRA at 1..4, then custom. */
typedef enum de__render_quality_sel {
    DE__RENDER_QUALITY_AUTO = 0,
    DE__RENDER_QUALITY_CUSTOM = 5,
    DE__RENDER_QUALITY_SEL_COUNT
} de__render_quality_sel;

/** The r.* cvars, in this order. */
typedef enum de__render_cvar_id {
    DE__RCV_TIER,
    DE__RCV_QUALITY,
    DE__RCV_SHADOWS,
    DE__RCV_AO,
    DE__RCV_REFLECTIONS,
    DE__RCV_GI,
    DE__RCV_VOLUMETRICS,
    DE__RCV_SSS,
    DE__RCV_RT_SHADOWS,
    DE__RCV_RT_AO,
    DE__RCV_RT_REFLECTIONS,
    DE__RCV_RT_GI,
    DE__RCV_RT_REFRACTION,
    DE__RCV_UPSCALER,
    DE__RCV_RENDER_SCALE,
    DE__RCV_DYN_RES_MS,
    DE__RCV_DYN_RES_MIN, /**< r.dynamic_res_min_scale (DENG-1280) */
    DE__RCV_PATH_TRACER,
    DE__RCV_PATH_BOUNCES,
    DE__RCV_GI_MODE,
    DE__RCV_AA, /**< r.aa (DENG-1113) */
    DE__RCV_SMAA_QUALITY, /**< r.smaa_quality (DENG-1303) */
    DE__RCV_ANISOTROPY, /**< r.anisotropy (DENG-1114) */
    DE__RCV_DISABLED_PASSES, /**< r.disabled_passes (DENG-1276) */
    DE__RCV_RENDER_PATH,     /**< r.render_path (DENG-1311) */
    DE__RCV_COUNT
} de__render_cvar_id;

/** The values of the r.* cvars as numbers (enums as indices, bools 0/1), for change checks. */
typedef struct de__render_cvar_snapshot {
    f64 v[DE__RCV_COUNT];
} de__render_cvar_snapshot;

/** The cvar side of a renderer. */
typedef struct de__render_cvars {
    de_cvar handle[DE__RCV_COUNT];
    bool owner; /**< this renderer reads and writes the cvars (the first renderer created) */
    de__render_cvar_snapshot seen; /**< values as of the last sync */
} de__render_cvars;

/* ---------- The renderer ---------- */

/** DENG-1265: the MSAA sample count of de_renderer_desc.msaa_samples `want` on a device of
 * `caps`: 1 (off), 2 or 4 (3 counts as 2, more than 4 as 4; halved until the device supports it;
 * 1 without mesh shaders, which the coverage pass needs). */
u32 de__renderer_msaa_clamp(u32 want, const de_gpu_caps *caps);

struct de_renderer {
    const de_allocator *alloc;
    de_gpu_device *dev;
    de_asset_system *assets;
    de__asset_destroy_observer asset_destroy;
    de_type_registry *types;
    de_world *world; /**< de_renderer_attach */
    de_log_category log;
    u32 frames_in_flight;
    bool hdr_output;
    u32 msaa_samples; /**< DENG-1265: de_renderer_desc.msaa_samples clamped to the device (1 = off) */
    /** DENG-1322: the renderer started on the forward path (r.render_path), so it made no vis-buffer,
     * screen-space AO, reflection or GI pipeline. They are made by de__renderer_prepare_deferred
     * before the first frame of a view that does not take the forward path. */
    bool prewarm_forward;
    /** DENG-1317: a bit per material model id that has a forward hook (de_material_model_set_forward;
     * main thread writes, the render thread reads). */
    de_atomic_u32 forward_hooks;
    /** DENG-1317: set (render thread) when a forward view fell back to deferred for a model it
     * cannot shade; de__renderer_prepare_deferred then makes the deferred pipelines. */
    de_atomic_u32 forward_fallback;

    de_gpu_caps caps;          /**< a copy (pure functions take it) */
    de_gpu_tier_report report; /**< de_gpu_evaluate_tier of `caps` */

    /* Settings: `settings` is written by de_renderer_set_settings (any time) and by the cvar
     * sync (frame start), under `lock`; `frame` is the copy one frame renders with. */
    de_mutex lock;
    de_render_settings settings;
    de_render_settings frame;
    de__render_cvars cvars;

    /* GPU uploads of the render asset types (NULL without an asset system). */
    de_render_uploader *uploader;

    /* Frames. */
    de_gpu_fence frame_fence; /**< frame N signals N + 1 */
    u64 frame_index;          /**< frames submitted */
    u64 start_ns;             /**< de_time_now_ns() at creation: the material graph time input */
    de_arena *arenas[DE__RENDER_MAX_FRAMES_IN_FLIGHT];
    de_rg *graph;

    /* Output: a swapchain, or an offscreen target. */
    de_window window;
    de_gpu_swapchain swapchain;
    de_gpu_texture offscreen;
    f32 clear_color[4];

    de_render_stats stats;
    de_forward_participant_desc forward_participants[16];
    u32 forward_participant_count, forward_item_capacity;

    /* DENG-175: the render world, the Extract systems and the render thread (world/render_world.h);
     * NULL until de_renderer_attach. */
    struct de__render_world *render_world;

    /* DENG-176: the views and the per-view frame pipeline (views_internal.h). */
    struct de__views *views;
    struct de__denoise *denoise; /* S17 shared per-view signal histories */
    struct de__pt *pt;           /* S17 progressive path tracing */
    struct de__fog_stage *fog;   /* DENG-861: the froxel fog and its "fog" view stage */
    struct de__decal *decal;     /* DENG-1214: DeDecal projection and its "decal" view stage */
    struct de__probes *probes;
    struct de__ssr *ssr;
    struct de__irradiance *irradiance;
    struct de__ssgi *ssgi;
    struct de__csm *csm;
    struct de__shadow_atlas *shadow_atlas;
    struct de__gtao *gtao;
    struct de__rtao *rtao;
    struct de__rt_gi *rt_gi;
    struct de__rt_reflections *rt_reflections;
    struct de__rt_refraction *rt_refraction;
    struct de__contact *contact;
    /** The window's drawable size, sampled on the main thread (de__renderer_kick_prepare; under
     * `lock`), and the size the swapchain was last made or resized for (render thread). */
    u32 window_w, window_h;
    u32 swapchain_w, swapchain_h;

    /* DENG-177: the GPU scene (scene/gpu_scene.h); made by de_renderer_create, driven by the
     * per-view frame (DENG-176). */
    struct de__gpu_scene *gpu_scene;
    struct de__rt_scene *rt_scene; /* DENG-44, only the RT tier owns native AS */
    struct de__restir_di *restir_di;
    struct de__rt_shadows *rt_shadows; /* DENG-45, prewarmed effect pipelines survive toggles */

    /* DENG-298: the material model registry (materials/material_models.h): the built-in ids and
     * de_material_model_register's game models; made before the views (the vis resolve reads
     * it). */
    struct de__material_models *material_models;
    struct de__tonemappers *tonemappers;
    struct de__r2d *r2d; /* DENG-985: 2D materials and quads (sprite/material_2d.c) */
    struct de__upscalers *upscalers;

    /* DENG-299: the Standard model's energy LUT (materials/brdf_luts.h), made at create;
     * de__renderer_brdf_lut gives its bindless index. */
    struct de__brdf_luts *brdf_luts;

    /* DENG-302: material instances (materials/material_instances.h): the asset materials' records
     * and the runtime instances the GPU scene packs into parameter blocks; made before the GPU
     * scene. */
    struct de__material_instances *material_instances;
    struct de__skin *skin;
    struct de__sprite_as *sprite_as;
    de_plane_2d plane_2d;
    u32 material_instances_live; /**< live runtime instances at the last kick (stats) */
};

/* ---------- Settings (settings.c) ---------- */

/** RT tier allowed on this device: Base met, ray tracing (hardware or API only), ray queries. */
bool de__render_rt_allowed(const de_gpu_caps *caps, const de_gpu_tier_report *report);
/** (DENG-1212, pathtracer/pt.c) The device can run the progressive path tracer: the RT tier is
 * allowed, it has RT pipelines, and building the PT pipelines has not already failed. Main
 * thread. */
bool de__pt_supported(const de_renderer *r);
/** The material samplers' max anisotropy (1..16) of the frame being rendered; 1 for NULL. */
f32 de__render_material_aniso(const de_renderer *r);
/**
 * Keeps one material sampler at `aniso` (DENG-1114): when `*applied` differs, creates a linear,
 * wrap sampler with that anisotropy, destroys the old one (the device defers it past the frames
 * in flight) and sets `*sampler`, `*bindless` and `*applied`. On a failed create the old sampler
 * stays. Returns false only when there is no valid sampler afterwards.
 */
bool de__material_sampler_sync(de_gpu_device *dev, f32 aniso, de_gpu_sampler *sampler,
                               u32 *bindless, f32 *applied);
/** Clamps `s` to the device (the rules of de_renderer_set_settings). Pure. */
void de__render_settings_clamp(const de_gpu_caps *caps, const de_gpu_tier_report *report,
                               de_render_settings *s);
/** Internal pixels allowed when supersampling (render_scale above 1; DENG-1113): 7680 x 4320 (8K
 * UHD, a 4K output at 2 x 2), half that on devices that report less than 8 GiB of GPU memory. */
#define DE__RENDER_SUPERSAMPLE_PIXELS (7680.0 * 4320.0)
/**
 * The render scale a `width` x `height` viewport renders at (DENG-1113). `scale` (already clamped)
 * at or below 1 comes back unchanged. Above 1 it is lowered, keeping the aspect ratio, until the
 * internal size fits 16384 per side and the supersampling pixel budget of `caps` (NULL: the full
 * budget), and never below 1. Pure.
 */
f32 de__render_supersample_scale(const de_gpu_caps *caps, u32 width, u32 height, f32 scale);
/**
 * The caps-only auto selection: caps in, (tier, quality) out. S20 (DENG-276) routes
 * de_render_settings_auto to a GPU benchmark and keeps this as its fallback. Pure.
 */
void de__render_auto_select(const de_gpu_caps *caps, const de_gpu_tier_report *report,
                            de_tier *tier, de_quality *quality);
/** Field-by-field equality (padding ignored). */
bool de__render_settings_equal(const de_render_settings *a, const de_render_settings *b);
/** The preset quality `s` equals (true), or false for Custom. */
bool de__render_settings_match(const de_render_settings *s, de_quality *quality);

/** Registers the r.* cvars (idempotent) and claims them for `r` when no live renderer has. */
void de__render_cvars_init(de_renderer *r);
/** Releases the cvars when `r` holds them. */
void de__render_cvars_release(de_renderer *r);
/** Create: the settings the cvars select ("auto": de__render_auto_select), clamped; writes the
 * effective values back. For a renderer that does not own the cvars: the auto settings. */
de_render_settings de__render_cvars_initial(de_renderer *r);
/** Frame start (under `r->lock`): applies cvar changes since the last sync to `r->settings`.
 * Returns true when the settings changed. Allocates nothing when nothing changed. */
bool de__render_cvars_sync(de_renderer *r);
/** de__render_cvars_publish: also write `r.tier` (the explicit tier of the settings). */
#define DE__RCV_PUBLISH_TIER 1u
/** de__render_cvars_publish: also write `r.quality` (the matching preset, or "custom"). */
#define DE__RCV_PUBLISH_QUALITY 2u
/** Writes `r->settings` to the per-effect cvars (under `r->lock`), plus the selections that
 * `what` (DE__RCV_PUBLISH_*) names, then remembers the cvar values as seen. Only the owner. */
void de__render_cvars_publish(de_renderer *r, u32 what);

/* ---------- The main-thread part of a frame (renderer.c; DENG-176) ---------- */

/**
 * Step 3 of a frame: flushes the uploader and submits its acquire barriers, and samples the
 * window's size. Main thread: de__render_extract_and_kick calls it before it hands the frame to
 * the render thread (the render thread is idle then), so the uploader's main-thread calls never
 * overlap de_asset_system_update. de_renderer_render_frame calls it itself when it is not called
 * through the kick.
 */
void de__renderer_kick_prepare(de_renderer *r);
/** DENG-1322: makes the pipelines a forward-path create left out, when a live view needs them (the
 * cvar changes are read first). A no-op for a deferred renderer and once done. Main thread, render
 * thread idle (the kick calls it). */
void de__renderer_prepare_deferred(de_renderer *r);

/* ---------- Test hooks (renderer.c) ---------- */

/** The offscreen target (invalid with a swapchain). Left in DE__RENDER_OFFSCREEN_FINAL_ACCESS
 * after each frame. */
de_gpu_texture de__renderer_offscreen(const de_renderer *r);
/** The frame fence and the number of frames submitted. */
de_gpu_fence de__renderer_frame_fence(const de_renderer *r, u64 *frames);
/** The uploader (NULL without an asset system). */
de_render_uploader *de__renderer_uploader(const de_renderer *r);

DE_EXTERN_C_END

#endif /* DE_RENDER_RENDERER_INTERNAL_H */
