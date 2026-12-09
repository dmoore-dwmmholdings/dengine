/*
 * texture_api.c: the public cooked-texture API (include/dengine/de_texture.h; DENG-901). A thin
 * wrapper over the header-only DTEX parser render/formats/de_cooked_texture.h, so code without a
 * renderer (examples/ios_sample) can read a cooked texture through public headers only.
 */
#include <dengine/de_base.h>
#include <dengine/de_gpu.h>
#include <dengine/de_texture.h>

#include <string.h>

#include "render/formats/de_cooked_texture.h"

DE_STATIC_ASSERT(DE_TEXTURE_ROW_ALIGN == DE_COOKED_TEXTURE_ROW_ALIGN, "row alignment");
DE_STATIC_ASSERT(DE_TEXTURE_SUBRESOURCE_ALIGN == DE_COOKED_TEXTURE_SUBRESOURCE_ALIGN,
                 "subresource alignment");
DE_STATIC_ASSERT((u32)DE_TEXTURE_FLAG_SRGB == (u32)DE_COOKED_TEXTURE_SRGB &&
                     (u32)DE_TEXTURE_FLAG_CUBE == (u32)DE_COOKED_TEXTURE_CUBE &&
                     (u32)DE_TEXTURE_FLAG_PIXEL_ART == (u32)DE_COOKED_TEXTURE_PIXEL_ART &&
                     (u32)DE_TEXTURE_FLAG_HAS_ALPHA == (u32)DE_COOKED_TEXTURE_HAS_ALPHA,
                 "flags");
DE_STATIC_ASSERT((u32)DE_TEXTURE_USAGE_COLOR == (u32)DE_COOKED_TEXTURE_USAGE_COLOR &&
                     (u32)DE_TEXTURE_USAGE_NORMAL == (u32)DE_COOKED_TEXTURE_USAGE_NORMAL &&
                     (u32)DE_TEXTURE_USAGE_MASK == (u32)DE_COOKED_TEXTURE_USAGE_MASK &&
                     (u32)DE_TEXTURE_USAGE_ENVIRONMENT ==
                         (u32)DE_COOKED_TEXTURE_USAGE_ENVIRONMENT,
                 "usage");

/* The internal view again, from the public info (both describe the same blob). */
static bool view_of(const de_texture_info *t, de_cooked_texture_view *v) {
    const char *why = NULL;
    return t != NULL && t->data != NULL && de_cooked_texture_parse(t->data, t->size, v, &why);
}

de_result de_texture_parse(const void *data, u64 size, de_texture_info *out) {
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (data == NULL || out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_texture_parse: NULL %s",
                       data == NULL ? "data" : "out");
    de_cooked_texture_view v;
    const char *why = NULL;
    if (!de_cooked_texture_parse(data, size, &v, &why))
        return DE_FAIL(DE_ERR_PARSE, "not a cooked texture: %s", why != NULL ? why : "?");
    out->dim = (de_gpu_texture_dim)v.dim;
    out->format = (de_gpu_format)v.format;
    out->width = v.width;
    out->height = v.height;
    out->layer_count = v.depth_or_layers;
    out->mip_count = v.mip_count;
    out->flags = v.flags;
    out->usage = (de_texture_usage)v.usage;
    out->max_aniso = v.max_aniso;
    out->mip_bias = v.mip_bias;
    out->block_width = v.block.width;
    out->block_height = v.block.height;
    out->block_bytes = v.block.bytes;
    out->size = v.size;
    out->data = v.blob;
    return DE_OK;
}

de_result de_texture_subresource_get(const de_texture_info *t, u32 layer, u32 mip,
                                            de_texture_subresource *out) {
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (t == NULL || out == NULL || t->data == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_texture_subresource_get: NULL argument");
    if (layer >= t->layer_count || mip >= t->mip_count)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_texture_subresource_get: layer %u mip %u of %u x %u", layer, mip,
                       t->layer_count, t->mip_count);
    de_cooked_texture_view v;
    de_cooked_texture_subresource sr;
    if (!view_of(t, &v) || !de_cooked_texture_subresource_at(&v, layer * v.mip_count + mip, &sr))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_texture_subresource_get: not a texture from de_texture_parse");
    out->data = v.blob + sr.offset;
    out->offset = sr.offset;
    out->size = sr.size;
    out->row_pitch = sr.row_pitch;
    out->row_count = sr.row_count;
    out->width = sr.width;
    out->height = sr.height;
    return DE_OK;
}

u64 de_texture_upload_size(const de_texture_info *t) {
    de_cooked_texture_view v;
    if (!view_of(t, &v))
        return 0;
    u64 total = 0;
    for (u32 i = 0; i < v.subresource_count; ++i) {
        de_cooked_texture_subresource sr;
        if (!de_cooked_texture_subresource_at(&v, i, &sr))
            return 0;
        total = de_cooked_texture_align(total, DE_COOKED_TEXTURE_SUBRESOURCE_ALIGN) + sr.size;
    }
    return de_cooked_texture_align(total, DE_COOKED_TEXTURE_SUBRESOURCE_ALIGN);
}

void de_texture_gpu_desc(const de_texture_info *t, u32 usage, const char *name,
                                de_gpu_texture_desc *out) {
    if (t == NULL || out == NULL)
        return;
    memset(out, 0, sizeof *out);
    out->dim = t->dim;
    out->format = t->format;
    out->width = t->width;
    out->height = t->height;
    out->depth_or_layers = t->layer_count;
    out->mip_count = t->mip_count;
    out->sample_count = 1;
    out->usage = usage;
    out->name = name;
}

void de_texture_sampler_desc(const de_texture_info *t, f32 renderer_max_aniso,
                             de_gpu_sampler_desc *out) {
    if (t == NULL || out == NULL)
        return;
    f32 renderer = renderer_max_aniso >= 1.0f ? (renderer_max_aniso < 16.0f ? renderer_max_aniso : 16.0f)
                                              : 1.0f; /* also NaN */
    f32 aniso = renderer;
    if (t->max_aniso != 0u) {
        const f32 want = t->max_aniso > 16u ? 16.0f : (f32)t->max_aniso;
        aniso = want < renderer ? want : renderer;
    }
    f32 bias = t->mip_bias;
    if (!(bias == bias))
        bias = 0.0f;
    bias = bias > 2.0f ? 2.0f : (bias < -2.0f ? -2.0f : bias);
    const de_gpu_filter f = (t->flags & DE_TEXTURE_FLAG_PIXEL_ART) != 0u ? DE_FILTER_NEAREST
                                                                           : DE_FILTER_LINEAR;
    memset(out, 0, sizeof *out);
    out->min = out->mag = out->mip = f;
    out->max_aniso = f == DE_FILTER_LINEAR ? aniso : 1.0f;
    out->mip_bias = bias;
}
