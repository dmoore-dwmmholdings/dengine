/* DENG-1281: the native temporal upscaler of the Metal backend, MTLFXTemporalScaler (MetalFX).
 *
 * One mtl_scaler is one MTLFXTemporalScaler for one size and format set; MetalFX owns the history.
 * The render module (render/upscale/metalfx.c) keeps a few of them, one per input size, so a
 * dynamic-resolution change that returns to an earlier size does not rebuild anything.
 *
 * Dynamic resolution: the scaler is made with input content properties, and every dispatch sets
 * inputContentWidth/Height. Textures larger than the content (a max-size input) therefore work
 * with no rebuild; the render module's own textures are exactly the content size today.
 *
 * Sync: MetalFX encodes its own encoders outside this backend's fence epochs, and the heaps are
 * untracked. The scaler's MTLFence orders them: a small blit encoder (it waits for the epoch before)
 * updates the fence, MetalFX waits for it and updates it again, and a second blit encoder waits for
 * it. The two blits also give the render graph's pass zone its timestamps. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "gpu/metal/mtl_internal.h"

/* DENG-1358: the iOS simulator SDK has no MetalFX headers. There the backend reports the scaler as
 * unsupported (r.upscaler metalfx then falls back like any unsupported explicit request). Device
 * iOS and macOS keep MetalFX. */
#if __has_include(<MetalFX/MetalFX.h>)
#import <MetalFX/MetalFX.h>

#include <math.h>
#include <string.h>

struct de_gpu_temporal_scaler {
    void *scaler; /* id<MTLFXTemporalScaler>, retained */
    void *fence;  /* id<MTLFence>, retained */
    void *marker; /* id<MTLBuffer>, 4 bytes: the empty-encoder fills below write it */
    de_gpu_temporal_scaler_desc desc;
};

static bool supported(de_gpu_device *d) {
    if (@available(macos 13.0, ios 16.0, *)) {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)de__mtl_dev(d)->device;
        return [MTLFXTemporalScalerDescriptor supportsDevice:dev];
    }
    return false;
}

bool de__mtl_temporal_scaler_supported(de_gpu_device *d) {
    return supported(d);
}

de_result de__mtl_temporal_scaler_create(de_gpu_device *d, const de_gpu_temporal_scaler_desc *desc,
                                         de_gpu_temporal_scaler **out) {
    *out = NULL;
    if (!supported(d))
        return de__gpu_fail(d, DE_ERR_UNSUPPORTED, "metal: MetalFX is not supported here");
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)de__mtl_dev(d)->device;
        MTLFXTemporalScalerDescriptor *td = [MTLFXTemporalScalerDescriptor new];
        td.colorTextureFormat = (MTLPixelFormat)de__mtl_pixel_format(desc->color_format);
        td.depthTextureFormat = (MTLPixelFormat)de__mtl_pixel_format(desc->depth_format);
        td.motionTextureFormat = (MTLPixelFormat)de__mtl_pixel_format(desc->motion_format);
        td.outputTextureFormat = (MTLPixelFormat)de__mtl_pixel_format(desc->output_format);
        td.inputWidth = desc->input_width;
        td.inputHeight = desc->input_height;
        td.outputWidth = desc->output_width;
        td.outputHeight = desc->output_height;
        td.autoExposureEnabled = NO;
        td.requiresSynchronousInitialization = YES;
        if (desc->min_scale > 0) {
            const f32 lo = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:dev];
            const f32 hi = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:dev];
            td.inputContentPropertiesEnabled = YES;
            td.inputContentMinScale = fminf(fmaxf(desc->min_scale, lo), hi);
            td.inputContentMaxScale = hi;
        }
        id<MTLFXTemporalScaler> s = [td newTemporalScalerWithDevice:dev];
        id<MTLFence> fence = s ? [dev newFence] : nil;
        id<MTLBuffer> marker = s ? [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate] : nil;
        if (s == nil || fence == nil || marker == nil)
            return de__gpu_fail(d, DE_ERR_UNSUPPORTED, "metal: MetalFX refused a %ux%u -> %ux%u scaler",
                                desc->input_width, desc->input_height, desc->output_width,
                                desc->output_height);
        s.fence = fence;
        de_gpu_temporal_scaler *r = DE_NEW(d->alloc, de_gpu_temporal_scaler, DE_MEM_RENDER);
        if (!r)
            return de__gpu_fail(d, DE_ERR_OUT_OF_MEMORY, "metal: MetalFX scaler record");
        r->scaler = (void *)CFBridgingRetain(s);
        r->fence = (void *)CFBridgingRetain(fence);
        r->marker = (void *)CFBridgingRetain(marker);
        r->desc = *desc;
        *out = r;
        return DE_OK;
    }
}

void de__mtl_temporal_scaler_destroy(de_gpu_device *d, de_gpu_temporal_scaler *s) {
    if (!s)
        return;
    @autoreleasepool {
        (void)CFBridgingRelease(s->scaler);
        (void)CFBridgingRelease(s->fence);
        (void)CFBridgingRelease(s->marker);
    }
    DE_FREE(d->alloc, s, sizeof *s);
}

static id<MTLTexture> texture_of(de_gpu_device *d, de_gpu_texture h) {
    de__gpu_texture *t = de__gpu_get_texture(d, h);
    return t ? (__bridge id<MTLTexture>)DE__GPU_PAYLOAD(mtl_texture, t)->texture : nil;
}

void de__mtl_cmd_temporal_scale(de_gpu_cmd *c, de_gpu_temporal_scaler *s,
                                const de_gpu_temporal_scale_args *a) {
    mtl_cmd *mc = (mtl_cmd *)de__gpu_cmd_payload(c);
    if (!mc->cb)
        return;
    @autoreleasepool {
        id<MTLTexture> color = texture_of(c->device, a->color);
        id<MTLTexture> depth = texture_of(c->device, a->depth);
        id<MTLTexture> motion = texture_of(c->device, a->motion);
        id<MTLTexture> output = texture_of(c->device, a->output);
        id<MTLTexture> exposure = a->exposure.id ? texture_of(c->device, a->exposure) : nil;
        id<MTLFXTemporalScaler> scaler = (__bridge id<MTLFXTemporalScaler>)s->scaler;
        id<MTLFence> fence = (__bridge id<MTLFence>)s->fence;
        if (!color || !depth || !motion || !output)
            return;
        if (color.width != s->desc.input_width || color.height != s->desc.input_height ||
            output.width != s->desc.output_width || output.height != s->desc.output_height ||
            color.pixelFormat != scaler.colorTextureFormat ||
            depth.pixelFormat != scaler.depthTextureFormat ||
            motion.pixelFormat != scaler.motionTextureFormat ||
            output.pixelFormat != scaler.outputTextureFormat) {
            de__gpu_fail(c->device, DE_ERR_INVALID_ARGUMENT,
                         "metal: MetalFX textures do not match the scaler (size or format)");
            return;
        }
        scaler.colorTexture = color;
        scaler.depthTexture = depth;
        scaler.motionTexture = motion;
        scaler.outputTexture = output;
        scaler.exposureTexture = exposure;
        scaler.inputContentWidth = a->content_width ? a->content_width : color.width;
        scaler.inputContentHeight = a->content_height ? a->content_height : color.height;
        scaler.jitterOffsetX = a->jitter_x;
        scaler.jitterOffsetY = a->jitter_y;
        scaler.motionVectorScaleX = a->motion_scale_x;
        scaler.motionVectorScaleY = a->motion_scale_y;
        scaler.preExposure = a->pre_exposure;
        scaler.depthReversed = a->depth_reversed;
        scaler.reset = a->reset;

        /* The blit fills are real work, so the encoders' timestamps (the pass zone) bracket
         * MetalFX; an empty encoder is sampled at once, before it waits. */
        id<MTLBuffer> marker = (__bridge id<MTLBuffer>)s->marker;
        de__mtl_encoder_end(c);
        id<MTLBlitCommandEncoder> before =
            (__bridge id<MTLBlitCommandEncoder>)de__mtl_cmd_encoder(c, DE__MTL_ENC_BLIT);
        if (before == nil)
            return;
        [before fillBuffer:marker range:NSMakeRange(0, 4) value:0];
        [before updateFence:fence];
        de__mtl_encoder_end(c);
        [scaler encodeToCommandBuffer:(__bridge id<MTLCommandBuffer>)mc->cb];
        id<MTLBlitCommandEncoder> after =
            (__bridge id<MTLBlitCommandEncoder>)de__mtl_cmd_encoder(c, DE__MTL_ENC_BLIT);
        if (after != nil) {
            [after waitForFence:fence];
            [after fillBuffer:marker range:NSMakeRange(4, 4) value:0];
        }
        de__mtl_encoder_end(c);
    }
}

#else /* no MetalFX SDK (iOS simulator) */

bool de__mtl_temporal_scaler_supported(de_gpu_device *d) {
    (void)d;
    return false;
}

de_result de__mtl_temporal_scaler_create(de_gpu_device *d, const de_gpu_temporal_scaler_desc *desc,
                                         de_gpu_temporal_scaler **out) {
    (void)desc;
    *out = NULL;
    return de__gpu_fail(d, DE_ERR_UNSUPPORTED, "metal: MetalFX is not available in this SDK");
}

void de__mtl_temporal_scaler_destroy(de_gpu_device *d, de_gpu_temporal_scaler *s) {
    (void)d;
    (void)s;
}

void de__mtl_cmd_temporal_scale(de_gpu_cmd *c, de_gpu_temporal_scaler *s,
                                const de_gpu_temporal_scale_args *args) {
    (void)c;
    (void)s;
    (void)args;
}

#endif
