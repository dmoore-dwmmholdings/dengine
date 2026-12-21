#ifndef DE_UI_INTERNAL_H
#define DE_UI_INTERNAL_H
#include <dengine/de_ui.h>
#include <dengine/de_debug.h>
#include <dengine/de_reflect.h>
#include <dengine/de_memory.h>
#define DE_UI_LAYOUT_SYSTEM  "ui.layout"
#define DE_UI_STYLE_SYSTEM   "ui.style"
#define DE_UI_EXTRACT_SYSTEM "ui.extract"
#define DE_UI_MAX_MEASURES   32u
#define DE_UI_COMPONENTS     11u
#define DE_UI_NONE_INDEX     UINT32_MAX
/* de_ui_record.component_mask bits, in the optional-column order of the gather query. They
 * describe the record's archetype as gathered by this frame's layout pass. */
#define DE_UI_HAS_ANCHOR (1u << 0)
#define DE_UI_HAS_POPUP  (1u << 3)
typedef struct de_ui_components {
    de_component node, anchor, grid, grid_item, popup, style, state, image, text, direction,
        gradient;
} de_ui_components;
typedef de_vec2 (*de_ui_measure_fn)(de_ui *ui, de_entity entity, de_vec2 available);
typedef struct de_ui_measure_entry {
    de_component component;
    de_ui_measure_fn measure;
} de_ui_measure_entry;
typedef struct de_ui_record {
    de_entity entity, parent;
    u64 seen, text_hash;
    u32 hash_slot, first_child, next_sibling, previous_parent;
    DeUiNode node;
    de_vec2 intrinsic;
    de_vec2 measured_available;
    de_vec2 measured_assigned;
    u32 measured_axes;
    u32 font_generation, component_mask, measure_mask;
    u32 image_width, image_height; /**< last texture size seen for a DeUiImage (DENG-1145) */
    f32 border_width;
    u64 locale_generation;
    bool dirty, measure_dirty, alive;
    /* DENG-1355: the authored DeUiDirection (direction | no_mirror << 2 | place_physical << 3
     * (DENG-1386), 0 without one), and the resolved values: rtl (text direction), keep
     * (inherited no_mirror) and mirror (children and widget drawing are mirrored: rtl && !keep).
     * The layout pass resolves them for every node, hidden ones too, before it measures
     * (DENG-1388), so text is measured in the direction it is drawn (DENG-1389). */
    u8 direction_bits;
    bool rtl, keep, mirror;
} de_ui_record;
struct de_ui {
    const de_allocator *alloc;
    de_ui_desc desc;
    de_world *world;
    de_ui_components ids;
    de_builtin_component_ids hierarchy;
    de_resource_id resource;
    de_event_type event;
    de_system layout_system;
    de_query all_nodes;
    de_ui_measure_entry measures[DE_UI_MAX_MEASURES];
    u32 measure_count, capacity, hash_capacity, record_count;
    de_ui_record *records;
    u32 *hash, *free_records;
    u32 free_count;
    u64 frame;
    de_arena *scratch;
    de_cvar scale_cvar;
    u32 width, height;
    de_window_insets safe;
    bool viewport_override, viewport_dirty, capacity_logged;
    bool previewing;      /**< de_ui_layout_preview's pass is running (DENG-768) */
    f32 preview_ui_scale; /**< its ui.scale; zero or less: the cvar */
    f32 scale;
    u8 direction;     /**< de_ui_set_direction value (DENG-1355) */
    bool default_rtl; /**< the root direction resolved by the last layout pass */
    de_ui_layout_stats stats;
    void *render;
    struct de_ui_style_system *style;
    struct de_ui_widgets *widgets;
    struct de_ui_focus *focus;
    struct de_ui_binding_system *binding;
    struct de_ui_advanced *advanced;
    struct de_ui_a11y *a11y;
    void (*content_geometry)(de_ui *, de_entity, de_vec4 *);
};
typedef struct de_ui_resource {
    de_ui *ui;
} de_ui_resource;
de_result de_ui__reflect(de_ui *ui, de_world *world);
de_result de_ui__register_measure(de_ui *ui, de_component component, de_ui_measure_fn fn);
de_str de_ui__text_content(de_ui *ui, const DeUiText *text);
void de_ui__layout_system(de_system_ctx *ctx);
u32 de_ui__find(const de_ui *ui, de_entity entity);
void de_ui__dirty(de_ui *ui, u32 index);
void de_ui__hash_insert(de_ui *ui, u32 index);
void de_ui__hash_remove(de_ui *ui, u32 index);
u32 de_ui__probe_length(const de_ui *ui, de_entity entity);
#if defined(DE_UI_RETAINED_RENDER)
de_result de_ui__render_init(de_ui *ui);
void de_ui__render_shutdown(de_ui *ui);
de_result de_ui__render_attach(de_ui *ui);
#endif
#endif
