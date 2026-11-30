#ifndef DE_UI_ADVANCED_INTERNAL_H
#define DE_UI_ADVANCED_INTERNAL_H
#include "widgets_internal.h"
#include "ui/render/draw_list.h"
#include <string.h>
/* Runtime components contain no owning pointers: archetype moves/copies are safe. */
typedef struct de_ui_edit_storage de_ui_edit_storage;
typedef struct de_ui_editor {
    u32 anchor, displayed_caret, preedit_start, preedit_end;
    char display[2048];
    de_ui_edit_storage *storage; /* Borrowed; advanced owns storage, keyed by full entity ID. */
    f32 scroll_x, scroll_y, preferred_x, blink, last_click;
    bool preferred_valid;
    bool dragging, initialized, suspended;
} de_ui_editor;
typedef struct de_ui_scroll_state {
    de_vec2 extent, velocity;
    i32 dragging;
    f32 drag_start, offset_start;
} de_ui_scroll_state;
typedef struct de_ui_popup_state {
    de_entity popup;
    bool open;
} de_ui_popup_state;
typedef struct de_ui_item_state {
    de_entity owner;
    u32 index, slot;
    bool bound;
} de_ui_item_state;
typedef struct de_ui_list_state {
    u32 count;
    f32 height;
} de_ui_list_state;
typedef struct de_ui_tab_state {
    de_entity headers;
    u32 count, active;
} de_ui_tab_state;
typedef struct de_ui_tooltip_state {
    de_entity popup, anchor;
    f32 elapsed;
} de_ui_tooltip_state;
typedef struct de_ui_color_state {
    de_entity area, hue_strip, row, preview, hex, alpha, dropper, swatches;
    u32 rgba, drag_rgba, swatch_count;
    f32 hue, saturation, value;
    de_ui_hsv drag_hsv;
    bool hue_set, dragging, sampling;
} de_ui_color_state;
typedef struct de_ui_color_part {
    de_entity owner;
    u32 kind, index;
} de_ui_color_part;
/* DeUiDataGrid (DENG-933). The source holds borrowed callbacks and a borrowed user pointer. */
typedef struct de_ui_grid_state {
    de_entity header, body, editor;
    de_ui_data_grid_source source;
    u32 cursor_row, cursor_column, anchor_row, column_anchor, columns_selected;
    de_ui_data_grid_range ranges[DE_UI_GRID_RANGE_MAX];
    de_ui_data_grid_range drag_base[DE_UI_GRID_RANGE_MAX];
    u32 range_count, drag_base_count;
    u32 generation, header_generation, built_columns;
    f32 widths[DE_UI_GRID_COLUMN_MAX]; /* Reference pixels, as laid out. */
    u32 edit_row, edit_column;
    bool edit_pending, edit_live, edit_error;
    /* Pointer press. zone: 0 none, 1 header, 2 body. */
    de_vec2 press_at;
    f32 press_offset;
    u32 press_row, press_column, press_zone, drag_row;
    bool press_touch, panned, press_add, press_double;
    u32 last_row, last_column;
    f32 last_time;
    bool last_valid;
} de_ui_grid_state;
enum { DE_UI__GRID_HEADER_CELL = 1, DE_UI__GRID_CELL, DE_UI__GRID_EDITOR };
typedef struct de_ui_grid_part {
    de_entity owner;
    u32 kind, column, flags;
} de_ui_grid_part;
typedef struct de_ui_grid_row {
    de_entity owner;
    u32 row, generation;
    bool bound;
} de_ui_grid_row;
/* DeUiNodeGraph (DENG-932). The source holds borrowed callbacks and a borrowed user pointer. */
typedef struct de_ui_graph_state {
    de_ui_node_graph_source source;
    u32 mode;         /* node_graph.c graph_mode */
    u32 press_button; /* 0 left, touch or pen; 1 middle; 2 right */
    u32 select_op;    /* the SELECT op the press chose (marquee and release) */
    u32 generation;   /* bumped by invalidate: labels read their titles again */
    de_ui_graph_hit press_hit, wire_from, wire_target, last_tap;
    de_vec2 press_at, last_at, move_total, wire_end, pinch_graph; /* physical / graph */
    f32 press_time, last_tap_time, pinch_dist, pinch_zoom;
    u64 finger[2];
    u32 finger_device[2];
    bool press_touch, dragged, wire_valid, press_kept, press_double, lock, last_tap_valid;
    bool held_context, pinching;
    de_ui_node_graph_stats stats;
} de_ui_graph_state;
typedef struct de_ui_graph_label {
    de_entity owner;
    u32 node, generation;
} de_ui_graph_label;
typedef struct de_ui_advanced {
    de_ui *ui;
    de_component input, editor, dropdown, popup, scroll, scroll_state, list, list_state;
    de_component tabs, tab_state, tooltip, tooltip_state, item, header;
    de_component color_picker, color_state, color_part;
    de_component data_grid, grid_state, grid_part, grid_row;
    de_component node_graph, graph_state, graph_label;
    u32 *graph_scratch; /* Edit index arrays for every canvas; grown with ui->alloc. */
    u32 graph_scratch_capacity;
    de_action_map grid_map;
    de_entity grid_map_owner; /* The focused grid whose "ui.grid" map is pushed. */
    de_entity active_input;
    de_ui_edit_storage *documents;
    de_ui_text_edit_observer edit_observer;
    void *edit_observer_user;
    de_action_map edit_map;
    bool edit_pushed;
    de_entity *entities;
    u32 count;
    de_system prepare, input_system;
    de_event_reader events;
    de_ui_widget_draw_fn base_draw;
    void *base_user;
    f32 time;
    de_result (*clipboard_set)(const char *);
    size_t (*clipboard_get)(char *, size_t);
} de_ui_advanced;
de_result de_ui__advanced_init(de_ui *ui);
void de_ui__advanced_shutdown(de_ui *ui);
void de_ui__advanced_attach(de_ui *ui);
void de_ui__advanced_detach(de_ui *ui);
de_component de_ui__advanced_component(de_ui *ui, const char *name, u32 size, u32 align,
                                       const de_field_info *fields, u32 count, bool authored);
void de_ui__advanced_tag(de_ui *ui, de_entity e, de_ui_widget_type type);
void de_ui__input_notify(de_ui *ui, de_entity e, de_ui_text_edit edit);
const char *de_ui__input_data(const DeUiTextInput *in, const de_ui_editor *state);
const char *de_ui__input_display(const de_ui_editor *state);
u32 de_ui__input_boundaries(const DeUiTextInput *in, de_ui_editor *state, u32 small[257],
                            const u32 **out);
bool de_ui__input_reserve(de_ui_editor *state, u32 bytes);
void de_ui__input_changed(de_ui_editor *state);
bool de_ui__input_history(DeUiTextInput *in, de_ui_editor *state, u32 lo, u32 hi, de_str text);
void de_ui__documents_collect(de_ui *ui, bool all);
void de_ui__document_prepare(de_ui *ui, de_entity e);
char *de_ui__input_display_reserve(de_ui_editor *state, u32 bytes);
void de_ui__input_refresh(de_ui *ui, de_entity e);
void de_ui__input_prepare(de_ui *ui, de_entity e);
void de_ui__input_frame(de_ui *ui, de_entity e, f32 dt);
void de_ui__input_submit(de_ui *ui, de_entity e);
void de_ui__input_cancel(de_ui *ui, de_entity e);
void de_ui__input_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__input_geometry(de_ui *ui, de_entity e, de_vec2 *offset, f32 *width, void *user);
bool de_ui__input_replace(DeUiTextInput *input, de_ui_editor *state, de_str text);
void de_ui__input_move(DeUiTextInput *input, de_ui_editor *state, i32 direction, bool extend,
                       bool word);
void de_ui__dropdown_prepare(de_ui *ui, de_entity e);
void de_ui__dropdown_submit(de_ui *ui, de_entity e);
void de_ui__dropdown_cancel(de_ui *ui, de_entity e);
void de_ui__dropdown_event(de_ui *ui, const de_ui_event *event);
void de_ui__scroll_prepare(de_ui *ui, de_entity e, f32 dt);
void de_ui__scroll_frame(de_ui *ui, de_entity e, f32 dt);
void de_ui__scroll_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__scroll_content(de_ui *ui, de_entity e, de_vec4 *content);
void de_ui__scroll_into_view(de_ui *ui, de_entity container, de_entity child);
void de_ui__list_prepare(de_ui *ui, de_entity e);
void de_ui__tabs_prepare(de_ui *ui, de_entity e);
void de_ui__tabs_event(de_ui *ui, const de_ui_event *event);
void de_ui__tabs_submit(de_ui *ui, de_entity e);
void de_ui__tabs_increment(de_ui *ui, de_entity e);
void de_ui__tabs_decrement(de_ui *ui, de_entity e);
void de_ui__color_prepare(de_ui *ui, de_entity e);
void de_ui__color_event(de_ui *ui, const de_ui_event *event);
void de_ui__color_increment(de_ui *ui, de_entity e);
void de_ui__color_decrement(de_ui *ui, de_entity e);
bool de_ui__color_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase);
void de_ui__color_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__grid_prepare(de_ui *ui, de_entity e);
void de_ui__grid_frame(de_ui *ui, de_entity e);
void de_ui__grid_event(de_ui *ui, const de_ui_event *event);
void de_ui__grid_submit(de_ui *ui, de_entity e);
bool de_ui__grid_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase);
void de_ui__grid_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__grid_release_map(de_ui *ui);
void de_ui__graph_prepare(de_ui *ui, de_entity e);
void de_ui__graph_frame(de_ui *ui, de_entity e);
bool de_ui__graph_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase);
void de_ui__graph_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__tooltip_prepare(de_ui *ui, de_entity e, f32 dt);
de_entity de_ui__advanced_node(de_ui *ui, de_entity parent, f32 width, f32 height);
typedef struct de_ui_popup_context {
    de_entity parent;
    de_vec4 bounds;
    f32 scale;
} de_ui_popup_context;
de_ui_popup_context de_ui__popup_context(de_ui *ui, de_entity owner);
#endif
