/*
 * ime_test.c: the IME test surface (DENG-1002), for the manual iOS keyboard and IME check of
 * DENG-978 (PFL-R86.AC2). VCC has no text field, and devicectl cannot tap or type, so this small
 * game puts de_ui text inputs on the screen and logs what the engine reports about them.
 *
 * What is on the screen (portrait, top to bottom):
 *   - "Text": a DeUiTextInput with DeUiAutocomplete, a DeUiFormField (validation message), and a
 *     DeUiContextMenu (long press). The default keyboard: use it for Japanese and Chinese IMEs.
 *   - "Email": the email keyboard hints (@ key, no autocorrect, no capitals, "Return" key).
 *   - "Number": the number keyboard hints.
 *   - "Open sheet": a DeUiModalSheet with its own text input (Escape or a tap on the scrim closes).
 *   - "Clear log" and the log: the last lines, newest at the bottom.
 *
 * What is logged (on the screen and, with the prefix "ime_test:", to the console log):
 *   marked-start / marked-update / marked-cancel / commit   the IME composition (ime_log.h)
 *   focus, blur, changed, submit, complete, dismiss, menu   the de_ui events
 *   keyboard shown / hidden, text input on / off            the on-screen keyboard state
 * Code points are written as U+XXXX because the font has no CJK glyphs: the marked text itself
 * shows as boxes or blanks in the field, and that is not a failure. The log is what is checked.
 *
 * Build: the `ime_test` target (iOS: ime_test.app with the ios-device-debug preset). The manual
 * steps are in the PR of DENG-1002 and in the Andare comment on that issue.
 */
#include <dengine/dengine.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "ime_log.h"

#define REF_HEIGHT 800.f

static struct {
    de_log_category log;
    de_font font;
    de_load_handle font_load;
    de_event_reader events;
    de_entity camera, root, title, status, logbox;
    de_entity text, email, number;       /* the three inputs on the page */
    de_entity text_field;                /* DeUiFormField container of `text` */
    de_entity sheet, sheet_input;
    de_entity open_button, clear_button, close_button;
    ime_tracker tracker;
    ime_ring ring;
    bool keyboard, text_input, dirty;
    char status_text[160], log_text[IME_RING_LINES * IME_LINE_MAX];
} app;

static const char *const instructions =
    "DENG-1002 IME test (DENG-978)\n"
    "Tap Text, type with a Japanese or Chinese IME. The log shows each event.";

/* Words the autocomplete offers for the last word typed (ASCII, so the font can draw them). */
static const char *const words[] = {"Alexander", "Alice",   "Alina",    "Beatrice", "Berlin",
                                    "Bernard",   "Tallinn", "Tokyo",    "Toronto",  "Zurich"};

static de_component comp(de_engine *e, const char *name) {
    return de_component_find(e->world, name);
}

/* The UI writes colours unconverted into an sRGB swapchain, so they go in linear (as flappy). */
static f32 linear(f32 c) {
    return c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f);
}
static de_vec4 rgb(f32 r, f32 g, f32 b, f32 a) {
    return (de_vec4){linear(r), linear(g), linear(b), a};
}

static de_entity mk(de_engine *e, de_entity parent) {
    de_entity n = de_entity_spawn(e->world);
    (void)de_entity_add(e->world, n, comp(e, "DeUiNode"));
    if (parent.bits)
        (void)de_entity_set_parent(e->world, n, parent);
    return n;
}
static DeUiNode *nd(de_engine *e, de_entity n) {
    return de_entity_get(e->world, n, comp(e, "DeUiNode"));
}
/* Pinned to the parent's left and right edges (inset `x`), `y` from its top, `h` high. */
static void stretch(de_engine *e, de_entity n, f32 x, f32 y, f32 h) {
    *(DeUiAnchor *)de_entity_add(e->world, n, comp(e, "DeUiAnchor")) = (DeUiAnchor){
        .anchor_max = {1, 0}, .offset_min = {x, y}, .offset_max = {-x, y + h}};
}
/* A box at fixed reference pixels from the parent's top left. */
static void box(de_engine *e, de_entity n, f32 x, f32 y, f32 w, f32 h) {
    *(DeUiAnchor *)de_entity_add(e->world, n, comp(e, "DeUiAnchor")) =
        (DeUiAnchor){.offset_min = {x, y}, .offset_max = {x + w, y + h}};
}
static void text(de_engine *e, de_entity n, const char *str, f32 size, de_text_align align) {
    *(DeUiText *)de_entity_add(e->world, n, comp(e, "DeUiText")) = (DeUiText){
        .literal = {str, strlen(str)},
        .align = align,
        .style = {.font = app.font, .size_px = size, .line_height = 1.2f,
                  .color = {1, 1, 1, 1}}};
}
static void settext(de_engine *e, de_entity n, const char *str) {
    DeUiText *t = de_entity_get(e->world, n, comp(e, "DeUiText"));
    t->literal = (de_str){str, strlen(str)};
}
static void fill(de_engine *e, de_entity n, de_vec4 color, f32 radius) {
    *(DeUiStyle *)de_entity_add(e->world, n, comp(e, "DeUiStyle")) =
        (DeUiStyle){.background = color, .corner_radius = radius, .opacity = 1};
}

/* ---------- The log ---------- */

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    char line[IME_LINE_MAX - 8];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ime_ring_push(&app.ring, line);
    DE_INFO(app.log, "ime_test: #%u %s", (unsigned)app.ring.total, line);
    app.dirty = true;
}

static const char *name_of(de_entity t) {
    if (t.bits == app.text.bits)
        return "text";
    if (t.bits == app.email.bits)
        return "email";
    if (t.bits == app.number.bits)
        return "number";
    if (t.bits == app.sheet_input.bits)
        return "sheet-input";
    if (t.bits == app.sheet.bits)
        return "sheet";
    if (t.bits == app.open_button.bits)
        return "open-sheet";
    if (t.bits == app.clear_button.bits)
        return "clear-log";
    if (t.bits == app.close_button.bits)
        return "close-sheet";
    return NULL;
}

/* ---------- Widgets ---------- */

static de_entity input(de_engine *e, de_entity parent, const de_platform_text_options *keys) {
    de_entity n = mk(e, parent);
    nd(e, n)->height = (de_ui_len){DE_UI_PX, 40};
    (void)de_entity_add(e->world, n, comp(e, "DeUiTextInput"));
    (void)de_entity_add(e->world, n, comp(e, "DeUiFocusable"));
    text(e, n, "", 18, DE_ALIGN_START);
    if (keys)
        (void)de_ui_text_input_set_keyboard(e->ui, n, keys);
    return n;
}

static de_entity button(de_engine *e, de_entity parent, const char *label, f32 x, f32 y, f32 w) {
    de_entity n = mk(e, parent);
    box(e, n, x, y, w, 34);
    (void)de_entity_add(e->world, n, comp(e, "DeUiButton"));
    fill(e, n, rgb(.15f, .35f, .75f, 1), 6);
    text(e, n, label, 16, DE_ALIGN_CENTER);
    return n;
}

/* A label over an input, in a column. Returns the container. */
static de_entity field(de_engine *e, f32 y, f32 h, const char *label, de_entity *out,
                       const de_platform_text_options *keys) {
    de_entity c = mk(e, app.root);
    stretch(e, c, 12, y, h);
    nd(e, c)->direction = DE_UI_COLUMN;
    nd(e, c)->align_items = DE_UI_ALIGN_STRETCH;
    nd(e, c)->gap = 4;
    de_entity l = mk(e, c);
    nd(e, l)->height = (de_ui_len){DE_UI_PX, 16};
    text(e, l, label, 13, DE_ALIGN_START);
    *out = input(e, c, keys);
    return c;
}

/* Fields of the page share this look; set after the component exists. */
static void style_input(de_engine *e, de_entity n) {
    *(DeUiStyle *)de_entity_add(e->world, n, comp(e, "DeUiStyle")) =
        (DeUiStyle){.background = rgb(.10f, .11f, .15f, 1),
                    .border_color = rgb(.35f, .40f, .55f, 1),
                    .border_width = 1,
                    .corner_radius = 6,
                    .opacity = 1};
}

static void open_sheet(de_engine *e, bool open) {
    nd(e, app.sheet)->display = open ? DE_UI_FLEX : DE_UI_NONE;
    (void)de_ui_modal_sheet_set_open(e->ui, app.sheet, open);
    logf_("sheet %s", open ? "opened" : "closed by button");
}

/* Suggestions for the last word of the Text field. */
static void suggest(de_engine *e) {
    static char store[DE_UI_COMPLETE_MAX][DE_UI_COMPLETE_TEXT];
    de_str doc = de_ui_text_input_get(e->ui, app.text);
    u32 start = (u32)doc.len;
    while (start > 0 && doc.ptr[start - 1] != ' ')
        --start;
    const u32 plen = (u32)doc.len - start;
    de_str items[DE_UI_COMPLETE_MAX];
    u32 count = 0;
    for (u32 i = 0; plen > 0 && i < sizeof words / sizeof *words && count < DE_UI_COMPLETE_MAX;
         ++i) {
        const char *w = words[i];
        u32 k = 0;
        while (k < plen) {
            char a = doc.ptr[start + k], b = w[k];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (char)(b - 'A' + 'a');
            if (b == '\0' || a != b)
                break;
            ++k;
        }
        if (k == plen && w[plen] != '\0') {
            snprintf(store[count], sizeof store[count], "%s", w);
            items[count] = (de_str){store[count], strlen(store[count])};
            ++count;
        }
    }
    (void)de_ui_autocomplete_set(e->ui, app.text, items, count, start, (u32)doc.len);
}

/* ---------- Systems ---------- */

static void poll(de_system_ctx *ctx) {
    de_engine *e = ctx->user;

    /* 1. IME composition and commits of this frame. */
    de_text_input_state st;
    de_text_input_get(e->input, &st);
    ime_event ev[IME_STEP_MAX];
    const size_t n = ime_tracker_step(&app.tracker, st.composition, st.composition_cursor,
                                      st.composition_length, st.text, st.text_bytes, ev);
    for (size_t i = 0; i < n; ++i) {
        char line[IME_LINE_MAX - 8];
        (void)ime_event_format(&ev[i], line, sizeof line);
        logf_("%s", line);
    }
    if (st.text_dropped)
        logf_("commit text dropped (too long for one frame)");
    if (st.active != app.text_input) {
        app.text_input = st.active;
        logf_("text input %s", st.active ? "on" : "off");
    }
    const bool kb = de_text_input_screen_keyboard_shown(e->input);
    if (kb != app.keyboard) {
        app.keyboard = kb;
        logf_("keyboard %s", kb ? "shown" : "hidden");
    }

    /* 2. UI events. */
    const de_ui_event *ue;
    while ((ue = de_event_next(e->world, &app.events))) {
        const char *who = name_of(ue->target);
        if (!who)
            continue;
        switch (ue->kind) {
        case DE_UI_EV_FOCUS:
            logf_("focus %s", who);
            break;
        case DE_UI_EV_BLUR:
            logf_("blur %s", who);
            break;
        case DE_UI_EV_CHANGED: {
            de_str doc = de_ui_text_input_get(e->ui, ue->target);
            logf_("changed %s: %u bytes", who, (unsigned)doc.len);
            if (ue->target.bits == app.text.bits)
                suggest(e);
            break;
        }
        case DE_UI_EV_SUBMIT: {
            logf_("submit %s", who);
            if (ue->target.bits == app.text.bits) {
                const bool empty = de_ui_text_input_get(e->ui, app.text).len == 0;
                (void)de_ui_form_field_set(
                    e->ui, app.text_field,
                    empty ? DE_UI_VALIDATION_ERROR : DE_UI_VALIDATION_VALID,
                    de_name_from(empty ? "Text is required" : "Text accepted"));
            }
            break;
        }
        case DE_UI_EV_COMPLETE:
            logf_("autocomplete accepted #%d", (int)ue->value);
            break;
        case DE_UI_EV_MENU_SELECT:
            logf_("menu item %d on %s", (int)ue->value, who);
            if ((int)ue->value == 2)
                (void)de_ui_text_input_set(e->ui, ue->target, (de_str){"", 0});
            break;
        case DE_UI_EV_DISMISS:
            logf_("sheet dismissed (Escape or scrim tap)");
            nd(e, app.sheet)->display = DE_UI_NONE;
            break;
        case DE_UI_EV_CLICK:
            if (ue->target.bits == app.open_button.bits)
                open_sheet(e, true);
            else if (ue->target.bits == app.close_button.bits)
                open_sheet(e, false);
            else if (ue->target.bits == app.clear_button.bits) {
                ime_ring_clear(&app.ring);
                app.dirty = true;
                DE_INFO(app.log, "ime_test: log cleared");
            }
            break;
        default:
            break;
        }
    }
}

static void display(de_system_ctx *ctx) {
    de_engine *e = ctx->user;
    if (!app.dirty)
        return;
    app.dirty = false;
    snprintf(app.status_text, sizeof app.status_text,
             "marked %u/%u/%u (start/update/cancel) | commits %u | keyboard %s",
             (unsigned)app.tracker.starts, (unsigned)app.tracker.updates,
             (unsigned)app.tracker.cancels, (unsigned)app.tracker.commits,
             app.keyboard ? "shown" : "hidden");
    settext(e, app.status, app.status_text);
    (void)ime_ring_join(&app.ring, app.log_text, sizeof app.log_text);
    settext(e, app.logbox, app.log_text);
}

/* ---------- Game API ---------- */

static de_result init(de_engine *e) {
    memset(&app, 0, sizeof app);
    app.log = de_log_register_category("game", DE_LOG_INFO);
    DE_TRY(de_gpu_device_create(
        &(de_gpu_device_desc){.backend = de_gpu_platform_default_backend()}, &e->gpu));
    DE_TRY(de_renderer_create(
        &(de_renderer_desc){
            .device = e->gpu, .window = e->window, .assets = e->assets, .types = e->types},
        &e->renderer));
    de_renderer_attach(e->renderer, e->world);
    de_render_settings settings = de_render_settings_preset(DE_TIER_BASE, DE_QUALITY_LOW);
    settings.ao = settings.gi = settings.reflections = settings.shadows = DE_QUALITY_OFF;
    settings.upscaler = DE_UPSCALE_NONE;
    settings.render_scale = 1;
    de_renderer_set_settings(e->renderer, &settings);
    DE_TRY(de_text_attach(e->text, e->renderer, e->world));
#ifdef IME_TEST_ROOT
    /* Desktop: the checkout's sources, cooked in-process. iOS has no cooker: the font is in the
     * game.dpak of the app bundle, cooked at build time (de_add_game ASSETS). */
    DE_TRY(de_fs_mount("ime", IME_TEST_ROOT, DE_MOUNT_READ_ONLY, 0));
    DE_TRY(de_asset_manifest_load(e->assets, "ime:/examples/ime_test/assets.toml"));
#else
    DE_TRY(de_asset_manifest_load(e->assets, "game:/assets.toml"));
#endif
    const de_asset_id font = de_asset_id_from("ime_test/font");
    app.font = de_asset_font(e->assets, font);
    app.font_load = de_asset_load(e->assets, font, 0);
    if (de_asset_wait(e->assets, app.font_load, 60000000000ULL) != DE_LOAD_READY)
        return DE_FAIL(DE_ERR_IO, "ime_test: the font failed to load");
    de_text_update(e->text);
    DE_TRY(de_ui_create(&(de_ui_desc){.renderer = e->renderer,
                                      .text = e->text,
                                      .input = e->input,
                                      .window = e->window,
                                      .max_nodes = 128,
                                      .reference_height = REF_HEIGHT},
                        &e->ui));
    de_ui_attach(e->ui, e->world);

    app.camera = de_entity_spawn(e->world);
    *(DeTransform *)de_entity_add(e->world, app.camera, comp(e, "DeTransform")) =
        de_transform_identity();
    *(DeCamera *)de_entity_add(e->world, app.camera, comp(e, "DeCamera")) =
        (DeCamera){.fov_y = 1.1f, .near_z = .1f};

    /* Full-screen root inside the safe area, with a dark page. */
    app.root = mk(e, DE_ENTITY_NULL);
    *(DeUiAnchor *)de_entity_add(e->world, app.root, comp(e, "DeUiAnchor")) =
        (DeUiAnchor){.anchor_max = {1, 1}};
    nd(e, app.root)->safe_area = true;
    fill(e, app.root, rgb(.04f, .05f, .08f, 1), 0);

    app.title = mk(e, app.root);
    stretch(e, app.title, 12, 6, 36);
    text(e, app.title, instructions, 12, DE_ALIGN_START);

    const de_platform_text_options email = {.kind = DE_TEXT_KIND_EMAIL,
                                            .caps = DE_TEXT_CAPS_NONE,
                                            .autocorrect_off = true};
    const de_platform_text_options number = {.kind = DE_TEXT_KIND_NUMBER};

    app.text_field = field(e, 48, 92, "Text (IME, autocomplete, long press menu)", &app.text, NULL);
    (void)de_entity_add(e->world, app.text, comp(e, "DeUiAutocomplete"));
    *(DeUiAutocomplete *)de_entity_get(e->world, app.text, comp(e, "DeUiAutocomplete")) =
        (DeUiAutocomplete){.max_visible = 4};
    *(DeUiFormField *)de_entity_add(e->world, app.text_field, comp(e, "DeUiFormField")) =
        (DeUiFormField){.control = app.text};
    *(DeUiContextMenu *)de_entity_add(e->world, app.text, comp(e, "DeUiContextMenu")) =
        (DeUiContextMenu){.items = {de_name_from("Copy"), de_name_from("Paste"),
                                    de_name_from("Clear")},
                          .item_count = 3};
    style_input(e, app.text);

    (void)field(e, 144, 60, "Email (email keyboard)", &app.email, &email);
    style_input(e, app.email);
    (void)field(e, 208, 60, "Number (number keyboard)", &app.number, &number);
    style_input(e, app.number);

    app.open_button = button(e, app.root, "Open sheet", 12, 276, 150);
    app.clear_button = button(e, app.root, "Clear log", 176, 276, 150);

    app.status = mk(e, app.root);
    stretch(e, app.status, 12, 316, 16);
    text(e, app.status, "", 11, DE_ALIGN_START);
    app.logbox = mk(e, app.root);
    stretch(e, app.logbox, 12, 334, 140);
    text(e, app.logbox, "", 11, DE_ALIGN_START);
    fill(e, app.logbox, rgb(.02f, .02f, .03f, 1), 4);

    /* The modal sheet: a top-level node. Its panel holds a text input and a close button. */
    app.sheet = mk(e, DE_ENTITY_NULL);
    *(DeUiAnchor *)de_entity_add(e->world, app.sheet, comp(e, "DeUiAnchor")) =
        (DeUiAnchor){.anchor_max = {1, 1}};
    nd(e, app.sheet)->display = DE_UI_NONE;
    *(DeUiModalSheet *)de_entity_add(e->world, app.sheet, comp(e, "DeUiModalSheet")) =
        (DeUiModalSheet){.open = false, .dismissible = true};
    de_entity panel = mk(e, app.sheet);
    *(DeUiAnchor *)de_entity_add(e->world, panel, comp(e, "DeUiAnchor")) =
        (DeUiAnchor){.anchor_min = {.5f, 0},
                     .anchor_max = {.5f, 0},
                     .offset_min = {-160, 120},
                     .offset_max = {160, 280}};
    fill(e, panel, rgb(.12f, .14f, .20f, 1), 10);
    de_entity sl = mk(e, panel);
    box(e, sl, 12, 10, 296, 16);
    text(e, sl, "Sheet: type here, Escape or tap outside closes", 12, DE_ALIGN_START);
    app.sheet_input = input(e, panel, NULL);
    box(e, app.sheet_input, 12, 34, 296, 40);
    style_input(e, app.sheet_input);
    app.close_button = button(e, panel, "Close", 12, 90, 120);

    app.events = de_event_reader_create(
        e->world, de_event_register(e->world, de_type_find(e->types, "de_ui_event")));
    logf_("ready: tap the Text field and type");
    return DE_OK;
}

static void shutdown(de_engine *e) {
    if (app.font_load.id)
        de_asset_release(e->assets, app.font_load);
}

static void systems(de_engine *e, de_world *w) {
    const char *after[] = {"ui.edit"};
    (void)de_system_add(w, &(de_system_desc){.name = "ime_test.poll",
                                             .schedule = DE_SCHEDULE_PRE_UPDATE,
                                             .fn = poll,
                                             .user = e,
                                             .after = after,
                                             .after_count = 1,
                                             .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE});
    (void)de_system_add(w, &(de_system_desc){.name = "ime_test.display",
                                             .schedule = DE_SCHEDULE_UPDATE,
                                             .fn = display,
                                             .user = e,
                                             .flags = DE_SYSTEM_MAIN_THREAD | DE_SYSTEM_EXCLUSIVE});
}

static void types(de_engine *e, de_type_registry *registry) {
    (void)e;
    (void)registry;
}

DE_GAME_EXPORT const de_game_api *de_game_get_api(void) {
    static const de_game_api api = {.api_version = DE_GAME_API_VERSION,
                                    .name = "IME test",
                                    .init = init,
                                    .shutdown = shutdown,
                                    .register_systems = systems,
                                    .register_types = types};
    return &api;
}
