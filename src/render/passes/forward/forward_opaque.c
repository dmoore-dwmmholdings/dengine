/*
 * forward_opaque.c: the opaque draws of the forward render path (DENG-1311). forward.h describes
 * the module; shaders/forward/forward_transparent.slang has the shaders (vs_opaque, ps_opaque,
 * ps_opaque_base, ps_opaque_layered, ps_opaque_depth).
 *
 * A view whose settings select DE_RENDER_PATH_FORWARD skips every vis-buffer pass (vis_frame.c
 * forward_frame: only the depth and the lighting target are made). Per view and frame:
 *
 *   forward.depth   (DE__VIEW_SLOT_VISIBILITY, order 1: after vis.frame, before every reader of
 *                   the depth) gathers the opaque list on the CPU (de__opaque_gather: the
 *                   camera's frustum and layers), sorts it front to back and writes the indirect
 *                   arguments. Pass "forward.depth" fills the view's single-sample depth, which
 *                   the shadows, sky, fog, transparent pass and post read as they read the vis
 *                   depth. With MSAA, "forward.depth_msaa" fills a multisampled depth the colour
 *                   pass tests against; where the device has a depth resolve
 *                   (de_gpu_caps.depth_resolve, DENG-1336) it also resolves the nearest sample
 *                   into the view's depth and "forward.depth" is not added (one depth raster per
 *                   frame). Without one, the prepass runs once per sample count.
 *   forward.opaque  (DE__VIEW_SLOT_LIGHTING, order 1: after the lighting stage published the
 *                   cluster lists, the LTC tables and the lighting constants) shades each opaque
 *                   surface once (depth test equal-or-nearer, no depth write: the prepass already
 *                   holds the nearest depth, so hidden pixels are not shaded) and, with MSAA,
 *                   resolves into the lighting target.
 *
 * The lighting stage runs as for a forward-only view: "lighting.deferred" is a no-op that only
 * publishes its inputs. Fog and aerial perspective are left to the fog and sky stages, which apply
 * them over the lit target from the depth, as for the deferred path.
 *
 * Limits: no SSAO, SSR, SSGI, contact shadows, decals, RT or path tracer (no G-buffer); picking
 * reads the vis buffer, so a forward view cannot pick; every lit model shades as Standard (the
 * terrain and water models take Standard's parameters). DENG-1317: the engine's layered model
 * resolves with LayeredModel (ps_opaque_finish, the finish tier) and a game model with a forward
 * hook (de__forward_opaque_set_hook) with its own pixel shader; a game model with neither sends
 * the view down the deferred path (vis_frame.c forward_unsupported_model). MSAA edges against the sky
 * resolve against black, then the sky draws where the single-sample depth is far.
 *
 * Threads: create and destroy on the main thread; the stages on the render thread, one view at a
 * time; pass callbacks on task workers.
 */
#include "render/passes/forward/forward.h"
#include "render/passes/forward/forward_participants.h"

#include "render/graph/rg_internal.h"
#include "render/lighting/lighting.h"
#include "render/renderer_internal.h"
#include "render/views_internal.h"
#include "render/world/render_world.h"

#include <stdio.h>
#include <string.h>

/* One view's frame: what forward.depth built for forward.opaque. */
/* DENG-1348: the colour pipeline sets, by the permutation of engine shader forward_transparent
 * (shaders/engine_shaders.cmake): every shadow filter, or PCF only (shadow quality Off or Low). */
enum { FO_SHADOWS_FULL = 0, FO_SHADOWS_PCF = 1, FO_SHADOW_SETS = 2 };

typedef struct fo_frame {
    const de__forward_draw *draws; /* front to back */
    u32 draw_count;
    de_rg_resource indirect, indices, msaa_depth;
} fo_frame;

struct de__forward_opaque {
    de__vis_shared *vis;
    de__lighting *lighting;
    de_gpu_device *dev;
    const de_allocator *alloc;
    bool enabled;
    u32 samples; /* colour pass samples: the renderer's MSAA count (1: none) */
    bool depth_resolve; /* DENG-1336: the MSAA prepass resolves into the view's depth */
    u32 push_bytes;
    de_gpu_pipeline depth;      /* 1x prepass */
    de_gpu_pipeline depth_msaa; /* `samples` prepass (samples > 1) */
    /* DENG-1348: the colour pipelines per shadow filter set (FO_SHADOWS_*: the shader's
     * permutation). The layered and finish tiers have one per DE__FWD_LAYER_* mask (layered [0]:
     * none, a draw with no layer is base). */
    struct {
        de_gpu_pipeline color, color_base;
        de_gpu_pipeline color_layered[DE__FWD_LAYER_MASKS], color_finish[DE__FWD_LAYER_MASKS];
    } sets[FO_SHADOW_SETS];
    /* DENG-1317: the forward hooks of game models (de__forward_opaque_set_model), one pipeline each
     * made with the colour pipelines' state. Main thread writes, between frames. */
    struct {
        u32 model;
        de_gpu_pipeline pipeline;
    } hooks[DE__FWD_HOOK_MAX];
    u32 hook_count;
    de_gpu_sampler sampler;
    u32 sampler_bindless;
    f32 sampler_aniso;
    de_gpu_buffer indices;
    de_gpu_buffer indirect[DE__VIEW_MAX][DE__VIS_FRAME_RING];
    u32 indirect_capacity[DE__VIEW_MAX][DE__VIS_FRAME_RING];
    /* forward.depth -> forward.opaque of the same graph */
    const de_rg *graph[DE__VIEW_MAX];
    u64 frame[DE__VIEW_MAX];
    fo_frame *current[DE__VIEW_MAX];
};

typedef struct fo_pass {
    const de__forward_opaque *fo;
    de__fwd_params pc;
    const fo_frame *f;
    de_gpu_pipeline full, base; /* equal for the prepasses */
    /* By DE__FWD_LAYER_* mask: the prepasses' layered all equal full, their finish none. */
    de_gpu_pipeline layered[DE__FWD_LAYER_MASKS], finish[DE__FWD_LAYER_MASKS];
    de_rg_resource color, resolve, depth, depth_resolve, views;
    de_rg_resource lights, dir_lights, grid, list, counters, ltc1, ltc2;
    bool clear_depth;
    bool hooks_on; /* DENG-1317: the colour pass draws the game hooks */
} fo_pass;

static u32 push_of(u32 reflected, u32 own) {
    const u32 b = reflected > own ? reflected : own;
    return (b + 3u) & ~3u;
}

/* =================================================================================================
 * Create / destroy
 * ============================================================================================== */

static de_gpu_pipeline make(de__forward_opaque *fo, de_gpu_shader_blob vs, de_gpu_shader_blob ps,
                            bool color, u32 samples, const char *name) {
    return de_gpu_pipeline_create(
        fo->dev, &(de_gpu_pipeline_desc){.kind = DE_PIPE_GRAPHICS,
                                         .vs = vs,
                                         .ps = ps,
                                         .color_formats = {DE_FMT_RGBA16_FLOAT},
                                         .color_count = color ? 1u : 0u,
                                         .blend = {DE_BLEND_OPAQUE},
                                         .depth_format = DE_FMT_D32_FLOAT,
                                         .cull = DE_CULL_NONE, /* vs_opaque drops the faces */
                                         .depth_test = true,
                                         .depth_write = !color,
                                         .push_constant_bytes = fo->push_bytes,
                                         .sample_count = samples > 1u ? samples : 0u,
                                         .name = name});
}

de_result de__forward_opaque_create_ex(de__vis_shared *vis, de__lighting *lighting, u32 samples,
                                       de__forward_opaque **out) {
    *out = NULL;
    if (vis == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__forward_opaque_create_ex: no vis frame");
    de__forward_opaque *fo = DE_NEW(vis->alloc, de__forward_opaque, DE_MEM_RENDER);
    if (fo == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__forward_opaque_create_ex: no memory");
    memset(fo, 0, sizeof *fo);
    fo->vis = vis;
    fo->lighting = lighting;
    fo->dev = vis->dev;
    fo->alloc = vis->alloc;
    const de_gpu_caps *caps = de_gpu_get_caps(fo->dev);
    fo->samples = samples > 1u && caps != NULL && (caps->render_sample_counts & samples) != 0u
                      ? samples
                      : 1u;
    fo->depth_resolve = fo->samples > 1u && caps->depth_resolve;
    if (!vis->enabled || vis->depth_only || !de__lighting_enabled(lighting)) {
        *out = fo; /* off: the forward path draws nothing opaque */
        return DE_OK;
    }
    de_result r = de__material_sampler_sync(fo->dev, de__render_material_aniso(vis->renderer),
                                            &fo->sampler, &fo->sampler_bindless,
                                            &fo->sampler_aniso)
                      ? DE_OK
                      : DE_FAIL_WRAP(DE_ERR_INTERNAL, "forward opaque: the material sampler");
    if (r == DE_OK) {
        /* DENG-1348: entries 4-6 the layered tier by DE__FWD_LAYER_* mask 1-3; the finish tier,
         * masks 0-3, is a second load (a load takes at most DE__ENGINE_SHADER_MAX_ENTRIES). */
        static const char *const k_entries[7] = {
            "vs_opaque",      "ps_opaque_depth", "ps_opaque",        "ps_opaque_base",
            "ps_opaque_coat", "ps_opaque_sheen", "ps_opaque_layered"};
        static const char *const k_finish[DE__FWD_LAYER_MASKS] = {
            "ps_opaque_finish_base", "ps_opaque_finish_coat", "ps_opaque_finish_sheen",
            "ps_opaque_finish"};
        static const char *const k_layered_names[DE__FWD_LAYER_MASKS] = {
            NULL, "forward opaque coat", "forward opaque sheen", "forward opaque layered"};
        static const char *const k_finish_names[DE__FWD_LAYER_MASKS] = {
            "forward opaque finish base", "forward opaque finish coat",
            "forward opaque finish sheen", "forward opaque finish"};
        /* DENG-1348: one colour set per shader permutation (FO_SHADOWS_*); the depth prepass
         * pipelines come from the full set. */
        for (u32 set = 0; r == DE_OK && set < FO_SHADOW_SETS; ++set) {
            de__engine_shader_code code, finish;
            r = de__vis_shader_load_permutation(vis, "forward_transparent", set, k_entries, 7,
                                                &code);
            if (r == DE_OK) {
                r = de__vis_shader_load_permutation(vis, "forward_transparent", set, k_finish,
                                                    DE__FWD_LAYER_MASKS, &finish);
                if (r != DE_OK)
                    de__engine_shader_code_free(&code);
            }
            if (r != DE_OK)
                break;
            u32 reflected = 0;
            for (u32 i = 0; i < 7u; ++i)
                if (code.entries[i].push_constant_bytes > reflected)
                    reflected = code.entries[i].push_constant_bytes;
            for (u32 i = 0; i < DE__FWD_LAYER_MASKS; ++i)
                if (finish.entries[i].push_constant_bytes > reflected)
                    reflected = finish.entries[i].push_constant_bytes;
            const u32 bytes = push_of(reflected, (u32)sizeof(de__fwd_params));
            if (set == FO_SHADOWS_FULL)
                fo->push_bytes = bytes; /* the same constants in every permutation */
            const de_gpu_shader_blob vs = code.entries[0].blob;
            /* All made here (pre-warmed): switching a view to forward makes no pipeline. */
            if (set == FO_SHADOWS_FULL) {
                fo->depth = make(fo, vs, code.entries[1].blob, false, 1u, "forward opaque depth");
                if (fo->samples > 1u)
                    fo->depth_msaa = make(fo, vs, code.entries[1].blob, false, fo->samples,
                                          "forward opaque depth msaa");
            }
            fo->sets[set].color =
                make(fo, vs, code.entries[2].blob, true, fo->samples, "forward opaque");
            fo->sets[set].color_base =
                make(fo, vs, code.entries[3].blob, true, fo->samples, "forward opaque base");
            /* DENG-1317: the finish tier is made here too; DENG-1348: a pipeline per mask. */
            bool tiers = fo->sets[set].color.id && fo->sets[set].color_base.id;
            for (u32 l = 0; l < DE__FWD_LAYER_MASKS; ++l) {
                if (l != 0u) {
                    fo->sets[set].color_layered[l] = make(fo, vs, code.entries[3u + l].blob,
                                                          true, fo->samples, k_layered_names[l]);
                    tiers = tiers && fo->sets[set].color_layered[l].id;
                }
                fo->sets[set].color_finish[l] =
                    make(fo, vs, finish.entries[l].blob, true, fo->samples, k_finish_names[l]);
                tiers = tiers && fo->sets[set].color_finish[l].id;
            }
            de__engine_shader_code_free(&finish);
            de__engine_shader_code_free(&code);
            if (!fo->depth.id || !tiers || (fo->samples > 1u && !fo->depth_msaa.id)) {
                const de_error *e = de_error_last();
                r = DE_FAIL_WRAP(e != NULL && e->result != DE_OK ? e->result : DE_ERR_INTERNAL,
                                 "forward opaque: the pipelines");
            }
        }
    }
    if (r == DE_OK) {
        fo->enabled = true;
    } else if (r == DE_ERR_UNSUPPORTED) {
        const de_error *e = de_error_last();
        DE_WARN(vis->log, "forward: the opaque forward path is off: %.200s",
                e != NULL ? e->message : "no engine shaders");
        de_error_clear();
    } else {
        de__forward_opaque_destroy(fo);
        return r;
    }
    *out = fo;
    return DE_OK;
}

de_result de__forward_opaque_set_hook(de__forward_opaque *fo, u32 model,
                                      const de_gpu_shader_blob *ps, u32 push_bytes) {
    if (fo == NULL || ps == NULL || !fo->enabled || model < DE__MATERIAL_MODEL_FIRST_GAME ||
        model >= DE__MATERIAL_MODEL_MAX || push_bytes > fo->push_bytes)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "forward hook: not a game model, or the forward path is off, or the "
                       "push-constant block is not ForwardParams");
    if (de__forward_opaque_hook(fo, model).id)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "forward hook: model %u has one", model);
    if (fo->hook_count >= DE__FWD_HOOK_MAX)
        return DE_FAIL(DE_ERR_BUSY, "forward hook: at most %u models", DE__FWD_HOOK_MAX);
    static const char *const k_vs[1] = {"vs_opaque"};
    de__engine_shader_code code;
    de_result r = de__vis_shader_load(fo->vis, "forward_transparent", k_vs, 1, &code);
    if (r != DE_OK)
        return r;
    char name[48];
    snprintf(name, sizeof name, "forward opaque hook %u", model);
    const de_gpu_pipeline pipe = make(fo, code.entries[0].blob, *ps, true, fo->samples, name);
    de__engine_shader_code_free(&code);
    if (!pipe.id)
        return DE_FAIL(DE_ERR_INTERNAL, "forward hook: the pipeline of model %u failed", model);
    fo->hooks[fo->hook_count].model = model;
    fo->hooks[fo->hook_count].pipeline = pipe;
    fo->hook_count++;
    if (fo->vis->renderer != NULL) /* publish: the pipeline is stored before the bit */
        (void)de_atomic_fetch_or_u32(&fo->vis->renderer->forward_hooks, 1u << model,
                                     memory_order_release);
    return DE_OK;
}

de_gpu_pipeline de__forward_opaque_hook(const de__forward_opaque *fo, u32 model) {
    de_gpu_pipeline none = {0};
    if (fo == NULL)
        return none;
    for (u32 i = 0; i < fo->hook_count; ++i)
        if (fo->hooks[i].model == model)
            return fo->hooks[i].pipeline;
    return none;
}

u32 de__forward_opaque_hook_mask(const de__forward_opaque *fo) {
    if (fo == NULL || fo->vis == NULL || fo->vis->renderer == NULL)
        return 0u;
    return de_atomic_load_u32(&fo->vis->renderer->forward_hooks, memory_order_acquire);
}

void de__forward_opaque_destroy(de__forward_opaque *fo) {
    if (fo == NULL)
        return;
    de_gpu_buffer_destroy(fo->dev, fo->indices);
    for (u32 v = 0; v < DE__VIEW_MAX; ++v)
        for (u32 f = 0; f < DE__VIS_FRAME_RING; ++f)
            de_gpu_buffer_destroy(fo->dev, fo->indirect[v][f]);
    de_gpu_pipeline_destroy(fo->dev, fo->depth);
    de_gpu_pipeline_destroy(fo->dev, fo->depth_msaa);
    for (u32 set = 0; set < FO_SHADOW_SETS; ++set) {
        de_gpu_pipeline_destroy(fo->dev, fo->sets[set].color);
        de_gpu_pipeline_destroy(fo->dev, fo->sets[set].color_base);
        for (u32 l = 0; l < DE__FWD_LAYER_MASKS; ++l) {
            de_gpu_pipeline_destroy(fo->dev, fo->sets[set].color_layered[l]);
            de_gpu_pipeline_destroy(fo->dev, fo->sets[set].color_finish[l]);
        }
    }
    for (u32 i = 0; i < fo->hook_count; ++i)
        de_gpu_pipeline_destroy(fo->dev, fo->hooks[i].pipeline);
    if (DE_HANDLE_VALID(fo->sampler))
        de_gpu_sampler_destroy(fo->dev, fo->sampler);
    DE_FREE(fo->alloc, fo, sizeof *fo);
}

bool de__forward_opaque_enabled(const de__forward_opaque *fo) {
    return fo != NULL && fo->enabled;
}

u32 de__forward_opaque_samples(const de__forward_opaque *fo) {
    return fo != NULL ? fo->samples : 1u;
}

/* =================================================================================================
 * The passes
 * ============================================================================================== */

static u32 buf_index(const fo_pass *p, const de_rg_pass *pass, de_rg_resource r) {
    return DE_HANDLE_VALID(r) ? de_gpu_buffer_bindless(p->fo->dev, de_rg_buffer(pass, r)) : 0u;
}

static u32 tex_index(const fo_pass *p, const de_rg_pass *pass, de_rg_resource r) {
    if (!DE_HANDLE_VALID(r))
        return 0u;
    return de_gpu_texture_bindless(p->fo->dev, de_rg_texture(pass, r), 0, false);
}

static u32 float_bits(f32 f) {
    u32 u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static void draw_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const fo_pass *p = (const fo_pass *)user;
    de__fwd_params pc = p->pc;
    pc.scene = buf_index(p, pass, p->views);
    pc.lights = buf_index(p, pass, p->lights);
    pc.dir_lights = buf_index(p, pass, p->dir_lights);
    pc.grid = buf_index(p, pass, p->grid);
    pc.list = buf_index(p, pass, p->list);
    pc.counters = buf_index(p, pass, p->counters);
    pc.ltc1 = tex_index(p, pass, p->ltc1);
    pc.ltc2 = tex_index(p, pass, p->ltc2);
    de_gpu_attachment color = {.store = true};
    if (DE_HANDLE_VALID(p->color)) {
        color.texture = de_rg_texture(pass, p->color);
        if (DE_HANDLE_VALID(p->resolve)) {
            /* Every pixel is written by the resolve: the samples need no load or store. */
            color.clear = true;
            color.store = false;
            color.resolve = de_rg_texture(pass, p->resolve);
        }
    }
    de_gpu_attachment depth = {.texture = de_rg_texture(pass, p->depth),
                               .clear = p->clear_depth,
                               .clear_depth = 0.0f, /* reverse-Z far */
                               .store = true};
    if (DE_HANDLE_VALID(p->depth_resolve))
        depth.resolve = de_rg_texture(pass, p->depth_resolve);
    de_gpu_cmd_begin_render(cmd, DE_HANDLE_VALID(p->color) ? &color : NULL,
                            DE_HANDLE_VALID(p->color) ? 1u : 0u, &depth);
    de_gpu_cmd_set_index_buffer(cmd, de_rg_buffer(pass, p->f->indices), 0, false);
    u8 push[128];
    memset(push, 0, sizeof push);
    de_gpu_pipeline bound = {0};
    for (u32 i = 0; i < p->f->draw_count; ++i) {
        const de__forward_draw *d = &p->f->draws[i];
        const u32 layers = d->layers & (DE__FWD_LAYER_MASKS - 1u);
        de_gpu_pipeline pipeline = d->base_standard                     ? p->base
                                   : d->layered && p->layered[layers].id ? p->layered[layers]
                                                                         : p->full;
        /* DENG-1317: the colour pass's finish tier and game hooks (the prepasses have neither). */
        if (d->finish && p->finish[layers].id)
            pipeline = p->finish[layers];
        if (d->custom_model != 0u && p->hooks_on) {
            const de_gpu_pipeline hook = de__forward_opaque_hook(p->fo, d->custom_model - 1u);
            if (hook.id)
                pipeline = hook;
        }
        if (pipeline.id != bound.id) {
            de_gpu_cmd_set_pipeline(cmd, pipeline);
            bound = pipeline;
        }
        pc.instance = d->instance;
        pc.meshlet_first = d->meshlet_first;
        pc.side = de__fwd_side_key(DE__FWD_SIDE_ANY, d->depth_key);
        memcpy(push, &pc, sizeof pc);
        de_gpu_cmd_push_constants(cmd, push, p->fo->push_bytes);
        de_gpu_cmd_draw_indexed_indirect(cmd, de_rg_buffer(pass, p->f->indirect), (u64)i * 20u,
                                         (de_gpu_buffer){0}, 0, 1);
    }
    de_gpu_cmd_end_render(cmd);
}

/* The reads every draw pass shares: the arguments, the identity indices and the scene tables. */
static void declare_draws(de_rg_pass *p, const fo_frame *f, const de__vis_context *vc) {
    de_rg_read(p, f->indirect, DE_ACCESS_INDIRECT);
    de_rg_read(p, f->indices, DE_ACCESS_SHADER_READ);
    de_rg_read(p, vc->scene_views, DE_ACCESS_SHADER_READ);
    const de_rg_resource tables[3] = {vc->scene_instances, vc->scene_meshes, vc->scene_materials};
    for (u32 i = 0; i < 3; ++i)
        if (DE_HANDLE_VALID(tables[i]))
            de_rg_read(p, tables[i], DE_ACCESS_SHADER_READ);
}

static de_result add_depth_pass(de_rg *g, de__vis_context *vc, const fo_pass *tmpl,
                                de_rg_resource depth, de_rg_resource resolve,
                                de_gpu_pipeline pipeline, bool clear, const char *name) {
    fo_pass *pd = de_arena_push(vc->arena, sizeof *pd, 16);
    if (pd == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: depth pass");
    *pd = *tmpl;
    pd->depth = depth;
    pd->full = pd->base = pipeline;
    for (u32 l = 0; l < DE__FWD_LAYER_MASKS; ++l) {
        pd->layered[l] = pipeline;
        pd->finish[l] = (de_gpu_pipeline){0};
    }
    pd->clear_depth = clear;
    pd->depth_resolve = resolve;
    de_rg_pass *p = de_rg_add_pass(g, name, DE_QUEUE_GRAPHICS, draw_execute, pd);
    if (p == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: depth pass");
    declare_draws(p, pd->f, vc);
    /* A clearing pass reads nothing (as shadow_atlas.c's clear): a write with read access would
     * need a declared read of the same range. */
    if (clear) {
        de_rg_write(p, depth, DE_ACCESS_DEPTH_WRITE);
    } else {
        de_rg_read(p, depth, DE_ACCESS_DEPTH_READ);
        de_rg_write(p, depth, DE_ACCESS_DEPTH_READ | DE_ACCESS_DEPTH_WRITE);
    }
    if (DE_HANDLE_VALID(resolve)) /* DENG-1336: overwritten whole by the depth resolve */
        de_rg_write(p, resolve, DE_ACCESS_DEPTH_WRITE);
    return DE_OK;
}

/* forward.depth: the list, the arguments and the prepasses. */
static de_result build_depth(de__forward_opaque *fo, de_rg *g, de__vis_context *vc,
                             const de__render_world_frame *world) {
    const u32 slot = vc->view_slot;
    if (slot >= DE__VIEW_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "forward opaque: view slot");
    const de__transparent_view tv = {.gs = vc->gpu_scene,
                                     .hidden = vc->hidden,
                                     .world = world,
                                     .cull = &vc->cull,
                                     .layer_mask = vc->layer_mask,
                                     .hook_models = de__forward_opaque_hook_mask(fo),
                                     .view_matrix = vc->view_matrix};
    de__transparent_item *items = NULL;
    de__transparent_counts counts = {0};
    const u32 n = de__opaque_gather(&tv, vc->arena, &items, &counts);
    if (counts.allocation_failed)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: gather");
    if (n == 0)
        return DE_OK; /* nothing opaque in view: the cleared depth and target stand */
    de__transparent_item *scratch = de_arena_push(vc->arena, (size_t)n * sizeof *scratch, 16);
    de__forward_draw *draws = de_arena_push(vc->arena, (size_t)n * sizeof *draws, 16);
    fo_frame *f = de_arena_push_zero(vc->arena, sizeof *f, 16);
    if (scratch == NULL || draws == NULL || f == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: the frame arena is full");
    /* The transparent order is back to front with a total tie-break: reversed, it is front to
     * back (early depth rejects more) and as deterministic. */
    de__transparent_sort(items, n, scratch);
    for (u32 i = 0; i < n; ++i) {
        const de__transparent_item *it = &items[n - 1u - i];
        draws[i] = (de__forward_draw){.instance = it->instance,
                                      .side = DE__FWD_SIDE_ANY,
                                      .depth_key = it->depth_key,
                                      .meshlet_first = it->meshlet_first,
                                      .meshlet_count = it->meshlet_count,
                                      .base_standard =
                                          (it->flags & DE__FWD_ITEM_BASE_STANDARD) != 0u,
                                      .layered = (it->flags & DE__FWD_ITEM_LAYERED) != 0u,
                                      .finish = (it->flags & DE__FWD_ITEM_FINISH) != 0u,
                                      .layers = (u8)((it->flags >> DE__FWD_ITEM_LAYER_SHIFT) &
                                                     (DE__FWD_LAYER_MASKS - 1u)),
                                      .custom_model = it->custom_model};
    }

    if (!fo->indices.id) {
        fo->indices = de_gpu_buffer_create(
            fo->dev, &(de_gpu_buffer_desc){.size = DE__FWD_VERTICES * sizeof(u32),
                                           .usage = DE_USAGE_INDEX,
                                           .memory = DE_MEM_UPLOAD,
                                           .name = "forward opaque identity indices"});
        u32 *indices = fo->indices.id ? de_gpu_buffer_map(fo->dev, fo->indices) : NULL;
        if (indices == NULL)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: identity indices");
        for (u32 i = 0; i < DE__FWD_VERTICES; ++i)
            indices[i] = i;
    }
    /* A per-view ring of upload buffers: only a larger list allocates (no frame-path malloc). */
    const u32 ring = (u32)(vc->frame_index % DE__VIS_FRAME_RING);
    if (fo->indirect_capacity[slot][ring] < n) {
        u32 capacity = 64;
        while (capacity < n)
            capacity *= 2;
        const de_gpu_buffer args = de_gpu_buffer_create(
            fo->dev, &(de_gpu_buffer_desc){.size = (u64)capacity * 20,
                                           .usage = DE_USAGE_INDIRECT,
                                           .memory = DE_MEM_UPLOAD,
                                           .name = "forward opaque indirect draws"});
        if (!args.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: indirect arguments");
        de_gpu_buffer_destroy(fo->dev, fo->indirect[slot][ring]);
        fo->indirect[slot][ring] = args;
        fo->indirect_capacity[slot][ring] = capacity;
    }
    u32 *arguments = de_gpu_buffer_map(fo->dev, fo->indirect[slot][ring]);
    if (arguments == NULL)
        return DE_FAIL(DE_ERR_INTERNAL, "forward opaque: indirect map");
    for (u32 i = 0; i < n; ++i) {
        arguments[i * 5] = DE__FWD_VERTICES;
        arguments[i * 5 + 1] = draws[i].meshlet_count;
        arguments[i * 5 + 2] = arguments[i * 5 + 3] = arguments[i * 5 + 4] = 0;
    }
    f->draws = draws;
    f->draw_count = n;
    f->indirect = de_rg_import_buffer(g, fo->indirect[slot][ring], DE_ACCESS_INDIRECT);
    f->indices = de_rg_import_buffer(g, fo->indices, DE_ACCESS_SHADER_READ);

    /* DENG-1114: a changed max_anisotropy gets a new sampler (the old one is retired). */
    (void)de__material_sampler_sync(fo->dev, de__render_material_aniso(fo->vis->renderer),
                                    &fo->sampler, &fo->sampler_bindless, &fo->sampler_aniso);
    const fo_pass tmpl = {.fo = fo,
                          .f = f,
                          .views = vc->scene_views,
                          .pc = {.view_slot = vc->scene_view_slot,
                                 .sampler = fo->sampler_bindless,
                                 .time_bits = float_bits(vc->time),
                                 .width = vc->width,
                                 .height = vc->height,
                                 .aerial = DE_GPU_BINDLESS_INVALID}};
    /* DENG-1336: with a depth resolve, the MSAA prepass alone fills both depths. Only into the
     * view's own cleared D32 depth: a test's depth_override keeps the two prepasses. */
    const bool resolve = fo->depth_resolve && vc->depth_target;
    if (!resolve)
        DE_TRY(add_depth_pass(g, vc, &tmpl, vc->depth, (de_rg_resource){0}, fo->depth, false,
                              "forward.depth"));
    if (fo->samples > 1u) {
        f->msaa_depth = de_rg_create_texture(
            g, &(de_gpu_texture_desc){.format = DE_FMT_D32_FLOAT,
                                      .width = vc->width,
                                      .height = vc->height,
                                      .sample_count = fo->samples,
                                      .usage = DE_USAGE_DEPTH,
                                      .name = "forward.depth_msaa"});
        if (!f->msaa_depth.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: MSAA depth");
        DE_TRY(add_depth_pass(g, vc, &tmpl, f->msaa_depth,
                              resolve ? vc->depth : (de_rg_resource){0},
                              fo->depth_msaa, true, "forward.depth_msaa"));
    }
    fo->graph[slot] = g;
    fo->frame[slot] = vc->frame_index;
    fo->current[slot] = f;
    return DE_OK;
}

/* forward.opaque: the shaded surfaces into the lighting target. */
static de_result build_color(de__forward_opaque *fo, de_rg *g, de__vis_context *vc,
                             de__lighting_context *lc, const fo_frame *f) {
    fo_pass *pd = de_arena_push_zero(vc->arena, sizeof *pd, 16);
    if (pd == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: colour pass");
    /* DENG-1348: at shadow quality Off or Low no shadow map of this view filters with PCSS (csm.c
     * and shadow_atlas.c write this quality into every map), so the set without PCSS draws the
     * same image with fewer registers. */
    const u32 set = vc->settings != NULL && vc->settings->shadows <= DE_QUALITY_LOW
                        ? FO_SHADOWS_PCF
                        : FO_SHADOWS_FULL;
    *pd = (fo_pass){.fo = fo,
                    .f = f,
                    .full = fo->sets[set].color,
                    .base = fo->sets[set].color_base,
                    .hooks_on = true,
                    .views = vc->scene_views,
                    .lights = lc->lights,
                    .dir_lights = lc->dir_lights,
                    .grid = lc->grid_buf,
                    .list = lc->list,
                    .counters = lc->counters,
                    .ltc1 = lc->ltc1,
                    .ltc2 = lc->ltc2,
                    .pc = {.view = lc->constants_bindless,
                           .entry = lc->constants_entry,
                           .view_slot = vc->scene_view_slot,
                           .sampler = fo->sampler_bindless,
                           .time_bits = float_bits(vc->time),
                           .width = lc->width,
                           .height = lc->height,
                           .ltc_sampler = lc->sampler_bindless,
                           /* The sky and fog stages apply both over the target from the depth. */
                           .aerial = DE_GPU_BINDLESS_INVALID,
                           .fog = 0u}};
    memcpy(pd->layered, fo->sets[set].color_layered, sizeof pd->layered);
    memcpy(pd->finish, fo->sets[set].color_finish, sizeof pd->finish);
    if (fo->samples > 1u) {
        pd->color = de_rg_create_texture(
            g, &(de_gpu_texture_desc){.format = DE_FMT_RGBA16_FLOAT,
                                      .width = vc->width,
                                      .height = vc->height,
                                      .sample_count = fo->samples,
                                      .usage = DE_USAGE_RENDER_TARGET,
                                      .name = "forward.color_msaa"});
        if (!pd->color.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: MSAA colour");
        pd->resolve = lc->target;
        pd->depth = f->msaa_depth;
    } else {
        pd->color = lc->target;
        pd->depth = vc->depth;
    }
    de_rg_pass *p = de_rg_add_pass(g, "forward.opaque", DE_QUEUE_GRAPHICS, draw_execute, pd);
    if (p == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward opaque: colour pass");
    declare_draws(p, f, vc);
    if (fo->samples > 1u) {
        de_rg_write(p, pd->color, DE_ACCESS_RENDER_TARGET);
        // The resolve fully overwrites the target, but the read keeps lighting.deferred alive:
        // it publishes this frame's shadow, probe and IBL indices into the view constants.
        de_rg_read(p, lc->target, DE_ACCESS_RENDER_TARGET);
        de_rg_write(p, lc->target, DE_ACCESS_RENDER_TARGET);
    } else {
        de_rg_read(p, lc->target, DE_ACCESS_RENDER_TARGET);
        de_rg_write(p, lc->target, DE_ACCESS_RENDER_TARGET);
    }
    /* The pipeline writes no depth, but the attachment is bound in its write layout. */
    de_rg_read(p, pd->depth, DE_ACCESS_DEPTH_READ);
    de_rg_write(p, pd->depth, DE_ACCESS_DEPTH_READ | DE_ACCESS_DEPTH_WRITE);
    de__forward_declare_lighting(p, lc);
    return DE_OK;
}

/* =================================================================================================
 * The renderer's view stages
 * ============================================================================================== */

static void fail(de_rg *g, const de__forward_opaque *fo, const char *view) {
    g->oom = true;
    const de_error *e = de_error_last();
    DE_ERROR(fo->vis->log, "forward opaque: view \"%s\": %s", view,
             e != NULL ? e->message : "failed");
}

static void depth_stage(de__view_frame *vf, void *user) {
    de__forward_opaque *fo = (de__forward_opaque *)user;
    if (!de__forward_opaque_enabled(fo))
        return;
    de__vis_context *vc = de__vis_frame_context(fo->vis, vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !vc->forward_path || vc->view_slot >= DE__VIEW_MAX)
        return;
    fo->current[vc->view_slot] = NULL;
    if (!DE_HANDLE_VALID(vc->depth) || !DE_HANDLE_VALID(vc->scene_views) ||
        vc->gpu_scene == NULL || vf->world == NULL)
        return;
    if (build_depth(fo, vf->graph, vc, vf->world) != DE_OK)
        fail(vf->graph, fo, vf->name);
}

static void opaque_stage(de__view_frame *vf, void *user) {
    de__forward_opaque *fo = (de__forward_opaque *)user;
    if (!de__forward_opaque_enabled(fo))
        return;
    de__vis_context *vc = de__vis_frame_context(fo->vis, vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !vc->forward_path || vc->view_slot >= DE__VIEW_MAX)
        return;
    const u32 slot = vc->view_slot;
    const fo_frame *f = fo->current[slot];
    if (f == NULL || fo->graph[slot] != vf->graph || fo->frame[slot] != vf->frame_index)
        return;
    fo->current[slot] = NULL;
    de__lighting_context *lc =
        de__lighting_frame_context(fo->lighting, vf->view, vf->graph, vf->frame_index);
    if (lc == NULL || !lc->lit || !DE_HANDLE_VALID(lc->target))
        return;
    if (build_color(fo, vf->graph, vc, lc, f) != DE_OK)
        fail(vf->graph, fo, vf->name);
}

de_result de__forward_opaque_create(de_renderer *r, de__vis_shared *vis, de__lighting *lighting,
                                    de__forward_opaque **out) {
    *out = NULL;
    if (vis == NULL || lighting == NULL)
        return DE_OK; /* no vis frame or lighting: the forward path has nothing to draw into */
    de__forward_opaque *fo = NULL;
    DE_TRY(de__forward_opaque_create_ex(vis, lighting, r->msaa_samples, &fo));
    de_result res = de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, DE__FWD_OPAQUE_DEPTH_ORDER,
                                            "forward.depth", depth_stage, fo);
    if (res == DE_OK)
        res = de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, DE__FWD_OPAQUE_ORDER,
                                      "forward.opaque", opaque_stage, fo);
    if (res != DE_OK) {
        de__forward_opaque_destroy(fo);
        return res;
    }
    *out = fo;
    return DE_OK;
}
