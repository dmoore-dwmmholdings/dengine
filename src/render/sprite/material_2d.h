/* material_2d.h: 2D materials and the screen-space quad pass (DENG-985). Internal to de_render.
 *
 * Main thread: de_material_2d_*, de_render_2d_draw and de_render_2d_post append calls and quads
 * to the building lists. de__r2d_prepare (from de__renderer_kick_prepare, render thread idle)
 * sorts the calls by (view, stage, layer, submission), merges neighbouring calls that share a
 * material into batches, snapshots each batch's pipeline, params and textures, and copies the
 * quads into the frame packet in batch order. Render thread: the AFTER_TRANSPARENT and UI hooks
 * upload the packet's quads once per frame into that ring slot's buffer and add one graph pass
 * per run of draw batches, and a copy pass plus a post pass per post.
 */
#ifndef DE_RENDER_MATERIAL_2D_H
#define DE_RENDER_MATERIAL_2D_H
#include <dengine/de_base.h>
#include <dengine/de_gpu.h>
#include <dengine/de_math.h>
#include <dengine/de_render.h>

#define DE__R2D_SLOTS       4u /* ring slots; frames_in_flight is at most this */
#define DE__R2D_PUSH_BYTES  112u
#define DE__R2D_FLAG_SCENE  1u /* shaders/sprite2d/sprite2d_common.slang */
#define DE__R2D_FLAG_FULL   2u /* the quad covers the whole output (posts) */

/* The GPU quad: Sprite2DQuad in sprite2d_common.slang. */
typedef struct de__r2d_gpu_quad {
    de_vec4 rect, uv, color, custom;
    f32 rotation;
    u32 texture, sampler, flags;
} de__r2d_gpu_quad;
DE_STATIC_ASSERT(sizeof(de__r2d_gpu_quad) == 80, "Sprite2DQuad ABI");

/* The push block: Sprite2DPush in sprite2d_common.slang. */
typedef struct de__r2d_push {
    u32 quads, first;
    f32 width, height;
    u32 textures[DE_MATERIAL_2D_MAX_TEXTURES];
    u32 sampler, scene;
    f32 white;
    u32 reserved;
    f32 params[DE_MATERIAL_2D_MAX_PARAM_BYTES / 4];
} de__r2d_push;
DE_STATIC_ASSERT(sizeof(de__r2d_push) == DE__R2D_PUSH_BYTES, "Sprite2DPush ABI");

/* One de_render_2d_draw or de_render_2d_post (building list). */
typedef struct de__r2d_call {
    u32 view, material, seq, first, count;
    i32 layer;
    u8 stage, post;
} de__r2d_call;

/* One batch of the frame packet: quads [first, first+count) of the packet. */
typedef struct de__r2d_batch {
    u32 view, material, first, count;
    i32 layer;
    u8 stage, post;
    de_gpu_pipeline pipeline;
    u32 textures[DE_MATERIAL_2D_MAX_TEXTURES], sampler;
    f32 params[DE_MATERIAL_2D_MAX_PARAM_BYTES / 4];
} de__r2d_batch;

/* Orders calls by (view, stage, layer, seq); stable. `scratch` holds `n` calls. Pure. */
void de__r2d_sort_calls(de__r2d_call *calls, u32 n, de__r2d_call *scratch);
/* True when sorted call `b` may join the batch that ends with call `a` (same view, stage and
 * material; neither a post). Pure. */
bool de__r2d_can_merge(const de__r2d_call *a, const de__r2d_call *b);

/* The desc of the 2D linear (nearest = false: trilinear, clamp, `max_aniso` clamped to 1..16) or
 * nearest (pixel art: nearest filters and mips, no anisotropy) sampler. Pure. */
void de__r2d_sampler_desc(bool nearest, f32 max_aniso, de_gpu_sampler_desc *out);

struct de__r2d;
de_result de__r2d_create(de_renderer *r);
void de__r2d_destroy(de_renderer *r);
/* Main thread, render thread idle: the building lists become the frame packet. */
void de__r2d_prepare(de_renderer *r);
/* Tests: the frame packet's batches (after de__r2d_prepare). */
const de__r2d_batch *de__r2d_packet(de_renderer *r, u32 *count);
const de__r2d_gpu_quad *de__r2d_packet_quads(de_renderer *r, u32 *count);

#endif
