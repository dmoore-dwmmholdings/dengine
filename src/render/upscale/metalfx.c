/* DENG-1281: the MetalFX temporal upscaler backend (MTLFXTemporalScaler through the RHI's
 * de_gpu_temporal_scaler). Selected only by an explicit `r.upscaler metalfx`: the descriptor is
 * registered as explicit-only, so AUTO keeps resolving to TAA (DENG-1277 decides that later).
 *
 * MetalFX keeps the history, so the backend exposes none ("opaque native history"). One native
 * scaler exists per input size, kept in a small cache: dynamic resolution moving between sizes
 * it has seen reuses them instead of rebuilding. A size change still resets the history (the
 * upscaler core sets `reset`). r.taa.sharpen does not apply: MetalFX has no sharpen control. */
#include "render/upscale/upscaler.h"
#include "render/renderer_internal.h"
#include <string.h>

#define MFX_CACHE 4u
#define MFX_MIN_SCALE 0.25f

typedef struct mfx_entry {
    de_gpu_temporal_scaler *scaler;
    de__upscale_size size;
    de_gpu_format depth_format;
    u64 used;
} mfx_entry;
typedef struct mfx_state {
    de_renderer *renderer;
    mfx_entry entries[MFX_CACHE];
    de__upscale_size size;
    u64 clock;
} mfx_state;

static de_gpu_temporal_scaler *build(mfx_state *s, de__upscale_size size, de_gpu_format depth) {
    de_gpu_temporal_scaler *out = NULL;
    const de_gpu_temporal_scaler_desc desc = {.input_width = size.input_width,
                                              .input_height = size.input_height,
                                              .output_width = size.output_width,
                                              .output_height = size.output_height,
                                              .color_format = DE_FMT_RGBA16_FLOAT,
                                              .depth_format = depth,
                                              .motion_format = DE_FMT_RG16_FLOAT,
                                              .output_format = DE_FMT_RGBA16_FLOAT,
                                              .min_scale = MFX_MIN_SCALE};
    return de_gpu_temporal_scaler_create(s->renderer->dev, &desc, &out) == DE_OK ? out : NULL;
}
/* The scaler for `size` and `depth`: cached, else made (the least recently used one goes). */
static mfx_entry *lookup(mfx_state *s, de__upscale_size size, de_gpu_format depth, bool create) {
    mfx_entry *free_slot = NULL, *oldest = &s->entries[0];
    for (u32 i = 0; i < MFX_CACHE; ++i) {
        mfx_entry *e = &s->entries[i];
        if (e->scaler && e->depth_format == depth && !memcmp(&e->size, &size, sizeof size)) {
            e->used = ++s->clock;
            return e;
        }
        if (!e->scaler)
            free_slot = e;
        else if (e->used < oldest->used || !oldest->scaler)
            oldest = e;
    }
    if (!create)
        return NULL;
    de_gpu_temporal_scaler *made = build(s, size, depth);
    if (!made)
        return NULL;
    mfx_entry *e = free_slot ? free_slot : oldest;
    if (e->scaler)
        de_gpu_temporal_scaler_destroy(s->renderer->dev, e->scaler);
    *e = (mfx_entry){made, size, depth, ++s->clock};
    return e;
}
static de_result init(de_renderer *r, void **out) {
    *out = NULL;
    if (!de_gpu_temporal_scaler_supported(r->dev))
        return DE_FAIL(DE_ERR_UNSUPPORTED, "MetalFX: not supported on this device");
    mfx_state *s = DE_NEW(r->alloc, mfx_state, DE_MEM_RENDER);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "MetalFX: backend state");
    *s = (mfx_state){.renderer = r};
    /* A trial scaler proves the native path works before the view commits to it; a failure falls
     * back to TAA (upscaler.c ensure_backend). */
    const de__upscale_size probe = {64, 64, 128, 128};
    de_gpu_temporal_scaler *trial = build(s, probe, DE_FMT_D32_FLOAT);
    if (!trial) {
        DE_FREE(r->alloc, s, sizeof *s);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "MetalFX: the device refused a scaler");
    }
    de_gpu_temporal_scaler_destroy(r->dev, trial);
    *out = s;
    return DE_OK;
}
static de_result resize(void *state, de__upscale_size size, de__upscale_history *history) {
    mfx_state *s = state;
    *history = (de__upscale_history){0}; /* MetalFX owns its history */
    if (!lookup(s, size, DE_FMT_D32_FLOAT, true))
        return DE_FAIL(DE_ERR_UNSUPPORTED, "MetalFX: no %ux%u -> %ux%u scaler", size.input_width,
                       size.input_height, size.output_width, size.output_height);
    s->size = size;
    return DE_OK;
}
/* Test hook: scales the jitter sent to MetalFX per axis (default 1, 1) so a test can compare signs. */
static de_vec2 g_jitter_sign = {1.f, 1.f};
void de__metalfx_set_jitter_sign(f32 x, f32 y) {
    g_jitter_sign = (de_vec2){x, y};
}
static void dispatch(void *state, de_gpu_cmd *cmd, const de__upscale_inputs *in,
                     const de__upscale_outputs *out) {
    mfx_state *s = state;
    const de_gpu_format depth = in->depth_format ? in->depth_format : DE_FMT_D32_FLOAT;
    mfx_entry *e = lookup(s, s->size, depth, true);
    if (!e)
        return;
    /* Jitter: the engine's offset of the sample point inside the pixel, in input pixels, positive
     * y down. DENG-1289: MetalFX wants the opposite, the shift applied to the projection, so both
     * axes are negated. Measured against the 16x reference (FLIP mean, rotated quad): static scene
     * x as-is 0.0288, x negated 0.0244; moving scene (x, y) as-is 0.047, x negated 0.037, both
     * negated 0.030 (best), zero 0.032 (test rendered_metalfx_jitter_sign_on_moving_scene). Canonical motion is the unjittered current-minus-previous
     * NDC delta; MetalFX wants previous minus current in input pixels (x right, y down). */
    de_gpu_cmd_temporal_scale(cmd, e->scaler,
                              &(de_gpu_temporal_scale_args){
                                  .color = in->color,
                                  .depth = in->depth,
                                  .motion = in->motion,
                                  .exposure = in->exposure,
                                  .output = out->color,
                                  .content_width = in->size.input_width,
                                  .content_height = in->size.input_height,
                                  .jitter_x = -in->jitter.x * g_jitter_sign.x,
                                  .jitter_y = -in->jitter.y * g_jitter_sign.y,
                                  .motion_scale_x = -.5f * (f32)in->size.input_width,
                                  .motion_scale_y = .5f * (f32)in->size.input_height,
                                  .pre_exposure = in->pre_exposure,
                                  .reset = in->reset,
                                  .depth_reversed = true});
}
static void destroy(void *state) {
    mfx_state *s = state;
    if (!s)
        return;
    for (u32 i = 0; i < MFX_CACHE; ++i)
        if (s->entries[i].scaler)
            de_gpu_temporal_scaler_destroy(s->renderer->dev, s->entries[i].scaler);
    DE_FREE(s->renderer->alloc, s, sizeof *s);
}
const de__upscaler_backend *de__metalfx_backend(void) {
    static const de__upscaler_backend backend = {"MetalFX", DE_UPSCALE_METALFX, init,
                                                 resize,    dispatch,           destroy};
    return &backend;
}
