/* image_gpu.c — a sampled GPU texture from a decoded image, without the cooker (DENG-936).
 *
 * One UPLOAD staging buffer holds every mip at the de_gpu copy layout (256-byte row pitch,
 * 512-byte mip offsets). One command list on DE_QUEUE_GRAPHICS moves the whole texture to
 * COPY_DST, copies each mip and moves it to SHADER_READ, so no queue ownership transfer is needed
 * for the graphics queue that samples it. The staging buffer is destroyed right after the submit:
 * de_gpu defers the release until the GPU has finished the work submitted before the destroy. */
#include "image/image_internal.h"

#include <string.h>

#if DE_HAS_GPU

static de_result gpu_fail(const char *what, const char *name) {
    const de_error *e = de_error_last();
    de_result r = e != NULL && e->result != DE_OK ? e->result : DE_ERR_INTERNAL;
    return DE_FAIL_WRAP(r, "de_image_texture_create(\"%s\"): %s failed", name, what);
}

de_result de_image_texture_create(de_gpu_device *gpu, const de_image *img,
                                  const de_image_texture_desc *desc, de_gpu_texture *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_image_texture_create: NULL out");
    memset(out, 0, sizeof *out);
    if (gpu == NULL || img == NULL || img->pixels == NULL || img->width == 0 || img->height == 0 ||
        img->size != (u64)img->width * img->height * 4u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_image_texture_create: NULL device, or a NULL or empty image");
    static const de_image_texture_desc zero = {0};
    if (desc == NULL)
        desc = &zero;
    const char *name = desc->name ? desc->name : "de_image";

    u32 mip_count = desc->mips ? de__image_mip_count(img->width, img->height) : 1u;
    de__image_mip mips[DE_GPU_MAX_MIPS];
    u64 total = 0;
    DE_TRY(de__image_mip_layout(img->width, img->height, mip_count, mips, &total));

    de_gpu_texture tex = de_gpu_texture_create(
        gpu, &(de_gpu_texture_desc){
                 .dim = DE_TEX_2D,
                 .format = desc->linear ? DE_FMT_RGBA8_UNORM : DE_FMT_RGBA8_SRGB,
                 .width = img->width,
                 .height = img->height,
                 .depth_or_layers = 1,
                 .mip_count = mip_count,
                 .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST | desc->extra_usage,
                 .name = name,
             });
    if (tex.id == 0)
        return gpu_fail("texture creation", name);
    de_gpu_buffer staging = de_gpu_buffer_create(
        gpu, &(de_gpu_buffer_desc){
                 .size = total, .usage = DE_USAGE_COPY_SRC, .memory = DE_MEM_UPLOAD, .name = name});
    if (staging.id == 0) {
        de_result r = gpu_fail("staging buffer creation", name);
        de_gpu_texture_destroy(gpu, tex);
        return r;
    }
    u8 *dst = (u8 *)de_gpu_buffer_map(gpu, staging);
    de_result r = dst != NULL ? de__image_write_mips(img, desc->linear, mip_count, mips, dst)
                              : gpu_fail("mapping the staging buffer", name);
    de_gpu_cmd *c = NULL;
    if (r == DE_OK) {
        c = de_gpu_cmd_begin(gpu, DE_QUEUE_GRAPHICS, name);
        if (c == NULL)
            r = gpu_fail("de_gpu_cmd_begin", name);
    }
    if (r == DE_OK) {
        de_gpu_cmd_barriers(c,
                            &(de_gpu_barrier){.texture = tex,
                                              .before = DE_ACCESS_NONE,
                                              .after = DE_ACCESS_COPY_DST},
                            1);
        for (u32 m = 0; m < mip_count; ++m)
            de_gpu_cmd_copy_buffer_to_texture(c, tex, m, 0, staging, mips[m].offset,
                                              mips[m].row_pitch);
        de_gpu_cmd_barriers(c,
                            &(de_gpu_barrier){.texture = tex,
                                              .before = DE_ACCESS_COPY_DST,
                                              .after = DE_ACCESS_SHADER_READ},
                            1);
        de_gpu_cmd *const lists[1] = {c};
        r = de_gpu_queue_submit(gpu, DE_QUEUE_GRAPHICS,
                                &(de_gpu_submit){.cmds = lists,
                                                 .cmd_count = 1,
                                                 .signal = desc->signal,
                                                 .signal_value = desc->signal_value});
        if (r != DE_OK)
            r = DE_FAIL_WRAP(r, "de_image_texture_create(\"%s\"): submit failed", name);
    }
    de_gpu_buffer_destroy(gpu, staging);
    if (r != DE_OK) {
        de_gpu_texture_destroy(gpu, tex);
        return r;
    }
    *out = tex;
    return DE_OK;
}

#else /* !DE_HAS_GPU */

de_result de_image_texture_create(de_gpu_device *gpu, const de_image *img,
                                  const de_image_texture_desc *desc, de_gpu_texture *out) {
    (void)gpu;
    (void)img;
    (void)desc;
    if (out != NULL)
        memset(out, 0, sizeof *out);
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "de_image_texture_create: this build has no GPU module (DE_HEADLESS)");
}

#endif
