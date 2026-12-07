/*
 * Output routing (SPEC §12.7, §12.11; DENG-304, DENG-163). The production post.tonemap
 * stage maps exposed scene-linear lighting or a PT/post replacement to display-linear color
 * through the renderer's tonemapper registry. Probe captures retain scene radiance, diagnostic
 * replacements bypass this conversion, and post-disabled views use the explicit None mapper.
 * Swapchain/output encoding remains separate. Legacy clamp/sRGB helpers below remain available
 * for focused output tests; the same shader also implements material diagnostic views.
 * The stage stays between BEFORE_TONEMAP and AFTER_TONEMAP at post order70.
 */
#include "render/lighting/lighting.h"
#include "render/post/tonemap.h"
#include "render/world/render_world.h"

#include "render/graph/rg_internal.h"
#include "render/renderer_internal.h"
#include "render/passes/vis/gbuffer.h"

#include <string.h>

/** output_basic.slang OutputParams (32 bytes). */
typedef struct ob_params {
    u32 src, dst, width, height, encode, reserved0, reserved1, reserved2;
} ob_params;
DE_STATIC_ASSERT(sizeof(ob_params) == 32, "OutputParams is 32 bytes");

struct de__output_basic {
    de__vis_shared *vis;
    de__lighting *lighting;
    de__vis_kernel kernel;
    de__vis_kernel debug_kernel;
    bool enabled;
};

typedef struct ob_pass {
    de_gpu_device *dev;
    const de__vis_kernel *kernel;
    de_rg_resource src, dst;
    u32 width, height, encode;
} ob_pass;

de_result de__output_basic_create_ex(de__vis_shared *vis, de__output_basic **out) {
    *out = NULL;
    if (vis == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__output_basic_create_ex: no vis frame");
    de__output_basic *ob = DE_NEW(vis->alloc, de__output_basic, DE_MEM_RENDER);
    if (ob == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de__output_basic_create_ex: no memory");
    memset(ob, 0, sizeof *ob);
    ob->vis = vis;
    if (vis->enabled) {
        static const char *const k_entries[2] = {"cs_output_basic", "cs_view_debug"};
        static const u32 g8[3] = {8u, 8u, 1u};
        de__engine_shader_code code;
        de_result r = de__vis_shader_load(vis, "post_output_basic", k_entries, 2, &code);
        if (r == DE_OK) {
            r = de__vis_kernel_create(vis, &code, 0, "output basic", g8, (u32)sizeof(ob_params),
                                      &ob->kernel);
            if (r == DE_OK)
                r = de__vis_kernel_create(vis, &code, 1, "view material debug", g8, 80u,
                                          &ob->debug_kernel);
            de__engine_shader_code_free(&code);
        }
        if (r == DE_OK) {
            ob->enabled = true;
        } else if (r == DE_ERR_UNSUPPORTED) {
            const de_error *e = de_error_last();
            DE_WARN(vis->log, "output: the basic output pass is off: %s",
                    e != NULL ? e->message : "no engine shaders");
            de_error_clear();
        } else {
            de__output_basic_destroy(ob);
            return r;
        }
    }
    *out = ob;
    return DE_OK;
}

void de__output_basic_destroy(de__output_basic *ob) {
    if (ob == NULL)
        return;
    de__vis_kernel_destroy(ob->vis, &ob->kernel);
    de__vis_kernel_destroy(ob->vis, &ob->debug_kernel);
    DE_FREE(ob->vis->alloc, ob, sizeof *ob);
}

bool de__output_basic_enabled(const de__output_basic *ob) {
    return ob != NULL && ob->enabled;
}

static void ob_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const ob_pass *p = (const ob_pass *)user;
    const ob_params pc = {
        .src = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->src), 0, false),
        .dst = de_gpu_texture_bindless(p->dev, de_rg_texture(pass, p->dst), 0, true),
        .width = p->width,
        .height = p->height,
        .encode = p->encode};
    de_gpu_cmd_set_pipeline(cmd, p->kernel->pipeline);
    de_gpu_cmd_push_constants(cmd, &pc, (u32)sizeof pc);
    de_gpu_cmd_dispatch(cmd, (p->width + 7u) / 8u, (p->height + 7u) / 8u, 1);
}

de_rg_resource de__output_basic_add(de__output_basic *ob, de_rg *g, de_arena *arena,
                                    de_rg_resource src, u32 width, u32 height, bool encode) {
    if (!de__output_basic_enabled(ob) || g == NULL || arena == NULL || !DE_HANDLE_VALID(src) ||
        width == 0 || height == 0)
        return (de_rg_resource){0};
    const de_rg_resource dst = de_rg_create_texture(
        g, &(de_gpu_texture_desc){.format = DE_FMT_RGBA16_FLOAT,
                                  .width = width,
                                  .height = height,
                                  .usage = DE_USAGE_STORAGE | DE_USAGE_SAMPLED | DE_USAGE_COPY_SRC |
                                           DE_USAGE_RENDER_TARGET,
                                  .name = "output.basic"});
    ob_pass *p = (ob_pass *)de_arena_push(arena, sizeof *p, 16);
    if (!DE_HANDLE_VALID(dst) || p == NULL) {
        if (p == NULL)
            (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "output: the frame arena is full");
        return (de_rg_resource){0};
    }
    *p = (ob_pass){.dev = ob->vis->dev,
                   .kernel = &ob->kernel,
                   .src = src,
                   .dst = dst,
                   .width = width,
                   .height = height,
                   .encode = encode ? 1u : 0u};
    de_rg_pass *pass = de_rg_add_pass(g, "output.basic", DE_QUEUE_GRAPHICS, ob_execute, p);
    de_rg_read(pass, src, DE_ACCESS_SHADER_READ);
    de_rg_write(pass, dst, DE_ACCESS_SHADER_WRITE);
    return dst;
}

typedef struct debug_params {
    u32 gb0, gb1, gb2, motion, depth, emission, dst, width, height, mode, reserved0, reserved1;
    u32 ids, pitch, scene, view_slot, visible, visible_count, reserved2, reserved3;
} debug_params;
DE_STATIC_ASSERT(sizeof(debug_params) == 80, "ViewDebugParams is 80 bytes");
typedef struct debug_pass {
    de__output_basic *ob;
    const de__vis_context *vc;
    de_rg_resource dst;
    de_view_render_mode mode;
} debug_pass;

static u32 debug_texture(const debug_pass *p, const de_rg_pass *pass, de_rg_resource src) {
    return de_gpu_texture_bindless(p->ob->vis->dev, de_rg_texture(pass, src), 0, false);
}
static void debug_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    const debug_pass *p = user;
    const de__vis_context *vc = p->vc;
    debug_params pc = {
        .gb0 = debug_texture(p, pass, vc->gbuffer[DE__GB0]),
        .gb1 = debug_texture(p, pass, vc->gbuffer[DE__GB1]),
        .gb2 = debug_texture(p, pass, vc->gbuffer[DE__GB2]),
        /* vis.motion is created sampled only when something samples it (resolve.c). */
        .motion = p->mode == DE_VIEW_RENDER_MOTION
                      ? debug_texture(p, pass, vc->gbuffer[DE__GB_MOTION])
                      : 0u,
        .depth = debug_texture(p, pass, vc->depth),
        .emission = debug_texture(p, pass, vc->gbuffer[DE__GB_LIGHTING]),
        .dst = de_gpu_texture_bindless(p->ob->vis->dev, de_rg_texture(pass, p->dst), 0, true),
        .width = vc->width,
        .height = vc->height,
        .mode = (u32)p->mode};
    if (p->mode >= DE_VIEW_RENDER_WIREFRAME) {
        pc.ids = de_gpu_buffer_bindless(p->ob->vis->dev, de_rg_buffer(pass, vc->vis_ids_buffer));
        pc.pitch = vc->vis_ids_pitch;
        pc.scene = de_gpu_buffer_bindless(p->ob->vis->dev, de_rg_buffer(pass, vc->scene_views));
        pc.view_slot = vc->scene_view_slot;
        pc.visible =
            de_gpu_buffer_bindless(p->ob->vis->dev, de_rg_buffer(pass, vc->visible_meshlets));
        pc.visible_count = vc->visible_capacity + vc->visible_alpha_capacity;
    }
    de_gpu_cmd_set_pipeline(cmd, p->ob->debug_kernel.pipeline);
    de_gpu_cmd_push_constants(cmd, &pc, sizeof pc);
    de_gpu_cmd_dispatch(cmd, (pc.width + 7u) / 8u, (pc.height + 7u) / 8u, 1);
}

de_rg_resource de__output_debug_add(de__output_basic *ob, de_rg *g, de_arena *arena,
                                    const de__vis_context *vc, de_view_render_mode mode) {
    if (!de__output_basic_enabled(ob) || !vc || !g || !arena || mode <= DE_VIEW_RENDER_LIT ||
        mode > DE_VIEW_RENDER_UV1 || !vc->depth.id)
        return (de_rg_resource){0};
    for (u32 i = 0; i < DE__GB_COUNT; ++i)
        if (!vc->gbuffer[i].id)
            return (de_rg_resource){0};
    if (mode >= DE_VIEW_RENDER_WIREFRAME &&
        (!vc->vis_ids_buffer.id || !vc->scene_views.id || !vc->scene_instances.id ||
         !vc->scene_meshes.id || !vc->visible_meshlets.id))
        return (de_rg_resource){0};
    de_rg_resource dst = de_rg_create_texture(
        g, &(de_gpu_texture_desc){.format = DE_FMT_RGBA16_FLOAT,
                                  .width = vc->width,
                                  .height = vc->height,
                                  .usage = DE_USAGE_STORAGE | DE_USAGE_SAMPLED | DE_USAGE_COPY_SRC |
                                           DE_USAGE_RENDER_TARGET,
                                  .name = "view.material_debug"});
    debug_pass *p = de_arena_push(arena, sizeof *p, 16);
    if (!dst.id || !p)
        return (de_rg_resource){0};
    *p = (debug_pass){.ob = ob, .vc = vc, .dst = dst, .mode = mode};
    de_rg_pass *pass =
        de_rg_add_pass(g, "view.material_debug", DE_QUEUE_GRAPHICS, debug_execute, p);
    if (!pass)
        return (de_rg_resource){0};
    de_rg_read(pass, vc->depth, DE_ACCESS_SHADER_READ);
    for (u32 i = 0; i < DE__GB_COUNT; ++i)
        de_rg_read(pass, vc->gbuffer[i], DE_ACCESS_SHADER_READ);
    if (mode >= DE_VIEW_RENDER_WIREFRAME) {
        de_rg_read(pass, vc->vis_ids_buffer, DE_ACCESS_SHADER_READ);
        de_rg_read(pass, vc->scene_views, DE_ACCESS_SHADER_READ);
        de_rg_read(pass, vc->scene_instances, DE_ACCESS_SHADER_READ);
        de_rg_read(pass, vc->scene_meshes, DE_ACCESS_SHADER_READ);
        de_rg_read(pass, vc->visible_meshlets, DE_ACCESS_SHADER_READ);
    }
    de_rg_write(pass, dst, DE_ACCESS_SHADER_WRITE);
    return dst;
}

/* The view stage. DENG-1301: with a temporal upscaler this runs on the upscaled scene-linear colour,
 * at output size (the upscaler stage is order 10, this is DE__VIEW_ORDER_TONEMAP). That is
 * deliberate; see the comment on the upscaler stage and docs/modules/render.md. */
static void output_stage(de__view_frame *vf, void *user) {
    de__output_basic *ob = (de__output_basic *)user;
    if (!de__output_basic_enabled(ob))
        return;
    /* DENG-1211: the lighting stage draws the lighting diagnostics (it replaces the colour, so
     * the lit path below leaves it); without one this frame the view shows its lit colour. */
    const bool lighting_debug = vf->display.mode == DE_VIEW_RENDER_LIGHT_COMPLEXITY ||
                                vf->display.mode == DE_VIEW_RENDER_SHADOW_CASCADES;
    if (vf->display.mode != DE_VIEW_RENDER_LIT && !lighting_debug) {
        const de__vis_context *vc =
            de__vis_frame_context(ob->vis, vf->view, vf->graph, vf->frame_index);
        const de_rg_resource out =
            de__output_debug_add(ob, vf->graph, vf->graph->arena, vc, vf->display.mode);
        if (out.id) {
            vf->color = out;
            vf->color_format = DE_FMT_RGBA16_FLOAT;
        }
        return;
    }
    if (vf->color.id != vf->initial_color.id && !vf->color_is_scene_linear)
        return; /* off, or a debug view replaced the colour */
    const de__lighting_context *lc =
        de__lighting_frame_context(ob->lighting, vf->view, vf->graph, vf->frame_index);
    if (!vf->color_is_scene_linear && (lc == NULL || !lc->lit || !DE_HANDLE_VALID(lc->target)))
        return;
    const de_rg_resource source = vf->color_is_scene_linear ? vf->color : lc->target;
    if (vf->probe_capture) {
        vf->color = source;
        vf->color_format = DE_FMT_RGBA16_FLOAT;
        return;
    }
    const DeCamera *camera = vf->camera ? &vf->camera->camera : NULL;
    de_tonemapper mapper = camera ? camera->tonemapper : (de_tonemapper){0};
    /* DENG-1215: DeCamera.tonemap by name; AgX (0) is the zero-handle default, so it is not looked up. */
    if (camera != NULL && !DE_HANDLE_VALID(mapper) && (u32)camera->tonemap > (u32)DE_TM_AGX)
        mapper = de__tonemapper_from_enum(vf->renderer, (u32)camera->tonemap); /* DENG-1243 */
    if (vf->display.disabled_features & DE_VIEW_DISABLE_POST_EFFECTS)
        mapper = de_tonemapper_builtin(vf->renderer, DE_TM_NONE);
    const de_rg_resource out =
        de__tonemap_add(vf->renderer, vf->graph, vf->graph->arena, source, vf->width, vf->height,
                        mapper, camera ? camera->tonemap_params : NULL, 1.0f, false, NULL);
    if (DE_HANDLE_VALID(out)) {
        vf->color = out;
        vf->color_format = DE_FMT_RGBA16_FLOAT;
        vf->color_is_scene_linear = false;
    }
}

de_result de__output_basic_create(de_renderer *r, de__lighting *lt, de__output_basic **out) {
    *out = NULL;
    de__output_basic *ob = NULL;
    de_result res = de__output_basic_create_ex(lt != NULL ? lt->vis : NULL, &ob);
    if (res == DE_ERR_INVALID_ARGUMENT && (lt == NULL || lt->vis == NULL)) {
        de_error_clear(); /* no vis frame: nothing to output */
        return DE_OK;
    }
    if (res != DE_OK)
        return res;
    ob->lighting = lt;
    res = de__view_register_stage(r, DE__VIEW_SLOT_POST, DE__VIEW_ORDER_TONEMAP, "post.tonemap",
                                  output_stage, ob);
    if (res != DE_OK) {
        de__output_basic_destroy(ob);
        return res;
    }
    *out = ob;
    return DE_OK;
}
