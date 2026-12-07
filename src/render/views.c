#include "render/denoise/denoise_internal.h"
#include "render/upscale/upscaler.h"
#include "render/pathtracer/pt_internal.h"
#include "render/rt/restir_di.h"
#include "render/rt/rt_gi_probes.h"
#include "render/shadows/shadows_internal.h"
#include "render/shadows/contact_internal.h"
#include "render/passes/ao/gtao_internal.h"
#include "render/passes/ssgi/ssgi_internal.h"
#include "render/probes/irradiance_internal.h"
/*
 * views.c: views and the per-view frame pipeline (SPEC §12.4, §12.5, §12.9, §20.1; DENG-176).
 * views_internal.h describes the model, the pass-registration list and one frame.
 *
 * Two sides, one lock. The main thread (de_view_*, de_render_add_hook, de__view_register_stage)
 * writes the `main` side of the view table and the stage and hook lists under views->lock. The
 * render thread (de__views_render) copies them into its own `rs` side once per frame, under the
 * same lock, and from then on reads only its copy, so a view created, changed or destroyed during
 * a frame takes effect in the next one. A handle is (generation << 8) | (slot + 1); destroying a
 * view bumps the slot's generation, so the handle goes stale at once on both sides.
 *
 * GPU objects of a view: its de_rg (made at its first rendered frame) and its output texture
 * (remade when the internal size changes; the old one goes through the RHI's deferred
 * destruction). A destroyed view's graph and output are retired: released once the frame fence
 * passes the last frame that used them, so frames in flight never see them go.
 */
#include "render/views_internal.h"
#include "render/post/settings.h"

#include "render/graph/rg_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/lighting/lighting.h"
#include "render/probes/probes_internal.h"
#include "render/passes/ssr/ssr_internal.h"
#include "render/passes/forward/forward.h"
#include "render/passes/sss/sss.h"
#include "render/renderer_internal.h"
#include "render/world/render_world.h"
#include "render/pixel/pixel_internal.h"

#include "render/dynres.h"
#include "gpu/gpu_backend.h" /* de__gpu_get_texture: size, format and usage of a target */

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---------- State ---------- */

/** The main-thread side of a view slot (under the lock). */
typedef struct view_main {
    u32 gen;    /**< generation of the slot's current handle */
    bool alive; /**< the handle with `gen` is valid */
    bool paused;
    u32 max_fps;
    de_gpu_texture target;
    f32 viewport[4];
    i32 order;
    bool pixel_art;
    de_pixel_art_settings pixel;
    char name[DE__VIEW_NAME_MAX];
    bool capture;
    de__rw_view capture_camera;
    bool has_settings;
    de_render_settings settings; /**< clamped to the device when set */
    de_post_settings post;
    f32 render_scale;        /**< 0: the settings' render_scale */
    /* DENG-1280: the dynamic-resolution controller. Written at the extract and by the render
     * thread's feed, both under the views lock. */
    de__dynres dr;
    bool dr_on;                    /**< the last extract took its scale from the controller */
    f32 dr_target, dr_min, dr_max; /**< the effective settings it ran with */
    f32 dr_scale;                  /**< the scale it chose */
    f32 dr_seed;                   /**< DENG-1292: a scale to move the controller to (0: none) */
    bool dr_hold;                  /**< DENG-1292: the scale is frozen (de_view_dynres_hold) */
    u32 seq;                 /**< creation sequence: ties of `order` */
    u32 layer_mask;          /**< DENG-239: de_view_set_layer_mask (0: every layer) */
    u32 excluded_light_mask; /**< Complement: zero-initialized views select every light bit. */
    de_view_display display;
    const de__view_hidden *hidden;
} view_main;

/** The render-thread side of a view slot. */
typedef struct view_rs {
    bool live; /**< has state for generation `gen` */
    u32 gen;
    view_main copy; /**< the main side as of this frame's sync */
    de_gpu_buffer hidden_buffers[DE__RENDER_MAX_FRAMES_IN_FLIGHT];
    u32 hidden_capacity[DE__RENDER_MAX_FRAMES_IN_FLIGHT];
    de_rg *graph;
    de_gpu_texture output; /**< DE__VIEW_OUTPUT_FORMAT, out_w x out_h */
    u32 out_w, out_h;
    u32 out_access;    /**< access the output is in between frames */
    u32 target_access; /**< access the target is in between frames (render-to-texture) */
    u64 executed;
    u64 next_render_ns;
    bool has_prev;
    de_mat4 prev_view_proj;
    de__pixel_snap_grid prev_pixel_grid;
    bool failed_logged; /**< the last failure was logged; reset by a frame that works */
    /* This frame: */
    bool active;
    u32 camera; /**< index into the render world's views */
    bool ok;    /**< the graph was executed */
    u32 vp[4];
    u32 w, h;
    de_render_settings eff;
} view_rs;

/** One entry of the stage list, the hook list or the merged sequence. */
typedef struct seq_entry {
    bool hook;
    u32 slot;
    i32 order;
    u32 phase; /**< 0: before stages of the same order, 1: stages, 2: after them */
    u32 seq;   /**< registration sequence (stages and hooks share it) */
    de__view_stage_fn stage;
    de_rg_hook_fn hook_fn;
    void *user;
    char name[DE__VIEW_NAME_MAX];
} seq_entry;

typedef struct retired_view {
    de_rg *graph;
    de_gpu_texture output;
    u64 after; /**< frame-fence value after which nothing uses them */
} retired_view;

typedef struct de__views {
    de_mutex lock;
    /* ---- main side (lock) ---- */
    view_main main[DE__VIEW_MAX];
    u32 seq;
    seq_entry stages[DE__VIEW_MAX_STAGES];
    u32 stage_count;
    seq_entry hooks[DE__VIEW_MAX_HOOKS];
    u32 hook_count;
    u32 version; /**< bumped on every stage or hook change */
    bool dr_timers_forced; /**< DENG-1288: this system turned r.rg_gpu_timers on (render side) */
    de_view main_view;
    /* ---- render side ---- */
    view_rs rs[DE__VIEW_MAX];
    seq_entry list[DE__VIEW_MAX_STAGES + DE__VIEW_MAX_HOOKS];
    u32 list_count;
    u32 list_version;
    retired_view retired[DE__VIEW_MAX * 2u];
    u32 retired_count;
    u32 order[DE__VIEW_MAX];
    u32 order_count;
    de_view last_order[DE__VIEW_MAX];
    u32 last_order_count;
    de__composite *composite;
    de__pixel *pixel;
    de__fxaa *fxaa; /**< DENG-1113: "post.fxaa" */
    de__smaa *smaa; /**< DENG-1118: "post.smaa" */
    de_window_insets test_safe; /**< DENG-917 de__views_test_safe_area (lock) */
    bool test_safe_set;
    u32 out_w, out_h;
    de_gpu_format out_format;
    /* The view whose graph is being built (de_view_color, de_view_size). */
    const de__view_frame *building;
    /* de_render_stats pass arrays (grow only). */
    const char **stat_names;
    f32 *stat_ms;
    u32 stat_cap;
    bool composite_warned;
    /* DENG-229: the visibility-buffer frame (passes/vis/vis_frame.c), the stage "vis.frame". */
    struct de__vis_shared *vis;
    /* DENG-303: clustered and deferred lighting (lighting/lighting_pass.c), the stage "lighting".
     */
    de__lighting *lighting;
    /* DENG-304: output routing (passes/output_basic.c), the stage "post.tonemap". */
    de__output_basic *output_basic;
    /* DENG-305: the forward transparent pass (passes/forward/), the stage "forward.transparent". */
    struct de__forward *forward;
    /* DENG-1311: the forward render path's opaque draws, "forward.depth" and "forward.opaque". */
    struct de__forward_opaque *forward_opaque;
    /* DENG-306: screen-space subsurface scattering (passes/sss/sss.c), the stage "sss" (after
     * lighting, before the transparent slot). */
    struct de__sss *sss;
    u64 resource_drains; /**< Metal global storage-residency retirement transitions. */
    /* DENG-1291: render on demand (lock). */
    bool on_demand;     /**< de_renderer_set_render_on_demand */
    u64 dirty_seq;      /**< bumped by every change a view's setters make and by mark_dirty */
    bool od_has_last;   /**< a frame was rendered with the state below */
    u64 od_seq;         /**< dirty_seq when the last rendered frame began */
    u32 od_w, od_h;     /**< the target size it had */
    de_render_settings od_settings;
} de__views;

/* ---------- Handles ---------- */

static de_view make_handle(u32 slot, u32 gen) {
    return (de_view){.id = (gen << 8) | (slot + 1u)};
}

static u32 handle_slot(de_view v) {
    return (v.id & 0xFFu) - 1u; /* UINT32_MAX for id 0 */
}

static u32 handle_gen(de_view v) {
    return v.id >> 8;
}

/* The main-side slot of `v`, or NULL when stale. Lock held. */
static view_main *main_ro(de__views *vs, de_view v) {
    const u32 s = handle_slot(v);
    if (s >= DE__VIEW_MAX || !vs->main[s].alive || vs->main[s].gen != handle_gen(v))
        return NULL;
    return &vs->main[s];
}

/* Read-only: the slot of `v` for a query. It never touches dirty_seq, so a query cannot wake a
 * renderer that renders on demand (DENG-1297). */
static const view_main *main_peek(const de__views *vs, de_view v) {
    return main_ro((de__views *)vs, v);
}

/* As main_ro, for a caller that changes the slot: it also wakes a renderer that renders on demand
 * (DENG-1291). */
static view_main *main_of(de__views *vs, de_view v) {
    view_main *m = main_ro(vs, v);
    if (m != NULL)
        ++vs->dirty_seq;
    return m;
}

/* The render-side slot of `v` this frame, or NULL. */
static view_rs *rs_of(const de__views *vs, de_view v) {
    const u32 s = handle_slot(v);
    if (s >= DE__VIEW_MAX || !vs->rs[s].live || vs->rs[s].gen != handle_gen(v))
        return NULL;
    return (view_rs *)&vs->rs[s];
}

static u32 next_gen(u32 gen) {
    gen = (gen + 1u) & 0xFFFFFFu;
    return gen == 0 ? 1u : gen;
}

/* ---------- Settings ---------- */

/* The settings a view renders with: its own (or the renderer's), its render_scale, never above
 * the renderer's tier, clamped to the device. */
static de_render_settings effective_settings(const de_renderer *r, const view_main *m,
                                             const de_render_settings *renderer) {
    de_render_settings s = m->has_settings ? m->settings : *renderer;
    if (m->render_scale > 0.0f)
        s.render_scale = m->render_scale;
    if (m->pixel_art) {
        s.render_scale = 1;
        s.dynamic_res_target_ms = 0;
        s.upscaler = DE_UPSCALE_NONE;
    }
    if (renderer->tier == DE_TIER_BASE)
        s.tier = DE_TIER_BASE;
    de__render_settings_clamp(&r->caps, &r->report, &s);
    return s;
}

/* DENG-1280: the scale the view `m` renders at: the controller's when the effective settings ask
 * for dynamic resolution (target above 0, not pixel art), else `eff->render_scale` untouched (and
 * the controller forgotten, so turning it off restores today's output exactly). Under the lock. */
static f32 dynres_scale_of(view_main *m, const de_render_settings *eff) {
    const bool ctl = eff->dynamic_res_target_ms > 0.0f;
    if ((ctl || m->dr_hold) && !m->pixel_art) {
        /* DENG-1292: a hold keeps the scale also with a target of 0 (the controller then only
         * holds: it is not fed, and the GPU timers are not forced on). */
        m->dr_on = ctl;
        m->dr_target = ctl ? eff->dynamic_res_target_ms : 0.0f;
        m->dr_max = eff->render_scale;
        m->dr_min = eff->dynamic_res_min_scale < m->dr_max ? eff->dynamic_res_min_scale : m->dr_max;
        if (m->dr_seed > 0.0f) {
            de__dynres_seed(&m->dr, m->dr_seed, m->dr_min, m->dr_max);
            m->dr_seed = 0.0f;
        }
        de__dynres_hold(&m->dr, m->dr_hold, m->dr_min, m->dr_max);
        m->dr_scale = de__dynres_scale(&m->dr, m->dr_min, m->dr_max);
        return m->dr_scale;
    }
    m->dr_on = false;
    de__dynres_reset(&m->dr); /* the seed and the hold stay in `m`: they come back with the controller */
    return eff->render_scale;
}

/* ---------- The debug-clear stage (until S13) ---------- */

typedef struct debug_clear {
    de_rg_resource color;
    f32 rgba[4];
} debug_clear;

/* A colour from the name's hash: hue from 16 bits, saturation 0.65, value 0.9. */
void de__view_debug_color(const char *name, f32 out[4]) {
    const u64 h = de_hash64_str(name);
    const f32 hue = (f32)(h & 0xFFFFu) / 65536.0f * 6.0f;
    const u32 sector = (u32)hue;
    const f32 f = hue - (f32)sector;
    const f32 v = 0.9f, s = 0.65f;
    const f32 p = v * (1.0f - s), q = v * (1.0f - s * f), t = v * (1.0f - s * (1.0f - f));
    f32 rgb[3];
    switch (sector % 6u) {
    case 0:
        rgb[0] = v, rgb[1] = t, rgb[2] = p;
        break;
    case 1:
        rgb[0] = q, rgb[1] = v, rgb[2] = p;
        break;
    case 2:
        rgb[0] = p, rgb[1] = v, rgb[2] = t;
        break;
    case 3:
        rgb[0] = p, rgb[1] = q, rgb[2] = v;
        break;
    case 4:
        rgb[0] = t, rgb[1] = p, rgb[2] = v;
        break;
    default:
        rgb[0] = v, rgb[1] = p, rgb[2] = q;
        break;
    }
    out[0] = rgb[0];
    out[1] = rgb[1];
    out[2] = rgb[2];
    out[3] = 1.0f;
}

static void debug_clear_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const debug_clear *dc = (const debug_clear *)user;
    de_gpu_attachment a = {.texture = de_rg_texture(pass, dc->color), .clear = true, .store = true};
    memcpy(a.clear_color, dc->rgba, sizeof a.clear_color);
    de_gpu_cmd_begin_render(cmd, &a, 1, NULL);
    de_gpu_cmd_end_render(cmd);
}

static void debug_clear_stage(de__view_frame *vf, void *user) {
    (void)user;
    debug_clear *dc = (debug_clear *)de_arena_push(vf->graph->arena, sizeof *dc, 16);
    if (dc == NULL)
        return;
    dc->color = vf->color;
    de__view_debug_color(vf->name, dc->rgba);
    de_rg_pass *p =
        de_rg_add_pass(vf->graph, "view.debug_clear", DE_QUEUE_GRAPHICS, debug_clear_execute, dc);
    if (p != NULL)
        de_rg_write(p, vf->color, DE_ACCESS_RENDER_TARGET);
}

/* ---------- Main thread: views ---------- */

static de__views *views_of(const de_renderer *r) {
    return r != NULL ? r->views : NULL;
}

/* ---------- The output resolve (DENG-1140) ---------- */

/* Composites `color` (the internal size, or another texture a stage made) into `output` (the
 * viewport, in output pixels) when they differ; from then on the view draws on its output. */
static void resolve_to_output(de__view_frame *vf, de__views *vs, de_arena *arena) {
    if (vf->color.id == vf->output.id || !DE_HANDLE_VALID(vf->color))
        return;
    const de__composite_item it = {
        .src = vf->color, .rect = {0.0f, 0.0f, (f32)vf->output_width, (f32)vf->output_height}};
    if (de__composite_add(vs->composite, vf->graph, arena, "view.resolve", vf->output,
                          DE__VIEW_OUTPUT_FORMAT, (const f32[4]){0.0f, 0.0f, 0.0f, 1.0f}, &it,
                          1) == NULL)
        return;
    vf->color = vf->output;
    vf->color_format = DE__VIEW_OUTPUT_FORMAT;
    vf->width = vf->output_width;
    vf->height = vf->output_height;
}

/* True when the overlays of DE__VIEW_SLOT_OUTPUT can draw on `color` as it is: a render target
 * at the output size. */
static bool color_is_output_ready(const de__view_frame *vf) {
    if (vf->width != vf->output_width || vf->height != vf->output_height)
        return false;
    const u32 index = de__rg_resource_index(vf->graph, vf->color);
    return index < vf->graph->resource_count &&
           (vf->graph->resources[index].tex.usage & DE_USAGE_RENDER_TARGET) != 0;
}

/* "view.output_resolve": first in DE__VIEW_SLOT_OUTPUT, after the scale, upscale and AA passes.
 * When `color` is not at the output size (render scale) or is not a render target (an FXAA or
 * SMAA result is a storage texture), it resolves to the output here, so the UI composite, text
 * and DE_HOOK_UI draw in output pixels on a render target. Otherwise it does nothing and the
 * end-of-graph resolve copies the result as before. */
static void output_resolve_stage(de__view_frame *vf, void *user) {
    (void)user;
    de__views *vs = views_of(vf->renderer);
    if (vs != NULL && !color_is_output_ready(vf))
        resolve_to_output(vf, vs, vf->graph->arena);
}

static bool viewport_ok(const f32 vp[4], f32 out[4]) {
    if (vp[0] == 0.0f && vp[1] == 0.0f && vp[2] == 0.0f && vp[3] == 0.0f) {
        out[0] = 0.0f, out[1] = 0.0f, out[2] = 1.0f, out[3] = 1.0f;
        return true;
    }
    for (u32 i = 0; i < 4; ++i)
        if (!(vp[i] >= 0.0f && vp[i] <= 1.0f)) /* also NaN */
            return false;
    const f32 eps = 1e-4f;
    if (!(vp[2] > 0.0f && vp[3] > 0.0f) || vp[0] + vp[2] > 1.0f + eps || vp[1] + vp[3] > 1.0f + eps)
        return false;
    memcpy(out, vp, sizeof(f32) * 4u);
    return true;
}

/* Creates a view under the lock (the caller checked `desc`). */
static de_view create_locked(de__views *vs, const de_view_desc *desc, const f32 vp[4]) {
    for (u32 s = 0; s < DE__VIEW_MAX; ++s) {
        view_main *m = &vs->main[s];
        if (m->alive)
            continue;
        const u32 gen = next_gen(m->gen);
        memset(m, 0, sizeof *m);
        m->gen = gen;
        m->alive = true;
        m->target = desc->target;
        memcpy(m->viewport, vp, sizeof m->viewport);
        m->order = desc->order;
        m->pixel_art = desc->pixel_art;
        m->pixel = (de_pixel_art_settings){.internal_width = 480,
                                           .internal_height = 270,
                                           .integer_scale_only = true,
                                           .snap_camera = true,
                                           .smooth_subpixel_scroll = true,
                                           .letterbox_color = {0, 0, 0, 1}};
        if (desc->name != NULL && desc->name[0] != '\0')
            snprintf(m->name, sizeof m->name, "%s", desc->name);
        else
            snprintf(m->name, sizeof m->name, "view%u", s);
        m->seq = vs->seq++;
        return make_handle(s, gen);
    }
    return (de_view){0};
}

de_view de_view_create(de_renderer *r, const de_view_desc *desc) {
    de__views *vs = views_of(r);
    if (vs == NULL || desc == NULL) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_view_create: NULL %s",
                      vs == NULL ? "renderer" : "desc");
        return (de_view){0};
    }
    f32 vp[4];
    if (!viewport_ok(desc->viewport, vp)) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                      "de_view_create(\"%s\"): viewport (%g, %g, %g, %g) is not a rectangle "
                      "inside 0..1 (all zero = the whole target)",
                      desc->name != NULL ? desc->name : "", (double)desc->viewport[0],
                      (double)desc->viewport[1], (double)desc->viewport[2],
                      (double)desc->viewport[3]);
        return (de_view){0};
    }
    if (DE_HANDLE_VALID(desc->target)) {
        const de__gpu_texture *t = de__gpu_get_texture(r->dev, desc->target);
        const u32 need = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED;
        if (t == NULL || (t->usage & need) != need || t->dim != DE_TEX_2D) {
            (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                          "de_view_create(\"%s\"): the target is %s; a render-to-texture target "
                          "is a 2D texture with DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED",
                          desc->name != NULL ? desc->name : "",
                          t == NULL ? "not a live texture" : "missing a usage or not 2D");
            return (de_view){0};
        }
    }
    de_mutex_lock(&vs->lock);
    const de_view v = create_locked(vs, desc, vp);
    ++vs->dirty_seq; /* DENG-1291 */
    de_mutex_unlock(&vs->lock);
    if (!DE_HANDLE_VALID(v))
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_view_create: more than %u views", DE__VIEW_MAX);
    return v;
}

void de_view_destroy(de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    if (v.id == vs->main_view.id) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_view_destroy: the main view stays");
        DE_WARN(r->log, "de_view_destroy: the main view cannot be destroyed");
        return;
    }
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL) {
        de__view_hidden_release(m->hidden);
        m->hidden = NULL;
        m->alive = false;
        m->gen = next_gen(m->gen); /* stale at once; the render side retires its objects */
    }
    de_mutex_unlock(&vs->lock);
}

de_view de_renderer_main_view(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->main_view : (de_view){0};
}

void de_view_set_settings(de_renderer *r, de_view v, const de_render_settings *s) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_render_settings c = {0};
    if (s != NULL) {
        c = *s;
        de__render_settings_clamp(&r->caps, &r->report, &c);
    }
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL) {
        m->has_settings = s != NULL;
        m->settings = c;
    }
    de_mutex_unlock(&vs->lock);
}

void de_view_set_render_scale(de_renderer *r, de_view v, f32 scale) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->render_scale = scale > 0.0f ? scale : 0.0f; /* NaN and <= 0: the settings' */
    de_mutex_unlock(&vs->lock);
}

void de_view_set_pixel_art(de_renderer *r, de_view v, const de_pixel_art_settings *settings) {
    de__views *vs = views_of(r);
    if (!vs)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m) {
        m->pixel_art = settings != NULL;
        if (settings) {
            m->pixel = *settings;
            if (!m->pixel.internal_width)
                m->pixel.internal_width = 480;
            if (!m->pixel.internal_height)
                m->pixel.internal_height = 270;
            if (m->pixel.internal_width > 16382)
                m->pixel.internal_width = 16382;
            if (m->pixel.internal_height > 16382)
                m->pixel.internal_height = 16382;
        }
    }
    de_mutex_unlock(&vs->lock);
}

void de_view_set_max_fps(de_renderer *r, de_view v, u32 fps) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->max_fps = fps > 240 ? 240 : fps;
    de_mutex_unlock(&vs->lock);
}

de_result de_view_set_viewport(de_renderer *r, de_view v, const f32 viewport[4]) {
    de__views *vs = views_of(r);
    if (vs == NULL || viewport == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_view_set_viewport: NULL %s",
                       vs == NULL ? "renderer" : "viewport");
    f32 vp[4];
    if (!viewport_ok(viewport, vp))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_view_set_viewport: viewport (%g, %g, %g, %g) is not a rectangle "
                       "inside 0..1 (all zero = the whole target)",
                       (double)viewport[0], (double)viewport[1], (double)viewport[2],
                       (double)viewport[3]);
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        memcpy(m->viewport, vp, sizeof m->viewport);
    de_mutex_unlock(&vs->lock);
    return m != NULL ? DE_OK
                     : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_view_set_viewport: stale view handle");
}

void de_view_set_paused(de_renderer *r, de_view v, bool paused) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->paused = paused;
    de_mutex_unlock(&vs->lock);
}

void de_view_dynres_seed(de_renderer *r, de_view v, f32 scale) {
    de__views *vs = views_of(r);
    if (vs == NULL || !(scale > 0.0f) || !isfinite(scale))
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->dr_seed = scale;
    de_mutex_unlock(&vs->lock);
}

void de_view_dynres_hold(de_renderer *r, de_view v, f32 scale) {
    de__views *vs = views_of(r);
    if (vs == NULL || !isfinite(scale))
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL) {
        m->dr_hold = true;
        if (scale > 0.0f)
            m->dr_seed = scale;
    }
    de_mutex_unlock(&vs->lock);
}

void de_view_dynres_release(de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->dr_hold = false;
    de_mutex_unlock(&vs->lock);
}

/* ---------- Render on demand (DENG-1291) ---------- */

void de_renderer_set_render_on_demand(de_renderer *r, bool on) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    vs->on_demand = on;
    ++vs->dirty_seq; /* the next frame renders: the target is current, whatever came before */
    de_mutex_unlock(&vs->lock);
}

bool de_renderer_render_on_demand(const de_renderer *r) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return false;
    de_mutex_lock(&vs->lock);
    const bool on = vs->on_demand;
    de_mutex_unlock(&vs->lock);
    return on;
}

void de_renderer_mark_dirty(de_renderer *r) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    ++vs->dirty_seq;
    de_mutex_unlock(&vs->lock);
}

void de_view_mark_dirty(de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    (void)main_of(vs, v); /* a live handle bumps the sequence */
    de_mutex_unlock(&vs->lock);
}

bool de__views_skip_frame(de_renderer *r, u32 width, u32 height, bool scene_pending) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return false;
    de_mutex_lock(&vs->lock);
    bool skip = false;
    if (vs->on_demand) {
        skip = vs->od_has_last && vs->od_seq == vs->dirty_seq && vs->od_w == width &&
               vs->od_h == height && !scene_pending &&
               memcmp(&vs->od_settings, &r->frame, sizeof vs->od_settings) == 0;
        if (!skip) { /* this frame renders: what it renders with is the state from now on */
            vs->od_has_last = true;
            vs->od_seq = vs->dirty_seq;
            vs->od_w = width;
            vs->od_h = height;
            vs->od_settings = r->frame;
        }
    }
    de_mutex_unlock(&vs->lock);
    return skip;
}

void de__views_frame_failed(de_renderer *r) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    vs->od_has_last = false; /* the target is not known to be current: render the next frame */
    de_mutex_unlock(&vs->lock);
}

void de_view_set_layer_mask(de_renderer *r, de_view v, u32 mask) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m != NULL)
        m->layer_mask = mask;
    de_mutex_unlock(&vs->lock);
}

de_result de_view_set_light_mask(de_renderer *r, de_view v, u32 mask) {
    de__views *vs = views_of(r);
    if (!vs)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "no renderer views");
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m)
        m->excluded_light_mask = ~mask;
    de_mutex_unlock(&vs->lock);
    return m ? DE_OK : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "stale view");
}

u32 de__view_light_mask(de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    if (!vs)
        return ~0u;
    de_mutex_lock(&vs->lock);
    const view_main *m = main_ro(vs, v);
    const u32 mask = m ? ~m->excluded_light_mask : ~0u;
    de_mutex_unlock(&vs->lock);
    return mask;
}

de_result de_view_set_display(de_renderer *r, de_view v, const de_view_display *display) {
    const de_view_display policy = display ? *display : (de_view_display){0};
    if ((u32)policy.mode >= DE_VIEW_RENDER_MODE_COUNT ||
        (policy.disabled_features & ~(DE_VIEW_HIDE_UI | DE_VIEW_DISABLE_POST_EFFECTS)) ||
        (policy.force_mesh_lod && policy.mesh_lod >= DE_COOKED_MESH_MAX_LODS))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "invalid view display policy");
    de__views *vs = views_of(r);
    if (!vs)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "no renderer views");
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m)
        m->display = policy;
    de_mutex_unlock(&vs->lock);
    return m ? DE_OK : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "stale view");
}

de_result de__view_set_hidden_policy(de_renderer *r, de_view v, const de__view_hidden *policy) {
    de__views *vs = views_of(r);
    if (!vs)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "no renderer views");
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m && !de__view_hidden_equal(m->hidden, policy)) {
        const de__view_hidden *previous = m->hidden;
        m->hidden = de__view_hidden_retain(policy);
        de__view_hidden_release(previous);
    }
    de_mutex_unlock(&vs->lock);
    return m ? DE_OK : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "stale view");
}
de_result de_view_set_hidden(de_renderer *r, de_view v, const u64 *entities, u32 count) {
    if (!r || !de__view_valid(r, v))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "stale view");
    const de__view_hidden *policy = NULL;
    DE_TRY(de__view_hidden_create(r->alloc, entities, count, &policy));
    de_result result = de__view_set_hidden_policy(r, v, policy);
    de__view_hidden_release(policy);
    return result;
}

bool de__view_valid(const de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return false;
    de_mutex_lock(&vs->lock);
    const bool ok = main_ro(vs, v) != NULL;
    de_mutex_unlock(&vs->lock);
    return ok;
}

de_render_settings de_view_get_settings(de_renderer *r, de_view v) {
    const de_render_settings rs = de_renderer_get_settings(r);
    de__views *vs = views_of(r);
    if (vs == NULL)
        return rs;
    de_mutex_lock(&vs->lock);
    const view_main *m = main_ro(vs, v);
    const view_main copy = m != NULL ? *m : (view_main){0};
    de_mutex_unlock(&vs->lock);
    return effective_settings(r, &copy, &rs);
}

void de_view_set_post(de_renderer *r, de_view v, const de_post_settings *s) {
    de__views *vs = views_of(r);
    if (!vs)
        return;
    const de_post_settings copy = de__post_settings_resolve(s);
    de_mutex_lock(&vs->lock);
    view_main *m = main_of(vs, v);
    if (m)
        m->post = copy;
    de_mutex_unlock(&vs->lock);
}

de_post_settings de_view_get_post(de_renderer *r, de_view v) {
    de__views *vs = views_of(r);
    de_post_settings copy = {0};
    if (vs) {
        de_mutex_lock(&vs->lock);
        const view_main *m = main_ro(vs, v);
        if (m)
            copy = m->post;
        de_mutex_unlock(&vs->lock);
    }
    return de__post_settings_resolve(&copy);
}

/* ---------- Main thread: stages and hooks ---------- */

/* Where a de_rg_hook point sits in the sequence (views_internal.h). */
static bool hook_position(de_rg_hook at, u32 *slot, i32 *order, u32 *phase) {
    switch (at) {
    case DE_HOOK_AFTER_GBUFFER:
        *slot = DE__VIEW_SLOT_VISIBILITY, *order = INT32_MAX, *phase = 2;
        return true;
    case DE_HOOK_AFTER_LIGHTING:
        *slot = DE__VIEW_SLOT_RT, *order = INT32_MAX, *phase = 2;
        return true;
    case DE_HOOK_AFTER_TRANSPARENT:
        *slot = DE__VIEW_SLOT_TRANSPARENT, *order = INT32_MAX, *phase = 2;
        return true;
    case DE_HOOK_BEFORE_TONEMAP:
        *slot = DE__VIEW_SLOT_POST, *order = DE__VIEW_ORDER_TONEMAP, *phase = 0;
        return true;
    case DE_HOOK_AFTER_TONEMAP:
        *slot = DE__VIEW_SLOT_POST, *order = DE__VIEW_ORDER_TONEMAP, *phase = 2;
        return true;
    case DE_HOOK_PIXEL_UI:
        *slot = DE__VIEW_SLOT_POST, *order = INT32_MAX - 1, *phase = 0;
        return true;
    case DE_HOOK_UI:
        *slot = DE__VIEW_SLOT_OUTPUT, *order = DE__VIEW_ORDER_UI, *phase = 2;
        return true;
    case DE_HOOK_BEFORE_UI: /* DENG-1304: ahead of every DE_HOOK_UI hook */
        *slot = DE__VIEW_SLOT_OUTPUT, *order = DE__VIEW_ORDER_UI, *phase = 0;
        return true;
    case DE_HOOK_AFTER_UI: /* DENG-1304: behind every DE_HOOK_UI hook */
        *slot = DE__VIEW_SLOT_OUTPUT, *order = DE__VIEW_ORDER_UI, *phase = 3;
        return true;
    }
    return false;
}

void de_render_add_hook(de_renderer *r, de_rg_hook at, de_rg_hook_fn fn, void *user) {
    de__views *vs = views_of(r);
    u32 slot = 0, phase = 0;
    i32 order = 0;
    if (vs == NULL || fn == NULL || !hook_position(at, &slot, &order, &phase)) {
        (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_add_hook: %s",
                      vs == NULL   ? "NULL renderer"
                      : fn == NULL ? "NULL callback"
                                   : "unknown hook point");
        if (r != NULL)
            DE_ERROR(r->log, "de_render_add_hook: refused (%s)",
                     fn == NULL ? "NULL callback" : "unknown hook point");
        return;
    }
    de_mutex_lock(&vs->lock);
    const bool full = vs->hook_count == DE__VIEW_MAX_HOOKS;
    if (!full) {
        seq_entry *e = &vs->hooks[vs->hook_count++];
        memset(e, 0, sizeof *e);
        e->hook = true;
        e->slot = slot;
        e->order = order;
        e->phase = phase;
        e->seq = vs->seq++;
        e->hook_fn = fn;
        e->user = user;
        snprintf(e->name, sizeof e->name, "hook%u", (unsigned)at);
        ++vs->version, ++vs->dirty_seq;
    }
    de_mutex_unlock(&vs->lock);
    if (full) {
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_render_add_hook: more than %u hooks",
                      DE__VIEW_MAX_HOOKS);
        DE_ERROR(r->log, "de_render_add_hook: more than %u hooks", DE__VIEW_MAX_HOOKS);
    }
}

de_result de__view_register_stage(de_renderer *r, de__view_slot slot, i32 order, const char *name,
                                  de__view_stage_fn fn, void *user) {
    de__views *vs = views_of(r);
    if (vs == NULL || fn == NULL || (u32)slot >= DE__VIEW_SLOT_COUNT)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__view_register_stage(\"%s\"): %s",
                       name != NULL ? name : "",
                       vs == NULL   ? "NULL renderer"
                       : fn == NULL ? "NULL callback"
                                    : "bad slot");
    de_mutex_lock(&vs->lock);
    const bool full = vs->stage_count == DE__VIEW_MAX_STAGES;
    if (!full) {
        seq_entry *e = &vs->stages[vs->stage_count++];
        memset(e, 0, sizeof *e);
        e->slot = (u32)slot;
        e->order = order;
        e->phase = 1;
        e->seq = vs->seq++;
        e->stage = fn;
        e->user = user;
        snprintf(e->name, sizeof e->name, "%s", name != NULL ? name : "");
        ++vs->version, ++vs->dirty_seq;
    }
    de_mutex_unlock(&vs->lock);
    return full ? DE_FAIL(DE_ERR_OUT_OF_MEMORY,
                          "de__view_register_stage(\"%s\"): more than %u "
                          "stages",
                          name != NULL ? name : "", DE__VIEW_MAX_STAGES)
                : DE_OK;
}

void de__view_unregister_stage(de_renderer *r, de__view_stage_fn fn, void *user) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    u32 w = 0;
    for (u32 i = 0; i < vs->stage_count; ++i)
        if (!(vs->stages[i].stage == fn && vs->stages[i].user == user))
            vs->stages[w++] = vs->stages[i];
    if (w != vs->stage_count) {
        vs->stage_count = w;
        ++vs->version, ++vs->dirty_seq;
    }
    de_mutex_unlock(&vs->lock);
}

u32 de__view_stage_count(de_renderer *r, const char *name) {
    de__views *vs = views_of(r);
    u32 n = 0;
    if (vs == NULL || name == NULL)
        return 0u;
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < vs->stage_count; ++i)
        if (strcmp(vs->stages[i].name, name) == 0)
            ++n;
    de_mutex_unlock(&vs->lock);
    return n;
}

/* ---------- Render thread: hook-side accessors ---------- */

de_rg_resource de_view_color(de_renderer *r, de_view v) {
    const de__views *vs = views_of(r);
    if (vs == NULL || vs->building == NULL || vs->building->view.id != v.id)
        return (de_rg_resource){0};
    return vs->building->color;
}

void de_view_size(de_renderer *r, de_view v, u32 *width, u32 *height) {
    const de__views *vs = views_of(r);
    const bool ok = vs != NULL && vs->building != NULL && vs->building->view.id == v.id;
    if (width != NULL)
        *width = ok ? vs->building->width : 0;
    if (height != NULL)
        *height = ok ? vs->building->height : 0;
}

/* ---------- Render thread: sync and retire ---------- */

static bool seq_less(const seq_entry *a, const seq_entry *b) {
    if (a->slot != b->slot)
        return a->slot < b->slot;
    if (a->order != b->order)
        return a->order < b->order;
    if (a->phase != b->phase)
        return a->phase < b->phase;
    return a->seq < b->seq;
}

/* Merges the stages and hooks into the sequence (lock held). Insertion sort: small lists. */
static void rebuild_list(de__views *vs) {
    u32 n = 0;
    for (u32 i = 0; i < vs->stage_count; ++i)
        vs->list[n++] = vs->stages[i];
    for (u32 i = 0; i < vs->hook_count; ++i)
        vs->list[n++] = vs->hooks[i];
    for (u32 i = 1; i < n; ++i) {
        const seq_entry e = vs->list[i];
        u32 j = i;
        while (j > 0 && seq_less(&e, &vs->list[j - 1])) {
            vs->list[j] = vs->list[j - 1];
            --j;
        }
        vs->list[j] = e;
    }
    vs->list_count = n;
    vs->list_version = vs->version;
}

static void release_now(de_renderer *r, de_rg *g, de_gpu_texture out) {
    if (g != NULL)
        de__rg_destroy(g);
    if (DE_HANDLE_VALID(out))
        de_gpu_texture_destroy(r->dev, out);
}

/* Retires the render side of a slot: its objects go once the frame fence passes every frame
 * submitted so far. */
static void retire(de_renderer *r, de__views *vs, view_rs *s) {
    de__view_hidden_release(s->copy.hidden);
    for (u32 i = 0; i < DE__RENDER_MAX_FRAMES_IN_FLIGHT; ++i)
        de_gpu_buffer_destroy(r->dev, s->hidden_buffers[i]);
    de__denoise_forget(r->denoise, make_handle((u32)(s - vs->rs), s->gen));
    de__upscalers_forget(r, make_handle((u32)(s - vs->rs), s->gen));
    de__pt_forget(r->pt, make_handle((u32)(s - vs->rs), s->gen));
    if (s->graph != NULL || DE_HANDLE_VALID(s->output)) {
        if (vs->retired_count == DE__VIEW_MAX * 2u) {
            /* Full (views destroyed faster than frames complete): wait for the GPU. */
            if (r->frame_index > 0)
                (void)de_gpu_fence_wait(r->dev, r->frame_fence, r->frame_index,
                                        DE__RENDER_FENCE_TIMEOUT_NS);
            release_now(r, s->graph, s->output);
        } else {
            vs->retired[vs->retired_count++] =
                (retired_view){.graph = s->graph, .output = s->output, .after = r->frame_index};
        }
    }
    memset(s, 0, sizeof *s);
}

static void collect_retired(de_renderer *r, de__views *vs) {
    if (vs->retired_count == 0)
        return;
    const u64 done = de_gpu_fence_value(r->dev, r->frame_fence);
    u32 w = 0;
    for (u32 i = 0; i < vs->retired_count; ++i) {
        retired_view *rv = &vs->retired[i];
        if (rv->after <= done)
            release_now(r, rv->graph, rv->output);
        else
            vs->retired[w++] = *rv;
    }
    vs->retired_count = w;
}

static void sync(de_renderer *r, de__views *vs) {
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i) {
        const view_main *m = &vs->main[i];
        view_rs *s = &vs->rs[i];
        if (s->live && (!m->alive || m->gen != s->gen))
            retire(r, vs, s);
        if (m->alive && !s->live) {
            memset(s, 0, sizeof *s);
            s->live = true;
            s->gen = m->gen;
        }
        if (s->live) {
            if (s->copy.max_fps != m->max_fps || s->copy.paused != m->paused)
                s->next_render_ns = 0;
            if (s->copy.hidden != m->hidden) {
                de__view_hidden_retain(m->hidden);
                de__view_hidden_release(s->copy.hidden);
            }
            s->copy = *m;
        }
    }
    if (vs->list_version != vs->version)
        rebuild_list(vs);
    de_mutex_unlock(&vs->lock);
}

/* ---------- Render thread: one view ---------- */

/* Rounds `x` to the nearest u32 in [lo, hi]. */
static u32 round_px(f32 x, u32 lo, u32 hi) {
    const f32 v = floorf(x + 0.5f);
    const u32 u = v <= (f32)lo ? lo : v >= (f32)hi ? hi : (u32)v;
    return u;
}

/* The internal size of a `vw` x `vh` viewport at `scale`. Above 1 (supersampling, DENG-1113) the
 * scale first drops to fit the memory budget; at or below 1 it is the size it always was. */
static void internal_px(const de_renderer *r, u32 vw, u32 vh, f32 scale, u32 *w, u32 *h) {
    const f32 s = de__render_supersample_scale(&r->caps, vw, vh, scale);
    *w = round_px((f32)vw * s, 1u, 16384u);
    *h = round_px((f32)vh * s, 1u, 16384u);
}

/* The viewport of `vp` (normalised) in a `w` x `h` target, in whole pixels, at least 1 x 1. */
static void viewport_px(const f32 vp[4], u32 w, u32 h, u32 out[4]) {
    const u32 x0 = round_px(vp[0] * (f32)w, 0, w - 1u);
    const u32 y0 = round_px(vp[1] * (f32)h, 0, h - 1u);
    const u32 x1 = round_px((vp[0] + vp[2]) * (f32)w, x0 + 1u, w);
    const u32 y1 = round_px((vp[1] + vp[3]) * (f32)h, y0 + 1u, h);
    out[0] = x0;
    out[1] = y0;
    out[2] = x1 - x0;
    out[3] = y1 - y0;
}

static void matrices(const de__rw_view *cam, const u32 vp[4], de__view_frame *vf) {
    const de_affine inv = de_affine_inverse(&cam->transform);
    vf->view_matrix = de_affine_to_m4(&inv);
    const f32 aspect = (f32)vp[2] / (f32)vp[3];
    const f32 near_z = cam->camera.near_z > 0.0f ? cam->camera.near_z : 0.1f;
    if (cam->camera.projection == DE_PROJ_ORTHOGRAPHIC) {
        const f32 hh = (cam->camera.ortho_height > 0.0f ? cam->camera.ortho_height : 10.0f) * 0.5f;
        vf->proj = de_m4_ortho_rz(-hh * aspect, hh * aspect, -hh, hh, near_z, DE__VIEW_ORTHO_FAR);
    } else {
        const f32 fov = cam->camera.fov_y > 0.0f ? cam->camera.fov_y : 1.0471976f;
        vf->proj = de_m4_perspective_rz(fov, aspect, near_z);
    }
    vf->view_proj = de_m4_mul(&vf->proj, &vf->view_matrix);
}

/* One implementation supplies Extract layout and the matching render-frame matrices. */
static void camera_metadata(de_renderer *r, const de__render_world_frame *world,
                            const de__rw_view *camera, de__view_frame *vf) {
    de__rw_view snapped = *camera;
    if (vf->pixel_art && vf->pixel_art->snap_camera &&
        snapped.camera.projection == DE_PROJ_ORTHOGRAPHIC) {
        de_dvec3 position = snapped.has_position ? snapped.position
                                                 : (de_dvec3){world->origin.x + snapped.offset.x,
                                                              world->origin.y + snapped.offset.y,
                                                              world->origin.z + snapped.offset.z};
        f64 texel = (snapped.camera.ortho_height > 0 ? snapped.camera.ortho_height : 10) /
                    vf->pixel_art->internal_height;
        position = de__pixel_snap(position, r->plane_2d, texel, &vf->pixel_residual);
        snapped.offset = de_dv3_relative(position, world->origin);
        snapped.transform.m[9] = snapped.offset.x;
        snapped.transform.m[10] = snapped.offset.y;
        snapped.transform.m[11] = snapped.offset.z;
    }
    u32 vp[4] = {0, 0, vf->pixel_art ? vf->pixel_art->internal_width : vf->viewport_px[2],
                 vf->pixel_art ? vf->pixel_art->internal_height : vf->viewport_px[3]};
    matrices(&snapped, vp, vf);
    if (vf->pixel_art && vf->pixel_art->smooth_subpixel_scroll) {
        vf->proj.m[0] *= (f32)vf->pixel_art->internal_width / vf->width;
        vf->proj.m[5] *= (f32)vf->pixel_art->internal_height / vf->height;
        vf->view_proj = de_m4_mul(&vf->proj, &vf->view_matrix);
    }
}
/* DENG-917: under vs->lock, after the pixel-art sizes are set. Only swapchain views have insets. */
static void pixel_safe_area(de_renderer *r, const de__views *vs, const view_main *m, u32 tw,
                            u32 th, de__view_frame *vf) {
    if (!m->pixel_art || !m->pixel.fit_safe_area || m->target.id)
        return;
    de_window_insets in = {0};
    if (vs->test_safe_set)
        in = vs->test_safe;
    else if (r->window.id)
        in = de_window_safe_area(r->window);
    vf->pixel_safe_area = true;
    (void)de__pixel_safe_rect(vf->viewport_px, tw, th, in, vf->pixel_safe);
}
void de__views_test_safe_area(de_renderer *r, const de_window_insets *insets) {
    de__views *vs = r != NULL ? r->views : NULL;
    if (vs == NULL)
        return;
    de_mutex_lock(&vs->lock);
    vs->test_safe_set = insets != NULL;
    vs->test_safe = insets != NULL ? *insets : (de_window_insets){0};
    de_mutex_unlock(&vs->lock);
}
static de_view_frame_info metadata(const de__view_frame *vf) {
    de_view_frame_info out = {.view = vf->view,
                              .frame_index = vf->frame_index,
                              .extract_frame = vf->world ? vf->world->frame : 0,
                              .ring_index = (u32)(vf->frame_index % vf->renderer->frames_in_flight),
                              .frames_in_flight = vf->renderer->frames_in_flight,
                              .layer_mask = vf->layer_mask,
                              .light_mask = ~vf->excluded_light_mask,
                              .display = vf->display,
                              .render_origin = vf->world ? vf->world->origin : (de_dvec3){0},
                              .view_matrix = vf->view_matrix,
                              .projection = vf->proj,
                              .view_projection = vf->view_proj,
                              .internal_width = vf->width,
                              .internal_height = vf->height,
                              .output_width = vf->output_width,
                              .output_height = vf->output_height,
                              .viewport_px = {(f32)vf->viewport_px[0], (f32)vf->viewport_px[1],
                                              (f32)vf->viewport_px[2], (f32)vf->viewport_px[3]},
                              .content_px = {0, 0, (f32)vf->output_width, (f32)vf->output_height},
                              .pixel_residual = vf->pixel_residual};
    if (vf->pixel_art) {
        out.pixel_art = true;
        out.pixel = *vf->pixel_art;
        de__pixel_layout fit = de__pixel_layout_make(
            out.pixel.internal_width, out.pixel.internal_height, out.output_width,
            out.output_height, out.pixel.integer_scale_only);
        if (vf->pixel_safe_area)
            fit = de__pixel_layout_in(out.pixel.internal_width, out.pixel.internal_height,
                                      vf->pixel_safe, out.pixel.integer_scale_only);
        out.content_px = (de_vec4){fit.x, fit.y, fit.width, fit.height};
    }
    return out;
}
void de__views_freeze(de_renderer *r, de__render_world_frame *world) {
    de__views *vs = views_of(r);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i) {
        de__view_hidden_release(world->frozen_hidden[i]);
        world->frozen_hidden[i] = NULL;
    }
    world->frozen_view_count = 0;
    if (!vs)
        return;
    u32 output_w, output_h;
    de_renderer_output_size(r, &output_w, &output_h);
    de_render_settings settings;
    de_mutex_lock(&r->lock);
    settings = r->settings;
    de_mutex_unlock(&r->lock);
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i) {
        const view_main *m = &vs->main[i];
        if (!m->alive || m->capture)
            continue;
        const de_view v = make_handle(i, m->gen);
        const de__rw_view *cam = NULL;
        for (u32 k = 0; k < world->view_count; ++k) {
            de_view want = world->views[k].camera.view;
            if ((want.id ? want.id : vs->main_view.id) == v.id) {
                cam = &world->views[k];
                break;
            }
        }
        if (!cam)
            continue;
        u32 tw = output_w, th = output_h;
        if (m->target.id) {
            const de__gpu_texture *target = de__gpu_get_texture(r->dev, m->target);
            if (!target)
                continue;
            tw = target->width;
            th = target->height;
        }
        if (!tw || !th)
            continue;
        de_render_settings eff = effective_settings(r, m, &settings);
        de__view_frame vf = {.renderer = r,
                             .world = world,
                             .view = v,
                             .layer_mask = m->layer_mask,
                             .excluded_light_mask = m->excluded_light_mask,
                             .display = m->display};
        viewport_px(m->viewport, tw, th, vf.viewport_px);
        view_main *mw = &vs->main[i];
        eff.render_scale = dynres_scale_of(mw, &eff);
        internal_px(r, vf.viewport_px[2], vf.viewport_px[3], eff.render_scale, &vf.width,
                    &vf.height);
        /* DENG-1140: the output is the viewport, whatever the internal size. */
        vf.output_width = vf.viewport_px[2];
        vf.output_height = vf.viewport_px[3];
        if (m->pixel_art) {
            vf.pixel_art = &m->pixel;
            u32 border = m->pixel.smooth_subpixel_scroll ? 2 : 0;
            vf.width = m->pixel.internal_width + border;
            vf.height = m->pixel.internal_height + border;
            vf.output_width = vf.viewport_px[2];
            vf.output_height = vf.viewport_px[3];
        }
        pixel_safe_area(r, vs, m, tw, th, &vf);
        camera_metadata(r, world, cam, &vf);
        u32 at = world->frozen_view_count++;
        world->frozen_views[at] = metadata(&vf);
        world->frozen_hidden[at] = de__view_hidden_retain(m->hidden);
        world->frozen_views[at].frame_index = UINT64_MAX;
        world->frozen_views[at].ring_index = UINT32_MAX;
        world->frozen_settings[at] = eff;
        world->frozen_targets[at] = m->target;
    }
    de_mutex_unlock(&vs->lock);
}
bool de_view_layout_info(de_renderer *r, de_view view, de_view_frame_info *out) {
    if (out)
        memset(out, 0, sizeof *out);
    de__views *vs = views_of(r);
    if (!vs || !out)
        return false;
    u32 width, height;
    de_renderer_output_size(r, &width, &height);
    de_render_settings settings;
    de_mutex_lock(&r->lock);
    settings = r->settings;
    de_mutex_unlock(&r->lock);
    de_mutex_lock(&vs->lock);
    if (!view.id)
        view = vs->main_view;
    const view_main *m = main_peek(vs, view); /* a query: it does not mark the view dirty */
    if (!m) {
        de_mutex_unlock(&vs->lock);
        return false;
    }
    if (m->target.id) {
        const de__gpu_texture *t = de__gpu_get_texture(r->dev, m->target);
        if (!t) {
            de_mutex_unlock(&vs->lock);
            return false;
        }
        width = t->width;
        height = t->height;
    }
    if (!width || !height) {
        de_mutex_unlock(&vs->lock);
        return false;
    }
    de__view_frame vf = {.renderer = r,
                         .view = view,
                         .layer_mask = m->layer_mask,
                         .excluded_light_mask = m->excluded_light_mask,
                         .display = m->display};
    viewport_px(m->viewport, width, height, vf.viewport_px);
    settings = effective_settings(r, m, &settings);
    if (m->dr_on && settings.dynamic_res_target_ms > 0.0f && !m->pixel_art)
        settings.render_scale = m->dr_scale; /* what the last extract chose (DENG-1280) */
    internal_px(r, vf.viewport_px[2], vf.viewport_px[3], settings.render_scale, &vf.width,
                &vf.height);
    /* DENG-1140: the output is the viewport, whatever the internal size. */
    vf.output_width = vf.viewport_px[2];
    vf.output_height = vf.viewport_px[3];
    if (m->pixel_art) {
        vf.pixel_art = &m->pixel;
        u32 border = m->pixel.smooth_subpixel_scroll ? 2 : 0;
        vf.width = m->pixel.internal_width + border;
        vf.height = m->pixel.internal_height + border;
        vf.output_width = vf.viewport_px[2];
        vf.output_height = vf.viewport_px[3];
    }
    pixel_safe_area(r, vs, m, width, height, &vf);
    *out = metadata(&vf);
    out->frame_index = UINT64_MAX;
    out->ring_index = UINT32_MAX;
    de_mutex_unlock(&vs->lock);
    return true;
}
bool de_renderer_extract_view_info(de_renderer *r, de_view view, de_view_frame_info *out) {
    if (out)
        memset(out, 0, sizeof *out);
    const de__render_world_frame *f = r && r->render_world ? r->render_world->filling : NULL;
    if (!f || !out)
        return false;
    for (u32 i = 0; i < f->frozen_view_count; ++i)
        if (f->frozen_views[i].view.id == view.id) {
            *out = f->frozen_views[i];
            return true;
        }
    return false;
}
bool de_view_frame_info_get(de_renderer *r, de_view view, de_view_frame_info *out) {
    if (out)
        memset(out, 0, sizeof *out);
    const de__views *vs = views_of(r);
    if (!vs || !vs->building || !out || vs->building->view.id != view.id)
        return false;
    const de__view_frame *vf = vs->building;
    /* Internal dimensions stay fixed even after pixel.upscale changes vf.width/height. */
    if (vf->world)
        for (u32 i = 0; i < vf->world->frozen_view_count; ++i)
            if (vf->world->frozen_views[i].view.id == view.id) {
                *out = vf->world->frozen_views[i];
                out->frame_index = vf->frame_index;
                out->ring_index = (u32)(vf->frame_index % r->frames_in_flight);
                return true;
            }
    *out = metadata(vf);
    return true;
}

/* Logs a view failure once until the view works again. */
static void view_failed(de_renderer *r, view_rs *s, const char *what) {
    if (!s->failed_logged) {
        const de_error *e = de_error_last();
        DE_ERROR(r->log, "renderer: view \"%s\": %s: %s", s->copy.name, what,
                 e != NULL ? e->message : "?");
    }
    s->failed_logged = true;
}

/* Makes the view's graph and output texture of the right size. */
static bool ensure_objects(de_renderer *r, view_rs *s) {
    if (s->graph == NULL) {
        char name[48];
        snprintf(name, sizeof name, "view:%s", s->copy.name);
        if (de__rg_create(&(de__rg_desc){.allocator = r->alloc, .device = r->dev, .name = name},
                          &s->graph) != DE_OK) {
            view_failed(r, s, "render graph");
            return false;
        }
    }
    /* DENG-1140: the output is always the viewport in output pixels, whatever the internal size
     * (render_scale, upscaler, pixel art): the view renders internally, "view.output_resolve"
     * scales into it, and the UI is drawn on it at full output resolution. */
    const u32 output_w = s->vp[2], output_h = s->vp[3];
    if (DE_HANDLE_VALID(s->output) && s->out_w == output_w && s->out_h == output_h)
        return true;
    if (DE_HANDLE_VALID(s->output))
        de_gpu_texture_destroy(r->dev, s->output); /* deferred until the GPU is done with it */
    char name[48];
    snprintf(name, sizeof name, "view:%s output", s->copy.name);
    s->output = de_gpu_texture_create(
        r->dev, &(de_gpu_texture_desc){.format = DE__VIEW_OUTPUT_FORMAT,
                                       .width = output_w,
                                       .height = output_h,
                                       .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED |
                                                DE_USAGE_COPY_SRC,
                                       .name = name});
    s->out_access = DE_ACCESS_NONE;
    s->out_w = output_w;
    s->out_h = output_h;
    if (!DE_HANDLE_VALID(s->output)) {
        s->out_w = s->out_h = 0;
        view_failed(r, s, "output texture");
        return false;
    }
    return true;
}

/* The access a render-to-texture target is in before view `slot` this frame: what an earlier view
 * of this frame with the same target left it in, else what this view left it in. */
static u32 target_access_before(const de__views *vs, u32 slot, u32 pos) {
    const view_rs *s = &vs->rs[slot];
    for (u32 k = pos; k-- > 0;) {
        const view_rs *o = &vs->rs[vs->order[k]];
        if (o->ok && o->copy.target.id == s->copy.target.id)
            return DE_ACCESS_SHADER_READ;
    }
    return s->target_access;
}

/* Explicitly declare bindless GPU material inputs. The main kick snapshots the
 * handles/layers: the render thread never reads mutable material records. */
static de_result material_sample_reads(de_renderer *r, de__views *vs, de_rg *g, u32 pos,
                                       u32 receiver_mask) {
    u32 count = 0;
    const de__material_sample *samples = de__gpu_scene_material_samples(r->gpu_scene, &count);
    for (u32 i = 0; i < count; ++i) {
        if (receiver_mask && !(samples[i].layer_mask & receiver_mask))
            continue;
        for (u32 k = 0; k < vs->order_count; ++k) {
            const view_rs *producer = &vs->rs[vs->order[k]];
            if (producer->copy.target.id != samples[i].texture.id)
                continue;
            if (k >= pos || !producer->ok)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "GPU material texture feedback, unordered or failed producer view");
        }
        de_rg_resource input = de_rg_import_texture(g, samples[i].texture, DE_ACCESS_SHADER_READ);
        /* Any graphics/compute shader can evaluate the common material block,
         * including RT, shadows, transparency and custom material models. */
        for (u32 p = 0; p < g->pass_count; ++p)
            if (g->passes[p]->queue != DE_QUEUE_COPY)
                de_rg_read(g->passes[p], input, DE_ACCESS_SHADER_READ);
        de_rg_export(g, input, DE_ACCESS_SHADER_READ);
    }
    return DE_OK;
}

/* Builds, compiles and executes the graph of the view at position `pos` of the order. */
static bool prepare_hidden(de_renderer *r, view_rs *s, de__view_frame *vf) {
    const u32 count = de__view_hidden_count(vf->hidden);
    if (!count)
        return true;
    const u32 ring = (u32)(vf->frame_index % r->frames_in_flight);
    if (s->hidden_capacity[ring] < count) {
        u32 cap = 64;
        while (cap < count) {
            if (cap > UINT32_MAX / 2) {
                cap = count;
                break;
            }
            cap *= 2;
        }
        const de_gpu_buffer next =
            de_gpu_buffer_create(r->dev, &(de_gpu_buffer_desc){.size = (u64)cap * sizeof(u64),
                                                               .stride = sizeof(u64),
                                                               .usage = DE_USAGE_STORAGE,
                                                               .memory = DE_MEM_UPLOAD,
                                                               .name = "view hidden entity IDs"});
        if (!next.id)
            return false;
        de_gpu_buffer_destroy(r->dev, s->hidden_buffers[ring]);
        s->hidden_buffers[ring] = next;
        s->hidden_capacity[ring] = cap;
    }
    vf->hidden_buffer = s->hidden_buffers[ring];
    void *mapped = de_gpu_buffer_map(r->dev, vf->hidden_buffer);
    if (!mapped)
        return false;
    memcpy(mapped, de__view_hidden_ids(vf->hidden), (size_t)count * sizeof(u64));
    return true;
}

static void render_view(de_renderer *r, de__views *vs, de_arena *arena,
                        const de__render_world_frame *world, u32 pos, u64 frame_index) {
    const u32 slot = vs->order[pos];
    view_rs *s = &vs->rs[slot];
    const de_view handle = make_handle(slot, s->gen);
    s->ok = false;

    const de_view_frame_info *frozen = NULL;
    u32 frozen_index = 0;
    for (u32 i = 0; world && i < world->frozen_view_count; ++i)
        if (world->frozen_views[i].view.id == handle.id) {
            frozen = &world->frozen_views[i];
            frozen_index = i;
            break;
        }
    if (frozen) {
        s->copy.pixel_art = frozen->pixel_art;
        s->copy.pixel = frozen->pixel;
        s->copy.layer_mask = frozen->layer_mask;
        s->copy.excluded_light_mask = ~frozen->light_mask;
        s->copy.display = frozen->display;
        s->copy.target = world->frozen_targets[frozen_index];
    }
    /* Where it goes: its target, or the swapchain / offscreen target. */
    u32 tw = vs->out_w, th = vs->out_h;
    de_gpu_format tfmt = vs->out_format;
    const bool rtt = DE_HANDLE_VALID(s->copy.target);
    if (rtt) {
        const de__gpu_texture *t = de__gpu_get_texture(r->dev, s->copy.target);
        if (t == NULL) {
            (void)DE_FAIL(DE_ERR_INVALID_ARGUMENT, "the target texture was destroyed");
            view_failed(r, s, "render-to-texture target");
            return;
        }
        tw = t->width;
        th = t->height;
        tfmt = t->format;
    }
    if (tw == 0 || th == 0)
        return;
    s->eff = effective_settings(r, &s->copy, &r->frame);
    if (!frozen) { /* no extract chose the scale (DENG-1280): the controller does it here */
        de_mutex_lock(&vs->lock);
        s->eff.render_scale = dynres_scale_of(&vs->main[slot], &s->eff);
        de_mutex_unlock(&vs->lock);
    }
    viewport_px(s->copy.viewport, tw, th, s->vp);
    internal_px(r, s->vp[2], s->vp[3], s->eff.render_scale, &s->w, &s->h);
    if (s->copy.pixel_art) {
        u32 border = s->copy.pixel.smooth_subpixel_scroll ? 2 : 0;
        s->w = s->copy.pixel.internal_width + border;
        s->h = s->copy.pixel.internal_height + border;
    }
    if (frozen) {
        s->eff = world->frozen_settings[frozen_index];
        s->vp[0] = (u32)frozen->viewport_px.x;
        s->vp[1] = (u32)frozen->viewport_px.y;
        s->vp[2] = (u32)frozen->viewport_px.z;
        s->vp[3] = (u32)frozen->viewport_px.w;
        s->w = frozen->internal_width;
        s->h = frozen->internal_height;
    }
    const bool full = s->vp[0] == 0 && s->vp[1] == 0 && s->vp[2] == tw && s->vp[3] == th;
    if (rtt && !de__composite_ready(vs->composite)) {
        if (!s->failed_logged)
            DE_WARN(r->log, "renderer: view \"%s\" cannot reach its target without the composite",
                    s->copy.name);
        s->failed_logged = true;
        return;
    }
    if (!s->copy.capture && de__pt_prepare(r, &s->eff) != DE_OK) {
        view_failed(r, s, "path tracer pipelines");
        return;
    }
    if (!ensure_objects(r, s))
        return;

    de_rg *g = s->graph;
    if (de__rg_begin(g, arena) != DE_OK) {
        view_failed(r, s, "graph begin");
        return;
    }
    de__view_frame vf;
    memset(&vf, 0, sizeof vf);
    vf.renderer = r;
    vf.view = handle;
    vf.graph = g;
    vf.name = s->copy.name;
    vf.world = world;
    vf.camera = s->copy.capture ? &s->copy.capture_camera : &world->views[s->camera];
    vf.probe_capture = s->copy.capture;
    vf.settings = &s->eff;
    vf.post = de__post_settings_resolve(&s->copy.post);
    vf.frame_index = frame_index;
    vf.width = s->w;
    vf.height = s->h;
    vf.output_width = s->out_w;
    vf.output_height = s->out_h;
    if (s->copy.pixel_art)
        vf.pixel_art = &s->copy.pixel;
    memcpy(vf.viewport_px, s->vp, sizeof vf.viewport_px);
    vf.layer_mask = s->copy.layer_mask;
    vf.excluded_light_mask = s->copy.excluded_light_mask;
    vf.display = s->copy.display;
    vf.hidden = frozen ? world->frozen_hidden[frozen_index] : s->copy.hidden;
    if (!prepare_hidden(r, s, &vf)) {
        de__rg_reset(g);
        view_failed(r, s, "hidden entity upload");
        return;
    }
    camera_metadata(r, world, vf.camera, &vf);
    if (frozen) {
        vf.view_matrix = frozen->view_matrix;
        vf.proj = frozen->projection;
        vf.view_proj = frozen->view_projection;
        vf.pixel_residual = frozen->pixel_residual;
        if (vf.pixel_art && frozen->pixel_art && frozen->pixel.fit_safe_area &&
            !DE_HANDLE_VALID(s->copy.target)) {
            vf.pixel_safe_area = true;
            vf.pixel_content = frozen->content_px;
        }
    }
    vf.prev_view_proj = s->has_prev ? s->prev_view_proj : vf.view_proj;
    vf.unjittered_proj = vf.proj;
    vf.unjittered_view_proj = vf.view_proj;
    de__upscalers_prepare(&vf);
    if (vf.pixel_art && vf.pixel_art->snap_sprites) {
        vf.pixel_grid = (de__pixel_snap_grid){
            .camera = {world->origin.x + vf.camera->offset.x, world->origin.y + vf.camera->offset.y,
                       world->origin.z + vf.camera->offset.z},
            .texel = (vf.camera->camera.ortho_height > 0 ? vf.camera->camera.ortho_height : 10) /
                     vf.pixel_art->internal_height,
            .plane = r->plane_2d,
            .enabled = true};
    }
    vf.prev_pixel_grid = s->has_prev ? s->prev_pixel_grid : vf.pixel_grid;
    const u32 t_access = rtt ? target_access_before(vs, slot, pos) : DE_ACCESS_NONE;
    de_rg_resource target_res = {0};
    if (rtt) {
        target_res = de_rg_import_texture(g, s->copy.target, t_access);
        de_rg_set_name(g, target_res, "view.target");
    }
    vf.output = de_rg_import_texture(g, s->output, s->out_access);
    de_rg_set_name(g, vf.output, "view.output");
    vf.color = vf.output;
    /* DENG-1140: a view whose internal size is not its output size renders into a transient
     * (pixel art, a temporal upscaler, render_scale != 1); "view.output_resolve" brings it to the
     * output before the UI. */
    if (s->copy.pixel_art || vf.width != vf.output_width || vf.height != vf.output_height) {
        vf.color = de_rg_create_texture(
            g, &(de_gpu_texture_desc){.width = s->w,
                                      .height = s->h,
                                      .format = DE__VIEW_OUTPUT_FORMAT,
                                      .usage = DE_USAGE_RENDER_TARGET | DE_USAGE_SAMPLED,
                                      .name = "pixel.internal"});
    }
    vf.initial_color = vf.color;
    vf.color_format = DE__VIEW_OUTPUT_FORMAT;

    /* PT retains only canonical GPU scene/TLAS declarations; unused visibility work is culled. */
    /* DENG-1211: the lighting diagnostics (lightComplexity, shadowCascades) keep the shadow and
     * lighting stages, whose lighting stage makes the view's colour; the material
     * visualizations skip them. Neither path traces. */
    const bool lighting_debug = vf.display.mode == DE_VIEW_RENDER_LIGHT_COMPLEXITY ||
                                vf.display.mode == DE_VIEW_RENDER_SHADOW_CASCADES;
    const bool diagnostic = vf.display.mode != DE_VIEW_RENDER_LIT && !lighting_debug;
    const bool path =
        !diagnostic && !lighting_debug && de__pt_enabled(r, vf.settings) && !vf.probe_capture;
    if (!diagnostic && !path && de__rt_effects_prepare(r, vf.settings, vf.probe_capture) != DE_OK) {
        view_failed(r, s, "hybrid RT pipelines");
        return;
    }
    bool path_started = false;
    /* The stages and hooks, in slot, order, phase and registration order. */
    vs->building = &vf;
    for (u32 i = 0; i < vs->list_count; ++i) {
        const seq_entry *e = &vs->list[i];
        /* Material visualizations retain the resolve's original emission and G-buffer.
         * Output hooks still run: editor readback is one of them, not a UI drawing pass. */
        if (diagnostic && e->slot > DE__VIEW_SLOT_VISIBILITY && e->slot < DE__VIEW_SLOT_POST)
            continue;
        if ((vf.display.disabled_features & DE_VIEW_DISABLE_POST_EFFECTS) && !e->hook &&
            e->slot == DE__VIEW_SLOT_POST && strcmp(e->name, "post.tonemap") != 0)
            continue;
        if (path && e->slot < DE__VIEW_SLOT_POST &&
            (e->hook ||
             (strcmp(e->name, "gpu_scene.view") != 0 && strcmp(e->name, "vis.frame") != 0 &&
              strcmp(e->name, "RT.BuildTLAS") != 0)))
            continue;
        if (path && e->slot >= DE__VIEW_SLOT_POST && !path_started) {
            de__pt_build(&vf, r->pt);
            path_started = true;
        }
        if (e->hook)
            e->hook_fn(g, handle, e->user);
        else
            e->stage(&vf, e->user);
    }
    if (path && !path_started)
        de__pt_build(&vf, r->pt);
    vs->building = NULL;
    de__gpu_scene_view_instances(r->gpu_scene, (de_gpu_buffer){0});

    /* "view.output_resolve" normally did this before the UI; a later stage that replaced
     * `color` still reaches the output. */
    resolve_to_output(&vf, vs, arena);
    if (rtt) {
        const de__composite_item it = {
            .src = vf.output, .rect = {(f32)s->vp[0], (f32)s->vp[1], (f32)s->vp[2], (f32)s->vp[3]}};
        (void)de__composite_add(vs->composite, g, arena, "view.to_target", target_res, tfmt,
                                full ? (const f32[4]){0.0f, 0.0f, 0.0f, 1.0f} : NULL, &it, 1);
    }
    if (rtt)
        de_rg_export(g, target_res, DE_ACCESS_SHADER_READ);
    de_rg_export(g, vf.output, DE_ACCESS_SHADER_READ);

    bool shadow_attempted = false;
    de_result res = material_sample_reads(r, vs, g, pos, vf.layer_mask);
    if (res == DE_OK)
        res = de__rg_finalize(g);
    if (res == DE_OK)
        res = de__rg_compile(g);
    if (res == DE_OK) {
        /* Logical texture retirement removes its storage views from future Metal
         * residency declarations. Already recorded command lists retain their native
         * declarations until completion (mtl_residency.m). Deferred destruction therefore
         * does not require draining unrelated queues before recording this graph. */
        shadow_attempted = true;
        res = de__rg_execute(g, &(de__rg_execute_desc){.frame_index = frame_index});
        /* Submitted (perhaps partly): the states below are what the epilogue leaves, or, when a
         * list failed, unknown, so the next frame discards. */
        const u32 after = res == DE_OK ? DE_ACCESS_SHADER_READ : DE_ACCESS_NONE;
        s->out_access = after;
        if (rtt)
            s->target_access = after;
        s->ok = res == DE_OK;
    }
    de__pt_complete(r->pt, vf.view, frame_index, res == DE_OK);
    de__upscalers_complete(r, vf.view, frame_index, res == DE_OK);
    de__csm_complete(r->csm, vf.view, g, shadow_attempted, res == DE_OK);
    de__shadow_atlas_complete(r->shadow_atlas, vf.view, g, shadow_attempted, res == DE_OK);
    de__ssr_view_complete(r->ssr, vf.view, frame_index, res == DE_OK);
    de__contact_complete(r->contact, vf.view, g, shadow_attempted);
    de__restir_di_complete(r->restir_di, vf.view, g, frame_index, res == DE_OK);
    de__gtao_complete(r->gtao, vf.view, g, shadow_attempted, res == DE_OK);
    de__rt_gi_complete(r->rt_gi, vf.view, g, frame_index, res == DE_OK);
    de__irradiance_view_complete(r, vf.view, res == DE_OK);
    de__ssgi_view_complete(r->ssgi, vf.view, frame_index, res == DE_OK);
    de__rg_reset(g);
    if (res != DE_OK) {
        view_failed(r, s, "frame graph");
        return;
    }
    s->failed_logged = false;
    ++s->executed;
    s->prev_view_proj = vf.view_proj;
    s->prev_pixel_grid = vf.pixel_grid;
    s->has_prev = true;
}

/* ---------- Render thread: the frame ---------- */

/* Binds each camera of `world` to its view (zero: the main view); the first camera wins. */
static void bind_cameras(de__views *vs, const de__render_world_frame *world) {
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        vs->rs[i].active = false;
    if (world == NULL)
        return;
    for (u32 k = 0; k < world->view_count; ++k) {
        const de_view want = world->views[k].camera.view;
        view_rs *s = rs_of(vs, DE_HANDLE_VALID(want) ? want : vs->main_view);
        if (s != NULL && !s->active) {
            s->active = true;
            s->camera = k;
        }
    }
}

/* The active views by (order, creation sequence). */
static void sort_views(de__views *vs) {
    u32 n = 0;
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        if (vs->rs[i].live && vs->rs[i].active)
            vs->order[n++] = i;
    for (u32 i = 1; i < n; ++i) {
        const u32 x = vs->order[i];
        const view_rs *a = &vs->rs[x];
        u32 j = i;
        while (j > 0) {
            const view_rs *b = &vs->rs[vs->order[j - 1]];
            if (b->copy.order < a->copy.order ||
                (b->copy.order == a->copy.order && b->copy.seq <= a->copy.seq))
                break;
            vs->order[j] = vs->order[j - 1];
            --j;
        }
        vs->order[j] = x;
    }
    vs->order_count = n;
}

/* DENG-1280: feeds the controller of the view of `s` with the newest published GPU time of its
 * graph (each frame's timing once; they arrive a frame or two late) and records its scale in the
 * stats. */
static void dynres_feed(de_renderer *r, de__views *vs, const view_rs *s, u32 slot) {
    const de__rg_timings *t = de__rg_timings_get(s->graph);
    de_mutex_lock(&vs->lock);
    view_main *m = &vs->main[slot];
    if (m->alive && m->gen == s->gen && m->dr_on) {
        if (r->stats.dynamic_res_scale == 0.0f || m->dr_scale < r->stats.dynamic_res_scale)
            r->stats.dynamic_res_scale = m->dr_scale;
        if (t != NULL && t->valid && t->frame_index != m->dr.last_frame) {
            m->dr.last_frame = t->frame_index;
            de__dynres_update(&m->dr, m->dr_target, m->dr_min, m->dr_max, t->gpu_ms);
        }
    }
    de_mutex_unlock(&vs->lock);
}

/* DENG-1288: the controller reads the graph's GPU time, which exists only while r.rg_gpu_timers is
 * on. While a live view runs the controller the timers are forced on; once none does, they go back
 * off if this system turned them on (a game that set the cvar itself keeps what it set). */
static void dynres_timers(de__views *vs) {
    de_cvar cv = de_cvar_find("r.rg_gpu_timers");
    if (!DE_HANDLE_VALID(cv))
        return;
    bool want = false;
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX && !want; ++i)
        want = vs->main[i].alive && vs->main[i].dr_on;
    de_mutex_unlock(&vs->lock);
    if (want && !de_cvar_bool(cv)) {
        if (de_cvar_set(cv, "1") == DE_OK)
            vs->dr_timers_forced = true;
    } else if (!want && vs->dr_timers_forced) {
        vs->dr_timers_forced = false;
        if (de_cvar_bool(cv))
            (void)de_cvar_set(cv, "0");
    }
}

/* DENG-1167: the GPU spans of the graphs in the frame's stats, to find the idle between them. */
typedef struct stat_spans {
    u32 n;
    bool mixed; /* timings of different frames */
    u64 frame;
    f64 begin[DE__VIEW_MAX + 2u], end[DE__VIEW_MAX + 2u];
} stat_spans;

/* Appends the published timings of `g` to the frame's stats. */
static void add_stats(de_renderer *r, de__views *vs, const de_rg *g, u32 *count, stat_spans *sp) {
    const de__rg_timings *t = de__rg_timings_get(g);
    if (t == NULL || !t->valid)
        return;
    r->stats.gpu_ms += t->gpu_ms;
    r->stats.gpu_gap_ms += t->gap_ms;
    r->stats.cpu_record_ms += t->cpu_record_ms;
    if (t->gpu_ms > 0.0f && sp->n < DE__VIEW_MAX + 2u) {
        if (sp->n > 0 && t->frame_index != sp->frame)
            sp->mixed = true;
        sp->frame = t->frame_index;
        sp->begin[sp->n] = t->gpu_begin_ms;
        sp->end[sp->n] = t->gpu_end_ms;
        ++sp->n;
    }
    const u32 need = *count + t->pass_count;
    if (need > vs->stat_cap) {
        u32 cap = vs->stat_cap != 0 ? vs->stat_cap : 32u;
        while (cap < need)
            cap *= 2u;
        const char **names = (const char **)DE_ALLOC(r->alloc, sizeof(char *) * cap,
                                                     DE_ALIGNOF(const char *), DE_MEM_RENDER);
        f32 *ms = (f32 *)DE_ALLOC(r->alloc, sizeof(f32) * cap, DE_ALIGNOF(f32), DE_MEM_RENDER);
        if (names == NULL || ms == NULL) {
            if (names != NULL)
                DE_FREE(r->alloc, (void *)names, sizeof(char *) * cap);
            if (ms != NULL)
                DE_FREE(r->alloc, ms, sizeof(f32) * cap);
            return;
        }
        if (*count > 0) {
            memcpy((void *)names, (const void *)vs->stat_names, sizeof(char *) * *count);
            memcpy(ms, vs->stat_ms, sizeof(f32) * *count);
        }
        if (vs->stat_cap > 0) {
            DE_FREE(r->alloc, (void *)vs->stat_names, sizeof(char *) * vs->stat_cap);
            DE_FREE(r->alloc, vs->stat_ms, sizeof(f32) * vs->stat_cap);
        }
        vs->stat_names = names;
        vs->stat_ms = ms;
        vs->stat_cap = cap;
    }
    for (u32 i = 0; i < t->pass_count; ++i) {
        vs->stat_names[*count + i] = t->pass_names[i];
        vs->stat_ms[*count + i] = t->pass_gpu_ms[i];
    }
    *count = need;
}

/* DENG-1167: gpu_idle_ms and gpu_frame_ms from the graphs' spans (insertion sort by start; at
 * most DE__VIEW_MAX + 2 spans). */
static void stats_idle(de_renderer *r, stat_spans *sp) {
    if (sp->n == 0 || sp->mixed)
        return;
    for (u32 i = 1; i < sp->n; ++i)
        for (u32 j = i; j > 0 && sp->begin[j] < sp->begin[j - 1u]; --j) {
            const f64 b = sp->begin[j], e = sp->end[j];
            sp->begin[j] = sp->begin[j - 1u];
            sp->end[j] = sp->end[j - 1u];
            sp->begin[j - 1u] = b;
            sp->end[j - 1u] = e;
        }
    f64 idle = 0.0, reach = sp->end[0];
    for (u32 i = 1; i < sp->n; ++i) {
        if (sp->begin[i] > reach)
            idle += sp->begin[i] - reach;
        if (sp->end[i] > reach)
            reach = sp->end[i];
    }
    r->stats.gpu_idle_ms = (f32)idle;
    r->stats.gpu_frame_ms = (f32)(reach - sp->begin[0]);
}

/* The output graph: clear `target`, composite the swapchain views, leave it in `final_access`. */
static de_result render_output(de_renderer *r, de__views *vs, de_arena *arena,
                               de_gpu_texture target, u32 final_access, u64 frame_index) {
    de_rg *g = r->graph;
    de_result res = de__rg_begin(g, arena);
    if (res != DE_OK)
        return res;
    const de_rg_resource dst = de_rg_import_texture(g, target, DE_ACCESS_NONE);
    de_rg_set_name(g, dst, DE_HANDLE_VALID(r->swapchain) ? "swapchain" : "offscreen");
    de__composite_item items[DE__VIEW_MAX];
    u32 n = 0;
    for (u32 k = 0; k < vs->order_count; ++k) {
        const view_rs *s = &vs->rs[vs->order[k]];
        if (DE_HANDLE_VALID(s->copy.target) || !DE_HANDLE_VALID(s->output) ||
            s->out_access != DE_ACCESS_SHADER_READ)
            continue;
        const de_rg_resource src = de_rg_import_texture(g, s->output, DE_ACCESS_SHADER_READ);
        de_rg_set_name(g, src, s->copy.name);
        items[n++] = (de__composite_item){
            .src = src, .rect = {(f32)s->vp[0], (f32)s->vp[1], (f32)s->vp[2], (f32)s->vp[3]}};
    }
    if (n > 0 && !de__composite_ready(vs->composite) && !vs->composite_warned) {
        DE_WARN(r->log, "renderer: %u view(s) rendered but not composited (no composite shader)",
                n);
        vs->composite_warned = true;
    }
    (void)de__composite_add(vs->composite, g, arena, "output", dst, vs->out_format, r->clear_color,
                            items, n);
    de_rg_export(g, dst, final_access);
    res = de__rg_finalize(g);
    if (res == DE_OK)
        res = de__rg_compile(g);
    if (res == DE_OK)
        res = de__rg_execute(g, &(de__rg_execute_desc){.frame_index = frame_index});
    de__rg_reset(g);
    return res;
}

void de__views_set_output_size(de_renderer *r, u32 width, u32 height, de_gpu_format format) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return;
    vs->out_w = width;
    vs->out_h = height;
    vs->out_format = format;
}

de_result de__views_render(de_renderer *r, de_arena *arena, de_gpu_texture target, u32 final_access,
                           u64 frame_index) {
    de__views *vs = r->views;
    sync(r, vs);
    collect_retired(r, vs);
    const de__render_world_frame *world = de__render_world_current(r);
    bind_cameras(vs, world);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        if (vs->rs[i].live && vs->rs[i].copy.capture)
            vs->rs[i].active = true;
    sort_views(vs);
    dynres_timers(vs);

    /* Light-space maps are shared by caster mask. Register all receivers before any graph so
     * capture faces cannot multiply the global update budget or change group quality mid-frame. */
    const de__rw_view *ranking_camera = NULL;
    for (u32 k = 0; k < vs->order_count; ++k) {
        const view_rs *s = &vs->rs[vs->order[k]];
        if (!s->copy.capture && world && s->camera < world->view_count) {
            ranking_camera = &world->views[s->camera];
            break;
        }
    }
    if (!ranking_camera && vs->order_count)
        ranking_camera = &vs->rs[vs->order[0]].copy.capture_camera;
    de__shadow_atlas_frame_begin(r->shadow_atlas, frame_index, ranking_camera);
    for (u32 k = 0; k < vs->order_count; ++k) {
        const view_rs *s = &vs->rs[vs->order[k]];
        const de_render_settings settings = effective_settings(r, &s->copy, &r->frame);
        const de_view handle = make_handle(vs->order[k], s->gen);
        const de__view_hidden *hidden = s->copy.hidden;
        u32 mask = s->copy.layer_mask, excluded_lights = s->copy.excluded_light_mask;
        for (u32 i = 0; world && i < world->frozen_view_count; ++i)
            if (world->frozen_views[i].view.id == handle.id) {
                hidden = world->frozen_hidden[i];
                mask = world->frozen_views[i].layer_mask;
                excluded_lights = ~world->frozen_views[i].light_mask;
                break;
            }
        const de_result registration = de__shadow_atlas_frame_view_policy(
            r->shadow_atlas, handle, mask, settings.shadows, hidden, excluded_lights);
        if (registration != DE_OK)
            DE_ERROR(r->log, "shadow atlas receiver registration: %s", de_result_str(registration));
    }

    r->stats.gpu_ms = 0.0f;
    r->stats.gpu_gap_ms = r->stats.gpu_idle_ms = r->stats.gpu_frame_ms = 0.0f;
    r->stats.cpu_record_ms = 0.0f;
    r->stats.dynamic_res_scale = 0.0f;
    u32 stat_count = 0;
    stat_spans spans = {0};
    /* DENG-1167: the GPU scene's graph, when the timings it published are of this frame's
     * predecessor set (it only runs on frames with uploads; a stale one is left out). */
    const de_rg *scene_graph = de__gpu_scene_graph(r->gpu_scene);
    for (u32 k = 0; k < vs->order_count; ++k) {
        view_rs *s = &vs->rs[vs->order[k]];
        const u64 now = de_time_now_ns();
        if (s->copy.paused || (s->copy.max_fps && now < s->next_render_ns)) {
            s->ok = false;
            continue;
        }
        render_view(r, vs, arena, world, k, frame_index);
        if (s->ok) {
            s->next_render_ns = s->copy.max_fps
                                    ? now + (1000000000ull + s->copy.max_fps - 1u) / s->copy.max_fps
                                    : 0;
            add_stats(r, vs, s->graph, &stat_count, &spans);
            dynres_feed(r, vs, s, vs->order[k]);
        }
    }
    vs->last_order_count = vs->order_count;
    for (u32 k = 0; k < vs->order_count; ++k)
        vs->last_order[k] = make_handle(vs->order[k], vs->rs[vs->order[k]].gen);

    de__probes_after_views(r, arena, frame_index);
    de__irradiance_after_views(r, frame_index);
    const de_result out = render_output(r, vs, arena, target, final_access, frame_index);
    if (out == DE_OK) {
        add_stats(r, vs, r->graph, &stat_count, &spans);
        const de__rg_timings *st = scene_graph != NULL ? de__rg_timings_get(scene_graph) : NULL;
        if (st != NULL && st->valid && spans.n > 0 && st->frame_index == spans.frame)
            add_stats(r, vs, scene_graph, &stat_count, &spans);
        stats_idle(r, &spans);
    } else {
        /* Nothing (or not all) of the output graph ran: the target must still end in its final
         * state (a swapchain image must be presentable). */
        de_gpu_cmd *cmd = de_gpu_cmd_begin(r->dev, DE_QUEUE_GRAPHICS, "frame fallback");
        if (cmd != NULL) {
            const de_gpu_barrier b = {
                .texture = target, .before = DE_ACCESS_NONE, .after = final_access};
            de_gpu_cmd_barriers(cmd, &b, 1);
            (void)de_gpu_queue_submit(r->dev, DE_QUEUE_GRAPHICS,
                                      &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1});
        }
    }
    /* The frame fence: after everything of the frame, on the graphics queue (every graph joins
     * its async queues back to graphics at its end). Exactly once per frame. */
    const de_result fr = de_gpu_queue_submit(
        r->dev, DE_QUEUE_GRAPHICS,
        &(de_gpu_submit){.signal = r->frame_fence, .signal_value = frame_index + 1u});
    r->stats.pass_count = stat_count;
    r->stats.pass_names = stat_count > 0 ? vs->stat_names : NULL;
    r->stats.pass_gpu_ms = stat_count > 0 ? vs->stat_ms : NULL;
    if (out != DE_OK)
        return DE_FAIL_WRAP(out, "renderer: frame %llu: the output graph",
                            (unsigned long long)frame_index);
    return fr == DE_OK ? DE_OK
                       : DE_FAIL_WRAP(fr, "renderer: frame %llu: frame fence",
                                      (unsigned long long)frame_index);
}

/* ---------- Create / destroy ---------- */

de_result de__views_create(de_renderer *r) {
    de__views *vs = DE_NEW(r->alloc, de__views, DE_MEM_RENDER);
    if (vs == NULL)
        return DE_FAIL_WRAP(DE_ERR_OUT_OF_MEMORY, "views");
    memset(vs, 0, sizeof *vs);
    de_mutex_init(&vs->lock);
    r->views = vs;
    de_result res = de__composite_create(r, &vs->composite);
    if (res != DE_OK)
        return res;
    res = de__pixel_create(r, &vs->pixel);
    if (res != DE_OK)
        return res;
    vs->main_view = de_view_create(r, &(de_view_desc){.name = "main"});
    if (!DE_HANDLE_VALID(vs->main_view))
        return DE_FAIL_WRAP(DE_ERR_INTERNAL, "views: the main view");
    /* Temporary view content until the visibility buffer (S13): a debug clear. */
    res = de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, INT32_MIN, "view.debug_clear",
                                  debug_clear_stage, NULL);
    if (res != DE_OK)
        return res;
    /* DENG-1140: the internal colour reaches the output before anything of the output slot. */
    res = de__view_register_stage(r, DE__VIEW_SLOT_OUTPUT, DE__VIEW_ORDER_OUTPUT_RESOLVE,
                                  "view.output_resolve", output_resolve_stage, NULL);
    if (res != DE_OK)
        return res;
    /* DENG-229: the visibility-buffer frame registers its stage "vis.frame". */
    res = de__vis_frame_create(r, &vs->vis);
    if (res != DE_OK)
        return res;
    /* DENG-303: lighting registers its stage "lighting" (after the vis frame of each view). */
    res = de__lighting_create(r, vs->vis, &vs->lighting);
    if (res != DE_OK)
        return res;
    /* DENG-305: the forward transparent pass registers "forward.transparent" (after lighting). */
    res = de__forward_create(r, vs->vis, vs->lighting, &vs->forward);
    if (res != DE_OK)
        return res;
    /* DENG-1311: the forward path's opaque stages (they skip deferred views). */
    res = de__forward_opaque_create(r, vs->vis, vs->lighting, &vs->forward_opaque);
    if (res != DE_OK)
        return res;
    /* DENG-306: subsurface scattering registers its stage "sss" (after lighting). */
    res = de__sss_create(r, vs->vis, vs->lighting, &vs->sss);
    if (res != DE_OK)
        return res;
    /* DENG-304: output routing registers the stage "post.tonemap". */
    res = de__output_basic_create(r, vs->lighting, &vs->output_basic);
    if (res != DE_OK)
        return res;
    /* DENG-1113: opt-in FXAA registers "post.fxaa" (after the tonemapper). */
    res = de__fxaa_create(r, &vs->fxaa);
    if (res != DE_OK)
        return res;
    /* DENG-1118: opt-in SMAA 1x registers "post.smaa" (after the tonemapper). */
    res = de__smaa_create(r, &vs->smaa);
    if (res != DE_OK)
        return res;
    return de__upscalers_create(r);
}

void de__views_destroy(de_renderer *r) {
    de__views *vs = r->views;
    if (vs == NULL)
        return;
    de__smaa_destroy(r, vs->smaa);              /* DENG-1118 */
    de__fxaa_destroy(r, vs->fxaa);              /* DENG-1113 */
    de__output_basic_destroy(vs->output_basic); /* DENG-304 */
    de__forward_destroy(vs->forward);           /* DENG-305 */
    de__forward_opaque_destroy(vs->forward_opaque); /* DENG-1311 */
    de__sss_destroy(vs->sss);                   /* DENG-306 */
    de__lighting_destroy(vs->lighting);         /* DENG-303 */
    de__vis_frame_destroy(r, vs->vis);          /* DENG-229 */
    for (u32 i = 0; i < DE__VIEW_MAX; ++i) {
        de__view_hidden_release(vs->main[i].hidden);
        de__view_hidden_release(vs->rs[i].copy.hidden);
        for (u32 ring = 0; ring < DE__RENDER_MAX_FRAMES_IN_FLIGHT; ++ring)
            de_gpu_buffer_destroy(r->dev, vs->rs[i].hidden_buffers[ring]);
        release_now(r, vs->rs[i].graph, vs->rs[i].output);
    }
    for (u32 i = 0; i < vs->retired_count; ++i)
        release_now(r, vs->retired[i].graph, vs->retired[i].output);
    de__pixel_destroy(r, vs->pixel);
    de__composite_destroy(r, vs->composite);
    if (vs->stat_cap > 0) {
        DE_FREE(r->alloc, (void *)vs->stat_names, sizeof(char *) * vs->stat_cap);
        DE_FREE(r->alloc, vs->stat_ms, sizeof(f32) * vs->stat_cap);
    }
    de_mutex_destroy(&vs->lock);
    DE_FREE(r->alloc, vs, sizeof *vs);
    r->views = NULL;
}

/* ---------- Test hooks ---------- */

bool de__view_info_get(const de_renderer *r, de_view v, de__view_info *out) {
    const de__views *vs = views_of(r);
    const view_rs *s = vs != NULL ? rs_of(vs, v) : NULL;
    if (s == NULL || out == NULL)
        return false;
    memset(out, 0, sizeof *out);
    out->active = s->active && s->ok;
    out->width = s->w;
    out->height = s->h;
    memcpy(out->viewport_px, s->vp, sizeof out->viewport_px);
    out->executed = (u32)s->executed;
    out->order = s->copy.order;
    out->settings = s->eff;
    out->layer_mask = s->copy.layer_mask; /* DENG-239 */
    return true;
}

void de__view_graph_stats(const de_renderer *r, de_view v, u64 *compiles, u64 *hits) {
    const de__views *vs = views_of(r);
    const view_rs *s = vs != NULL ? rs_of(vs, v) : NULL;
    const de__rg_stats st =
        s != NULL && s->graph != NULL ? de__rg_compile_stats(s->graph) : (de__rg_stats){0};
    if (compiles != NULL)
        *compiles = st.compiles;
    if (hits != NULL)
        *hits = st.hits;
}

u32 de__views_retired_count(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->retired_count : 0;
}

u32 de__views_last_order(const de_renderer *r, de_view *out, u32 cap) {
    const de__views *vs = views_of(r);
    if (vs == NULL)
        return 0;
    for (u32 k = 0; k < vs->last_order_count && k < cap; ++k)
        out[k] = vs->last_order[k];
    return vs->last_order_count;
}

/* DENG-1322: true when a live view renders with a path other than forward, given the renderer's
 * settings `renderer`. Main thread. */
bool de__views_any_deferred(de_renderer *r, const de_render_settings *renderer) {
    de__views *vs = views_of(r);
    if (vs == NULL)
        return false;
    bool any = false;
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX && !any; ++i)
        if (vs->main[i].alive)
            any = effective_settings(r, &vs->main[i], renderer).render_path !=
                  DE_RENDER_PATH_FORWARD;
    de_mutex_unlock(&vs->lock);
    return any;
}

struct de__sss *de__views_sss(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->sss : NULL;
}

struct de__vis_shared *de__views_vis(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->vis : NULL;
}

struct de__lighting *de__views_lighting(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->lighting : NULL;
}

struct de__forward_opaque *de__views_forward_opaque(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->forward_opaque : NULL;
}

struct de__forward *de__views_forward(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->forward : NULL;
}

de__composite *de__views_composite(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs != NULL ? vs->composite : NULL;
}

void de__view_capture_camera(de_renderer *r, de_view view, const de__rw_view *camera) {
    de__views *vs = r->views;
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i) {
        view_main *m = &vs->main[i];
        if (m->alive && make_handle(i, m->gen).id == view.id) {
            m->capture = camera != NULL;
            if (camera)
                m->capture_camera = *camera;
            break;
        }
    }
    de_mutex_unlock(&vs->lock);
}

u64 de__views_resource_drains(const de_renderer *r) {
    const de__views *vs = views_of(r);
    return vs ? vs->resource_drains : 0;
}

/* Main-thread prepare with the render thread idle; never query assets from a view stage. */
void de__views_prepare_pixels(de_renderer *r) {
    de__views *vs = views_of(r);
    if (!vs)
        return;
    de_texture palettes[DE__VIEW_MAX];
    u32 count = 0;
    de_mutex_lock(&vs->lock);
    for (u32 i = 0; i < DE__VIEW_MAX; ++i)
        if (vs->main[i].alive && vs->main[i].pixel_art && vs->main[i].pixel.palette_lut.id)
            palettes[count++] = vs->main[i].pixel.palette_lut;
    de_mutex_unlock(&vs->lock);
    for (u32 i = 0; i < count; ++i)
        de__pixel_prepare_palette(vs->pixel, palettes[i]);
}

/* DENG-317 removable custom UI consumers and their fence-safe frame contract. */
de_result de_render_remove_hook(de_renderer *r, de_rg_hook at, de_rg_hook_fn fn, void *user) {
    de__views *vs = views_of(r);
    u32 slot, phase;
    i32 order;
    if (!vs || !fn || !hook_position(at, &slot, &order, &phase))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_render_remove_hook: invalid argument");
    de__render_world_wait_idle(r);
    de_mutex_lock(&vs->lock);
    bool removed = false;
    for (u32 i = 0; i < vs->hook_count;) {
        seq_entry *e = &vs->hooks[i];
        if (e->hook_fn == fn && e->user == user && e->slot == slot && e->order == order &&
            e->phase == phase) {
            memmove(e, e + 1, (vs->hook_count - i - 1) * sizeof *e);
            --vs->hook_count;
            removed = true;
        } else
            ++i;
    }
    if (removed)
        ++vs->version, ++vs->dirty_seq;
    de_mutex_unlock(&vs->lock);
    if (!removed)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_render_remove_hook: callback not found");
    de_gpu_wait_idle(r->dev);
    return DE_OK;
}
bool de_view_applied_exposure(de_renderer *r, de_view view, f32 *ev100, f32 *pre_exposure) {
    de__views *vs = views_of(r);
    if (!vs || !vs->building || vs->building->view.id != view.id || !vs->lighting)
        return false;
    const u32 slot = (view.id & 0xFFu) - 1u; /* slot + 1 in the low byte */
    if (slot >= DE__VIEW_MAX)
        return false;
    const de__exposure_state *s = &vs->lighting->exposure[slot];
    if (!s->valid || s->view.id != view.id || s->frame != vs->building->frame_index)
        return false;
    if (ev100)
        *ev100 = s->ev100;
    if (pre_exposure)
        *pre_exposure = s->current;
    return true;
}

bool de_view_hook_info(de_renderer *r, de_view view, de_render_hook_info *out) {
    if (out)
        memset(out, 0, sizeof *out);
    de__views *vs = views_of(r);
    if (!out || !vs || !vs->building || vs->building->view.id != view.id)
        return false;
    const de__view_frame *f = vs->building;
    de_ui_output_calibration c = f->settings->ui_output;
    f32 multiplier = 1;
    if (c.hdr && c.ui_white_nits > 0 && c.paper_white_nits > 0)
        multiplier = c.ui_white_nits / c.paper_white_nits;
    *out = (de_render_hook_info){.color_format = f->color_format,
                                 .width = f->width,
                                 .height = f->height,
                                 .ring_index = (u32)(f->frame_index % r->frames_in_flight),
                                 .frames_in_flight = r->frames_in_flight,
                                 .frame_index = f->frame_index,
                                 .extract_frame = f->world ? f->world->frame : 0,
                                 .ui_white_multiplier = multiplier};
    return true;
}
