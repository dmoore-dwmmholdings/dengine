/*
 * vis_frame.c: the visibility-buffer frame (SPEC §12.5; DENG-229): the per-renderer state, the
 * engine-shader loader of the vis stages, the per-view context and the stage order, and the view
 * stage "vis.frame" the renderer registers. vis_stages.h describes the contract. The stages'
 * shaders are engine shaders (DENG-421): one line each in shaders/engine_shaders.cmake.
 *
 * Registration: views.c calls de__vis_frame_create at the end of de__views_create, which adds
 * "vis.frame" to the view stage list at (DE__VIEW_SLOT_VISIBILITY, DE__VIS_FRAME_ORDER), after
 * the GPU scene's "gpu_scene.view" (INT32_MIN + 1); de__views_destroy calls de__vis_frame_destroy.
 */
#include "render/passes/vis/vis_stages.h"
#include "render/passes/vis/gbuffer.h"

#include "render/graph/rg_internal.h"
#include "render/materials/material_models.h"
#include "render/materials/material_params.h"
#include "render/renderer_internal.h"
#include "render/world/render_world.h"

#include <stdio.h>
#include <string.h>

/* =================================================================================================
 * Layout constants (vis_types.slang, cull_common.slang)
 * ============================================================================================== */

static const de__vis_layout_const k_consts[] = {
    {"DE_VIS_CHUNK_MESHLETS", DE__VIS_CHUNK_MESHLETS},
    {"DE_VIS_MAX_GROUPS_X", DE__VIS_MAX_GROUPS_X},
    {"DE_VIS_ID_TRIANGLE_BITS", DE__VIS_ID_TRIANGLE_BITS},
    {"DE_VIS_ID_TRIANGLE_MASK", DE__VIS_ID_TRIANGLE_MASK},
    {"DE_VIS_ID_MAX_VISIBLE_MESHLETS", DE__VIS_ID_MAX_VISIBLE_MESHLETS},
    {"DE_VIS_ID_EMPTY", DE__VIS_ID_EMPTY},
    {"DE_VIS_COUNTER_WORK_ITEMS", DE__VIS_COUNTER_WORK_ITEMS},
    {"DE_VIS_COUNTER_INSTANCES_VISIBLE", DE__VIS_COUNTER_INSTANCES_VISIBLE},
    {"DE_VIS_COUNTER_INSTANCES_TESTED", DE__VIS_COUNTER_INSTANCES_TESTED},
    {"DE_VIS_COUNTER_MESHLETS", DE__VIS_COUNTER_MESHLETS},
    {"DE_VIS_COUNTER_BYTES", DE__VIS_COUNTER_BYTES},
    {"DE_VIS_CULL_FRUSTUM", DE__VIS_CULL_FRUSTUM},
    {"DE_VIS_CULL_FROZEN", DE__VIS_CULL_FROZEN},
    {"DE_VIS_CULL_OCCLUSION", DE__VIS_CULL_OCCLUSION},
    {"DE_VIS_CULL_PLANES", DE__VIS_CULL_PLANES},
};

const de__vis_layout_const *de__vis_layout_consts(u32 *count) {
    *count = (u32)(sizeof k_consts / sizeof k_consts[0]);
    return k_consts;
}

/* =================================================================================================
 * Engine shaders (DENG-421: shaders/engine_shaders.cmake, render/shaders/engine_shaders.h)
 * ============================================================================================== */

de_result de__vis_shader_load(de__vis_shared *s, const char *name, const char *const *entries,
                              u32 count, de__engine_shader_code *out) {
    return de__vis_shader_load_permutation(s, name, 0u, entries, count, out);
}

de_result de__vis_shader_load_permutation(de__vis_shared *s, const char *name, u32 permutation,
                                          const char *const *entries, u32 count,
                                          de__engine_shader_code *out) {
    char why[768] = "";
    const de_result r = de__engine_shader_load(s->dev, s->alloc, name, permutation, entries, count,
                                               out, why, sizeof why);
    if (r == DE_OK)
        return DE_OK;
    if (r == DE_ERR_OUT_OF_MEMORY || r == DE_ERR_INVALID_ARGUMENT)
        return DE_FAIL(r, "vis: engine shader %s: %.600s", name, why);
    /* No code for this backend in this build (a cross build without the build-time cook, DXIL
     * without DXC): the frame is off. */
    return DE_FAIL(DE_ERR_UNSUPPORTED, "vis: engine shader %s: %.600s", name, why);
}

de_result de__vis_kernel_create(de__vis_shared *s, const de__engine_shader_code *code, u32 entry,
                                const char *name, const u32 threadgroup[3], u32 push_bytes,
                                de__vis_kernel *out) {
    memset(out, 0, sizeof *out);
    if (entry >= code->count)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "vis: %s: entry %u of %u", name, entry,
                       code->count);
    const de__engine_shader_entry *e = &code->entries[entry];
    const bool reflected = e->threadgroup[0] != 0; /* a placeholder may have none */
    if (reflected && (e->threadgroup[0] != threadgroup[0] || e->threadgroup[1] != threadgroup[1] ||
                      e->threadgroup[2] != threadgroup[2]))
        return DE_FAIL(DE_ERR_INTERNAL,
                       "vis: %s: [numthreads(%u, %u, %u)] in the shader, %u x %u x %u expected",
                       e->blob.entry, e->threadgroup[0], e->threadgroup[1], e->threadgroup[2],
                       threadgroup[0], threadgroup[1], threadgroup[2]);
    memcpy(out->threadgroup, threadgroup, sizeof out->threadgroup);
    out->push_bytes = e->push_constant_bytes > push_bytes ? e->push_constant_bytes : push_bytes;
    out->push_bytes = (out->push_bytes + 3u) & ~3u;
    out->pipeline = de_gpu_pipeline_create(
        s->dev, &(de_gpu_pipeline_desc){
                    .kind = DE_PIPE_COMPUTE,
                    .cs = e->blob,
                    .push_constant_bytes = out->push_bytes,
                    .threadgroup_size = {threadgroup[0], threadgroup[1], threadgroup[2]},
                    .name = name});
    if (!DE_HANDLE_VALID(out->pipeline)) {
        const de_error *er = de_error_last();
        return DE_FAIL_WRAP(er != NULL && er->result != DE_OK ? er->result : DE_ERR_INTERNAL,
                            "vis: the pipeline %s", name);
    }
    return DE_OK;
}

void de__vis_kernel_destroy(de__vis_shared *s, de__vis_kernel *k) {
    if (DE_HANDLE_VALID(k->pipeline))
        de_gpu_pipeline_destroy(s->dev, k->pipeline);
    memset(k, 0, sizeof *k);
}

/* =================================================================================================
 * Per renderer
 * ============================================================================================== */

typedef struct stage_fns {
    const char *name;
    de_result (*init)(de__vis_shared *s);
    void (*shutdown)(de__vis_shared *s);
} stage_fns;

static const stage_fns k_stages[DE__VIS_STAGE_COUNT] = {
    {"cull_instances", de__vis_cull_instances_init, de__vis_cull_instances_shutdown},
    {"cull_meshlets", de__vis_cull_meshlets_init, de__vis_cull_meshlets_shutdown},
    {"raster", de__vis_raster_init, de__vis_raster_shutdown},
    {"hzb_build", de__vis_hzb_build_init, de__vis_hzb_build_shutdown},
    {"raster_alpha", de__vis_raster_alpha_init, de__vis_raster_alpha_shutdown},
    {"classify", de__vis_classify_init, de__vis_classify_shutdown},
    {"resolve", de__vis_resolve_init, de__vis_resolve_shutdown},
};

static void register_cvars(de__vis_shared *s) {
    s->cv_cull_freeze = de_cvar_register(&(de_cvar_desc){
        .name = "r.cull_freeze",
        .help = "GPU culling: keep culling (and choosing LODs) from the camera of the frame this "
                "was turned on, to look at the culled scene from elsewhere",
        .type = DE_CVAR_BOOL,
        .flags = DE_CVAR_DEV_ONLY});
    s->cv_cull_disable = de_cvar_register(&(de_cvar_desc){
        .name = "r.cull_disable",
        .help = "GPU culling: no frustum (or occlusion) test; every instance is drawn",
        .type = DE_CVAR_BOOL,
        .flags = DE_CVAR_DEV_ONLY});
    s->cv_lod_error_px = de_cvar_register(&(de_cvar_desc){
        .name = "r.lod_error_px",
        .help = "Mesh LODs: the largest screen-space error, in pixels, of the LOD drawn (the "
                "coarsest LOD within it is chosen)",
        .type = DE_CVAR_FLOAT,
        .default_number = 1.0,
        .min = 0.0625,
        .max = 64.0});
    s->cv_lod_bias = de_cvar_register(&(de_cvar_desc){
        .name = "r.lod_bias",
        .help = "Mesh LODs: added to the chosen LOD (positive: coarser), clamped to the mesh's",
        .type = DE_CVAR_INT,
        .default_number = 0,
        .min = -7,
        .max = 7});
    /* DENG-233: occlusion and the HZB. */
    s->cv_occlusion = de_cvar_register(
        &(de_cvar_desc){.name = "r.occlusion",
                        .help = "GPU culling: two-phase occlusion culling against each view's HZB",
                        .type = DE_CVAR_BOOL,
                        .default_number = 1});
    s->cv_occlusion_reset = de_cvar_register(&(de_cvar_desc){
        .name = "r.occlusion_reset",
        .help = "GPU culling: forget the occlusion history for one frame (a camera cut); clears "
                "itself",
        .type = DE_CVAR_BOOL});
    s->cv_occlusion_cut_m = de_cvar_register(&(de_cvar_desc){
        .name = "r.occlusion_cut_m",
        .help = "GPU culling: a camera move longer than this (metres) between frames is a cut: "
                "the occlusion history is dropped for one frame",
        .type = DE_CVAR_FLOAT,
        .default_number = 10.0,
        .min = 0.01,
        .max = 1.0e6});
    s->cv_hzb_debug = de_cvar_register(
        &(de_cvar_desc){.name = "r.hzb_debug",
                        .help = "Show HZB mip N of each view instead of its colour (-1: off)",
                        .type = DE_CVAR_INT,
                        .flags = DE_CVAR_DEV_ONLY,
                        .default_number = -1,
                        .min = -1,
                        .max = DE__VIS_HZB_MAX_MIPS - 1});
    s->cv_hzb_single_pass = de_cvar_register(&(de_cvar_desc){
        .name = "r.hzb_single_pass",
        .help = "HZB: reduce 6 mips per dispatch through groupshared memory (0: one dispatch "
                "per mip)",
        .type = DE_CVAR_BOOL,
        .default_number = 1});
}

static void shutdown_stages(de__vis_shared *s, u32 count) {
    for (u32 i = count; i-- > 0;)
        k_stages[i].shutdown(s);
}

/* The stages' init and the occlusion state. An error other than DE_ERR_UNSUPPORTED has shut down
 * what was made; UNSUPPORTED (no shader code for this backend) turns the frame off. */
static de_result init_stages(de__vis_shared *s) {
    for (u32 i = 0; i < DE__VIS_STAGE_COUNT; ++i) {
        if (s->depth_only && i != DE__VIS_STAGE_CULL_INSTANCES &&
            i != DE__VIS_STAGE_CULL_MESHLETS && i != DE__VIS_STAGE_RASTER &&
            i != DE__VIS_STAGE_RASTER_ALPHA)
            continue;
        const de_result r = k_stages[i].init(s);
        if (r == DE_OK)
            continue;
        shutdown_stages(s, i);
        if (r != DE_ERR_UNSUPPORTED)
            return DE_FAIL_WRAP(r, "vis: the %s stage", k_stages[i].name);
        /* No shader code for this backend in this build (or a failed Dev cook): the frame is
         * off. */
        const de_error *e = de_error_last();
        snprintf(s->why, sizeof s->why, "%.250s", e != NULL ? e->message : "no engine shaders");
        s->enabled = false;
        DE_WARN(s->log, "vis: the visibility-buffer frame is off: %s", s->why);
        de_error_clear(); /* the create succeeds */
        break;
    }
    if (s->enabled && !s->depth_only) {
        /* DENG-233: the per-view visibility flags and the HZB debug kernel. */
        const de_result r = de__vis_occlusion_init(s);
        if (r == DE_ERR_UNSUPPORTED) {
            const de_error *e = de_error_last();
            snprintf(s->why, sizeof s->why, "%.250s", e != NULL ? e->message : "no shaders");
            shutdown_stages(s, DE__VIS_STAGE_COUNT);
            s->enabled = false;
            DE_WARN(s->log, "vis: the visibility-buffer frame is off: %s", s->why);
            de_error_clear();
        } else if (r != DE_OK) {
            shutdown_stages(s, DE__VIS_STAGE_COUNT);
            return DE_FAIL_WRAP(r, "vis: occlusion");
        }
    }
    return DE_OK;
}

/* DENG-1265: MSAA edge coverage. A failure leaves it off (one sample, as before). */
static de_result init_msaa(de__vis_shared *s) {
    s->msaa_samples = 1;
    if (s->enabled && !s->depth_only && s->msaa_wanted > 1u) {
        const de_result mr = de__vis_msaa_set_samples(s, s->msaa_wanted);
        if (mr == DE_ERR_OUT_OF_MEMORY)
            return DE_FAIL_WRAP(mr, "vis: MSAA");
        if (mr != DE_OK) {
            const de_error *e = de_error_last();
            DE_WARN(s->log, "vis: MSAA is off: %s", e != NULL ? e->message : "no pipelines");
            de_error_clear();
        }
    }
    return DE_OK;
}

de_result de__vis_shared_create(const de__vis_shared_desc *desc, de__vis_shared **out) {
    if (out != NULL)
        *out = NULL;
    if (desc == NULL || out == NULL || desc->device == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__vis_shared_create: %s",
                       desc == NULL || out == NULL ? "NULL argument" : "no device");
    const de_allocator *a = desc->allocator != NULL ? desc->allocator : de_heap_allocator();
    de__vis_shared *s = DE_NEW(a, de__vis_shared, DE_MEM_RENDER);
    if (s == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__vis_shared_create: no memory");
    memset(s, 0, sizeof *s);
    s->depth_only = desc->depth_only;
    s->renderer = desc->renderer;
    s->material_models = desc->material_models;
    s->dev = desc->device;
    s->alloc = a;
    s->log = de_log_register_category("render", DE_LOG_INFO);
    register_cvars(s);
    s->enabled = true;
    /* DENG-1322: a forward-path renderer leaves the stages' pipelines to de__vis_shared_prepare. */
    s->stages_pending = desc->defer_pipelines && !desc->depth_only;
    s->msaa_wanted = desc->msaa_samples;
    if (!s->stages_pending) {
        const de_result r = init_stages(s);
        if (r != DE_OK) {
            DE_FREE(a, s, sizeof *s);
            return r;
        }
    }
    /* DENG-239: picking (its CPU state also when the frame is off). */
    const de_result pr = s->depth_only ? DE_OK : de__vis_pick_init(s);
    if (pr != DE_OK) {
        if (!s->stages_pending) {
            de__vis_occlusion_shutdown(s);
            if (s->enabled)
                shutdown_stages(s, DE__VIS_STAGE_COUNT);
        }
        DE_FREE(a, s, sizeof *s);
        return DE_FAIL_WRAP(pr, "vis: picking");
    }
    if (!s->stages_pending) {
        const de_result mr = init_msaa(s);
        if (mr != DE_OK) {
            de__vis_pick_shutdown(s);
            de__vis_occlusion_shutdown(s);
            shutdown_stages(s, DE__VIS_STAGE_COUNT);
            DE_FREE(a, s, sizeof *s);
            return mr;
        }
    }
    *out = s;
    return DE_OK;
}

void de__vis_shared_destroy(de__vis_shared *s) {
    if (s == NULL)
        return;
    de__vis_msaa_shutdown(s);      /* DENG-1265 */
    de__vis_pick_shutdown(s);      /* DENG-239 */
    de__vis_occlusion_shutdown(s); /* DENG-233 */
    if (s->enabled && !s->stages_pending)
        shutdown_stages(s, DE__VIS_STAGE_COUNT);
    DE_FREE(s->alloc, s, sizeof *s);
}

de_result de__vis_shared_prepare(de__vis_shared *s) {
    if (s == NULL || !s->stages_pending)
        return DE_OK;
    s->stages_pending = false;
    de_result r = init_stages(s);
    if (r == DE_OK && s->enabled && !s->depth_only)
        r = de__vis_pick_kernel_init(s);
    if (r == DE_OK)
        r = init_msaa(s);
    if (r != DE_OK) {
        /* What init_stages made is shut down; the frame stays off rather than half made. */
        const de_error *e = de_error_last();
        snprintf(s->why, sizeof s->why, "%.250s", e != NULL ? e->message : de_result_str(r));
        s->enabled = false;
        DE_ERROR(s->log, "vis: the visibility-buffer frame is off: %s", s->why);
        de_error_clear();
    }
    return r;
}

/* =================================================================================================
 * One view
 * ============================================================================================== */

/* "vis.depth_clear": the depth starts each frame at 0 (reverse-Z far). */
static void depth_clear_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const de_rg_resource *depth = (const de_rg_resource *)user;
    const de_gpu_attachment a = {
        .texture = de_rg_texture(pass, *depth), .clear = true, .clear_depth = 0.0f, .store = true};
    de_gpu_cmd_begin_render(cmd, NULL, 0, &a);
    de_gpu_cmd_end_render(cmd);
}

static void forward_clear_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const de_rg_resource *color = user;
    de_gpu_attachment attachment = {
        .texture = de_rg_texture(pass, *color), .clear = true, .store = true};
    de_gpu_cmd_begin_render(cmd, &attachment, 1, NULL);
    de_gpu_cmd_end_render(cmd);
}

/* The view's own D32 depth, cleared by "vis.depth_clear" (raster passes draw into it). */
static void create_depth(de_rg *g, de__vis_context *vc) {
    if (vc->width > 0 && vc->height > 0) {
        vc->depth = de_rg_create_texture(
            g, &(de_gpu_texture_desc){.format = DE_FMT_D32_FLOAT,
                                      .width = vc->width,
                                      .height = vc->height,
                                      .usage = DE_USAGE_DEPTH | DE_USAGE_SAMPLED |
                                               DE_USAGE_COPY_SRC, /* tests read it */
                                      .name = "vis.depth"});
        de_rg_resource *user = (de_rg_resource *)de_arena_push(g->arena, sizeof *user, 8);
        if (DE_HANDLE_VALID(vc->depth) && user != NULL) {
            *user = vc->depth;
            de_rg_pass *p =
                de_rg_add_pass(g, "vis.depth_clear", DE_QUEUE_GRAPHICS, depth_clear_execute, user);
            de_rg_write(p, vc->depth, DE_ACCESS_DEPTH_WRITE);
            vc->depth_width = vc->width;
            vc->depth_height = vc->height;
            vc->depth_target = true; /* DENG-234: raster draws into it */
        } else {
            vc->depth = (de_rg_resource){0};
        }
    }
}

/* DENG-233: the view's depth (cleared, or the test's), its HZB and its visibility flags. */
static void prepare_occlusion(de__vis_shared *s, de_rg *g, const de__vis_frame_desc *d,
                              de__vis_context *vc) {
    if (DE_HANDLE_VALID(d->depth_override)) {
        vc->depth = d->depth_override;
        vc->depth_width = d->depth_override_width;
        vc->depth_height = d->depth_override_height;
    } else {
        create_depth(g, vc);
    }
    (void)s;
    de__vis_hzb_prepare(g, vc);
    de__vis_occlusion_prepare(g, vc);
}

/* DENG-303: later stages of this view graph (lighting) find the context. */
static void publish_context(de__vis_shared *s, de_rg *g, de__vis_context *vc) {
    s->frame_context[vc->view_slot] = vc;
    s->frame_context_graph[vc->view_slot] = g;
    s->frame_context_frame[vc->view_slot] = vc->frame_index;
    s->frame_context_view[vc->view_slot] = vc->view;
}

/* An RGBA16F lighting target (the HDR scene colour), cleared by "forward.empty_clear" so the
 * pixels nothing draws are black, as the deferred lighting leaves them. */
static de_result create_lighting_target(de_rg *g, de__vis_context *vc, const char *name) {
    vc->gbuffer[DE__GB_LIGHTING] = de_rg_create_texture(
        g, &(de_gpu_texture_desc){.format = DE_FMT_RGBA16_FLOAT,
                                  .width = vc->width,
                                  .height = vc->height,
                                  .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                           DE_USAGE_STORAGE | DE_USAGE_COPY_SRC,
                                  .name = name});
    de_rg_resource *color = de_arena_push(g->arena, sizeof *color, 8);
    if (!color || !vc->gbuffer[DE__GB_LIGHTING].id)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward-only scene target");
    *color = vc->gbuffer[DE__GB_LIGHTING];
    de_rg_pass *p =
        de_rg_add_pass(g, "forward.empty_clear", DE_QUEUE_GRAPHICS, forward_clear_execute, color);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward-only scene clear");
    de_rg_write(p, *color, DE_ACCESS_RENDER_TARGET);
    return DE_OK;
}

/* DENG-1311: the vis context of a DE_RENDER_PATH_FORWARD view. No cull, raster, classify or
 * resolve pass: the depth and the lighting target are made and cleared, and the culling view is
 * the camera's (as de__vis_cull_instances fills it, without occlusion: there is no HZB). */
static de_result forward_frame(de__vis_shared *s, de_rg *g, de__vis_context *vc,
                               de__vis_context **out) {
    create_depth(g, vc);
    if (!DE_HANDLE_VALID(vc->depth))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: the view depth");
    de__vis_cull_view cv;
    de__vis_cull_view_init(&cv, &(de__vis_cull_camera){.view_proj = vc->view_proj,
                                                       .proj = vc->proj,
                                                       .position = vc->camera_position,
                                                       .height = vc->height,
                                                       .lod_error_px = vc->lod_error_px,
                                                       .lod_bias = vc->lod_bias});
    cv.lod[3] = (f32)vc->forced_lod;
    if (vc->cull_disable)
        cv.flags &= ~(u32)DE__VIS_CULL_FRUSTUM;
    cv.instance_count = vc->instance_count;
    cv.layer_mask = vc->layer_mask;
    cv.hidden_entities = vc->hidden_bindless;
    cv.hidden_count = vc->hidden_count;
    vc->cull = cv;
    DE_TRY(create_lighting_target(g, vc, "forward.lighting"));
    vc->forward_only = true;
    vc->forward_path = true;
    publish_context(s, g, vc);
    if (out != NULL)
        *out = vc;
    return DE_OK;
}

/* DENG-1317: the id of a READY material model in the GPU scene that the forward path cannot shade:
 * a game model (or material graph) that is not the engine's layered model and has no forward hook
 * (de_material_model_set_forward). DE__MATERIAL_MODEL_MAX when every model is supported. */
static u32 forward_unsupported_model(const de__vis_shared *s, const de__vis_frame_desc *d) {
    if (d->gpu_scene == NULL)
        return DE__MATERIAL_MODEL_MAX;
    const u32 hooks =
        s->renderer != NULL ? de_atomic_load_u32(&s->renderer->forward_hooks, memory_order_acquire) : 0u;
    /* The engine's layered model is shaded by the finish tier (a record packed without the model
     * registry, as some fixtures do, lacks the layered flag but is still this model). */
    const u32 layered = s->material_models != NULL
                            ? de__material_models_find(s->material_models, "layered")
                            : DE__MATERIAL_MODEL_MAX;
    const u32 count = de__gpu_scene_table(d->gpu_scene, DE__GS_MATERIALS).count;
    for (u32 i = 0; i < count; ++i) {
        const de__gs_material *m =
            (const de__gs_material *)de__gpu_scene_entry(d->gpu_scene, DE__GS_MATERIALS, i);
        if (m == NULL || (m->flags & DE__GS_MATERIAL_READY) == 0u ||
            m->model < DE__MATERIAL_MODEL_FIRST_GAME || m->model >= DE__MATERIAL_MODEL_MAX)
            continue;
        if ((m->flags & DE__MATERIAL_FLAG_LAYERED) != 0u || m->model == layered || ((hooks >> m->model) & 1u) != 0u)
            continue;
        return m->model;
    }
    return DE__MATERIAL_MODEL_MAX;
}

/* Logs the first fallback only (one line per renderer), and asks the main thread for the
 * deferred pipelines a forward-started renderer has not made. */
static void forward_fallback_note(de__vis_shared *s, u32 model) {
    if (s->renderer == NULL)
        return;
    if (de_atomic_exchange_u32(&s->renderer->forward_fallback, 1u, memory_order_acq_rel) == 0u) {
        const char *name = de__material_models_name(s->material_models, model);
        DE_WARN(s->log,
                "forward: material model \"%s\" (id %u) has no forward shading: views that draw it "
                "use the deferred path (register a forward hook with "
                "de_material_model_set_forward to keep them on the forward path)",
                name != NULL ? name : "?", model);
    }
}

static bool mat_is_zero(const de_mat4 *m) {
    for (u32 i = 0; i < 16; ++i)
        if (m->m[i] != 0.0f)
            return false;
    return true;
}

de_result de__vis_frame_build(de__vis_shared *s, de_rg *g, const de__vis_frame_desc *d,
                              de__vis_context **out) {
    if (out != NULL)
        *out = NULL;
    if (s == NULL || g == NULL || d == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__vis_frame_build: NULL argument");
    if (d->view_slot >= DE__VIEW_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__vis_frame_build: view slot %u", d->view_slot);
    if (!s->enabled)
        return DE_OK;
    if (g->arena == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__vis_frame_build: the graph is not begun");
    de__vis_context *vc = (de__vis_context *)de_arena_push_zero(g->arena, sizeof *vc, 16);
    if (vc == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__vis_frame_build: the frame arena is full");
    vc->shared = s;
    vc->graph = g;
    vc->arena = g->arena;
    vc->gpu_scene = d->gpu_scene;
    vc->hidden = d->hidden;
    vc->excluded_light_mask = d->excluded_light_mask;
    vc->hidden_count = de__view_hidden_count(d->hidden);
    if (vc->hidden_count) {
        if (!d->hidden_buffer.id)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "hidden policy without GPU entity list");
        vc->hidden_entities = de_rg_import_buffer(g, d->hidden_buffer, DE_ACCESS_SHADER_READ);
        vc->hidden_bindless = de_gpu_buffer_bindless(s->dev, d->hidden_buffer);
    }
    vc->view = d->view;
    vc->view_slot = d->view_slot;
    vc->scene_view_slot = d->view_slot;
    vc->view_new = s->views[d->view_slot].id != d->view.id ||
                   s->excluded_light_masks[d->view_slot] != d->excluded_light_mask;
    s->views[d->view_slot] = d->view;
    s->excluded_light_masks[d->view_slot] = d->excluded_light_mask;
    vc->frame_index = d->frame_index;
    vc->time = d->time;
    vc->frames_completed = d->frames_completed;
    vc->width = d->width;
    vc->height = d->height;
    vc->view_matrix = d->view_matrix;
    vc->proj = d->proj;
    vc->unjittered_proj = d->temporal_enabled ? d->unjittered_proj : d->proj;
    vc->temporal_enabled = d->temporal_enabled;
    const de__gs_view *scene_view = de__gpu_scene_entry(d->gpu_scene, DE__GS_VIEWS, d->view_slot);
    if (scene_view && scene_view->viewport.v[0] > 0 && scene_view->viewport.v[1] > 0) {
        vc->raster_history_uv_offset.x =
            (scene_view->jitter.v[0] - scene_view->jitter.v[2]) / scene_view->viewport.v[0];
        vc->raster_history_uv_offset.y =
            (scene_view->jitter.v[1] - scene_view->jitter.v[3]) / scene_view->viewport.v[1];
    }
    vc->view_proj = de_m4_mul(&d->proj, &d->view_matrix);
    vc->prev_view_proj = mat_is_zero(&d->prev_view_proj) ? vc->view_proj : d->prev_view_proj;
    vc->camera_position = d->camera_position;
    vc->origin = d->origin;
    vc->settings = d->settings;
    vc->layer_mask = d->layer_mask != 0 ? d->layer_mask : ~0u;
    vc->output_width = d->output_width != 0 ? d->output_width : d->width;     /* DENG-239 */
    vc->output_height = d->output_height != 0 ? d->output_height : d->height; /* DENG-239 */
    vc->work_capacity_fixed = d->work_capacity_fixed;
    vc->cull_freeze = de_cvar_bool(s->cv_cull_freeze);
    vc->cull_disable = de_cvar_bool(s->cv_cull_disable);
    vc->lod_error_px = (f32)de_cvar_float(s->cv_lod_error_px);
    if (!(vc->lod_error_px > 0.0f))
        vc->lod_error_px = 1.0f;
    vc->lod_bias = (i32)de_cvar_int(s->cv_lod_bias);
    vc->forced_lod = d->display.force_mesh_lod ? d->display.mesh_lod + 1u : 0u;
    vc->render_mode = d->display.mode;

    const bool participants = s->renderer && s->renderer->forward_participant_count != 0;
    if (d->gpu_scene != NULL) {
        const de__gpu_scene_table_info ti = de__gpu_scene_table(d->gpu_scene, DE__GS_INSTANCES);
        vc->instance_count = ti.count;
        vc->scene_views_bindless = de__gpu_scene_table(d->gpu_scene, DE__GS_VIEWS).bindless;
        vc->scene_views = de__gpu_scene_import(d->gpu_scene, g, DE__GS_VIEWS);
        if (vc->instance_count > 0) {
            vc->scene_instances = de__gpu_scene_import(d->gpu_scene, g, DE__GS_INSTANCES);
            vc->scene_meshes = de__gpu_scene_import(d->gpu_scene, g, DE__GS_MESHES);
            vc->scene_materials = de__gpu_scene_import(d->gpu_scene, g, DE__GS_MATERIALS);
            /* DENG-237: classification reads the table's entries */
            vc->scene_material_count = de__gpu_scene_table(d->gpu_scene, DE__GS_MATERIALS).count;
            vc->scene_views = de__gpu_scene_import(d->gpu_scene, g, DE__GS_VIEWS);
        }
    }

    /* DENG-1311: a forward view skips every vis-buffer pass. Its depth is cleared here and
     * filled by "forward.depth"; the opaque pass culls on the CPU with the camera's frustum, so
     * the culling view is filled here instead of by the instance cull. A test's depth override
     * keeps the deferred path (the override is the vis frame's own test hook). */
    bool forward_path = vc->settings != NULL &&
                              vc->settings->render_path == DE_RENDER_PATH_FORWARD &&
                              !DE_HANDLE_VALID(d->depth_override) && vc->scene_views.id &&
                              (vc->instance_count > 0 || participants);
    /* DENG-1317: a material model the forward path cannot shade (a game model without a forward
     * hook) sends the view down the deferred path, whose resolve runs the model's own kernel. */
    if (forward_path) {
        const u32 model = forward_unsupported_model(s, d);
        if (model < DE__MATERIAL_MODEL_MAX) {
            forward_fallback_note(s, model);
            forward_path = false;
        }
    }
    if (forward_path)
        return forward_frame(s, g, vc, out);
    /* DENG-1322: the renderer prepares these before a deferred view's first frame (main thread);
     * this is the net for a caller that did not. */
    if (s->stages_pending) {
        (void)de__vis_shared_prepare(s);
        if (!s->enabled)
            return DE_FAIL(DE_ERR_UNSUPPORTED, "vis: the frame is off: %s", s->why);
    }

    /* DENG-233: the depth, the HZB and the visibility flags of a view that culls. */
    if (vc->instance_count > 0 || participants)
        prepare_occlusion(s, g, d, vc);

    de__vis_cull_instances(g, vc, DE__VIS_PHASE_1);
    de__vis_cull_meshlets(g, vc, DE__VIS_PHASE_1);
    de__vis_raster(g, vc, DE__VIS_PHASE_1);
    de__vis_raster_alpha(g, vc, DE__VIS_PHASE_1); /* DENG-236: before the HZB (cutout occluders) */
    de__vis_hzb_build(g, vc);
    de__vis_cull_instances(g, vc, DE__VIS_PHASE_2);
    de__vis_cull_meshlets(g, vc, DE__VIS_PHASE_2);
    de__vis_raster(g, vc, DE__VIS_PHASE_2);
    de__vis_raster_alpha(g, vc, DE__VIS_PHASE_2);
    de__vis_pick(g, vc); /* DENG-239: reads this frame's vis IDs and visible list */
    de__vis_classify(g, vc);
    de__vis_resolve(g, vc);
    de__vis_msaa(g, vc); /* DENG-1265: MSAA edge coverage (off at one sample) */
    if (participants && !vc->gbuffer[DE__GB_LIGHTING].id && vc->depth.id && vc->scene_views.id) {
        vc->forward_only = true;
        DE_TRY(create_lighting_target(g, vc, "forward.empty_scene"));
    }
    publish_context(s, g, vc);
    if (out != NULL)
        *out = vc;
    return DE_OK;
}

de__vis_context *de__vis_frame_context(const de__vis_shared *s, de_view view, const de_rg *g,
                                       u64 frame_index) {
    if (s == NULL || g == NULL)
        return NULL;
    /* Compare the keys, never the context: an old frame's arena memory is reused. */
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        if (s->frame_context[i] != NULL && s->frame_context_graph[i] == g &&
            s->frame_context_frame[i] == frame_index && s->frame_context_view[i].id == view.id)
            return s->frame_context[i];
    return NULL;
}

/* =================================================================================================
 * The renderer's view stage
 * ============================================================================================== */

static void vis_frame_stage(de__view_frame *vf, void *user) {
    de__vis_shared *s = (de__vis_shared *)user;
    de_renderer *r = vf->renderer;
    if (!s->enabled || r->gpu_scene == NULL)
        return;
    de__vis_frame_desc d = {.gpu_scene = r->gpu_scene,
                            .view = vf->view,
                            .view_slot = (vf->view.id & 0xFFu) - 1u, /* views.c: slot + 1 */
                            .frame_index = vf->frame_index,
                            .time = (f32)((f64)(de_time_now_ns() - r->start_ns) * 1e-9),                            .frames_completed = de_gpu_fence_value(r->dev, r->frame_fence),
                            .width = vf->width,
                            .height = vf->height,
                            .view_matrix = vf->view_matrix,
                            .proj = vf->proj,
                            .prev_view_proj = vf->prev_view_proj,
                            .settings = vf->settings,
                            .layer_mask = vf->layer_mask, /* DENG-239 */
                            .hidden = vf->hidden,
                            .hidden_buffer = vf->hidden_buffer,
                            .excluded_light_mask = vf->excluded_light_mask,
                            .display = vf->display,
                            .output_width = vf->viewport_px[2], /* DENG-239: pick coordinates */
                            .output_height = vf->viewport_px[3],
                            .unjittered_proj = vf->unjittered_proj,
                            .temporal_enabled = vf->temporal_enabled};
    if (vf->camera != NULL)
        d.camera_position = vf->camera->offset;
    if (vf->world != NULL)
        d.origin = vf->world->origin;
    de__vis_context *vc = NULL;
    const de_result res = de__vis_frame_build(s, vf->graph, &d, &vc);
    if (res != DE_OK) {
        const de_error *e = de_error_last();
        DE_ERROR(s->log, "vis: view \"%s\": %s", vf->name,
                 e != NULL ? e->message : de_result_str(res));
    }
    /* de_render_stats.instances_visible: the sum over this frame's views of what each read
     * back (one to a few frames late). */
    if (!s->stats_any || s->stats_frame != vf->frame_index) {
        s->stats_any = true;
        s->stats_frame = vf->frame_index;
        r->stats.instances_visible = 0;
    }
    if (vc != NULL && vc->stats.valid)
        r->stats.instances_visible += vc->stats.instances_visible;
    /* r.hzb_debug (DENG-233): the view shows one HZB mip instead of its colour. */
    const i64 mip = DE_HANDLE_VALID(s->cv_hzb_debug) ? de_cvar_int(s->cv_hzb_debug) : -1;
    if (vc != NULL && mip >= 0) {
        const de_rg_resource dbg = de__vis_hzb_debug(vf->graph, vc, (u32)mip);
        if (DE_HANDLE_VALID(dbg)) {
            vf->color = dbg;
            vf->color_format = DE_FMT_RGBA16_FLOAT;
        }
    }
}

de_result de__vis_frame_create(de_renderer *r, struct de__vis_shared **out) {
    *out = NULL;
    de__vis_shared *s = NULL;
    de_result res =
        de__vis_shared_create(&(de__vis_shared_desc){.device = r->dev,
                                                     .allocator = r->alloc,
                                                     .renderer = r,
                                                     .material_models = r->material_models,
                                                     .msaa_samples = r->msaa_samples,
                                                     .defer_pipelines = r->prewarm_forward},
                              &s);
    if (res != DE_OK)
        return res;
    res = de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, DE__VIS_FRAME_ORDER, "vis.frame",
                                  vis_frame_stage, s);
    if (res == DE_OK) /* DENG-1265: a no-op unless the coverage pass ran */
        res = de__vis_msaa_register(r, s);
    if (res != DE_OK) {
        de__vis_shared_destroy(s);
        return res;
    }
    *out = s;
    return DE_OK;
}

void de__vis_frame_destroy(de_renderer *r, struct de__vis_shared *s) {
    (void)r; /* the stage list goes with the views */
    de__vis_shared_destroy(s);
}

void de__vis_shadow_abort(de__vis_shared *s, u32 slot, u64 frame) {
    if (!s || !s->depth_only)
        return;
    de__vis_cull_instances_abort(s, slot, frame);
    de__vis_cull_meshlets_abort(s, slot, frame);
    de__vis_raster_compute_abort(s, slot, frame);
    de__vis_raster_alpha_abort(s, slot, frame);
}
