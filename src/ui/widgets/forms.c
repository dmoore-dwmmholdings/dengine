/* Forms (DENG-934): field validation states, context menus, modal sheets and autocomplete.
 * Everything here reads the shared pointer route (mouse, touch and injected pointers) and the
 * focus system, so it runs headless. Popups are transient runtime nodes: detach removes them. */
#include "advanced_internal.h"
#include "ui/style/stylesheet_internal.h"
#include <math.h>
#define ROW_HEIGHT 32.f
#define MENU_WIDTH 200.f
#define HOLD_DEFAULT .5f
#define HOLD_SLOP 10.f /* reference pixels a long press may move */

static bool within(de_ui *ui, de_entity e, de_entity ancestor) {
    for (u32 depth = 0; e.bits && depth < ui->capacity; ++depth) {
        if (e.bits == ancestor.bits)
            return true;
        e = de_entity_parent(ui->world, e);
    }
    return false;
}
static bool rect_has(de_vec4 r, de_vec2 p) {
    return r.z > 0 && r.w > 0 && p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}
static void despawn(de_ui *ui, de_entity *e) {
    de_entity old = *e;
    *e = (de_entity){0};
    if (old.bits && de_entity_alive(ui->world, old))
        de_entity_despawn_recursive(ui->world, old);
}
static void tag_panel(de_ui *ui, de_entity e) {
    if (!de_entity_has(ui->world, e, ui->style->widget))
        de_ui__advanced_tag(ui, e, DE_UI_WIDGET_PANEL);
}
/* A new press this frame: a left mouse press, or a touch or pen that went down. */
static bool press_edge(de_ui *ui, bool *was_down) {
    bool down = ui->widgets->pointer.down, edge = down && !*was_down;
    *was_down = down;
    return edge || (ui->desc.input && de_mouse_pressed(ui->desc.input, DE_MOUSE_LEFT));
}
static de_entity list_popup(de_ui *ui, de_entity parent, f32 width, u32 rows, bool modal) {
    de_entity popup = de_ui__advanced_node(ui, parent, width, ROW_HEIGHT * (f32)rows);
    if (!popup.bits)
        return popup;
    DeUiNode *n = de_entity_get(ui->world, popup, ui->ids.node);
    n->direction = DE_UI_COLUMN;
    n->z_order = 1000;
    DeUiStyle *style = de_entity_add(ui->world, popup, ui->ids.style);
    style->background = (de_vec4){.08f, .1f, .16f, 1};
    style->border_width = 1;
    style->border_color = (de_vec4){.3f, .4f, .6f, 1};
    DeUiPopup *place = de_entity_add(ui->world, popup, ui->ids.popup);
    place->modal = modal;
    place->placement = DE_UI_POPUP_BOTTOM;
    return popup;
}
static de_entity list_row(de_ui *ui, de_entity popup, f32 width, de_entity owner, u32 kind,
                          u32 index, bool focusable) {
    de_ui_advanced *a = ui->advanced;
    de_entity row = de_ui__advanced_node(ui, popup, width, ROW_HEIGHT);
    if (!row.bits)
        return row;
    de_entity_add(ui->world, row, ui->widgets->button);
    if (focusable)
        de_entity_add(ui->world, row, ui->widgets->focusable);
    DeUiNode *rn = de_entity_get(ui->world, row, ui->ids.node);
    rn->style_class = de_name_from("ui_option");
    de_entity_add(ui->world, row, ui->ids.text);
    de_ui_form_part *part = de_entity_add(ui->world, row, a->form_part);
    *part = (de_ui_form_part){.owner = owner, .kind = kind, .index = index};
    return row;
}
static const de_ui_form_part *part_of(de_ui *ui, de_entity e, u32 kind) {
    const de_ui_form_part *p = de_entity_get_const(ui->world, e, ui->advanced->form_part);
    return p && p->kind == kind ? p : NULL;
}

/* ---------- Validation ---------- */

bool de_ui_form_field_set(de_ui *ui, de_entity e, de_ui_validation state, de_name message) {
    if (!ui || !ui->world || !ui->advanced || (u32)state > DE_UI_VALIDATION_ERROR ||
        !de_entity_has(ui->world, e, ui->ids.node))
        return false;
    de_ui_advanced *a = ui->advanced;
    DeUiFormField *f = de_entity_get(ui->world, e, a->form_field);
    if (!f)
        f = de_entity_add(ui->world, e, a->form_field);
    if (!f)
        return false;
    f->state = (u32)state;
    f->message = message;
    de_ui_field_state *fs = de_entity_get(ui->world, e, a->field_state);
    if (fs)
        fs->literal[0] = 0;
    return true;
}
bool de_ui_form_field_set_text(de_ui *ui, de_entity e, de_ui_validation state,
                               const char *message) {
    if (!de_ui_form_field_set(ui, e, state, (de_name){0}))
        return false;
    de_ui_advanced *a = ui->advanced;
    de_ui_field_state *fs = de_entity_get(ui->world, e, a->field_state);
    if (!fs)
        fs = de_entity_add(ui->world, e, a->field_state);
    if (!fs)
        return false;
    size_t n = message ? strnlen(message, sizeof fs->literal - 1) : 0;
    if (n)
        memcpy(fs->literal, message, n);
    fs->literal[n] = 0;
    return true;
}
de_ui_validation de_ui_form_field_get(const de_ui *ui, de_entity e) {
    if (!ui || !ui->world || !ui->advanced)
        return DE_UI_VALIDATION_NONE;
    const DeUiFormField *f = de_entity_get_const(ui->world, e, ui->advanced->form_field);
    return f && f->state <= DE_UI_VALIDATION_ERROR ? (de_ui_validation)f->state
                                                   : DE_UI_VALIDATION_NONE;
}
static void unmark(de_ui *ui, de_entity owner, de_entity marked) {
    de_ui_advanced *a = ui->advanced;
    const de_ui_field_mark *m = de_entity_get_const(ui->world, marked, a->field_mark);
    if (m && m->owner.bits == owner.bits)
        de_entity_remove(ui->world, marked, a->field_mark);
}
void de_ui__field_release(de_ui *ui, de_entity e) {
    de_ui_field_state *s = de_entity_get(ui->world, e, ui->advanced->field_state);
    if (!s)
        return;
    de_entity marked = s->marked;
    s->marked = (de_entity){0};
    despawn(ui, &s->message);
    if (de_entity_alive(ui->world, marked))
        unmark(ui, e, marked);
}
void de_ui__field_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    if (!de_entity_has(ui->world, e, a->field_state))
        de_entity_add(ui->world, e, a->field_state);
    DeUiFormField *f = de_entity_get(ui->world, e, a->form_field);
    if (f->state > DE_UI_VALIDATION_ERROR)
        f->state = DE_UI_VALIDATION_NONE;
    DeUiFormField field = *f;
    de_ui_field_state *s = de_entity_get(ui->world, e, a->field_state);
    if (!de_entity_alive(ui->world, s->message)) {
        de_entity message = de_ui__advanced_node(ui, e, 0, 0);
        if (!message.bits)
            return;
        DeUiNode *mn = de_entity_get(ui->world, message, ui->ids.node);
        mn->width = (de_ui_len){DE_UI_PERCENT, 100};
        mn->height = (de_ui_len){DE_UI_AUTO, 0};
        de_entity_add(ui->world, message, ui->ids.text);
        de_ui_form_part *part = de_entity_add(ui->world, message, a->form_part);
        *part = (de_ui_form_part){.owner = e, .kind = DE_UI__PART_MESSAGE};
        de_ui__advanced_tag(ui, message, DE_UI_WIDGET_TEXT);
        s = de_entity_get(ui->world, e, a->field_state);
        s->message = message;
    }
    de_entity message = s->message;
    /* Children added after the message go above it: keep the message last. */
    if (de_entity_children_next(ui->world, message).bits)
        (void)de_entity_set_parent_at(ui->world, message, e, UINT32_MAX);
    DeUiText *text = de_entity_get(ui->world, message, ui->ids.text);
    bool literal = s->literal[0] != 0;
    if (text && literal) {
        /* DENG-1350: a literal message replaces the loc id. */
        if (text->loc_id.hash || strcmp(text->text, s->literal)) {
            text->loc_id = (de_name){0};
            text->literal = (de_str){0};
            memcpy(text->text, s->literal, sizeof s->literal);
        }
    } else if (text && (text->loc_id.hash != field.message.hash ||
                        (!field.message.hash && text->text[0]))) {
        text->loc_id = field.message;
        text->literal = (de_str){0};
        text->text[0] = 0;
    }
    static const char *const classes[] = {"", "ui_field_valid", "ui_field_warning",
                                          "ui_field_error"};
    DeUiNode *mn = de_entity_get(ui->world, message, ui->ids.node);
    de_name cls = de_name_from(classes[field.state]);
    if (mn->style_class.hash != cls.hash)
        mn->style_class = cls;
    de_ui_display display = field.state != DE_UI_VALIDATION_NONE && (field.message.hash || literal)
                                ? DE_UI_FLEX
                                : DE_UI_NONE;
    if (mn->display != display)
        mn->display = display;
    de_entity target = de_entity_alive(ui->world, field.control) &&
                               de_entity_has(ui->world, field.control, ui->ids.node)
                           ? field.control
                           : e;
    s = de_entity_get(ui->world, e, a->field_state);
    if (s->marked.bits != target.bits) {
        de_entity old = s->marked;
        if (de_entity_alive(ui->world, old))
            unmark(ui, e, old);
        de_ui_field_mark *mark = de_entity_get(ui->world, target, a->field_mark);
        if (!mark)
            mark = de_entity_add(ui->world, target, a->field_mark);
        if (mark)
            mark->owner = e;
        s = de_entity_get(ui->world, e, a->field_state);
        s->marked = target;
    }
}
/* DENG-1351: "panel.ui_field_mark_valid|warning|error" border_color override the default. */
de_vec4 de_ui__field_mark_color(de_ui *ui, de_ui_validation state) {
    static const de_vec4 colors[] = {{0, 0, 0, 0},
                                     {.30f, .69f, .31f, 1},
                                     {.88f, .63f, .19f, 1},
                                     {.90f, .28f, .30f, 1}};
    static const char *const classes[] = {"", "ui_field_mark_valid", "ui_field_mark_warning",
                                          "ui_field_mark_error"};
    if ((u32)state >= 4u || state == DE_UI_VALIDATION_NONE)
        return colors[0];
    de_vec4 color = colors[state];
    (void)de_ui__style_class_colors_only(ui, DE_UI_WIDGET_PANEL, classes[state], NULL, &color,
                                         NULL);
    return color;
}
void de_ui__field_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    de_ui_advanced *a = ui->advanced;
    const de_ui_field_mark *mark = de_entity_get_const(ui->world, e, a->field_mark);
    if (!mark)
        return;
    de_ui_validation state = de_ui_form_field_get(ui, mark->owner);
    if (state == DE_UI_VALIDATION_NONE)
        return;
    de_vec4 color = de_ui__field_mark_color(ui, state);
    const DeUiStyle *style = de_entity_get_const(ui->world, e, ui->ids.style);
    f32 radius = style ? style->corner_radius * ui->scale : 0;
    de_ui__emit_rect(em, r, (de_vec4){0}, color, fmaxf(1, 2 * ui->scale), radius);
}

/* ---------- Context menu ---------- */

/* The innermost DeUiContextMenu at or above `e`. */
static de_entity menu_owner(de_ui *ui, de_entity e) {
    for (u32 depth = 0; e.bits && depth < ui->capacity; ++depth) {
        if (de_entity_has(ui->world, e, ui->advanced->context_menu))
            return e;
        e = de_entity_parent(ui->world, e);
    }
    return (de_entity){0};
}
void de_ui_context_menu_close(de_ui *ui, de_entity target) {
    if (!ui || !ui->world || !ui->advanced)
        return;
    de_ui_menu_state *s = de_entity_get(ui->world, target, ui->advanced->menu_state);
    if (!s)
        return;
    s->open = false;
    despawn(ui, &s->popup);
    s = de_entity_get(ui->world, target, ui->advanced->menu_state);
    despawn(ui, &s->anchor);
}
bool de_ui_context_menu_is_open(const de_ui *ui, de_entity target) {
    if (!ui || !ui->world || !ui->advanced)
        return false;
    const de_ui_menu_state *s = de_entity_get_const(ui->world, target, ui->advanced->menu_state);
    return s && s->open;
}
bool de_ui_context_menu_open(de_ui *ui, de_entity target, de_vec2 at) {
    if (!ui || !ui->world || !ui->advanced)
        return false;
    de_ui_advanced *a = ui->advanced;
    const DeUiContextMenu *source = de_entity_get_const(ui->world, target, a->context_menu);
    const DeUiNode *tn = de_entity_get_const(ui->world, target, ui->ids.node);
    if (!source || !tn || !source->item_count || !isfinite(at.x) || !isfinite(at.y))
        return false;
    DeUiContextMenu menu = *source;
    u32 count = menu.item_count > DE_UI_MENU_ITEM_MAX ? DE_UI_MENU_ITEM_MAX : menu.item_count;
    de_vec4 rect = tn->computed_rect;
    de_ui_context_menu_close(ui, target);
    if (!de_entity_has(ui->world, target, a->menu_state))
        de_entity_add(ui->world, target, a->menu_state);
    de_ui_popup_context context = de_ui__popup_context(ui, target);
    de_entity anchor = target, point = {0};
    if (at.x >= 0) {
        /* A 1 x 1 anchor at the point, as the tooltip does for the pointer. */
        point = de_ui__advanced_node(ui, target, 1, 1);
        if (!point.bits)
            return false;
        DeUiAnchor *place = de_entity_add(ui->world, point, ui->ids.anchor);
        place->offset_min =
            (de_vec2){(at.x - rect.x) / context.scale, (at.y - rect.y) / context.scale};
        place->offset_max = (de_vec2){place->offset_min.x + 1, place->offset_min.y + 1};
        anchor = point;
    }
    de_entity popup = list_popup(ui, context.parent, MENU_WIDTH, count, true);
    if (!popup.bits) {
        despawn(ui, &point);
        return false;
    }
    DeUiPopup *place = de_entity_get(ui->world, popup, ui->ids.popup);
    place->anchor = anchor;
    f32 bottom = context.bounds.y + context.bounds.w;
    f32 top = at.x >= 0 ? at.y : rect.y + rect.w;
    if (top + ROW_HEIGHT * context.scale * (f32)count > bottom && top > context.bounds.y)
        place->placement = DE_UI_POPUP_TOP;
    for (u32 i = 0; i < count; ++i) {
        de_entity row = list_row(ui, popup, MENU_WIDTH, target, DE_UI__PART_MENU, i, true);
        if (!row.bits)
            continue;
        DeUiText *label = de_entity_get(ui->world, row, ui->ids.text);
        label->loc_id = menu.items[i];
        DeUiButton *button = de_entity_get(ui->world, row, ui->widgets->button);
        button->disabled = (menu.disabled >> i) & 1u;
    }
    de_ui_menu_state *s = de_entity_get(ui->world, target, a->menu_state);
    s->popup = popup;
    s->anchor = point;
    s->open = true;
    s->pressing = false;
    return true;
}
void de_ui__menu_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    tag_panel(ui, e);
    if (!de_entity_has(ui->world, e, a->menu_state))
        de_entity_add(ui->world, e, a->menu_state);
    DeUiContextMenu *menu = de_entity_get(ui->world, e, a->context_menu);
    if (menu->item_count > DE_UI_MENU_ITEM_MAX)
        menu->item_count = DE_UI_MENU_ITEM_MAX;
    de_ui_menu_state *s = de_entity_get(ui->world, e, a->menu_state);
    bool pressed = press_edge(ui, &s->was_down);
    if (!s->open)
        return;
    const DeUiNode *popup = de_entity_get_const(ui->world, s->popup, ui->ids.node);
    if (!popup || popup->display == DE_UI_NONE || !menu->item_count) {
        de_ui_context_menu_close(ui, e);
        return;
    }
    if (pressed && !within(ui, ui->widgets->pointer.hovered, s->popup))
        de_ui_context_menu_close(ui, e);
}
static void focus_row(de_ui *ui, de_entity popup, bool last) {
    de_entity pick = {0};
    for (de_entity c = de_entity_children_first(ui->world, popup); c.bits;
         c = de_entity_children_next(ui->world, c))
        if (de_ui__widget_enabled(ui, c)) {
            pick = c;
            if (!last)
                break;
        }
    if (pick.bits)
        de_ui_set_focus(ui, pick);
}
void de_ui__menu_frame(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_input *input = ui->desc.input;
    de_ui_menu_state *s = de_entity_get(ui->world, e, a->menu_state);
    const DeUiContextMenu *menu = de_entity_get_const(ui->world, e, a->context_menu);
    const DeUiNode *node = de_entity_get_const(ui->world, e, ui->ids.node);
    if (!input || !s || !menu || !node || !de_ui__widget_enabled(ui, e))
        return;
    de_ui_pointer_state *p = &ui->widgets->pointer;
    de_entity focused = de_ui_focused(ui);
    if (s->open) {
        if (within(ui, focused, s->popup) && de_key_pressed(input, DE_KEY_HOME))
            focus_row(ui, s->popup, false);
        else if (within(ui, focused, s->popup) && de_key_pressed(input, DE_KEY_END))
            focus_row(ui, s->popup, true);
        return;
    }
    /* Right-click over the node. */
    if (!p->external && de_mouse_pressed(input, DE_MOUSE_RIGHT) &&
        menu_owner(ui, p->hovered).bits == e.bits) {
        de_ui_context_menu_open(ui, e, p->position);
        return;
    }
    /* Shift+F10, the Menu key or the Application key while the node or a child has focus. */
    bool shift = de_key_down(input, DE_KEY_LSHIFT) || de_key_down(input, DE_KEY_RSHIFT);
    if (focused.bits && menu_owner(ui, focused).bits == e.bits &&
        ((shift && de_key_pressed(input, DE_KEY_F10)) || de_key_pressed(input, DE_KEY_MENU) ||
         de_key_pressed(input, DE_KEY_APPLICATION))) {
        de_ui_context_menu_open(ui, e, (de_vec2){-1, -1});
        return;
    }
    /* A touch or pen held still. The mouse has right-click, so it does not long-press. */
    f32 hold = menu->hold == 0 ? HOLD_DEFAULT : menu->hold;
    bool touch = p->external && p->last.kind != DE_UI_POINTER_MOUSE;
    bool held = touch && p->down && p->captured.bits && hold > 0 &&
                menu_owner(ui, p->captured).bits == e.bits;
    if (!held) {
        s->pressing = false;
        return;
    }
    if (!s->pressing) {
        s->pressing = true;
        s->moved = false;
        s->press_at = p->position;
        s->press_time = a->time;
        return;
    }
    f32 slop = HOLD_SLOP * ui->scale, dx = p->position.x - s->press_at.x,
        dy = p->position.y - s->press_at.y;
    if (dx * dx + dy * dy > slop * slop)
        s->moved = true;
    if (!s->moved && a->time - s->press_time >= hold) {
        de_vec2 at = s->press_at;
        s->pressing = false;
        /* The press becomes the menu: its release must not click the node below. */
        de_ui__pointer_cancel(ui);
        de_ui_context_menu_open(ui, e, at);
    }
}
void de_ui__menu_event(de_ui *ui, const de_ui_event *event) {
    if (event->kind != DE_UI_EV_CLICK)
        return;
    const de_ui_form_part *part = part_of(ui, event->target, DE_UI__PART_MENU);
    if (!part)
        return;
    de_entity owner = part->owner;
    u32 index = part->index;
    const DeUiContextMenu *menu = de_entity_get_const(ui->world, owner, ui->advanced->context_menu);
    if (!menu || index >= menu->item_count || ((menu->disabled >> index) & 1u))
        return;
    de_name action = menu->items[index];
    de_ui_context_menu_close(ui, owner);
    de_ui__widget_event(ui, DE_UI_EV_MENU_SELECT, owner, action, (f32)index);
}

/* ---------- Modal sheet ---------- */

static void sheet_show(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    de_ui_sheet_state *s = de_entity_get(ui->world, e, a->sheet_state);
    s->width = n->width;
    s->height = n->height;
    s->display = n->display == DE_UI_NONE ? DE_UI_FLEX : n->display;
    s->shown = true;
    n->width = n->height = (de_ui_len){DE_UI_PERCENT, 100};
    n->display = (de_ui_display)s->display;
    DeUiPopup *popup = de_entity_get(ui->world, e, ui->ids.popup);
    if (!popup)
        popup = de_entity_add(ui->world, e, ui->ids.popup);
    if (popup)
        *popup = (DeUiPopup){.placement = DE_UI_POPUP_OVERLAY, .modal = true};
}
void de_ui__sheet_hide(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_ui_sheet_state *s = de_entity_get(ui->world, e, a->sheet_state);
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    if (!s || !n || !s->shown)
        return;
    s->shown = false;
    n->width = s->width;
    n->height = s->height;
    n->display = DE_UI_NONE;
    if (de_entity_has(ui->world, e, ui->ids.popup))
        de_entity_remove(ui->world, e, ui->ids.popup);
}
static void sheet_dismiss(de_ui *ui, de_entity e) {
    DeUiModalSheet *m = de_entity_get(ui->world, e, ui->advanced->sheet);
    m->open = false;
    de_ui__sheet_hide(ui, e);
    de_ui__widget_event(ui, DE_UI_EV_DISMISS, e, (de_name){0}, 0);
}
bool de_ui_modal_sheet_set_open(de_ui *ui, de_entity sheet, bool open) {
    if (!ui || !ui->world || !ui->advanced)
        return false;
    DeUiModalSheet *m = de_entity_get(ui->world, sheet, ui->advanced->sheet);
    if (!m)
        return false;
    m->open = open;
    return true;
}
void de_ui__sheet_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    tag_panel(ui, e);
    if (!de_entity_has(ui->world, e, a->sheet_state))
        de_entity_add(ui->world, e, a->sheet_state);
    const DeUiModalSheet *m = de_entity_get_const(ui->world, e, a->sheet);
    const de_ui_sheet_state *s = de_entity_get_const(ui->world, e, a->sheet_state);
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    if (m->open && !s->shown) {
        sheet_show(ui, e);
    } else if (m->open && n->display == DE_UI_NONE) {
        /* Escape through the focus system hid the top popup: this sheet. */
        if (m->dismissible)
            sheet_dismiss(ui, e);
        else
            n->display = (de_ui_display)s->display;
    } else if (!m->open && s->shown) {
        de_ui__sheet_hide(ui, e);
    } else if (!m->open && n->display != DE_UI_NONE) {
        n->display = DE_UI_NONE;
    }
}
void de_ui__sheet_event(de_ui *ui, const de_ui_event *event) {
    if (event->kind != DE_UI_EV_CLICK)
        return;
    de_ui_advanced *a = ui->advanced;
    de_entity e = event->target;
    const DeUiModalSheet *m = de_entity_get_const(ui->world, e, a->sheet);
    const de_ui_sheet_state *s = de_entity_get_const(ui->world, e, a->sheet_state);
    if (!m || !s || !m->open || !s->shown || !m->dismissible)
        return;
    /* Untagged child panels pass the hit to the sheet: only a tap on the scrim dismisses. */
    de_vec2 at = ui->widgets->pointer.position;
    for (de_entity c = de_entity_children_first(ui->world, e); c.bits;
         c = de_entity_children_next(ui->world, c)) {
        const DeUiNode *cn = de_entity_get_const(ui->world, c, ui->ids.node);
        if (cn && cn->display != DE_UI_NONE && rect_has(cn->computed_rect, at))
            return;
    }
    sheet_dismiss(ui, e);
}
void de_ui__sheet_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    de_ui_advanced *a = ui->advanced;
    const de_ui_sheet_state *s = de_entity_get_const(ui->world, e, a->sheet_state);
    const DeUiModalSheet *m = de_entity_get_const(ui->world, e, a->sheet);
    if (!s || !m || !s->shown)
        return;
    de_vec4 scrim = m->scrim;
    if (scrim.x == 0 && scrim.y == 0 && scrim.z == 0 && scrim.w == 0)
        scrim = (de_vec4){0, 0, 0, .5f};
    de_ui__emit_rect(em, r, scrim, (de_vec4){0}, 0, 0);
}

/* ---------- Autocomplete ---------- */

void de_ui__complete_close(de_ui *ui, de_entity e) {
    de_ui_complete_state *s = de_entity_get(ui->world, e, ui->advanced->complete_state);
    if (!s)
        return;
    s->count = s->shown = 0;
    s->highlight = UINT32_MAX;
    despawn(ui, &s->popup);
}
bool de_ui__complete_contains(de_ui *ui, de_entity e, de_entity hit) {
    const de_ui_complete_state *s = de_entity_get_const(ui->world, e, ui->advanced->complete_state);
    return s && s->popup.bits && hit.bits && within(ui, hit, s->popup);
}
static void complete_classes(de_ui *ui, de_entity popup, u32 highlight) {
    de_name plain = de_name_from("ui_option"), lit = de_name_from("ui_option_selected");
    u32 i = 0;
    for (de_entity c = de_entity_children_first(ui->world, popup); c.bits;
         c = de_entity_children_next(ui->world, c), ++i) {
        DeUiNode *n = de_entity_get(ui->world, c, ui->ids.node);
        if (n)
            n->style_class = i == highlight ? lit : plain;
    }
}
static u32 utf8_cut(const char *s, u32 len, u32 max) {
    if (len <= max)
        return len;
    while (max && ((u8)s[max] & 0xC0) == 0x80)
        --max;
    return max;
}
static void complete_build(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_ui_complete_state *s = de_entity_get(ui->world, e, a->complete_state);
    despawn(ui, &s->popup);
    const DeUiAutocomplete *ac = de_entity_get_const(ui->world, e, a->autocomplete);
    u32 shown = s->count;
    if (ac && ac->max_visible && ac->max_visible < shown)
        shown = ac->max_visible;
    s->shown = shown;
    if (!shown)
        return;
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    de_vec4 rect = n ? n->computed_rect : (de_vec4){0};
    de_ui_popup_context context = de_ui__popup_context(ui, e);
    f32 width = rect.z > 0 ? rect.z / context.scale : 160;
    de_entity popup = list_popup(ui, context.parent, width, shown, false);
    if (!popup.bits)
        return;
    DeUiPopup *place = de_entity_get(ui->world, popup, ui->ids.popup);
    place->anchor = e;
    if (rect.y + rect.w + ROW_HEIGHT * context.scale * (f32)shown >
            context.bounds.y + context.bounds.w &&
        rect.y > context.bounds.y)
        place->placement = DE_UI_POPUP_TOP;
    for (u32 i = 0; i < shown; ++i) {
        de_entity row = list_row(ui, popup, width, e, DE_UI__PART_COMPLETE, i, false);
        if (!row.bits)
            continue;
        DeUiText *label = de_entity_get(ui->world, row, ui->ids.text);
        s = de_entity_get(ui->world, e, a->complete_state);
        memcpy(label->text, s->items[i], DE_UI_COMPLETE_TEXT);
    }
    s = de_entity_get(ui->world, e, a->complete_state);
    s->popup = popup;
}
bool de_ui_autocomplete_set(de_ui *ui, de_entity input, const de_str *items, u32 count, u32 start,
                            u32 end) {
    if (!ui || !ui->world || !ui->advanced || (count && !items))
        return false;
    de_ui_advanced *a = ui->advanced;
    const DeUiTextInput *in = de_entity_get_const(ui->world, input, a->input);
    if (!in || !de_entity_has(ui->world, input, a->autocomplete))
        return false;
    u32 length = in->length;
    if (!de_entity_has(ui->world, input, a->complete_state))
        de_entity_add(ui->world, input, a->complete_state);
    de_ui_complete_state *s = de_entity_get(ui->world, input, a->complete_state);
    if (!s)
        return false;
    count = count > DE_UI_COMPLETE_MAX ? DE_UI_COMPLETE_MAX : count;
    u32 kept = 0;
    for (u32 i = 0; i < count; ++i) {
        if (!items[i].ptr || !items[i].len || memchr(items[i].ptr, 0, items[i].len))
            continue;
        u32 len = items[i].len > 0xffffu ? 0xffffu : (u32)items[i].len;
        len = utf8_cut(items[i].ptr, len, DE_UI_COMPLETE_TEXT - 1);
        memcpy(s->items[kept], items[i].ptr, len);
        s->items[kept][len] = 0;
        ++kept;
    }
    s->count = kept;
    s->end = end > length ? length : end;
    s->start = start > s->end ? s->end : start;
    s->highlight = UINT32_MAX;
    if (!kept) {
        de_ui__complete_close(ui, input);
        return true;
    }
    complete_build(ui, input);
    return true;
}
u32 de_ui_autocomplete_highlight(const de_ui *ui, de_entity input) {
    if (!ui || !ui->world || !ui->advanced)
        return UINT32_MAX;
    const de_ui_complete_state *s =
        de_entity_get_const(ui->world, input, ui->advanced->complete_state);
    return s && s->popup.bits && s->highlight < s->shown ? s->highlight : UINT32_MAX;
}
static void complete_accept(de_ui *ui, de_entity e, u32 index) {
    de_ui_complete_state *s = de_entity_get(ui->world, e, ui->advanced->complete_state);
    if (!s || index >= s->shown)
        return;
    char text[DE_UI_COMPLETE_TEXT];
    memcpy(text, s->items[index], sizeof text);
    u32 start = s->start, end = s->end;
    de_ui__complete_close(ui, e);
    if (!de_ui_text_input_apply(
            ui, e, &(de_ui_text_edit){.kind = DE_UI_TEXT_SELECT, .caret = end, .anchor = start}))
        return;
    de_ui__widget_event(ui, DE_UI_EV_COMPLETE, e, (de_name){0}, (f32)index);
    /* REPLACE sends DE_UI_EV_CHANGED after the COMPLETE above. */
    (void)de_ui_text_input_apply(
        ui, e, &(de_ui_text_edit){.kind = DE_UI_TEXT_REPLACE, .text = de_str_from_cstr(text)});
}
bool de_ui__complete_keys(de_ui *ui, de_entity e, de_input *input) {
    de_ui_complete_state *s = de_entity_get(ui->world, e, ui->advanced->complete_state);
    if (!s || !s->popup.bits || !s->shown || !de_entity_alive(ui->world, s->popup))
        return false;
    u32 n = s->shown, h = s->highlight < n ? s->highlight : UINT32_MAX;
    if (de_key_pressed(input, DE_KEY_DOWN) || de_key_pressed(input, DE_KEY_UP)) {
        bool down = de_key_pressed(input, DE_KEY_DOWN);
        if (h == UINT32_MAX)
            h = down ? 0 : n - 1;
        else
            h = down ? (h + 1) % n : (h + n - 1) % n;
        s->highlight = h;
        complete_classes(ui, s->popup, h);
        return true;
    }
    if (de_key_pressed(input, DE_KEY_RETURN) && h != UINT32_MAX) {
        complete_accept(ui, e, h);
        return true;
    }
    if (de_key_pressed(input, DE_KEY_ESCAPE)) {
        de_ui__complete_close(ui, e);
        return true;
    }
    return false;
}
void de_ui__complete_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_ui_complete_state *s = de_entity_get(ui->world, e, a->complete_state);
    if (!s)
        return;
    bool pressed = press_edge(ui, &s->was_down);
    if (!s->popup.bits)
        return;
    if (!de_entity_alive(ui->world, s->popup) || a->active_input.bits != e.bits) {
        de_ui__complete_close(ui, e);
        return;
    }
    de_entity hit = ui->widgets->pointer.hovered;
    if (pressed && hit.bits != e.bits && !within(ui, hit, s->popup))
        de_ui__complete_close(ui, e);
}
void de_ui__complete_event(de_ui *ui, const de_ui_event *event) {
    if (event->kind != DE_UI_EV_CLICK)
        return;
    const de_ui_form_part *part = part_of(ui, event->target, DE_UI__PART_COMPLETE);
    if (part)
        complete_accept(ui, part->owner, part->index);
}
