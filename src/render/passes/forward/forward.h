/*
 * forward.h: the forward transparent pass (SPEC §12.5 step 6; DENG-305). Internal to de_render;
 * include as "render/passes/forward/forward.h".
 *
 *   transparent_sort.c     the per-view transparent list: which materials are forward (the C
 *                          mirror of shaders/forward/forward_routing.slang), the gather from the
 *                          render world and the GPU scene, and the back-to-front sort. Pure.
 *   forward_opaque.c       DENG-1311: the opaque draws of DE_RENDER_PATH_FORWARD views: stages
 *                          "forward.depth" (a depth prepass) and "forward.opaque" (one shading
 *                          pass, MSAA resolved into the lighting target). Its file comment has
 *                          the order and the limits.
 *   forward_transparent.c  the stage "forward.transparent" at (DE__VIEW_SLOT_TRANSPARENT, 0): the
 *                          pipeline (made, so pre-warmed, at renderer creation), the optional
 *                          scene-colour snapshot/pyramid and the draws, blended into the view's HDR
 * lighting target before output.basic reads it (DENG-304).
 *
 * Routing: a submesh whose material is forward (READY with DE_MATERIAL_FEATURE_FORWARD in its
 * CPU-derived features: alpha blend, or transmission > 0) never enters the visibility buffer.
 * Meshlet culling (meshlet_cull.slang meshlet_bucket) sends its meshlets to DE__VIS_BUCKET_FORWARD,
 * which is only counted; this pass draws them. The list itself is built on the CPU from the render
 * world each frame (the instance's world bounds against the view's culling frustum and layer mask),
 * sorted back to front by the view-space depth of the bounds centre, ties broken by the entity
 * bits, then by the gather order (instance slot): a total order, so the same scene and camera give
 * the same order every frame. Each listed instance draws LOD 0's meshlets (one instanced draw per
 * instance: DE__FWD_VERTICES vertices per meshlet instance), back faces first, then front faces,
 * when one of its forward materials is double-sided.
 *
 * Threads: create and destroy on the main thread; the stage and de__forward_build on the render
 * thread, one view at a time; pass callbacks on task workers.
 */
#ifndef DE_RENDER_PASSES_FORWARD_FORWARD_H
#define DE_RENDER_PASSES_FORWARD_FORWARD_H

#include <dengine/de_base.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_memory.h>
#include <dengine/de_render.h>

#include "render/materials/material_models.h"
#include "render/passes/vis/vis_stages.h"
#include "render/scene/gpu_scene.h"

DE_EXTERN_C_BEGIN

struct de__render_world_frame;
struct de__lighting;
struct de__lighting_context;

/* =================================================================================================
 * The shader's constants (forward_transparent.slang; the test forward.layout_match compares)
 * ============================================================================================== */

/** Which faces a draw keeps (ForwardParams.side). */
enum { DE__FWD_SIDE_FRONT = 0u, DE__FWD_SIDE_BACK = 1u, DE__FWD_SIDE_ANY = 2u /* DENG-1311 */ };
/** DENG-1179: the side is the low 4 bits; this bit makes a transparent draw the multiply class
 * (only submeshes of DE__MATERIAL_FLAG_BLEND_MULTIPLY materials, the multiply pipeline). A draw
 * without it keeps every other forward submesh. */
enum { DE__FWD_SIDE_MASK = 0xFu, DE__FWD_SIDE_MULTIPLY = 0x10u };

/** DENG-1320: ForwardParams.side holds the side in its low 8 bits and the signed depth key (the
 * clamped DeMeshRenderer.sort_key) in the bits above; the vertex shader moves the surface towards
 * the camera by key x 2^-13 of its distance. */
#define DE__FWD_SIDE_KEY_SHIFT 8u
#define DE__FWD_KEY_MAX 1023
static inline u32 de__fwd_side_key(u32 side, i32 key) {
    key = key > DE__FWD_KEY_MAX ? DE__FWD_KEY_MAX : key < -DE__FWD_KEY_MAX ? -DE__FWD_KEY_MAX : key;
    return (side & 0xFFu) | ((u32)key << DE__FWD_SIDE_KEY_SHIFT);
}
/** Vertices per meshlet instance: three per triangle slot (DE_VIS_MESHLET_MAX_TRIANGLES). */
#define DE__FWD_VERTICES (3u * 124u)
/** Bytes per pixel of the scene-colour copy (the RGBA16F lighting target's texels). */
#define DE__FWD_SCENE_COLOR_BPP 8u

/** forward_transparent.slang ForwardParams (128 bytes: the push-constant limit). */
typedef struct de__fwd_params {
    u32 view, entry, scene, view_slot;
    u32 instance, meshlet_first, side, sampler;
    u32 scene_color, scene_color_pitch, width, height;
    u32 scene_depth, scene_depth_pitch, scene_color_levels, refraction;
    /* DeClusterLists */
    u32 lights, dir_lights, grid, list, counters, ltc1, ltc2, ltc_sampler;
    u32 rt_capture, rt_result, rt_path, time_bits;
    /* DENG-840: the sky's aerial-perspective atlas (DE_GPU_BINDLESS_INVALID: none), its sampler,
     * its range (km, f32 bits), padding. */
    u32 aerial, aerial_sampler, aerial_range_bits;
    u32 fog; /**< DENG-207: the froxel fog's FogHeader ring (0: none); entry `entry` */
} de__fwd_params;
DE_STATIC_ASSERT(sizeof(de__fwd_params) == 128, "ForwardParams is 128 bytes");

/* =================================================================================================
 * The list (transparent_sort.c)
 * ============================================================================================== */

/** de__transparent_item.flags */
enum {
    DE__FWD_ITEM_DOUBLE_SIDED = 1u, /**< a forward material of it draws both faces: two draws */
    DE__FWD_ITEM_TRANSMISSIVE = 2u, /**< a forward material of it transmits: the scene colour */
    DE__FWD_ITEM_BASE_STANDARD = 4u, /**< every forward submesh needs only base lobes */
    DE__FWD_ITEM_LAYERED = 8u, /**< opaque only: no submesh needs more than clearcoat and sheen */
    /** DENG-1317, opaque only: a submesh has a layered (finish, holo) material and none needs more
     * than clearcoat and sheen besides: the finish pipeline resolves it with the layered model. */
    DE__FWD_ITEM_FINISH = 16u,
    /** DENG-1348, opaque layered and finish tiers: a submesh needs clearcoat (COAT) or sheen
     * (SHEEN). The two bits, shifted down by DE__FWD_ITEM_LAYER_SHIFT, are a DE__FWD_LAYER_* mask. */
    DE__FWD_ITEM_COAT = 32u,
    DE__FWD_ITEM_SHEEN = 64u,
    DE__FWD_ITEM_LAYER_SHIFT = 5u,
    /** DENG-1179, transparent only: a submesh has a multiply-blend material (a multiply-class draw
     * per side), and a submesh has another forward material (a premultiplied draw per side). The
     * item's flags above describe only the premultiplied class. */
    DE__FWD_ITEM_MULTIPLY = 128u,
    DE__FWD_ITEM_PREMUL = 256u
};

/** DENG-1348: de__forward_draw.layers, the layers an opaque layered or finish draw needs. Each
 * mask has its own pipeline, so a felt (sheen only) or a card (clearcoat only) does not pay for the
 * other layer's lobe. 0 (finish tier only): base lobes. */
enum { DE__FWD_LAYER_COAT = 1u, DE__FWD_LAYER_SHEEN = 2u, DE__FWD_LAYER_MASKS = 4u };

/** One instance of a view's transparent list. */
typedef struct de__transparent_item {
    f32 depth;    /**< view-space depth of its bounds centre (larger: farther) */
    u32 instance; /**< the GPU scene's instance slot (= the render world's) */
    u64 entity;   /**< the first tie-break */
    u32 index;    /**< its place in the gather (the last tie-break) */
    u32 flags;    /**< DE__FWD_ITEM_* */
    u32 participant, participant_item; /**< Zero participant means an ordinary mesh. */
    bool always_on_top;
    u32 meshlet_first, meshlet_count; /**< Selected LOD's meshlets (automatic forward uses LOD0). */
    i16 layer, order;                 /**< S19: authored sprite order; meshes: DeMeshRenderer.sort_key */
    i16 depth_key;                    /**< DENG-1320: the depth bias key (DE__FWD_SIDE_KEY_SHIFT) */
    u8 custom_model;                  /**< DENG-1317, opaque only: 1 + the id of the forward-hook model of a submesh; 0: none */
} de__transparent_item;

/** The C mirror of forward_routing.slang de_material_forward: material entry `m` is READY and its
 * CPU-derived features (DENG-302 de__material_features) have DE__MATERIAL_FEATURE_FORWARD (alpha
 * blend, or transmission > 0). */
static inline bool de__forward_material(const de__gs_material *m) {
    return (m->flags & DE__GS_MATERIAL_READY) != 0u &&
           (m->features & DE__MATERIAL_FEATURE_FORWARD) != 0u;
}

/** Conservative base specialization: unknown models/features retain the full shader. */
static inline bool de__forward_base_material(const de__gs_material *m) {
    const u32 allowed = DE__MATERIAL_FEATURE_FORWARD | DE__MATERIAL_FEATURE_DOUBLE_SIDED |
                        DE__MATERIAL_FEATURE_UNLIT | DE__MATERIAL_FEATURE_ALPHA_MASK;
    return de__forward_material(m) &&
           (m->model == DE__GS_MATERIAL_MODEL_STANDARD || m->model == DE__GS_MATERIAL_MODEL_UNLIT ||
            m->model == DE__GS_MATERIAL_MODEL_SPRITE) &&
           (m->features & ~allowed) == 0u;
}

/** DENG-1311: the opaque forward path's base specialization: a READY, non-forward material of a
 * standard, unlit or sprite model with no feature past double-sided, unlit and alpha mask. Others
 * take the full Standard shader. */
static inline bool de__opaque_base_material(const de__gs_material *m) {
    const u32 allowed = DE__MATERIAL_FEATURE_DOUBLE_SIDED | DE__MATERIAL_FEATURE_UNLIT |
                        DE__MATERIAL_FEATURE_ALPHA_MASK;
    return (m->flags & DE__GS_MATERIAL_READY) != 0u && !de__forward_material(m) &&
           (m->model == DE__GS_MATERIAL_MODEL_STANDARD || m->model == DE__GS_MATERIAL_MODEL_UNLIT ||
            m->model == DE__GS_MATERIAL_MODEL_SPRITE) &&
           (m->features & ~allowed) == 0u;
}

/** DENG-1311: the opaque forward path's layered tier: like de__opaque_base_material, but clearcoat
 * and sheen are allowed too. A card table needs only those, so it skips the full Standard shader.
 */
static inline bool de__opaque_layered_material(const de__gs_material *m) {
    const u32 allowed = DE__MATERIAL_FEATURE_DOUBLE_SIDED | DE__MATERIAL_FEATURE_UNLIT |
                        DE__MATERIAL_FEATURE_ALPHA_MASK | DE__MATERIAL_FEATURE_CLEARCOAT |
                        DE__MATERIAL_FEATURE_SHEEN;
    return (m->flags & DE__GS_MATERIAL_READY) != 0u && !de__forward_material(m) &&
           m->model == DE__GS_MATERIAL_MODEL_STANDARD && (m->features & ~allowed) == 0u;
}

/** DENG-1348: the DE__FWD_LAYER_* mask of a layered-tier material (de__opaque_layered_material):
 * the clearcoat and sheen it needs. Its CPU-derived features gate the same way the shader gates them
 * (clearcoat > 0, a sheen colour above 0), so a pipeline without a layer never meets that layer. */
static inline u32 de__opaque_layer_mask(const de__gs_material *m) {
    return ((m->features & DE__MATERIAL_FEATURE_CLEARCOAT) != 0u ? (u32)DE__FWD_LAYER_COAT : 0u) |
           ((m->features & DE__MATERIAL_FEATURE_SHEEN) != 0u ? (u32)DE__FWD_LAYER_SHEEN : 0u);
}

/** DENG-1317: the opaque forward path's finish tier: a READY, non-forward material of the engine's
 * layered model (DE__MATERIAL_FLAG_LAYERED: the packer sets it only for that model) whose features
 * the finish shader covers (double sided, unlit, alpha mask: the packer keeps no other). */
static inline bool de__opaque_finish_material(const de__gs_material *m) {
    const u32 allowed = DE__MATERIAL_FEATURE_DOUBLE_SIDED | DE__MATERIAL_FEATURE_UNLIT |
                        DE__MATERIAL_FEATURE_ALPHA_MASK;
    return (m->flags & DE__GS_MATERIAL_READY) != 0u && !de__forward_material(m) &&
           (m->flags & DE__MATERIAL_FLAG_LAYERED) != 0u && (m->features & ~allowed) == 0u;
}

/** True when `a` draws before `b`: farther first, then the smaller entity, then the smaller index
 * (a total order on distinct indices). NaN depths count as the farthest. */
bool de__transparent_before(const de__transparent_item *a, const de__transparent_item *b);
/** Stable radix sort matching de__transparent_before; disjoint `scratch` holds n items.
 * Uses only the supplied arrays, with no frame heap allocation. */
void de__transparent_sort(de__transparent_item *items, u32 n, de__transparent_item *scratch);

/** What de__transparent_gather reads. */
typedef struct de__transparent_view {
    const de__view_hidden *hidden;
    const de__gpu_scene *gs;
    const struct de__render_world_frame *world;
    const de__vis_cull_view *cull; /**< frustum (when its flags have DE__VIS_CULL_FRUSTUM) */
    u32 layer_mask;                /**< instances need a common bit */
    u32 hook_models;               /**< DENG-1317, opaque only: a bit per model id with a forward hook */
    de_mat4 view_matrix;           /**< render-origin space -> view space (camera along -z) */
} de__transparent_view;

/** What the gather counted. */
typedef struct de__transparent_counts {
    u32 forward_materials;  /**< forward materials among the GPU scene's referenced materials */
    u32 candidates;         /**< live instances with a forward submesh and a drawable mesh */
    u32 listed;             /**< ... that passed the layer mask and the frustum */
    bool allocation_failed; /**< distinguish an empty list from arena exhaustion */
} de__transparent_counts;

/**
 * The view's transparent list, unsorted, in instance-slot order: every live instance with bounds,
 * a READY meshlet mesh and a forward material on one of its submeshes, in the view's layers and
 * frustum. `*out` (NULL when empty) is on `arena`; returns the count (0 also when the arena is
 * full: the error is set). No forward material in the scene: nothing is read past the materials.
 */
u32 de__transparent_gather(const de__transparent_view *v, de_arena *arena,
                           de__transparent_item **out, de__transparent_counts *counts);

/**
 * DENG-1311: the opaque list of the forward render path: as de__transparent_gather, but every live
 * instance with a READY non-forward material on one of its submeshes (counts.forward_materials
 * counts those materials). Sprite layer and order are zero: depth testing orders opaque surfaces.
 */
u32 de__opaque_gather(const de__transparent_view *v, de_arena *arena, de__transparent_item **out,
                      de__transparent_counts *counts);

/* =================================================================================================
 * The pass (forward_transparent.c)
 * ============================================================================================== */

typedef struct de__forward de__forward;

/** One draw of the pass, in order. */
typedef struct de__forward_draw {
    u32 instance, side, meshlet_first, meshlet_count;
    i32 depth_key; /**< DENG-1320: packed above `side` into ForwardParams.side */
    u32 participant, participant_item;
    bool base_standard;
    bool layered; /**< opaque only: the clearcoat and sheen tier (when not base_standard) */
    bool finish;  /**< DENG-1317, opaque only: the finish tier (layered materials; wins over layered) */
    u8 layers;    /**< DENG-1348, opaque layered and finish tiers: a DE__FWD_LAYER_* mask */
    u8 custom_model; /**< DENG-1317, opaque only: 1 + the model whose forward hook draws it; 0: none */
    bool multiply; /**< DENG-1179, transparent only: the multiply class (DE__FWD_SIDE_MULTIPLY) */
} de__forward_draw;

/** What one view's pass did this frame (the graph's frame arena). */
typedef struct de__forward_context {
    const de__transparent_item *items; /**< the sorted list */
    u32 count;
    const de__forward_draw *draws;
    u32 draw_count;
    de__transparent_counts counts;
    de_rg_resource target;      /**< the HDR lighting target it blended into */
    de_rg_resource scene_color; /**< the scene-colour pyramid (packed RGBA16F rows), invalid when no
                                     listed material transmits */
    u32 scene_color_pitch;
    de_rg_resource scene_depth;
    u32 scene_depth_pitch, scene_color_levels;
} de__forward_context;

/** DENG-1322: makes the RT refraction capture pipeline a forward renderer left out at create (a
 * no-op when it exists, or the device has no ray queries). Main thread, render thread idle. */
de_result de__forward_pipelines(struct de__forward *fw);
/** Makes the pass's state on `vis`'s device: its pipeline (pre-warmed: no pipeline is made while
 * frames render) and the material sampler. Off (logged) without shader code, or with `vis` or
 * `lighting` off. Main thread. */
de_result de__forward_create_ex(de__vis_shared *vis, struct de__lighting *lighting,
                                de__forward **out);
void de__forward_destroy(de__forward *fw);
bool de__forward_enabled(const de__forward *fw);
/** Pipelines the pass holds (DENG-302's permutation count): 3 when enabled (full, base and
 * multiply; the RT capture is not counted). */
u32 de__forward_pipeline_count(const de__forward *fw);

/**
 * One view's pass: the list from `world` (de__transparent_gather on `vc`'s GPU scene, culling
 * view and matrices), sorted, then "forward.scene_color" (only when a listed material transmits)
 * and "forward.transparent" into `lc`'s lighting target. Adds nothing when the list is empty, the
 * view lit nothing (`lc` NULL or not lit) or has no D32 depth. `*out` (may be NULL) gets the
 * context, NULL when nothing was added. Render thread.
 */
de_result de__forward_build(de__forward *fw, de_rg *g, de__vis_context *vc,
                            struct de__lighting_context *lc,
                            const struct de__render_world_frame *world, de__forward_context **out);

/** Creates the renderer's pass and registers its view stage "forward.transparent" at
 * (DE__VIEW_SLOT_TRANSPARENT, 0). Main thread, from de__views_create. */
de_result de__forward_create(de_renderer *r, de__vis_shared *vis, struct de__lighting *lighting,
                             de__forward **out);

/* =================================================================================================
 * The forward render path's opaque draws (forward_opaque.c; DENG-1311)
 * ============================================================================================== */

/** "forward.depth": DE__VIEW_SLOT_VISIBILITY, after vis.frame (0), before the depth's readers. */
#define DE__FWD_OPAQUE_DEPTH_ORDER 1
/** "forward.opaque": DE__VIEW_SLOT_LIGHTING, after the lighting stage (0) published its inputs. */
#define DE__FWD_OPAQUE_ORDER 1

typedef struct de__forward_opaque de__forward_opaque;

/** Makes the opaque path's state on `vis`'s device: the depth prepass pipelines (single-sample,
 * and `samples` when the device has that raster count), the shading pipelines at that count and
 * the material sampler. All are made here (pre-warmed). Off (logged) without shader code, or with
 * `vis` or `lighting` off. Main thread. */
de_result de__forward_opaque_create_ex(de__vis_shared *vis, struct de__lighting *lighting,
                                       u32 samples, de__forward_opaque **out);
void de__forward_opaque_destroy(de__forward_opaque *fo);
bool de__forward_opaque_enabled(const de__forward_opaque *fo);
/** The colour pass's samples per pixel (1: no MSAA). */
u32 de__forward_opaque_samples(const de__forward_opaque *fo);

/** DENG-1317: most game models with a forward hook. */
#define DE__FWD_HOOK_MAX 8u

/** DENG-1317: gives game model `model` the fragment shader `ps` (entry ps_forward_model of a
 * game shader; it must use the ForwardParams push block) for the opaque forward path: makes the
 * pipeline with the colour pipelines' state and publishes it (the renderer's forward_hooks bit).
 * Main thread, between frames.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (not a game model, the forward path is off, push block
 *         too big); DE_ERR_ALREADY_EXISTS (the model has a hook); DE_ERR_BUSY (DE__FWD_HOOK_MAX
 *         hooks); DE_ERR_INTERNAL (the pipeline failed). */
de_result de__forward_opaque_set_hook(de__forward_opaque *fo, u32 model,
                                      const de_gpu_shader_blob *ps, u32 push_bytes);
/** The pipeline of `model`'s hook; invalid without one. Any thread (after the hook's bit is
 * published). */
de_gpu_pipeline de__forward_opaque_hook(const de__forward_opaque *fo, u32 model);
/** A bit per model id with a hook. Any thread. */
u32 de__forward_opaque_hook_mask(const de__forward_opaque *fo);

/** Creates the opaque path with the renderer's MSAA count and registers its view stages
 * "forward.depth" and "forward.opaque". Both do nothing for a view that is not on
 * DE_RENDER_PATH_FORWARD (de__vis_context.forward_path). Main thread, from de__views_create. */
de_result de__forward_opaque_create(de_renderer *r, de__vis_shared *vis,
                                    struct de__lighting *lighting, de__forward_opaque **out);

DE_EXTERN_C_END

#endif /* DE_RENDER_PASSES_FORWARD_FORWARD_H */
