/* de_render.h — renderer, render graph, views, materials, lights, 2D, RT tiers, tonemapping.
 * SPEC.md §12. Most game code only touches the ECS components at the bottom. */
#ifndef DE_RENDER_H
#define DE_RENDER_H
#include "de_base.h"
#include "de_math.h"
#include "de_gpu.h"
#include "de_asset.h"
DE_EXTERN_C_BEGIN

typedef struct de_renderer de_renderer;
typedef struct de_world de_world;
typedef struct de_type_registry de_type_registry;
DE_HANDLE(de_view);
DE_HANDLE(de_tonemapper);
DE_HANDLE(de_material_model);

/* ---------- Quality (SPEC §12.8, §3.3; DENG-174) ----------
 * The renderer runs at one of two tiers: Base (raster + screen-space and probe fallbacks) and RT
 * (Base plus ray-traced effects). Each effect has a quality level. A preset is one fixed
 * de_render_settings per (tier, Low..Ultra); any other settings are "Custom". The preset tables
 * are documented in src/render/settings.c.
 */
typedef enum de_quality {
    DE_QUALITY_OFF,
    DE_QUALITY_LOW,
    DE_QUALITY_MEDIUM,
    DE_QUALITY_HIGH,
    DE_QUALITY_ULTRA
} de_quality;
typedef enum de_tier { DE_TIER_BASE, DE_TIER_RT } de_tier;
typedef enum de_upscaler {
    DE_UPSCALE_NONE,
    DE_UPSCALE_TAA,
    DE_UPSCALE_FSR,
    DE_UPSCALE_METALFX,
    DE_UPSCALE_AUTO
} de_upscaler;
/**
 * Spatial anti-aliasing (DENG-1113, SMAA DENG-1118). It runs on the tonemapped colour at the internal resolution,
 * only when no temporal upscaler runs (`upscaler` None, or a view the upscaler skips); TAA and the
 * vendor upscalers anti-alias already. DE_AA_NONE (zero) is the default in every preset.
 */
typedef enum de_antialias {
    DE_AA_NONE, /**< no spatial pass */
    DE_AA_FXAA, /**< FXAA (luma edge search, one pass) */
    DE_AA_SMAA  /**< SMAA 1x (luma edges, area-texture weights, neighbourhood blend; DENG-1118) */
} de_antialias;
/**
 * SMAA quality (DENG-1303): the presets of the SMAA reference. Zero is HIGH, the quality SMAA ran
 * at before the setting existed, so zero-initialised settings and every preset keep their output.
 * LOW: threshold 0.15, 4 search steps, no diagonal or corner detection. MEDIUM: 0.1, 8 steps, none.
 * HIGH: 0.1, 16 steps, 8 diagonal steps, corner rounding 25. ULTRA: 0.05, 32, 16, 25.
 */
typedef enum de_smaa_quality {
    DE_SMAA_HIGH, /**< the default */
    DE_SMAA_LOW,
    DE_SMAA_MEDIUM,
    DE_SMAA_ULTRA
} de_smaa_quality;
/** The largest `render_scale`: 2.0 (2 x 2 supersampling), with `upscaler` None only. */
#define DE_RENDER_SCALE_MAX 2.0f
typedef enum de_gi_mode { DE_GI_STATIC_PROBES, DE_GI_SCREEN_SPACE, DE_GI_RT } de_gi_mode;

/** Linear-output UI calibration. Scene-linear1 denotes paper-white nits in HDR mode.
 * Zero settings and SDR preserve a multiplier of1; this does not select a swapchain encoding. */
typedef struct de_ui_output_calibration {
    bool hdr;
    f32 ui_white_nits, paper_white_nits;
} de_ui_output_calibration;

/**
 * (DENG-1311) How a view renders its opaque surfaces (de_render_settings.render_path).
 */
typedef enum de_render_path {
    /** The visibility buffer, material resolve, tile classification and deferred lighting. Scales
     * to many lights and large scenes; TAA or an upscaler gives the anti-aliasing. */
    DE_RENDER_PATH_DEFERRED = 0,
    /** One forward pass for simple scenes (a card table, a board, a few lights): a depth prepass,
     * then every opaque mesh is drawn and lit in a single MSAA pass (de_renderer_desc.msaa_samples,
     * clamped to the device; 1 when 0), then resolved. Specular colour and IOR take the deferred
     * path's defaults, so the two paths match. Same materials, meshes, lights, shadows, transparent
     * meshes, post, 2D quads and de_ui as the deferred path. Not drawn: screen-space AO,
     * reflections and GI, decals, contact shadows, ReSTIR, ray tracing, the path tracer and the
     * object picker (each is off for the view). The material model is Standard for every
     * surface (as forward transparent meshes), except the engine's layered model (finish and
     * holo cards: DENG-1317, the same mask, pattern and strength inputs as the deferred resolve)
     * and a game model with a forward hook (de_material_model_set_forward). A view that draws a
     * game model with no hook renders with the deferred path instead (one log line). */
    DE_RENDER_PATH_FORWARD = 1,
    DE_RENDER_PATH_COUNT
} de_render_path;

/**
 * What the renderer draws, and how well. de_renderer_set_settings clamps every field to the
 * device (see there); `(de_render_settings){0}` is valid (Base, every effect off, then clamped:
 * render_scale 0.33, one bounce).
 */
typedef struct de_render_settings {
    /** DE_TIER_RT only on a device with ray tracing (hardware or API only) and inline ray
     * queries; otherwise clamped to DE_TIER_BASE. */
    de_tier tier;
    de_quality shadows, ao, reflections, gi, volumetrics, sss;
    /** Ray-traced replacements of the Base effects (SPEC §12.8); all false at DE_TIER_BASE. */
    bool rt_shadows, rt_ao, rt_reflections, rt_gi, rt_refraction;
    de_upscaler upscaler;
    /** 0.33..1.0 of the output resolution; up to DE_RENDER_SCALE_MAX (supersampling) when
     * `upscaler` is DE_UPSCALE_NONE. Above 1.0 the view's output is box-filtered down into its
     * viewport, and the internal size is limited to a pixel budget (smaller on devices with
     * less than 8 GiB of GPU memory) and to 16384 per side, keeping the aspect ratio. */
    f32 render_scale;
    /** (DENG-1280) GPU frame-time target in ms for the per-view dynamic-resolution controller;
     * 0 = off (the view renders at exactly `render_scale`). When above 0 the controller moves the
     * view's internal scale in steps of 1/32 between `dynamic_res_min_scale` and `render_scale`
     * from the measured GPU time of the view's graph. A view's own settings keep their value.
     * (DENG-1288) The measurement needs the render graph's GPU timers: while any live view or the
     * renderer has a target above 0, the renderer turns `r.rg_gpu_timers` on (so the controller
     * gets a sample every frame) and turns it off again when no target is set, unless the game
     * set the cvar itself. The timers cost about 1 ms of GPU time per frame on Metal. */
    f32 dynamic_res_target_ms;
    /** (DENG-1280) The lowest scale the controller chooses: 0.33..1 (default 0.5; NaN: 0.5). Never
     * above `render_scale`. Ignored while `dynamic_res_target_ms` is 0. */
    f32 dynamic_res_min_scale;
    bool path_tracer;          /**< reference mode; requires the RT tier */
    u32 path_max_bounces;      /**< 1..64 */
    de_gi_mode gi_mode;        /**< Static volumes, screen-space plus volumes, or reserved RT. */
    de_ui_output_calibration ui_output; /**< Copied with the frame settings. */
    de_antialias aa; /**< spatial AA (DENG-1113); DE_AA_NONE in every preset */
    de_smaa_quality smaa_quality; /**< SMAA preset (DENG-1303); DE_SMAA_HIGH in every preset; used when `aa` is SMAA */
    /** Maximum anisotropy of the material samplers (DENG-1114): 1..16, 1 (off) in every preset.
     * Sharpens tilted textured surfaces; the samplers are rebuilt when it changes. The GPU
     * backend clamps it to the device limit. It is renderer-wide (a view's own settings do not
     * override it). */
    f32 max_anisotropy;
    /** (DENG-1276) Passes a simple scene can switch off: a mask of DE_RENDER_PASS_OFF_* bits. Zero
     * (every quality preset) leaves every pass as the other settings choose it, so existing output
     * is unchanged. Unknown bits are cleared. */
    u32 disabled_passes;
    /** (DENG-1311) How the view lights its opaque surfaces. DE_RENDER_PATH_DEFERRED (0, every
     * preset) is the visibility buffer and deferred lighting. DE_RENDER_PATH_FORWARD is one MSAA
     * forward pass for simple scenes (see de_render_path). Set it per view with
     * de_view_set_settings. Unknown values are clamped to DE_RENDER_PATH_DEFERRED.
     *
     * (DENG-1322, DENG-1342) Startup cost: de_renderer_create prewarms only the pipelines of the
     * path it starts on. To start on the forward path, set the r.render_path cvar before create
     * (game.toml [cvars] or "+r.render_path forward"). A renderer created on the deferred path
     * has already made the deferred pipelines; switching it to forward afterwards with
     * de_renderer_set_settings works but does not take them back. Starting on forward and
     * switching to deferred later makes the deferred-only pipelines (vis, screen-space effects,
     * deferred lighting, contact shadows) before the first deferred frame, on the main thread. */
    de_render_path render_path;
} de_render_settings;

/** (DENG-1276) de_render_settings.disabled_passes bits. */
enum {
    /** No screen-space contact shadows (the contact.trace and contact.publish passes), also for
     * lights that opt in with DeLight.contact_shadows. The shadow maps stay. */
    DE_RENDER_PASS_OFF_CONTACT_SHADOWS = 1u << 0,
    /** No ReSTIR direct lighting (the DI.* and its denoise passes) on the RT tier, whatever the
     * `r.rt.restir_di` cvar says; local lights use the clustered lighting instead. Has no effect
     * on the Base tier. */
    DE_RENDER_PASS_OFF_RESTIR_DI = 1u << 1,
    DE_RENDER_PASS_OFF_ALL = (1u << 2) - 1u
};

/**
 * The preset `quality` (DE_QUALITY_LOW .. DE_QUALITY_ULTRA; other values are clamped into that
 * range) of `tier` (an unknown tier gives DE_TIER_BASE). Presets are not clamped to a device:
 * de_renderer_set_settings does that. Pure; any thread.
 */
DE_API de_render_settings de_render_settings_preset(de_tier tier, de_quality quality);
/**
 * (DENG-1276) The low-cost settings for a simple scene (a card table, a 2.5D board, a few lights
 * and one shadow caster), Base tier on every device: shadows Low, no AO, reflections, GI,
 * volumetrics or SSS, no upscaler (so no TAA), render_scale 1, no contact shadows, no ReSTIR,
 * anisotropy 4. Pair it with `de_renderer_desc.msaa_samples` 4 for edge anti-aliasing instead
 * of supersampling. It is not one of the quality presets (de_render_settings_is_preset is
 * false); de_renderer_set_settings still clamps it to the device. Pure; any thread.
 */
DE_API de_render_settings de_render_settings_preset_simple(void);
/**
 * True when `s` equals one of the presets field for field ("Custom" otherwise). NULL is not a
 * preset. Pure; any thread.
 */
DE_API bool de_render_settings_is_preset(const de_render_settings *s);
/**
 * The settings the renderer would pick for its device: a preset chosen from the device caps
 * (RT tier + High on discrete GPUs with hardware ray tracing; Base + Medium on Apple M1/M2, the
 * Steam Deck and other integrated GPUs; SPEC R7, DENG-2 Q4), clamped to the device. S20
 * (DENG-276) adds a first-run GPU benchmark behind this call. NULL `r` gives the Base Medium
 * preset.
 */
DE_API de_render_settings de_render_settings_auto(de_renderer *r);

/* ---------- Renderer ----------
 * The renderer owns the device-facing render state: settings and tier, per-frame fences and
 * arenas, the frame graph, the swapchain (or an offscreen target without a window) and the
 * runtime asset types of de_asset.h (texture, mesh, material, model) with their GPU uploads.
 *
 * Cvars (all DE_CVAR_SAVED; changes apply at the next de_renderer_render_frame): `r.tier`
 * (auto, base, rt), `r.quality` (auto, low, medium, high, ultra, custom), `r.shadow_quality`,
 * `r.ao_quality`, `r.reflection_quality`, `r.gi_quality`, `r.volumetric_quality`,
 * `r.sss_quality` (off .. ultra), `r.rt_shadows`, `r.rt_ao`, `r.rt_reflections`, `r.rt_gi`,
 * `r.rt_refraction`, `r.upscaler`, `r.render_scale`, `r.dynamic_res_target_ms`, `r.path_tracer`, `r.disabled_passes`,
 * `r.path_max_bounces`, `r.aa` (none, fxaa, smaa), `r.smaa_quality` (high, low, medium, ultra), `r.anisotropy` (1 to 16). Choosing a preset in `r.quality` sets every
 * per-effect value; changing a per-effect cvar makes `r.quality` name the preset the settings now
 * equal, or "custom". The renderer writes the settings it applies (clamped) back to the
 * per-effect cvars. With several renderers in one process, only the first one created reads and
 * writes the cvars.
 */
typedef struct de_renderer_desc {
    de_gpu_device *device; /**< required; must meet the Base tier (de_gpu_evaluate_tier) */
    /** The asset system the renderer registers the texture, mesh, material and model types
     * with (NULL: none). Either owner may be destroyed first during shutdown; stop rendering
     * before destroying the asset system. The device and allocator must outlive both. */
    de_asset_system *assets;
    de_type_registry *types;       /**< for the render components (DENG-178) */
    const de_allocator *allocator; /**< NULL = de_heap_allocator(); must be thread-safe */
    /** The window to present to (a swapchain is made for it). Zero: the renderer draws into an
     * offscreen target of its own. */
    de_window window;
    u32 frames_in_flight; /**< 0 = 2; clamped to 2..3 */
    bool hdr_output;      /**< if the display supports it (S18; ignored until then) */
    /**
     * MSAA samples of the visibility-buffer frame (DENG-1265): 0 or 1 = off; 2 or 4 = edge
     * anti-aliasing. 3 counts as 2, more than 4 as 4. The renderer lowers it to a count the
     * device supports (de_gpu_caps.render_sample_counts) and falls back to 1 without mesh
     * shaders; de_renderer_msaa_samples reports the count in use. The vis buffer and shading
     * stay at one sample per pixel: a pass draws the visible geometry again into multisampled
     * coverage targets, and a post stage before the temporal history blends each edge pixel with
     * its neighbours by the measured coverage. Metal runtime verified; D3D12 and Vulkan compile
     * (runtime unverified).
     */
    u32 msaa_samples;
} de_renderer_desc;

/**
 * Creates a renderer. The settings start from `r.tier` / `r.quality` and the other cvars
 * ("auto": de_render_settings_auto), clamped to the device.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL `desc`, `out` or device); DE_ERR_UNSUPPORTED
 *         when the device is below the Base tier (the message gives de_gpu_evaluate_tier's
 *         reasons) or cannot make the swapchain; DE_ERR_ALREADY_EXISTS when the asset system
 *         has the render asset types already (one renderer per asset system); the RHI's and
 *         the allocator's errors. `*out` is NULL on failure.
 */
DE_API de_result de_renderer_create(const de_renderer_desc *desc, de_renderer **out);
/** Waits until the GPU is idle, then releases everything the renderer made. Destroy the asset
 * system first (its unloads use the renderer's uploader), and the device after. NULL is
 * ignored. */
DE_API void de_renderer_destroy(de_renderer *r);
/** The MSAA sample count the visibility-buffer frame uses (DENG-1265): 1 when MSAA is off, was
 * not asked for, or the device cannot run it; else 2 or 4. NULL reports 1. */
DE_API u32 de_renderer_msaa_samples(const de_renderer *r);
/** Advances queued GPU asset uploads without rendering or acquiring/presenting an image.
 * Main thread, outside Extract/render callbacks. Waits for prior CPU render recording, then
 * submits pending copies and their graphics-queue acquires. Does not advance the render frame
 * or temporal history. Call de_asset_wait/de_asset_system_update separately to publish completed
 * loads; continue checking the load's status. Hosts remain responsible for event pumping and
 * any loading-screen frames. NULL or a renderer without assets is harmless. */
DE_API void de_renderer_pump_uploads(de_renderer *r);
/** Main-thread output dimensions in physical pixels, before per-view render scaling.
 * A renderer without a window reports its offscreen target size. NULL reports zero.
 * Each output pointer may be NULL. */
DE_API void de_renderer_output_size(de_renderer *r, u32 *width, u32 *height);
/** Dimensions of a loaded texture, without exposing renderer asset records. False for
 * NULL renderer, missing assets, stale/unloaded texture; outputs are then zero. Main thread.
 * Each output pointer may be NULL. */
DE_API bool de_render_texture_size(de_renderer *r, de_texture texture, u32 *width, u32 *height);

/* ---- Runtime textures from CPU pixels (DENG-1004) -------------------------------------------
 *
 * A texture the game fills from CPU memory at run time (for example a mask it rasterises).
 * Its de_texture handle works wherever an asset texture does: material texture slots, the
 * `layered` material's mask_tex, sprites, de_render_texture_size and de_render_texture_gpu.
 * One mip, one layer, 2D. Works on every backend: it uses the uploader's staging ring and copy
 * queue, as texture assets do.
 *
 * Frames in flight: every create or update makes a new GPU texture and copies the pixels into it
 * on the copy queue. The handle switches to the new texture only once the copy is complete, and
 * the old texture is freed only after the frames that used it complete. So an update never
 * changes a texture that the GPU is reading, and the handle stays the same. Until the first
 * copy is complete the handle resolves to nothing (de_render_texture_size returns false; as a
 * layered mask that means full coverage); de_texture_pixels_pending tells when it is visible.
 * Uploads complete in a later frame (de_renderer_pump_uploads or a rendered frame).
 *
 * The renderer keeps a CPU copy of the pixels, so an update can give a sub-rectangle only.
 * (DENG-1115) The GPU textures an update replaces are reused once the frames that used them
 * complete (an entry keeps at most two), so steady updates make no new GPU textures and keep
 * the bindless index; the copy into a reused texture stages only the rectangles changed since
 * the pixels it holds (with `mips`: those rectangles on every level, after the CPU rebuilds the
 * whole chain). The first update, and an update after many (more than eight) since the reused
 * texture's pixels, copy the whole texture.
 * Main thread. At most DE_TEXTURE_PIXELS_MAX_COUNT live runtime textures.
 */
/** Largest width or height of a runtime texture. */
#define DE_TEXTURE_PIXELS_MAX_SIZE 16384u
/** Most live runtime textures of one renderer. */
#define DE_TEXTURE_PIXELS_MAX_COUNT 4096u
/** A block of CPU pixels: `height` rows of `width` texels, `row_pitch` bytes apart. */
typedef struct de_texture_pixels {
    const void *data; /**< the first texel of the first row; read during the call only */
    u32 width, height;
    u32 row_pitch; /**< bytes from one row to the next; 0 = tight (width * texel size) */
} de_texture_pixels;
/** How to make a runtime texture. Zero is a valid default (RGBA8 sRGB, linear filtering). */
typedef struct de_texture_pixels_desc {
    /** DE_FMT_RGBA8_SRGB (0 selects it: colour), DE_FMT_RGBA8_UNORM (linear data, such as a
     * layered mask), DE_FMT_RG8_UNORM or DE_FMT_R8_UNORM. An R8 or RG8 texture samples as
     * (r, 0, 0, 1) or (r, g, 0, 1): as a layered mask_tex, R8 drives layer 0 only and layer 3 gets
     * full coverage, so use RGBA8_UNORM for a mask of more than one layer. */
    de_gpu_format format;
    bool pixel_art;   /**< sample with nearest filtering */
    const char *name; /**< optional debug name of the GPU texture */
    /** (DENG-1116) Build the full mip chain on the CPU, down to 1x1, so a large texture shown
     * small does not alias. false (the zero default) makes one level only. Each level is the box
     * filter of the one above it: the mean of the texels it covers, in linear light for
     * RGBA8_SRGB colour (alpha and the other formats average as stored). A level is
     * max(1, floor(size / 2)) wide and high; the odd last texel of a level takes in the extra
     * source texel, so non-power-of-two and odd sizes lose no data. The chain is rebuilt from the
     * whole of mip 0 on every de_texture_create_from_pixels and de_texture_update_pixels (an
     * update of a sub-rectangle costs a pass over the whole texture), and costs about a third more
     * memory (CPU shadow and GPU). */
    bool mips;
} de_texture_pixels_desc;
/**
 * Makes a runtime texture of `pixels->width` x `pixels->height` texels from `pixels`.
 * @return DE_OK and *out; DE_ERR_INVALID_ARGUMENT for a NULL argument, a zero or too large size,
 *         an unsupported format, a row_pitch shorter than a row; DE_ERR_UNSUPPORTED when the
 *         renderer has no asset system or the texture is larger than the staging ring;
 *         DE_ERR_OUT_OF_MEMORY when DE_TEXTURE_PIXELS_MAX_COUNT are live or memory runs out;
 *         a DE_ERR_* of the RHI. On failure *out is {0} and nothing is made.
 */
DE_API de_result de_texture_create_from_pixels(de_renderer *r, const de_texture_pixels_desc *desc,
                                               const de_texture_pixels *pixels, de_texture *out);
/**
 * Replaces the texels of the rectangle at (`x`, `y`) of size `pixels->width` x
 * `pixels->height` (the whole texture when it has the texture's size at (0, 0)). The texture
 * keeps showing its earlier pixels until the copy is complete.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT for a NULL argument, a stale or non-runtime handle, an
 *         empty rectangle or one outside the texture, a row_pitch shorter than a row;
 *         DE_ERR_OUT_OF_MEMORY or a DE_ERR_* of the RHI (the texture is not changed).
 */
DE_API de_result de_texture_update_pixels(de_renderer *r, de_texture t, u32 x, u32 y,
                                          const de_texture_pixels *pixels);
/** A rectangle of texels (DENG-1115). The zero rectangle means the whole texture. */
typedef struct de_texture_rect {
    u32 x, y, width, height;
} de_texture_rect;
/**
 * (DENG-1115) The dirty-rectangle form of de_texture_update_pixels: `pixels` is the whole image
 * (the texture's size), and only `dirty` of it is read and copied (the zero rectangle: all of
 * it). For an app that keeps the full image and knows what changed.
 * @return as de_texture_update_pixels; DE_ERR_INVALID_ARGUMENT also when `pixels` is not the
 *         texture's size or `dirty` is empty (zero width or height) or outside it.
 */
DE_API de_result de_texture_update_pixels_rect(de_renderer *r, de_texture t,
                                               const de_texture_pixels *pixels,
                                               de_texture_rect dirty);
/** Destroys a runtime texture: the handle is stale at once and the GPU texture is freed after
 * the frames that use it. NULL, {0}, stale and non-runtime handles are ignored. */
DE_API void de_texture_destroy(de_renderer *r, de_texture t);
/** True while the last create or update of runtime texture `t` is not visible yet. False for a
 * stale or non-runtime handle. */
DE_API bool de_texture_pixels_pending(de_renderer *r, de_texture t);
/* Registers render components + the Extract system into the world. */
/**
 * (DENG-175) Also adds the Extract systems (`de.render.extract_views`, `_meshes`, `_lights` in
 * DE_SCHEDULE_EXTRACT) that copy cameras, mesh renderers, lights and the environment into the
 * renderer's render world. Attaching the same world again changes nothing; attaching another
 * world switches the render world to it. One renderer per world. Destroy the renderer before the
 * world (de_renderer_destroy removes its systems). Main thread, not while a schedule runs.
 */
DE_API void de_renderer_attach(de_renderer *r, de_world *w);
/**
 * Requests new settings; they apply at the next de_renderer_render_frame. Clamped to the device:
 * RT tier only with ray tracing (hardware or API only) and inline ray queries; at the Base tier
 * every `rt_*` and `path_tracer` are false; qualities and the upscaler outside their enums
 * become Off and Auto; `render_scale` 0.33..1.0, or 0.33..DE_RENDER_SCALE_MAX with `upscaler`
 * None (NaN: 1.0); `aa` outside its enum becomes None; `smaa_quality` outside its enum becomes High; `max_anisotropy` 1..16 (NaN or below 1: 1); `dynamic_res_target_ms` >= 0;
 * `path_max_bounces` 1..64. Writes the cvars (`r.tier`, `r.quality` = the matching preset or
 * "custom", and the per-effect ones). Main thread.
 */
DE_API void de_renderer_set_settings(de_renderer *r, const de_render_settings *s);
/** The settings in effect (clamped), including a request not applied yet. Any thread. */
DE_API de_render_settings de_renderer_get_settings(const de_renderer *r);
/* Called by the host on the render thread after Extract. */
/**
 * (DENG-175) The host does not call it directly: after the Extract schedule it hands the
 * extracted frame to the render thread (cvar `r.pipelined`, default 1), which calls this while
 * the simulation runs the next frame; with `r.pipelined = 0` it runs right after Extract on the
 * main thread. One thread at a time.
 */
DE_API de_result de_renderer_render_frame(de_renderer *r);

/* ---------- Views ----------
 * SPEC §12.4, §12.5, §12.9, §20.1 (DENG-176). A view is one camera's rendering: the main view
 * (made with the renderer), split-screen views, render-to-texture views (in-world screens, editor
 * viewports later) and, later, shadow views. Each view has its own render graph (so its compiled
 * graph stays cached), its own settings and its own internal resolution: its viewport in pixels
 * times its render_scale.
 *
 * Cameras: a DeCamera renders through DeCamera.view (zero: the main view). When several cameras
 * name the same view, the first one Extract copied wins. A view without a camera is skipped.
 * Projections are reverse-Z (de_m4_perspective_rz; de_m4_ortho_rz with a far plane at 100 km),
 * with the aspect ratio of the view's viewport.
 *
 * Each frame the views render in `order` (lower first; equal orders in creation order), then their
 * outputs are scaled into their viewports on the swapchain (or the renderer's offscreen target):
 * bilinear when enlarged or the same size, a box filter when reduced (render_scale above 1). A
 * render-to-texture view writes its `target` and leaves it in DE_ACCESS_SHADER_READ, so a view
 * with a higher `order`, or a material, can sample it in the same frame.
 *
 * Until the visibility buffer (S13) a view only clears to a debug colour hashed from its name.
 * Changes made with these functions apply from the next de_renderer_render_frame. Main thread
 * (de_view_color and de_view_size: inside hooks, on the render thread).
 */
typedef enum de_projection { DE_PROJ_PERSPECTIVE, DE_PROJ_ORTHOGRAPHIC } de_projection;

typedef struct de_view_desc {
    /** Zero: the swapchain (or offscreen target). Else a 2D texture with DE_USAGE_RENDER_TARGET |
     * DE_USAGE_SAMPLED that the view renders into (render to texture); it must outlive the view. */
    de_gpu_texture target;
    /** Normalized x, y, w, h of the target (y down); all zero = the whole target. */
    f32 viewport[4];
    i32 order;        /**< render and composition order: lower first */
    bool pixel_art;   /**< stored; S19 renders it (see de_pixel_art_settings) */
    const char *name; /**< copied (31 bytes); NULL or "": "view<n>" */
} de_view_desc;

/**
 * Creates a view. Invalid handle (error context set) when `desc` is NULL, the viewport is not a
 * rectangle inside 0..1, the target is not a live 2D texture with RENDER_TARGET | SAMPLED usage,
 * or 32 views exist already.
 */
DE_API de_view de_view_create(de_renderer *r, const de_view_desc *desc);
/**
 * Destroys a view; the handle is stale at once. Its GPU objects are released once the frames in
 * flight that used them are done. The main view cannot be destroyed (error context set, warning
 * logged); a stale handle is ignored.
 */
DE_API void de_view_destroy(de_renderer *r, de_view v);
/** Limits this view's GPU rendering independently of simulation. Zero (the default) is
 * uncapped; values above 240 are clamped. The previous output remains available on skipped
 * frames. Changing the limit makes the next frame eligible immediately. Main thread. */
DE_API void de_view_set_max_fps(de_renderer *r, de_view v, u32 fps);
/** Pauses only this view's rendering, retaining its last output and GPU resources. Resuming
 * makes the next frame eligible immediately. Main thread; stale handles are ignored. */
DE_API void de_view_set_paused(de_renderer *r, de_view v, bool paused);
/**
 * DENG-1291: render on demand. Off by default (every frame renders, as before). While on, a frame
 * that nothing woke skips the GPU scene upload, every view graph, the composite and the present:
 * the last presented image stays, and the frame costs no GPU time. de_render_stats.frame_skipped
 * says so, and frames_skipped counts them. The renderer wakes by itself on a resize of the target,
 * a change of the renderer settings or cvars, a change the GPU scene has to send (instances,
 * lights, meshes, materials), and any view setter (create, destroy, viewport, settings, pause and
 * resume, mask, dynamic resolution, ...). Everything else the client must mark: a camera move,
 * input, UI that changed, a hook that draws something new, an asset that finished loading, an
 * animation: call de_renderer_mark_dirty (or de_view_mark_dirty) in the frame it happens; that
 * frame renders. Pausing a view with de_view_set_paused still stops that view's graph; with
 * render on demand on, the frame after the pause (and the one after the resume) composites, and
 * the frames in between skip. Turning it on or off renders the next frame. Main thread.
 */
DE_API void de_renderer_set_render_on_demand(de_renderer *r, bool on);
DE_API bool de_renderer_render_on_demand(const de_renderer *r);
/** Wakes the renderer: the next frame renders (render on demand only; harmless otherwise). */
DE_API void de_renderer_mark_dirty(de_renderer *r);
/** As de_renderer_mark_dirty, for a live view handle; a stale handle is ignored. */
DE_API void de_view_mark_dirty(de_renderer *r, de_view v);
/**
 * DENG-1292: the view's dynamic-resolution controller (de_render_settings.dynamic_res_target_ms).
 * `de_view_dynres_seed` sets the scale it renders at, in (0, 1+], clamped to
 * [dynamic_res_min_scale, render_scale] and rounded to a step of 1/32. A controller that has not
 * started starts there instead of at render_scale; a running one moves there at once and keeps
 * its filters (rescaled). The seed waits for the controller when none runs (a target of 0).
 * `de_view_dynres_hold` freezes the scale until `de_view_dynres_release`: with a `scale` above 0
 * the view holds that scale (as a seed), with 0 it holds the scale it has now. A hold also works
 * with a target of 0 (the view then renders at the held scale, and the GPU timers are not forced
 * on); releasing it with a target of 0 returns to render_scale. A target of 0 resets the
 * controller's filters as before, but not the seed or the hold. Defaults: no seed, no hold, and
 * the behaviour is unchanged. Pixel-art views ignore all three. Main thread; stale handles are
 * ignored.
 */
DE_API void de_view_dynres_seed(de_renderer *r, de_view v, f32 scale);
DE_API void de_view_dynres_hold(de_renderer *r, de_view v, f32 scale);
DE_API void de_view_dynres_release(de_renderer *r, de_view v);
/* ---------- Picking (SPEC §20.1; DENG-239) ----------
 * What is under a pixel of a view, read from the view's visibility buffer: the entity (its
 * de_entity bits, as the render world has them) and the triangle. Only visibility-buffer geometry
 * is pickable (opaque and alpha-tested meshes); translucent and forward-only objects are not.
 * Main thread.
 */
/** Triangle of a pick that hit nothing (and of every background pick). */
#define DE_PICK_TRIANGLE_NONE 0xFFFFFFFFu
/**
 * Asks what is under pixel (`x`, `y`) of view `v` in the frame the next de_renderer_render_frame
 * renders. The coordinates are pixels of the view's output (its viewport on its target, origin at
 * the top left); they are mapped to the view's internal resolution (render_scale). At most 16
 * requests per view and frame: more are dropped (a warning in Debug and Dev builds). A stale or
 * invalid view handle is ignored. Reusing an ID forgets the stored result of the earlier request
 * with it. No heap allocation.
 */
DE_API void de_view_request_pick(de_renderer *r, de_view v, u32 x, u32 y, u64 request_id);
/**
 * The result of request `request_id`: true once the frame that rendered it has completed on the
 * GPU (normally one or two frames later, at most three), with `*entity_bits` the entity under the
 * pixel (0: background, or outside the view) and `*triangle` the triangle there, as (meshlet << 7)
 * | triangle in the meshlet, meshlet being the index into the mesh's meshlets in DMSH order (every
 * LOD; DE_PICK_TRIANGLE_NONE for background). Results are kept for 8 frames after they become
 * available. False for an unknown or expired ID, a request still in flight, and requests of a
 * view destroyed before they were rendered. Either pointer may be NULL.
 */
DE_API bool de_view_pick_result(de_renderer *r, u64 request_id, u64 *entity_bits, u32 *triangle);
/**
 * The layers the view draws: an instance is drawn when its DeMeshRenderer.layer_mask shares a
 * bit with `mask`. 0 (the default) means every layer.
 */
DE_API void de_view_set_layer_mask(de_renderer *r, de_view v, u32 mask);

/* ---------- Screen rays and projection (DENG-1326) ----------
 * Picking and drag from the cursor, and the inverse for overlays. Pure math on a camera
 * description: no renderer or view state is read, so it works on the main thread without a GPU.
 * It follows the renderer's camera rules: the view matrix is the inverse of the camera's world
 * transform (camera space looks down -Z, +Y up), the aspect ratio is the viewport's width / height,
 * a zero `fov_y` / `ortho_height` / `near_z` selects the defaults (60 degrees, 10 m, 0.1 m), and
 * depth is reverse-Z: 1 at the near plane, 0 at the far plane (perspective: at infinity; ortho:
 * 100 km). Computed in f64: the round trip screen -> ray -> screen is well under 0.01 px at
 * 2560 x 1600. */
/** The space a screen point is in. Origin is the viewport's top left, y down. */
typedef enum de_view_space {
    /** Points: window / UI coordinates. output pixels = points x `content_scale`. The default. */
    DE_VIEW_SPACE_POINTS = 0,
    /** Pixels of the view's output (its viewport on the target): `content_scale` is ignored. */
    DE_VIEW_SPACE_OUTPUT_PIXELS,
    /** Pixels of the view's internal resolution (viewport x `render_scale`, rounded, at least
     * 1 x 1), as in de_view_size inside hooks: `content_scale` is ignored. The renderer lowers a
     * scale above 1 to fit its memory budget; give the effective scale then. */
    DE_VIEW_SPACE_RENDER_PIXELS
} de_view_space;
typedef struct de_view_camera {
    de_transform transform;   /**< the camera's world transform (its DeGlobalTransform) */
    de_projection projection; /**< as DeCamera */
    f32 fov_y;                /**< radians, perspective */
    f32 ortho_height;         /**< meters, orthographic */
    f32 near_z;
    /** The view's viewport size in output pixels (at least 1 x 1): physical pixels. */
    f32 viewport_width, viewport_height;
    f32 render_scale;  /**< the view's render scale; 0 = 1 (used by DE_VIEW_SPACE_RENDER_PIXELS) */
    f32 content_scale; /**< display content scale (de_display_info.content_scale); 0 = 1 */
    de_view_space space;
} de_view_camera;
/** A ray in world space. `direction` has length 1. A point at distance t >= 0 along it is in front
 * of the near plane (depth <= 1) from `t_near` and beyond the far plane (depth < 0) past `t_far`
 * (INFINITY for perspective). Perspective rays start at the eye (t_near = the near plane);
 * orthographic rays start on the near plane (t_near = 0). */
typedef struct de_view_ray {
    de_dvec3 origin, direction;
    f64 t_near, t_far;
} de_view_ray;
/** The ray through screen `point` (in camera->space). False (`out` untouched) for a NULL argument,
 * a viewport under 1 x 1 or a non-finite value. Point outside the viewport still gives a ray. */
DE_API bool de_view_screen_ray(const de_view_camera *camera, de_vec2 point, de_view_ray *out);
/** The screen position of `world` in camera->space, and its reverse-Z depth (1 near plane, 0 far
 * plane; outside [0, 1] when clipped). Either output may be NULL. False for a perspective point
 * behind the eye or an invalid argument. The point may lie outside the viewport. */
DE_API bool de_view_world_to_screen(const de_view_camera *camera, de_dvec3 world, de_vec2 *point,
                                    f32 *depth);

/** Per-view visualization of the resolved G-buffer (opaque and alpha-tested geometry).
 * Diagnostic views use the current frame's material data and bypass lighting/RT effects.
 * Depth is raw reverse-Z; motion is signed NDC velocity mapped around neutral gray.
 * Geometry diagnostics use actual visible triangles/meshlet IDs/vertex UV streams. Wireframe
 * draws approximately one-pixel triangle edges; UVs repeat a unit-square colour/checker pattern
 * and missing channels are magenta. Transparent forward geometry is not included.
 * The lighting diagnostics (DENG-1211) come from the clustered lighting pass instead:
 * LIGHT_COMPLEXITY is the local lights per cluster as a heatmap (0 black, then blue, green,
 * yellow and red at 32 or more; the same view as r.cluster_debug), and SHADOW_CASCADES is the
 * surface in grey, tinted by the cascade of the first shadowed directional light that covers it
 * (0 red, 1 green, 2 blue, 3 yellow; untinted where no cascade covers it). */
typedef enum de_view_render_mode {
    DE_VIEW_RENDER_LIT = 0,
    DE_VIEW_RENDER_UNLIT,
    DE_VIEW_RENDER_BASE_COLOR,
    DE_VIEW_RENDER_NORMALS,
    DE_VIEW_RENDER_ROUGHNESS,
    DE_VIEW_RENDER_METALLIC,
    DE_VIEW_RENDER_AO,
    DE_VIEW_RENDER_EMISSIVE,
    DE_VIEW_RENDER_MOTION,
    DE_VIEW_RENDER_DEPTH,
    DE_VIEW_RENDER_WIREFRAME,
    DE_VIEW_RENDER_MESHLETS,
    DE_VIEW_RENDER_UV0,
    DE_VIEW_RENDER_UV1,
    DE_VIEW_RENDER_LIGHT_COMPLEXITY, /**< DENG-1211 */
    DE_VIEW_RENDER_SHADOW_CASCADES,  /**< DENG-1211 */
    DE_VIEW_RENDER_MODE_COUNT
} de_view_render_mode;
enum { DE_VIEW_HIDE_UI = 1u, DE_VIEW_DISABLE_POST_EFFECTS = 2u };
typedef struct de_view_display {
    de_view_render_mode mode;
    u32 disabled_features; /**< DE_VIEW_HIDE_UI | DE_VIEW_DISABLE_POST_EFFECTS; zero enables both.
                            */
    bool force_mesh_lod;   /**< Select mesh_lod independently of camera error and global LOD bias.
                            * Zero/default keeps automatic visibility-buffer LOD selection. */
    u32 mesh_lod; /**< Forced cooked level, 0..7; meshes with fewer levels use their last level.
                   * Ignored unless force_mesh_lod. RT may use a coarser resident BLAS. */
} de_view_display;
/** Copies display policy into the next immutable Extract frame. NULL restores Lit with UI and
 * post effects enabled and automatic mesh LODs. Main thread. Invalid policy (including a forced
 * mesh_lod above 7) or stale view: DE_ERR_INVALID_ARGUMENT; accepted policy stays unchanged. */
DE_API de_result de_view_set_display(de_renderer *r, de_view v, const de_view_display *display);
/** Copies entities excluded from this view's geometry and direct lights. Full entity IDs (including
 * generations) are sorted/deduplicated; zero IDs are ignored. Count zero clears the filter. Does
 * not change ECS or another view. The immutable policy stays alive for in-flight Extract frames.
 * Main thread; invalid input/stale view returns DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_view_set_hidden(de_renderer *r, de_view v, const u64 *entities, u32 count);
/** Select analytic lights independently of geometry layers. A light participates when
 * (DeLight.view_mask & mask) != 0; a zero DeLight.view_mask means all bits for legacy scenes
 * and zero-initialized components. Views start with ~0u (all); mask 0 selects no analytic lights.
 * This is per-camera selection, not receiver-light linking. Emissive geometry, the environment
 * and authored/baked probes keep their existing geometry/environment scope. Main thread;
 * copied at Extract, including delayed recording. Invalid/stale view: DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_view_set_light_mask(de_renderer *r, de_view v, u32 mask);

/** The main view, made with the renderer (target zero, the whole viewport, order 0, name
 * "main"). A DeCamera whose `view` is zero renders through it. */
DE_API de_view de_renderer_main_view(const de_renderer *r);
/**
 * Gives the view settings of its own (copied, clamped to the device like
 * de_renderer_set_settings). NULL: the view follows the renderer's settings again (the default).
 * Either way a view never renders above the renderer's tier.
 */
DE_API void de_view_set_settings(de_renderer *r, de_view v, const de_render_settings *s);
/**
 * Sets the view's internal resolution scale, which overrides `render_scale` of its settings
 * (clamped like the settings: up to DE_RENDER_SCALE_MAX with upscaler None, else 1.0). 0, a
 * negative value or NaN: the settings' value again.
 */
DE_API void de_view_set_render_scale(de_renderer *r, de_view v, f32 scale);
/** The settings the view renders with: its own or the renderer's, its render_scale, the
 * renderer's tier as a cap, clamped. The renderer's settings for a stale handle. */
DE_API de_render_settings de_view_get_settings(de_renderer *r, de_view v);

/* ---------- Per-view post-processing (SPEC §12.5, §12.11) ---------- */
/** Zero initializes the engine defaults. Every numeric zero selects the documented default;
 * use the effect flags to turn an effect off. Nonfinite/out-of-range values are sanitized.
 * Bloom and LUT grading default on; DoF, motion blur, grain and vignette default off.
 * TAA/upscaling is controlled by de_render_settings.upscaler. Auto exposure is selected by
 * DeCamera.exposure_ev100 = NaN, not by another toggle here. */
typedef struct de_post_settings {
    bool bloom_disable, dof_enable, motion_blur_enable, grading_disable;
    bool grain_enable, vignette_enable;
    f32 bloom_intensity;           /**< Default 0.04. */
    f32 bloom_threshold;           /**< Default 1, scene-linear. */
    f32 exposure_compensation;     /**< Default 0 EV; range -32..32. */
    f32 exposure_min_ev100;        /**< Default -8; range -32..32. */
    f32 exposure_max_ev100;        /**< Default 16; range -32..32. */
    f32 exposure_speed_up;         /**< Default 3 EV/s. */
    f32 exposure_speed_down;       /**< Default 1 EV/s. */
    f32 dof_focal_length_mm;       /**< Default 50; range 1..1000 mm. */
    f32 dof_f_stop;                /**< Default 2.8; range 0.1..128. */
    f32 dof_focus_distance;        /**< Default 10; range 0.001..1e9 metres. */
    f32 motion_blur_shutter_angle; /**< Default 180; range 0..360 degrees. */
    u32 motion_blur_samples;       /**< Default 8; maximum 64. */
    de_texture grading_lut;        /**< Zero: no LUT, independent of the grading flag. */
    f32 grading_lut_weight;        /**< Default 1; range 0..1. */
    f32 grain_intensity;           /**< Default 0.05; range 0..1. */
    f32 grain_size;                /**< Default 1; range 0.1..16 pixels. */
    f32 vignette_intensity;        /**< Default 0.3; range 0..1. */
    f32 vignette_smoothness;       /**< Default 0.5; range 0..1. */
    f32 vignette_roundness;        /**< Default 1; range 0..1. */
} de_post_settings;
/** Copies sanitized settings; NULL restores defaults. Main thread; applies to the next frame.
 * This stores configuration: each effect becomes active when its implementation is available. */
DE_API void de_view_set_post(de_renderer *r, de_view v, const de_post_settings *s);
/** Returns sanitized settings, or defaults for a NULL renderer or stale view. */
DE_API de_post_settings de_view_get_post(de_renderer *r, de_view v);

/** HDR calibration. Numeric zero selects defaults: paper white 200, peak 1000, UI 200 nits.
 * force_sdr defaults false. Output encoding and this setter are implemented by DENG-164. */
typedef struct de_hdr_settings {
    f32 paper_white_nits, peak_nits, ui_brightness_nits;
    bool force_sdr;
} de_hdr_settings;
DE_API void de_renderer_set_hdr(de_renderer *r, const de_hdr_settings *s);

/* ---------- Render graph (for engine passes and game-defined passes) ----------
 * SPEC §12.3 (DENG-171). A de_rg is one frame's graph. Passes declare what they read and write,
 * the queue they run on and an execute callback; the graph derives the dependencies, culls passes
 * whose results nobody uses, and issues every barrier (passes never do, SPEC §12.1).
 *
 * Declaration rules:
 *   - Each write makes a new version of the resource (of the written subresources). A read sees
 *     the latest version written by an earlier pass; passes run in declaration order unless the
 *     compiler reorders independent ones.
 *   - A pass that reads and then writes the same subresources (blending, depth test + write,
 *     read-modify-write storage) declares both: de_rg_read for the old contents and de_rg_write
 *     for the new ones. Read bits in a de_rg_write access without that de_rg_read are an error.
 *     A render target that is blended onto or loaded is read with DE_ACCESS_RENDER_TARGET; the
 *     graph cannot see blending, so without that read an earlier writer can be culled.
 *   - Outputs are imported resources that some pass writes, resources passed to de_rg_export and
 *     passes marked with de_rg_pass_side_effect. Every other pass whose writes do not reach an
 *     output is culled: it never executes, and transients only it uses are never allocated.
 *   - Access bits are de_gpu_access values. Writes: SHADER_WRITE, RENDER_TARGET, DEPTH_WRITE,
 *     COPY_DST, ACCEL_WRITE. Reads: SHADER_READ, DEPTH_READ, INDIRECT, COPY_SRC, ACCEL_READ,
 *     and RENDER_TARGET (the load or blend of a target that the pass also writes).
 *     DE_ACCESS_PRESENT is only a final state (de_rg_export), never a pass access.
 *   - Compute passes cannot use RENDER_TARGET or DEPTH_* access; copy passes only COPY_*.
 *
 * Building is single-threaded: one thread declares a graph. Bad handles, descs and queues are
 * refused in every build; the access rules above are checked in Debug and Dev builds. A refused
 * declaration sets the error context, logs to the `render` category and is dropped. Handles and
 * pass pointers are valid for one frame only.
 */
typedef struct de_rg de_rg;
typedef struct de_rg_pass de_rg_pass;
DE_HANDLE(de_rg_resource);

/**
 * A range of mips and array layers of a texture. A count of 0 means "to the last one", so
 * `(de_rg_subresource){0}` is the whole texture. Buffers are always accessed whole.
 */
typedef struct de_rg_subresource {
    u32 mip_first, mip_count, layer_first, layer_count;
} de_rg_subresource;

/** Records the pass. `cmd` is open on the pass's queue; de_rg_texture / de_rg_buffer give the
 * physical resources. Runs once per frame for each pass that is not culled. */
typedef void (*de_rg_execute_fn)(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user);

/** A transient texture: the graph allocates (and may alias) it for this frame only. `desc` is
 * copied; `transient` is forced on. Invalid handle (error context set) for a bad desc. */
DE_API de_rg_resource de_rg_create_texture(de_rg *g, const de_gpu_texture_desc *desc);
/** A transient buffer (GPU_ONLY memory only), as de_rg_create_texture. */
DE_API de_rg_resource de_rg_create_buffer(de_rg *g, const de_gpu_buffer_desc *desc);
/**
 * An external texture (swapchain image, history buffer) that is in `current_access` now.
 * Importing the same texture twice in one frame returns the first handle. Its mip and layer
 * counts are not known to the graph, so subresource ranges on it are not range-checked.
 */
DE_API de_rg_resource de_rg_import_texture(de_rg *g, de_gpu_texture t, u32 current_access);
/** An external buffer that is in `current_access` now, as de_rg_import_texture. */
DE_API de_rg_resource de_rg_import_buffer(de_rg *g, de_gpu_buffer b, u32 current_access);
/**
 * Marks `r` as a graph output: the passes that produce its final contents are never culled, and
 * the graph leaves it in `final_access` at the end of the frame (DE_ACCESS_NONE: its last
 * access; DE_ACCESS_PRESENT for a swapchain image). An exported transient is not aliased.
 */
DE_API void de_rg_export(de_rg *g, de_rg_resource r, u32 final_access);
/** Names a resource for messages and the graph dump (imports have no name otherwise). The
 * string is copied. */
DE_API void de_rg_set_name(de_rg *g, de_rg_resource r, const char *name);

/** Adds a pass. `name` is copied; `fn` may be NULL (a pass that only orders work). NULL when
 * `queue` is not a de_gpu_queue value. */
DE_API de_rg_pass *de_rg_add_pass(de_rg *g, const char *name, de_gpu_queue queue,
                                  de_rg_execute_fn fn, void *user);
/** The pass has effects outside the graph (readback, a GPU counter): it is never culled. */
DE_API void de_rg_pass_side_effect(de_rg_pass *p);
/** Declares that `p` reads the whole of `r` with `access` (read bits, or RENDER_TARGET). */
DE_API void de_rg_read(de_rg_pass *p, de_rg_resource r, u32 access);
/** Declares that `p` writes the whole of `r` with `access` (write bits; read bits need a
 * matching de_rg_read). */
DE_API void de_rg_write(de_rg_pass *p, de_rg_resource r, u32 access);
/** de_rg_read of a mip/layer range of a texture (an HZB pass reads mip N-1 and writes mip N). */
DE_API void de_rg_read_sub(de_rg_pass *p, de_rg_resource r, de_rg_subresource sub, u32 access);
/** de_rg_write of a mip/layer range of a texture. */
DE_API void de_rg_write_sub(de_rg_pass *p, de_rg_resource r, de_rg_subresource sub, u32 access);
/**
 * The physical texture of `r`. Valid only inside `p`'s execute callback, and only for resources
 * `p` declared; otherwise (checked in Debug and Dev) an invalid handle and an error.
 */
DE_API de_gpu_texture de_rg_texture(const de_rg_pass *p, de_rg_resource r);
/** The physical buffer of `r`, as de_rg_texture. */
DE_API de_gpu_buffer de_rg_buffer(const de_rg_pass *p, de_rg_resource r);

/* Insertion points for custom passes in the per-view graph. */
typedef enum de_rg_hook {
    DE_HOOK_AFTER_GBUFFER,
    DE_HOOK_AFTER_LIGHTING,
    DE_HOOK_AFTER_TRANSPARENT,
    DE_HOOK_BEFORE_TONEMAP,
    DE_HOOK_AFTER_TONEMAP,
    DE_HOOK_UI,
    DE_HOOK_PIXEL_UI, /**< Internal tonemapped pixels, before palette and upscale. */
    /** DENG-1304: output pixels, before every DE_HOOK_UI hook (the engine's retained UI draws at
     * DE_HOOK_UI), whatever order the hooks were added in. */
    DE_HOOK_BEFORE_UI,
    /** DENG-1304: output pixels, after every DE_HOOK_UI hook. */
    DE_HOOK_AFTER_UI
} de_rg_hook;
typedef void (*de_rg_hook_fn)(de_rg *g, de_view v, void *user);
/**
 * (DENG-176) Adds `fn` to every view's graph at point `at`: it is called on the render thread
 * while the view's graph is built, with that graph and view, and declares passes there. Where
 * each point sits in the frame pipeline (SPEC §12.5): AFTER_GBUFFER after the visibility and
 * material stages; AFTER_LIGHTING after lighting and RT effects; AFTER_TRANSPARENT after
 * transparency; BEFORE_TONEMAP / AFTER_TONEMAP around the tonemapper in post; UI after the
 * engine's UI composite. Hooks at one point run in the order they were added. At most 32 hooks;
 * a NULL `fn`, an unknown point or a full list is refused (error context set and logged). Main
 * thread; applies from the next frame. There is no removal yet.
 */
DE_API void de_render_add_hook(de_renderer *r, de_rg_hook at, de_rg_hook_fn fn, void *user);
/**
 * Inside a de_render_add_hook callback for view `v` (render thread): the colour target its later
 * passes draw into (a de_rg resource of `v`'s graph, DE_FMT_RGBA16_FLOAT: linear HDR scene colour,
 * at the view's internal size; at DE_HOOK_UI, the view's output, after render scale, upscaling
 * and anti-aliasing, at the viewport size in output pixels, DENG-1140). A pass that
 * draws onto it declares de_rg_read(p, color, DE_ACCESS_RENDER_TARGET) and de_rg_write(...).
 * An invalid handle anywhere else.
 */
DE_API de_rg_resource de_view_color(de_renderer *r, de_view v);
/** Inside a hook for `v`: the size in pixels of de_view_color (the internal size; at DE_HOOK_UI
 * the viewport in output pixels, DENG-1140); 0 x 0 anywhere else. */
DE_API void de_view_size(de_renderer *r, de_view v, u32 *width, u32 *height);

/* Public custom-pass support (DENG-317); no renderer-private headers required. */
DE_API de_gpu_device *de_renderer_device(de_renderer *r);
/** Main thread. Creates a caller-owned pipeline from engine-builtin shader code and state.
 * The wrapper owns/frees temporary code. Only vs/ps are supplied; state.vs/ps are ignored. */
DE_API de_result de_render_builtin_graphics_pipeline(de_renderer *r, const char *name,
                                                     u32 permutation, const char *vs_entry,
                                                     const char *ps_entry,
                                                     const de_gpu_pipeline_desc *state,
                                                     de_gpu_pipeline *out);
/** Main thread. Removes matching callback/user and drains outstanding render/GPU work.
 * Once returned the callback's user storage may be destroyed. Never call from a render hook. */
DE_API de_result de_render_remove_hook(de_renderer *r, de_rg_hook at, de_rg_hook_fn fn, void *user);
typedef struct de_render_hook_info {
    de_gpu_format color_format;
    u32 width, height, ring_index, frames_in_flight;
    u64 frame_index, extract_frame;
    f32 ui_white_multiplier;
} de_render_hook_info;
/** Only inside a hook for this view. The renderer has waited for the fence of ring_index;
 * render-thread upload buffers indexed by it may be rewritten until their next submission. */
DE_API bool de_view_hook_info(de_renderer *r, de_view view, de_render_hook_info *out);
/** (DENG-1213) Only inside a hook for this view (render thread): the exposure this frame renders
 * `view` with. `*ev100` is the applied EV100 (DeCamera.exposure_ev100, or the automatic or default
 * exposure when that is NaN); `*pre_exposure` is the factor 1 / (1.2 x 2^ev100) the HDR scene colour
 * carries (radiance in cd/m2 times it). Either pointer may be NULL. False (outputs untouched)
 * outside a hook for `view`, or before the view's exposure of this frame is known. */
DE_API bool de_view_applied_exposure(de_renderer *r, de_view view, f32 *ev100, f32 *pre_exposure);
/** Main thread. Both nits values must be finite and positive, including SDR configurations. */
DE_API de_result de_renderer_set_ui_output(de_renderer *r, const de_ui_output_calibration *value);
DE_API de_ui_output_calibration de_renderer_get_ui_output(de_renderer *r);

/** Main-thread loaded texture query. Invalid/stale/unloaded handles return zero. */
DE_API de_gpu_texture de_render_texture_gpu(de_renderer *r, de_texture texture);
/** Allocation-free pins for typed asset handles belonging to this renderer's asset system.
 * Pins retain the slot generation against normal eviction; balance every successful pin.
 * Main thread. A pin is not a promise that hot reload preserves the old object. */
DE_API bool de_render_pin_asset(de_renderer *r, u32 typed_handle);
DE_API void de_render_unpin_asset(de_renderer *r, u32 typed_handle);
/** Submitted frame-fence values are frame_index+1. Zero explicitly means no submission. */
DE_API u64 de_renderer_completed_frame(de_renderer *r);
DE_API de_result de_renderer_wait_frame(de_renderer *r, u64 fence_value);

/** Main Extract only, after de.render.extract_views. Zero means no immutable frame is filling. */
DE_API u64 de_renderer_extract_frame(de_renderer *r);
/** Monotonic CPU-completed immutable Extract token. Zero means none; GPU lifetime is separate. */
DE_API u64 de_renderer_completed_extract_frame(de_renderer *r);

/* ---------- Tonemappers (pluggable) ---------- */
typedef enum de_builtin_tonemapper {
    DE_TM_AGX,
    DE_TM_ACES,
    DE_TM_PBR_NEUTRAL,
    DE_TM_REINHARD,
    DE_TM_NONE
} de_builtin_tonemapper;
DE_API de_tonemapper de_tonemapper_builtin(de_renderer *r, de_builtin_tonemapper which);
/** Registers a READY Slang shader asset. Import tonemap/itonemapper and tonemap/kernel,
 * implement ITonemapper, and
 * instantiate de_tonemap_pixel<MyMapper> in cs_tonemap (compute 8x8x1, TonemapPassParams).
 * Names are unique, 1..63 bytes; up to 27 custom mappers per renderer. Parameters are the first
 * param_bytes of DeCamera.tonemap_params (0..32), with the rest zeroed. Main thread, between
 * frames. The shader stays pinned until renderer or asset-system destruction. Reloads rebuild
 * before the next render kick; rejected reloads retain the last good pipeline. Handles belong to
 * this renderer and remain stable across reloads. Invalid on error (reason in the error context).
 * DENG-1243: when the renderer has a type registry, the name is also added to the reflected enum
 * de_builtin_tonemapper (value = registration order after the five built-ins), so DeCamera.tonemap
 * can select it by name. Register custom mappers before loading scenes that name them.
 * AgX param[0] > 0.5 selects Punchy; Reinhard param[0] > 0 selects white point (default 4).
 * Built-ins output display-linear Rec.709; zero camera handle selects AgX. */
DE_API de_tonemapper de_tonemapper_register(de_renderer *r, const char *name, de_shader shader,
                                            u32 param_bytes);

/* ---------- Material models (SPEC §12.6; DENG-298) ----------
 * A material model is a Slang type implementing IMaterialModel
 * (shaders/materials/material_interface.slang: resolve_gbuffer, evaluate, sample, pdf). Its id is
 * what a material's `model` selects; the vis-buffer resolve runs one kernel per model, specialised
 * for that type at compile time. Built-in ids: "standard" 0, "unlit" 1, "sprite" 2, "terrain" 3,
 * "water" 4 (sprite, terrain and water resolve as standard until their sprints). Game models get
 * ids 5 to 31 in registration order: at most 32 models in all, because material classification
 * keeps a screen tile's models in one 32-bit mask.
 */

/**
 * Registers game material model `name` (1 to 31 bytes, unique) from `module`, a READY `shader`
 * asset of `r`'s asset system whose source implements the model and instantiates the resolve
 * kernel for it:
 *
 *     import "visbuffer/resolve_model";  // relative to the source: the engine's shaders/
 *                                         // mounted with the project's sources
 *     struct ToonModel : IMaterialModel { ... }
 *     [shader("compute")] [numthreads(64, 1, 1)]
 *     void cs_resolve_model(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
 *                           uniform ResolveParams pc)
 *     { de_resolve_tiles<ToonModel>(group, thread.x, pc); }
 *
 * A type that does not implement IMaterialModel fails the shader's cook (Slang names the missing
 * requirement); a shader without that kernel is rejected here. The model's pipeline is made now;
 * later reloads of the shader do not replace it. Main thread, between frames.
 * @return the model (de_material_model_id gives its id); invalid on failure, with the reason in
 *         the error context: a NULL argument, no asset system, a bad or taken name, the shader not
 *         loaded (DE_ERR_BUSY), a shader without a valid `cs_resolve_model`, or all 32 ids taken
 *         (DE_ERR_BUSY).
 */
DE_API de_material_model de_material_model_register(de_renderer *r, const char *name,
                                                    de_shader module);
/** The model registered as `name` (a built-in name or a game model's); invalid if there is none. */
DE_API de_material_model de_material_model_find(de_renderer *r, const char *name);
/** The id of `model` (what a material's model id holds, 0..31); 0 (standard) when invalid. */
DE_API u32 de_material_model_id(de_material_model model);

/**
 * (DENG-1317) Lets game material `model` draw in DE_RENDER_PATH_FORWARD: a forward hook, the way
 * the Bevy port extends StandardMaterial (ExtendedMaterial<StandardMaterial, LayeredSurface>).
 * `module` is a READY `shader` asset whose source imports the engine's forward module and defines
 * the fragment entry `ps_forward_model` for the model's type (the same type registered with
 * de_material_model_register, so the deferred path and the forward path run one definition):
 *
 *     import "forward/forward_model";   // relative to the source: the engine's shaders/
 *     import "materials/standard/standard";
 *     struct FoilModel : IMaterialModel { ... }   // resolve_gbuffer starts from StandardModel
 *     [shader("fragment")]
 *     float4 ps_forward_model(FwdVertex i, uniform ForwardParams pc) : SV_Target
 *     { return de_forward_shade_model<FoilModel>(i, pc); }
 *
 * The model's load_params gets the material's own record (its extra rows and texture slots); its
 * resolve_gbuffer the interpolated attributes and the texture footprint. The surface is then lit
 * as the engine lights Standard (one specular lobe, clear coat, sheen), as deferred lighting
 * lights every game model. Opaque and alpha-masked surfaces only (a blended material draws as its
 * Standard base). One draw takes one hook: an instance whose submeshes use the hooked model and
 * other models shades all of them with the hook. At most 8 hooks per renderer.
 *
 * A material whose model is a game model with no hook cannot be shaded by the forward path: a view
 * on DE_RENDER_PATH_FORWARD that draws it renders with the deferred path instead (one log line,
 * no failure). Registering the hook returns the view to the forward path.
 *
 * Main thread, between frames. The pipeline is made now (one more pipeline, on the main thread).
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL renderer, `model` invalid or built in, a shader
 *         without `ps_forward_model` for this backend, or whose push constants are not
 *         ForwardParams); DE_ERR_BUSY (the shader is not loaded yet, or 8 hooks exist);
 *         DE_ERR_ALREADY_EXISTS (`model` has a hook); DE_ERR_UNSUPPORTED (the forward path is off
 *         on this device); DE_ERR_INTERNAL (the pipeline failed).
 */
DE_API de_result de_material_model_set_forward(de_renderer *r, de_material_model model,
                                               de_shader module);

/* ===================== ECS components ===================== */

typedef struct DeCamera {
    de_projection projection;
    f32 fov_y;        /* radians, perspective */
    f32 ortho_height; /* meters, orthographic */
    f32 near_z;
    de_view view;       /* zero = main view */
    f32 exposure_ev100; /* NaN = auto exposure */
    de_tonemapper tonemapper;
    f32 tonemap_params[8];
    /** DENG-1215: the built-in tonemapper by name (reflected enum de_builtin_tonemapper: agx, aces,
     * pbr_neutral, reinhard, none). Used while `tonemapper` is zero; default and zero = AgX.
     * DENG-1243: de_tonemapper_register appends each custom mapper to that enum by name (value 5
     * and up, in registration order), so it shows in the select; a value with no mapper = AgX. */
    de_builtin_tonemapper tonemap;
} DeCamera;

typedef struct DeMeshRenderer {
    de_mesh mesh;
    de_material materials[8]; /* per submesh; zero = mesh default */
    u32 layer_mask;
    bool cast_shadows, visible_in_rt;
    /** DENG-1320: the draw-order key of the mesh among near-coplanar neighbours (stacked cards). A
     * higher key draws in front of a lower one. Forward path: the key orders the translucent
     * draws (before depth) and biases the depth of opaque and translucent draws towards the
     * camera by key x 2^-13 of the view distance (key clamped to +-1023), so a card with a higher
     * key wins over a lower one that lies within that margin whatever the camera does. 0 (default)
     * for every mesh: no bias, the draw order of before. */
    i16 sort_key;
} DeMeshRenderer;

/**
 * DENG-830: a screen-door (dithered) fade for the DeMeshRenderer on the same entity. The visibility
 * pass drops a fixed 4x4 ordered-dither share of the mesh's pixels, so a fade needs no blending and
 * no sorting. `fade_out` is the share removed, in [0,1]: 0 draws the mesh whole (as if the
 * component were absent) and 1 removes it. With `invert` the mask is the exact complement: the
 * pixels a plain fade of `fade_out` removes are the ones an inverted fade of `1 - fade_out` keeps,
 * so two meshes that cross-fade with the same value cover every pixel once. The world partition
 * sets it on a cell's far proxy and on the cell's own meshes while they cross-fade.
 */
typedef struct DeRenderFade {
    f32 fade_out;
    bool invert;
} DeRenderFade;

typedef enum de_light_kind {
    DE_LIGHT_DIRECTIONAL,
    DE_LIGHT_POINT,
    DE_LIGHT_SPOT,
    DE_LIGHT_RECT,
    DE_LIGHT_DISK
} de_light_kind;
typedef struct DeLight {
    de_light_kind kind;
    de_vec3 color; /* linear */
    f32 intensity; /* lux (directional), lumens (local), nits (area) */
    f32 range;     /* meters; 0 = physical falloff cutoff */
    f32 spot_inner, spot_outer;
    de_vec2 area_size;
    f32 source_radius; /* directional: angular radius (radians); local: radius (metres) */
    bool cast_shadows;
    u32 view_mask; /**< Analytic-light view inclusion bits; 0 or ~0u = all views (legacy default).
                    */
    /* DENG-1270: per-light shadow tuning. Zero in every field = today's behaviour. */
    f32 shadow_depth_bias;  /**< Scale of the slope-scaled depth bias; 0 = default (1). Raise it
                             * to stop acne, lower it to stop peter-panning. Range 1/64 to 64. */
    f32 shadow_normal_bias; /**< Scale of the receiver offset along the normal; 0 = default (1).
                             * Range 1/64 to 64 for local lights. */
    f32 shadow_distance;    /**< Directional only, metres from the camera; 0 = `r.shadow_distance`.
                             * Beyond it this light casts no cascade shadow. */
    bool contact_shadows;   /**< Opt in to screen-space contact shadows for this light. Off by
                             * default. While `r.contact_shadow_length` is 0 only opted-in lights
                             * get them (0.3 m); otherwise they also take a contact slot before
                             * lights that are not opted in. */
    f32 contact_shadow_length;    /**< Ray length in metres; 0 = `r.contact_shadow_length`. */
    f32 contact_shadow_thickness; /**< Occluder thickness in metres (a thicker value catches
                                   * thin objects lying on a surface); 0 = global. */
} DeLight;

/** Local radiance influence. Extent is half size (sphere uses extent.x), in metres. */
typedef enum de_probe_shape { DE_PROBE_BOX, DE_PROBE_SPHERE } de_probe_shape;
typedef enum de_probe_update {
    DE_PROBE_ONCE,
    DE_PROBE_ON_REQUEST,
    DE_PROBE_EVERY_N_FRAMES
} de_probe_update;
typedef struct DeReflectionProbe {
    de_probe_shape shape;
    de_vec3 extent;
    f32 blend_distance;
    bool box_projection;
    u32 resolution; /**< 0 = 128; otherwise 64, 128 or 256. */
    de_probe_update update;
    u32 update_interval; /**< Frames between periodic updates; 0 = 60. */
    i32 priority;        /**< Higher priority captures and blends first; ties use entity bits. */
    f32 intensity;
    de_blob bake; /**< Optional versioned .deprobe blob; stale settings trigger capture. */
} DeReflectionProbe;
/** Schedule a probe for recapture. Main thread, between Extract kicks. */
DE_API de_result de_render_probe_request_update(de_renderer *r, de_entity entity);

typedef struct DeEnvironment {
    de_texture hdri; /* zero = procedural sky (DeSky) */
    f32 intensity;
    f32 rotation;
} DeEnvironment;

/* Standard material parameters as stored in material assets (glTF + KHR extensions). */
typedef struct de_standard_material {
    de_vec4 base_color;
    de_texture base_color_tex;
    f32 metallic, roughness;
    de_texture metal_rough_tex;
    de_texture normal_tex;
    f32 normal_scale;
    de_texture occlusion_tex;
    de_vec3 emissive;
    f32 emissive_strength;
    de_texture emissive_tex;
    f32 ior, specular;
    de_vec3 specular_color;
    f32 clearcoat, clearcoat_roughness;
    de_texture clearcoat_normal_tex;
    de_vec3 sheen_color;
    f32 sheen_roughness;
    f32 transmission;
    f32 thickness;
    de_vec3 attenuation_color;
    f32 attenuation_distance;
    f32 diffuse_transmission;
    f32 subsurface;
    de_vec3 subsurface_radius;
    f32 anisotropy, anisotropy_rotation;
    f32 iridescence, iridescence_ior, iridescence_thickness_min, iridescence_thickness_max;
    f32 alpha_cutoff;
    u32 alpha_mode; /* opaque, mask, blend */
    bool double_sided, unlit;
    /* DENG-302: KHR_materials_diffuse_transmission's colour factor, linear (cooked default white;
     * a zeroed struct is black). */
    de_vec3 diffuse_transmission_color;
    /* DENG-1179: how a blended material (alpha_mode blend) composites in the forward transparent
     * pass, a de_material_blend. Zero (OVER) is the default and the behaviour before this field;
     * ignored for opaque and mask materials. */
    u32 blend;
} de_standard_material;

/* de_standard_material.blend (DENG-1179). Colours are premultiplied by alpha a; c is the shaded
 * colour (Unlit: base colour x vertex colour x texture, plus emission for OVER and ADD).
 *   OVER      dst = c*a + dst*(1 - a)          the default: a black material at alpha a darkens
 *                                             the image by (1 - a), Unlit or not.
 *   ADD       dst = c*a + dst                  light only (glows, flares); never darkens.
 *   MULTIPLY  dst = dst*(1 - a + a*base)       tints or darkens: base = base colour x vertex
 *                                             colour x texture, no lighting or emission. */
typedef enum de_material_blend {
    DE_MATERIAL_BLEND_OVER = 0,
    DE_MATERIAL_BLEND_ADD = 1,
    DE_MATERIAL_BLEND_MULTIPLY = 2
} de_material_blend;

/* ---------- Material instances (SPEC §12.6; DENG-302) ----------
 * Every material is a parameter block in one bindless buffer: a loaded `material` asset (cooked
 * from a model or a `.mat.toml` file), or a runtime instance, a copy of another material for
 * per-entity tweaks. Changing parameters never creates or rebuilds a pipeline: the renderer
 * uploads the changed blocks at the next frame, and a change of the features a material uses
 * (clearcoat 0 -> 0.5) selects another of the shader permutations compiled when the renderer was
 * made (de_render_stats.permutations_per_model, material_permutation_switches). These are
 * main-thread calls, between frames; the change shows from the next frame on.
 */

/**
 * Sets every parameter of material `m` (READY asset or runtime instance) to `*params`, textures
 * included: the six texture fields replace those slots (zero clears one; the caller keeps those
 * textures loaded); slots de_standard_material has no field for keep their textures.
 * Explicit de_material_set_gpu_texture overrides persist until separately cleared. `unlit`
 * switches a built-in material between the Standard and Unlit models. A hot reload of an asset
 * replaces what this set with the cooked values.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL `r` or `params`, an invalid or stale `m`, an
 *         `alpha_mode` above 2); DE_ERR_BUSY (the asset is not loaded yet).
 */
DE_API de_result de_material_set_params(de_renderer *r, de_material m,
                                        const de_standard_material *params);
/** GPU texture override slots for a runtime Standard/Unlit material instance. */
typedef enum de_material_texture_slot {
    DE_MATERIAL_TEXTURE_BASE_COLOR,
    DE_MATERIAL_TEXTURE_METAL_ROUGH,
    DE_MATERIAL_TEXTURE_NORMAL,
    DE_MATERIAL_TEXTURE_OCCLUSION,
    DE_MATERIAL_TEXTURE_EMISSIVE,
    DE_MATERIAL_TEXTURE_CLEARCOAT_NORMAL
} de_material_texture_slot;
/** Main thread, between frames; never from a render hook. Overrides one asset texture
 * slot of a live runtime material instance. A zero texture removes the override and restores
 * the asset slot. de_material_set_params does not remove GPU overrides.
 *
 * The texture must belong to this renderer's device: an ordinary, single-sampled, sampled
 * 2D colour texture (no integer format, array, depth, swapchain or transient texture). The instance
 * retains its GPU generation/descriptor; the caller retains ownership and must eventually call
 * de_gpu_texture_destroy. Replacing/clearing a binding or destroying its instance drains
 * outstanding render/GPU work before releasing the old generation. Clones retain bindings.
 *
 * A producer view targeting this texture must precede every consuming view by view order.
 * Exclude monitor geometry from its producer using camera/view layer masks: sampling a
 * current target or a target produced later in the frame rejects that consumer view.
 * Textures without an active producer view must already be in DE_ACCESS_SHADER_READ.
 * Resize by creating a new texture, retargeting the producer view, replacing this binding,
 * then destroying the old caller-owned texture. Failed binding leaves the old slot intact.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT for invalid/stale/non-instance material, slot,
 * texture or unsupported texture shape/usage. No ownership transfers on failure.
 */
DE_API de_result de_material_set_gpu_texture(de_renderer *r, de_material instance,
                                             de_material_texture_slot slot, de_gpu_texture texture);
/** The parameters of material `m` into `*out` (as de_material_set_params takes them).
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT, DE_ERR_BUSY (not loaded). */
DE_API de_result de_material_get_params(de_renderer *r, de_material m, de_standard_material *out);
/**
 * A runtime instance of READY material `base`: a copy of its parameters, textures and model that
 * de_material_set_params changes without touching `base`. Use it like any material
 * (DeMeshRenderer.materials). It does not keep `base` or its textures loaded. At most 16384
 * instances are alive at once. GPU overrides retain their own leases; cloning fails if an
 * override's owner already requested destruction (existing bindings remain usable).
 * @return the instance; invalid on failure, with the reason in the error context (NULL `r`, an
 *         invalid `base`, DE_ERR_BUSY for a `base` not loaded yet, DE_ERR_OUT_OF_MEMORY).
 */
DE_API de_material de_material_create_instance(de_renderer *r, de_material base);
/** Destroys runtime instance `m` (its handle becomes stale; instances that still use it draw the
 * default material). Not for asset materials (release their load handles). */
DE_API void de_material_destroy_instance(de_renderer *r, de_material m);

/* ---------- Layered materials (DENG-935) ----------
 * The engine model "layered": a Standard base (its base colour, normal, roughness and metallic
 * parameters and textures) under a stack of up to DE_LAYERED_MAX_LAYERS layers. Each layer has a
 * colour (x an optional colour texture), a blend, its own roughness, metallic, specular and clear
 * coat, a coverage (opacity x the layer's channel of the mask texture), and a thin-film
 * iridescence whose film thickness moves with the view direction, the app's tilt and an optional
 * pattern texture. The model has no presets: an app or a cooked `.mat.toml` sets the layers.
 *
 * Textures (de_layered_material's, or a cooked material's slots `mask`, `layer<i>` and
 * `pattern<i>`): a mask (linear: R, G, B, A cover layers 0 to 3; none = full coverage), a colour
 * texture per layer (x the layer's colour), and a pattern per layer (R scales the film, G shifts
 * its thickness; UVs x pattern_scale). They take the Standard texture slots 5 to 13 (clear coat,
 * sheen, specular, transmission, thickness), which a layered material does not use.
 *
 * Cost per pixel of the resolve (docs/render/layered-material.md): 5 Standard texture fetches,
 * 1 mask fetch, up to 2 fetches per layer, and one thin-film evaluation (about 30 ALU) per layer
 * with iridescence > 0; the deferred lighting is Standard's (one specular lobe; the coat is folded
 * into it). A blended (DE_ALPHA_BLEND) layered material draws in the forward pass as its Standard
 * base, without layers.
 */
#define DE_LAYERED_MAX_LAYERS 4u

/** How a layer's colour combines with the colour below it (then lerped by the coverage). */
typedef enum de_layer_blend {
    DE_LAYER_BLEND_MIX = 0,      /**< the layer's colour */
    DE_LAYER_BLEND_MULTIPLY = 1, /**< below x layer */
    DE_LAYER_BLEND_ADD = 2,      /**< below + layer */
    DE_LAYER_BLEND_SCREEN = 3    /**< 1 - (1 - below)(1 - layer) */
} de_layer_blend;

/** One layer. Ranges are checked by de_layered_material_validate. */
typedef struct de_material_layer {
    de_vec4 color;     /**< linear RGB 0..65504, A coverage 0..1 */
    f32 roughness;     /**< 0..1 */
    f32 metallic;      /**< 0..1 */
    f32 specular;      /**< 0..1: dielectric F0 scale */
    f32 coat;          /**< 0..1: clear coat strength (folded into the specular lobe) */
    f32 coat_roughness; /**< 0..1 */
    f32 opacity;       /**< 0..1: scales the coverage */
    f32 iridescence;   /**< 0..1: thin-film strength (0 skips the film) */
    f32 iridescence_ior; /**< 1..3 */
    f32 thickness_min; /**< nm, 0 <= min <= max <= 2000 */
    f32 thickness_max; /**< nm */
    f32 pattern_scale; /**< (0, 1024]: the pattern texture's UV scale */
    u32 blend;         /**< de_layer_blend */
} de_material_layer;

/** A layer stack. */
typedef struct de_layered_material {
    u32 layer_count; /**< 0 to DE_LAYERED_MAX_LAYERS (0: the Standard base alone) */
    de_material_layer layers[DE_LAYERED_MAX_LAYERS];
    de_vec2 tilt;    /**< -1..1: the app's tilt (for example a device's attitude), added to the
                          view in the surface's tangent frame */
    f32 view_weight; /**< 0..1: how much the real view direction counts (0: the tilt alone) */
    de_texture mask_tex;                          /**< optional (invalid: full coverage) */
    de_texture color_tex[DE_LAYERED_MAX_LAYERS];   /**< optional, sRGB */
    de_texture pattern_tex[DE_LAYERED_MAX_LAYERS]; /**< optional, linear */
} de_layered_material;

/** No layers, tilt 0, view weight 1; every layer white, roughness 0.5, dielectric, full
 * coverage, no coat or film, film IOR 1.3 and 100 to 400 nm, pattern scale 1, MIX. */
DE_API de_layered_material de_layered_material_default(void);
/** True if `m` is valid; else false with the first problem in `why` (`cap` bytes, nullable). */
DE_API bool de_layered_material_validate(const de_layered_material *m, char *why, size_t cap);
/**
 * The "layered" model, registered on first call from the engine's `material_layered` shader.
 * Cooked materials with `model = "layered"` render as Standard until this has been called once.
 * Main thread, between frames.
 * @return the model; invalid on failure, with the reason in the error context.
 */
DE_API de_material_model de_material_model_layered(de_renderer *r);
/**
 * Makes material `m` layered with `layers` (validated; copied), or plain Standard again with
 * NULL (which also clears texture slots 5 to 13). Registers the model if needed. Takes effect at
 * the next frame. The textures are not kept loaded: keep them while the material uses them. On
 * a layered material, de_material_set_params leaves the layer textures alone.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT for a bad handle or invalid layers (the error context
 *         names the field); the registration's error.
 */
DE_API de_result de_material_set_layered(de_renderer *r, de_material m,
                                         const de_layered_material *layers);
/** Copies `m`'s layers to `out`; false (and `out` the default) if `m` is not layered. */
DE_API bool de_material_get_layered(de_renderer *r, de_material m, de_layered_material *out);
/** Sets the tilt of layered material `m` (each clamped to -1..1); cheap, for every frame.
 * DE_ERR_INVALID_ARGUMENT if `m` is not layered. */
DE_API de_result de_material_set_tilt(de_renderer *r, de_material m, f32 x, f32 y);

/** Copies model-space pose x inverse-bind matrices. Omitted palettes retain their last pose.
 * Zero joints selects the bind pose. Main-thread PostUpdate; Extract copies an immutable pose
 * for its frame, so later simulation updates cannot affect an already extracted frame.
 * Storage grows only when needed; despawned entities release their staged palettes. */
DE_API void de_render_set_skin_palette(de_renderer *r, de_entity entity, const de_affine *joints,
                                       u32 joint_count);

/* ---------- 2D ---------- */
typedef enum de_plane_2d { DE_PLANE_SIDE_XZ, DE_PLANE_TOP_XY } de_plane_2d;

typedef struct DeSprite {
    de_texture texture; /* or atlas */
    de_vec4 uv_rect;    /* atlas region */
    de_vec2 size;       /* meters */
    de_vec2 pivot;      /* 0..1 */
    de_vec4 color;
    de_texture normal_tex, rough_metal_tex, emissive_tex, height_tex;
    f32 thickness;    /* meters, for RT shadows */
    i16 layer, order; /* translucent sorting */
    bool flip_x, flip_y, translucent, cast_shadows;
    /** Draw the texel colour x `color` as the final colour, with no lighting (the Unlit model,
     * DENG-763). The colour skips the 8-bit G-buffer, so with tonemapper NONE, exposure 1
     * (exposure_ev100 = -log2(1.2)), no bloom or grading and an sRGB output, each texel reaches
     * the output unchanged (pixel art). The lighting maps (normal, rough/metal, emissive,
     * height) are ignored. The sprite still casts shadows when `cast_shadows` is set.
     * false: lit, the Sprite model. */
    bool unlit;
} DeSprite;

typedef struct de_pixel_art_settings {
    u32 internal_width, internal_height; /* e.g. 480x270 */
    bool integer_scale_only;             /* false = sharp-bilinear fractional */
    bool snap_camera, snap_sprites, smooth_subpixel_scroll;
    de_texture palette_lut; /* optional */
    f32 dither_strength;
    de_vec4 letterbox_color; /**< clear outside the upscaled image; default opaque black */
    /** DENG-917: fit and centre the image inside the window's safe area (de_window_safe_area)
     * instead of the whole viewport; see "Viewport and safe area" below. false: unchanged. */
    bool fit_safe_area;
} de_pixel_art_settings;
/** Enables pixel rendering with a copied configuration; NULL disables it. Zero dimensions
 * select 480x270. Rendering ignores render_scale/dynamic resolution and temporal upscalers;
 * output/UI remain at the view's viewport resolution. */
DE_API void de_view_set_pixel_art(de_renderer *r, de_view v, const de_pixel_art_settings *s);
DE_API void de_render_set_2d_plane(de_renderer *r, de_plane_2d plane);

/* ---------- 2D materials (DENG-985) ----------
 * Screen-space 2D quads (sprites, UI panels, effects) drawn with a material: a fragment shader,
 * up to DE_MATERIAL_2D_MAX_PARAM_BYTES of parameters, up to DE_MATERIAL_2D_MAX_TEXTURES extra
 * textures and a blend mode. They draw straight onto the view's colour on every backend:
 * DE_2D_STAGE_SCENE after the transparent pass (HDR scene colour, before tonemapping),
 * DE_2D_STAGE_OVERLAY with the UI (after tonemapping, at the UI's white level). Quads that share
 * (view, stage) draw in (layer, submission) order; neighbouring quads with the same material are
 * one instanced draw, so a material change or a post breaks the batch.
 *
 * A custom shader imports "sprite2d/sprite2d_common" and has `vs_main` (one line that returns
 * de_sprite2d_vertex) and a fragment entry (desc.ps_entry) that returns premultiplied colour;
 * the module's header documents the ABI. Its push-constant block is at most 112 bytes. The
 * built-in shader (desc.shader zero) draws the quad's texture x its colour x texture slot 0.
 *
 * A post (de_render_2d_post) runs a material once over the whole view: the material reads a copy
 * of the view colour so far (de_sprite2d_scene) and blends its result back onto the view.
 *
 * Threads: main thread. Draws and posts are collected until the next frame's kick and drawn in
 * that frame only (immediate mode); call them again each frame. No heap allocation per frame:
 * the quad buffers are created with the first material.
 */
#define DE_MATERIAL_2D_MAX_PARAM_BYTES 64u
#define DE_MATERIAL_2D_MAX_TEXTURES    4u
#define DE_MATERIAL_2D_MAX             64u   /**< live materials per renderer */
#define DE_RENDER_2D_MAX_QUADS         16384u /**< quads per frame; more are dropped and counted */
#define DE_RENDER_2D_MAX_BATCHES       1024u  /**< draw/post calls per frame; more are dropped */

/** How a 2D material's premultiplied colour (c, a) combines with the target (d, da). */
typedef enum de_blend_2d {
    DE_BLEND_2D_ALPHA,    /**< c + d*(1-a): premultiplied "over" (the default) */
    DE_BLEND_2D_ADD,      /**< c + d */
    DE_BLEND_2D_MULTIPLY, /**< c*d + d*(1-a) */
    DE_BLEND_2D_SCREEN,   /**< c + d*(1-c) */
    DE_BLEND_2D_OPAQUE,   /**< c */
    DE_BLEND_2D_COUNT
} de_blend_2d;

/** Where 2D quads draw in the view's frame. */
typedef enum de_2d_stage {
    DE_2D_STAGE_SCENE,   /**< DE_HOOK_AFTER_TRANSPARENT: scene colour, tonemapped with the scene */
    DE_2D_STAGE_OVERLAY, /**< DE_HOOK_UI: the output, at ui_white_multiplier. Against the retained
                              UI this order depends on which was created first; prefer BELOW_UI or
                              ABOVE_UI. */
    DE_2D_STAGE_BELOW_UI, /**< DENG-1304: the output at DE_HOOK_BEFORE_UI: always under the UI */
    DE_2D_STAGE_ABOVE_UI, /**< DENG-1304: the output at DE_HOOK_AFTER_UI: always over the UI (drag
                               ghosts) */
    DE_2D_STAGE_COUNT
} de_2d_stage;

/** `(de_material_2d_desc){0}` is valid: the built-in shader, premultiplied alpha, no params. */
typedef struct de_material_2d_desc {
    de_shader shader;     /**< zero: the built-in "sprite2d" shader */
    const char *ps_entry; /**< NULL: "ps_main"; the vertex entry is always "vs_main" */
    de_blend_2d blend;
    u32 param_bytes;      /**< 0..64, a multiple of 4 */
    const void *params;   /**< param_bytes initial bytes; NULL: zeros */
    de_gpu_texture textures[DE_MATERIAL_2D_MAX_TEXTURES]; /**< zero: empty (samples white) */
    bool nearest;         /**< point-sample the material's textures and quads (pixel art) */
    const char *name;     /**< for messages and the GPU debugger; copied; NULL: "material2d" */
} de_material_2d_desc;
DE_HANDLE(de_material_2d);

/** Creates a 2D material and its pipeline. A custom shader is pinned until destroy. Errors:
 * INVALID_ARGUMENT (bad desc, shader without the entries, push block over 112 bytes), BUSY
 * (DE_MATERIAL_2D_MAX live). Zero handle on failure (error context set). Main thread. */
DE_API de_material_2d de_material_2d_create(de_renderer *r, const de_material_2d_desc *desc);
/** Waits for in-flight rendering, then frees the material. Queued draws with it are dropped.
 * Stale and zero handles are ignored. Main thread; never from a render hook. */
DE_API void de_material_2d_destroy(de_renderer *r, de_material_2d m);
/** Copies `bytes` into the material's parameters at `offset` (both multiples of 4, inside
 * param_bytes). Draws already queued this frame use the new values. Main thread. */
DE_API de_result de_material_2d_set_params(de_renderer *r, de_material_2d m, u32 offset,
                                           const void *data, u32 bytes);
/** Sets texture `slot` (< DE_MATERIAL_2D_MAX_TEXTURES); zero clears it. The texture must stay
 * alive while frames that use it are in flight. Main thread. */
DE_API de_result de_material_2d_set_texture(de_renderer *r, de_material_2d m, u32 slot,
                                            de_gpu_texture texture);

/** One 2D quad, in the view's output pixels (origin top left, y down). */
typedef struct de_quad_2d {
    de_vec4 rect;           /**< x, y, width, height; width and height > 0 */
    de_vec4 uv;             /**< u0, v0, u1, v1; all zero: 0, 0, 1, 1 */
    de_vec4 color;          /**< straight alpha; multiplies the texture */
    de_vec4 custom;         /**< passed to the shader as is (Sprite2DVertex.custom) */
    f32 rotation;           /**< radians about the rect's centre, clockwise on screen */
    de_gpu_texture texture; /**< zero: white */
    bool nearest;           /**< point-sample `texture` even if the material does not */
} de_quad_2d;

typedef struct de_draw_2d {
    de_view view; /**< zero: the main view */
    de_2d_stage stage;
    i32 layer;    /**< lower layers draw first; equal layers in submission order */
    de_material_2d material; /**< zero: a built-in default material (ALPHA) */
    const de_quad_2d *quads;
    u32 count;
} de_draw_2d;

/** Queues quads for the next frame. Quads past DE_RENDER_2D_MAX_QUADS are dropped (counted in
 * de_render_2d_stats.dropped). Errors: INVALID_ARGUMENT (NULL, bad stage, stale material,
 * non-finite or empty rect). Main thread. */
DE_API de_result de_render_2d_draw(de_renderer *r, const de_draw_2d *draw);
/** Queues a full-view post with `material` at (view, stage, layer): it sees everything drawn
 * before it in that stage. Main thread. */
DE_API de_result de_render_2d_post(de_renderer *r, de_view view, de_2d_stage stage, i32 layer,
                                   de_material_2d material);

typedef struct de_render_2d_stats {
    u32 quads;      /**< quads in the last kicked frame */
    u32 batches;    /**< batches (draws plus posts) after merging */
    u32 posts;      /**< posts in the last kicked frame */
    u32 dropped;    /**< quads or calls dropped at the limits in the last kicked frame */
    u32 draw_calls; /**< GPU draws recorded in the last rendered frame */
    u32 materials;  /**< live 2D materials */
} de_render_2d_stats;
DE_API de_render_2d_stats de_render_2d_get_stats(de_renderer *r);

/* ---------- 2D particles (DENG-987) ----------
 * CPU particle emitters for 2D scenes and UI, drawn as quads through de_render_2d_draw. One
 * de_particles_2d is one emitter with a fixed pool of particles: create allocates everything,
 * and update, burst and draw never allocate. Positions, sizes and velocities are in the view's
 * output pixels (origin top left, y down), so a positive gravity.y falls.
 *
 * Simulation: each update runs fixed-order steps of at most DE_PARTICLES_2D_MAX_STEP seconds.
 * A step ages and moves the live particles (gravity, then drag, then position and rotation),
 * frees the expired ones, then spawns that step's continuous (rate) and burst particles. All
 * random numbers come from the emitter's own de_rng stream, seeded from desc.seed, so the same
 * seed and the same sequence of calls give the same particles on a given build and platform
 * (de_particles_2d_checksum compares them). When the pool is full, new particles are dropped and
 * counted, never recycled.
 *
 * Look: size and colour follow curves over each particle's normalised age (0 at birth, 1 at
 * death), multiplied by per-particle start values. A texture may be an atlas of cols x rows
 * frames, played over the lifetime or at a frame rate. The material (desc.material, or one the
 * emitter creates for desc.blend) sets the shader and blend mode.
 *
 * Threads: an emitter is not thread-safe. Draw from the main thread (de_render_2d_draw rules).
 */
#define DE_PARTICLES_2D_MAX_POOL   DE_RENDER_2D_MAX_QUADS /**< largest pool per emitter */
#define DE_PARTICLES_2D_CURVE_KEYS 8u                     /**< keys per curve or gradient */
#define DE_PARTICLES_2D_MAX_BURSTS 4u
#define DE_PARTICLES_2D_MAX_STEP   (1.0f / 30.0f)         /**< longest simulation step, s */
#define DE_PARTICLES_2D_MAX_DT     0.25f                  /**< longer updates are clamped */

/** Piecewise-linear scalar curve over t in [0, 1]. Keys have ascending `t` in [0, 1]; before the
 * first key the curve holds the first value, after the last key the last value. count 0: 1. */
typedef struct de_particle_curve {
    u32 count;
    f32 t[DE_PARTICLES_2D_CURVE_KEYS];
    f32 value[DE_PARTICLES_2D_CURVE_KEYS];
} de_particle_curve;

/** Piecewise-linear straight-alpha colour curve, the same rules; count 0: white (1, 1, 1, 1). */
typedef struct de_particle_gradient {
    u32 count;
    f32 t[DE_PARTICLES_2D_CURVE_KEYS];
    de_vec4 color[DE_PARTICLES_2D_CURVE_KEYS];
} de_particle_gradient;

/** Evaluates a curve at t (clamped to [0, 1]). A NULL or empty curve gives 1. */
DE_API f32 de_particle_curve_eval(const de_particle_curve *c, f32 t);
/** Evaluates a gradient at t (clamped to [0, 1]). A NULL or empty gradient gives white. */
DE_API de_vec4 de_particle_gradient_eval(const de_particle_gradient *g, f32 t);

/** Where new particles start, in the emitter's frame (its position and rotation). */
typedef enum de_emitter_shape_2d {
    DE_EMITTER_SHAPE_2D_POINT,  /**< at the emitter's position */
    DE_EMITTER_SHAPE_2D_CIRCLE, /**< uniform in a disc of radius size.x (edge_only: on its rim) */
    DE_EMITTER_SHAPE_2D_RECT,   /**< uniform in a rect of half extents size (edge_only: on its
                                     outline) */
    DE_EMITTER_SHAPE_2D_LINE,   /**< uniform on a segment of half length size.x along local +x */
    DE_EMITTER_SHAPE_2D_COUNT
} de_emitter_shape_2d;

/** How atlas frames advance. */
typedef enum de_particle_frames_2d {
    DE_PARTICLE_FRAMES_2D_LIFETIME, /**< frames spread evenly over each particle's life */
    DE_PARTICLE_FRAMES_2D_FPS,      /**< frames_per_second, looping */
    DE_PARTICLE_FRAMES_2D_COUNT
} de_particle_frames_2d;

/** A burst: `count` particles at `time` seconds into each emitter cycle, repeated `cycles` times
 * (0: once) every `interval` seconds. */
typedef struct de_particle_burst_2d {
    f32 time;
    u32 count;
    u32 cycles;
    f32 interval;
} de_particle_burst_2d;

/** An emitter. `(de_particles_2d_desc){0}` is valid: a 256-particle pool that emits nothing until
 * de_particles_2d_burst, white 8 px particles that live 1 s, no texture, alpha blend. Ranges
 * (`*_min`, `*_max`) pick uniformly between the two; a max below its min is the min. */
typedef struct de_particles_2d_desc {
    const de_allocator *allocator; /**< NULL: de_heap_allocator() */
    u32 max_particles;             /**< pool size; 0: 256; at most DE_PARTICLES_2D_MAX_POOL */
    u32 seed;                      /**< random stream; de_particles_2d_reset can change it */

    /* Emission. */
    f32 rate;     /**< continuous particles per second; 0: none */
    f32 duration; /**< length of one emitter cycle in seconds; 0: endless (bursts fire once) */
    bool loop;    /**< restart the cycle (and its bursts) at the end; false: stop emitting */
    bool start_paused; /**< start with emission off (de_particles_2d_set_emitting) */
    u32 burst_count;
    de_particle_burst_2d bursts[DE_PARTICLES_2D_MAX_BURSTS];

    /* Shape. */
    de_emitter_shape_2d shape;
    de_vec2 shape_size; /**< CIRCLE: radius in x; RECT: half extents; LINE: half length in x */
    bool edge_only;     /**< CIRCLE and RECT: spawn on the outline only */
    bool local_space;   /**< particles follow later emitter moves (drawn at emitter + offset) */

    /* Motion. */
    f32 lifetime_min, lifetime_max; /**< seconds; lifetime_min 0: 1 s */
    f32 speed_min, speed_max;       /**< px/s */
    f32 direction;      /**< radians, 0 = +x, clockwise on screen, relative to the emitter */
    f32 spread;         /**< full cone width in radians around `direction` */
    bool radial;        /**< direction points out from the shape's centre (POINT: random) */
    de_vec2 gravity;    /**< px/s^2, screen space */
    f32 drag;           /**< 1/s; velocity scales by 1 / (1 + drag * dt) each step */
    f32 rotation_min, rotation_max;                 /**< start rotation, radians */
    f32 angular_velocity_min, angular_velocity_max; /**< radians/s */

    /* Look. */
    f32 size_min, size_max; /**< start size in px (square quads); size_min 0: 8 px */
    de_particle_curve size_over_life;      /**< multiplies the start size */
    de_vec4 color_min, color_max; /**< start colour, straight alpha; max zero: min; both: white */
    de_particle_gradient color_over_life;  /**< multiplies the start colour */
    de_gpu_texture texture;                /**< zero: white */
    u32 atlas_cols, atlas_rows;            /**< 0: 1 */
    u32 frame_count;                       /**< 0: atlas_cols * atlas_rows */
    de_particle_frames_2d frame_mode;
    f32 frames_per_second;                 /**< FPS mode */
    bool random_start_frame;
    de_material_2d material; /**< non-zero: draw with it (blend is ignored); the caller owns it */
    de_blend_2d blend;       /**< with material zero and blend not ALPHA, the emitter creates a
                                  built-in material with this blend (needs the renderer) */
    bool nearest;            /**< point-sample the texture (pixel art) */
} de_particles_2d_desc;

typedef struct de_particles_2d de_particles_2d;

/** Creates an emitter. `r` may be NULL for simulation only (tests, servers); then
 * de_particles_2d_draw fails and desc.blend must be ALPHA or desc.material set. Errors:
 * INVALID_ARGUMENT (NULL out or desc, a bad enum, a non-finite or negative value, a pool over
 * DE_PARTICLES_2D_MAX_POOL, too many bursts or curve keys, unsorted curve keys), OUT_OF_MEMORY,
 * and the errors of de_material_2d_create. */
DE_API de_result de_particles_2d_create(de_renderer *r, const de_particles_2d_desc *desc,
                                        de_particles_2d **out);
/** Frees the emitter and any material it created. NULL is ignored. Main thread when it owns a
 * material. */
DE_API void de_particles_2d_destroy(de_particles_2d *p);
/** Moves the emitter. New particles start here; local-space particles move with it. */
DE_API void de_particles_2d_set_transform(de_particles_2d *p, de_vec2 position, f32 rotation);
/** Turns continuous and burst emission on or off. Live particles keep simulating. */
DE_API void de_particles_2d_set_emitting(de_particles_2d *p, bool emitting);
/** Removes every particle, rewinds the cycle and reseeds the random stream with `seed`. */
DE_API void de_particles_2d_reset(de_particles_2d *p, u32 seed);
/** Spawns up to `count` particles now (also while emission is off). Returns how many fit. */
DE_API u32 de_particles_2d_burst(de_particles_2d *p, u32 count);
/** Advances the simulation by dt seconds (clamped to [0, DE_PARTICLES_2D_MAX_DT]) in steps of at
 * most DE_PARTICLES_2D_MAX_STEP. Non-finite dt is ignored. */
DE_API void de_particles_2d_update(de_particles_2d *p, f32 dt);
/** Writes the live particles' quads (pool order) to `out`, at most `capacity`; returns how many
 * were written. Particles whose size or alpha is zero are skipped. */
DE_API u32 de_particles_2d_build_quads(const de_particles_2d *p, de_quad_2d *out, u32 capacity);
/** Queues the live particles through de_render_2d_draw at (view, stage, layer). Errors:
 * INVALID_ARGUMENT (NULL, no renderer), and those of de_render_2d_draw. Main thread. */
DE_API de_result de_particles_2d_draw(de_particles_2d *p, de_view view, de_2d_stage stage,
                                      i32 layer);

typedef struct de_particles_2d_stats {
    u32 alive;        /**< live particles */
    u32 capacity;     /**< pool size */
    u64 emitted;      /**< particles spawned since create or reset */
    u64 dropped;      /**< spawns refused because the pool was full */
    f32 time;         /**< seconds into the current cycle */
    bool emitting;
} de_particles_2d_stats;
DE_API de_particles_2d_stats de_particles_2d_get_stats(const de_particles_2d *p);
/** FNV-1a of the live particles' state in pool order, the counters and the random stream: equal
 * values mean equal simulations. */
DE_API u64 de_particles_2d_checksum(const de_particles_2d *p);

/* ---------- Viewport and safe area (DENG-917) ----------
 * Two ways to keep a pixel-art image clear of notches, rounded corners and the home indicator:
 *
 * - de_pixel_art_settings.fit_safe_area: the view's output keeps its viewport, but the image is
 *   fitted (integer or fractional scale, as integer_scale_only says) and centred inside the part
 *   of the viewport that is inside de_window_safe_area() of the renderer's window. The rest is
 *   letterbox_color. The rect is computed again at every Extract, so it follows rotation, resize
 *   and DE_EV_WINDOW_SAFE_AREA with no call from the game. It applies only to a view that
 *   renders to the swapchain (zero target); a render-to-texture view or a renderer without a
 *   window has no insets. When the viewport has no part inside the safe area, the whole
 *   viewport is used.
 * - de_view_set_viewport: the game places the view itself.
 *
 * Either way de_view_frame_info.content_px (de_view_layout_info, de_renderer_extract_view_info)
 * is the rect the image is drawn into, and de_ui pointer mapping uses the same rect.
 */
/**
 * Moves view `v` to `viewport`: normalized x, y, w, h of its target (y down), as
 * de_view_desc.viewport; all zero = the whole target. DE_ERR_INVALID_ARGUMENT (error context
 * set, view unchanged) for a NULL renderer or viewport, a stale handle, or a viewport that is
 * not a rectangle inside 0..1. Applies from the next de_renderer_render_frame; it allocates
 * nothing and rebuilds no pipeline (a view whose internal size follows the viewport resizes its
 * graph targets, as an output resize does). Main thread.
 */
DE_API de_result de_view_set_viewport(de_renderer *r, de_view v, const f32 viewport[4]);

/* DENG-322: immutable view data and forward-pass participants. */
typedef struct de_view_frame_info {
    de_view view;
    u64 frame_index, extract_frame;
    u32 ring_index, frames_in_flight, layer_mask;
    de_dvec3 render_origin;
    de_mat4 view_matrix, projection, view_projection;
    u32 internal_width, internal_height, output_width, output_height;
    de_vec4 viewport_px, content_px;
    bool pixel_art;
    de_pixel_art_settings pixel;
    de_vec2 pixel_residual;
    de_view_display display;
    u32 light_mask; /**< Selected analytic-light bits; ~0u by default, 0 selects none. */
} de_view_frame_info;
/** Inside this view's render hook. Metadata is frozen with the immutable Extract frame. */
DE_API bool de_view_frame_info_get(de_renderer *r, de_view view, de_view_frame_info *out);
/** Main Extract after de.render.extract_views. Submission frame/ring are UINT64_MAX/UINT32_MAX
 * until rendering. View configuration and pixel fit stay frozen for this exact Extract token. */
DE_API bool de_renderer_extract_view_info(de_renderer *r, de_view view, de_view_frame_info *out);
/** Main-thread advisory layout query of current locked configuration; zero selects main view.
 * No submission or camera matrices are promised. Extract metadata remains authoritative. */
DE_API bool de_view_layout_info(de_renderer *r, de_view view, de_view_frame_info *out);

typedef struct de_forward_context de_forward_context;
typedef struct de_forward_item {
    de_vec3 center_relative; /**< Relative to the context's immutable render origin. */
    u64 entity;
    u32 item_index; /**< Caller-owned index into its immutable Extract packet. */
    i16 layer, order;
    bool always_on_top; /**< Final overlay group, after depth-sorted participants and meshes. */
} de_forward_item;
typedef u32 (*de_forward_gather_fn)(const de_forward_context *context, de_forward_item *out,
                                    u32 capacity, void *user);
typedef de_result (*de_forward_build_fn)(de_rg *graph, const de_forward_context *context,
                                         const de_forward_item *item, void *user);
/** DENG-1219: builds a run of `count` (>= 1) items of one participant that are adjacent in the
 * shared order (no mesh run or other participant between them), in draw order. A participant can
 * record the run in fewer passes, provided it keeps the draw order. */
typedef de_result (*de_forward_build_run_fn)(de_rg *graph, const de_forward_context *context,
                                             const de_forward_item *const *items, u32 count,
                                             void *user);
typedef struct de_forward_participant_desc {
    u32 max_items; /**< 1..65536; total registered capacity cannot exceed 65536. */
    de_forward_gather_fn gather;
    de_forward_build_fn build;
    void *user;
    de_forward_build_run_fn build_run; /**< Optional; when set, used instead of build. */
} de_forward_participant_desc;
/** Main thread; bounded registry (16). Callbacks read immutable packets only, never ECS/assets.
 * Gather returns a count <= capacity; a larger count refuses that participant's whole batch.
 * Build inserts passes at the item's shared mesh-transparency position. Their data must remain
 * valid through the renderer frame fence. Equal keys retain registration/item order. */
DE_API de_result de_render_add_forward_participant(de_renderer *r,
                                                   const de_forward_participant_desc *desc);
/** Main thread. Removes the matching registration and drains CPU render and GPU work. */
DE_API de_result de_render_remove_forward_participant(de_renderer *r, de_forward_gather_fn gather,
                                                      void *user);
DE_API bool de_render_forward_view_info(const de_forward_context *context, de_view_frame_info *out);
DE_API de_rg_resource de_render_forward_color(const de_forward_context *context);
DE_API de_rg_resource de_render_forward_depth(const de_forward_context *context);
/** Build callback only. Fence-owned frame storage (no heap); alignment must be a power of two
 * <=4096. Zero/overflow/invalid alignment or exhausted arena returns NULL with error context. */
DE_API void *de_render_forward_alloc(const de_forward_context *context, size_t bytes,
                                     size_t alignment);
/** Declare on each participant pass. Includes the same lighting/shadow/IBL/GI dependencies as
 * ordinary forward meshes, and read/write colour ordering. Depth is optional, never written. */
DE_API void de_render_forward_declare(de_rg_pass *pass, const de_forward_context *context,
                                      bool depth_test);
typedef struct de_forward_shader_bindings {
    u32 scene_views, scene_view_slot, lighting_constants, lighting_entry;
    u32 lights, dir_lights, grid, list, counters, ltc1, ltc2, ltc_sampler;
} de_forward_shader_bindings;
/** Execute callback only, after declare. Bindings match lighting_common.slang's DeLightingView
 * and DeClusterLists. The constants and resource lifetime belong to this immutable frame. */
DE_API bool de_render_forward_bindings(const de_forward_context *context, const de_rg_pass *pass,
                                       de_forward_shader_bindings *out);

/* ---------- World systems (SPEC §12.13); configured through components ---------- */
/**
 * The physical sky (DENG-206): a Bruneton/Hillaire atmosphere (Rayleigh, Mie, ozone) over a
 * 6360 km planet, the sun and the moon at their astronomical places, drawn behind the scene when
 * the view has no HDR environment (DeEnvironment.hdri 0). Time is local apparent solar time on
 * longitude 0 in 2026: the sun is highest at 12 h. de_sky_attach() runs it; with drive_sun the
 * first directional DeLight follows the sun (or the moon at night): its rotation, colour and
 * illuminance at the ground.
 */
typedef struct DeSky {
    f32 time_of_day_hours; /**< local apparent solar time, 0..24 */
    f32 latitude_deg;
    f32 turbidity; /**< 1 clear .. 10 hazy; 2 is the reference (Mie density = turbidity - 1) */
    bool clouds;
    f32 cloud_coverage;
    f32 day_of_year; /**< 1 .. 365 (2026); 80 = the March equinox */
    f32 moon_phase;  /**< < 0: the real moon of that date; 0..1: forced phase (0.5 full) */
    f32 ground_albedo;
    bool drive_sun; /**< drive the first directional DeLight */
    /* DENG-208: the volumetric cloud layer, drawn when `clouds` is set, cloud_coverage > 0 and
     * de_render_settings.volumetrics is not DE_QUALITY_OFF. Zero picks the default. */
    f32 cloud_bottom_m;       /**< layer bottom above sea level, m (0: 1500) */
    f32 cloud_top_m;          /**< layer top, m (0: 4000; at least bottom + 100) */
    f32 cloud_density;        /**< extinction scale (0: 1) */
    f32 cloud_wind_dir_deg;   /**< heading the wind blows toward, clockwise from north (+y) */
    f32 cloud_wind_speed_mps; /**< the weather map's drift, m/s (0: still) */
    f32 cloud_erosion;        /**< how much the detail noise erodes the edges, 0..1 (0: 0.5) */
} DeSky;

/** The sun's illuminance at the top of the atmosphere used by the sky, in lux. The solar
 * constant is about 128 klx; 120 klx is the usual engine figure that keeps clear-noon ground
 * illuminance near 100 klx after the atmosphere. Lights driven by the sky use it. */
#define DE_SKY_SOLAR_ILLUMINANCE 120000.0f

typedef struct de_sky de_sky;
/** What the sky computed on its last update (the world's DE_SCHEDULE_POST_UPDATE). */
typedef struct de_sky_state {
    de_vec3 sun_direction, moon_direction; /**< toward the body; x east, y north, z up */
    f32 sun_elevation_deg, moon_elevation_deg;
    f32 moon_illuminated_fraction;
    de_vec3 light_color;    /**< the driven light's colour (transmittance, max channel 1) */
    f32 light_illuminance;  /**< lux at the ground; 0 when both bodies are below the horizon */
    bool light_is_moon;
} de_sky_state;
/**
 * Runs the sky for `world`: a DE_SCHEDULE_POST_UPDATE system (before DE_TRANSFORM_PROPAGATE_SYSTEM)
 * reads the first DeSky and drives the light, and, with `renderer` (may be NULL: no drawing), a
 * view stage draws the sky where the depth is the far plane, before the transparents. Main
 * thread, outside a running schedule. Not per-frame: allocates.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT; DE_ERR_NOT_FOUND (DeSky or DeLight not registered:
 *         de_render_register_components); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_sky_attach(de_world *world, de_renderer *renderer, de_sky **out);
/** Removes the system and the stage (waits for the render thread); NULL is ignored. */
DE_API void de_sky_detach(de_sky *sky);
/** The last update's state; false before the first update with a DeSky. */
DE_API bool de_sky_get_state(const de_sky *sky, de_sky_state *out);
/**
 * Participating media for the froxel volumetrics (DENG-207) and the path tracer. A box of
 * `extent` (full size, m) around the entity, oriented by its transform; an extent of 0 on every
 * axis is global height fog: density * exp(-height_falloff * (z - entity z)) everywhere.
 * `edge_fade` (m) softens a box's faces; `noise` (0..1) modulates density with 3D value noise.
 * Rendered when de_render_settings.volumetrics is not DE_QUALITY_OFF and the world has a de_sky.
 */
typedef struct DeFogVolume {
    de_vec3 extent;
    f32 density;
    de_vec3 albedo;
    f32 anisotropy;
    f32 height_falloff; /**< 1/m; global fog only (0: uniform). */
    f32 noise;          /**< 0..1 density modulation by 3D noise. */
    f32 edge_fade;      /**< m; box faces fade over this distance (0: hard). */
} DeFogVolume;
/**
 * A deferred decal (DENG-1214): `material` projected along the entity's local -z onto the opaque
 * surfaces inside a box of `extent` (full size, m) centred on the entity. Texture u runs along
 * local +x, the image's top towards local +y. The decal blends the material's base colour
 * (factor times texture; alpha is the coverage), roughness (pbr.y times metal-rough green) and,
 * with a normal texture, normal into the G-buffer; AO, metallic and the shading model stay.
 * `angle_fade` (0..1) is the cosine between the surface normal and +z below which the decal fades
 * to nothing at 90 degrees (0: no fade); surfaces facing away from +z are never touched. `sort`
 * orders overlapping decals: higher draws on top (ties by entity). Every view draws them, at most
 * 256 per world.
 */
typedef struct DeDecal {
    de_material material;
    de_vec3 extent;
    f32 angle_fade;
    i32 sort;
} DeDecal;
/** DENG-1195: per-instance overrides of exposed effect params a DeParticleSystem holds. */
#define DE_PARTICLE_PARAMS     8u
#define DE_PARTICLE_PARAM_NAME 32u /**< name buffer, NUL included */
/** Most `[[param]]` declarations de_particle_effect_params reads (DIDE protocol limit). */
#define DE_PARTICLE_EFFECT_PARAMS 64u
/**
 * One value of an exposed effect param (reflected as "de_particle_param"), the same shape as the
 * DIDE protocol's particle_param_value: the first `count` (1..4) components of `value` are set.
 * A slot with count 0 or an empty name is unused.
 */
typedef struct de_particle_param {
    char name[DE_PARTICLE_PARAM_NAME];
    u8 count;
    de_vec4 value;
} de_particle_param;
/**
 * A particle effect instance. `effect` is the effect asset TOML (kind = "particle_effect"); it
 * declares params as `[[param]] name = "...", default = [1 to 4 floats]`, and its modules bind to
 * them. `params` (DENG-1195) overrides declared params on this entity: resolve the values the
 * simulation uses with de_particle_effect_params + de_particle_resolve_params, and edit the slots
 * with de_particle_system_set_param / de_particle_system_clear_param.
 */
typedef struct DeParticleSystem {
    de_blob effect;
    bool playing;
    f32 time_scale;
    u32 seed;
    de_particle_param params[DE_PARTICLE_PARAMS];
} DeParticleSystem;
/**
 * Reads the `[[param]]` declarations of effect TOML `toml` (`len` bytes) into `out` (at most
 * `cap`; `out` may be NULL when `cap` is 0): name, count and default value. `default` is a float
 * or an array of 1 to 4 floats. `*out_count` gets the number declared (also above `cap`).
 * Any thread; allocates from the heap.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL arguments); DE_ERR_PARSE (not TOML, a param
 *         without a name or with a name longer than DE_PARTICLE_PARAM_NAME - 1, a missing or
 *         non-finite default, more than 4 values, a duplicate name, or more than
 *         DE_PARTICLE_EFFECT_PARAMS params); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_particle_effect_params(const char *toml, size_t len, de_particle_param *out,
                                           u32 cap, u32 *out_count);
/**
 * Applies the overrides of `ps` to the `count` declared params (from de_particle_effect_params):
 * `out[i]` is `declared[i]`, with the first min(override count, declared count) components taken
 * from the used slot of `ps->params` with the same name. Non-finite override components and
 * slots that name no declared param are ignored. `out` may alias `declared`; `ps` NULL applies
 * nothing.
 * @return the number of used override slots that matched a declared param.
 */
DE_API u32 de_particle_resolve_params(const de_particle_param *declared, u32 count,
                                      const DeParticleSystem *ps, de_particle_param *out);
/**
 * Sets the override `name` of `ps` to the `n` (1..4) finite values `v`: the slot with that name,
 * else the first unused one.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL, empty or too long name, n out of range, a
 *         non-finite value); DE_ERR_BUSY (all DE_PARTICLE_PARAMS slots hold other names).
 */
DE_API de_result de_particle_system_set_param(DeParticleSystem *ps, const char *name, const f32 *v,
                                              u32 n);
/** Clears the override `name` of `ps` (the param then uses the effect default). Returns whether
 * a slot held it. */
DE_API bool de_particle_system_clear_param(DeParticleSystem *ps, const char *name);
/** DeTerrain's grid (DENG-580, DIDE protocol 1.11 world.terrain): DE_TERRAIN_RES x
 * DE_TERRAIN_RES height samples in DE_TERRAIN_TILE-sample tiles (undo keeps changed tiles only),
 * DE_TERRAIN_LAYERS splat slots and DE_TERRAIN_RULES procedural rules. */
#define DE_TERRAIN_RES    33u
#define DE_TERRAIN_TILE   16u
#define DE_TERRAIN_LAYERS 4u
#define DE_TERRAIN_RULES  4u
/** A splat layer slot (reflected as "de_terrain_layer"). */
typedef struct de_terrain_layer {
    char name[32];
    de_material material;
    f32 tiling;    /**< metres per texture repeat, 0.1..100 */
    f32 sharpness; /**< height-blend sharpness, 0..1 */
} de_terrain_layer;
/** A procedural splat rule (reflected as "de_terrain_rule"). Where every range holds, the rule's
 * layer replaces the painted weights; a range with max <= min is unbounded; later rules win. */
typedef struct de_terrain_rule {
    bool enabled;
    u8 layer;                         /**< slot, below DE_TERRAIN_LAYERS */
    f32 min_slope, max_slope;         /**< degrees */
    f32 min_height, max_height;       /**< metres above the entity */
    f32 min_curvature, max_curvature; /**< 1/m, the Laplacian of the height */
} de_terrain_rule;
/** A heightmap terrain, its origin the entity's position, its grid along +x and +y and its
 * heights along +z (Z-up, DENG-872; version 2; version 1 had an external heightmap blob that
 * nothing read). */
typedef struct DeTerrain {
    u32 resolution;                                       /**< samples per side (read-only) */
    f32 size;                                             /**< metres per side (read-only) */
    f32 height;                                           /**< metres at the largest sample */
    u16 heights[DE_TERRAIN_RES * DE_TERRAIN_RES];         /**< row-major, y rows of x */
    u8 splat[DE_TERRAIN_RES * DE_TERRAIN_RES * DE_TERRAIN_LAYERS]; /**< weights, sum 255 */
    u8 holes[DE_TERRAIN_RES * DE_TERRAIN_RES];            /**< 1: no surface */
    de_terrain_layer layers[DE_TERRAIN_LAYERS];
    u8 order[DE_TERRAIN_LAYERS]; /**< layer slots in blend order, bottom first */
    de_terrain_rule rules[DE_TERRAIN_RULES];
} DeTerrain;
/** DeFoliage (DENG-581, DIDE protocol 1.22 world.foliage): DE_FOLIAGE_TYPES palette slots and
 * DE_FOLIAGE_RULES scatter rules on the layer entity. DENG-823: the instances are paged. Each
 * DE_FOLIAGE_CELL_SIZE-metre cell keeps its instances on one or more page entities
 * (DeFoliagePage, up to DE_FOLIAGE_PAGE_INSTANCES each), so a layer has no fixed limit but
 * DE_FOLIAGE_CELL_INSTANCES per cell and DE_FOLIAGE_LAYER_INSTANCES per layer, every row fits a
 * 16 KiB chunk, and a cell can stream in and out on its own. */
#define DE_FOLIAGE_TYPES           8u
#define DE_FOLIAGE_RULES           8u
#define DE_FOLIAGE_PAGE_INSTANCES  512u
#define DE_FOLIAGE_CELL_INSTANCES  16384u   /**< 64 per square metre; 32 pages */
#define DE_FOLIAGE_LAYER_INSTANCES 1048576u /**< 28 MB of instances */
#define DE_FOLIAGE_CELL_SIZE       16.0f
/** A procedural scatter rule (reflected as "de_foliage_rule"). Id 0 is an empty slot. A range with
 * max <= min is unbounded. */
typedef struct de_foliage_rule {
    u32 id;
    bool enabled;
    u8 type;            /**< palette slot, below DE_FOLIAGE_TYPES */
    de_entity terrain;  /**< the DeTerrain entity scattered on */
    i32 layer;          /**< splat layer whose weight gates the rule; -1: any */
    f32 min_weight;     /**< 0..1 */
    f32 min_slope, max_slope;   /**< degrees */
    f32 min_height, max_height; /**< metres */
    f32 noise_scale;            /**< metres; 0: no noise */
    f32 noise_threshold;        /**< 0..1 */
    f32 density;                /**< candidates per square metre */
    u32 seed;
    de_vec2 area_min, area_max; /**< world x and y, metres */
} de_foliage_rule;
/** A foliage instance (reflected as "de_foliage_instance"). */
typedef struct de_foliage_instance {
    f32 x, y, z;
    f32 yaw;   /**< degrees about +z (Z-up, DENG-872) */
    f32 scale;
    u32 rule;  /**< the scatter rule that placed it; 0: painted */
    u8 type;   /**< palette slot */
    /** DENG-822: the surface normal's x and y times 127 when the type has alignToNormal (the
     * instance is tilted from +z to it after its yaw); 0, 0: upright. In the struct's padding. */
    i8 nx, ny;
} de_foliage_instance;
/** A foliage layer: a palette of foliageType assets (.foliage.toml) and scatter rules. Its
 * instances are on DeFoliagePage entities whose `layer` is this entity. Edit it with the foliage.*
 * edit ops (DIDE world.foliage). */
typedef struct DeFoliage {
    de_blob types[DE_FOLIAGE_TYPES]; /**< foliageType assets; instances name them by slot */
    de_foliage_rule rules[DE_FOLIAGE_RULES];
    /** DENG-824, editor data (not saved): the entity bits of the layer whose pages this one
     * holds, its own once the editor wrote or loaded them. A spawned copy (DIDE Duplicate) still
     * names the original, and the editor copies the original's pages to it. */
    u64 source;
} DeFoliage;
/** DENG-823: one page of the instances of foliage cell (x, y) of `layer`. Cell (x, y) covers
 * [x * DE_FOLIAGE_CELL_SIZE, (x + 1) * DE_FOLIAGE_CELL_SIZE) along x and the same along y. A cell
 * with n instances has pages 0 .. ceil(n / DE_FOLIAGE_PAGE_INSTANCES) - 1, each full but the last,
 * in instance order. A page whose layer is not alive is not drawn. About 14 KB. */
typedef struct DeFoliagePage {
    de_entity layer; /**< the DeFoliage entity */
    i32 x, y;        /**< the cell */
    u32 page;        /**< index within the cell */
    u32 count;       /**< instances used, 1 .. DE_FOLIAGE_PAGE_INSTANCES */
    u64 revision;    /**< entity revision of the cell's last edit (foliage.info) */
    de_foliage_instance instances[DE_FOLIAGE_PAGE_INSTANCES];
} DeFoliagePage;
/** The kind of a water body (DeWater.kind; reflected as "de_water_kind": ocean, river, lake). */
typedef enum de_water_kind {
    DE_WATER_OCEAN = 0,
    DE_WATER_RIVER = 1,
    DE_WATER_LAKE = 2
} de_water_kind;
/** An ocean's wave spectrum (DeWater.spectrum; reflected as "de_wave_spectrum": phillips,
 * jonswap, pierson_moskowitz). */
typedef enum de_wave_spectrum {
    DE_WAVE_PHILLIPS = 0,
    DE_WAVE_JONSWAP = 1,
    DE_WAVE_PIERSON_MOSKOWITZ = 2
} de_wave_spectrum;
/**
 * A water body (version 2, DENG-776; the DIDE editor IPC world.water, protocol 1.13). An ocean
 * uses spectrum, wind and choppiness; a lake fills `extent` (centred on the entity, axis-aligned)
 * at `surface_height`; a river follows the curve of the DeSpline entity `spline`, `width` wide,
 * flowing at `flow_speed` at its centre. Version 1 had a bool `ocean` in place of `kind`; scenes
 * saved with it load as an ocean (true) or a lake (false).
 */
typedef struct DeWater {
    de_water_kind kind;
    de_material material;
    de_wave_spectrum spectrum;
    de_vec2 wind;       /* m/s over the ground (x, y); its length is the wind speed */
    f32 choppiness;     /* 0 to 2 */
    f32 surface_height; /* m above the entity's origin, along +z */
    de_vec3 extent;     /* m, a lake's volume: x, y across the ground, z vertical */
    de_entity spline;   /* a river's centre line */
    f32 width;          /* m, a river's width */
    f32 flow_speed;     /* m/s at a river's centre */
    de_vec4 fog_color;  /* linear RGBA, underwater */
    f32 fog_density;    /* 1/m, underwater */
} DeWater;

/* ---------- Component registration (DENG-178; SPEC §9.1, §20.1) ---------- */

/**
 * Registers the render components above with the world: their reflected types (fields, units,
 * ranges, tooltips) in the world's type registry (de_world_types), the enums `de_projection`
 * and `de_light_kind`, and each type as an ECS component (DE_COMP_SNAPSHOT | DE_COMP_SERIALIZE),
 * so de_component_find(w, "DeCamera") finds it and scenes and prefabs (TOML, DENG-2 Q9) can name
 * it. It also registers the ECS built-in components (de_builtin_components: DeTransform, ...),
 * which every rendered entity has. de_renderer_attach calls it; a tool or a server without a
 * renderer (de-cook) calls it directly, because it needs no GPU.
 *
 * Field flags: every authorable field is DE_FIELD_SERIALIZE | DE_FIELD_SNAPSHOT; every asset
 * handle also DE_FIELD_ASSET_REF, so it is written as its asset ID, never as the handle value;
 * the runtime handles `DeCamera.view` and `DeCamera.tonemapper` are DE_FIELD_SNAPSHOT |
 * DE_FIELD_EDITOR_HIDDEN only (never serialized). Units are "m", "rad", "m/s", "h", "deg",
 * "1/m", "EV100", and "lux|lm|nit" for DeLight.intensity.
 *
 * Defaults: each type has a construct hook, so de_entity_add, de_type_construct and the scene
 * reader start every component (also from zeroed memory) at these values; other fields are 0.
 * - DeCamera: perspective, fov_y 60 degrees (1.0471976 rad), ortho_height 10 m, near_z 0.1 m,
 *   exposure_ev100 NaN (auto exposure), tonemap AgX.
 * - DeMeshRenderer: layer_mask ~0u, cast_shadows and visible_in_rt true.
 * - DeLight: DE_LIGHT_POINT, white, de_light_default_intensity(DE_LIGHT_POINT), range 0
 *   (physical cutoff), spot_outer pi/4 (spot_inner 0), area_size 1 x 1 m, source_radius
 *   0.05 m, cast_shadows true, view_mask 0 (all views, including legacy scenes), and the
 *   shadow_depth_bias, shadow_normal_bias, shadow_distance, contact_shadows,
 *   contact_shadow_length and contact_shadow_thickness fields 0 (engine defaults, DENG-1270).
 * - DeEnvironment: intensity 1. DeSprite: uv_rect (0, 0, 1, 1), size 1 x 1 m, pivot (0.5, 0.5),
 *   white, cast_shadows true.
 * - DeSky: 12 h, latitude 45 degrees, turbidity 2, cloud_coverage 0.5, day_of_year 80,
 *   moon_phase -1 (real), ground_albedo 0.3, drive_sun true.
 * - DeFogVolume: extent 10 x 10 x 10 m, density 0.02 /m, white albedo, anisotropy 0, no height
 *   falloff, noise 0, edge_fade 0 (an extent of 0 makes it global fog).
 * - DeDecal: extent 1 x 1 x 1 m, angle_fade 1. DeParticleSystem: playing, time_scale 1.
 * - DeTerrain: 33 x 33 samples over 32 x 32 m, height 32 m, flat at 0, all splat weight in slot
 *   0 ("Ground"), every layer tiling 4 m and sharpness 0.5, order 0..3, no rules enabled.
 * - DeFoliage: an empty palette, no instances; every rule slot empty (id 0) with layer -1,
 *   min_weight 0.5, noise_threshold 0.5 and density 0.1 /m2.
 * - DeWater: ocean, Pierson-Moskowitz, wind (5, 0) m/s, choppiness 1, extent 64 x 64 x 8 m, width 4 m, flow_speed 1 m/s,
 *   fog_color (0.05, 0.2, 0.25, 1), fog_density 0.1 /m.
 *
 * Idempotent per world: a second call on the same world (de_renderer_attach after a world
 * reload) changes nothing. Worlds that share a registry share the types. Main thread, not while
 * a schedule runs.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (`w` NULL); DE_ERR_ALREADY_EXISTS (the registry has
 *         another type of one of the names); the registry's and the ECS's errors.
 */
DE_API de_result de_render_register_components(de_world *w);

/**
 * A physically plausible intensity for a light of `kind`, in its unit (DeLight.intensity):
 * directional 100000 lux (direct sunlight), point and spot 800 lm (a 60 W incandescent bulb),
 * rect and disk 1000 nit. An unknown kind gives the point value. Pure; any thread.
 */
DE_API f32 de_light_default_intensity(de_light_kind kind);

/* ---------- Stats ---------- */
typedef struct de_render_stats {
    f32 gpu_ms, cpu_record_ms;
    u32 instances_visible, meshlets_visible;
    u64 triangles_visible;
    u64 rays_traced;
    u32 pass_count;
    const char *const *pass_names;
    const f32 *pass_gpu_ms;
    /* Extract (DENG-175), written on the main thread at each kick: */
    u32 extract_instances; /**< mesh instances in the render world */
    u32 extract_lights;    /**< lights in the render world */
    f32 extract_cpu_ms;    /**< from taking the render-world buffer to the kick */
    /* GPU scene (DENG-177), written on the thread that renders: */
    u64 gpu_scene_upload_bytes; /**< bytes the last frame uploaded into the scene tables */
    u32 gpu_scene_instances;    /**< instance table slots in use (high-water mark) */
    u32 gpu_scene_lights;       /**< light table slots in use */
    u32 gpu_scene_meshes;       /**< meshes the instances use */
    u32 gpu_scene_materials;    /**< materials the instances use */
    u64 gpu_scene_gpu_bytes;    /**< GPU memory of the scene tables and scratch buffers */
    /* Materials (DENG-302), written at each kick: */
    u32 permutations_per_model[32]; /**< resolve permutations compiled per model id (0 = Standard;
                                       sprite, terrain, water share Standard's) */
    u32 material_permutation_switches; /**< materials whose permutation changed at the last kick */
    u32 material_pipelines; /**< material pipelines created so far (permutations + game models +
                               the forward transparent pass's, DENG-305) */
    u32 material_uploads;   /**< material parameter blocks the last frame uploaded */
    u32 material_instances; /**< live runtime instances (de_material_create_instance) */
    /* Local shadows: summed over active caster-mask groups of this renderer frame. */
    u32 shadow_atlas_occupied_texels; /**< allocated tile texels, including guards */
    u32 shadow_atlas_tiles_rendered;  /**< tile renders in successfully submitted view graphs */
    /** S16: native BLAS plus decoded positions/metadata, charged to GPU mesh residency. */
    u64 rt_blas_bytes;
    u32 rt_meshes, rt_blas_count, rt_compacted_blas;
    /** CPU backpressure waiting for this frame's arena/GPU slot, separate from recording. */
    f32 frame_wait_ms;
    /** CPU time inside swapchain acquisition/presentation; zero for offscreen frames. */
    f32 frame_acquire_ms, frame_present_ms;
    /** DENG-919, written once by de_renderer_create: the pipelines it created, the time pipeline
     * creation took on the device's thread (the main thread in the host), and how often that
     * thread's OS event loop was turned between pipelines (iOS only; 0 elsewhere). */
    u32 create_pipelines;
    f32 create_pipeline_ms;
    u32 create_yields;
    /** DENG-1167: where gpu_ms goes besides the passes. gpu_ms is the sum of the graphs' spans;
     * gpu_gap_ms is the part of those spans outside every timed pass (barriers, encoder and
     * command-list switches, the timers themselves), so the pass_gpu_ms of the graphics and
     * compute passes plus gpu_gap_ms is gpu_ms (passes that overlap, on an async queue or on Metal
     * passes of one command list with no barrier between them (DENG-1171), make the gap
     * smaller, at least 0). gpu_idle_ms is the time between the graphs of the frame where the
     * GPU ran none of them, and gpu_frame_ms = gpu_ms + gpu_idle_ms is the first graph's start to
     * the last graph's end. Both are 0 when the graphs' timings are of different frames. */
    f32 gpu_gap_ms, gpu_idle_ms, gpu_frame_ms;
    /** (DENG-1280) The lowest render scale among the views the dynamic-resolution controller drives
     * this frame (de_render_settings.dynamic_res_target_ms > 0); 0 when none. */
    f32 dynamic_res_scale;
    /* DENG-1291: render on demand */
    bool frame_skipped;   /**< the last frame was skipped (nothing woke the renderer) */
    u64 frames_skipped;   /**< frames skipped since the renderer was created */
} de_render_stats;
DE_API const de_render_stats *de_renderer_stats(const de_renderer *r);

/** Static diffuse GI volume, in the global transform's rotated local coordinates. Extent is
 * half-size in metres. Zero counts derive max(2,ceil(2*extent/spacing)) (spacing 0 defaults to 2m).
 * Probes are cell-centered with step 2*extent/counts; influence covers the entire extent.
 * Explicit counts must be >=2 on each axis. The baker uses a deterministic whole-grid iteration;
 * bounces 0 defaults to 2, maximum 8. A matching blob skips capture in Shipping too. */
typedef struct DeIrradianceVolume {
    de_vec3 extent;
    f32 spacing;
    u32 counts[3];
    f32 intensity, blend_distance;
    i32 priority;
    u32 bounces;
    de_blob bake;
} DeIrradianceVolume;

/** Progressive unexposed samples accumulated for a live path-traced view; zero before rendering. */
DE_API u32 de_renderer_path_samples(const de_renderer *r, de_view view);
/** Request reset before this view's next path-traced frame. */
DE_API void de_renderer_path_reset(de_renderer *r, de_view view);
/** (DENG-1212) Main thread: the view stops accumulating at `samples` samples per pixel and keeps
 * presenting the converged image until a reset. 0: follow `r.pt.max_samples` again (the default).
 * Destroying the view clears it. */
DE_API void de_renderer_path_set_target(de_renderer *r, de_view view, u32 samples);
/** The samples per pixel at which `view` stops accumulating: its own target, else
 * `r.pt.max_samples`; 0 when unbounded. */
DE_API u32 de_renderer_path_target(const de_renderer *r, de_view view);

#if (defined(DE_DEBUG) || defined(DE_DEV)) && !defined(DE_SHIPPING)
/** Write normalized, unexposed linear RGBA32F beauty and optional named first-hit AOV channels.
 * Single-part EXR, root RGBA; alpha is 1 for sampled pixels (sample count is a named channel).
 * Explicit export synchronizes a GPU readback and allocates staging memory. Virtual writable
 * mounts and their access rules are honored; no samples or a stale view returns an error. */
DE_API de_result de_renderer_export_exr(de_renderer *r, de_view view, const char *vpath,
                                        bool include_aovs);
#endif

DE_EXTERN_C_END
#endif
