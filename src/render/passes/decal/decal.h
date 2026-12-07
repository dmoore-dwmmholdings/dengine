/*
 * decal.h: deferred DeDecal projection into the thin G-buffer (SPEC §12 "Decals"; DENG-1214).
 *
 * The renderer's "decal" stage runs in the visibility slot after the material resolve
 * (vis.frame, order 0) and before the G-buffer readers (SSR at 10, lighting). For a view whose
 * render-world frame has decals, it adds two graph passes:
 *
 *   decal.copy     GB0 and GB1 into a raw buffer        GB0/GB1: COPY_SRC; buffer: COPY_DST
 *   decal.project  shaders/decal/decal.slang            buffer, depth, scene views: SHADER_READ;
 *                                                       GB0/GB1: SHADER_WRITE
 *
 * The project kernel blends each decal's base colour, roughness and normal (when its material has
 * a normal texture) into GB0 / GB1, in the frame's (sort, entity) order. A view with no decal in
 * sight adds no pass, so a scene without decals renders exactly as before.
 */
#ifndef DE_RENDER_PASSES_DECAL_DECAL_H
#define DE_RENDER_PASSES_DECAL_DECAL_H

#include "render/materials/material_params.h"
#include "render/world/render_world.h"

#if DE_HAS_RENDER

DE_EXTERN_C_BEGIN

struct de_renderer;

/** The "decal" stage's order in DE__VIEW_SLOT_VISIBILITY: after vis.frame (0), before SSR (10). */
#define DE__DECAL_STAGE_ORDER 5

/** One decal as the project kernel reads it (DecalGpu in decal.slang; 144 bytes). */
typedef struct de__decal_gpu {
    f32 to_local[3][4]; /**< rows: origin-relative position -> unit box ([-0.5, 0.5]^3) */
    f32 axis_x[4];      /**< unit +x (texture u); w unused */
    f32 axis_z[4];      /**< unit projection axis; w = angle_fade */
    f32 base_color[4];  /**< the material's linear base colour factor */
    f32 pbr[4];         /**< metallic, roughness, normal_scale, alpha_cutoff */
    f32 rect[4];        /**< inclusive pixel rectangle: min x, min y, max x, max y */
    u32 tex[4];         /**< base colour, metal-rough, normal bindless (0 = none); w unused */
} de__decal_gpu;
DE_STATIC_ASSERT(sizeof(de__decal_gpu) == 144, "DecalGpu is 144 bytes");

/** The project kernel's push constants (DecalParams in decal.slang). */
typedef struct de__decal_params {
    u32 scene, slot, depth, src;
    u32 gb0, gb1, decals, first;
    u32 count, width, height, pitch;
    u32 gb1_offset, sampler, pad0, pad1;
} de__decal_params;
DE_STATIC_ASSERT(sizeof(de__decal_params) == 64, "DecalParams is 64 bytes");

/**
 * Packs decal `s` with its material block `m` for a `width` x `height` view whose
 * (origin-relative) view-projection is `view_proj`. Returns false, leaving `out` unspecified,
 * when the decal cannot draw: its material is not ready, an extent is not positive, its
 * transform is degenerate, or its box is outside the view. Pure CPU; no allocation.
 */
bool de__decal_pack(const de__decal_snapshot *s, const de__material_params *m,
                    const de_mat4 *view_proj, u32 width, u32 height, de__decal_gpu *out);

/**
 * Packs the frame's decals into `out` (capacity `cap`) in draw order, skipping those
 * de__decal_pack rejects; `material` packs one material block (NULL: none ready). Returns the
 * count written.
 */
typedef void (*de__decal_material_fn)(void *user, de_material m, de__material_params *out);
u32 de__decal_pack_frame(const de__decal_snapshot *decals, u32 count,
                         de__decal_material_fn material, void *user, const de_mat4 *view_proj,
                         u32 width, u32 height, de__decal_gpu *out, u32 cap);

typedef struct de__decal de__decal;

/** Loads the project kernel and registers the "decal" stage on `r`. A backend without compute
 * shaders gets a stage that does nothing. */
de_result de__decal_create(struct de_renderer *r, de__decal **out);
/** DENG-1322: makes the kernel and sampler a forward renderer left out at create (a no-op when
 * they exist). */
de_result de__decal_pipelines(de__decal *d);
/** Unregisters the stage and frees the per-view buffers. The caller waited for the GPU. NULL is
 * ignored. */
void de__decal_destroy(struct de_renderer *r, de__decal *d);
/** Passes the stage added since creation (for tests). */
u32 de__decal_passes_added(const de__decal *d);

DE_EXTERN_C_END

#endif /* DE_HAS_RENDER */
#endif /* DE_RENDER_PASSES_DECAL_DECAL_H */
