/*
 * forward_transparent.c: the forward transparent pass (SPEC §12.5 step 6; DENG-305). forward.h
 * describes the module; shaders/forward/forward_transparent.slang (engine shader
 * `forward_transparent`) has the vertex and pixel shaders.
 *
 * Per view and frame, in DE__VIEW_SLOT_TRANSPARENT, after lighting (the context
 * de__lighting_build published for the view) and before output.basic reads the lighting target:
 *
 * transparent_sort.c gathers and sorts the visible list back to front.
 * forward.scene_color snapshots current opaque HDR and depth to transient packed buffers;
 * forward.scene_color.mipN builds Gaussian colour levels. r.refraction=0 copies mip0 alone.
 * forward.transparent draws each instance and side in list order (double-sided back faces
 * first), blending into the HDR target while testing reverse-Z depth without writing it.
 *
 * No pass at all when nothing transparent is in view (the list is empty, or no material in the
 * scene is forward). The three material pipelines (full, base and DENG-1179's multiply class) are
 * made at create (pre-warmed): a transparent object appearing never creates one. The pass reads the cluster lists, the LTC tables, the environment
 * strip and the lighting constants of the view's lighting context (lighting.h), as the deferred
 * pass does.
 *
 * Limits: picking reads the vis buffer only, so transparent surfaces cannot be picked; the
 * opaque AO/SSR/SSGI are cleared for transparent receivers; CSM and IBL use the surface's own
 * position. Sorting is per instance (intersecting or self-overlapping transparent meshes can
 * composite out of order). Screen-space refraction uses a bounded volume exit proxy, at most
 * eight opaque-depth steps, and direction-correct raw probe/sky fallback beyond the viewport.
 */
#include "render/passes/forward/forward.h"
#include "render/passes/forward/forward_participants.h"
#include "render/passes/forward/scene_color_pyramid.h"
#include "render/rt/rt_refraction.h"

#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/renderer_internal.h"
#include "render/world/render_world.h"

#include <stdio.h>
#include <string.h>

struct de__forward {
    de__vis_shared *vis;
    de__lighting *lighting;
    de__scene_color_pyramid *pyramid;
    de_gpu_device *dev;
    const de_allocator *alloc;
    bool enabled;
    de_cvar cv_refraction;
    char why[256];
    de_gpu_pipeline pipeline; /**< vs_forward + ps_forward */
    de_gpu_pipeline capture;
    de_gpu_pipeline base_pipeline;
    de_gpu_pipeline multiply_pipeline; /**< DENG-1179: vs_forward + ps_forward_multiply */
    u32 push_bytes;
    de_gpu_sampler sampler; /**< the material sampler (as the resolve's) */
    u32 sampler_bindless;
    f32 sampler_aniso; /**< the max_aniso `sampler` has (DENG-1114) */
    de_gpu_buffer indices;
    de_gpu_buffer indirect[DE__VIEW_MAX][DE__VIS_FRAME_RING];
    u32 indirect_capacity[DE__VIEW_MAX][DE__VIS_FRAME_RING];
};

typedef struct fw_pass {
    de__forward *fw;
    de__fwd_params pc;
    de_rg_resource target, depth, scene_color, scene_depth, views;
    de_rg_resource lights, dir_lights, grid, list, counters, ltc1, ltc2;
    de_rg_resource aerial; /* DENG-840: the sky's aerial-perspective atlas (invalid: none) */
    const de__forward_draw *draws;
    de_rg_resource indirect, indices;
    u32 draw_count, first_draw;
    de__rt_refraction_frame *rt;
} fw_pass;

/* =================================================================================================
 * Create / destroy
 * ============================================================================================== */

static u32 push_of(u32 reflected, u32 own) {
    const u32 b = reflected > own ? reflected : own;
    return (b + 3u) & ~3u;
}

/* The RT refraction capture pipeline (the forward vertex shader, the capture pixel shader). */
static de_gpu_pipeline make_capture(de__forward *fw, const de__engine_shader_code *code) {
    return de_gpu_pipeline_create(fw->dev, &(de_gpu_pipeline_desc){.kind = DE_PIPE_GRAPHICS,
                                                                  .vs = code->entries[0].blob,
                                                                  .ps = code->entries[2].blob,
                                                                  .color_formats = {DE_FMT_RGBA16_FLOAT},
                                                                  .color_count = 1,
                                                                  .blend = {DE_BLEND_PREMUL},
                                                                  .depth_format = DE_FMT_D32_FLOAT,
                                                                  .cull = DE_CULL_NONE,
                                                                  .depth_test = true,
                                                                  .depth_write = false,
                                                                  .push_constant_bytes = fw->push_bytes,
                                                                  .name = "RT refraction surface capture"});
}

de_result de__forward_pipelines(de__forward *fw) {
    de__vis_shared *vis = fw != NULL ? fw->vis : NULL;
    if (vis == NULL || !vis->enabled || vis->stages_pending || vis->renderer == NULL ||
        !vis->renderer->caps.ray_query || DE_HANDLE_VALID(fw->capture) ||
        !DE_HANDLE_VALID(fw->pipeline))
        return DE_OK;
    static const char *const k_entries[5] = {"vs_forward", "ps_forward", "ps_capture_refraction",
                                             "ps_forward_base", "ps_forward_multiply"};
    de__engine_shader_code code;
    de_result r = de__vis_shader_load(vis, "forward_transparent", k_entries, 5, &code);
    if (r != DE_OK)
        return r;
    fw->capture = make_capture(fw, &code);
    de__engine_shader_code_free(&code);
    return DE_HANDLE_VALID(fw->capture) ? DE_OK
                                        : DE_FAIL(DE_ERR_INTERNAL, "forward: RT capture pipeline");
}

de_result de__forward_create_ex(de__vis_shared *vis, de__lighting *lighting, de__forward **out) {
    *out = NULL;
    if (vis == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__forward_create_ex: no vis frame");
    de__forward *fw = DE_NEW(vis->alloc, de__forward, DE_MEM_RENDER);
    if (fw == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__forward_create_ex: no memory");
    memset(fw, 0, sizeof *fw);
    fw->vis = vis;
    fw->lighting = lighting;
    fw->dev = vis->dev;
    fw->alloc = vis->alloc;
    fw->cv_refraction = de_cvar_register(&(de_cvar_desc){
        .name = "r.refraction",
        .help =
            "Current-frame screen-space refraction; off preserves legacy same-pixel transmission",
        .type = DE_CVAR_BOOL,
        .flags = DE_CVAR_SAVED,
        .default_number = 1});
    if (!vis->enabled || !de__lighting_enabled(lighting)) {
        snprintf(fw->why, sizeof fw->why, "%s",
                 !vis->enabled ? "the vis frame is off" : "lighting is off");
        *out = fw;
        return DE_OK;
    }
    de_result r = de__material_sampler_sync(fw->dev, de__render_material_aniso(vis->renderer),
                                            &fw->sampler, &fw->sampler_bindless,
                                            &fw->sampler_aniso)
                      ? DE_OK
                      : DE_FAIL_WRAP(DE_ERR_INTERNAL, "forward: the material sampler");
    if (r == DE_OK) {
        static const char *const k_entries[5] = {"vs_forward", "ps_forward",
                                                 "ps_capture_refraction", "ps_forward_base",
                                                 "ps_forward_multiply"};
        de__engine_shader_code code;
        r = de__vis_shader_load(vis, "forward_transparent", k_entries, 5, &code);
        if (r == DE_OK) {
            u32 reflected = code.entries[0].push_constant_bytes;
            for (u32 i = 1; i < 5; ++i)
                if (code.entries[i].push_constant_bytes > reflected)
                    reflected = code.entries[i].push_constant_bytes;
            fw->push_bytes = push_of(reflected, (u32)sizeof(de__fwd_params));
            de_gpu_pipeline_desc pipeline = {.kind = DE_PIPE_GRAPHICS,
                                             .vs = code.entries[0].blob,
                                             .ps = code.entries[1].blob,
                                             .color_formats = {DE_FMT_RGBA16_FLOAT},
                                             .color_count = 1,
                                             .blend = {DE_BLEND_PREMUL},
                                             .depth_format = DE_FMT_D32_FLOAT,
                                             .cull = DE_CULL_NONE,
                                             .depth_test = true,
                                             .depth_write = false,
                                             .push_constant_bytes = fw->push_bytes,
                                             .name = "forward transparent"};
            fw->pipeline = de_gpu_pipeline_create(fw->dev, &pipeline);
            pipeline.ps = code.entries[3].blob;
            pipeline.name = "forward transparent base";
            fw->base_pipeline = de_gpu_pipeline_create(fw->dev, &pipeline);
            /* DENG-1179: the multiply class: dst x (base colour at its coverage). */
            pipeline.ps = code.entries[4].blob;
            pipeline.blend[0] = DE_BLEND_MULTIPLY;
            pipeline.name = "forward transparent multiply";
            fw->multiply_pipeline = de_gpu_pipeline_create(fw->dev, &pipeline);
            /* DENG-1322: the RT refraction capture waits for de__forward_pipelines when the vis
             * frame defers its pipelines (a forward renderer: RT is off there). */
            if (vis->renderer && vis->renderer->caps.ray_query && !vis->stages_pending)
                fw->capture = make_capture(fw, &code);
            de__engine_shader_code_free(&code);
            if (r == DE_OK && vis->renderer && vis->renderer->caps.ray_query &&
                !vis->stages_pending && !fw->capture.id)
                r = DE_FAIL(DE_ERR_INTERNAL, "forward: RT capture pipeline");
            if (!DE_HANDLE_VALID(fw->pipeline) || !DE_HANDLE_VALID(fw->base_pipeline) ||
                !DE_HANDLE_VALID(fw->multiply_pipeline)) {
                const de_error *e = de_error_last();
                r = DE_FAIL_WRAP(e != NULL && e->result != DE_OK ? e->result : DE_ERR_INTERNAL,
                                 "forward: the pipeline");
            }
        }
    }
    if (r == DE_OK)
        r = de__scene_color_create(vis, &fw->pyramid);
    if (r == DE_OK) {
        fw->enabled = true;
    } else if (r == DE_ERR_UNSUPPORTED) {
        const de_error *e = de_error_last();
        snprintf(fw->why, sizeof fw->why, "%.200s", e != NULL ? e->message : "no engine shaders");
        DE_WARN(vis->log, "forward: the transparent pass is off: %s", fw->why);
        de_error_clear();
    } else {
        de__forward_destroy(fw);
        return r;
    }
    *out = fw;
    return DE_OK;
}

void de__forward_destroy(de__forward *fw) {
    if (fw == NULL)
        return;
    de__scene_color_destroy(fw->pyramid);
    de_gpu_buffer_destroy(fw->dev, fw->indices);
    for (u32 v = 0; v < DE__VIEW_MAX; ++v)
        for (u32 f = 0; f < DE__VIS_FRAME_RING; ++f)
            de_gpu_buffer_destroy(fw->dev, fw->indirect[v][f]);
    de_gpu_pipeline_destroy(fw->dev, fw->capture);
    de_gpu_pipeline_destroy(fw->dev, fw->base_pipeline);
    de_gpu_pipeline_destroy(fw->dev, fw->multiply_pipeline);
    if (DE_HANDLE_VALID(fw->pipeline))
        de_gpu_pipeline_destroy(fw->dev, fw->pipeline);
    if (DE_HANDLE_VALID(fw->sampler))
        de_gpu_sampler_destroy(fw->dev, fw->sampler);
    DE_FREE(fw->alloc, fw, sizeof *fw);
}

bool de__forward_enabled(const de__forward *fw) {
    return fw != NULL && fw->enabled;
}

u32 de__forward_pipeline_count(const de__forward *fw) {
    return de__forward_enabled(fw) ? 3u : 0u;
}

/* =================================================================================================
 * The passes
 * ============================================================================================== */

static u32 buf_index(const fw_pass *p, const de_rg_pass *pass, de_rg_resource r) {
    return DE_HANDLE_VALID(r) ? de_gpu_buffer_bindless(p->fw->dev, de_rg_buffer(pass, r)) : 0u;
}

static void legacy_copy_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const fw_pass *p = user;
    de_gpu_cmd_copy_texture_to_buffer(cmd, de_rg_buffer(pass, p->scene_color), 0,
                                      p->pc.scene_color_pitch, de_rg_texture(pass, p->target), 0,
                                      0);
}

/* The bits of a float: ForwardParams.time_bits is read with asfloat in the shader. */
static u32 fwd_float_bits(f32 f) {
    u32 u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static void draw_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const fw_pass *p = (const fw_pass *)user;
    de__fwd_params pc = p->pc;
    pc.scene = buf_index(p, pass, p->views);
    pc.scene_color = buf_index(p, pass, p->scene_color);
    pc.scene_depth = buf_index(p, pass, p->scene_depth);
    pc.lights = buf_index(p, pass, p->lights);
    pc.dir_lights = buf_index(p, pass, p->dir_lights);
    pc.grid = buf_index(p, pass, p->grid);
    pc.list = buf_index(p, pass, p->list);
    pc.counters = buf_index(p, pass, p->counters);
    pc.ltc1 = DE_HANDLE_VALID(p->ltc1)
                  ? de_gpu_texture_bindless(p->fw->dev, de_rg_texture(pass, p->ltc1), 0, false)
                  : 0u;
    pc.ltc2 = DE_HANDLE_VALID(p->ltc2)
                  ? de_gpu_texture_bindless(p->fw->dev, de_rg_texture(pass, p->ltc2), 0, false)
                  : 0u;
    pc.aerial = DE_HANDLE_VALID(p->aerial)
                    ? de_gpu_texture_bindless(p->fw->dev, de_rg_texture(pass, p->aerial), 0, false)
                    : DE_GPU_BINDLESS_INVALID;
    const de_gpu_attachment color = {.texture = de_rg_texture(pass, p->target), .store = true};
    const de_gpu_attachment depth = {.texture = de_rg_texture(pass, p->depth), .store = true};
    if (!p->rt) {
        de_gpu_cmd_begin_render(cmd, &color, 1, &depth);
    }
    de_gpu_cmd_set_index_buffer(cmd, de_rg_buffer(pass, p->indices), 0, false);
    u8 push[128];
    memset(push, 0, sizeof push);
    for (u32 i = 0; i < p->draw_count; ++i) {
        const de__forward_draw *d = &p->draws[i];
        pc.instance = d->instance;
        pc.meshlet_first = d->meshlet_first;
        pc.side = de__fwd_side_key(d->side | (d->multiply ? DE__FWD_SIDE_MULTIPLY : 0u),
                                   d->depth_key);
        const de_gpu_pipeline pipeline = d->multiply        ? p->fw->multiply_pipeline
                                         : d->base_standard ? p->fw->base_pipeline
                                                            : p->fw->pipeline;
        /* DENG-1179: a multiply draw refracts nothing, so it captures and traces nothing. */
        if (p->rt && d->multiply) {
            de_gpu_cmd_begin_render(cmd, &color, 1, &depth);
        } else if (p->rt) {
            de__rt_refraction_clear(cmd, p->rt, &pc);
            de_gpu_cmd_begin_render(cmd, &color, 1, &depth);
            de_gpu_cmd_set_pipeline(cmd, p->fw->capture);
            memcpy(push, &pc, sizeof pc);
            de_gpu_cmd_push_constants(cmd, push, p->fw->push_bytes);
            de_gpu_cmd_draw_indexed_indirect(cmd, de_rg_buffer(pass, p->indirect),
                                             (u64)(p->first_draw + i) * 20u, (de_gpu_buffer){0}, 0,
                                             1);
            de_gpu_cmd_end_render(cmd);
            de__rt_refraction_trace(cmd, p->rt, &pc);
            de_gpu_cmd_begin_render(cmd, &color, 1, &depth);
        }
        de_gpu_cmd_set_pipeline(cmd, pipeline);
        memcpy(push, &pc, sizeof pc);
        de_gpu_cmd_push_constants(cmd, push, p->fw->push_bytes);
        de_gpu_cmd_draw_indexed_indirect(cmd, de_rg_buffer(pass, p->indirect),
                                         (u64)(p->first_draw + i) * 20u, (de_gpu_buffer){0}, 0, 1);
        if (p->rt)
            de_gpu_cmd_end_render(cmd);
    }
    if (!p->rt)
        de_gpu_cmd_end_render(cmd);
}

static de_result add_mesh_run(de_rg *g, de__vis_context *vc, de__lighting_context *lc,
                              fw_pass *pd) {
    de_rg_pass *p = de_rg_add_pass(g, "forward.transparent", DE_QUEUE_GRAPHICS, draw_execute, pd);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: draw pass");
    de__rt_refraction_declare(pd->rt, p);
    de_rg_read(p, pd->indirect, DE_ACCESS_INDIRECT);
    de_rg_read(p, pd->indices, DE_ACCESS_SHADER_READ);
    de_rg_read(p, lc->target, DE_ACCESS_RENDER_TARGET);
    de_rg_write(p, lc->target, DE_ACCESS_RENDER_TARGET);
    /* The pipeline writes no depth, but the attachment is bound in its write layout. */
    de_rg_read(p, vc->depth, DE_ACCESS_DEPTH_READ);
    de_rg_write(p, vc->depth, DE_ACCESS_DEPTH_READ | DE_ACCESS_DEPTH_WRITE);
    de_rg_read(p, vc->scene_views, DE_ACCESS_SHADER_READ);
    const de_rg_resource tables[3] = {vc->scene_instances, vc->scene_meshes, vc->scene_materials};
    for (u32 i = 0; i < 3; ++i)
        if (DE_HANDLE_VALID(tables[i]))
            de_rg_read(p, tables[i], DE_ACCESS_SHADER_READ);
    de__forward_declare_lighting(p, lc);
    if (DE_HANDLE_VALID(pd->aerial))
        de_rg_read(p, pd->aerial, DE_ACCESS_SHADER_READ);
    if (DE_HANDLE_VALID(lc->fog))
        de_rg_read(p, lc->fog, DE_ACCESS_SHADER_READ);
    if (DE_HANDLE_VALID(pd->scene_color)) {
        de_rg_read(p, pd->scene_color, DE_ACCESS_SHADER_READ);
        if (pd->scene_depth.id)
            de_rg_read(p, pd->scene_depth, DE_ACCESS_SHADER_READ);
    }

    return DE_OK;
}

de_result de__forward_build(de__forward *fw, de_rg *g, de__vis_context *vc,
                            de__lighting_context *lc, const de__render_world_frame *world,
                            de__forward_context **out) {
    if (out != NULL)
        *out = NULL;
    if (fw && vc && fw->vis->renderer)
        de__rt_refraction_reset(fw->vis->renderer->rt_refraction, vc->view);
    if (fw == NULL || g == NULL || vc == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__forward_build: NULL argument");
    if (!fw->enabled || lc == NULL || !lc->lit || world == NULL || !DE_HANDLE_VALID(lc->target) ||
        !vc->depth_target || !DE_HANDLE_VALID(vc->depth) || !DE_HANDLE_VALID(vc->scene_views) ||
        vc->gpu_scene == NULL)
        return DE_OK;

    /* The list. */
    const de__transparent_view tv = {.gs = vc->gpu_scene,
                                     .hidden = vc->hidden,
                                     .world = world,
                                     .cull = &vc->cull,
                                     .layer_mask = vc->layer_mask,
                                     .view_matrix = vc->view_matrix};
    de__transparent_item *items = NULL;
    de__transparent_counts counts = {0};
    u32 n = de__transparent_gather(&tv, vc->arena, &items, &counts);
    de_forward_context *participant_context =
        de_arena_push_zero(vc->arena, sizeof *participant_context, 16);
    if (!participant_context)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward participant context");
    participant_context->renderer = fw->vis->renderer;
    participant_context->vis = vc;
    participant_context->lighting = lc;
    if (!de_view_frame_info_get(fw->vis->renderer, vc->view, &participant_context->info))
        participant_context->info = (de_view_frame_info){.view = vc->view,
                                                         .frame_index = vc->frame_index,
                                                         .extract_frame = world->frame,
                                                         .render_origin = world->origin,
                                                         .view_matrix = vc->view_matrix,
                                                         .projection = vc->proj,
                                                         .view_projection = vc->view_proj,
                                                         .internal_width = vc->width,
                                                         .internal_height = vc->height};
    DE_TRY(de__forward_collect(participant_context, &items, &n));
    if (counts.allocation_failed)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: transparent gather");
    if (n == 0)
        return DE_OK; /* nothing transparent in view */
    de__transparent_item *scratch =
        (de__transparent_item *)de_arena_push(vc->arena, (size_t)n * sizeof *scratch, 16);
    /* Up to two sides x two blend classes (DENG-1179) per item. */
    de__forward_draw *draws =
        (de__forward_draw *)de_arena_push(vc->arena, (size_t)n * 4u * sizeof *draws, 16);
    de__forward_context *fc = (de__forward_context *)de_arena_push_zero(vc->arena, sizeof *fc, 16);
    fw_pass *pd = (fw_pass *)de_arena_push_zero(vc->arena, sizeof *pd, 16);
    if (scratch == NULL || draws == NULL || fc == NULL || pd == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: the frame arena is full");
    de__transparent_sort(items, n, scratch);
    u32 nd = 0;
    bool transmissive = false;
    for (u32 i = 0; i < n; ++i) {
        const de__transparent_item *it = &items[i];
        if (it->participant) {
            draws[nd++] = (de__forward_draw){.participant = it->participant,
                                             .participant_item = it->participant_item};
            continue;
        }
        /* Back faces first (double-sided), then front faces. DENG-1179: per side, the
         * premultiplied class, then the multiply class, so each of the item's surfaces composites
         * over what is behind it within the instance as well as across the list. */
        for (u32 side = (it->flags & DE__FWD_ITEM_DOUBLE_SIDED) ? 0u : 1u; side < 2u; ++side)
            for (u32 cls = 0; cls < 2u; ++cls) {
                if ((it->flags & (cls ? DE__FWD_ITEM_MULTIPLY : DE__FWD_ITEM_PREMUL)) == 0u)
                    continue;
                draws[nd++] = (de__forward_draw){
                    .instance = it->instance,
                    .side = side == 0u ? DE__FWD_SIDE_BACK : DE__FWD_SIDE_FRONT,
                    .depth_key = it->depth_key,
                    .meshlet_first = it->meshlet_first,
                    .meshlet_count = it->meshlet_count,
                    .base_standard = (it->flags & DE__FWD_ITEM_BASE_STANDARD) != 0u,
                    .multiply = cls != 0u};
            }
        transmissive |= (it->flags & DE__FWD_ITEM_TRANSMISSIVE) != 0u;
    }

    /* DENG-1114: a changed max_anisotropy gets a new sampler (the old one is retired). */
    (void)de__material_sampler_sync(fw->dev, de__render_material_aniso(fw->vis->renderer),
                                    &fw->sampler, &fw->sampler_bindless, &fw->sampler_aniso);
    *pd = (fw_pass){.fw = fw,
                    .pc = {.view = lc->constants_bindless,
                           .entry = lc->constants_entry,
                           .view_slot = vc->scene_view_slot,
                           .sampler = fw->sampler_bindless,
                           .time_bits = fwd_float_bits(vc->time), /* DENG-771 */
                           .refraction = !fw->cv_refraction.id || de_cvar_bool(fw->cv_refraction),
                           .width = lc->width,
                           .height = lc->height,
                           .ltc_sampler = lc->sampler_bindless,
                           /* DENG-840: the sky stage (before this one) published it. */
                           .aerial = DE_GPU_BINDLESS_INVALID,
                           .aerial_sampler = lc->aerial_sampler,
                           .aerial_range_bits = fwd_float_bits(lc->aerial_range_km),
                           /* DENG-207: the fog's header holds its volume's index. */
                           .fog = DE_HANDLE_VALID(lc->fog) ? lc->fog_header : 0u},
                    .target = lc->target,
                    .depth = vc->depth,
                    .views = vc->scene_views,
                    .lights = lc->lights,
                    .dir_lights = lc->dir_lights,
                    .grid = lc->grid_buf,
                    .list = lc->list,
                    .counters = lc->counters,
                    .ltc1 = lc->ltc1,
                    .ltc2 = lc->ltc2,
                    .aerial = lc->aerial,
                    .draws = draws,
                    .draw_count = nd};

    /* Sorted indirect arguments persist in a per-view frame ring; capacity changes are
     * the only allocation points. A shared identity index buffer preserves SV_VertexID. */
    if (!fw->indices.id) {
        fw->indices = de_gpu_buffer_create(
            fw->dev, &(de_gpu_buffer_desc){.size = DE__FWD_VERTICES * sizeof(u32),
                                           .usage = DE_USAGE_INDEX,
                                           .memory = DE_MEM_UPLOAD,
                                           .name = "forward identity indices"});
        u32 *indices = de_gpu_buffer_map(fw->dev, fw->indices);
        if (!indices)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward identity indices");
        for (u32 i = 0; i < DE__FWD_VERTICES; ++i)
            indices[i] = i;
    }
    u32 slot = vc->view_slot, ring = (u32)(vc->frame_index % DE__VIS_FRAME_RING);
    if (slot >= DE__VIEW_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "forward view slot");
    if (fw->indirect_capacity[slot][ring] < nd) {
        u32 capacity = 64;
        while (capacity < nd)
            capacity *= 2;
        de_gpu_buffer args = de_gpu_buffer_create(
            fw->dev, &(de_gpu_buffer_desc){.size = (u64)capacity * 20,
                                           .usage = DE_USAGE_INDIRECT,
                                           .memory = DE_MEM_UPLOAD,
                                           .name = "forward sorted indirect draws"});
        if (!args.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward indirect arguments");
        de_gpu_buffer_destroy(fw->dev, fw->indirect[slot][ring]);
        fw->indirect[slot][ring] = args;
        fw->indirect_capacity[slot][ring] = capacity;
    }
    u32 *arguments = de_gpu_buffer_map(fw->dev, fw->indirect[slot][ring]);
    if (!arguments)
        return DE_FAIL(DE_ERR_INTERNAL, "forward indirect map");
    for (u32 i = 0; i < nd; ++i) {
        arguments[i * 5] = DE__FWD_VERTICES;
        arguments[i * 5 + 1] = draws[i].meshlet_count;
        arguments[i * 5 + 2] = arguments[i * 5 + 3] = arguments[i * 5 + 4] = 0;
    }
    pd->indirect = de_rg_import_buffer(g, fw->indirect[slot][ring], DE_ACCESS_INDIRECT);
    pd->indices = de_rg_import_buffer(g, fw->indices, DE_ACCESS_SHADER_READ);

    /* The scene colour behind the transmissive surfaces (the lighting target as lighting left
     * it), copied only when one is listed. */
    if (transmissive && !pd->pc.refraction) {
        pd->pc.scene_color_pitch = (lc->width * 8u + 255u) & ~255u;
        pd->pc.scene_color_levels = 1;
        pd->scene_color = de_rg_create_buffer(
            g, &(de_gpu_buffer_desc){.size = (u64)pd->pc.scene_color_pitch * lc->height,
                                     .usage = DE_USAGE_STORAGE | DE_USAGE_COPY_DST,
                                     .name = "forward.scene_color"});
        if (!pd->scene_color.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: legacy scene copy");
        de_rg_pass *copy =
            de_rg_add_pass(g, "forward.scene_color", DE_QUEUE_GRAPHICS, legacy_copy_execute, pd);
        if (!copy)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: legacy copy pass");
        de_rg_read(copy, lc->target, DE_ACCESS_COPY_SRC);
        de_rg_write(copy, pd->scene_color, DE_ACCESS_COPY_DST);
    } else if (transmissive) {
        de__scene_color_context context;
        de_result result = de__scene_color_build(fw->pyramid, g, vc->arena, lc->target, vc->depth,
                                                 lc->width, lc->height, &context);
        if (result != DE_OK)
            return result;
        pd->scene_color = context.color;
        pd->scene_depth = context.depth;
        pd->pc.scene_color_pitch = context.layout.level[0].pitch;
        pd->pc.scene_depth_pitch = context.layout.depth_pitch;
        pd->pc.scene_color_levels = context.layout.count;
    }

    if (fw->capture.id && fw->vis->renderer && transmissive && pd->pc.refraction)
        pd->rt = de__rt_refraction_prepare(fw->vis->renderer->rt_refraction, g, vc, lc);
    /* Each mesh run and participant writes the same target. Render-graph hazards preserve
     * the single shared order, including the existing per-mesh RT refraction capture path. */
    for (u32 i = 0; i < nd;) {
        if (draws[i].participant) {
            const u32 participant = draws[i].participant;
            const de_forward_participant_desc *d =
                &participant_context->participants[participant - 1];
            if (!d->build_run) {
                DE_TRY(d->build(g, participant_context,
                                &participant_context->items[draws[i].participant_item], d->user));
                ++i;
                continue;
            }
            /* DENG-1219: the participant's adjacent items in one call, in the same order. */
            u32 first = i;
            while (i < nd && draws[i].participant == participant)
                ++i;
            const de_forward_item **run = de_arena_push(
                vc->arena, (i - first) * sizeof *run, _Alignof(const de_forward_item *));
            if (!run)
                return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward participant run");
            for (u32 j = first; j < i; ++j)
                run[j - first] = &participant_context->items[draws[j].participant_item];
            DE_TRY(d->build_run(g, participant_context, run, i - first, d->user));
        } else {
            u32 first = i;
            while (i < nd && !draws[i].participant)
                ++i;
            fw_pass *run = de_arena_push(vc->arena, sizeof *run, 16);
            if (!run)
                return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward mesh run");
            *run = *pd;
            run->draws = draws + first;
            run->draw_count = i - first;
            run->first_draw = first;
            DE_TRY(add_mesh_run(g, vc, lc, run));
        }
    }

    if (g->oom || g->error_count)
        return DE_FAIL(g->oom ? DE_ERR_OUT_OF_MEMORY : DE_ERR_INTERNAL,
                       "forward: incomplete graph declarations");
    *fc = (de__forward_context){.items = items,
                                .count = n,
                                .draws = draws,
                                .draw_count = nd,
                                .counts = counts,
                                .target = lc->target,
                                .scene_color = pd->scene_color,
                                .scene_color_pitch = pd->pc.scene_color_pitch,
                                .scene_depth = pd->scene_depth,
                                .scene_depth_pitch = pd->pc.scene_depth_pitch,
                                .scene_color_levels = pd->pc.scene_color_levels};
    if (out != NULL)
        *out = fc;
    return DE_OK;
}

/* =================================================================================================
 * The renderer's view stage
 * ============================================================================================== */

static void forward_stage(de__view_frame *vf, void *user) {
    de__forward *fw = (de__forward *)user;
    if (!de__forward_enabled(fw))
        return;
    de__vis_context *vc = de__vis_frame_context(fw->vis, vf->view, vf->graph, vf->frame_index);
    de__lighting_context *lc =
        de__lighting_frame_context(fw->lighting, vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || lc == NULL)
        return;
    const de_result res = de__forward_build(fw, vf->graph, vc, lc, vf->world, NULL);
    if (res != DE_OK) {
        vf->graph->oom = true;
        const de_error *e = de_error_last();
        DE_ERROR(fw->vis->log, "forward: view \"%s\": %s", vf->name,
                 e != NULL ? e->message : de_result_str(res));
    }
}

de_result de__forward_create(de_renderer *r, de__vis_shared *vis, de__lighting *lighting,
                             de__forward **out) {
    *out = NULL;
    if (vis == NULL || lighting == NULL)
        return DE_OK; /* no vis frame or lighting: nothing to draw into */
    de__forward *fw = NULL;
    de_result res = de__forward_create_ex(vis, lighting, &fw);
    if (res != DE_OK)
        return res;
    res = de__view_register_stage(r, DE__VIEW_SLOT_TRANSPARENT, 0, "forward.transparent",
                                  forward_stage, fw);
    if (res != DE_OK) {
        de__forward_destroy(fw);
        return res;
    }
    *out = fw;
    return DE_OK;
}
