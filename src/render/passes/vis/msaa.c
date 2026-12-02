/*
 * msaa.c: MSAA edge anti-aliasing of the visibility-buffer frame (DENG-1265). Declared in
 * vis_stages.h.
 *
 * Design (a per-pixel vis-ID resolve plus coverage). The vis buffer, its classification, the
 * material resolve and lighting stay at one sample per pixel, so a sample count of 1 changes
 * nothing. With de_renderer_desc.msaa_samples 2 or 4 (and the mesh raster path), two things run
 * per lit view:
 *
 *   vis.msaa.coverage   after classification: draws the frame's visible meshlets again (the vis
 *                       raster's own visible list and indirect arguments, opaque then
 *                       alpha-tested, phase 1 then phase 2) into multisampled targets: depth
 *                       (D32, reverse-Z), `self` (R8) and `neighbour` (RGBA8). Its pixel shaders
 *                       (vis_msaa.slang) compare each fragment's vis ID with the single-sample IDs
 *                       of its pixel and of the four neighbours. The colour targets are resolved
 *                       (averaged) at the end of the pass into vc->msaa_self / msaa_neighbour: the
 *                       fraction of each pixel's samples whose front surface is the pixel's own
 *                       triangle, and the fractions that show each neighbour's triangle.
 *   vis.msaa_resolve    a post stage before the temporal history (DE__VIS_MSAA_RESOLVE_ORDER):
 *                       blends each edge pixel's lit HDR colour with its neighbours' by those
 *                       fractions (msaa_resolve.slang). Interior pixels (self = 1) are copied.
 *
 * Pipelines: the coverage pipelines are made by de__vis_msaa_set_samples (renderer create, tests);
 * the resolve kernel at first use. Metal is verified; D3D12 and Vulkan compile, their runtime is
 * unverified.
 */
#include "render/passes/vis/vis_stages.h"

#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/renderer_internal.h"
#include "render/shaders/engine_shaders.h"
#include "render/views_internal.h"

#include <string.h>

/** Threads per mesh-shader group (vis_mesh.slang ms_vis, vis_alpha.slang ms_alpha). */
#define MS_GROUP 64u
/** The tri-cull flag of both rasters' params (RM_TRI_CULL, RA_TRI_CULL). */
#define MS_TRI_CULL 1u

/** vis_mesh.slang RasterMeshCovParams: RasterMeshParams (32 bytes), then the coverage fields. */
typedef struct mesh_cov_params {
    u32 scene, view_slot, visible, args, base, flags, split, split_count;
    u32 ids, pitch, size, pad;
} mesh_cov_params;
DE_STATIC_ASSERT(sizeof(mesh_cov_params) == 48, "RasterMeshCovParams is 48 bytes");

/** vis_alpha.slang AlphaCovParams: AlphaParams (32 bytes), then the coverage fields. */
typedef struct alpha_cov_params {
    u32 scene, view_slot, visible, args, tris, flags, sampler, reserved;
    u32 ids, pitch, size, pad;
} alpha_cov_params;
DE_STATIC_ASSERT(sizeof(alpha_cov_params) == 48, "AlphaCovParams is 48 bytes");

/** msaa_resolve.slang MsaaResolvePush. */
typedef struct resolve_push {
    u32 src, dst, self, nbr, ids, pitch, width, height;
} resolve_push;
DE_STATIC_ASSERT(sizeof(resolve_push) == 32, "MsaaResolvePush is 32 bytes");

typedef struct msaa_state {
    u32 samples;
    de_gpu_pipeline mesh;  /**< ms_vis + ps_vis_cov */
    de_gpu_pipeline alpha; /**< ms_alpha + ps_alpha_mesh_cov (invalid without the alpha raster) */
    u32 mesh_push, alpha_push;
    bool resolve_tried;
    de_gpu_pipeline resolve; /**< cs_msaa_resolve, made at first use */
} msaa_state;

static msaa_state *state_of(const de__vis_shared *s) {
    return s != NULL ? (msaa_state *)s->msaa : NULL;
}

static u32 push_of(const de__engine_shader_code *code, u32 own) {
    u32 b = own;
    for (u32 i = 0; i < code->count; ++i)
        if (code->entries[i].push_constant_bytes > b)
            b = code->entries[i].push_constant_bytes;
    return (b + 3u) & ~3u;
}

static void destroy_pipe(de__vis_shared *s, de_gpu_pipeline *p) {
    if (DE_HANDLE_VALID(*p))
        de_gpu_pipeline_destroy(s->dev, *p);
    *p = (de_gpu_pipeline){0};
}

void de__vis_msaa_shutdown(de__vis_shared *s) {
    msaa_state *st = state_of(s);
    if (st == NULL)
        return;
    destroy_pipe(s, &st->mesh);
    destroy_pipe(s, &st->alpha);
    destroy_pipe(s, &st->resolve);
    DE_FREE(s->alloc, st, sizeof *st);
    s->msaa = NULL;
    s->msaa_samples = 1;
}

static de_result make_cov_pipeline(de__vis_shared *s, const char *shader, const char *ms,
                                   const char *ps, u32 own_push, u32 samples, const char *name,
                                   de_gpu_pipeline *out, u32 *push) {
    const char *const entries[2] = {ms, ps};
    de__engine_shader_code code;
    de_result r = de__vis_shader_load(s, shader, entries, 2, &code);
    if (r != DE_OK)
        return r;
    *push = push_of(&code, own_push);
    de_gpu_pipeline_desc d = {.kind = DE_PIPE_MESH,
                              .ms = code.entries[0].blob,
                              .ps = code.entries[1].blob,
                              .color_formats = {DE_FMT_R8_UNORM, DE_FMT_RGBA8_UNORM},
                              .color_count = 2,
                              .depth_format = DE_FMT_D32_FLOAT,
                              .cull = DE_CULL_NONE,
                              .depth_test = true,
                              .depth_write = true,
                              .push_constant_bytes = *push,
                              .threadgroup_size = {MS_GROUP, 1u, 1u},
                              .sample_count = samples,
                              .name = name};
    *out = de_gpu_pipeline_create(s->dev, &d);
    de__engine_shader_code_free(&code);
    if (DE_HANDLE_VALID(*out))
        return DE_OK;
    const de_error *e = de_error_last();
    return DE_FAIL_WRAP(e != NULL && e->result != DE_OK ? e->result : DE_ERR_INTERNAL,
                        "vis: the pipeline %s", name);
}

de_result de__vis_msaa_set_samples(de__vis_shared *s, u32 samples) {
    if (s == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "vis msaa: no vis state");
    if (samples <= 1u) {
        de__vis_msaa_shutdown(s);
        s->msaa_samples = 1;
        return DE_OK;
    }
    if (samples != 2u && samples != 4u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "vis msaa: %u samples (1, 2 or 4)", samples);
    if (s->depth_only || !s->enabled)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "vis msaa: the vis frame is off or depth-only");
    const de_gpu_caps *caps = de_gpu_get_caps(s->dev);
    if (!caps->mesh_shaders || (caps->render_sample_counts & samples) == 0u)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "vis msaa: the device has no %u-sample mesh raster",
                       samples);
    if (s->msaa != NULL && state_of(s)->samples == samples)
        return DE_OK;
    de__vis_msaa_shutdown(s);
    msaa_state *st = DE_NEW(s->alloc, msaa_state, DE_MEM_RENDER);
    if (st == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "vis msaa: state");
    memset(st, 0, sizeof *st);
    st->samples = samples;
    s->msaa = st;
    de_result r = make_cov_pipeline(s, "vis_mesh", "ms_vis", "ps_vis_cov",
                                    (u32)sizeof(mesh_cov_params), samples, "vis msaa coverage",
                                    &st->mesh, &st->mesh_push);
    if (r == DE_OK && de__vis_raster_alpha_get_info(s).mesh)
        r = make_cov_pipeline(s, "vis_alpha", "ms_alpha", "ps_alpha_mesh_cov",
                              (u32)sizeof(alpha_cov_params), samples,
                              "vis msaa coverage alpha", &st->alpha, &st->alpha_push);
    if (r != DE_OK) {
        de__vis_msaa_shutdown(s);
        return r;
    }
    s->msaa_samples = samples;
    return DE_OK;
}

/* =================================================================================================
 * The coverage pass
 * ============================================================================================== */

typedef struct cov_pass {
    de_gpu_device *dev;
    const msaa_state *st;
    mesh_cov_params mpc;
    alpha_cov_params apc;
    de_rg_resource ms_self, ms_nbr, ms_depth, self, nbr, ids, scene_views, visible;
    de_rg_resource args[DE__VIS_PHASES], split[DE__VIS_PHASES], alpha_args[DE__VIS_PHASES];
    u32 dispatches;
    bool alpha;
} cov_pass;

static void cov_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const cov_pass *p = (const cov_pass *)user;
    const de_gpu_attachment colors[2] = {
        {.texture = de_rg_texture(pass, p->ms_self),
         .clear = true,
         .resolve = de_rg_texture(pass, p->self)},
        {.texture = de_rg_texture(pass, p->ms_nbr),
         .clear = true,
         .resolve = de_rg_texture(pass, p->nbr)}};
    const de_gpu_attachment depth = {
        .texture = de_rg_texture(pass, p->ms_depth), .clear = true, .clear_depth = 0.0f};
    const u32 ids = de_gpu_buffer_bindless(p->dev, de_rg_buffer(pass, p->ids));
    const u32 visible = de_gpu_buffer_bindless(p->dev, de_rg_buffer(pass, p->visible));
    de_gpu_cmd_begin_render(cmd, colors, 2, &depth);

    mesh_cov_params mpc = p->mpc;
    mpc.ids = ids;
    mpc.visible = visible;
    de_gpu_cmd_set_pipeline(cmd, p->st->mesh);
    for (u32 pi = 0; pi < DE__VIS_PHASES; ++pi) {
        if (!DE_HANDLE_VALID(p->args[pi]))
            continue;
        const de_gpu_buffer args = de_rg_buffer(pass, p->args[pi]);
        mpc.args = de_gpu_buffer_bindless(p->dev, args);
        if (p->dispatches <= 1u || !DE_HANDLE_VALID(p->split[pi])) {
            mpc.base = 0;
            de_gpu_cmd_push_constants(cmd, &mpc, p->st->mesh_push);
            de_gpu_cmd_dispatch_mesh_indirect(cmd, args, DE__VIS_RASTER_ARGS_MESH,
                                              (de_gpu_buffer){0}, 0, 1);
        } else {
            const de_gpu_buffer split = de_rg_buffer(pass, p->split[pi]);
            for (u32 k = 0; k < p->dispatches; ++k) {
                mpc.base = k * DE__VIS_MESH_GROUPS_MAX;
                de_gpu_cmd_push_constants(cmd, &mpc, p->st->mesh_push);
                de_gpu_cmd_dispatch_mesh_indirect(cmd, split, (u64)k * 12u, (de_gpu_buffer){0}, 0,
                                                  1);
            }
        }
    }

    if (p->alpha) {
        alpha_cov_params apc = p->apc;
        apc.ids = ids;
        apc.visible = visible;
        apc.scene = de_gpu_buffer_bindless(p->dev, de_rg_buffer(pass, p->scene_views));
        de_gpu_cmd_set_pipeline(cmd, p->st->alpha);
        for (u32 pi = 0; pi < DE__VIS_PHASES; ++pi) {
            if (!DE_HANDLE_VALID(p->alpha_args[pi]))
                continue;
            const de_gpu_buffer args = de_rg_buffer(pass, p->alpha_args[pi]);
            apc.args = de_gpu_buffer_bindless(p->dev, args);
            de_gpu_cmd_push_constants(cmd, &apc, p->st->alpha_push);
            de_gpu_cmd_dispatch_mesh_indirect(cmd, args, DE__VIS_RASTER_ARGS_MESH,
                                              (de_gpu_buffer){0}, 0, 1);
        }
    }
    de_gpu_cmd_end_render(cmd);
}

static de_rg_resource cov_texture(de_rg *g, const de__vis_context *vc, de_gpu_format fmt,
                                  u32 samples, u32 usage, const char *name) {
    return de_rg_create_texture(g, &(de_gpu_texture_desc){.width = vc->width,
                                                          .height = vc->height,
                                                          .format = fmt,
                                                          .sample_count = samples,
                                                          .usage = usage,
                                                          .name = name});
}

void de__vis_msaa(de_rg *g, de__vis_context *vc) {
    vc->msaa_self = vc->msaa_neighbour = (de_rg_resource){0};
    vc->msaa_samples = 0;
    const msaa_state *st = state_of(vc->shared);
    if (st == NULL || vc->shared->msaa_samples <= 1u || !DE_HANDLE_VALID(st->mesh) ||
        vc->depth_only || vc->raster_path != (u32)DE__VIS_RASTER_MESH || !vc->raster_recorded ||
        !DE_HANDLE_VALID(vc->vis_ids_buffer) || !DE_HANDLE_VALID(vc->visible_meshlets) ||
        !DE_HANDLE_VALID(vc->scene_instances) || !DE_HANDLE_VALID(vc->scene_meshes) ||
        vc->scene_views_bindless == 0 || vc->width == 0 || vc->height == 0 ||
        vc->width > 0xFFFFu || vc->height > 0xFFFFu || vc->raster_rect[2] != 0)
        return;
    cov_pass *p = (cov_pass *)de_arena_push_zero(vc->arena, sizeof *p, 16);
    if (p == NULL) {
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "vis msaa: the frame arena is full");
        return;
    }
    const u32 n = st->samples;
    p->dev = vc->shared->dev;
    p->st = st;
    p->dispatches = de__vis_mesh_dispatch_count(vc->visible_capacity);
    p->ids = vc->vis_ids_buffer;
    p->visible = vc->visible_meshlets;
    const u32 size = vc->width | (vc->height << 16);
    /* The rasters' own tri-cull setting: the same triangles as the vis buffer. */
    const de_cvar tc = de_cvar_find("r.raster_tri_cull");
    const u32 flags = !DE_HANDLE_VALID(tc) || de_cvar_bool(tc) ? MS_TRI_CULL : 0u;
    p->mpc = (mesh_cov_params){.scene = vc->scene_views_bindless,
                               .view_slot = vc->scene_view_slot,
                               .flags = flags,
                               .split_count = p->dispatches,
                               .pitch = vc->vis_ids_pitch,
                               .size = size};
    p->apc = (alpha_cov_params){.view_slot = vc->scene_view_slot,
                                .flags = flags,
                                .sampler = de__vis_raster_alpha_get_info(vc->shared).sampler,
                                .pitch = vc->vis_ids_pitch,
                                .size = size};
    bool any = false;
    for (u32 pi = 0; pi < DE__VIS_PHASES; ++pi) {
        if (DE_HANDLE_VALID(vc->raster_args[pi])) {
            p->args[pi] = vc->raster_args[pi];
            p->split[pi] = vc->raster_split_args[pi];
            any = true;
        }
        if (vc->alpha_recorded && DE_HANDLE_VALID(st->alpha) &&
            DE_HANDLE_VALID(vc->raster_args_alpha[pi]) && DE_HANDLE_VALID(vc->scene_views)) {
            p->alpha_args[pi] = vc->raster_args_alpha[pi];
            p->alpha = true;
        }
    }
    if (!any)
        return;
    p->scene_views = vc->scene_views;
    p->ms_self = cov_texture(g, vc, DE_FMT_R8_UNORM, n, DE_USAGE_RENDER_TARGET, "vis.msaa_self_ms");
    p->ms_nbr =
        cov_texture(g, vc, DE_FMT_RGBA8_UNORM, n, DE_USAGE_RENDER_TARGET, "vis.msaa_neighbour_ms");
    p->ms_depth = cov_texture(g, vc, DE_FMT_D32_FLOAT, n, DE_USAGE_DEPTH, "vis.msaa_depth_ms");
    const u32 res_usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED | DE_USAGE_COPY_SRC;
    p->self = cov_texture(g, vc, DE_FMT_R8_UNORM, 1, res_usage, "vis.msaa_self");
    p->nbr = cov_texture(g, vc, DE_FMT_RGBA8_UNORM, 1, res_usage, "vis.msaa_neighbour");
    if (!DE_HANDLE_VALID(p->ms_self) || !DE_HANDLE_VALID(p->ms_nbr) ||
        !DE_HANDLE_VALID(p->ms_depth) || !DE_HANDLE_VALID(p->self) || !DE_HANDLE_VALID(p->nbr))
        return; /* error set; finalize reports it */

    de_rg_pass *rp = de_rg_add_pass(g, "vis.msaa.coverage", DE_QUEUE_GRAPHICS, cov_execute, p);
    if (rp == NULL)
        return;
    if (DE_HANDLE_VALID(vc->scene_views))
        de_rg_read(rp, vc->scene_views, DE_ACCESS_SHADER_READ);
    de_rg_read(rp, vc->scene_instances, DE_ACCESS_SHADER_READ);
    de_rg_read(rp, vc->scene_meshes, DE_ACCESS_SHADER_READ);
    if (DE_HANDLE_VALID(vc->scene_materials))
        de_rg_read(rp, vc->scene_materials, DE_ACCESS_SHADER_READ);
    de_rg_read(rp, vc->visible_meshlets, DE_ACCESS_SHADER_READ);
    de_rg_read(rp, vc->vis_ids_buffer, DE_ACCESS_SHADER_READ);
    for (u32 pi = 0; pi < DE__VIS_PHASES; ++pi) {
        if (DE_HANDLE_VALID(p->args[pi]))
            de_rg_read(rp, p->args[pi], DE_ACCESS_INDIRECT | DE_ACCESS_SHADER_READ);
        if (DE_HANDLE_VALID(p->args[pi]) && p->dispatches > 1u && DE_HANDLE_VALID(p->split[pi]))
            de_rg_read(rp, p->split[pi], DE_ACCESS_INDIRECT);
        if (DE_HANDLE_VALID(p->alpha_args[pi]))
            de_rg_read(rp, p->alpha_args[pi], DE_ACCESS_INDIRECT | DE_ACCESS_SHADER_READ);
    }
    de_rg_write(rp, p->ms_self, DE_ACCESS_RENDER_TARGET);
    de_rg_write(rp, p->ms_nbr, DE_ACCESS_RENDER_TARGET);
    /* Cleared on load by this pass; the depth-write state also serves the depth test. */
    de_rg_write(rp, p->ms_depth, DE_ACCESS_DEPTH_WRITE);
    de_rg_write(rp, p->self, DE_ACCESS_RENDER_TARGET);
    de_rg_write(rp, p->nbr, DE_ACCESS_RENDER_TARGET);
    vc->msaa_self = p->self;
    vc->msaa_neighbour = p->nbr;
    vc->msaa_samples = n;
}

/* =================================================================================================
 * The resolve (post stage)
 * ============================================================================================== */

typedef struct resolve_pass {
    de_gpu_device *dev;
    de_gpu_pipeline pipeline;
    de_rg_resource src, dst, self, nbr, ids;
    u32 pitch, width, height;
} resolve_pass;

static bool resolve_ready(de__vis_shared *s, msaa_state *st) {
    if (st->resolve_tried)
        return DE_HANDLE_VALID(st->resolve);
    st->resolve_tried = true;
    char why[256] = "";
    de__engine_shader_code code;
    const char *entry = "cs_msaa_resolve";
    if (de__engine_shader_load(s->dev, s->alloc, "vis_msaa_resolve", 0, &entry, 1, &code, why,
                               sizeof why) != DE_OK) {
        de_error_clear();
        DE_WARN(s->log, "vis: the MSAA resolve is off (%s)", why);
        return false;
    }
    st->resolve = de_gpu_pipeline_create(
        s->dev, &(de_gpu_pipeline_desc){.kind = DE_PIPE_COMPUTE,
                                        .cs = code.entries[0].blob,
                                        .push_constant_bytes = push_of(&code, sizeof(resolve_push)),
                                        .threadgroup_size = {8, 8, 1},
                                        .name = "vis.msaa_resolve"});
    de__engine_shader_code_free(&code);
    if (!DE_HANDLE_VALID(st->resolve)) {
        de_error_clear();
        DE_WARN(s->log, "vis: the MSAA resolve is off (no compute pipeline)");
        return false;
    }
    return true;
}

static void resolve_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const resolve_pass *p = (const resolve_pass *)user;
    const resolve_push push = {
        .src = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->src), 0, false),
        .dst = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->dst), 0, true),
        .self = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->self), 0, false),
        .nbr = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->nbr), 0, false),
        .ids = de_gpu_buffer_bindless(p->dev, de_rg_buffer(pass, p->ids)),
        .pitch = p->pitch,
        .width = p->width,
        .height = p->height};
    de_gpu_cmd_set_pipeline(cmd, p->pipeline);
    de_gpu_cmd_push_constants(cmd, &push, sizeof push);
    de_gpu_cmd_dispatch(cmd, (p->width + 7u) / 8u, (p->height + 7u) / 8u, 1);
}

/* Runs on the lit, scene-linear colour of a lit view at the vis buffer's size, before the temporal
 * history and the tonemapper. Debug views and probe captures stay exact; pixel art stays sharp. */
static void resolve_stage(de__view_frame *vf, void *user) {
    de__vis_shared *s = user;
    msaa_state *st = state_of(s);
    if (st == NULL || s->msaa_samples <= 1u || vf->settings == NULL || vf->pixel_art != NULL ||
        vf->probe_capture || vf->display.mode != DE_VIEW_RENDER_LIT ||
        (vf->color.id != vf->initial_color.id && !vf->color_is_scene_linear))
        return;
    const de__vis_context *vc = de__vis_frame_context(s, vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !DE_HANDLE_VALID(vc->msaa_self) || !DE_HANDLE_VALID(vc->msaa_neighbour) ||
        !DE_HANDLE_VALID(vc->vis_ids_buffer) || vf->width != vc->width ||
        vf->height != vc->height)
        return;
    de_rg_resource src = vf->color;
    if (!vf->color_is_scene_linear) {
        const de__lighting_context *lc = de__lighting_frame_context(
            de__views_lighting(vf->renderer), vf->view, vf->graph, vf->frame_index);
        if (lc == NULL || !lc->lit || !lc->target.id)
            return;
        src = lc->target;
    }
    if (!resolve_ready(s, st))
        return;
    de_rg *g = vf->graph;
    resolve_pass *p = de_arena_push(g->arena, sizeof *p, 16);
    if (p == NULL) {
        g->oom = true;
        return;
    }
    *p = (resolve_pass){.dev = s->dev,
                        .pipeline = st->resolve,
                        .src = src,
                        .self = vc->msaa_self,
                        .nbr = vc->msaa_neighbour,
                        .ids = vc->vis_ids_buffer,
                        .pitch = vc->vis_ids_pitch,
                        .width = vc->width,
                        .height = vc->height};
    p->dst = de_rg_create_texture(
        g, &(de_gpu_texture_desc){.width = vc->width,
                                  .height = vc->height,
                                  .format = DE_FMT_RGBA16_FLOAT,
                                  .usage = DE_USAGE_STORAGE | DE_USAGE_SAMPLED | DE_USAGE_COPY_SRC,
                                  .name = "vis.msaa_resolve"});
    if (!p->dst.id)
        return;
    de_rg_pass *pass = de_rg_add_pass(g, "vis.msaa_resolve", DE_QUEUE_GRAPHICS, resolve_execute, p);
    if (pass == NULL)
        return;
    de_rg_read(pass, p->src, DE_ACCESS_SHADER_READ);
    de_rg_read(pass, p->self, DE_ACCESS_SHADER_READ);
    de_rg_read(pass, p->nbr, DE_ACCESS_SHADER_READ);
    de_rg_read(pass, p->ids, DE_ACCESS_SHADER_READ);
    de_rg_write(pass, p->dst, DE_ACCESS_SHADER_WRITE);
    vf->color = p->dst;
    vf->color_format = DE_FMT_RGBA16_FLOAT;
    vf->color_is_scene_linear = true;
}

de_result de__vis_msaa_register(de_renderer *r, de__vis_shared *s) {
    return de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIS_MSAA_RESOLVE_ORDER,
                                   "vis.msaa_resolve", resolve_stage, s);
}
