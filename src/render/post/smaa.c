/*
 * smaa.c: SMAA 1x, the opt-in spatial anti-aliasing (DENG-1118). A post stage "post.smaa" after
 * the tonemapper, gated like FXAA (fxaa.c): when a view's effective settings ask for DE_AA_SMAA
 * and no temporal upscaler runs, three compute passes (shaders/post/smaa.slang) find the luma
 * edges, compute the blending weights with the area and search lookup textures, and blend the
 * tonemapped colour into a new texture of the same size. Declared in views_internal.h; the GPU
 * core (de__smaa_gpu) is in smaa.h so tests can run the passes without a renderer.
 *
 * Everything is made at first use (render thread), so a renderer that never enables SMAA never
 * cooks the shader or uploads the tables. When that fails, SMAA stays off and a warning says why
 * once.
 */
#include "render/post/smaa.h"

#include "render/views_internal.h"

#include "render/renderer_internal.h"
#include "render/graph/rg_internal.h"
#include "render/shaders/engine_shaders.h"

#include <stdio.h>
#include <string.h>

/* The vendored tables (third_party/smaa, MIT). Each header defines a static array: include them in
 * this TU only. */
#include <Textures/AreaTex.h>
#include <Textures/SearchTex.h>

/** Push constants of smaa.slang (SmaaPush). */
typedef struct smaa_push {
    u32 src, aux, dst, smp, area, search, width, height;
    f32 threshold;
    u32 max_steps, max_steps_diag;
    f32 corner_rounding;
} smaa_push;
DE_STATIC_ASSERT(sizeof(smaa_push) == 48, "SmaaPush ABI");

/* Staging layout: rows padded to the 256-byte copy pitch; the search table starts at a 512-byte
 * boundary after the area table. */
#define SMAA_AREA_PITCH 512u
#define SMAA_SEARCH_PITCH 256u
#define SMAA_AREA_BYTES ((u64)SMAA_AREA_PITCH * AREATEX_HEIGHT)
#define SMAA_SEARCH_BYTES ((u64)SMAA_SEARCH_PITCH * SEARCHTEX_HEIGHT)
DE_STATIC_ASSERT(AREATEX_PITCH <= SMAA_AREA_PITCH && SEARCHTEX_PITCH <= SMAA_SEARCH_PITCH,
                 "SMAA table rows fit the copy pitch");
DE_STATIC_ASSERT(SMAA_AREA_BYTES % 512u == 0, "search table offset is 512-aligned");
DE_STATIC_ASSERT(sizeof areaTexBytes == AREATEX_SIZE && sizeof searchTexBytes == SEARCHTEX_SIZE,
                 "SMAA table sizes");

/* The presets of the SMAA reference, indexed by de_smaa_quality (DENG-1303). Diagonal detection
 * off is zero diagonal steps; corner detection off is a rounding norm of 1. */
static const struct {
    f32 threshold;
    u32 max_steps, max_steps_diag;
    f32 corner_rounding;
} k_presets[] = {
    [DE_SMAA_HIGH] = {0.1f, 16, 8, 0.25f},
    [DE_SMAA_LOW] = {0.15f, 4, 0, 1.0f},
    [DE_SMAA_MEDIUM] = {0.1f, 8, 0, 1.0f},
    [DE_SMAA_ULTRA] = {0.05f, 32, 16, 0.25f},
};

static const char *const k_entries[DE__SMAA_PASS_COUNT] = {"cs_smaa_edges", "cs_smaa_weights",
                                                           "cs_smaa_blend"};
static const char *const k_pass_names[DE__SMAA_PASS_COUNT] = {
    "post.smaa.edges", "post.smaa.weights", "post.smaa.blend"};

static de_result upload_tables(de_gpu_device *dev, de__smaa_gpu *gpu) {
    const de_gpu_buffer staging =
        de_gpu_buffer_create(dev, &(de_gpu_buffer_desc){.size = SMAA_AREA_BYTES + SMAA_SEARCH_BYTES,
                                                        .usage = DE_USAGE_COPY_SRC,
                                                        .memory = DE_MEM_UPLOAD,
                                                        .name = "smaa tables staging"});
    const de_gpu_fence fence = de_gpu_fence_create(dev, 0);
    de_result r = DE_OK;
    u8 *map = NULL;
    if (!DE_HANDLE_VALID(staging) || !DE_HANDLE_VALID(fence) ||
        (map = (u8 *)de_gpu_buffer_map(dev, staging)) == NULL)
        r = DE_FAIL_WRAP(DE_ERR_INTERNAL, "SMAA: the lookup tables");
    de_gpu_cmd *cmd = NULL;
    if (r == DE_OK) {
        memset(map, 0, (size_t)(SMAA_AREA_BYTES + SMAA_SEARCH_BYTES));
        for (u32 y = 0; y < AREATEX_HEIGHT; ++y)
            memcpy(map + (size_t)y * SMAA_AREA_PITCH, areaTexBytes + (size_t)y * AREATEX_PITCH,
                   AREATEX_PITCH);
        for (u32 y = 0; y < SEARCHTEX_HEIGHT; ++y)
            memcpy(map + SMAA_AREA_BYTES + (size_t)y * SMAA_SEARCH_PITCH,
                   searchTexBytes + (size_t)y * SEARCHTEX_PITCH, SEARCHTEX_PITCH);
        cmd = de_gpu_cmd_begin(dev, DE_QUEUE_GRAPHICS, "smaa tables upload");
        if (cmd == NULL)
            r = DE_FAIL_WRAP(DE_ERR_INTERNAL, "SMAA: the lookup table upload");
    }
    if (r == DE_OK) {
        de_gpu_barrier b[2] = {
            {.texture = gpu->area, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST},
            {.texture = gpu->search, .before = DE_ACCESS_NONE, .after = DE_ACCESS_COPY_DST}};
        de_gpu_cmd_barriers(cmd, b, 2);
        de_gpu_cmd_copy_buffer_to_texture(cmd, gpu->area, 0, 0, staging, 0, SMAA_AREA_PITCH);
        de_gpu_cmd_copy_buffer_to_texture(cmd, gpu->search, 0, 0, staging, SMAA_AREA_BYTES,
                                          SMAA_SEARCH_PITCH);
        for (u32 i = 0; i < 2; ++i) {
            b[i].before = DE_ACCESS_COPY_DST;
            b[i].after = DE_ACCESS_SHADER_READ;
        }
        de_gpu_cmd_barriers(cmd, b, 2);
        r = de_gpu_queue_submit(
            dev, DE_QUEUE_GRAPHICS,
            &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1, .signal = fence, .signal_value = 1});
        if (r == DE_OK)
            r = de_gpu_fence_wait(dev, fence, 1, 30ull * 1000000000ull);
        if (r != DE_OK)
            r = DE_FAIL_WRAP(r, "SMAA: the lookup table upload");
    }
    if (DE_HANDLE_VALID(fence))
        de_gpu_fence_destroy(dev, fence);
    if (DE_HANDLE_VALID(staging))
        de_gpu_buffer_destroy(dev, staging); /* deferred until the GPU is done */
    return r;
}

de_result de__smaa_gpu_create(de_gpu_device *dev, const de_allocator *alloc, de__smaa_gpu *out,
                              char *why, size_t why_size) {
    memset(out, 0, sizeof *out);
    out->sampler = de_gpu_sampler_create(dev, &(de_gpu_sampler_desc){.min = DE_FILTER_LINEAR,
                                                                     .mag = DE_FILTER_LINEAR,
                                                                     .mip = DE_FILTER_NEAREST,
                                                                     .u = DE_ADDR_CLAMP,
                                                                     .v = DE_ADDR_CLAMP,
                                                                     .w = DE_ADDR_CLAMP});
    out->area = de_gpu_texture_create(
        dev, &(de_gpu_texture_desc){.format = DE_FMT_RG8_UNORM,
                                    .width = AREATEX_WIDTH,
                                    .height = AREATEX_HEIGHT,
                                    .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST,
                                    .name = "smaa area"});
    out->search = de_gpu_texture_create(
        dev, &(de_gpu_texture_desc){.format = DE_FMT_R8_UNORM,
                                    .width = SEARCHTEX_WIDTH,
                                    .height = SEARCHTEX_HEIGHT,
                                    .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST,
                                    .name = "smaa search"});
    if (!DE_HANDLE_VALID(out->sampler) || !DE_HANDLE_VALID(out->area) ||
        !DE_HANDLE_VALID(out->search)) {
        snprintf(why, why_size, "no sampler or lookup textures");
        de__smaa_gpu_destroy(dev, out);
        return DE_FAIL_WRAP(DE_ERR_INTERNAL, "SMAA");
    }
    de_result res = upload_tables(dev, out);
    if (res != DE_OK) {
        snprintf(why, why_size, "lookup table upload failed");
        de__smaa_gpu_destroy(dev, out);
        return res;
    }
    out->sampler_index = de_gpu_sampler_bindless(dev, out->sampler);
    out->area_index = de_gpu_texture_bindless(dev, out->area, 0, false);
    out->search_index = de_gpu_texture_bindless(dev, out->search, 0, false);

    de__engine_shader_code code;
    res = de__engine_shader_load(dev, alloc, "post_smaa", 0, k_entries, DE__SMAA_PASS_COUNT, &code,
                                 why, why_size);
    if (res != DE_OK) {
        de__smaa_gpu_destroy(dev, out);
        return res;
    }
    for (u32 i = 0; i < DE__SMAA_PASS_COUNT; ++i) {
        out->pipeline[i] = de_gpu_pipeline_create(
            dev, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE,
                                         .cs = code.entries[i].blob,
                                         .push_constant_bytes = sizeof(smaa_push),
                                         .threadgroup_size = {8, 8, 1},
                                         .name = k_pass_names[i]});
        if (!DE_HANDLE_VALID(out->pipeline[i])) {
            de__engine_shader_code_free(&code);
            snprintf(why, why_size, "no compute pipeline for %s", k_entries[i]);
            de__smaa_gpu_destroy(dev, out);
            return DE_FAIL_WRAP(DE_ERR_INTERNAL, "SMAA");
        }
    }
    de__engine_shader_code_free(&code);
    return DE_OK;
}

void de__smaa_gpu_destroy(de_gpu_device *dev, de__smaa_gpu *gpu) {
    for (u32 i = 0; i < DE__SMAA_PASS_COUNT; ++i)
        if (DE_HANDLE_VALID(gpu->pipeline[i]))
            de_gpu_pipeline_destroy(dev, gpu->pipeline[i]);
    if (DE_HANDLE_VALID(gpu->area))
        de_gpu_texture_destroy(dev, gpu->area);
    if (DE_HANDLE_VALID(gpu->search))
        de_gpu_texture_destroy(dev, gpu->search);
    if (DE_HANDLE_VALID(gpu->sampler))
        de_gpu_sampler_destroy(dev, gpu->sampler);
    memset(gpu, 0, sizeof *gpu);
}

void de__smaa_record(de_gpu_cmd *cmd, de_gpu_device *dev, const de__smaa_gpu *gpu,
                     de__smaa_pass pass, de_gpu_texture src, de_gpu_texture aux,
                     de_gpu_texture dst, u32 width, u32 height, de_smaa_quality quality) {
    const u32 q = (u32)quality <= (u32)DE_SMAA_ULTRA ? (u32)quality : (u32)DE_SMAA_HIGH;
    const smaa_push push = {
        .src = de_gpu_texture_bindless(dev, src, 0, false),
        .aux = pass == DE__SMAA_BLEND ? de_gpu_texture_bindless(dev, aux, 0, false) : 0,
        .dst = de_gpu_texture_bindless(dev, dst, 0, true),
        .smp = gpu->sampler_index,
        .area = gpu->area_index,
        .search = gpu->search_index,
        .width = width,
        .height = height,
        .threshold = k_presets[q].threshold,
        .max_steps = k_presets[q].max_steps,
        .max_steps_diag = k_presets[q].max_steps_diag,
        .corner_rounding = k_presets[q].corner_rounding};
    de_gpu_cmd_set_pipeline(cmd, gpu->pipeline[pass]);
    de_gpu_cmd_push_constants(cmd, &push, sizeof push);
    de_gpu_cmd_dispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
}

/* ---------- the renderer stage ---------- */

struct de__smaa {
    de_renderer *r;
    bool tried; /**< first use attempted: `ready` says whether it worked */
    bool ready;
    de__smaa_gpu gpu;
};

typedef struct smaa_pass {
    de__smaa *s;
    de__smaa_pass kind;
    de_rg_resource src, aux, dst;
    u32 width, height;
    de_smaa_quality quality;
} smaa_pass;

static bool ensure_ready(de__smaa *s) {
    if (s->tried)
        return s->ready;
    s->tried = true;
    de_renderer *r = s->r;
    char why[256] = "";
    if (de__smaa_gpu_create(r->dev, r->alloc, &s->gpu, why, sizeof why) != DE_OK) {
        de_error_clear();
        DE_WARN(r->log, "renderer: SMAA is off (%s)", why);
        return false;
    }
    s->ready = true;
    return true;
}

static void execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const smaa_pass *p = user;
    const de_gpu_texture aux = p->kind == DE__SMAA_BLEND ? de_rg_texture(pass, p->aux)
                                                         : (de_gpu_texture){0};
    de__smaa_record(cmd, p->s->r->dev, &p->s->gpu, p->kind, de_rg_texture(pass, p->src), aux,
                    de_rg_texture(pass, p->dst), p->width, p->height, p->quality);
}

static de_rg_resource add_pass(de_rg *g, de__smaa *s, de__smaa_pass kind, de_rg_resource src,
                               de_rg_resource aux, u32 w, u32 h, de_gpu_format fmt,
                               de_smaa_quality quality) {
    smaa_pass *p = de_arena_push(g->arena, sizeof *p, 16);
    if (p == NULL) {
        g->oom = true;
        return (de_rg_resource){0};
    }
    *p = (smaa_pass){.s = s, .kind = kind, .src = src, .aux = aux, .width = w, .height = h,
                        .quality = quality};
    u32 usage = DE_USAGE_STORAGE | DE_USAGE_SAMPLED;
    if (kind == DE__SMAA_BLEND)
        usage |= DE_USAGE_COPY_SRC;
    p->dst = de_rg_create_texture(g, &(de_gpu_texture_desc){.width = w,
                                                            .height = h,
                                                            .format = fmt,
                                                            .usage = usage,
                                                            .name = k_pass_names[kind]});
    if (!p->dst.id)
        return (de_rg_resource){0};
    de_rg_pass *pass = de_rg_add_pass(g, k_pass_names[kind], DE_QUEUE_GRAPHICS, execute, p);
    if (pass == NULL)
        return (de_rg_resource){0};
    de_rg_read(pass, src, DE_ACCESS_SHADER_READ);
    if (kind == DE__SMAA_BLEND)
        de_rg_read(pass, aux, DE_ACCESS_SHADER_READ);
    de_rg_write(pass, p->dst, DE_ACCESS_SHADER_WRITE);
    return p->dst;
}

/* The same gate as FXAA: only the tonemapped colour of a lit view, with no temporal upscaler, no
 * pixel art and no capture. */
static void stage(de__view_frame *vf, void *user) {
    de__smaa *s = user;
    if (vf->settings == NULL || vf->settings->aa != DE_AA_SMAA || vf->temporal_enabled ||
        vf->pixel_art != NULL || vf->probe_capture ||
        vf->display.mode != DE_VIEW_RENDER_LIT ||
        (vf->display.disabled_features & DE_VIEW_DISABLE_POST_EFFECTS) ||
        vf->color.id == vf->initial_color.id || vf->color_is_scene_linear || vf->width == 0 ||
        vf->height == 0)
        return;
    if (!ensure_ready(s))
        return;
    de_rg *g = vf->graph;
    const u32 w = vf->width, h = vf->height;
    const de_smaa_quality q = vf->settings->smaa_quality;
    const de_rg_resource none = {0};
    const de_rg_resource edges =
        add_pass(g, s, DE__SMAA_EDGES, vf->color, none, w, h, DE__SMAA_INTERMEDIATE_FORMAT, q);
    if (!edges.id)
        return;
    const de_rg_resource weights =
        add_pass(g, s, DE__SMAA_WEIGHTS, edges, none, w, h, DE__SMAA_INTERMEDIATE_FORMAT, q);
    if (!weights.id)
        return;
    const de_rg_resource out =
        add_pass(g, s, DE__SMAA_BLEND, vf->color, weights, w, h, DE_FMT_RGBA16_FLOAT, q);
    if (!out.id)
        return;
    vf->color = out;
    vf->color_format = DE_FMT_RGBA16_FLOAT;
}

de_result de__smaa_create(de_renderer *r, de__smaa **out) {
    *out = NULL;
    de__smaa *s = DE_NEW(r->alloc, de__smaa, DE_MEM_RENDER);
    if (s == NULL)
        return DE_FAIL_WRAP(DE_ERR_OUT_OF_MEMORY, "SMAA");
    *s = (de__smaa){.r = r};
    const de_result res =
        de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIEW_ORDER_SMAA, "post.smaa", stage, s);
    if (res != DE_OK) {
        DE_FREE(r->alloc, s, sizeof *s);
        return res;
    }
    *out = s;
    return DE_OK;
}

void de__smaa_destroy(de_renderer *r, de__smaa *s) {
    if (s == NULL)
        return;
    if (s->ready)
        de__smaa_gpu_destroy(r->dev, &s->gpu);
    DE_FREE(r->alloc, s, sizeof *s);
}
