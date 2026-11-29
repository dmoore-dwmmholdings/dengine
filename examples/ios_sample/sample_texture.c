/*
 * sample_texture.c: the cooked ASTC texture of examples/ios_sample (DENG-895). On iOS the game
 * has no renderer (the simulator GPU is below the Base tier), so it registers a small runtime
 * `texture` type of its own. Its loader parses the cooked DTEX blob from game.dpak
 * (render/formats/de_cooked_texture.h, header-only), checks that the format is ASTC, creates the
 * GPU texture and copies every mip into it. The log line "ios_sample: texture ready: ASTC..."
 * proves that the iOS pack holds ASTC and that the GPU took it; the simulator tests look for it.
 *
 * Desktop builds do not load it: there the texture type belongs to the renderer and its importer
 * (the desktop pack holds BC7, not ASTC).
 */
#include "sample_texture.h"

#include <dengine/de_asset.h>
#include <dengine/de_debug.h>
#include <dengine/de_gpu.h>
#include <dengine/de_platform.h>
#include <string.h>

#include "render/formats/de_cooked_texture.h"

#define SAMPLE_TEXTURE_WAIT_NS (5ull * 1000000000ull)

typedef struct sample_tex {
    de_engine *e;
    de_gpu_texture tex;
} sample_tex;

static struct {
    de_log_category log;
    de_load_handle load;
    u64 start_ns;
    bool done;
} s_tex;

static const char *astc_name(u32 format) {
    switch (format) {
    case DE_FMT_ASTC_4X4_UNORM:
        return "ASTC_4X4_UNORM";
    case DE_FMT_ASTC_4X4_SRGB:
        return "ASTC_4X4_SRGB";
    case DE_FMT_ASTC_6X6_UNORM:
        return "ASTC_6X6_UNORM";
    case DE_FMT_ASTC_6X6_SRGB:
        return "ASTC_6X6_SRGB";
    case DE_FMT_ASTC_8X8_UNORM:
        return "ASTC_8X8_UNORM";
    case DE_FMT_ASTC_8X8_SRGB:
        return "ASTC_8X8_SRGB";
    default:
        return NULL;
    }
}

/* Copies the mips of layer 0 into `t` through one upload buffer, and waits for the copy. */
static de_result upload(de_gpu_device *d, de_gpu_texture t, const de_cooked_texture_view *v) {
    u64 total = 0;
    for (u32 m = 0; m < v->mip_count; ++m) {
        de_cooked_texture_subresource sr;
        if (!de_cooked_texture_subresource_at(v, m, &sr))
            return DE_FAIL(DE_ERR_PARSE, "sample texture: no mip %u", m);
        total = de_cooked_texture_align(total + sr.size, DE_COOKED_TEXTURE_SUBRESOURCE_ALIGN);
    }
    de_gpu_buffer up = de_gpu_buffer_create(d, &(de_gpu_buffer_desc){.size = total,
                                                                     .usage = DE_USAGE_COPY_SRC,
                                                                     .memory = DE_MEM_UPLOAD,
                                                                     .name = "sample texture"});
    de_gpu_fence fence = de_gpu_fence_create(d, 0);
    de_result res = DE_OK;
    u8 *dst = DE_HANDLE_VALID(up) ? (u8 *)de_gpu_buffer_map(d, up) : NULL;
    de_gpu_cmd *c = NULL;
    if (dst == NULL || !DE_HANDLE_VALID(fence) ||
        (c = de_gpu_cmd_begin(d, DE_QUEUE_GRAPHICS, "sample texture")) == NULL) {
        res = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "sample texture: no upload buffer");
        goto done;
    }
    de_gpu_barrier b = {.texture = t, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST};
    de_gpu_cmd_barriers(c, &b, 1);
    u64 at = 0;
    for (u32 m = 0; m < v->mip_count; ++m) {
        de_cooked_texture_subresource sr;
        (void)de_cooked_texture_subresource_at(v, m, &sr);
        memcpy(dst + at, v->blob + sr.offset, (size_t)sr.size);
        de_gpu_cmd_copy_buffer_to_texture(c, t, m, 0, up, at, sr.row_pitch);
        at = de_cooked_texture_align(at + sr.size, DE_COOKED_TEXTURE_SUBRESOURCE_ALIGN);
    }
    b.before = DE_ACCESS_COPY_DST;
    b.after = DE_ACCESS_SHADER_READ;
    de_gpu_cmd_barriers(c, &b, 1);
    de_gpu_submit s = {.cmds = &c, .cmd_count = 1, .signal = fence, .signal_value = 1};
    res = de_gpu_queue_submit(d, DE_QUEUE_GRAPHICS, &s);
    if (res == DE_OK)
        res = de_gpu_fence_wait(d, fence, 1, SAMPLE_TEXTURE_WAIT_NS);
done:
    if (DE_HANDLE_VALID(fence))
        de_gpu_fence_destroy(d, fence);
    if (DE_HANDLE_VALID(up))
        de_gpu_buffer_destroy(d, up);
    return res;
}

static de_result load(de_asset_load_ctx *ctx) {
    de_engine *e = (de_engine *)de_asset_load_ctx_user(ctx);
    u64 size = 0;
    const void *data = de_asset_load_ctx_data(ctx, &size);
    de_cooked_texture_view v;
    const char *why = NULL;
    if (!de_cooked_texture_parse(data, size, &v, &why))
        return de_asset_load_ctx_fail(ctx, DE_ERR_PARSE, "not a cooked texture: %s", why);
    const char *name = astc_name(v.format);
    if (name == NULL)
        return de_asset_load_ctx_fail(ctx, DE_ERR_UNSUPPORTED, "format %u is not ASTC", v.format);
    if (e->gpu == NULL)
        return de_asset_load_ctx_fail(ctx, DE_ERR_UNSUPPORTED, "no GPU device");
    de_gpu_texture t = de_gpu_texture_create(
        e->gpu, &(de_gpu_texture_desc){.format = (de_gpu_format)v.format,
                                       .width = v.width,
                                       .height = v.height,
                                       .mip_count = v.mip_count,
                                       .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST,
                                       .name = SAMPLE_TEXTURE});
    if (!DE_HANDLE_VALID(t)) {
        const de_error *err = de_error_last();
        return de_asset_load_ctx_fail(ctx, DE_ERR_UNSUPPORTED, "the GPU refused %s: %s", name,
                                      err != NULL ? err->message : "?");
    }
    const de_result r = upload(e->gpu, t, &v);
    if (r != DE_OK) {
        de_gpu_texture_destroy(e->gpu, t);
        return de_asset_load_ctx_fail(ctx, r, "uploading %s failed", name);
    }
    sample_tex *st = (sample_tex *)DE_ALLOC(e->allocator, sizeof *st, DE_ALIGNOF(sample_tex),
                                            DE_MEM_ASSET);
    if (st == NULL) {
        de_gpu_texture_destroy(e->gpu, t);
        return de_asset_load_ctx_fail(ctx, DE_ERR_OUT_OF_MEMORY, "no memory");
    }
    st->e = e;
    st->tex = t;
    de_asset_load_ctx_set_object(ctx, st, v.size);
    DE_INFO(s_tex.log, "ios_sample: texture ready: %s %ux%u, %u mips, uploaded to the GPU", name,
            v.width, v.height, v.mip_count);
    return DE_OK;
}

static void unload(void *object, void *user) {
    (void)user;
    sample_tex *st = (sample_tex *)object;
    if (st == NULL)
        return;
    if (st->e->gpu != NULL) {
        de_gpu_wait_idle(st->e->gpu);
        de_gpu_texture_destroy(st->e->gpu, st->tex);
    }
    DE_FREE(st->e->allocator, st, sizeof *st);
}

de_result sample_texture_register(de_engine *e, de_log_category log) {
    memset(&s_tex, 0, sizeof s_tex);
    s_tex.log = log;
    de_asset_type_desc td;
    memset(&td, 0, sizeof td);
    td.name = "texture";
    td.load = load;
    td.unload = unload;
    td.user = e;
    td.main_thread_load = true; /* GPU objects and a blocking copy: on the main thread */
    td.category = DE_ASSET_CAT_GPU_TEXTURE;
    if (!DE_HANDLE_VALID(de_asset_type_register(e->assets, &td)))
        return DE_FAIL_WRAP(de_error_last() ? de_error_last()->result : DE_ERR_INTERNAL,
                            "ios_sample: registering the texture type");
    return DE_OK;
}

void sample_texture_start(de_engine *e) {
    s_tex.load = de_asset_load(e->assets, de_asset_id_from(SAMPLE_TEXTURE), 0);
    s_tex.start_ns = de_time_now_ns();
    if (!DE_HANDLE_VALID(s_tex.load)) {
        DE_ERROR(s_tex.log, "ios_sample: FAILED: de_asset_load of the texture");
        s_tex.done = true;
    }
}

void sample_texture_watch(de_engine *e, u64 timeout_ns) {
    if (s_tex.done)
        return;
    de_load_info info;
    const de_load_state st = de_asset_status(e->assets, s_tex.load, &info);
    const bool final = st != DE_LOAD_PENDING && st != DE_LOAD_LOADING;
    if (!final && de_time_now_ns() - s_tex.start_ns < timeout_ns)
        return;
    s_tex.done = true;
    if (st != DE_LOAD_READY)
        DE_ERROR(s_tex.log, "ios_sample: FAILED: texture not loaded (state %d): %s", (int)st,
                 final ? info.first_error_msg : "timed out");
}

void sample_texture_stop(de_engine *e) {
    if (DE_HANDLE_VALID(s_tex.load))
        de_asset_release(e->assets, s_tex.load);
    s_tex.load = (de_load_handle){0};
}
