/*
 * fxaa.c: FXAA, the opt-in spatial anti-aliasing (DENG-1113). A post stage "post.fxaa" after the
 * tonemapper: when a view's effective settings ask for DE_AA_FXAA and no temporal upscaler runs,
 * one compute pass (shaders/post/fxaa.slang) filters the tonemapped colour into a new texture of
 * the same size. Declared in views_internal.h.
 *
 * The shader and pipeline are made at first use (render thread, like the TAA backend), so a
 * renderer that never enables FXAA never cooks it. When that fails, FXAA stays off and a warning
 * says why once.
 */
#include "render/views_internal.h"

#include "render/renderer_internal.h"
#include "render/graph/rg_internal.h"
#include "render/shaders/engine_shaders.h"

#include <string.h>

/** Push constants of fxaa.slang (FxaaPush). */
typedef struct fxaa_push {
    u32 src, dst, smp, width, height, pad[3];
} fxaa_push;
DE_STATIC_ASSERT(sizeof(fxaa_push) == 32, "FxaaPush ABI");

struct de__fxaa {
    de_renderer *r;
    bool tried; /**< first use attempted: the pipeline is valid, or FXAA is off for good */
    de_gpu_pipeline pipeline;
    de_gpu_sampler sampler;
    u32 sampler_index;
};

typedef struct fxaa_pass {
    de__fxaa *f;
    de_rg_resource src, dst;
    u32 width, height;
} fxaa_pass;

static bool ensure_ready(de__fxaa *f) {
    if (f->tried)
        return DE_HANDLE_VALID(f->pipeline);
    f->tried = true;
    de_renderer *r = f->r;
    char why[256] = "";
    f->sampler = de_gpu_sampler_create(r->dev, &(de_gpu_sampler_desc){.min = DE_FILTER_LINEAR,
                                                                      .mag = DE_FILTER_LINEAR,
                                                                      .mip = DE_FILTER_NEAREST,
                                                                      .u = DE_ADDR_CLAMP,
                                                                      .v = DE_ADDR_CLAMP,
                                                                      .w = DE_ADDR_CLAMP});
    if (!DE_HANDLE_VALID(f->sampler)) {
        DE_WARN(r->log, "renderer: FXAA is off (no sampler)");
        return false;
    }
    f->sampler_index = de_gpu_sampler_bindless(r->dev, f->sampler);
    de__engine_shader_code code;
    const char *entry = "cs_fxaa";
    if (de__engine_shader_load(r->dev, r->alloc, "post_fxaa", 0, &entry, 1, &code, why,
                               sizeof why) != DE_OK) {
        de_error_clear();
        DE_WARN(r->log, "renderer: FXAA is off (%s)", why);
        return false;
    }
    f->pipeline = de_gpu_pipeline_create(
        r->dev, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE,
                                        .cs = code.entries[0].blob,
                                        .push_constant_bytes = sizeof(fxaa_push),
                                        .threadgroup_size = {8, 8, 1},
                                        .name = "post.fxaa"});
    de__engine_shader_code_free(&code);
    if (!DE_HANDLE_VALID(f->pipeline)) {
        de_error_clear();
        DE_WARN(r->log, "renderer: FXAA is off (no compute pipeline)");
        return false;
    }
    return true;
}

static void execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const fxaa_pass *p = user;
    de_gpu_device *dev = p->f->r->dev;
    const fxaa_push push = {.src = de_gpu_texture_bindless(dev, de_rg_texture(pass, p->src), 0,
                                                           false),
                            .dst = de_gpu_texture_bindless(dev, de_rg_texture(pass, p->dst), 0,
                                                           true),
                            .smp = p->f->sampler_index,
                            .width = p->width,
                            .height = p->height};
    de_gpu_cmd_set_pipeline(cmd, p->f->pipeline);
    de_gpu_cmd_push_constants(cmd, &push, sizeof push);
    de_gpu_cmd_dispatch(cmd, (p->width + 7) / 8, (p->height + 7) / 8, 1);
}

/* Runs only on the tonemapped colour of a lit view: a temporal upscaler already anti-aliases,
 * debug views and captures must stay exact, and pixel art is meant to be sharp. */
static void stage(de__view_frame *vf, void *user) {
    de__fxaa *f = user;
    if (vf->settings == NULL || vf->settings->aa != DE_AA_FXAA || vf->temporal_enabled ||
        vf->pixel_art != NULL || vf->probe_capture ||
        vf->display.mode != DE_VIEW_RENDER_LIT ||
        (vf->display.disabled_features & DE_VIEW_DISABLE_POST_EFFECTS) ||
        vf->color.id == vf->initial_color.id || vf->color_is_scene_linear || vf->width == 0 ||
        vf->height == 0)
        return;
    if (!ensure_ready(f))
        return;
    de_rg *g = vf->graph;
    fxaa_pass *p = de_arena_push(g->arena, sizeof *p, 16);
    if (p == NULL) {
        g->oom = true;
        return;
    }
    *p = (fxaa_pass){.f = f, .src = vf->color, .width = vf->width, .height = vf->height};
    p->dst = de_rg_create_texture(
        g, &(de_gpu_texture_desc){.width = vf->width,
                                  .height = vf->height,
                                  .format = DE_FMT_RGBA16_FLOAT,
                                  .usage = DE_USAGE_STORAGE | DE_USAGE_SAMPLED | DE_USAGE_COPY_SRC,
                                  .name = "post.fxaa"});
    if (!p->dst.id)
        return;
    de_rg_pass *pass = de_rg_add_pass(g, "post.fxaa", DE_QUEUE_GRAPHICS, execute, p);
    if (pass == NULL)
        return;
    de_rg_read(pass, p->src, DE_ACCESS_SHADER_READ);
    de_rg_write(pass, p->dst, DE_ACCESS_SHADER_WRITE);
    vf->color = p->dst;
    vf->color_format = DE_FMT_RGBA16_FLOAT;
}

de_result de__fxaa_create(de_renderer *r, de__fxaa **out) {
    *out = NULL;
    de__fxaa *f = DE_NEW(r->alloc, de__fxaa, DE_MEM_RENDER);
    if (f == NULL)
        return DE_FAIL_WRAP(DE_ERR_OUT_OF_MEMORY, "FXAA");
    *f = (de__fxaa){.r = r};
    const de_result res =
        de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIEW_ORDER_FXAA, "post.fxaa", stage, f);
    if (res != DE_OK) {
        DE_FREE(r->alloc, f, sizeof *f);
        return res;
    }
    *out = f;
    return DE_OK;
}

void de__fxaa_destroy(de_renderer *r, de__fxaa *f) {
    if (f == NULL)
        return;
    if (DE_HANDLE_VALID(f->pipeline))
        de_gpu_pipeline_destroy(r->dev, f->pipeline);
    if (DE_HANDLE_VALID(f->sampler))
        de_gpu_sampler_destroy(r->dev, f->sampler);
    DE_FREE(r->alloc, f, sizeof *f);
}
