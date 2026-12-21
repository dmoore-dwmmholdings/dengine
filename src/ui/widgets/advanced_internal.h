#ifndef DE_UI_ADVANCED_INTERNAL_H
#define DE_UI_ADVANCED_INTERNAL_H
#include "widgets_internal.h"
#include "ui/render/draw_list.h"
#include <string.h>
/* Runtime components contain no owning pointers: archetype moves/copies are safe. */
typedef struct de_ui_edit_storage de_ui_edit_storage;
typedef struct de_ui_editor {
    u32 anchor, displayed_caret, preedit_start, preedit_end;
    u32 clause_start, clause_end; /* IME target clause in display bytes (DENG-934) */
    char display[2048];
    de_ui_edit_storage *storage; /* Borrowed; advanced owns storage, keyed by full entity ID. */
    f32 scroll_x, scroll_y, preferred_x, blink, last_click;
    bool preferred_valid;
    bool dragging, initialized, suspended;
    /* DENG-934: IME composition was active this or the previous frame; editing keys wait. */
    bool composing, was_composing;
    bool keyboard_set;
    bool placeholder_shown; /* DENG-1347: the text node currently holds the placeholder */
    u16 placeholder_len;
    char placeholder[256];
    de_platform_text_options keyboard;
} de_ui_editor;
typedef struct de_ui_scroll_state {
    de_vec2 extent, velocity;
    i32 dragging;
    f32 drag_start, offset_start;
} de_ui_scroll_state;
typedef struct de_ui_overlay_state { /* DENG-1229: present = the root draws above floating panels */
    bool above;
} de_ui_overlay_state;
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
    /* DENG-1381: variable row heights. `tops` (borrowed from the data grid) holds tops_rows + 1
     * row offsets in reference pixels (a prefix sum); it counts only while tops_rows equals the
     * list's item_count. NULL: every item is item_height tall. */
    const f32 *tops;
    u32 tops_rows;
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
    de_entity hbar; /* DENG-963: horizontal scrollbar, spawned on the first column overflow */
    de_ui_data_grid_source source;
    u32 cursor_row, cursor_column, anchor_row, column_anchor, columns_selected;
    de_ui_data_grid_range ranges[DE_UI_GRID_RANGE_MAX];
    de_ui_data_grid_range drag_base[DE_UI_GRID_RANGE_MAX];
    u32 range_count, drag_base_count;
    u32 generation, header_generation, built_columns;
    /* DENG-1381 wrap_cells: rows_y is a prefix sum of the row heights in reference pixels
     * (rows_count + 1 entries, owned by de_ui_advanced.grid_tops); rows_valid says it matches the
     * inputs below. */
    f32 *rows_y;
    u32 rows_count, content_epoch, rows_content_epoch, dirty_lo, dirty_hi;
    bool dirty_any;
    f32 rows_scale, rows_min, rows_font_size, rows_letter_spacing;
    f32 rows_widths[DE_UI_GRID_COLUMN_MAX];
    de_font rows_font;
    bool rows_valid, wrap_applied, rows_rtl;
    f32 widths[DE_UI_GRID_COLUMN_MAX]; /* Reference pixels, as laid out. */
    u32 edit_row, edit_column;
    bool edit_pending, edit_live, edit_error;
    bool edit_focused; /* DENG-1350: the editor has held focus; losing it again is a blur */
    char edit_seed[32]; /* DENG-965: text typed to open the editor; replaces the cell text */
    /* DENG-963: horizontal scroll in physical pixels; 0 shows the first column at the start edge.
     * hscroll says the columns are wider than the body and the scroll is applied. */
    f32 scroll_x;
    bool hscroll;
    /* Pointer press. zone: 0 none, 1 header, 2 body, 3 horizontal scrollbar. */
    de_vec2 press_at;
    f32 press_offset, press_scroll_x;
    bool press_thumb;
    u32 press_row, press_column, press_zone, drag_row;
    bool press_touch, panned, press_add, press_double;
    u32 last_row, last_column;
    f32 last_time;
    bool last_valid;
} de_ui_grid_state;
enum { DE_UI__GRID_HEADER_CELL = 1, DE_UI__GRID_CELL, DE_UI__GRID_EDITOR, DE_UI__GRID_HBAR };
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
    /* DENG-1383: nodes whose title is taller than HEADER - 8, ascending by node index. Their
     * header grows by hdr_extra (graph units) and the ports, body and hit tests move with it. */
    u32 hdr_node[DE_UI_GRAPH_LABEL_MAX];
    f32 hdr_extra[DE_UI_GRAPH_LABEL_MAX];
    u32 hdr_count;
} de_ui_graph_state;
typedef struct de_ui_graph_label {
    de_entity owner;
    u32 node, generation;
} de_ui_graph_label;
/* Forms (DENG-934): validation, context menu, modal sheet and autocomplete. */
typedef struct de_ui_field_state {
    de_entity message, marked; /* the inline message node; the node that carries the mark */
    char literal[DE_UI_FORM_LITERAL_MAX]; /* DENG-1350: literal message; wins over the loc id */
} de_ui_field_state;
typedef struct de_ui_field_mark {
    de_entity owner; /* the DeUiFormField whose state this node's border shows */
} de_ui_field_mark;
typedef struct de_ui_menu_state {
    de_entity popup, anchor;
    de_vec2 press_at;
    f32 press_time;
    bool open, pressing, moved, was_down;
} de_ui_menu_state;
typedef struct de_ui_sheet_state {
    de_ui_len width, height;
    u32 display;
    bool shown;
} de_ui_sheet_state;
typedef struct de_ui_complete_state {
    de_entity popup;
    char items[DE_UI_COMPLETE_MAX][DE_UI_COMPLETE_TEXT];
    u32 count, shown, highlight, start, end;
    bool was_down;
} de_ui_complete_state;
enum { DE_UI__PART_MESSAGE = 1, DE_UI__PART_MENU, DE_UI__PART_COMPLETE };
typedef struct de_ui_form_part {
    de_entity owner;
    u32 kind, index;
} de_ui_form_part;
/* DeUiFloatingPanel (DENG-1153). Positions are UI (physical) pixels. */
typedef struct de_ui_panel_state {
    de_vec2 position;           /* top-left corner */
    de_vec2 normalized;         /* position as fractions of the safe area: survives resizes */
    de_vec2 grab, press_at;     /* drag: pointer minus position; press point */
    de_vec4 bounds;             /* safe area of the last frame */
    de_ui_len height, min_height; /* authored heights while collapsed */
    /* Resize (DENG-1159). `wanted` is the chosen size in reference pixels; an axis at 0 means
     * the content sizes it. `authored_*` hold the node's own width and height while the panel
     * owns them (`own_*`). `grab_*` hold the state at a resize press, for a cancel. */
    de_vec2 wanted, grab_size, grab_wanted;
    de_ui_len authored_width, authored_height;
    u32 grab_dock;
    bool own_width, own_height, resizing;
    u32 dock;
    u32 stack; /* raise order: 0 = never raised, else the value of de_ui_advanced.panel_stack */
    bool placed, dragging, moved, collapsed;
} de_ui_panel_state;
typedef struct de_ui_panel_part {
    de_entity owner; /* title bar: the panel. Hidden child: the panel. */
    u32 display;     /* hidden child: its display before the collapse */
    bool hidden;
} de_ui_panel_part;
typedef struct de_ui_advanced {
    de_ui *ui;
    de_component input, editor, dropdown, popup, scroll, scroll_state, list, list_state;
    de_component tabs, tab_state, tooltip, tooltip_state, item, header;
    de_component color_picker, color_state, color_part;
    de_component data_grid, grid_state, grid_part, grid_row;
    de_component node_graph, graph_state, graph_label;
    de_component form_field, field_state, field_mark, context_menu, menu_state;
    de_component sheet, sheet_state, autocomplete, complete_state, form_part;
    de_component floating_panel, panel_state, panel_part, overlay_state;
    u32 *graph_scratch; /* Edit index arrays for every canvas; grown with ui->alloc. */
    u32 graph_scratch_capacity;
    de_action_map grid_map;
    de_entity grid_map_owner; /* The focused grid whose "ui.grid" map is pushed. */
    de_action_map panel_map;
    de_entity panel_map_owner; /* The focused title bar whose "ui.panel" map is pushed. */
    u32 panel_stack;           /* Last raise order handed out (DENG-1160). */
    de_entity panel_focus;     /* The panel that held focus last frame, to raise on a change. */
    de_entity active_input;
    struct de_ui_grid_tops *grid_tops; /* DENG-1381: row offset buffers, one per wrapping grid */
    u32 grid_tops_count, grid_tops_capacity;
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
de_platform_text_options de_ui__input_keyboard(de_ui *ui, de_entity e);
/* DENG-1347: true while input `e` shows its placeholder in place of an empty value. */
bool de_ui__input_placeholder_shown(const de_ui *ui, de_entity e);
/* The placeholder text of input `e`, or an empty str. */
de_str de_ui__input_placeholder(const de_ui *ui, de_entity e);
u32 de_ui__input_underline(de_text_layout *l, u32 from, u32 to, f32 x, f32 y, f32 thickness,
                           de_ui_draw_emitter *em);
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
void de_ui__grid_free_tops(de_ui *ui);
/* DENG-1351: scroll track and thumb colours and a validation mark colour, after style classes. */
void de_ui__scroll_colors(de_ui *ui, de_vec4 *track, de_vec4 *thumb);
de_vec4 de_ui__field_mark_color(de_ui *ui, de_ui_validation state);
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
void de_ui__field_prepare(de_ui *ui, de_entity e);
void de_ui__field_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__field_release(de_ui *ui, de_entity e);
void de_ui__menu_prepare(de_ui *ui, de_entity e);
void de_ui__menu_frame(de_ui *ui, de_entity e);
void de_ui__menu_event(de_ui *ui, const de_ui_event *event);
void de_ui__sheet_prepare(de_ui *ui, de_entity e);
void de_ui__sheet_event(de_ui *ui, const de_ui_event *event);
void de_ui__sheet_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em);
void de_ui__sheet_hide(de_ui *ui, de_entity e);
void de_ui__complete_prepare(de_ui *ui, de_entity e);
void de_ui__complete_event(de_ui *ui, const de_ui_event *event);
/* An open list takes Up, Down, Escape and (with a highlight) Return. True when it took a key. */
bool de_ui__complete_keys(de_ui *ui, de_entity e, de_input *input);
void de_ui__complete_close(de_ui *ui, de_entity e);
/* True when `hit` is inside the suggestion list of input `e`. */
bool de_ui__complete_contains(de_ui *ui, de_entity e, de_entity hit);
void de_ui__panel_prepare(de_ui *ui, de_entity e);
void de_ui__panel_frame(de_ui *ui);
bool de_ui__panel_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase);
void de_ui__panel_release_map(de_ui *ui);
/* Raise the floating panel that holds `e` (a press on it). False when `e` is in no panel. */
bool de_ui__panel_raise_at(de_ui *ui, de_entity e);
/* Draw layer of root `root`: its raise order when it is a raised floating panel, else 0. */
u32 de_ui__panel_layer(const de_ui *ui, de_entity root);
/* True when `root` was put above floating panels with de_ui_overlay_root_set() (DENG-1229). */
bool de_ui__overlay_root(const de_ui *ui, de_entity root);
void de_ui__tooltip_prepare(de_ui *ui, de_entity e, f32 dt);
de_entity de_ui__advanced_node(de_ui *ui, de_entity parent, f32 width, f32 height);
typedef struct de_ui_popup_context {
    de_entity parent;
    de_vec4 bounds;
    f32 scale;
} de_ui_popup_context;
de_ui_popup_context de_ui__popup_context(de_ui *ui, de_entity owner);
#endif
