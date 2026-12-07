/*
 * decal.c: the renderer's "decal" stage (DENG-1214). See decal.h.
 */
#include "render/passes/decal/decal.h"

#if DE_HAS_RENDER

#include "render/graph/rg_internal.h"
#include "render/passes/vis/gbuffer.h"
#include "render/passes/vis/vis_stages.h"
#include "render/renderer_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/views_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- CPU packing ---- */

static f32 len3(f32 x, f32 y, f32 z) {
    return sqrtf(x * x + y * y + z * z);
}

/* The inclusive pixel rectangle of the box's 8 corners. False when the box is outside the view.
 * A corner behind the camera makes the rectangle the whole view (conservative). */
static bool screen_rect(const de_affine *t, de_vec3 extent, const de_mat4 *vp, u32 width,
                        u32 height, f32 rect[4]) {
    const f32 *a = t->m, *m = vp->m;
    f32 lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
    bool behind = false;
    u32 out_mask = 0x3Fu; /* bit set while every corner is outside that clip plane */
    for (u32 c = 0; c < 8u; ++c) {
        const f32 lx = (c & 1u ? 0.5f : -0.5f) * extent.x;
        const f32 ly = (c & 2u ? 0.5f : -0.5f) * extent.y;
        const f32 lz = (c & 4u ? 0.5f : -0.5f) * extent.z;
        const f32 p[3] = {a[0] * lx + a[3] * ly + a[6] * lz + a[9],
                          a[1] * lx + a[4] * ly + a[7] * lz + a[10],
                          a[2] * lx + a[5] * ly + a[8] * lz + a[11]};
        f32 clip[4];
        for (u32 i = 0; i < 4u; ++i)
            clip[i] = m[i] * p[0] + m[4 + i] * p[1] + m[8 + i] * p[2] + m[12 + i];
        u32 mask = 0;
        mask |= clip[0] < -clip[3] ? 1u : 0u;
        mask |= clip[0] > clip[3] ? 2u : 0u;
        mask |= clip[1] < -clip[3] ? 4u : 0u;
        mask |= clip[1] > clip[3] ? 8u : 0u;
        mask |= clip[3] <= 0.0f ? 16u : 0u; /* behind the eye */
        mask |= clip[2] > clip[3] ? 32u : 0u; /* reverse-Z: nearer than the near plane */
        out_mask &= mask;
        if (clip[3] <= 1e-6f) {
            behind = true;
            continue;
        }
        for (u32 i = 0; i < 3u; ++i) {
            const f32 v = clip[i] / clip[3];
            lo[i] = v < lo[i] ? v : lo[i];
            hi[i] = v > hi[i] ? v : hi[i];
        }
    }
    if (out_mask != 0u)
        return false;
    const f32 w = (f32)width, h = (f32)height;
    if (behind) {
        rect[0] = 0.0f;
        rect[1] = 0.0f;
        rect[2] = w - 1.0f;
        rect[3] = h - 1.0f;
        return true;
    }
    /* NDC y up; pixel y down. Two pixels of slack cover jitter and the pixel centres. */
    f32 x0 = floorf((lo[0] * 0.5f + 0.5f) * w) - 2.0f, x1 = ceilf((hi[0] * 0.5f + 0.5f) * w) + 2.0f;
    f32 y0 = floorf((0.5f - hi[1] * 0.5f) * h) - 2.0f, y1 = ceilf((0.5f - lo[1] * 0.5f) * h) + 2.0f;
    x0 = x0 < 0.0f ? 0.0f : x0;
    y0 = y0 < 0.0f ? 0.0f : y0;
    x1 = x1 > w - 1.0f ? w - 1.0f : x1;
    y1 = y1 > h - 1.0f ? h - 1.0f : y1;
    if (x0 > x1 || y0 > y1)
        return false;
    rect[0] = x0;
    rect[1] = y0;
    rect[2] = x1;
    rect[3] = y1;
    return true;
}

bool de__decal_pack(const de__decal_snapshot *s, const de__material_params *m,
                    const de_mat4 *view_proj, u32 width, u32 height, de__decal_gpu *out) {
    if (s == NULL || m == NULL || view_proj == NULL || out == NULL || width == 0 || height == 0)
        return false;
    if ((m->flags & DE__MATERIAL_FLAG_READY) == 0u)
        return false;
    const de_vec3 e = s->decal.extent;
    if (!(e.x > 0.0f) || !(e.y > 0.0f) || !(e.z > 0.0f) || !isfinite(e.x) || !isfinite(e.y) ||
        !isfinite(e.z))
        return false;
    const f32 *a = s->transform.m;
    const f32 lx = len3(a[0], a[1], a[2]), lz = len3(a[6], a[7], a[8]);
    if (!(lx > 1e-12f) || !(lz > 1e-12f) || !(len3(a[3], a[4], a[5]) > 1e-12f))
        return false;
    const de_affine inv = de_affine_inverse(&s->transform);
    const f32 *b = inv.m;
    for (u32 i = 0; i < 12u; ++i)
        if (!isfinite(b[i]))
            return false;
    memset(out, 0, sizeof *out);
    if (!screen_rect(&s->transform, e, view_proj, width, height, out->rect))
        return false;
    const f32 inv_e[3] = {1.0f / e.x, 1.0f / e.y, 1.0f / e.z};
    for (u32 r = 0; r < 3u; ++r) {
        out->to_local[r][0] = b[r] * inv_e[r];
        out->to_local[r][1] = b[3 + r] * inv_e[r];
        out->to_local[r][2] = b[6 + r] * inv_e[r];
        out->to_local[r][3] = b[9 + r] * inv_e[r];
    }
    out->axis_x[0] = a[0] / lx;
    out->axis_x[1] = a[1] / lx;
    out->axis_x[2] = a[2] / lx;
    out->axis_z[0] = a[6] / lz;
    out->axis_z[1] = a[7] / lz;
    out->axis_z[2] = a[8] / lz;
    const f32 fade = s->decal.angle_fade;
    out->axis_z[3] = isfinite(fade) ? (fade < 0.0f ? 0.0f : fade > 1.0f ? 1.0f : fade) : 1.0f;
    memcpy(out->base_color, m->base_color.v, sizeof out->base_color);
    memcpy(out->pbr, m->pbr.v, sizeof out->pbr);
    out->tex[0] = de__material_params_texture(m, 0u);
    out->tex[1] = de__material_params_texture(m, 1u);
    out->tex[2] = de__material_params_texture(m, 2u);
    return true;
}

u32 de__decal_pack_frame(const de__decal_snapshot *decals, u32 count,
                         de__decal_material_fn material, void *user, const de_mat4 *view_proj,
                         u32 width, u32 height, de__decal_gpu *out, u32 cap) {
    if (decals == NULL || material == NULL || out == NULL)
        return 0;
    u32 n = 0;
    for (u32 i = 0; i < count && n < cap; ++i) {
        de__material_params m;
        memset(&m, 0, sizeof m);
        if (DE_HANDLE_VALID(decals[i].decal.material))
            material(user, decals[i].decal.material, &m);
        if (de__decal_pack(&decals[i], &m, view_proj, width, height, &out[n]))
            ++n;
    }
    return n;
}

/* ---- The stage ---- */

typedef struct decal_view {
    de_gpu_buffer buffer; /* DE__VIS_FRAME_RING x DE__RW_DECAL_MAX entries, persistently mapped */
    u8 *map;
    u32 bindless;
    bool failed;
} decal_view;

struct de__decal {
    de_renderer *renderer;
    const de_allocator *alloc;
    de_gpu_device *dev;
    de__vis_shared *vis;
    de__vis_kernel kernel;
    de_gpu_sampler sampler; /* trilinear clamp */
    u32 sampler_bindless;
    bool registered;
    u32 passes;
    decal_view views[DE__VIEW_MAX];
};

typedef struct decal_pass {
    de__decal *d;
    de_rg_resource depth, gb0, gb1, src, scene;
    u32 gb1_offset; /* bytes */
    de__decal_params pc;
} decal_pass;

static void copy_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const decal_pass *p = user;
    const de_gpu_buffer buf = de_rg_buffer(pass, p->src);
    de_gpu_cmd_copy_texture_to_buffer(cmd, buf, 0, p->pc.pitch * 4u, de_rg_texture(pass, p->gb0),
                                      0, 0);
    de_gpu_cmd_copy_texture_to_buffer(cmd, buf, p->gb1_offset, p->pc.pitch * 4u,
                                      de_rg_texture(pass, p->gb1), 0, 0);
}

static void project_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const decal_pass *p = user;
    de_gpu_device *dev = p->d->dev;
    de__decal_params pc = p->pc;
    pc.depth = de_gpu_texture_bindless(dev, de_rg_texture(pass, p->depth), 0, false);
    pc.gb0 = de_gpu_texture_bindless(dev, de_rg_texture(pass, p->gb0), 0, true);
    pc.gb1 = de_gpu_texture_bindless(dev, de_rg_texture(pass, p->gb1), 0, true);
    pc.src = de_gpu_buffer_bindless(dev, de_rg_buffer(pass, p->src));
    de_gpu_cmd_set_pipeline(cmd, p->d->kernel.pipeline);
    de_gpu_cmd_push_constants(cmd, &pc, (u32)sizeof pc);
    de_gpu_cmd_dispatch(cmd, (pc.width + 7u) / 8u, (pc.height + 7u) / 8u, 1);
}

static bool view_ensure(de__decal *d, decal_view *v, u32 slot) {
    if (v->failed)
        return false;
    if (v->map != NULL)
        return true;
    char name[32];
    snprintf(name, sizeof name, "decals %u", slot);
    v->buffer = de_gpu_buffer_create(
        d->dev, &(de_gpu_buffer_desc){.size = (u64)DE__VIS_FRAME_RING * DE__RW_DECAL_MAX *
                                              sizeof(de__decal_gpu),
                                      .usage = DE_USAGE_STORAGE,
                                      .memory = DE_MEM_UPLOAD,
                                      .stride = (u32)sizeof(de__decal_gpu),
                                      .name = name});
    v->map = DE_HANDLE_VALID(v->buffer) ? (u8 *)de_gpu_buffer_map(d->dev, v->buffer) : NULL;
    v->bindless = v->map != NULL ? de_gpu_buffer_bindless(d->dev, v->buffer) : 0u;
    if (v->map == NULL || v->bindless == DE_GPU_BINDLESS_INVALID) {
        DE_WARN(d->renderer->log, "decals: no upload buffer for view slot %u; decals off", slot);
        v->failed = true;
        return false;
    }
    return true;
}

static void material_block(void *user, de_material m, de__material_params *out) {
    de__gpu_scene_pack_material((const de__gpu_scene *)user, m, out);
}

static void decal_stage(de__view_frame *vf, void *user) {
    de__decal *d = user;
    if (vf->graph == NULL || vf->world == NULL || vf->world->decal_count == 0 ||
        !DE_HANDLE_VALID(d->kernel.pipeline) || d->sampler_bindless == DE_GPU_BINDLESS_INVALID ||
        d->renderer->gpu_scene == NULL)
        return;
    const u32 slot = (vf->view.id & 0xFFu) - 1u;
    if (slot >= DE__VIEW_MAX)
        return;
    de__vis_context *vc = de__vis_frame_context(d->vis, vf->view, vf->graph, vf->frame_index);
    if (vc == NULL || !DE_HANDLE_VALID(vc->depth) || !DE_HANDLE_VALID(vc->gbuffer[DE__GB0]) ||
        !DE_HANDLE_VALID(vc->gbuffer[DE__GB1]) || !DE_HANDLE_VALID(vc->scene_views) ||
        vc->width == 0 || vc->height == 0)
        return;
    decal_view *v = &d->views[slot];
    if (!view_ensure(d, v, slot))
        return;
    const u32 entry = (u32)(vf->frame_index % DE__VIS_FRAME_RING);
    de__decal_gpu *gpu =
        (de__decal_gpu *)(v->map + (size_t)entry * DE__RW_DECAL_MAX * sizeof(de__decal_gpu));
    const u32 count = de__decal_pack_frame(vf->world->decals, vf->world->decal_count,
                                           material_block, d->renderer->gpu_scene, &vf->view_proj,
                                           vc->width, vc->height, gpu, DE__RW_DECAL_MAX);
    if (count == 0)
        return; /* nothing in sight: no pass */

    de_rg *g = vf->graph;
    decal_pass *p = de_arena_push_zero(g->arena, sizeof *p, 16);
    if (p == NULL) {
        g->oom = true;
        return;
    }
    const u32 pitch_bytes = (vc->width * 4u + 255u) & ~255u; /* copy_texture_to_buffer's rule */
    const u64 gb1_offset = ((u64)pitch_bytes * vc->height + 511u) & ~(u64)511u;
    if (gb1_offset * 2u / 4u > UINT32_MAX) {
        g->oom = true;
        return;
    }
    p->src = de_rg_create_buffer(g, &(de_gpu_buffer_desc){.size = gb1_offset * 2u,
                                                          .stride = 4,
                                                          .memory = DE_MEM_GPU_ONLY,
                                                          .usage = DE_USAGE_STORAGE |
                                                                   DE_USAGE_COPY_DST,
                                                          .name = "decal.gbuffer_copy"});
    if (!DE_HANDLE_VALID(p->src)) {
        g->oom = true;
        return;
    }
    p->d = d;
    p->depth = vc->depth;
    p->gb0 = vc->gbuffer[DE__GB0];
    p->gb1 = vc->gbuffer[DE__GB1];
    p->scene = vc->scene_views;
    p->gb1_offset = (u32)gb1_offset;
    p->pc = (de__decal_params){.scene = vc->scene_views_bindless,
                               .slot = vc->scene_view_slot,
                               .decals = v->bindless,
                               .first = entry * DE__RW_DECAL_MAX,
                               .count = count,
                               .width = vc->width,
                               .height = vc->height,
                               .pitch = pitch_bytes / 4u,
                               .gb1_offset = (u32)(gb1_offset / 4u),
                               .sampler = d->sampler_bindless};

    de_rg_pass *copy = de_rg_add_pass(g, "decal.copy", DE_QUEUE_GRAPHICS, copy_execute, p);
    if (copy != NULL) {
        de_rg_read(copy, p->gb0, DE_ACCESS_COPY_SRC);
        de_rg_read(copy, p->gb1, DE_ACCESS_COPY_SRC);
        de_rg_write(copy, p->src, DE_ACCESS_COPY_DST);
    }
    de_rg_pass *proj = de_rg_add_pass(g, "decal.project", DE_QUEUE_GRAPHICS, project_execute, p);
    if (proj != NULL) {
        de_rg_read(proj, p->src, DE_ACCESS_SHADER_READ);
        de_rg_read(proj, p->depth, DE_ACCESS_SHADER_READ);
        de_rg_read(proj, p->scene, DE_ACCESS_SHADER_READ);
        de_rg_write(proj, p->gb0, DE_ACCESS_SHADER_WRITE);
        de_rg_write(proj, p->gb1, DE_ACCESS_SHADER_WRITE);
    }
    if (copy == NULL || proj == NULL) {
        g->oom = true;
        return;
    }
    d->passes += 2u;
}

u32 de__decal_passes_added(const de__decal *d) {
    return d != NULL ? d->passes : 0u;
}

void de__decal_destroy(de_renderer *r, de__decal *d) {
    if (d == NULL)
        return;
    if (d->registered)
        de__view_unregister_stage(r, decal_stage, d);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        if (DE_HANDLE_VALID(d->views[i].buffer))
            de_gpu_buffer_destroy(d->dev, d->views[i].buffer);
    if (d->vis != NULL)
        de__vis_kernel_destroy(d->vis, &d->kernel);
    if (DE_HANDLE_VALID(d->sampler))
        de_gpu_sampler_destroy(d->dev, d->sampler);
    DE_FREE(d->alloc, d, sizeof *d);
}

/* DENG-1322: the kernel and its sampler; made at create, or later for a forward renderer. */
de_result de__decal_pipelines(de__decal *d) {
    if (d == NULL || d->vis == NULL || !d->vis->enabled || d->vis->stages_pending ||
        DE_HANDLE_VALID(d->kernel.pipeline))
        return DE_OK;
    static const char *const entry = "cs_decal";
    de__engine_shader_code code;
    de_result res = de__vis_shader_load(d->vis, "decal", &entry, 1, &code);
    if (res == DE_OK) {
        const u32 group[3] = {8, 8, 1};
        res = de__vis_kernel_create(d->vis, &code, 0, entry, group, (u32)sizeof(de__decal_params),
                                    &d->kernel);
        de__engine_shader_code_free(&code);
    }
    if (res == DE_OK) {
        d->sampler = de_gpu_sampler_create(d->dev, &(de_gpu_sampler_desc){.min = DE_FILTER_LINEAR,
                                                                         .mag = DE_FILTER_LINEAR,
                                                                         .mip = DE_FILTER_LINEAR,
                                                                         .u = DE_ADDR_CLAMP,
                                                                         .v = DE_ADDR_CLAMP,
                                                                         .w = DE_ADDR_CLAMP});
        if (!DE_HANDLE_VALID(d->sampler))
            res = DE_FAIL_WRAP(DE_ERR_INTERNAL, "decals: the sampler");
        else
            d->sampler_bindless = de_gpu_sampler_bindless(d->dev, d->sampler);
    }
    return res;
}

de_result de__decal_create(de_renderer *r, de__decal **out) {
    if (out != NULL)
        *out = NULL;
    if (r == NULL || out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__decal_create: NULL argument");
    de__decal *d = DE_NEW(r->alloc, de__decal, DE_MEM_RENDER);
    if (d == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "decals: no memory");
    memset(d, 0, sizeof *d);
    d->renderer = r;
    d->alloc = r->alloc;
    d->dev = r->dev;
    d->vis = de__views_vis(r);
    de_result res = de__decal_pipelines(d);
    if (res == DE_OK) {
        res = de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, DE__DECAL_STAGE_ORDER, "decal",
                                      decal_stage, d);
        d->registered = res == DE_OK;
    }
    if (res != DE_OK) {
        de__decal_destroy(r, d);
        return res;
    }
    *out = d;
    return DE_OK;
}

#endif /* DE_HAS_RENDER */
