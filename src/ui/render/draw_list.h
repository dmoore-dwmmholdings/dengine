#ifndef DE_UI_DRAW_LIST_H
#define DE_UI_DRAW_LIST_H
#include "ui/ui_internal.h"
/* CPU node/style reads are confined to PostUpdate; Extract copies only this owned packet. */
typedef enum de_ui_quad_kind { DE_UI_QUAD_RECT, DE_UI_QUAD_IMAGE, DE_UI_QUAD_TEXT } de_ui_quad_kind;
/** Rounded clip masks (DENG-1323). A chain of up to DE_UI_MAX_MASKS rounded rects is stored in
 * a mask slot, laid out like a quad: rect, uv, color, border are the masks' x, y, w, h, params
 * their radii, texture their count. Slots sit in the quad buffer after the DE_UI capacity
 * quads, and a quad names its slot (an absolute buffer index) in flags >> DE_UI_QUAD_MASK_SHIFT. */
#define DE_UI_MAX_MASKS 4u
#define DE_UI_MASK_SLOTS 4096u
#define DE_UI_QUAD_MASK_SHIFT 8u
typedef struct de_ui_gpu_quad {
    de_vec4 rect, uv, color, border, params, outline, shadow, shadow_offset;
    u32 texture, sampler, kind, flags;
} de_ui_gpu_quad;
_Static_assert(sizeof(de_ui_gpu_quad) == 144, "UI shader stride");
typedef struct de_ui_draw_cmd {
    de_ui_gpu_quad gpu;
    de_vec4 clip;
    de_texture image;
    de_font font;
    de_gpu_texture texture_lease;
    u32 page, root, pins;
} de_ui_draw_cmd;
typedef struct de_ui_root_list {
    de_entity entity;
    u32 first, count;
    bool world, transform_valid;
    DeUiWorldPanel panel;
    DeGlobalTransform transform;
} de_ui_root_list;
typedef struct de_ui_draw_list {
    de_ui_draw_cmd *commands;
    de_ui_root_list *roots;
    u32 count, root_count, mask_count;
    de_ui_gpu_quad *masks; /* mask slots, DE_UI_MASK_SLOTS */
    u64 generation, last_gpu_fence;
    bool valid, camera_valid;
    de_view_frame_info camera;
} de_ui_draw_list;
typedef struct de_ui_draw_node {
    u32 index, root, popup, tree;
    i32 z;
    u32 layer; /* band: raised panels by raise order, popups on top, else 0 (DENG-1160) */
} de_ui_draw_node;
typedef struct de_ui_inherited {
    de_vec4 clip;
    f32 opacity;
    u32 popup;
    de_vec4 mask[DE_UI_MAX_MASKS]; /* rounded clip rects, outermost first */
    f32 mask_radius[DE_UI_MAX_MASKS];
    u32 mask_count, own_masks; /* own_masks: the prefix this node's own quads use (not its own) */
} de_ui_inherited;
typedef struct de_ui_text_cache {
    de_entity entity;
    de_text_layout *layout;
    u64 hash;
    u32 generation;
} de_ui_text_cache;
typedef struct de_ui_draw_emitter {
    struct de_ui_render *owner;
    const de_ui_draw_node *node;
    f32 opacity;
} de_ui_draw_emitter;
typedef void (*de_ui_text_geometry_fn)(de_ui *ui, de_entity entity, de_vec2 *physical_offset,
                                       f32 *wrap_width, void *user);
/** Optional physical-pixel text origin/wrap override; NULL preserves ordinary labels. */
void de_ui__set_text_geometry(de_ui *ui, de_ui_text_geometry_fn fn, void *user);
void de_ui__text_geometry(de_ui *ui, de_entity entity, f32 default_width, de_vec2 *offset,
                          f32 *wrap_width);
/** The box a DeUiText node's text is laid out in (DENG-1234): `rect` itself for
 * DE_UI_VALIGN_DEFAULT, otherwise `rect` less the record's padding and border at ui->scale. */
de_vec4 de_ui__text_box(const de_ui *ui, const de_ui_record *record, de_vec4 rect,
                        de_ui_valign valign);
/** The top-left origin of text of `text_size` placed in `box` by `valign`. */
de_vec2 de_ui__text_origin(de_vec4 box, de_vec2 text_size, de_ui_valign valign);
typedef void (*de_ui_widget_draw_fn)(de_ui *ui, de_entity entity, de_vec4 physical_rect,
                                     de_ui_draw_emitter *emitter, void *user);
/** Main thread, after render_attach; re-register on reattach. Geometry/insets are physical pixels.
 */
void de_ui__set_widget_draw(de_ui *ui, de_ui_widget_draw_fn fn, void *user);
void de_ui__emit_rect(de_ui_draw_emitter *emitter, de_vec4 rect, de_vec4 fill, de_vec4 border,
                      f32 border_width, f32 radius);
/** Quad flag: a RECT quad that draws an anti-aliased segment (a capsule) from outline.xy to
 * outline.zw (rect-local pixels) with half width params.y, instead of a rounded rect. */
#define DE_UI_QUAD_FLAG_SEGMENT 2u
/** An anti-aliased line segment from `a` to `b` (physical pixels), `width` pixels wide, with
 * round caps. @return false when the quad cap dropped it. */
bool de_ui__emit_line(de_ui_draw_emitter *emitter, de_vec2 a, de_vec2 b, f32 width, de_vec4 color);
/** Quad flag (DENG-960): a RECT quad filled with a four-corner gradient. The corner colours are
 * sRGB-encoded straight-alpha RGBA in color (top left), border (top right), outline (bottom left)
 * and shadow (bottom right). The fragment shader interpolates them bilinearly per pixel in
 * sRGB-encoded space with premultiplied alpha, then decodes to linear; params.x is the corner
 * radius. There is no border. */
#define DE_UI_QUAD_FLAG_GRADIENT 4u
/** Corner order of de_ui__emit_gradient: top left, top right, bottom left, bottom right. */
enum { DE_UI_CORNER_TL, DE_UI_CORNER_TR, DE_UI_CORNER_BL, DE_UI_CORNER_BR };
/** A four-corner gradient over `rect` (physical pixels) with rounded `radius`. `corners` are
 * sRGB-encoded straight-alpha RGBA in [0, 1] (not the linear colours of de_ui__emit_rect); see
 * DE_UI_QUAD_FLAG_GRADIENT for the interpolation. The emitter's opacity scales each corner's
 * alpha. @return false when the quad cap dropped it. */
bool de_ui__emit_gradient(de_ui_draw_emitter *emitter, de_vec4 rect, const de_vec4 corners[4],
                          f32 radius);
/** The packed 0xRRGGBBAA colour as sRGB-encoded straight-alpha floats (no decode). */
de_vec4 de_ui__color_encoded(u32 rgba);

#define DE_UI_RENDER_SNAPSHOTS 4u
#define DE_UI_RENDER_GPU_SLOTS 4u
struct de_ui_render {
    de_ui *ui;
    u32 capacity;
    de_ui_draw_list build, snapshots[DE_UI_RENDER_SNAPSHOTS];
    de_ui_draw_node *nodes, *sort;
    de_ui_inherited *inherited;
    de_ui_text_cache *text_cache;
    de_glyph_quad *glyphs;
    u32 node_count, published;
    de_mutex mutex;
    bool mutex_ready, overflow_logged, hook_registered;
    de_system build_system, extract_system;
    de_cvar max_quads;
    de_ui_text_geometry_fn text_geometry;
    void *text_geometry_user;
    de_ui_widget_draw_fn widget_draw;
    void *widget_user;
    struct de_ui_world_state *world;
    de_view_frame_info pixel_layout;
    bool pixel_layout_valid;
    u32 extract_font_lookups; /* font pins + page lookups of the last Extract (DENG-1400) */
    u64 stats_frame;
    de_ui_render_stats stats;
    de_log_category log;
#if DE_HAS_RENDER
    struct de_ui_pass_state *pass;
    de_gpu_device *device;
    de_gpu_sampler linear, nearest;
    de_gpu_pipeline pipeline;
    de_gpu_format pipeline_format;
    de_gpu_buffer buffers[DE_UI_RENDER_GPU_SLOTS];
    u64 upload_frame[DE_UI_RENDER_GPU_SLOTS];
#endif
};
de_vec4 de_ui__clip_intersect(de_vec4 a, de_vec4 b);
u32 de_ui__nine_slice(de_vec4 rect, de_vec4 uv, de_vec4 insets, u32 width, u32 height, f32 scale,
                      de_ui_gpu_quad out[9]);
void de_ui__build_draw_list(de_system_ctx *ctx);
void de_ui__extract_draw_list(de_system_ctx *ctx);
/** Main-thread retained order/clip pointers, valid until next PostUpdate (pointer routing). */
u32 de_ui__draw_order(const de_ui *ui, const de_ui_draw_node **nodes,
                      const de_ui_inherited **inherited);
bool de_ui__root_info(const de_ui *ui, u32 ordinal, de_entity *entity, de_vec4 *rect, bool *world);
/** Caller holds render mutex when used by a render consumer. */
const de_ui_draw_list *de_ui__packet_for_frame(const struct de_ui_render *r, u64 extract_token);
de_result de_ui__pass_init(struct de_ui_render *r);
void de_ui__pass_destroy(struct de_ui_render *r);
void de_ui__packet_unpin(struct de_ui_render *r, de_ui_draw_list *packet);
void de_ui__render_hook(de_rg *graph, de_view view, void *user);
#endif
