#ifndef DE_UI_WIDGETS_INTERNAL_H
#define DE_UI_WIDGETS_INTERNAL_H
#include "ui/ui_internal.h"
#include <dengine/de_input.h>
#define DE_UI_WIDGET_TYPE_COUNT 18u
typedef void (*de_ui_widget_action)(de_ui *ui, de_entity entity);
typedef struct de_ui_widget_entry {
    de_ui_widget_action submit, increment, decrement, cancel;
} de_ui_widget_entry;
typedef enum de_ui_drag_phase {
    DE_UI__DRAG_BEGIN,
    DE_UI__DRAG_MOVE,
    DE_UI__DRAG_END,
    DE_UI__DRAG_CANCEL
} de_ui_drag_phase;
/** Drag the captured entity to `position` (physical pixels, root-adjusted like sliders).
 * @return true when the entity is draggable; a handled release sends no CLICK or submit. */
typedef bool (*de_ui_pointer_drag_fn)(de_ui *ui, de_entity entity, de_vec2 position,
                                      de_ui_drag_phase phase);
typedef void (*de_ui_scroll_into_view_fn)(de_ui *ui, de_entity container, de_entity child);
typedef struct de_ui_widget_table {
    de_ui_widget_entry entries[DE_UI_WIDGET_TYPE_COUNT];
    de_ui_scroll_into_view_fn scroll_into_view;
    de_ui_widget_action request_focus;
    de_entity (*focused)(const de_ui *ui);
    de_ui_widget_action refresh_text; /**< Refresh display after a committed-buffer write. */
    de_ui_pointer_drag_fn pointer_drag; /**< Generic drag hook (colour picker, DENG-931). */
} de_ui_widget_table;
typedef struct de_ui_pointer_state {
    de_entity hovered, captured, root;
    de_vec2 position;
    bool down, consumed;
    bool external; /**< An injected pointer is down: the PreUpdate mouse pass leaves capture. */
    de_ui_pointer_input last;
    de_ui_pen_info pen_info; /**< Detail of the latest native pen event. */
    bool pen_off;       /**< The native pen route is off (set by the host, or by its PEN injection). */
    bool pen_native;    /**< The external pointer that is down came from the native pen route. */
    bool pen_idle;      /**< A pen left range: the mouse at `pen_idle_pos` is not a new hover. */
    de_vec2 pen_idle_pos;
} de_ui_pointer_state;
typedef struct de_ui_widgets {
    de_ui *ui;
    de_component button, toggle, slider, progress, focusable, auto_widget;
    /** Private marker: the hit test skips the entity, so a press reaches the node below. */
    de_component pointer_ignore;
    de_ui_widget_table table;
    de_ui_pointer_state pointer;
    de_entity *entities;
    u32 entity_count;
    de_system update_system, pointer_system;
    f32 time;
} de_ui_widgets;
void de_ui__image_register(de_ui *ui);
de_result de_ui__widgets_init(de_ui *ui);
void de_ui__widgets_shutdown(de_ui *ui);
void de_ui__widgets_attach(de_ui *ui);
void de_ui__widgets_detach(de_ui *ui);
de_ui_widget_table *de_ui__widget_table(de_ui *ui);
bool de_ui__widget_enabled(de_ui *ui, de_entity entity);
/** A zero root targets screen roots. Otherwise position is root-local physical pixels. */
de_entity de_ui__hit_test(de_ui *ui, de_entity root, de_vec2 position);
void de_ui__pointer_route(de_ui *ui, de_entity root, de_vec2 position, bool pressed, bool released,
                          bool down);
void de_ui__pointer_system(de_system_ctx *ctx);
/** Release the capture without activation; a drag gets DE_UI__DRAG_CANCEL. */
void de_ui__pointer_cancel(de_ui *ui);
void de_ui__widget_event(de_ui *ui, de_ui_event_kind kind, de_entity entity, de_name action,
                         f32 value);
void de_ui__button_submit(de_ui *ui, de_entity entity);
void de_ui__toggle_submit(de_ui *ui, de_entity entity);
void de_ui__slider_increment(de_ui *ui, de_entity entity);
void de_ui__slider_decrement(de_ui *ui, de_entity entity);
void de_ui__slider_drag(de_ui *ui, de_entity entity, de_vec2 position);
void de_ui__widgets_register_draw(de_ui *ui);
#endif
