/* DeUiColorPicker (DENG-931): HSV area, hue strip, hex/alpha fields, swatches and an
 * eyedropper request the host answers. PFL-R86.AC3 (exact hex/HSV round trips, see color.c) and
 * PFL-R85 (mouse, touch and pen drag through the shared pointer route). */
#include "advanced_internal.h"
#include <math.h>
#include <stdio.h>
enum {
    PART_AREA,
    PART_HUE,
    PART_PREVIEW,
    PART_HEX,
    PART_ALPHA,
    PART_DROPPER,
    PART_SWATCH,
    PART_ROW,
    PART_SWATCH_ROW
};
#define AREA_HEIGHT 120.f
#define HUE_HEIGHT 16.f
#define ROW_HEIGHT 32.f
#define SWATCH_SIZE 24.f
#define ALPHA_WIDTH 56.f
#define GAP 4.f
static de_ui_hsv normalize(de_ui_hsv c) {
    double h = isfinite(c.h) ? fmod((double)c.h, 360.0) : 0;
    if (h < 0)
        h += 360;
    f32 hf = (f32)h;
    if (hf >= 360.f)
        hf = 0;
    c.h = hf;
    c.s = c.s > 0 ? (c.s < 1 ? c.s : 1) : 0;
    c.v = c.v > 0 ? (c.v < 1 ? c.v : 1) : 0;
    return c;
}
/* HSV for `rgba` that keeps the current hue (grey) and saturation (black), which the colour
 * itself does not carry; every kept value still maps back to exactly `rgba`. */
static de_ui_hsv derive(u32 rgba, de_ui_hsv current) {
    de_ui_hsv c = de_ui_rgba_to_hsv(rgba);
    if (c.v == 0) {
        c.h = current.h;
        c.s = current.s;
    } else if (c.s == 0)
        c.h = current.h;
    return c;
}
static de_ui_color_state *state_of(de_ui *ui, de_entity e) {
    return de_entity_get(ui->world, e, ui->advanced->color_state);
}
static void set_text(de_ui *ui, de_entity field, const char *text) {
    if (!de_entity_alive(ui->world, field))
        return;
    de_str now = de_ui_text_input_get(ui, field);
    size_t n = strlen(text);
    if (now.len == n && (!n || !memcmp(now.ptr, text, n)))
        return;
    (void)de_ui_text_input_set(ui, field, (de_str){text, n});
}
static void refresh_fields(de_ui *ui, de_entity e, de_entity skip) {
    const de_ui_color_state *s = state_of(ui, e);
    if (!s)
        return;
    de_entity hex = s->hex, alpha = s->alpha;
    u32 rgba = s->rgba;
    char text[DE_UI_HEX_MAX];
    if (hex.bits != skip.bits) {
        de_ui_color_to_hex(rgba, false, text);
        set_text(ui, hex, text);
    }
    if (alpha.bits != skip.bits) {
        snprintf(text, sizeof text, "%u", (unsigned)(rgba & 0xFF));
        set_text(ui, alpha, text);
    }
}
/* Store hsv and rgba on the picker and its state; send CHANGED for a user edit. */
static void store(de_ui *ui, de_entity e, de_ui_hsv hsv, u32 rgba, bool user, de_entity skip) {
    DeUiColorPicker *p = de_entity_get(ui->world, e, ui->advanced->color_picker);
    de_ui_color_state *s = state_of(ui, e);
    if (!p || !s)
        return;
    bool changed = p->rgba != rgba;
    p->rgba = s->rgba = rgba;
    p->hue = s->hue = hsv.h;
    p->saturation = s->saturation = hsv.s;
    p->value = s->value = hsv.v;
    refresh_fields(ui, e, skip);
    if (changed && user)
        de_ui__widget_event(ui, DE_UI_EV_CHANGED, e, (de_name){0}, (f32)(rgba >> 8));
}
static void apply_hsv(de_ui *ui, de_entity e, de_ui_hsv hsv, bool user) {
    const DeUiColorPicker *p = de_entity_get_const(ui->world, e, ui->advanced->color_picker);
    if (!p)
        return;
    hsv = normalize(hsv);
    store(ui, e, hsv, de_ui_hsv_to_rgba(hsv, (u8)(p->rgba & 0xFF)), user, (de_entity){0});
}
static void apply_rgba(de_ui *ui, de_entity e, u32 rgba, bool user, de_entity skip) {
    const de_ui_color_state *s = state_of(ui, e);
    if (!s)
        return;
    store(ui, e, derive(rgba, (de_ui_hsv){s->hue, s->saturation, s->value}), rgba, user, skip);
}
static de_entity part_node(de_ui *ui, de_entity parent, f32 w, f32 h, de_entity owner, u32 kind,
                           u32 index) {
    de_entity e = de_ui__advanced_node(ui, parent, w, h);
    if (!e.bits)
        return e;
    de_ui_color_part *part = de_entity_add(ui->world, e, ui->advanced->color_part);
    if (part)
        *part = (de_ui_color_part){.owner = owner, .kind = kind, .index = index};
    return e;
}
static void full_width(de_ui *ui, de_entity e) {
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    if (n)
        n->width = (de_ui_len){DE_UI_PERCENT, 100};
}
static void set_class(de_ui *ui, de_entity e, const char *name) {
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    if (n)
        n->style_class = de_name_from(name);
}
static de_entity field(de_ui *ui, de_entity row, f32 w, de_entity owner, u32 kind) {
    de_entity e = part_node(ui, row, w, ROW_HEIGHT, owner, kind, 0);
    if (!e.bits)
        return e;
    DeUiText font = {0};
    const DeUiText *src = de_entity_get_const(ui->world, owner, ui->ids.text);
    if (src)
        font.style = src->style;
    DeUiText *text = de_entity_add(ui->world, e, ui->ids.text);
    if (text)
        *text = font;
    de_entity_add(ui->world, e, ui->advanced->input);
    de_entity_add(ui->world, e, ui->widgets->focusable);
    set_class(ui, e, kind == PART_HEX ? "ui_color_hex" : "ui_color_alpha");
    return e;
}
static void build(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    DeUiNode *root = de_entity_get(ui->world, e, ui->ids.node);
    if (root) {
        root->direction = DE_UI_COLUMN;
        root->gap = GAP;
    }
    de_ui_color_state built = {0};
    built.area = part_node(ui, e, 0, AREA_HEIGHT, e, PART_AREA, 0);
    full_width(ui, built.area);
    de_ui__advanced_tag(ui, built.area, DE_UI_WIDGET_COLOR_PICKER);
    de_entity_add(ui->world, built.area, ui->widgets->focusable);
    set_class(ui, built.area, "ui_color_area");
    built.hue_strip = part_node(ui, e, 0, HUE_HEIGHT, e, PART_HUE, 0);
    full_width(ui, built.hue_strip);
    de_ui__advanced_tag(ui, built.hue_strip, DE_UI_WIDGET_COLOR_PICKER);
    de_entity_add(ui->world, built.hue_strip, ui->widgets->focusable);
    set_class(ui, built.hue_strip, "ui_color_hue");
    built.row = part_node(ui, e, 0, ROW_HEIGHT, e, PART_ROW, 0);
    full_width(ui, built.row);
    DeUiNode *row = de_entity_get(ui->world, built.row, ui->ids.node);
    if (row) {
        row->direction = DE_UI_ROW;
        row->gap = GAP;
    }
    built.preview = part_node(ui, built.row, ROW_HEIGHT, ROW_HEIGHT, e, PART_PREVIEW, 0);
    set_class(ui, built.preview, "ui_color_preview");
    built.hex = field(ui, built.row, 0, e, PART_HEX);
    DeUiNode *hex = de_entity_get(ui->world, built.hex, ui->ids.node);
    if (hex)
        hex->grow = 1;
    built.alpha = field(ui, built.row, ALPHA_WIDTH, e, PART_ALPHA);
    built.dropper = part_node(ui, built.row, ROW_HEIGHT, ROW_HEIGHT, e, PART_DROPPER, 0);
    de_entity_add(ui->world, built.dropper, ui->widgets->button);
    de_entity_add(ui->world, built.dropper, ui->widgets->focusable);
    set_class(ui, built.dropper, "ui_color_dropper");
    built.swatches = part_node(ui, e, 0, SWATCH_SIZE, e, PART_SWATCH_ROW, 0);
    full_width(ui, built.swatches);
    DeUiNode *sw = de_entity_get(ui->world, built.swatches, ui->ids.node);
    if (sw) {
        sw->direction = DE_UI_ROW;
        sw->gap = GAP;
    }
    built.swatch_count = 0;
    de_ui_color_state *s = de_entity_get(ui->world, e, a->color_state);
    if (s) {
        built.rgba = s->rgba;
        built.hue = s->hue;
        built.saturation = s->saturation;
        built.value = s->value;
        built.hue_set = s->hue_set;
        built.sampling = s->sampling;
        *s = built;
    }
}
static void sync_swatches(de_ui *ui, de_entity e, const DeUiColorPicker *p) {
    de_ui_color_state *s = state_of(ui, e);
    u32 count = p->swatch_count < DE_UI_COLOR_SWATCH_MAX ? p->swatch_count : DE_UI_COLOR_SWATCH_MAX;
    if (!s || s->swatch_count == count)
        return;
    de_entity row = s->swatches;
    for (de_entity c = de_entity_children_first(ui->world, row); c.bits;) {
        de_entity next = de_entity_children_next(ui->world, c);
        de_entity_despawn_recursive(ui->world, c);
        c = next;
    }
    for (u32 i = 0; i < count; ++i) {
        de_entity b = part_node(ui, row, SWATCH_SIZE, SWATCH_SIZE, e, PART_SWATCH, i);
        de_entity_add(ui->world, b, ui->widgets->button);
        de_entity_add(ui->world, b, ui->widgets->focusable);
        set_class(ui, b, "ui_color_swatch");
        DeUiNode *n = de_entity_get(ui->world, b, ui->ids.node);
        if (n)
            n->shrink = 1;
    }
    s = state_of(ui, e);
    s->swatch_count = count;
}
static void show(de_ui *ui, de_entity e, bool visible) {
    DeUiNode *n = de_entity_get(ui->world, e, ui->ids.node);
    de_ui_display d = visible ? DE_UI_FLEX : DE_UI_NONE;
    if (n && n->display != d)
        n->display = d;
}
void de_ui__color_prepare(de_ui *ui, de_entity e) {
    de_ui_advanced *a = ui->advanced;
    de_ui__advanced_tag(ui, e, DE_UI_WIDGET_COLOR_PICKER);
    if (!de_entity_has(ui->world, e, a->color_state))
        de_entity_add(ui->world, e, a->color_state);
    de_ui_color_state *s = state_of(ui, e);
    if (!s)
        return;
    bool fresh = !de_entity_alive(ui->world, s->area);
    if (fresh)
        build(ui, e);
    const DeUiColorPicker *p = de_entity_get_const(ui->world, e, a->color_picker);
    sync_swatches(ui, e, p);
    s = state_of(ui, e);
    p = de_entity_get_const(ui->world, e, a->color_picker);
    show(ui, s->alpha, p->alpha);
    show(ui, s->dropper, p->eyedropper);
    show(ui, s->swatches, s->swatch_count > 0);
    if (!p->eyedropper)
        s->sampling = false;
    if (!s->hue_set) {
        /* First sight: authored hue/saturation/value seed what a grey or black keeps. */
        de_ui_hsv seed = normalize((de_ui_hsv){p->hue, p->saturation, p->value});
        s->hue_set = true;
        s->hue = seed.h;
        s->saturation = seed.s;
        s->value = seed.v;
    }
    if (p->rgba != s->rgba || fresh)
        apply_rgba(ui, e, p->rgba, false, (de_entity){0});
    else if (p->hue != s->hue || p->saturation != s->saturation || p->value != s->value)
        apply_hsv(ui, e, (de_ui_hsv){p->hue, p->saturation, p->value}, false);
}
static const de_ui_color_part *part_of(de_ui *ui, de_entity e) {
    return ui->advanced && ui->advanced->color_part.id
               ? de_entity_get_const(ui->world, e, ui->advanced->color_part)
               : NULL;
}
static bool picker_alive(de_ui *ui, de_entity owner) {
    return de_entity_alive(ui->world, owner) &&
           de_entity_has(ui->world, owner, ui->advanced->color_picker) &&
           de_entity_has(ui->world, owner, ui->advanced->color_state);
}
static f32 ratio(f32 at, f32 origin, f32 extent) {
    f32 t = extent > 0 ? (at - origin) / extent : 0;
    return isfinite(t) ? (t > 0 ? (t < 1 ? t : 1) : 0) : 0;
}
bool de_ui__color_drag(de_ui *ui, de_entity e, de_vec2 at, de_ui_drag_phase phase) {
    const de_ui_color_part *part = part_of(ui, e);
    if (!part || (part->kind != PART_AREA && part->kind != PART_HUE))
        return false;
    u32 kind = part->kind;
    de_entity owner = part->owner;
    if (!picker_alive(ui, owner))
        return true;
    de_ui_color_state *s = state_of(ui, owner);
    if (phase == DE_UI__DRAG_CANCEL) {
        if (s->dragging) {
            s->dragging = false;
            de_ui_hsv start = s->drag_hsv;
            store(ui, owner, start, s->drag_rgba, true, (de_entity){0});
        }
        return true;
    }
    if (!de_ui__widget_enabled(ui, e))
        return true;
    if (phase == DE_UI__DRAG_BEGIN) {
        s->dragging = true;
        s->drag_rgba = s->rgba;
        s->drag_hsv = (de_ui_hsv){s->hue, s->saturation, s->value};
    }
    if (!s->dragging)
        return true;
    const DeUiNode *n = de_entity_get_const(ui->world, e, ui->ids.node);
    if (!n)
        return true;
    de_vec4 r = n->computed_rect;
    de_ui_hsv c = {s->hue, s->saturation, s->value};
    if (kind == PART_AREA) {
        c.s = ratio(at.x, r.x, r.z);
        c.v = 1 - ratio(at.y, r.y, r.w);
    } else
        c.h = fminf(ratio(at.x, r.x, r.z) * 360.f, 359.99f);
    apply_hsv(ui, owner, c, true);
    s = state_of(ui, owner);
    if (phase == DE_UI__DRAG_END)
        s->dragging = false;
    return true;
}
static void step(de_ui *ui, de_entity e, f32 sign) {
    const de_ui_color_part *part = part_of(ui, e);
    if (!part || !de_ui__widget_enabled(ui, e) || !picker_alive(ui, part->owner))
        return;
    de_entity owner = part->owner;
    const de_ui_color_state *s = state_of(ui, owner);
    de_ui_hsv c = {s->hue, s->saturation, s->value};
    if (part->kind == PART_HUE)
        c.h += sign;
    else if (part->kind == PART_AREA)
        c.v += sign * .01f;
    else
        return;
    apply_hsv(ui, owner, c, true);
}
void de_ui__color_increment(de_ui *ui, de_entity e) {
    step(ui, e, 1);
}
void de_ui__color_decrement(de_ui *ui, de_entity e) {
    step(ui, e, -1);
}
static u32 hex_digits(de_str t) {
    u32 n = 0;
    for (size_t i = 0; i < t.len; ++i)
        if ((t.ptr[i] >= '0' && t.ptr[i] <= '9') || (t.ptr[i] >= 'a' && t.ptr[i] <= 'f') ||
            (t.ptr[i] >= 'A' && t.ptr[i] <= 'F'))
            ++n;
    return n;
}
static void field_changed(de_ui *ui, de_entity field_e, const de_ui_color_part *part) {
    de_entity owner = part->owner;
    const de_ui_color_state *s = state_of(ui, owner);
    de_str text = de_ui_text_input_get(ui, field_e);
    if (part->kind == PART_HEX) {
        u32 rgba = 0;
        if (de_ui_color_from_hex(text, &rgba) != DE_OK) {
            de_error_clear();
            return;
        }
        u32 digits = hex_digits(text);
        if (digits == 3 || digits == 6)
            rgba = (rgba & 0xFFFFFF00u) | (s->rgba & 0xFF);
        apply_rgba(ui, owner, rgba, true, field_e);
    } else {
        i64 v = -1;
        if (!text.len || de_str_to_i64(text, &v) != DE_OK || v < 0 || v > 255) {
            de_error_clear();
            return;
        }
        apply_rgba(ui, owner, (s->rgba & 0xFFFFFF00u) | (u32)v, true, field_e);
    }
}
void de_ui__color_event(de_ui *ui, const de_ui_event *event) {
    const de_ui_color_part *found = part_of(ui, event->target);
    if (!found || !picker_alive(ui, found->owner))
        return;
    de_ui_color_part part = *found;
    de_entity owner = part.owner;
    switch (part.kind) {
    case PART_HEX:
    case PART_ALPHA:
        if (event->kind == DE_UI_EV_CHANGED)
            field_changed(ui, event->target, &part);
        else if (event->kind == DE_UI_EV_SUBMIT || event->kind == DE_UI_EV_BLUR)
            refresh_fields(ui, owner, (de_entity){0});
        break;
    case PART_SWATCH:
        if (event->kind == DE_UI_EV_CLICK) {
            const DeUiColorPicker *p =
                de_entity_get_const(ui->world, owner, ui->advanced->color_picker);
            if (part.index < p->swatch_count && part.index < DE_UI_COLOR_SWATCH_MAX)
                apply_rgba(ui, owner, p->swatches[part.index], true, (de_entity){0});
        }
        break;
    case PART_DROPPER:
        if (event->kind == DE_UI_EV_CLICK) {
            const DeUiColorPicker *p =
                de_entity_get_const(ui->world, owner, ui->advanced->color_picker);
            if (p->eyedropper) {
                state_of(ui, owner)->sampling = true;
                de_ui__widget_event(ui, DE_UI_EV_EYEDROPPER, owner, (de_name){0}, 0);
            }
        }
        break;
    default:
        break;
    }
}
de_result de_ui_color_picker_sample(de_ui *ui, de_entity picker, const u32 *rgba) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->color_picker.id ||
        !picker_alive(ui, picker))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "not a live colour picker");
    de_ui_color_state *s = state_of(ui, picker);
    if (!s->sampling)
        return DE_FAIL(DE_ERR_BUSY, "colour picker has no eyedropper request");
    s->sampling = false;
    if (rgba)
        apply_rgba(ui, picker, (*rgba & 0xFFFFFF00u) | (s->rgba & 0xFF), true, (de_entity){0});
    return DE_OK;
}
bool de_ui_color_picker_sampling(const de_ui *ui, de_entity picker) {
    if (!ui || !ui->world || !ui->advanced || !ui->advanced->color_state.id)
        return false;
    const de_ui_color_state *s =
        de_entity_get_const(ui->world, picker, ui->advanced->color_state);
    return s && s->sampling;
}
/* ---------- Drawing (DENG-960: GPU gradient quads) ----------
 * HSV is defined on sRGB-encoded channels, and the gradient quad interpolates in that space, so
 * both fills are exact per pixel: the area is rgb = v * lerp(white, hue, s), one quad with white
 * top left, the pure hue top right and black bottom corners; the hue strip is piecewise linear
 * between the six primaries, one quad per sector. */
static de_vec4 hue_color(f32 hue) {
    f32 h = isfinite(hue) ? fmodf(hue, 360.f) : 0;
    if (h < 0)
        h += 360;
    f32 x = h / 60.f;
    de_vec4 c = {fminf(fmaxf(fabsf(x - 3) - 1, 0), 1), fminf(fmaxf(2 - fabsf(x - 2), 0), 1),
                 fminf(fmaxf(2 - fabsf(x - 4), 0), 1), 1};
    return c;
}
static void hue_strip(de_ui_draw_emitter *em, de_vec4 r) {
    static const de_vec4 primaries[7] = {{1, 0, 0, 1}, {1, 1, 0, 1}, {0, 1, 0, 1}, {0, 1, 1, 1},
                                         {0, 0, 1, 1}, {1, 0, 1, 1}, {1, 0, 0, 1}};
    f32 w = r.z / 6;
    for (u32 i = 0; i < 6; ++i) {
        de_vec4 a = primaries[i], b = primaries[i + 1];
        /* Every sector but the last runs one pixel under its neighbour, with its colour carried
         * on linearly (the shader clamps it), so the neighbour's anti-aliased edge blends over
         * matching colour and no background shows at the seams. */
        f32 extra = i < 5 ? 1.f : 0.f, k = (w + extra) / w;
        de_vec4 end = {a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k, 1};
        const de_vec4 corners[4] = {a, end, a, end};
        de_ui__emit_gradient(em, (de_vec4){r.x + i * w, r.y, w + extra, r.w}, corners, 0);
    }
}
static de_vec4 linear(u32 rgba) {
    return de_ui_color_linear(rgba);
}
static void marker(de_ui *ui, de_ui_draw_emitter *em, de_vec4 r) {
    f32 b = 1.5f * ui->scale;
    de_ui__emit_rect(em, r, (de_vec4){0}, (de_vec4){1, 1, 1, 1}, b, fminf(r.z, r.w) * .5f);
    de_vec4 inner = {r.x - b, r.y - b, r.z + 2 * b, r.w + 2 * b};
    de_ui__emit_rect(em, inner, (de_vec4){0}, (de_vec4){0, 0, 0, .6f}, b * .5f,
                     fminf(inner.z, inner.w) * .5f);
}
void de_ui__color_draw(de_ui *ui, de_entity e, de_vec4 r, de_ui_draw_emitter *em) {
    const de_ui_color_part *part = part_of(ui, e);
    if (!part || !picker_alive(ui, part->owner) || r.z <= 0 || r.w <= 0)
        return;
    const de_ui_color_state *s =
        de_entity_get_const(ui->world, part->owner, ui->advanced->color_state);
    const DeUiColorPicker *p =
        de_entity_get_const(ui->world, part->owner, ui->advanced->color_picker);
    f32 knob = 10 * ui->scale;
    switch (part->kind) {
    case PART_AREA: {
        const de_vec4 white = {1, 1, 1, 1}, black = {0, 0, 0, 1};
        const de_vec4 corners[4] = {white, hue_color(s->hue), black, black};
        de_ui__emit_gradient(em, r, corners, 0);
        marker(ui, em,
               (de_vec4){r.x + s->saturation * r.z - knob * .5f,
                         r.y + (1 - s->value) * r.w - knob * .5f, knob, knob});
        break;
    }
    case PART_HUE: {
        hue_strip(em, r);
        f32 bar = 4 * ui->scale;
        de_ui__emit_rect(em, (de_vec4){r.x + s->hue / 360.f * r.z - bar * .5f, r.y, bar, r.w},
                         (de_vec4){0}, (de_vec4){1, 1, 1, 1}, 1.5f * ui->scale, bar * .5f);
        break;
    }
    case PART_PREVIEW:
        de_ui__emit_rect(em, r, linear(s->rgba), (de_vec4){0}, 0, 4 * ui->scale);
        break;
    case PART_SWATCH:
        if (part->index < p->swatch_count && part->index < DE_UI_COLOR_SWATCH_MAX) {
            u32 c = p->swatches[part->index];
            bool selected = c == s->rgba;
            de_ui__emit_rect(em, r, linear(c),
                             selected ? (de_vec4){1, 1, 1, 1} : (de_vec4){0, 0, 0, .25f},
                             (selected ? 2.f : 1.f) * ui->scale, 3 * ui->scale);
        }
        break;
    case PART_DROPPER: {
        /* A sample ring; the button background comes from the style. */
        f32 d = fminf(r.z, r.w) * .5f;
        de_vec4 ring = {r.x + (r.z - d) * .5f, r.y + (r.w - d) * .5f, d, d};
        de_ui__emit_rect(em, ring, s->sampling ? linear(s->rgba) : (de_vec4){0},
                         (de_vec4){.9f, .9f, .9f, 1}, 2 * ui->scale, d * .5f);
        break;
    }
    default:
        break;
    }
}
