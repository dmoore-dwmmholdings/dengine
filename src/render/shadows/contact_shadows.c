#include "render/shadows/contact_internal.h"
#include "render/renderer_internal.h"
#include "render/graph/rg_internal.h"
#include "render/passes/vis/gbuffer.h"
#include "render/view_hidden.h"
#include <math.h>
#include <string.h>

static f32 brightness(const DeLight *l) {
    f32 intensity = l->intensity;
    if (l->kind == DE_LIGHT_POINT)
        intensity = de__light_point_candela(intensity);
    else if (l->kind == DE_LIGHT_SPOT)
        intensity = de__light_spot_candela(intensity, l->spot_outer);
    else if (l->kind == DE_LIGHT_RECT)
        intensity *= l->area_size.x * l->area_size.y;
    else if (l->kind == DE_LIGHT_DISK)
        intensity *= 3.14159265358979323846f * l->area_size.x * l->area_size.x * .25f;
    return intensity * fmaxf(l->color.x, fmaxf(l->color.y, l->color.z));
}
static de__contact_light record(const de__rw_lights *w, u32 i, u32 channel, f32 cutoff) {
    const DeLight *l = &w->light[i];
    const de_affine *t = &w->transform[i];
    de_vec3 d = de_v3_normalize_safe((de_vec3){-t->m[6], -t->m[7], -t->m[8]}, (de_vec3){0, 0, -1});
    return (de__contact_light){
        .entity = {(u32)w->entity[i], (u32)(w->entity[i] >> 32)},
        .kind = (u32)l->kind,
        .channel = channel,
        .position_range = {t->m[9], t->m[10], t->m[11], de__atlas_light_range(l, cutoff)},
        .direction_radius = {d.x, d.y, d.z, l->source_radius},
        .length = l->contact_shadows && l->contact_shadow_length > 0.f &&
                          isfinite(l->contact_shadow_length)
                      ? l->contact_shadow_length
                      : 0.f,
        .thickness = l->contact_shadows && l->contact_shadow_thickness > 0.f &&
                             isfinite(l->contact_shadow_thickness)
                         ? l->contact_shadow_thickness
                         : 0.f,
        .enabled = l->contact_shadows ? 1.f : 0.f};
}
void de__contact_select(const de__rw_lights *w, u64 directional, u32 max_locals, f32 cutoff,
                        de__contact_metadata *out) {
    de__contact_select_view(w, directional, max_locals, cutoff, 0, NULL, out);
}
void de__contact_select_view(const de__rw_lights *w, u64 directional, u32 max_locals, f32 cutoff,
                             u32 excluded_light_mask, const de__view_hidden *hidden,
                             de__contact_metadata *out) {
    de__contact_select_ex(w, directional, max_locals, cutoff, excluded_light_mask, hidden, false,
                          out);
}
void de__contact_select_ex(const de__rw_lights *w, u64 directional, u32 max_locals, f32 cutoff,
                           u32 excluded_light_mask, const de__view_hidden *hidden,
                           bool only_enabled, de__contact_metadata *out) {
    memset(out, 0, sizeof *out);
    if (!w)
        return;
    if (max_locals > 4u)
        max_locals = 4u;
    u32 selected[4] = {0}, count = 0;
    f32 scores[4] = {0};
    bool enabled_at[4] = {false};
    for (u32 i = 0; i < w->count; ++i) {
        const DeLight *l = &w->light[i];
        if (!w->entity[i] || !l->cast_shadows || !(l->intensity > 0.f) || !isfinite(l->intensity) ||
            !de__light_in_view(l, excluded_light_mask) ||
            de__view_hidden_contains(hidden, w->entity[i]))
            continue;
        if (only_enabled && !l->contact_shadows)
            continue;
        if (l->kind == DE_LIGHT_DIRECTIONAL) {
            if (directional && w->entity[i] == directional) {
                out->light[0] = record(w, i, 0, cutoff);
                out->header[3] = 1;
            }
            continue;
        }
        if (l->kind > DE_LIGHT_DISK || !max_locals)
            continue;
        const f32 score = brightness(l);
        if (!(score > 0.f) || !isfinite(score))
            continue;
        const bool enabled = l->contact_shadows;
        u32 at = 0;
        while (at < count &&
               (enabled_at[at] > enabled ||
                (enabled_at[at] == enabled &&
                 (scores[at] > score ||
                  (scores[at] == score && w->entity[selected[at]] < w->entity[i])))))
            ++at;
        if (at >= max_locals)
            continue;
        if (count < max_locals)
            ++count;
        for (u32 j = count - 1u; j > at; --j) {
            selected[j] = selected[j - 1u];
            scores[j] = scores[j - 1u];
            enabled_at[j] = enabled_at[j - 1u];
        }
        selected[at] = i;
        scores[at] = score;
        enabled_at[at] = enabled;
    }
    out->header[2] = count;
    for (u32 i = 0; i < count; ++i)
        out->light[i + 1u] = record(w, selected[i], i, cutoff);
}

/* DENG-1284: everything the trace depends on besides the scene's instances. Zero-filled before it
 * is set, so a memcmp compares it. */
typedef struct contact_key {
    de_mat4 view, proj, view_proj;
    de_vec2 jitter;
    u32 width, height, steps, layer_mask, excluded_light_mask, hidden_count;
    f32 length, thickness, normal_bias, reserved;
    u64 hidden_hash;
    de__contact_metadata lights; /* header[0..1] (texture ids) cleared */
} contact_key;
#define CONTACT_RETIRED 8u
typedef struct contact_view {
    de_view view;
    de_gpu_buffer buffer[DE__VIS_FRAME_RING];
    de__contact_metadata *mapped[DE__VIS_FRAME_RING];
    u64 frame[DE__VIS_FRAME_RING], pending_frame;
    bool live[DE__VIS_FRAME_RING];
    const de_rg *pending;
    de__contact_info info;
    /* DENG-1284: the persistent result (replaces per-frame transients) and the inputs it was traced
     * with. `valid` is set by complete() only after a frame that built the result ran. */
    de_gpu_texture directional, local;
    u32 tex_width, tex_height, access;
    bool valid, pending_reuse;
    u32 stable, pending_stable;
    u64 key_frame, key_world_frame, pending_world_frame;
    contact_key key, pending_key;
    de_gpu_texture retired[CONTACT_RETIRED];
    u64 retired_frame[CONTACT_RETIRED];
} contact_view;
struct de__contact {
    de_gpu_device *dev;
    const de_allocator *alloc;
    de__vis_shared *vis;
    de_renderer *renderer;
    de__vis_kernel kernel;
    bool pending; /**< DENG-1342: the kernel is not made yet */
    de_cvar length, steps, locals, thickness, settle;
    contact_view views[DE__VIEW_MAX];
};
typedef struct contact_pass {
    de__contact *s;
    contact_view *v;
    de__contact_params pc;
    de_rg_resource depth, normal, records, packed, directional, local;
    u32 ring;
    bool publish;
} contact_pass;
static void execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    contact_pass *p = user;
    de__contact_params pc = p->pc;
    if (p->publish) {
        de_gpu_texture d = de_rg_texture(pass, p->directional), l = de_rg_texture(pass, p->local);
        de_gpu_buffer b = de_rg_buffer(pass, p->packed);
        de_gpu_cmd_copy_buffer_to_texture(cmd, d, 0, 0, b, 0, pc.pitch);
        de_gpu_cmd_copy_buffer_to_texture(cmd, l, 0, 0, b, pc.local_offset, pc.pitch);
        return;
    }
    pc.depth = de_gpu_texture_bindless(p->s->dev, de_rg_texture(pass, p->depth), 0, false);
    pc.normal = de_gpu_texture_bindless(p->s->dev, de_rg_texture(pass, p->normal), 0, false);
    pc.records = de_gpu_buffer_bindless(p->s->dev, de_rg_buffer(pass, p->records));
    pc.packed = de_gpu_buffer_bindless(p->s->dev, de_rg_buffer(pass, p->packed));
    de_gpu_cmd_set_pipeline(cmd, p->s->kernel.pipeline);
    de_gpu_cmd_push_constants(cmd, &pc, sizeof pc);
    de_gpu_cmd_dispatch(cmd, (pc.width + 7u) / 8u, (pc.height + 7u) / 8u, 1);
}
static void release(de__contact *s, contact_view *v) {
    for (u32 i = 0; i < DE__VIS_FRAME_RING; ++i)
        de_gpu_buffer_destroy(s->dev, v->buffer[i]);
    de_gpu_texture_destroy(s->dev, v->directional);
    de_gpu_texture_destroy(s->dev, v->local);
    for (u32 i = 0; i < CONTACT_RETIRED; ++i)
        de_gpu_texture_destroy(s->dev, v->retired[i]);
    memset(v, 0, sizeof *v);
}
static void retire(de__contact *s, contact_view *v, de_gpu_texture t, u64 frame) {
    if (!t.id)
        return;
    u32 oldest = 0;
    for (u32 i = 0; i < CONTACT_RETIRED; ++i) {
        if (!v->retired[i].id) {
            v->retired[i] = t;
            v->retired_frame[i] = frame;
            return;
        }
        if (v->retired_frame[i] < v->retired_frame[oldest])
            oldest = i;
    }
    de_gpu_texture_destroy(s->dev, v->retired[oldest]);
    v->retired[oldest] = t;
    v->retired_frame[oldest] = frame;
}
/* The persistent result textures for `width` x `height`; the old ones are retired until the GPU is
 * done with the frames that may use them. */
static bool reserve(de__contact *s, contact_view *v, u32 width, u32 height, u64 frame,
                    u64 completed) {
    for (u32 i = 0; i < CONTACT_RETIRED; ++i)
        if (v->retired[i].id && v->retired_frame[i] <= completed) {
            de_gpu_texture_destroy(s->dev, v->retired[i]);
            v->retired[i] = (de_gpu_texture){0};
        }
    if (v->directional.id && v->tex_width == width && v->tex_height == height)
        return true;
    de_gpu_texture_desc td = {.width = width,
                              .height = height,
                              .format = DE_FMT_RGBA16_FLOAT,
                              .usage = DE_USAGE_SAMPLED | DE_USAGE_COPY_DST | DE_USAGE_COPY_SRC,
                              .name = "contact.directional"};
    de_gpu_texture d = de_gpu_texture_create(s->dev, &td);
    td.name = "contact.local";
    de_gpu_texture l = de_gpu_texture_create(s->dev, &td);
    if (!d.id || !l.id) {
        de_gpu_texture_destroy(s->dev, d);
        de_gpu_texture_destroy(s->dev, l);
        return false;
    }
    retire(s, v, v->directional, frame);
    retire(s, v, v->local, frame);
    v->directional = d;
    v->local = l;
    v->tex_width = width;
    v->tex_height = height;
    v->access = DE_ACCESS_NONE;
    v->valid = false;
    return true;
}
de_result de__contact_build(de__contact *s, const de__view_frame *vf, const de__vis_context *vc,
                            const de__contact_config *config, u64 directional,
                            de__lighting_inputs *inputs) {
    if (!s || !vf || !vf->view.id || !vf->graph || !vf->settings || !inputs)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "contact build arguments");
    u32 slot = (vf->view.id & 255u) - 1u;
    if (slot >= DE__VIEW_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "contact view slot");
    contact_view *v = &s->views[slot];
    if (v->pending)
        return DE_FAIL(DE_ERR_BUSY, "contact graph pending");
    if (v->view.id && v->view.id != vf->view.id)
        release(s, v);
    v->view = vf->view;
    const bool was_valid = v->valid;
    v->valid = false; /* complete() sets it again after a frame that built the result */
    v->pending_reuse = false;
    memset(&v->info, 0, sizeof v->info);
    de__contact_config cfg = config ? *config
                                    : (de__contact_config){.length = .3f,
                                                           .thickness = .025f,
                                                           .normal_bias = .001f,
                                                           .steps = 16u,
                                                           .max_locals = 4u,
                                                           .settle_frames = 100u};
    if (vf->settings->shadows == DE_QUALITY_OFF || vf->probe_capture ||
        (vf->settings->disabled_passes & DE_RENDER_PASS_OFF_CONTACT_SHADOWS))
        return DE_OK;
    /* DENG-1270: lights that opt in (DeLight.contact_shadows) get contact shadows even while the
     * global length is 0; then only they are selected, with the default 0.3 m global length. */
    bool only_enabled = false;
    if (cfg.length == 0.f) {
        if (!vf->world)
            return DE_OK;
        const de__rw_lights *w = &vf->world->lights;
        for (u32 i = 0; i < w->count && !only_enabled; ++i)
            only_enabled = w->entity[i] && w->light[i].contact_shadows;
        if (!only_enabled)
            return DE_OK;
        cfg.length = .3f;
    }
    if (!isfinite(cfg.length) || cfg.length < 0.f || !isfinite(cfg.thickness) ||
        cfg.thickness <= 0.f || !isfinite(cfg.normal_bias) || cfg.normal_bias < 0.f ||
        cfg.steps < 1u || cfg.steps > 64u || cfg.max_locals > 4u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "contact configuration");
    if (!vc || !vc->depth.id || !vc->gbuffer[DE__GB1].id || !vf->world || !vf->width || !vf->height)
        return DE_OK;
    DE_TRY(de__contact_pipelines(s)); /* the net for a caller that did not prepare the renderer */
    if (!s->kernel.pipeline.id)
        return DE_FAIL(DE_ERR_INTERNAL, "contact kernel unavailable");
    de__contact_metadata data;
    de_cvar cutoff = de_cvar_find("r.light_cutoff_lux");
    de__contact_select_ex(&vf->world->lights, directional, cfg.max_locals,
                          cutoff.id ? (f32)de_cvar_float(cutoff) : .05f, vf->excluded_light_mask,
                          vf->hidden, only_enabled, &data);
    if (!data.header[2] && !data.header[3])
        return DE_OK;
    const u32 ring = (u32)(vf->frame_index % DE__VIS_FRAME_RING);
    if (v->live[ring] && v->frame[ring] >= vc->frames_completed)
        return DE_FAIL(DE_ERR_BUSY, "contact metadata in flight");
    if (!v->buffer[ring].id) {
        v->buffer[ring] =
            de_gpu_buffer_create(s->dev, &(de_gpu_buffer_desc){.size = sizeof data,
                                                               /* DENG-1366: no stride: every
                                                                * reader uses de_bytes (raw). */
                                                               .memory = DE_MEM_UPLOAD,
                                                               .usage = DE_USAGE_STORAGE,
                                                               .name = "contact.metadata"});
        if (!v->buffer[ring].id ||
            !(v->mapped[ring] = de_gpu_buffer_map(s->dev, v->buffer[ring]))) {
            de_gpu_buffer_destroy(s->dev, v->buffer[ring]);
            v->buffer[ring] = (de_gpu_buffer){0};
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact metadata");
        }
    }
    if (!reserve(s, v, vf->width, vf->height, vf->frame_index, vc->frames_completed))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact result textures");
    /* DENG-1284: reuse last frame's result when nothing the trace reads changed. The noise phase
     * of that frame stays fixed, so a static image is stable. Any change, a skipped frame, a
     * rebase, skinned or faded instances (they can move without a dirty slot), or a failed frame
     * traces again; a traced frame is the same as before this cache. */
    contact_key key;
    memset(&key, 0, sizeof key);
    key.view = vf->view_matrix;
    key.proj = vf->proj;
    key.view_proj = vf->view_proj;
    key.jitter = vf->jitter;
    key.width = vf->width;
    key.height = vf->height;
    key.steps = cfg.steps;
    key.layer_mask = vf->layer_mask;
    key.excluded_light_mask = vf->excluded_light_mask;
    key.length = cfg.length;
    key.thickness = cfg.thickness;
    key.normal_bias = cfg.normal_bias;
    if (vf->hidden) {
        key.hidden_count = de__view_hidden_count(vf->hidden);
        key.hidden_hash = de__view_hidden_hash(vf->hidden);
    }
    key.lights = data;
    key.lights.header[0] = key.lights.header[1] = 0;
    const de__render_world_frame *wf = vf->world;
    const bool scene_static = !wf->origin_changed && wf->dirty_instance_count == 0 &&
                              wf->removed_instance_count == 0 && wf->skin_count == 0 &&
                              wf->instances.faded == 0;
    const bool same = was_valid && scene_static && v->access == DE_ACCESS_SHADER_READ &&
                       v->key_frame + 1u == vf->frame_index &&
                       v->key_world_frame + 1u == wf->frame &&
                       memcmp(&key, &v->key, sizeof key) == 0;
    const bool reuse = same && v->stable >= cfg.settle_frames;
    v->pending_stable = same ? (v->stable < cfg.settle_frames ? v->stable + 1u : v->stable) : 0u;
    v->pending_key = key;
    v->pending_world_frame = wf->frame;
    v->pending_reuse = reuse;
    data.header[0] = de_gpu_texture_bindless(s->dev, v->directional, 0, false);
    data.header[1] = de_gpu_texture_bindless(s->dev, v->local, 0, false);
    memcpy(v->mapped[ring], &data, sizeof data);
    v->info.metadata = data;
    v->info.steps = cfg.steps;
    v->info.directional = v->directional;
    v->info.local = v->local;
    v->info.reused = reuse;
    v->pending = vf->graph;
    v->pending_frame = vf->frame_index;
    de_rg *g = vf->graph;
    if (reuse) {
        de_rg_resource records = de_rg_import_buffer(g, v->buffer[ring], DE_ACCESS_SHADER_READ);
        de_rg_resource d = de_rg_import_texture(g, v->directional, DE_ACCESS_SHADER_READ);
        de_rg_resource l = de_rg_import_texture(g, v->local, DE_ACCESS_SHADER_READ);
        if (!d.id || !l.id || !records.id)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact graph resources");
        inputs->contact_records = records;
        inputs->contact_shadows = d;
        inputs->contact_local = l;
        return DE_OK;
    }
    const u64 pitch = ((u64)vf->width * 8u + 255u) & ~(u64)255u;
    const u64 offset = (pitch * vf->height + 511u) & ~(u64)511u;
    if (pitch > UINT32_MAX || offset > UINT32_MAX || offset + pitch * vf->height > UINT32_MAX)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "contact output extent");
    contact_pass *p = de_arena_push_zero(g->arena, 2 * sizeof *p, 16);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact graph parameters");
    de_rg_resource d = de_rg_import_texture(g, v->directional, v->access);
    de_rg_resource l = de_rg_import_texture(g, v->local, v->access);
    de_rg_resource packed =
        de_rg_create_buffer(g, &(de_gpu_buffer_desc){.size = offset + pitch * vf->height,
                                                     .stride = 4,
                                                     .memory = DE_MEM_GPU_ONLY,
                                                     .usage = DE_USAGE_STORAGE | DE_USAGE_COPY_SRC,
                                                     .name = "contact.packed"});
    de_rg_resource records = de_rg_import_buffer(g, v->buffer[ring], DE_ACCESS_SHADER_READ);
    if (!d.id || !l.id || !packed.id || !records.id)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact graph resources");
    p[0] = (contact_pass){.s = s,
                          .v = v,
                          .ring = ring,
                          .depth = vc->depth,
                          .normal = vc->gbuffer[DE__GB1],
                          .records = records,
                          .packed = packed,
                          .directional = d,
                          .local = l,
                          .pc = {.scene = vc->scene_views_bindless,
                                 .slot = vc->scene_view_slot,
                                 .width = vf->width,
                                 .height = vf->height,
                                 .pitch = (u32)pitch,
                                 .local_offset = (u32)offset,
                                 .steps = cfg.steps,
                                 .frame = (u32)vf->frame_index,
                                 .length = cfg.length,
                                 .thickness = cfg.thickness,
                                 .normal_bias = cfg.normal_bias}};
    p[1] = p[0];
    p[1].publish = true;
    de_rg_pass *pass = de_rg_add_pass(g, "contact.trace", DE_QUEUE_GRAPHICS, execute, &p[0]);
    if (!pass)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact trace pass");
    de_rg_read(pass, vc->scene_views, DE_ACCESS_SHADER_READ);
    de_rg_read(pass, vc->depth, DE_ACCESS_SHADER_READ);
    de_rg_read(pass, vc->gbuffer[DE__GB1], DE_ACCESS_SHADER_READ);
    de_rg_read(pass, records, DE_ACCESS_SHADER_READ);
    de_rg_write(pass, packed, DE_ACCESS_SHADER_WRITE);
    pass = de_rg_add_pass(g, "contact.publish", DE_QUEUE_GRAPHICS, execute, &p[1]);
    if (!pass)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact publish pass");
    de_rg_read(pass, packed, DE_ACCESS_COPY_SRC);
    de_rg_write(pass, d, DE_ACCESS_COPY_DST);
    de_rg_write(pass, l, DE_ACCESS_COPY_DST);
    de_rg_export(g, d, DE_ACCESS_SHADER_READ);
    de_rg_export(g, l, DE_ACCESS_SHADER_READ);
    inputs->contact_records = records;
    inputs->contact_shadows = d;
    inputs->contact_local = l;
    return DE_OK;
}
static void stage(de__view_frame *vf, void *user) {
    de__contact *s = user;
    if (!s->vis->enabled)
        return;
    u32 slot = (vf->view.id & 255u) - 1u;
    de__lighting_inputs *inputs = de__lighting_view_inputs(de__views_lighting(s->renderer), slot);
    u64 directional = 0;
    de__csm_info csm;
    if (inputs && inputs->shadow_records.id && de__csm_get(s->renderer->csm, vf->view, &csm) &&
        csm.lights)
        directional = (u64)csm.data[1].identity[0] | ((u64)csm.data[1].identity[1] << 32);
    de__contact_config cfg = {.length = (f32)de_cvar_float(s->length),
                              .thickness = (f32)de_cvar_float(s->thickness),
                              .normal_bias = .001f,
                              .steps = (u32)de_cvar_int(s->steps),
                              .max_locals = (u32)de_cvar_int(s->locals),
                              .settle_frames = (u32)de_cvar_int(s->settle)};
    const de__vis_context *vc = de__vis_frame_context(s->vis, vf->view, vf->graph, vf->frame_index);
    if (de__contact_build(s, vf, vc, &cfg, directional, inputs) != DE_OK)
        ++vf->graph->error_count;
}
static de_result contact_kernel(de__contact *s) {
    const char *entry = "cs_contact_shadows";
    const u32 group[3] = {8, 8, 1};
    de__engine_shader_code code;
    de_result result = de__vis_shader_load(s->vis, "contact_shadows", &entry, 1, &code);
    if (result == DE_OK) {
        result = de__vis_kernel_create(s->vis, &code, 0, entry, group, sizeof(de__contact_params),
                                       &s->kernel);
        de__engine_shader_code_free(&code);
    }
    return result;
}

/* DENG-1342: makes the kernel a forward-path create left out. A no-op once made. */
de_result de__contact_pipelines(de__contact *s) {
    if (!s || !s->pending)
        return DE_OK;
    s->pending = false;
    return contact_kernel(s);
}

de_result de__contact_create_ex(de_gpu_device *dev, const de_allocator *alloc, de__vis_shared *vis,
                                de__contact **out) {
    if (!dev || !alloc || !vis || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "contact create arguments");
    *out = NULL;
    de__contact *s = DE_NEW(alloc, de__contact, DE_MEM_RENDER);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "contact state");
    memset(s, 0, sizeof *s);
    s->dev = dev;
    s->alloc = alloc;
    s->vis = vis;
    /* DENG-1342: a forward-path renderer (the vis stages are pending) makes the kernel late. */
    if (vis->enabled && vis->stages_pending) {
        s->pending = true;
    } else if (vis->enabled) {
        const de_result result = contact_kernel(s);
        if (result != DE_OK) {
            de__contact_destroy(s);
            return result;
        }
    }
    *out = s;
    return DE_OK;
}
de_result de__contact_create(de_renderer *r, de__contact **out) {
    DE_TRY(de__contact_create_ex(r->dev, r->alloc, de__views_vis(r), out));
    de__contact *s = *out;
    s->renderer = r;
    s->length = de_cvar_register(&(de_cvar_desc){.name = "r.contact_shadow_length",
                                                 .type = DE_CVAR_FLOAT,
                                                 .default_number = .3,
                                                 .min = 0,
                                                 .max = 10});
    s->steps = de_cvar_register(&(de_cvar_desc){.name = "r.contact_shadow_steps",
                                                .type = DE_CVAR_INT,
                                                .default_number = 16,
                                                .min = 1,
                                                .max = 64});
    s->locals = de_cvar_register(&(de_cvar_desc){.name = "r.contact_shadow_local_lights",
                                                 .type = DE_CVAR_INT,
                                                 .default_number = 4,
                                                 .min = 0,
                                                 .max = 4});
    s->thickness = de_cvar_register(&(de_cvar_desc){.name = "r.contact_shadow_thickness",
                                                    .type = DE_CVAR_FLOAT,
                                                    .default_number = .025,
                                                    .min = .0001,
                                                    .max = 1});
    /* DENG-1284: the 96-frame golden scenes stay under it; Playfoil's static table passes it
     * after under two seconds. */
    s->settle = de_cvar_register(&(de_cvar_desc){.name = "r.contact_shadow_settle_frames",
                                                 .type = DE_CVAR_INT,
                                                 .default_number = 100,
                                                 .min = 0,
                                                 .max = 100000});
    de_result result = de__view_register_stage(r, DE__VIEW_SLOT_LIGHTING, -31, "contact", stage, s);
    if (result != DE_OK) {
        de__contact_destroy(s);
        *out = NULL;
    }
    return result;
}
void de__contact_complete(de__contact *s, de_view view, const de_rg *graph, bool attempted) {
    u32 slot = (view.id & 255u) - 1u;
    if (!s || slot >= DE__VIEW_MAX)
        return;
    contact_view *v = &s->views[slot];
    if (v->view.id != view.id || v->pending != graph)
        return;
    if (attempted) {
        u32 ring = (u32)(v->pending_frame % DE__VIS_FRAME_RING);
        v->live[ring] = true;
        v->frame[ring] = v->pending_frame;
        v->access = DE_ACCESS_SHADER_READ;
        v->valid = true;
        v->stable = v->pending_stable;
        v->key = v->pending_key;
        v->key_frame = v->pending_frame;
        v->key_world_frame = v->pending_world_frame;
    } else {
        v->access = DE_ACCESS_NONE;
        v->valid = false;
    }
    v->pending = NULL;
}
bool de__contact_get(const de__contact *s, de_view view, de__contact_info *out) {
    u32 slot = (view.id & 255u) - 1u;
    if (!s || !out || slot >= DE__VIEW_MAX || s->views[slot].view.id != view.id)
        return false;
    *out = s->views[slot].info;
    return true;
}
void de__contact_destroy(de__contact *s) {
    if (!s)
        return;
    if (s->renderer)
        de__view_unregister_stage(s->renderer, stage, s);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        release(s, &s->views[i]);
    de__vis_kernel_destroy(s->vis, &s->kernel);
    DE_FREE(s->alloc, s, sizeof *s);
}
