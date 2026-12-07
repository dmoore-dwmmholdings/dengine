#ifndef DE_RENDER_POST_SMAA_H
#define DE_RENDER_POST_SMAA_H

/*
 * smaa.h: the GPU core of SMAA 1x (DENG-1118), without a renderer: the three compute pipelines of
 * shaders/post/smaa.slang, a linear clamp sampler and the two lookup textures (third_party/smaa).
 * The renderer's stage "post.smaa" (smaa.c) uses it, and so does the Metal smoke test
 * (tests/unit/render/test_smaa.c).
 */
#include <dengine/de_gpu.h>
#include <dengine/de_render.h>

#include <stddef.h>

DE_EXTERN_C_BEGIN

/** The passes of de__smaa_record, in order. */
typedef enum de__smaa_pass {
    DE__SMAA_EDGES,   /**< colour -> edges (RGBA8; RG = left and top edge) */
    DE__SMAA_WEIGHTS, /**< edges -> blending weights (RGBA8) */
    DE__SMAA_BLEND,   /**< colour + weights -> anti-aliased colour (RGBA16F) */
    DE__SMAA_PASS_COUNT
} de__smaa_pass;

/** The format of the intermediate edges and weights textures (storage and sampled). */
#define DE__SMAA_INTERMEDIATE_FORMAT DE_FMT_RGBA8_UNORM

typedef struct de__smaa_gpu {
    de_gpu_pipeline pipeline[DE__SMAA_PASS_COUNT];
    de_gpu_sampler sampler;
    de_gpu_texture area, search;
    u32 sampler_index, area_index, search_index;
} de__smaa_gpu;

/**
 * Cooks the shader, makes the pipelines and sampler, and uploads the lookup textures (a blocking
 * copy on the graphics queue). On failure everything made so far is destroyed, `why` says what
 * failed, and the error state is left set.
 */
de_result de__smaa_gpu_create(de_gpu_device *dev, const de_allocator *alloc, de__smaa_gpu *out,
                              char *why, size_t why_size);
void de__smaa_gpu_destroy(de_gpu_device *dev, de__smaa_gpu *gpu);

/**
 * Records one pass: binds its pipeline, pushes the bindless indices and dispatches over
 * `width` x `height`. `quality` picks the preset (DENG-1303; edges and weights only, the blend
 * ignores it). `src` is the colour (EDGES, BLEND) or the edges (WEIGHTS); `aux` the
 * weights (BLEND only, otherwise ignored); `dst` the storage output. The caller places barriers.
 */
void de__smaa_record(de_gpu_cmd *cmd, de_gpu_device *dev, const de__smaa_gpu *gpu,
                     de__smaa_pass pass, de_gpu_texture src, de_gpu_texture aux,
                     de_gpu_texture dst, u32 width, u32 height, de_smaa_quality quality);

DE_EXTERN_C_END

#endif
