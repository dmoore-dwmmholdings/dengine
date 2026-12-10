#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include "ui/world/world_internal.h"
#include <math.h>
de_component de_ui__advanced_component(de_ui *ui, const char *name, u32 size, u32 align,
                                       const de_field_info *fields, u32 count, bool authored) {
    de_type_registry *r = de_world_types(ui->world);
    de_type_id id = de_type_find(r, name);
    if (!id.id && de_type_register_ex(r,
                                      &(de_type_desc){.name = name,
                                                      .size = size,
                                                      .align = align,
                                                      .version = 1,
                                                      .is_pod = true,
                                                      .fields = fields,
                                                      .field_count = count},
                                      &id, NULL) != DE_OK)
        return (de_component){0};
    return de_component_register(ui->world, id,
                                 authored ? DE_COMP_SERIALIZE | DE_COMP_SNAPSHOT : 0);
}
#define F(T, m, k) DE_FIELD(T, m, k, DE_FIELD_DEFAULT)
#define A(T, m, k, n)                                                                              \
    DE_FIELD_EX(T, m, DE_FK_FIXED_ARRAY, DE_FIELD_DEFAULT, {0, 0, NULL, NULL, k, n})
#define REG(field, T, fields, auth)                                                                \
    a->field = de_ui__advanced_component(ui, #T, sizeof(T), _Alignof(T), fields,                   \
                                         sizeof(fields) / sizeof((fields)[0]), auth)
#define RUN(field, T)                                                                              \
    a->field = de_ui__advanced_component(ui, #T, sizeof(T), _Alignof(T), NULL, 0, false)
static void reflect(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    static const de_field_info input[] = {
        A(DeUiTextInput, buffer, "u8", 256), F(DeUiTextInput, length, DE_FK_U32),
        F(DeUiTextInput, caret, DE_FK_U32), F(DeUiTextInput, password, DE_FK_BOOL),
        F(DeUiTextInput, multiline, DE_FK_BOOL)};
    static const de_field_info drop[] = {F(DeUiDropdown, selected, DE_FK_U32),
                                         F(DeUiDropdown, option_count, DE_FK_U32),
                                         A(DeUiDropdown, options, "name", 32)};
    static const de_field_info scroll[] = {F(DeUiScroll, offset, DE_FK_VEC2),
                                           F(DeUiScroll, horizontal, DE_FK_BOOL),
                                           F(DeUiScroll, vertical, DE_FK_BOOL)};
    static const de_field_info list[] = {F(DeUiList, item_count, DE_FK_U32),
                                         F(DeUiList, item_height, DE_FK_F32),
                                         F(DeUiList, item_template, DE_FK_ASSET)};
    static const de_field_info tabs[] = {F(DeUiTabs, active, DE_FK_U32)};
    static const de_field_info tip[] = {F(DeUiTooltip, loc_id, DE_FK_NAME),
                                        F(DeUiTooltip, delay, DE_FK_F32)};
    static const de_field_info color[] = {
        F(DeUiColorPicker, rgba, DE_FK_U32),          F(DeUiColorPicker, hue, DE_FK_F32),
        F(DeUiColorPicker, saturation, DE_FK_F32),    F(DeUiColorPicker, value, DE_FK_F32),
        A(DeUiColorPicker, swatches, "u32", 16),      F(DeUiColorPicker, swatch_count, DE_FK_U32),
        F(DeUiColorPicker, alpha, DE_FK_BOOL),        F(DeUiColorPicker, eyedropper, DE_FK_BOOL)};
    static const de_field_info grid[] = {
        F(DeUiDataGrid, row_count, DE_FK_U32),
        F(DeUiDataGrid, row_height, DE_FK_F32),
        F(DeUiDataGrid, header_height, DE_FK_F32),
        A(DeUiDataGrid, column_ids, "name", DE_UI_GRID_COLUMN_MAX),
        A(DeUiDataGrid, column_titles, "name", DE_UI_GRID_COLUMN_MAX),
        A(DeUiDataGrid, column_widths, "f32", DE_UI_GRID_COLUMN_MAX),
        A(DeUiDataGrid, column_flags, "u32", DE_UI_GRID_COLUMN_MAX),
        F(DeUiDataGrid, column_count, DE_FK_U32),
        F(DeUiDataGrid, sort_column, DE_FK_U32),
        F(DeUiDataGrid, sort, DE_FK_U32),
        F(DeUiDataGrid, select, DE_FK_U32),
        F(DeUiDataGrid, read_only, DE_FK_BOOL),
        F(DeUiDataGrid, touch_toggle, DE_FK_BOOL),
        F(DeUiDataGrid, wrap_cells, DE_FK_BOOL)};
    static const de_field_info graph[] = {
        F(DeUiNodeGraph, pan, DE_FK_VEC2),          F(DeUiNodeGraph, zoom, DE_FK_F32),
        F(DeUiNodeGraph, min_zoom, DE_FK_F32),      F(DeUiNodeGraph, max_zoom, DE_FK_F32),
        F(DeUiNodeGraph, grid_spacing, DE_FK_F32),  F(DeUiNodeGraph, flags, DE_FK_U32)};
    static const de_field_info field[] = {F(DeUiFormField, state, DE_FK_U32),
                                          F(DeUiFormField, message, DE_FK_NAME),
                                          F(DeUiFormField, control, DE_FK_ENTITY)};
    static const de_field_info menu[] = {A(DeUiContextMenu, items, "name", DE_UI_MENU_ITEM_MAX),
                                         F(DeUiContextMenu, item_count, DE_FK_U32),
                                         F(DeUiContextMenu, disabled, DE_FK_U32),
                                         F(DeUiContextMenu, hold, DE_FK_F32)};
    static const de_field_info sheet[] = {F(DeUiModalSheet, open, DE_FK_BOOL),
                                          F(DeUiModalSheet, dismissible, DE_FK_BOOL),
                                          F(DeUiModalSheet, scrim, DE_FK_VEC4)};
    static const de_field_info complete[] = {F(DeUiAutocomplete, max_visible, DE_FK_U32)};
    static const de_field_info floating[] = {F(DeUiFloatingPanel, title_bar, DE_FK_ENTITY),
                                             F(DeUiFloatingPanel, snap_distance, DE_FK_F32),
                                             F(DeUiFloatingPanel, key_step, DE_FK_F32),
                                             F(DeUiFloatingPanel, collapsed, DE_FK_BOOL),
                                             F(DeUiFloatingPanel, resizable, DE_FK_BOOL),
                                             F(DeUiFloatingPanel, resize_grip, DE_FK_ENTITY),
                                             F(DeUiFloatingPanel, min_size, DE_FK_VEC2),
                                             F(DeUiFloatingPanel, max_size, DE_FK_VEC2)};
    static const de_field_info focus[] = {
        F(DeUiFocusable, tab_index, DE_FK_I32), F(DeUiFocusable, up, DE_FK_ENTITY),
        F(DeUiFocusable, down, DE_FK_ENTITY), F(DeUiFocusable, left, DE_FK_ENTITY),
        F(DeUiFocusable, right, DE_FK_ENTITY)};
    ui->widgets->focusable = de_ui__advanced_component(ui, "DeUiFocusable", sizeof(DeUiFocusable),
                                                       _Alignof(DeUiFocusable), focus, 5, true);
    REG(input, DeUiTextInput, input, true);
    REG(dropdown, DeUiDropdown, drop, true);
    REG(scroll, DeUiScroll, scroll, true);
    REG(list, DeUiList, list, true);
    REG(tabs, DeUiTabs, tabs, true);
    REG(tooltip, DeUiTooltip, tip, true);
    REG(color_picker, DeUiColorPicker, color, true);
    REG(data_grid, DeUiDataGrid, grid, true);
    RUN(grid_state, de_ui_grid_state);
    RUN(grid_part, de_ui_grid_part);
    RUN(grid_row, de_ui_grid_row);
    REG(node_graph, DeUiNodeGraph, graph, true);
    RUN(graph_state, de_ui_graph_state);
    RUN(graph_label, de_ui_graph_label);
    REG(form_field, DeUiFormField, field, true);
    RUN(field_state, de_ui_field_state);
    RUN(field_mark, de_ui_field_mark);
    REG(context_menu, DeUiContextMenu, menu, true);
    RUN(menu_state, de_ui_menu_state);
    REG(sheet, DeUiModalSheet, sheet, true);
    RUN(sheet_state, de_ui_sheet_state);
    REG(autocomplete, DeUiAutocomplete, complete, true);
    RUN(complete_state, de_ui_complete_state);
    RUN(form_part, de_ui_form_part);
    REG(floating_panel, DeUiFloatingPanel, floating, true);
    RUN(panel_state, de_ui_panel_state);
    RUN(panel_part, de_ui_panel_part);
    RUN(overlay_state, de_ui_overlay_state);
    RUN(color_state, de_ui_color_state);
    RUN(color_part, de_ui_color_part);
    RUN(editor, de_ui_editor);
    RUN(popup, de_ui_popup_state);
    RUN(scroll_state, de_ui_scroll_state);
    RUN(list_state, de_ui_list_state);
    RUN(item, de_ui_item_state);
    a->header = de_ui__advanced_component(ui, "de_ui_header_state", sizeof(de_ui_item_state),
                                          _Alignof(de_ui_item_state), NULL, 0, false);
    RUN(tab_state, de_ui_tab_state);
    RUN(tooltip_state, de_ui_tooltip_state);
}
#undef F
#undef A
#undef REG
#undef RUN
void de_ui__advanced_tag(de_ui *ui, de_entity e, de_ui_widget_type type) {
    const DeUiWidgetType *old = de_entity_get_const(ui->world, e, ui->style->widget);
    if (!old || old->type != type) {
        DeUiWidgetType *tag = de_entity_add(ui->world, e, ui->style->widget);
        if (tag)
            tag->type = type;
    }
}
de_ui_popup_context de_ui__popup_context(de_ui *ui, de_entity owner) {
    de_ui_popup_context context = {
        .bounds = {(f32)ui->safe.left, (f32)ui->safe.top,
                   fmaxf(0, (f32)ui->width - ui->safe.left - ui->safe.right),
                   fmaxf(0, (f32)ui->height - ui->safe.top - ui->safe.bottom)},
        .scale = ui->scale};
    de_entity root = owner, parent = de_entity_parent(ui->world, root);
    while (parent.bits && de_entity_has(ui->world, parent, ui->ids.node)) {
        root = parent;
        parent = de_entity_parent(ui->world, root);
    }
    if (de_ui__world_root_extent(ui, root, &context.bounds)) {
        /* Portal to the panel root, outside any scroll/control clip, in panel-local pixels. */
        context.parent = root;
        context.scale = 1;
    }
    return context;
}
de_entity de_ui__advanced_node(de_ui *ui, de_entity parent, f32 w, f32 h) {
    de_entity e = de_entity_spawn(ui->world);
    if (!e.bits)
        return e;
    DeUiNode *n = de_entity_add(ui->world, e, ui->ids.node);
    if (!n) {
        de_entity_despawn(ui->world, e);
        return (de_entity){0};
    }
    n->width = (de_ui_len){DE_UI_PX, w};
    n->height = (de_ui_len){DE_UI_PX, h};
    n->shrink = 0;
    if (parent.bits)
        de_entity_set_parent(ui->world, e, parent);
    return e;
}
static void collect(const de_query_chunk *c, void *user) {
    de_ui_advanced *a = user;
    if (!c->count)
        return;
    /* Query slices share one archetype. Plain layout nodes need no widget
     * reconciliation; retain runtime owners for refresh and detach cleanup. */
    const de_component relevant[] = {a->input,   a->dropdown, a->scroll, a->list,         a->tabs,
                                     a->tooltip, a->editor,   a->popup,  a->tooltip_state,
                                     a->color_picker, a->data_grid, a->node_graph,
                                     a->form_field, a->field_state, a->context_menu,
                                     a->menu_state, a->sheet, a->sheet_state, a->autocomplete,
                                     a->complete_state, a->floating_panel};
    bool found = false;
    for (u32 i = 0; i < sizeof relevant / sizeof relevant[0]; ++i)
        if (relevant[i].id && de_entity_has(a->ui->world, c->entities[0], relevant[i])) {
            found = true;
            break;
        }
    if (!found)
        return;
    for (u32 i = 0; i < c->count && a->count < a->ui->capacity; ++i)
        a->entities[a->count++] = c->entities[i];
}
static void prepare(de_system_ctx *ctx) {
    de_ui_advanced *a = ctx->user;
    de_ui *ui = a->ui;
    a->count = 0;
    de_ui__documents_collect(ui, false);
    f32 dt = isfinite(ctx->dt) && ctx->dt > 0 ? ctx->dt : 0;
    a->time += dt;
    de_query_each(ui->world, ctx->queries[0], collect, a);
    for (u32 i = 0; i < a->count; ++i) {
        de_entity e = a->entities[i];
        if (de_entity_has(ui->world, e, a->input))
            de_ui__input_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->dropdown))
            de_ui__dropdown_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->scroll))
            de_ui__scroll_prepare(ui, e, dt);
        if (de_entity_has(ui->world, e, a->list))
            de_ui__list_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->tabs))
            de_ui__tabs_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->tooltip))
            de_ui__tooltip_prepare(ui, e, dt);
        if (de_entity_has(ui->world, e, a->color_picker))
            de_ui__color_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->data_grid))
            de_ui__grid_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->node_graph))
            de_ui__graph_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->form_field))
            de_ui__field_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->context_menu))
            de_ui__menu_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->sheet))
            de_ui__sheet_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->complete_state))
            de_ui__complete_prepare(ui, e);
        if (de_entity_has(ui->world, e, a->floating_panel))
            de_ui__panel_prepare(ui, e);
    }
    const de_ui_event *event;
    while ((event = de_event_next(ui->world, &a->events))) {
        de_ui_event copy = *event;
        de_ui__dropdown_event(ui, &copy);
        de_ui__tabs_event(ui, &copy);
        de_ui__color_event(ui, &copy);
        de_ui__grid_event(ui, &copy);
        de_ui__menu_event(ui, &copy);
        de_ui__sheet_event(ui, &copy);
        de_ui__complete_event(ui, &copy);
    }
    /* Structural reconciliation may move editor components; refresh borrowed display views last. */
    for (u32 i = 0; i < a->count; ++i)
        if (de_entity_alive(ui->world, a->entities[i]) &&
            de_entity_has(ui->world, a->entities[i], a->editor))
            de_ui__input_refresh(ui, a->entities[i]);
}
static void input_frame(de_system_ctx *ctx) {
    de_ui_advanced *a = ctx->user;
    de_ui *ui = a->ui;
    a->count = 0;
    de_query_each(ui->world, ctx->queries[0], collect, a);
    /* Take the grid map off before an editor pushes its own map on top of it. */
    de_ui__grid_release_map(ui);
    for (u32 i = 0; i < a->count; ++i) {
        de_entity e = a->entities[i];
        if (de_entity_has(ui->world, e, a->input))
            de_ui__input_frame(ui, e, ctx->dt);
        if (de_entity_has(ui->world, e, a->scroll))
            de_ui__scroll_frame(ui, e, ctx->dt);
        if (de_entity_has(ui->world, e, a->data_grid))
            de_ui__grid_frame(ui, e);
        if (de_entity_has(ui->world, e, a->node_graph))
            de_ui__graph_frame(ui, e);
        if (de_entity_has(ui->world, e, a->context_menu))
            de_ui__menu_frame(ui, e);
    }
    de_ui__grid_release_map(ui);
    de_ui__panel_frame(ui);
    if (ui->desc.input && !a->ui->widgets->table.request_focus &&
        de_key_pressed(ui->desc.input, DE_KEY_ESCAPE))
        for (u32 i = 0; i < a->count; ++i)
            if (de_entity_has(ui->world, a->entities[i], a->dropdown))
                de_ui__dropdown_cancel(ui, a->entities[i]);
}
/* One drag hook serves every draggable advanced widget: each returns false for a foreign entity. */
static bool pointer_drag(de_ui *ui, de_entity e, de_vec2 position, de_ui_drag_phase phase) {
    return de_ui__color_drag(ui, e, position, phase) || de_ui__grid_drag(ui, e, position, phase) ||
           de_ui__graph_drag(ui, e, position, phase) || de_ui__panel_drag(ui, e, position, phase);
}
static void draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em, void *user) {
    de_ui_advanced *a = user;
    if (a->base_draw)
        a->base_draw(ui, e, r, em, a->base_user);
    /* Grid fills (an editor's background) go under the caret and selection of a text input. */
    if (a->grid_part.id && de_entity_has(ui->world, e, a->grid_part))
        de_ui__grid_draw(ui, e, r, em);
    if (de_entity_has(ui->world, e, a->input))
        de_ui__input_draw(ui, e, r, em);
    if (de_entity_has(ui->world, e, a->scroll))
        de_ui__scroll_draw(ui, e, r, em);
    if (a->color_part.id && de_entity_has(ui->world, e, a->color_part))
        de_ui__color_draw(ui, e, r, em);
    if (a->node_graph.id && de_entity_has(ui->world, e, a->node_graph))
        de_ui__graph_draw(ui, e, r, em);
    if (a->field_mark.id && de_entity_has(ui->world, e, a->field_mark))
        de_ui__field_draw(ui, e, r, em);
    if (a->sheet_state.id && de_entity_has(ui->world, e, a->sheet_state))
        de_ui__sheet_draw(ui, e, r, em);
}
de_result de_ui__advanced_init(de_ui *ui) {
    de_ui_advanced *a = DE_NEW(ui->alloc, de_ui_advanced, DE_MEM_UI);
    if (!a)
        return DE_ERR_OUT_OF_MEMORY;
    memset(a, 0, sizeof *a);
    ui->advanced = a;
    a->ui = ui;
    a->clipboard_set = de_platform_clipboard_set;
    a->clipboard_get = de_platform_clipboard_get;
    a->entities =
        DE_ALLOC(ui->alloc, (u64)ui->capacity * sizeof(de_entity), _Alignof(de_entity), DE_MEM_UI);
    return a->entities ? DE_OK : DE_ERR_OUT_OF_MEMORY;
}
void de_ui__advanced_detach(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    if (!a)
        return;
    if (ui->world) {
        a->count = 0;
        if (ui->all_nodes.id)
            de_query_each(ui->world, ui->all_nodes, collect, a);
        for (u32 i = 0; i < a->count; ++i) {
            de_entity e = a->entities[i];
            if (!de_entity_alive(ui->world, e))
                continue;
            if (a->popup.id && de_entity_has(ui->world, e, a->popup))
                de_ui__dropdown_cancel(ui, e);
            if (a->menu_state.id && de_entity_has(ui->world, e, a->menu_state))
                de_ui_context_menu_close(ui, e);
            if (a->complete_state.id && de_entity_has(ui->world, e, a->complete_state))
                de_ui__complete_close(ui, e);
            if (a->sheet_state.id && de_entity_has(ui->world, e, a->sheet_state))
                de_ui__sheet_hide(ui, e);
            if (a->field_state.id && de_entity_has(ui->world, e, a->field_state))
                de_ui__field_release(ui, e);
            if (a->tooltip_state.id) {
                de_ui_tooltip_state *s = de_entity_get(ui->world, e, a->tooltip_state);
                if (s) {
                    de_entity popup = s->popup, anchor = s->anchor;
                    s->popup = s->anchor = (de_entity){0};
                    s->elapsed = 0;
                    if (de_entity_alive(ui->world, popup))
                        de_entity_despawn_recursive(ui->world, popup);
                    if (de_entity_alive(ui->world, anchor))
                        de_entity_despawn_recursive(ui->world, anchor);
                }
            }
        }
        de_ui__documents_collect(ui, true);
        if (a->prepare.id)
            de_system_remove(ui->world, a->prepare);
        if (a->input_system.id)
            de_system_remove(ui->world, a->input_system);
    }
    a->prepare = a->input_system = (de_system){0};
    a->active_input = (de_entity){0};
    if (a->edit_pushed && ui->desc.input)
        de_action_map_pop(ui->desc.input, a->edit_map);
    a->edit_pushed = false;
    if (a->grid_map_owner.bits && ui->desc.input)
        de_action_map_pop(ui->desc.input, a->grid_map);
    a->grid_map_owner = (de_entity){0};
    de_ui__panel_release_map(ui);
    if (ui->desc.input)
        de_text_input_stop(ui->desc.input);
}
void de_ui__advanced_shutdown(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    if (!a)
        return;
    de_ui__advanced_detach(ui);
    de_ui__grid_free_tops(ui);
    if (a->graph_scratch)
        DE_FREE(ui->alloc, a->graph_scratch, (u64)a->graph_scratch_capacity * sizeof(u32));
    if (a->entities)
        DE_FREE(ui->alloc, a->entities, (u64)ui->capacity * sizeof(de_entity));
    DE_FREE(ui->alloc, a, sizeof *a);
    ui->advanced = NULL;
}
void de_ui__advanced_attach(de_ui *ui) {
    de_ui_advanced *a = ui->advanced;
    reflect(ui);
    /* Create a stable recorded action schema at attachment; only activation changes on focus. */
    if (ui->desc.input) {
        a->edit_map = de_action_map_find(ui->desc.input, "ui.text_edit");
        if (!a->edit_map.id) {
            a->edit_map = de_action_map_create(ui->desc.input, "ui.text_edit");
            static const de_key keys[] = {DE_KEY_LEFT,   DE_KEY_RIGHT, DE_KEY_UP,
                                          DE_KEY_DOWN,   DE_KEY_HOME,  DE_KEY_END,
                                          DE_KEY_RETURN, DE_KEY_SPACE, DE_KEY_ESCAPE};
            for (u32 i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                de_binding b = {
                    .source = DE_BIND_KEY, .code = keys[i], .composite_slot = DE_COMPOSITE_NONE};
                de_action_add(ui->desc.input, a->edit_map,
                              &(de_action_desc){.name = de_key_name(keys[i]),
                                                .type = DE_ACTION_BUTTON,
                                                .bindings = &b,
                                                .binding_count = 1});
            }
        }
        de_action_map_set_flags(ui->desc.input, a->edit_map, DE_INPUT_CONTEXT_BLOCKS_LOWER);
        /* "ui.grid" (DENG-933): while a grid has focus, its keys do not move focus. */
        a->grid_map = de_action_map_find(ui->desc.input, "ui.grid");
        if (!a->grid_map.id) {
            a->grid_map = de_action_map_create(ui->desc.input, "ui.grid");
            static const de_key keys[] = {DE_KEY_LEFT,   DE_KEY_RIGHT,  DE_KEY_UP,
                                          DE_KEY_DOWN,   DE_KEY_HOME,   DE_KEY_END,
                                          DE_KEY_PAGEUP, DE_KEY_PAGEDOWN, DE_KEY_RETURN,
                                          DE_KEY_SPACE,  DE_KEY_F2};
            for (u32 i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                de_binding b = {
                    .source = DE_BIND_KEY, .code = keys[i], .composite_slot = DE_COMPOSITE_NONE};
                de_action_add(ui->desc.input, a->grid_map,
                              &(de_action_desc){.name = de_key_name(keys[i]),
                                                .type = DE_ACTION_BUTTON,
                                                .bindings = &b,
                                                .binding_count = 1});
            }
        }
        de_action_map_set_flags(ui->desc.input, a->grid_map, DE_INPUT_CONTEXT_BLOCKS_LOWER);
        /* "ui.panel" (DENG-1153): while a floating panel's title bar has focus, the arrows move
         * the panel and Return or Space collapses it, instead of moving focus or submitting. */
        a->panel_map = de_action_map_find(ui->desc.input, "ui.panel");
        if (!a->panel_map.id) {
            a->panel_map = de_action_map_create(ui->desc.input, "ui.panel");
            static const de_key keys[] = {DE_KEY_LEFT, DE_KEY_RIGHT,  DE_KEY_UP,
                                          DE_KEY_DOWN, DE_KEY_RETURN, DE_KEY_SPACE};
            for (u32 i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                de_binding b = {
                    .source = DE_BIND_KEY, .code = keys[i], .composite_slot = DE_COMPOSITE_NONE};
                de_action_add(ui->desc.input, a->panel_map,
                              &(de_action_desc){.name = de_key_name(keys[i]),
                                                .type = DE_ACTION_BUTTON,
                                                .bindings = &b,
                                                .binding_count = 1});
            }
        }
        de_action_map_set_flags(ui->desc.input, a->panel_map, DE_INPUT_CONTEXT_BLOCKS_LOWER);
    }
    a->events = de_event_reader_create(ui->world, ui->event);
    de_ui_widget_table *t = de_ui__widget_table(ui);
    t->entries[DE_UI_WIDGET_INPUT].submit = de_ui__input_submit;
    t->entries[DE_UI_WIDGET_INPUT].cancel = de_ui__input_cancel;
    t->entries[DE_UI_WIDGET_DROPDOWN].submit = de_ui__dropdown_submit;
    t->entries[DE_UI_WIDGET_DROPDOWN].cancel = de_ui__dropdown_cancel;
    t->entries[DE_UI_WIDGET_TABS].submit = de_ui__tabs_submit;
    t->entries[DE_UI_WIDGET_TABS].increment = de_ui__tabs_increment;
    t->entries[DE_UI_WIDGET_TABS].decrement = de_ui__tabs_decrement;
    t->entries[DE_UI_WIDGET_COLOR_PICKER].increment = de_ui__color_increment;
    t->entries[DE_UI_WIDGET_COLOR_PICKER].decrement = de_ui__color_decrement;
    t->entries[DE_UI_WIDGET_DATA_GRID].submit = de_ui__grid_submit;
    t->pointer_drag = pointer_drag;
    t->scroll_into_view = de_ui__scroll_into_view;
    t->refresh_text = de_ui__input_refresh;
    de_query_term term = {ui->ids.node, DE_READ};
    de_query_desc q = {.terms = &term, .term_count = 1};
    const char *before[] = {"ui.widgets", DE_UI_STYLE_SYSTEM, DE_UI_LAYOUT_SYSTEM
#if defined(DE_UI_NAVIGATION)
                            ,
                            "ui.focus"
#endif
    };
    a->prepare = de_system_add(
        ui->world, &(de_system_desc){.name = "ui.advanced",
                                     .schedule = DE_SCHEDULE_POST_UPDATE,
                                     .fn = prepare,
                                     .user = a,
                                     .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE,
                                     .queries = &q,
                                     .query_count = 1,
                                     .before = before,
                                     .before_count = sizeof(before) / sizeof(before[0])});
    const char *after[] = {"ui.pointer"};
    a->input_system = de_system_add(
        ui->world, &(de_system_desc){.name = "ui.edit",
                                     .schedule = DE_SCHEDULE_PRE_UPDATE,
                                     .fn = input_frame,
                                     .user = a,
                                     .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE,
                                     .queries = &q,
                                     .query_count = 1,
                                     .after = after,
                                     .after_count = 1});
    struct de_ui_render *r = ui->render;
    if (r) {
        a->base_draw = r->widget_draw;
        a->base_user = r->widget_user;
        de_ui__set_widget_draw(ui, draw, a);
    }
    de_ui__set_text_geometry(ui, de_ui__input_geometry, a);
    ui->content_geometry = de_ui__scroll_content;
}
