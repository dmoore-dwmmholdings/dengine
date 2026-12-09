/* material_2d.c: 2D materials and the screen-space quad pass (DENG-985). See material_2d.h. */
#include "render/sprite/material_2d.h"
#include "render/renderer_internal.h"
#include "render/shaders/engine_shaders.h"
#include "render/world/render_world.h"
#include <dengine/de_shader.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define R2D_DEFAULT_SLOT DE_MATERIAL_2D_MAX /* the built-in material of draws with material 0 */
#define R2D_MAX_PASSES   (2u * DE_RENDER_2D_MAX_BATCHES + 16u)
#define R2D_NAME_BYTES   48u

typedef struct r2d_material {
    char name[R2D_NAME_BYTES];
    de_shader shader;
    de_gpu_pipeline pipeline;
    de_gpu_texture textures[DE_MATERIAL_2D_MAX_TEXTURES];
    f32 params[DE_MATERIAL_2D_MAX_PARAM_BYTES / 4];
    u32 param_bytes;
    u16 gen;
    bool live, nearest;
} r2d_material;

enum { PASS_DRAW, PASS_COPY, PASS_POST };
typedef struct r2d_pass {
    struct de__r2d *s;
    de_rg_resource target, buffer, copy;
    u32 first_batch, batch_count, kind;
    u32 target_w, target_h;
    f32 out_w, out_h, white;
} r2d_pass;

typedef struct de__r2d {
    de_renderer *r;
    de_gpu_device *dev;
    bool ready, failed; /* failed: a first-use setup failed; it is not retried (no half state) */
    de_gpu_pipeline copy_pipeline;
    de_gpu_sampler linear, nearest;
    u32 linear_index, nearest_index, slots;
    de_gpu_buffer buffers[DE__R2D_SLOTS];
    u64 upload_frame[DE__R2D_SLOTS], pass_frame[DE__R2D_SLOTS];
    u32 pass_used[DE__R2D_SLOTS];
    r2d_pass *passes[DE__R2D_SLOTS];
    r2d_material materials[DE_MATERIAL_2D_MAX + 1];
    u32 live;
    /* Building lists (main thread). */
    de__r2d_call *calls, *scratch;
    u32 call_count, seq, dropped;
    de__r2d_gpu_quad *quads;
    u32 quad_count;
    /* The frame packet (written by prepare, read by the hooks). */
    de__r2d_batch *batches;
    u32 batch_count;
    de__r2d_gpu_quad *packet_quads;
    u32 packet_quad_count;
    /* Stats: the kicked frame's counts (main thread), draw_calls under `lock` (render thread). */
    de_render_2d_stats stats;
    u32 draw_calls_building;
    u64 stats_frame;
    de_mutex lock;
} de__r2d;

/* ---------- Pure helpers ---------- */

static bool call_less(const de__r2d_call *a, const de__r2d_call *b) {
    if (a->view != b->view)
        return a->view < b->view;
    if (a->stage != b->stage)
        return a->stage < b->stage;
    if (a->layer != b->layer)
        return a->layer < b->layer;
    return a->seq < b->seq;
}

void de__r2d_sort_calls(de__r2d_call *calls, u32 n, de__r2d_call *scratch) {
    /* Bottom-up merge sort: stable, no recursion, no allocation. */
    de__r2d_call *src = calls, *dst = scratch;
    for (u32 width = 1; width < n; width *= 2) {
        for (u32 lo = 0; lo < n; lo += 2 * width) {
            const u32 mid = lo + width < n ? lo + width : n;
            const u32 hi = lo + 2 * width < n ? lo + 2 * width : n;
            u32 i = lo, j = mid, k = lo;
            while (i < mid && j < hi)
                dst[k++] = call_less(&src[j], &src[i]) ? src[j++] : src[i++];
            while (i < mid)
                dst[k++] = src[i++];
            while (j < hi)
                dst[k++] = src[j++];
        }
        de__r2d_call *t = src;
        src = dst;
        dst = t;
    }
    if (src != calls)
        memcpy(calls, src, (size_t)n * sizeof *calls);
}

bool de__r2d_can_merge(const de__r2d_call *a, const de__r2d_call *b) {
    return !a->post && !b->post && a->view == b->view && a->stage == b->stage &&
           a->material == b->material;
}

/* ---------- Materials ---------- */

static de__r2d *state(de_renderer *r) {
    return r != NULL ? r->r2d : NULL;
}

static r2d_material *resolve(de__r2d *s, u32 id) {
    const u32 slot = (id & 0xFFFFu) - 1u;
    if (s == NULL || id == 0 || slot > DE_MATERIAL_2D_MAX)
        return NULL;
    r2d_material *m = &s->materials[slot];
    return m->live && m->gen == (u16)(id >> 16) ? m : NULL;
}

static u32 handle_of(const de__r2d *s, const r2d_material *m) {
    return ((u32)m->gen << 16) | (u32)(m - s->materials + 1);
}

static de_gpu_blend gpu_blend(de_blend_2d b) {
    switch (b) {
    case DE_BLEND_2D_ADD:
        return DE_BLEND_ADD;
    case DE_BLEND_2D_MULTIPLY:
        return DE_BLEND_MULTIPLY;
    case DE_BLEND_2D_SCREEN:
        return DE_BLEND_SCREEN;
    case DE_BLEND_2D_OPAQUE:
        return DE_BLEND_OPAQUE;
    case DE_BLEND_2D_ALPHA:
    default:
        return DE_BLEND_PREMUL;
    }
}

static de_gpu_pipeline_desc pipeline_state(de_blend_2d blend, const char *name) {
    return (de_gpu_pipeline_desc){.kind = DE_PIPE_GRAPHICS,
                                  .push_constant_bytes = DE__R2D_PUSH_BYTES,
                                  .color_count = 1,
                                  .color_formats = {DE_FMT_RGBA16_FLOAT},
                                  .blend = {gpu_blend(blend)},
                                  .cull = DE_CULL_NONE,
                                  .name = name};
}

static de_result builtin_pipeline(de__r2d *s, const char *ps_entry, de_blend_2d blend,
                                  const char *name, de_gpu_pipeline *out) {
    de_renderer *r = s->r;
    const char *entries[2] = {"vs_main", ps_entry};
    de__engine_shader_code code;
    char why[256];
    DE_TRY(de__engine_shader_load(r->dev, r->alloc, "sprite2d", 0, entries, 2, &code, why,
                                  sizeof why));
    de_gpu_pipeline_desc d = pipeline_state(blend, name);
    d.vs = code.entries[0].blob;
    d.ps = code.entries[1].blob;
    *out = de_gpu_pipeline_create(r->dev, &d);
    de__engine_shader_code_free(&code);
    return out->id ? DE_OK : DE_FAIL_WRAP(DE_ERR_INTERNAL, "2D material %s: pipeline", name);
}

static de_result custom_pipeline(de__r2d *s, de_shader shader, const char *ps_entry,
                                 de_blend_2d blend, const char *name, de_gpu_pipeline *out) {
    de_renderer *r = s->r;
    de_gpu_pipeline_desc d = pipeline_state(blend, name);
    de_shader_reflection vs = {0}, ps = {0};
    DE_TRY(de_shader_get_code(r->assets, shader, r->caps.backend, 0, "vs_main", &d.vs, &vs));
    DE_TRY(de_shader_get_code(r->assets, shader, r->caps.backend, 0, ps_entry, &d.ps, &ps));
    if (vs.stage != DE_SHADER_STAGE_VERTEX || ps.stage != DE_SHADER_STAGE_PIXEL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "2D material %s: vs_main must be a vertex and %s a fragment entry", name,
                       ps_entry);
    if (vs.push_constant_bytes > DE__R2D_PUSH_BYTES || ps.push_constant_bytes > DE__R2D_PUSH_BYTES)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "2D material %s: push block over %u bytes (use Sprite2DPush)", name,
                       DE__R2D_PUSH_BYTES);
    *out = de_gpu_pipeline_create(r->dev, &d);
    return out->id ? DE_OK : DE_FAIL_WRAP(DE_ERR_INTERNAL, "2D material %s: pipeline", name);
}

/* The lazily created part: samplers, the copy pipeline, buffers, lists and the hooks. */
static void hook_scene(de_rg *g, de_view view, void *user);
static void hook_overlay(de_rg *g, de_view view, void *user);
static void hook_below_ui(de_rg *g, de_view view, void *user);
static void hook_above_ui(de_rg *g, de_view view, void *user);

static void *alloc_array(de_renderer *r, u64 bytes) {
    void *p = DE_ALLOC(r->alloc, bytes, 16, DE_MEM_RENDER);
    if (p != NULL)
        memset(p, 0, (size_t)bytes);
    return p;
}

static de_result setup(de__r2d *s);

/* DENG-1294: the 2D linear sampler picks its mip level trilinearly. It had a nearest mip filter,
 * so a card or sprite drawn smaller than its texture jumped between mip levels and showed moire
 * and shimmer on fine detail. The nearest sampler (pixel art) keeps a nearest mip filter. */
void de__r2d_sampler_desc(bool nearest, f32 max_aniso, de_gpu_sampler_desc *out) {
    memset(out, 0, sizeof *out);
    const de_gpu_filter f = nearest ? DE_FILTER_NEAREST : DE_FILTER_LINEAR;
    out->min = out->mag = f;
    out->mip = nearest ? DE_FILTER_NEAREST : DE_FILTER_LINEAR;
    out->u = out->v = out->w = DE_ADDR_CLAMP;
    out->max_aniso = nearest ? 1.0f : (max_aniso >= 1.0f ? (max_aniso < 16.0f ? max_aniso : 16.0f) : 1.0f);
}


static de_result ensure_ready(de__r2d *s) {
    if (s->ready)
        return DE_OK;
    if (s->failed)
        return DE_FAIL(DE_ERR_INTERNAL, "2D materials: the first-use setup failed earlier");
    const de_result res = setup(s);
    s->failed = res != DE_OK;
    return res;
}

/* Creates what ensure_ready needs; what it made before a failure is freed by de__r2d_destroy. */
static de_result setup(de__r2d *s) {
    de_renderer *r = s->r;
    s->dev = r->dev;
    s->slots = r->frames_in_flight < DE__R2D_SLOTS ? r->frames_in_flight : DE__R2D_SLOTS;
    if (s->slots == 0)
        s->slots = 1;
    de_gpu_sampler_desc lin, pt;
    de__r2d_sampler_desc(false, de__render_material_aniso(r), &lin);
    de__r2d_sampler_desc(true, 1.0f, &pt);
    s->linear = de_gpu_sampler_create(s->dev, &lin);
    s->nearest = de_gpu_sampler_create(s->dev, &pt);
    if (!s->linear.id || !s->nearest.id)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "2D materials: samplers");
    s->linear_index = de_gpu_sampler_bindless(s->dev, s->linear);
    s->nearest_index = de_gpu_sampler_bindless(s->dev, s->nearest);
    DE_TRY(builtin_pipeline(s, "ps_main", DE_BLEND_2D_OPAQUE, "2d.copy", &s->copy_pipeline));
    for (u32 i = 0; i < s->slots; ++i) {
        s->upload_frame[i] = s->pass_frame[i] = UINT64_MAX;
        s->buffers[i] = de_gpu_buffer_create(
            s->dev, &(de_gpu_buffer_desc){.size = (u64)DE_RENDER_2D_MAX_QUADS *
                                                  sizeof(de__r2d_gpu_quad),
                                          .stride = sizeof(de__r2d_gpu_quad), /* DENG-1369 */
                                          .usage = DE_USAGE_STORAGE,
                                          .memory = DE_MEM_UPLOAD,
                                          .name = "2d quads"});
        s->passes[i] = alloc_array(r, (u64)R2D_MAX_PASSES * sizeof(r2d_pass));
        if (!s->buffers[i].id || !s->passes[i])
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "2D materials: frame buffers");
    }
    s->calls = alloc_array(r, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_call));
    s->scratch = alloc_array(r, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_call));
    s->batches = alloc_array(r, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_batch));
    s->quads = alloc_array(r, (u64)DE_RENDER_2D_MAX_QUADS * sizeof(de__r2d_gpu_quad));
    s->packet_quads = alloc_array(r, (u64)DE_RENDER_2D_MAX_QUADS * sizeof(de__r2d_gpu_quad));
    if (!s->calls || !s->scratch || !s->batches || !s->quads || !s->packet_quads)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "2D materials: lists");
    de_error_clear();
    de_render_add_hook(r, DE_HOOK_AFTER_TRANSPARENT, hook_scene, s);
    de_render_add_hook(r, DE_HOOK_UI, hook_overlay, s);
    de_render_add_hook(r, DE_HOOK_BEFORE_UI, hook_below_ui, s);
    de_render_add_hook(r, DE_HOOK_AFTER_UI, hook_above_ui, s);
    if (de_error_last() && de_error_last()->result != DE_OK)
        return DE_FAIL_WRAP(de_error_last()->result, "2D materials: hooks");
    s->ready = true;
    return DE_OK;
}

static void free_lazy(de__r2d *s) {
    de_renderer *r = s->r;
    if (s->dev != NULL) {
        for (u32 i = 0; i < DE__R2D_SLOTS; ++i)
            if (s->buffers[i].id)
                de_gpu_buffer_destroy(s->dev, s->buffers[i]);
        if (s->copy_pipeline.id)
            de_gpu_pipeline_destroy(s->dev, s->copy_pipeline);
        if (s->linear.id)
            de_gpu_sampler_destroy(s->dev, s->linear);
        if (s->nearest.id)
            de_gpu_sampler_destroy(s->dev, s->nearest);
    }
    for (u32 i = 0; i < DE__R2D_SLOTS; ++i)
        if (s->passes[i])
            DE_FREE(r->alloc, s->passes[i], (u64)R2D_MAX_PASSES * sizeof(r2d_pass));
    if (s->calls)
        DE_FREE(r->alloc, s->calls, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_call));
    if (s->scratch)
        DE_FREE(r->alloc, s->scratch, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_call));
    if (s->batches)
        DE_FREE(r->alloc, s->batches, (u64)DE_RENDER_2D_MAX_BATCHES * sizeof(de__r2d_batch));
    if (s->quads)
        DE_FREE(r->alloc, s->quads, (u64)DE_RENDER_2D_MAX_QUADS * sizeof(de__r2d_gpu_quad));
    if (s->packet_quads)
        DE_FREE(r->alloc, s->packet_quads,
                (u64)DE_RENDER_2D_MAX_QUADS * sizeof(de__r2d_gpu_quad));
}

de_result de__r2d_create(de_renderer *r) {
    de__r2d *s = DE_NEW(r->alloc, de__r2d, DE_MEM_RENDER);
    if (s == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "2D materials: state");
    memset(s, 0, sizeof *s);
    s->r = r;
    for (u32 i = 0; i <= DE_MATERIAL_2D_MAX; ++i)
        s->materials[i].gen = 1;
    de_mutex_init(&s->lock);
    r->r2d = s;
    return DE_OK;
}

/* The renderer is idle and its views go next, hooks included. */
void de__r2d_destroy(de_renderer *r) {
    de__r2d *s = state(r);
    if (s == NULL)
        return;
    for (u32 i = 0; i <= DE_MATERIAL_2D_MAX; ++i) {
        r2d_material *m = &s->materials[i];
        if (!m->live)
            continue;
        if (m->pipeline.id)
            de_gpu_pipeline_destroy(r->dev, m->pipeline);
        if (m->shader.id && r->assets)
            de_render_unpin_asset(r, m->shader.id);
    }
    free_lazy(s);
    de_mutex_destroy(&s->lock);
    DE_FREE(r->alloc, s, sizeof *s);
    r->r2d = NULL;
}

static de_result material_init(de__r2d *s, r2d_material *m, const de_material_2d_desc *d) {
    de_renderer *r = s->r;
    if ((u32)d->blend >= DE_BLEND_2D_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_2d_create: unknown blend %u",
                       (u32)d->blend);
    if (d->param_bytes > DE_MATERIAL_2D_MAX_PARAM_BYTES || (d->param_bytes & 3u) != 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_material_2d_create: param_bytes %u (0..64, a multiple of 4)",
                       d->param_bytes);
    const char *name = d->name != NULL && d->name[0] ? d->name : "material2d";
    const char *ps = d->ps_entry != NULL && d->ps_entry[0] ? d->ps_entry : "ps_main";
    memset(m->name, 0, sizeof m->name);
    snprintf(m->name, sizeof m->name, "%s", name);
    if (d->shader.id != 0) {
        if (r->assets == NULL)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_material_2d_create %s: a custom shader needs the renderer's assets",
                           m->name);
        if (!de_render_pin_asset(r, d->shader.id))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_material_2d_create %s: shader cannot be pinned", m->name);
        const de_result res = custom_pipeline(s, d->shader, ps, d->blend, m->name, &m->pipeline);
        if (res != DE_OK) {
            de_render_unpin_asset(r, d->shader.id);
            return res;
        }
        m->shader = d->shader;
    } else {
        DE_TRY(builtin_pipeline(s, ps, d->blend, m->name, &m->pipeline));
        m->shader = (de_shader){0};
    }
    memset(m->params, 0, sizeof m->params);
    if (d->params != NULL && d->param_bytes)
        memcpy(m->params, d->params, d->param_bytes);
    m->param_bytes = d->param_bytes;
    memcpy(m->textures, d->textures, sizeof m->textures);
    m->nearest = d->nearest;
    m->live = true;
    return DE_OK;
}

de_material_2d de_material_2d_create(de_renderer *r, const de_material_2d_desc *desc) {
    de__r2d *s = state(r);
    if (s == NULL || desc == NULL) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_2d_create: NULL argument");
        return (de_material_2d){0};
    }
    if (ensure_ready(s) != DE_OK)
        return (de_material_2d){0};
    r2d_material *m = NULL;
    for (u32 i = 0; i < DE_MATERIAL_2D_MAX && m == NULL; ++i)
        if (!s->materials[i].live)
            m = &s->materials[i];
    if (m == NULL) {
        (void)DE_FAIL(DE_ERR_BUSY, "de_material_2d_create: %u materials are live",
                      DE_MATERIAL_2D_MAX);
        return (de_material_2d){0};
    }
    if (material_init(s, m, desc) != DE_OK)
        return (de_material_2d){0};
    ++s->live;
    return (de_material_2d){handle_of(s, m)};
}

void de_material_2d_destroy(de_renderer *r, de_material_2d handle) {
    de__r2d *s = state(r);
    r2d_material *m = resolve(s, handle.id);
    if (m == NULL || m == &s->materials[R2D_DEFAULT_SLOT])
        return;
    /* No frame records with it after this; the packet is rebuilt at the next kick. */
    de__render_world_wait_idle(r);
    s->batch_count = 0;
    s->packet_quad_count = 0;
    de_gpu_pipeline_destroy(r->dev, m->pipeline); /* retired after in-flight GPU work */
    if (m->shader.id && r->assets)
        de_render_unpin_asset(r, m->shader.id);
    m->pipeline = (de_gpu_pipeline){0};
    m->shader = (de_shader){0};
    m->live = false;
    m->gen = (u16)(m->gen + 1u) ? (u16)(m->gen + 1u) : 1u;
    --s->live;
}

de_result de_material_2d_set_params(de_renderer *r, de_material_2d handle, u32 offset,
                                    const void *data, u32 bytes) {
    r2d_material *m = resolve(state(r), handle.id);
    if (m == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_2d_set_params: stale material");
    if (data == NULL || (offset & 3u) || (bytes & 3u) || offset > m->param_bytes ||
        bytes > m->param_bytes - offset)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_material_2d_set_params %s: [%u, +%u) outside %u bytes or unaligned",
                       m->name, offset, bytes, m->param_bytes);
    memcpy((u8 *)m->params + offset, data, bytes);
    return DE_OK;
}

de_result de_material_2d_set_texture(de_renderer *r, de_material_2d handle, u32 slot,
                                     de_gpu_texture texture) {
    r2d_material *m = resolve(state(r), handle.id);
    if (m == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_2d_set_texture: stale material");
    if (slot >= DE_MATERIAL_2D_MAX_TEXTURES)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_material_2d_set_texture %s: slot %u", m->name,
                       slot);
    m->textures[slot] = texture;
    return DE_OK;
}

/* ---------- Draws (main thread) ---------- */

static r2d_material *draw_material(de__r2d *s, u32 id) {
    if (id != 0)
        return resolve(s, id);
    r2d_material *m = &s->materials[R2D_DEFAULT_SLOT];
    if (!m->live && material_init(s, m, &(de_material_2d_desc){.name = "2d.default"}) != DE_OK)
        return NULL;
    return m;
}

static bool finite4(de_vec4 v) {
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z) && isfinite(v.w);
}

static de_result queue_call(de__r2d *s, de_view view, de_2d_stage stage, i32 layer,
                            const r2d_material *m, bool post, u32 count, const char *what) {
    if ((u32)stage >= DE_2D_STAGE_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: unknown stage %u", what, (u32)stage);
    if (s->call_count == DE_RENDER_2D_MAX_BATCHES) {
        s->dropped += count;
        return DE_OK;
    }
    const u32 room = DE_RENDER_2D_MAX_QUADS - s->quad_count;
    const u32 take = count < room ? count : room;
    s->dropped += count - take;
    if (take == 0)
        return DE_OK;
    const de_view v = view.id ? view : de_renderer_main_view(s->r);
    s->calls[s->call_count++] = (de__r2d_call){.view = v.id,
                                               .material = handle_of(s, m),
                                               .seq = s->seq++,
                                               .first = s->quad_count,
                                               .count = take,
                                               .layer = layer,
                                               .stage = (u8)stage,
                                               .post = post};
    return DE_OK;
}

static u32 texture_index(de__r2d *s, de_gpu_texture t) {
    return t.id ? de_gpu_texture_bindless(s->dev, t, 0, false) : 0u;
}

de_result de_render_2d_draw(de_renderer *r, const de_draw_2d *draw) {
    de__r2d *s = state(r);
    if (s == NULL || draw == NULL || (draw->count && draw->quads == NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_2d_draw: NULL argument");
    DE_TRY(ensure_ready(s));
    const r2d_material *m = draw_material(s, draw->material.id);
    if (m == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_2d_draw: stale material");
    if ((u32)draw->stage >= DE_2D_STAGE_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_2d_draw: unknown stage %u",
                       (u32)draw->stage);
    for (u32 i = 0; i < draw->count; ++i) {
        const de_quad_2d *q = &draw->quads[i];
        if (!finite4(q->rect) || !finite4(q->uv) || !finite4(q->color) || !finite4(q->custom) ||
            !isfinite(q->rotation) || !(q->rect.z > 0) || !(q->rect.w > 0))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_render_2d_draw: quad %u: non-finite value or empty rect", i);
    }
    if (draw->count == 0)
        return DE_OK;
    const u32 first = s->quad_count, calls = s->call_count;
    DE_TRY(queue_call(s, draw->view, draw->stage, draw->layer, m, false, draw->count,
                      "de_render_2d_draw"));
    if (s->call_count == calls)
        return DE_OK; /* dropped at a limit */
    const u32 n = s->calls[s->call_count - 1].count;
    for (u32 i = 0; i < n; ++i) {
        const de_quad_2d *q = &draw->quads[i];
        const bool zero_uv = q->uv.x == 0 && q->uv.y == 0 && q->uv.z == 0 && q->uv.w == 0;
        s->quads[first + i] = (de__r2d_gpu_quad){
            .rect = q->rect,
            .uv = zero_uv ? (de_vec4){0, 0, 1, 1} : q->uv,
            .color = q->color,
            .custom = q->custom,
            .rotation = q->rotation,
            .texture = texture_index(s, q->texture),
            .sampler = q->nearest || m->nearest ? s->nearest_index : s->linear_index};
    }
    s->quad_count += n;
    return DE_OK;
}

de_result de_render_2d_post(de_renderer *r, de_view view, de_2d_stage stage, i32 layer,
                            de_material_2d material) {
    de__r2d *s = state(r);
    if (s == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_2d_post: NULL renderer");
    DE_TRY(ensure_ready(s));
    const r2d_material *m = resolve(s, material.id);
    if (m == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_2d_post: stale or zero material");
    const u32 first = s->quad_count, calls = s->call_count;
    DE_TRY(queue_call(s, view, stage, layer, m, true, 1, "de_render_2d_post"));
    if (s->call_count == calls)
        return DE_OK;
    s->quads[first] = (de__r2d_gpu_quad){.uv = {0, 0, 1, 1},
                                         .color = {1, 1, 1, 1},
                                         .sampler = m->nearest ? s->nearest_index
                                                               : s->linear_index,
                                         .flags = DE__R2D_FLAG_SCENE | DE__R2D_FLAG_FULL};
    s->quad_count += 1;
    return DE_OK;
}

de_render_2d_stats de_render_2d_get_stats(de_renderer *r) {
    de__r2d *s = state(r);
    if (s == NULL)
        return (de_render_2d_stats){0};
    de_mutex_lock(&s->lock);
    de_render_2d_stats out = s->stats;
    de_mutex_unlock(&s->lock);
    out.materials = s->live;
    return out;
}

/* ---------- Prepare (main thread, render thread idle) ---------- */

void de__r2d_prepare(de_renderer *r) {
    de__r2d *s = state(r);
    if (s == NULL || !s->ready)
        return;
    de__r2d_sort_calls(s->calls, s->call_count, s->scratch);
    u32 nb = 0, nq = 0, posts = 0, dropped = s->dropped;
    const de__r2d_call *prev = NULL;
    for (u32 i = 0; i < s->call_count; ++i) {
        const de__r2d_call *c = &s->calls[i];
        const r2d_material *m = resolve(s, c->material);
        if (m == NULL) { /* destroyed after the draw */
            dropped += c->count;
            continue;
        }
        if (prev == NULL || !de__r2d_can_merge(prev, c)) {
            de__r2d_batch *b = &s->batches[nb++];
            *b = (de__r2d_batch){.view = c->view,
                                 .material = c->material,
                                 .first = nq,
                                 .layer = c->layer,
                                 .stage = c->stage,
                                 .post = c->post,
                                 .pipeline = m->pipeline,
                                 .sampler = m->nearest ? s->nearest_index : s->linear_index};
            for (u32 t = 0; t < DE_MATERIAL_2D_MAX_TEXTURES; ++t)
                b->textures[t] = texture_index(s, m->textures[t]);
            memcpy(b->params, m->params, sizeof b->params);
            posts += c->post;
        }
        memcpy(&s->packet_quads[nq], &s->quads[c->first], (size_t)c->count * sizeof *s->quads);
        s->batches[nb - 1].count += c->count;
        nq += c->count;
        prev = c;
    }
    s->batch_count = nb;
    s->packet_quad_count = nq;
    de_mutex_lock(&s->lock);
    s->stats.quads = nq - posts;
    s->stats.batches = nb;
    s->stats.posts = posts;
    s->stats.dropped = dropped;
    de_mutex_unlock(&s->lock);
    s->call_count = s->quad_count = s->dropped = 0;
    s->seq = 0;
}

const de__r2d_batch *de__r2d_packet(de_renderer *r, u32 *count) {
    de__r2d *s = state(r);
    *count = s != NULL ? s->batch_count : 0;
    return s != NULL ? s->batches : NULL;
}

const de__r2d_gpu_quad *de__r2d_packet_quads(de_renderer *r, u32 *count) {
    de__r2d *s = state(r);
    *count = s != NULL ? s->packet_quad_count : 0;
    return s != NULL ? s->packet_quads : NULL;
}

/* ---------- Render thread ---------- */

static de__r2d_push base_push(const r2d_pass *p, const de_rg_pass *pass) {
    return (de__r2d_push){.quads = de_gpu_buffer_bindless(p->s->dev, de_rg_buffer(pass, p->buffer)),
                          .width = p->out_w,
                          .height = p->out_h,
                          .white = p->white};
}

static void batch_push(de__r2d_push *push, const de__r2d_batch *b) {
    push->first = b->first;
    memcpy(push->textures, b->textures, sizeof push->textures);
    push->sampler = b->sampler;
    memcpy(push->params, b->params, sizeof push->params);
}

static void execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const r2d_pass *p = user;
    const de__r2d *s = p->s;
    const bool copy = p->kind == PASS_COPY;
    de_gpu_attachment color = {.texture = de_rg_texture(pass, copy ? p->copy : p->target),
                               .clear = copy,
                               .store = true};
    de_gpu_cmd_begin_render(cmd, &color, 1, NULL);
    de_gpu_cmd_viewport(cmd, 0, 0, (f32)p->target_w, (f32)p->target_h);
    de__r2d_push push = base_push(p, pass);
    if (p->kind != PASS_DRAW) {
        const de__r2d_batch *b = &s->batches[p->first_batch];
        batch_push(&push, b);
        push.white = 1.0f; /* the scene copy is already at the output's white level */
        push.scene = de_gpu_texture_bindless(
            s->dev, de_rg_texture(pass, copy ? p->target : p->copy), 0, false);
        de_gpu_cmd_set_pipeline(cmd, copy ? s->copy_pipeline : b->pipeline);
        if (copy) {
            memset(push.textures, 0, sizeof push.textures);
            push.sampler = s->nearest_index;
        }
        de_gpu_cmd_push_constants(cmd, &push, sizeof push);
        de_gpu_cmd_draw(cmd, 6, 1, 0, 0);
    } else {
        u64 bound = 0;
        for (u32 i = 0; i < p->batch_count; ++i) {
            const de__r2d_batch *b = &s->batches[p->first_batch + i];
            if (b->pipeline.id != bound) {
                de_gpu_cmd_set_pipeline(cmd, b->pipeline);
                bound = b->pipeline.id;
            }
            batch_push(&push, b);
            de_gpu_cmd_push_constants(cmd, &push, sizeof push);
            de_gpu_cmd_draw(cmd, 6, b->count, 0, 0);
        }
    }
    de_gpu_cmd_end_render(cmd);
}

static r2d_pass *add_pass(de__r2d *s, de_rg *g, const de_render_hook_info *info, const char *name,
                          u32 kind, const r2d_pass *proto) {
    const u32 ring = info->ring_index;
    if (s->pass_used[ring] == R2D_MAX_PASSES)
        return NULL;
    r2d_pass *p = &s->passes[ring][s->pass_used[ring]++];
    *p = *proto;
    p->kind = kind;
    de_rg_pass *rp = de_rg_add_pass(g, name, DE_QUEUE_GRAPHICS, execute, p);
    if (rp == NULL)
        return NULL;
    if (kind == PASS_COPY) {
        de_rg_read(rp, p->target, DE_ACCESS_SHADER_READ);
        de_rg_write(rp, p->copy, DE_ACCESS_RENDER_TARGET);
    } else {
        if (kind == PASS_POST)
            de_rg_read(rp, p->copy, DE_ACCESS_SHADER_READ);
        de_rg_read(rp, p->target, DE_ACCESS_RENDER_TARGET);
        de_rg_write(rp, p->target, DE_ACCESS_RENDER_TARGET);
    }
    de_rg_read(rp, p->buffer, DE_ACCESS_SHADER_READ);
    return p;
}

static void hook(de_rg *g, de_view view, de__r2d *s, de_2d_stage stage) {
    u32 lo = 0;
    while (lo < s->batch_count &&
           (s->batches[lo].view < view.id ||
            (s->batches[lo].view == view.id && s->batches[lo].stage < (u8)stage)))
        ++lo;
    u32 hi = lo;
    while (hi < s->batch_count && s->batches[hi].view == view.id &&
           s->batches[hi].stage == (u8)stage)
        ++hi;
    if (hi == lo)
        return;
    de_renderer *r = s->r;
    de_render_hook_info info;
    if (!de_view_hook_info(r, view, &info) || info.ring_index >= s->slots || !info.width ||
        !info.height || info.color_format != DE_FMT_RGBA16_FLOAT)
        return;
    const u32 ring = info.ring_index;
    if (s->upload_frame[ring] != info.frame_index) {
        de__r2d_gpu_quad *mapped = de_gpu_buffer_map(s->dev, s->buffers[ring]);
        if (mapped == NULL)
            return;
        memcpy(mapped, s->packet_quads, (size_t)s->packet_quad_count * sizeof *mapped);
        s->upload_frame[ring] = info.frame_index;
    }
    if (s->pass_frame[ring] != info.frame_index) {
        s->pass_frame[ring] = info.frame_index;
        s->pass_used[ring] = 0;
    }
    de_view_frame_info fi;
    f32 out_w = (f32)info.width, out_h = (f32)info.height;
    if (de_view_frame_info_get(r, view, &fi) && fi.output_width && fi.output_height) {
        out_w = (f32)fi.output_width;
        out_h = (f32)fi.output_height;
    }
    r2d_pass proto = {.s = s,
                      .target = de_view_color(r, view),
                      .buffer = de_rg_import_buffer(g, s->buffers[ring], DE_ACCESS_SHADER_READ),
                      .target_w = info.width,
                      .target_h = info.height,
                      .out_w = out_w,
                      .out_h = out_h,
                      .white = stage != DE_2D_STAGE_SCENE ? info.ui_white_multiplier : 1.0f};
    u32 draws = 0;
    for (u32 i = lo; i < hi;) {
        const de__r2d_batch *b = &s->batches[i];
        if (!b->post) {
            u32 j = i;
            while (j < hi && !s->batches[j].post)
                ++j;
            proto.first_batch = i;
            proto.batch_count = j - i;
            if (add_pass(s, g, &info, "2D.Quads", PASS_DRAW, &proto) == NULL)
                break;
            draws += j - i;
            i = j;
            continue;
        }
        proto.copy = de_rg_create_texture(
            g, &(de_gpu_texture_desc){.format = info.color_format,
                                      .width = info.width,
                                      .height = info.height,
                                      .usage = DE_USAGE_SAMPLED | DE_USAGE_RENDER_TARGET,
                                      .name = "2d.post.scene"});
        proto.first_batch = i;
        proto.batch_count = 1;
        if (add_pass(s, g, &info, "2D.PostCopy", PASS_COPY, &proto) == NULL ||
            add_pass(s, g, &info, "2D.Post", PASS_POST, &proto) == NULL)
            break;
        draws += 2;
        ++i;
    }
    de_mutex_lock(&s->lock);
    if (s->stats_frame != info.frame_index) {
        s->stats.draw_calls = 0;
        s->stats_frame = info.frame_index;
    }
    s->stats.draw_calls += draws;
    de_mutex_unlock(&s->lock);
}

static void hook_scene(de_rg *g, de_view view, void *user) {
    hook(g, view, user, DE_2D_STAGE_SCENE);
}

static void hook_overlay(de_rg *g, de_view view, void *user) {
    hook(g, view, user, DE_2D_STAGE_OVERLAY);
}

/* DENG-1304: the same overlay draws, placed against the retained UI by hook point, not by which of
 * the two registered first. */
static void hook_below_ui(de_rg *g, de_view view, void *user) {
    hook(g, view, user, DE_2D_STAGE_BELOW_UI);
}

static void hook_above_ui(de_rg *g, de_view view, void *user) {
    hook(g, view, user, DE_2D_STAGE_ABOVE_UI);
}
