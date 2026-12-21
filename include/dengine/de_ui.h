/* de_ui.h — retained in-game UI (ECS entities) + immediate-mode debug UI. SPEC.md §17.1–17.2. */
#ifndef DE_UI_H
#define DE_UI_H
#include "de_base.h"
#include "de_math.h"
#include "de_ecs.h"
#include "de_asset.h"
#include "de_text.h"
#include "de_platform.h"
#include "de_render.h"
DE_EXTERN_C_BEGIN

typedef struct de_ui de_ui;
typedef struct de_renderer de_renderer;
typedef struct de_input de_input;

typedef struct de_ui_desc {
    const de_allocator *allocator;
    de_renderer *renderer;
    de_text_system *text;
    de_input *input;
    f32 reference_height;    /* UI scale reference, e.g. 1080 */
    bool pixel_art;          /* integer scaling + bitmap fonts */
    de_window window;        /**< Optional window for output size and safe insets. */
    u32 max_nodes;           /**< Zero:65536 retained nodes. Capacity is allocated at create. */
    de_asset_system *assets; /**< Optional stylesheet and font/texture asset source. */
    de_view view; /**< The view the UI draws on (and points into); zero: the renderer's main view. */
} de_ui_desc;

DE_API de_result de_ui_create(const de_ui_desc *desc, de_ui **out);
DE_API void de_ui_destroy(de_ui *ui);
DE_API void de_ui_attach(de_ui *ui, de_world *w); /* layout, style, input routing, extract */
DE_API de_result de_ui_load_stylesheet(de_ui *ui, de_blob stylesheet); /* TOML asset */

/* ---------- Retained UI: components on entities ---------- */
typedef enum de_ui_unit { DE_UI_AUTO, DE_UI_PX, DE_UI_PERCENT, DE_UI_FR } de_ui_unit;
typedef struct de_ui_len {
    de_ui_unit unit;
    f32 value;
} de_ui_len;

typedef enum de_ui_display { DE_UI_FLEX, DE_UI_GRID, DE_UI_NONE } de_ui_display;
typedef enum de_ui_dir {
    DE_UI_ROW,
    DE_UI_COLUMN,
    DE_UI_ROW_REVERSE,
    DE_UI_COLUMN_REVERSE
} de_ui_dir;
/** Flex line wrapping. WRAP_REVERSE stacks lines from the cross end. */
typedef enum de_ui_wrap { DE_UI_NOWRAP, DE_UI_WRAP, DE_UI_WRAP_REVERSE } de_ui_wrap;
typedef enum de_ui_align {
    DE_UI_ALIGN_START,
    DE_UI_ALIGN_CENTER,
    DE_UI_ALIGN_END,
    DE_UI_ALIGN_STRETCH,
    DE_UI_ALIGN_SPACE_BETWEEN,
    DE_UI_ALIGN_SPACE_AROUND,
    DE_UI_ALIGN_AUTO /**< align_self only: inherit parent's align_items. */
} de_ui_align;

/** Widget tags drive stylesheet type selectors. Widgets infer tags when none is authored;
 * an explicitly supplied selector takes precedence over content and behavior components. */
typedef enum de_ui_widget_type {
    DE_UI_WIDGET_PANEL,
    DE_UI_WIDGET_BUTTON,
    DE_UI_WIDGET_TOGGLE,
    DE_UI_WIDGET_SLIDER,
    DE_UI_WIDGET_TEXT,
    DE_UI_WIDGET_IMAGE,
    DE_UI_WIDGET_PROGRESS,
    DE_UI_WIDGET_INPUT,
    DE_UI_WIDGET_SCROLL,
    DE_UI_WIDGET_DROPDOWN,
    DE_UI_WIDGET_TOOLTIP,
    DE_UI_WIDGET_LIST,
    DE_UI_WIDGET_TABS,
    DE_UI_WIDGET_TREE,
    DE_UI_WIDGET_CANVAS,
    DE_UI_WIDGET_COLOR_PICKER, /**< DeUiColorPicker root and its area/hue parts (DENG-931). */
    DE_UI_WIDGET_DATA_GRID,    /**< DeUiDataGrid root (DENG-933). */
    DE_UI_WIDGET_NODE_GRAPH    /**< DeUiNodeGraph canvas (DENG-932). */
} de_ui_widget_type;
typedef struct DeUiWidgetType {
    de_ui_widget_type type;
} DeUiWidgetType;
typedef enum de_ui_easing {
    DE_UI_EASE_LINEAR,
    DE_UI_EASE_QUAD_IN,
    DE_UI_EASE_QUAD_OUT,
    DE_UI_EASE_QUAD_IN_OUT,
    DE_UI_EASE_CUBIC_IN,
    DE_UI_EASE_CUBIC_OUT,
    DE_UI_EASE_CUBIC_IN_OUT,
    DE_UI_EASE_BACK_OUT,
    DE_UI_EASE_ELASTIC_OUT
} de_ui_easing;
/** Handle for a registered ui_style asset. It can be passed to de_ui_load_stylesheet.
 * Loading/refcounting remains the caller's responsibility, as with ordinary blob assets. */
DE_API de_blob de_ui_stylesheet(de_ui *ui, de_asset_id id);
/** Switch variable overlays; NULL or empty selects the base variables. Names are at most
 * DE_UI_THEME_NAME_MAX - 1 bytes (DE_ERR_INVALID_ARGUMENT otherwise). While an editor preview
 * is active (de_ui_preview_theme), the name is stored and applied when the preview ends. */
DE_API de_result de_ui_set_theme(de_ui *ui, const char *name);
/** DENG-1235: pin a style property on a node so theme and stylesheet rules never override it, in
 * any interaction state. `property` is a stylesheet property name ("background", "border_color",
 * "text_color", "opacity", "radius", "border_width", "width", ...). Pinning keeps the node's
 * current value; unpinning (pinned false) hands the property back to the rules. Rules still
 * control every property that is not pinned. Pins are not serialized and end with the node.
 * Main thread. DE_ERR_INVALID_ARGUMENT for an unknown property or a dead entity. */
DE_API de_result de_ui_pin_style(de_ui *ui, de_entity e, const char *property, bool pinned);
/** Sets the node's background colour (linear) and pins it, so the theme's rule for the widget
 * (for example the button rule) does not replace it. The node needs no per-frame reapply. */
DE_API de_result de_ui_set_background(de_ui *ui, de_entity e, de_vec4 color);

/* ---- Theme inspection and editor preview (DENG-781) ----
 * Main thread. A theme is a [theme.<name>.vars] overlay in a loaded stylesheet. */
#define DE_UI_THEME_NAME_MAX  64u
#define DE_UI_THEME_VALUE_MAX 128u
typedef struct de_ui_theme_info {
    char name[DE_UI_THEME_NAME_MAX];
    u32 sheets; /* loaded stylesheets that declare this theme */
} de_ui_theme_info;
/** Writes the themes of every loaded stylesheet, without duplicates, sorted by name (byte
 * order), up to `capacity`. `count` gets the full count. Names that are too long for
 * de_ui_theme_info are left out. NULL `out` is allowed with a capacity of 0. */
DE_API de_result de_ui_list_themes(const de_ui *ui, de_ui_theme_info *out, u32 capacity,
                                   u32 *count);
typedef struct de_ui_theme_var {
    char name[DE_UI_THEME_NAME_MAX];
    /* The value as a TOML literal: "#ff8800" (quoted), 12, 0.5, true or [1, 2, 3, 4]. */
    char value[DE_UI_THEME_VALUE_MAX];
    u32 sheet;      /* index of the stylesheet, in load order (built-in sheets first) */
    bool themed;    /* the value comes from the theme overlay, not from [vars] */
    bool truncated; /* `value` (or `name`) was cut to fit */
} de_ui_theme_var;
/** DENG-786: where a loaded stylesheet came from. */
typedef struct de_ui_sheet_info {
    de_asset_id asset; /* the ui_style or blob asset; {0} when loaded from source text */
    const char *path;  /* the asset's manifest path; "" when there is none. Valid until the next
                        * manifest load or destroy */
    bool builtin;      /* an embedded engine sheet */
} de_ui_sheet_info;
/** Describes the stylesheet at `sheet`, an index from de_ui_theme_var.sheet (load order,
 * built-in sheets first). DE_ERR_NOT_FOUND: no sheet has that index. */
DE_API de_result de_ui_get_sheet_info(const de_ui *ui, u32 sheet, de_ui_sheet_info *out);

/* ---- Stylesheet files, sheet list and parse errors (DENG-780) ---- */
/** The file name suffix of stylesheet sources, for example "ui/hud.uistyle.toml". */
#define DE_UI_STYLESHEET_SUFFIX DE_ASSET_STYLESHEET_SUFFIX
/** True when `path` (either separator) names a file that ends with DE_UI_STYLESHEET_SUFFIX and
 * has a name before it. The match is exact bytes (case-sensitive). */
DE_API bool de_ui_is_stylesheet_path(const char *path);
#define DE_UI_SHEET_ERROR_MAX 160u
/** A stylesheet error. `line` and `column` are 1-based, 0 when not known. `message` is the
 * reason without the position, cut to fit. */
typedef struct de_ui_sheet_error {
    u32 line, column;
    char message[DE_UI_SHEET_ERROR_MAX];
} de_ui_sheet_error;
/** Parses and validates stylesheet text without loading it. DE_OK clears `out`; DE_ERR_PARSE
 * fills it, and the error context message has the same position ("UI stylesheet line L,
 * column C: reason"). Asset references are not resolved. Any thread. */
DE_API de_result de_ui_check_stylesheet(const char *bytes, u64 length, de_ui_sheet_error *out);
/** One stylesheet of de_ui_list_sheets. */
typedef struct de_ui_sheet_status {
    de_ui_sheet_info info;
    u32 index;          /* list position; for a loaded sheet, the de_ui_theme_var.sheet index */
    const char *source; /* the asset's manifest `source` relative to the asset root; "" when
                         * none. Valid like info.path */
    bool loaded;        /* false: the first load failed and no rules are in use */
    bool has_error;     /* `error` is set: a failed load, or a rejected reload (old rules kept) */
    de_ui_sheet_error error;
} de_ui_sheet_status;
/** Lists the stylesheets: the loaded sheets in load order (built-in sheets first), then the
 * sheets whose first de_ui_load_stylesheet failed. Writes up to `capacity` entries; `count`
 * gets the full count. `out` may be NULL with `capacity` 0. A good reload clears an error; a
 * failed sheet leaves the list when a later de_ui_load_stylesheet of it succeeds. Main thread. */
DE_API de_result de_ui_list_sheets(const de_ui *ui, de_ui_sheet_status *out, u32 capacity,
                                   u32 *count);
/** Writes the variables in effect for `theme` (NULL: the active theme; "": the base
 * variables): for each sheet in load order, its [vars] in file order with the overlay values
 * applied, then the variables that only the overlay declares. `count` gets the full count.
 * DE_ERR_NOT_FOUND: a non-empty theme that no loaded sheet declares. */
DE_API de_result de_ui_theme_vars(const de_ui *ui, const char *theme, de_ui_theme_var *out,
                                  u32 capacity, u32 *count);
/** Editor preview: shows `name` ("" is the base variables) without changing the theme the
 * game selected with de_ui_set_theme. NULL ends the preview and applies the selected theme.
 * DE_ERR_NOT_FOUND: a non-empty name that no loaded sheet declares. A stylesheet error under
 * the theme returns that error and keeps the current state. Ending a preview when none is
 * active is DE_OK. */
DE_API de_result de_ui_preview_theme(de_ui *ui, const char *name);
typedef struct de_ui_theme_state {
    char active[DE_UI_THEME_NAME_MAX];   /* the theme the stylesheets are compiled with */
    char selected[DE_UI_THEME_NAME_MAX]; /* the game's de_ui_set_theme choice */
    bool previewing;
} de_ui_theme_state;
DE_API de_result de_ui_get_theme_state(const de_ui *ui, de_ui_theme_state *out);
typedef struct de_ui_style_stats {
    u32 entities_restyled, active_tweens;
    /* DENG-1406: stylesheet rules visited by the last style tick (0 when nothing changed). */
    u32 cascade_rules_visited;
} de_ui_style_stats;
DE_API de_ui_style_stats de_ui_get_style_stats(const de_ui *ui);

typedef struct DeUiNode {
    de_ui_display display;
    de_ui_dir direction;
    de_ui_align justify, align_items, align_self;
    de_ui_len width, height, min_width, min_height, max_width, max_height;
    de_ui_len margin[4], padding[4]; /* top, right, bottom, left */
    f32 gap, grow, shrink;
    de_name style_class;
    i32 z_order;
    bool clip, safe_area;
    de_ui_wrap wrap; /* flex only; NOWRAP is a single line */
    de_ui_align align_content; /* wrapped flex only: START..STRETCH, SPACE_BETWEEN, SPACE_AROUND */
    de_vec4 computed_rect; /* output: x, y, w, h in screen pixels */
} DeUiNode;

/** Anchors are normalized parent-content coordinates; offsets are reference pixels. */
typedef struct DeUiAnchor {
    de_vec2 anchor_min, anchor_max;
    de_vec2 offset_min, offset_max;
} DeUiAnchor;
typedef struct DeUiGrid {
    de_ui_len columns[8];
    u32 column_count;
    de_ui_len rows[8];
    u32 row_count;
    f32 column_gap, row_gap;
} DeUiGrid;
typedef struct DeUiGridItem {
    u8 column, row, column_span, row_span;
} DeUiGridItem;
typedef enum de_ui_popup_placement {
    DE_UI_POPUP_BOTTOM,
    DE_UI_POPUP_TOP,
    DE_UI_POPUP_LEFT,
    DE_UI_POPUP_RIGHT,
    DE_UI_POPUP_OVERLAY
} de_ui_popup_placement;
typedef struct DeUiPopup {
    de_entity anchor;
    u8 placement;
    bool modal;
} DeUiPopup;
typedef struct DeUiStyle {
    de_vec4 background, border_color;
    f32 border_width, corner_radius, opacity;
    de_vec4 text_color;
    de_texture background_image; /**< Asset or runtime texture, as DeUiImage.texture. */
    de_vec4 nine_slice; /**< Left,top,right,bottom source pixel borders; zero = plain image. */
} DeUiStyle;
typedef struct DeUiInteractionState {
    bool hovered, pressed, focused, disabled;
} DeUiInteractionState;
/* ---- Layout direction and RTL mirroring (DENG-1355) ----
 * Each UI node has a layout direction, left-to-right or right-to-left. Roots take the UI's
 * direction (de_ui_set_direction; by default from the de_text locale, see
 * de_ui_locale_is_rtl). Other nodes take their parent's direction unless they have a
 * DeUiDirection component. Under RTL a node is first laid out as for LTR and then its
 * children are mirrored horizontally inside the node's rect: flex rows run right to left,
 * start/end justify and alignment, left/right padding, margins, the scroll gutter, grid columns
 * and DeUiAnchor anchors and offsets mirror, and BOTTOM, TOP and OVERLAY popups align to the
 * anchor's right edge while LEFT and RIGHT swap. Text in an RTL node uses an RTL paragraph
 * direction, so START alignment is the right edge. Widgets mirror: scroll bars are on the left,
 * horizontal sliders and progress bars fill from the right, toggles are on at the left, text
 * inputs align right with arrow keys in visual order, and indicators such as the data grid sort
 * arrow move to the start edge. DeUiNode.computed_rect is always the physical (mirrored) rect,
 * so hit tests and the accessibility frames follow it. With LTR nothing changes. */
typedef enum de_ui_layout_direction {
    DE_UI_DIRECTION_INHERIT = 0, /**< The parent's direction; for de_ui_set_direction, the locale */
    DE_UI_DIRECTION_LTR = 1,
    DE_UI_DIRECTION_RTL = 2
} de_ui_layout_direction;
/** Per-node direction override (optional component). `direction` INHERIT keeps the parent's
 * direction. `no_mirror` opts the node's content out of mirroring: its children are laid out and
 * its widget drawn left to right (media controls, clocks, game boards), while text keeps the
 * RTL paragraph direction. The opt-out holds for the whole subtree, except below a node whose
 * DeUiDirection sets LTR or RTL explicitly (that node uses its own `no_mirror`). The node's own
 * position is set by its parent, so an opted-out node still sits at the mirrored place.
 * `place_physical` (DENG-1386) keeps the node's own place unmirrored: under a mirrored parent
 * (or an RTL viewport for a root) the node sits where its parent laid it out left to right, so
 * DeUiAnchor anchors and offsets are physical (a tip at the pointer, a plate under a seat), and a
 * popup aligns to its anchor's left edge without swapping LEFT and RIGHT. It does not change the
 * node's direction: its content still mirrors unless `no_mirror` is set. It applies to that
 * node only, not to its subtree. */
typedef struct DeUiDirection {
    u8 direction; /**< de_ui_layout_direction */
    bool no_mirror;
    bool place_physical; /**< DENG-1386: the node's own place is not mirrored by its parent */
} DeUiDirection;
/** Sets the direction of the UI roots. INHERIT (the default) follows the locale of
 * de_ui_desc.text: the preview locale while one is active, else the de_loc_set_locale choice
 * (even when it has no table of its own, like the en-XB pseudo-locale), else de_loc_locale().
 * RTL when de_ui_locale_is_rtl() of that locale, else LTR, and LTR without a text system. A change lays every node out again on the next layout pass. Main thread. */
DE_API void de_ui_set_direction(de_ui *ui, de_ui_layout_direction direction);
/** The direction set with de_ui_set_direction (INHERIT when none). */
DE_API de_ui_layout_direction de_ui_get_direction(const de_ui *ui);
/** The resolved root direction now: LTR or RTL, never INHERIT. */
DE_API de_ui_layout_direction de_ui_resolved_direction(const de_ui *ui);
/** True when the node's resolved direction is RTL (text direction). Resolved now from the
 * DeUiDirection components on the node and its DeUiNode ancestors and from
 * de_ui_resolved_direction() for the root, so it needs no layout pass: a node made this frame
 * and a node in a hidden (display none) subtree read the current direction (DENG-1388). False
 * for an entity without a DeUiNode. Main thread. */
DE_API bool de_ui_node_is_rtl(const de_ui *ui, de_entity entity);
/** True when the node's children and widget drawing are mirrored: the node is RTL and not opted
 * out with DeUiDirection.no_mirror. Resolved now, as de_ui_node_is_rtl (DENG-1388). */
DE_API bool de_ui_node_is_mirrored(const de_ui *ui, de_entity entity);
/** True for a BCP 47 tag (case-insensitive, '-' or '_' separators) of a right-to-left locale.
 * A script subtag decides when present: Arab, Hebr, Thaa, Syrc, Nkoo and Adlm are RTL, other
 * scripts are LTR ("az-Arab" is RTL, "sd-Deva" is LTR). Without one, the language decides: ar,
 * arc, ckb, dv, fa, he, iw, ks, ps, sd, ug, ur and yi are RTL. The RTL pseudo-locale region XB
 * is always RTL ("en-XB", "ar-XB"). NULL or "" is false. Any thread. */
DE_API bool de_ui_locale_is_rtl(const char *locale);
/** Override physical output dimensions and safe insets (also usable without a window/GPU). */
DE_API void de_ui_set_viewport(de_ui *ui, u32 width, u32 height, de_window_insets safe);
typedef struct de_ui_layout_stats {
    u32 nodes_laid_out, nodes_measured, dirty_nodes, total_nodes;
    f32 scale;
    /** Nodes this pass that got no record because de_ui_desc.max_nodes was full (DENG-1272).
     * Such a node is neither laid out nor drawn; a world panel among them is not drawn. */
    u32 dropped_nodes;
} de_ui_layout_stats;
DE_API de_ui_layout_stats de_ui_get_layout_stats(const de_ui *ui);
/** A viewport for de_ui_layout_preview: what an editor previews the UI at. */
typedef struct de_ui_preview_viewport {
    u32 width, height; /**< Output pixels; with pixel_art, the internal (low-resolution) pixels. */
    f32 ui_scale;      /**< The ui.scale value to apply; zero or less: the current ui.scale. */
    de_window_insets safe; /**< Safe-area insets in output pixels. */
    bool pixel_art;        /**< Integer scale round(ui_scale), as de_ui_desc.pixel_art. */
} de_ui_preview_viewport;
typedef struct de_ui_preview_rect {
    de_entity entity;
    de_vec4 rect; /**< x, y, w, h in the preview viewport's pixels, as DeUiNode.computed_rect */
} de_ui_preview_rect;
/**
 * Lays the UI out at `viewport` and reports the rects of `root` (a DeUiNode entity) and its UI
 * descendants in pre-order: the root, then each child's subtree in child order (DENG-768). Every
 * root is laid out, as a frame would, then the live viewport is laid out again, so the world's
 * DeUiNode.computed_rect values are unchanged afterwards. World panels keep their own extent.
 * `*count` gets the number of nodes in the subtree; the first `capacity` go to `out`. `scale`
 * (optional) gets the layout scale used. Main thread, outside a running schedule.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui`, `viewport` or `count`, `out` NULL with a
 *         capacity, a zero width or height, a non-finite ui_scale, or `ui` not attached) or
 *         DE_ERR_NOT_FOUND (`root` is not a live UI node).
 */
DE_API de_result de_ui_layout_preview(de_ui *ui, de_entity root,
                                      const de_ui_preview_viewport *viewport,
                                      de_ui_preview_rect *out, u32 capacity, u32 *count,
                                      f32 *scale);
/** Text to measure with de_ui_measure_text (DENG-782). Lengths are in layout pixels, the units
 * of DeUiNode.computed_rect and de_ui_layout_preview. */
typedef struct de_ui_text_measure_desc {
    de_str utf8;
    const de_text_style *style; /**< As DeUiText.style: size_px <= 0 is 16. */
    de_text_align align;
    f32 wrap_width; /**< Zero: no wrap. */
    f32 box_height; /**< Zero: no height limit, overflow_y stays false. */
    f32 scale;      /**< Layout scale, from de_ui_layout_preview; <= 0: current (1 before layout). */
    de_text_dir direction; /**< Paragraph direction, as the text is drawn: DE_DIR_RTL for the
                            * text of an RTL node (de_ui_node_is_rtl), else DE_DIR_AUTO (zero).
                            * Bidi run edges change kerning, so a different direction can measure
                            * a pixel or two off (DENG-1389). */
} de_ui_text_measure_desc;
typedef struct de_ui_text_metrics {
    de_vec2 size; /**< Width and height of the laid-out text. */
    f32 line_height, scale;
    u32 line_count;
    bool overflow_x; /**< wrap_width is set and a line cannot break narrow enough. */
    bool overflow_y; /**< box_height is set and the text is taller. */
} de_ui_text_metrics;
/**
 * Measures text with the UI's text system as a DeUiText node is measured: the style's size and
 * letter spacing are multiplied by the layout scale. `lines` (optional) gets up to `capacity`
 * line breaks (de_text_layout_lines). For the editor's overflow preview. Main thread.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui`, `desc`, `desc->style` or `out`, `lines` NULL
 *         with a capacity, a negative or non-finite wrap_width or box_height, a non-finite scale,
 *         an unknown direction, or no text system in de_ui_desc.text), or the
 *         de_text_layout_build error.
 */
DE_API de_result de_ui_measure_text(de_ui *ui, const de_ui_text_measure_desc *desc,
                                    de_text_line *lines, u32 capacity, de_ui_text_metrics *out);
/** A DeUiText node whose text does not fit its content box (DENG-585). Lengths are in layout
 * pixels, as DeUiNode.computed_rect. */
typedef struct de_ui_text_overflow {
    de_entity entity;
    de_vec2 text_size; /**< The text laid out at the box's content width. */
    de_vec2 box_size;  /**< The content box: computed_rect less padding and border. */
    bool overflow_x;   /**< A line cannot break narrow enough for the content width. */
    bool overflow_y;   /**< The text is taller than the content height. */
} de_ui_text_overflow;
/**
 * Lists the DeUiText nodes whose text overflows its box after the last layout, in pre-order
 * from `root` (the null entity: every UI tree). The text is measured as layout measures it
 * (de_ui_measure_text at the layout scale, wrapped at the content width), and the content box
 * is the one layout gives the node's children. Rects are whole pixels, so an axis overflows only
 * by more than half a pixel. Nodes with display
 * none, inside such a node, with no font or with empty text are skipped. `*count` gets the
 * number of overflowing nodes; the first `capacity` go to `out`. For the editor's localization
 * preview (pseudo-localization makes strings longer). Main thread, outside a running schedule.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui` or `count`, `out` NULL with a capacity, or
 *         no text system in de_ui_desc.text) or DE_ERR_NOT_FOUND (`root` is not a UI node of
 *         the last layout).
 */
DE_API de_result de_ui_find_text_overflow(de_ui *ui, de_entity root, de_ui_text_overflow *out,
                                          u32 capacity, u32 *count);

/**
 * An image widget. `texture` is a cooked texture asset (de_asset_texture) or, from DENG-1139, a
 * runtime texture (de_texture_create_from_pixels, de_render.h). The UI resolves the handle again
 * on every Extract and never caches the GPU texture, so a runtime texture's updates
 * (de_texture_update_pixels, de_texture_update_pixels_rect) show once their copy is complete, with
 * no change to this component. A runtime texture whose first copy is not complete, or one that
 * de_texture_destroy destroyed, draws nothing (and measures as zero size); the frames already
 * extracted keep their GPU texture alive until they retire. A runtime handle is not an asset:
 * do not save it in a scene or prefab (the serialized field is an asset reference).
 */
typedef struct DeUiImage {
    de_texture texture; /**< Asset or runtime texture; zero draws nothing. */
    de_vec4 uv_rect;
    de_vec4 nine_slice;
    de_vec4 tint;
} DeUiImage;
/**
 * Four-corner colour gradient fill (DENG-960). Each corner is a packed 0xRRGGBBAA colour in the
 * usual de_ui form: sRGB-encoded, straight (not premultiplied) alpha. The fill covers the node's
 * padding box (computed_rect less the DeUiStyle border), with the style's corner radius less the
 * border, and draws after the DeUiStyle background and background_image and before DeUiImage,
 * widget content and DeUiText. Node opacity applies.
 *
 * Interpolation: bilinear per pixel in sRGB-encoded space with premultiplied alpha (as CSS and
 * design tools blend), then decoded to linear for the render target. So a white-to-black fill
 * looks like a CSS linear-gradient, and an alpha fade never darkens toward a transparent corner's
 * RGB. For a horizontal two-stop fill set both left corners to one colour and both right corners
 * to the other; for a vertical fill, both top corners and both bottom corners.
 */
typedef struct DeUiGradient {
    u32 top_left;
    u32 top_right;
    u32 bottom_left;
    u32 bottom_right;
} DeUiGradient;
/**
 * Vertical placement of a DeUiText node's text (DENG-1234). DEFAULT (zero) keeps the behaviour
 * from before DENG-1234: the text starts at the top-left corner of computed_rect, ignores padding
 * and border, and wraps at the rect's width. TOP, CENTER and BOTTOM lay the text out in the
 * content box (computed_rect less padding and border, the box layout gives the node's children):
 * the text wraps at the content width, and its top is put at the top of the content box, in the
 * middle or at the bottom. CENTER and BOTTOM offsets are rounded down to whole pixels. Text taller
 * than the box overflows evenly (CENTER) or upwards (BOTTOM). DeUiText.align places each line
 * horizontally in the same box.
 */
typedef enum de_ui_valign {
    DE_UI_VALIGN_DEFAULT,
    DE_UI_VALIGN_TOP,
    DE_UI_VALIGN_CENTER,
    DE_UI_VALIGN_BOTTOM
} de_ui_valign;
typedef struct DeUiText {
    de_name loc_id;
    de_str literal;
    de_text_style style;
    de_text_align align;
    de_ui_valign valign; /**< DEFAULT: legacy placement; see de_ui_valign. */
    char text[512]; /**< Authored serialized text; literal is an optional runtime override. */
} DeUiText;
typedef struct DeUiButton {
    bool disabled;
    de_name on_click;
} DeUiButton; /* sends de_ui_event */
typedef struct DeUiSlider {
    f32 value, min, max, step;
} DeUiSlider;
typedef struct DeUiProgress {
    f32 value;
    bool indeterminate;
} DeUiProgress;
/**
 * Presses (activates) node `e` from game code, as a click on it or the accept key does
 * (DENG-1239). It runs the widget's activate action: a button sends DE_UI_EV_CLICK with its
 * `on_click` action, a toggle flips and sends DE_UI_EV_CHANGED, tabs select, a dropdown opens,
 * and so on, with the same events as user input. A node whose widget has no activate action
 * sends DE_UI_EV_CLICK with a zero action, as a click on it does. Events go to the UI event
 * stream at the call (read them as for user input). Focus and pointer state do not change.
 * Main thread, outside parallel schedules.
 * @return true when activated; false for a NULL or stale `e`, a disabled or hidden node
 *         (display none, or a disabled node or ancestor), or a slider (it has no activate action).
 */
DE_API bool de_ui_activate(de_ui *ui, de_entity e);
/** True after routing a pointer over UI or while UI owns its capture; reset each PreUpdate. */
DE_API bool de_ui_pointer_consumed(const de_ui *ui);
typedef struct DeUiToggle {
    bool on;
} DeUiToggle;
/** A text input. IME composition (DENG-934): marked text shows at the caret with a thin
 * underline on every line it covers and a thick one under the IME's target clause. While the
 * IME composes, and for one frame after it commits, the arrows, Home, End, Backspace, Delete,
 * Return and shortcuts go to the IME, not the editor. Escape still ends editing and discards
 * the marked text. */
typedef struct DeUiTextInput {
    char buffer[256]; /**< Legacy inline input. After growth use text_input_get/set. */
    u32 length, caret;
    bool password, multiline;
} DeUiTextInput;
/** Semantic committed editor operations for game journals/replay. Selection offsets are
 * UTF-8 bytes and snap to grapheme boundaries. REPLACE replaces the current selection. */
typedef enum de_ui_text_edit_kind {
    DE_UI_TEXT_SELECT,
    DE_UI_TEXT_REPLACE,
    DE_UI_TEXT_UNDO,
    DE_UI_TEXT_REDO
} de_ui_text_edit_kind;
typedef struct de_ui_text_edit {
    de_ui_text_edit_kind kind;
    de_str text;
    u32 caret, anchor;
} de_ui_text_edit;
/** Observer runs synchronously after successful edits/selection changes. Copy text before
 * returning; do not reenter UI editing here. Programmatic set() is not an edit command.
 * IME preedit is transient and not recorded; committed text is recorded. */
typedef void (*de_ui_text_edit_observer)(de_entity entity, const de_ui_text_edit *edit, void *user);
DE_API void de_ui_set_text_edit_observer(de_ui *ui, de_ui_text_edit_observer observer, void *user);
DE_API bool de_ui_text_input_apply(de_ui *ui, de_entity entity, const de_ui_text_edit *edit);
/** Set a committed UTF-8 document (no embedded NUL), copying into UI-owned storage.
 * Clears undo history; does not emit CHANGED. Existing inline inputs remain supported.
 * Runtime documents are not ECS snapshots/serialized data: save via get/set explicitly.
 * On allocation failure the previous document is preserved. */
DE_API de_result de_ui_text_input_set(de_ui *ui, de_entity entity, de_str text);
/** Borrowed committed document, valid until the next edit/set/removal/detach. */
DE_API de_str de_ui_text_input_get(const de_ui *ui, de_entity entity);
/** Undo/redo a committed edit, restoring selection and emitting CHANGED. */
DE_API bool de_ui_text_input_undo(de_ui *ui, de_entity entity);
DE_API bool de_ui_text_input_redo(de_ui *ui, de_entity entity);
/** On-screen keyboard hints for one text input (DENG-934). The UI passes them to
 * de_text_input_start_ex() when the input gains focus. Without a call, the UI derives them:
 * PASSWORD kind with autocorrect off when `password` is set, and `multiline` from the input.
 * `multiline` in `opts` is ignored: the input's own flag is used. Desktop ignores the hints.
 * Returns false when `entity` is not a text input. */
DE_API bool de_ui_text_input_set_keyboard(de_ui *ui, de_entity entity,
                                          const de_platform_text_options *opts);
/** Placeholder (hint) text of a text input, single-line or multi-line (DENG-1347). The UI draws
 * it in the input's text colour at 55% alpha, only while the committed value is empty and no IME
 * composition is in progress; any text hides it at once, and clearing the value brings it back.
 * It is not the value: de_ui_text_input_get() stays empty, and the accessibility tree reports it
 * as the node's `hint`, not its label. Runtime state like the document: it is not serialized in
 * ECS snapshots, so set it when the input is built. A NULL or empty `text` clears it, which is
 * the default (no change to existing inputs). `text` is copied; at most 255 bytes of UTF-8, no
 * embedded NUL. Returns false when `entity` is not a text input or `text` is too long. */
DE_API bool de_ui_text_input_set_placeholder(de_ui *ui, de_entity entity, de_str text);
/** Borrowed placeholder (empty when none), valid until the next set or removal. */
DE_API de_str de_ui_text_input_get_placeholder(const de_ui *ui, de_entity entity);
/** A scroll container. The scrollbar track and thumb are drawn by the UI. Style them with the
 * classes "scroll.ui_scroll_track" and "scroll.ui_scroll_thumb" (the `background` colour of each).
 * With no such rule the colours stay the built-in dark blue-grey ones. (DENG-1351) */
typedef struct DeUiScroll {
    de_vec2 offset;
    bool horizontal, vertical;
} DeUiScroll;
/** Options are localization IDs; selection is clamped to the live option count. */
typedef struct DeUiDropdown {
    u32 selected, option_count;
    de_name options[32];
} DeUiDropdown;
typedef struct DeUiList {
    u32 item_count;
    f32 item_height;
    de_prefab item_template;
} DeUiList;
typedef struct DeUiTabs {
    u32 active;
} DeUiTabs;
typedef struct DeUiTooltip {
    de_name loc_id;
    f32 delay;
} DeUiTooltip;
/** Scroll offsets are physical pixels. Values are clamped to current content bounds. */
DE_API void de_ui_scroll_offset(de_ui *ui, de_entity container, de_vec2 offset);
/** Reveal a child within its scroll container, clamping the resulting offset. */
DE_API void de_ui_scroll_to(de_ui *ui, de_entity container, de_entity child);
typedef struct DeUiFocusable {
    i32 tab_index;
    de_entity up, down, left, right;
} DeUiFocusable; /* null = spatial */
/* Binds a widget property to a reflected field on another entity, e.g. "DeHealth.current". */
typedef enum de_ui_binding_mode { DE_UI_BIND_ONE_WAY, DE_UI_BIND_TWO_WAY } de_ui_binding_mode;
/** Active tint/opacity bindings take precedence over stylesheet state/theme values.
 * Text tint controls the resolved text color; unchanged sources do not trigger writes. */
typedef struct DeUiBinding {
    de_entity source;
    char path[64];
    char property[32];
    de_ui_binding_mode mode; /**< Zero: source to widget; TWO_WAY also accepts CHANGED. */
    char format[32];         /**< Optional S28 inline message pattern, with argument `value`. */
} DeUiBinding;
/** DENG-1220: how a world panel turns to the camera. The vertex stage replaces the panel's
 * rotation each frame; position and scale stay. Pointer hits and picks use the same pose. */
typedef enum de_ui_billboard {
    DE_UI_BILLBOARD_NONE,      /**< Default: the panel keeps the rotation of its transform. */
    DE_UI_BILLBOARD_SPHERICAL, /**< The panel is parallel to the view plane (camera right and up). */
    DE_UI_BILLBOARD_AXIS_Y     /**< The panel turns about its own +Y axis (its authored up) to face
                                    the camera; its up does not tilt. */
} de_ui_billboard;
/* Renders this UI subtree into the 3D world as a panel. */
typedef struct DeUiWorldPanel {
    de_vec2 size_m;
    f32 pixels_per_meter;
    bool lit, depth_test;
    u8 billboard; /**< A de_ui_billboard; any other value counts as NONE. */
    /** DENG-1304: draw layer among the transparent forward items (meshes, sprites, panels).
     * Lower layers draw first, whatever their depth; equal layers sort back to front. 0 is the
     * default layer; a sprite uses DeSprite.layer. */
    i16 layer;
    /** DENG-1346: as DeMeshRenderer.sort_key (clamped to +-1023): orders the panel among
     * transparent items of one layer and moves it nearer by key x 2^-13 of its distance, so a
     * panel keyed above a keyed stack draws over it. 0: unchanged. */
    i16 sort_key;
} DeUiWorldPanel;

/** One UI node under an editor pick point (DENG-779). */
typedef struct de_ui_pick_hit {
    de_entity entity; /**< the UI node */
    de_entity root;   /**< its UI root: a screen root or a DeUiWorldPanel root */
    de_vec4 rect;     /**< its DeUiNode.computed_rect, in the root's pixels */
    u32 depth;        /**< levels below `root`; 0 is the root itself */
} de_ui_pick_hit;
/**
 * Editor hit test (DENG-779): every UI node under `point`, topmost first, so that a click in an
 * editor viewport can select one and Alt-click can step down the stack.
 * - `root` null: the screen UI, every UI root that is not a DeUiWorldPanel. `point` is in
 *   viewport pixels, the space of DeUiNode.computed_rect.
 * - `root` a UI root (a UI node with no UI parent): only its subtree. For a world panel, `point`
 *   is in the panel's pixels, (0, 0) at its top-left, as de_ui_pick_ray reports it.
 * The order is the draw order reversed: later roots, then popups, then higher z_order, then later
 * in tree order come first. A node is hit when its display is not DE_UI_NONE, its rect has an area
 * and holds the point, and the clip rects of its clipping ancestors (and, for a screen root, the
 * viewport) hold it. Unlike pointer routing, every UI node can be hit, also one that is disabled,
 * is not a widget or draws nothing, and no renderer is needed. The rects are those of the last
 * layout. `*count` gets the number of hits; the first `capacity` go to `out`. Main thread,
 * outside a running schedule.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui` or `count`, `out` NULL with a capacity, a
 *         non-finite point, or `ui` not attached) or DE_ERR_NOT_FOUND (`root` is not a live UI
 *         root).
 */
DE_API de_result de_ui_pick(de_ui *ui, de_entity root, de_vec2 point, de_ui_pick_hit *out,
                            u32 capacity, u32 *count);
/** The world panel an editor ray hit (DENG-779). */
typedef struct de_ui_panel_pick {
    de_entity panel; /**< the DeUiWorldPanel root; null: no panel was hit */
    de_vec2 pixel;   /**< the hit in the panel's pixels, (0, 0) at its top-left */
    f32 distance;    /**< along the ray, in units of `direction` */
} de_ui_panel_pick;
/**
 * Editor world-panel pick (DENG-779): the nearest DeUiWorldPanel root that the ray from `origin`
 * along `direction` (world space; for example the editor camera's ray through a viewport pixel)
 * hits inside its extent, from either side, then de_ui_pick on that panel at the hit pixel.
 * Panels with no DeGlobalTransform are skipped. When no panel is hit, `*count` is 0 and
 * `panel->panel` is null. `panel` is optional. Main thread, outside a running schedule.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui` or `count`, `out` NULL with a capacity, a
 *         non-finite origin or direction, a zero direction, or `ui` not attached).
 */
DE_API de_result de_ui_pick_ray(de_ui *ui, de_dvec3 origin, de_vec3 direction,
                                de_ui_panel_pick *panel, de_ui_pick_hit *out, u32 capacity,
                                u32 *count);
/**
 * The world-space corners of a UI node on a world panel, for the editor's selection outline and
 * handles (DENG-779): its computed_rect's top-left, top-right, bottom-right and bottom-left,
 * placed through its panel's DeGlobalTransform as the panel is drawn. `panel` (optional) gets
 * the panel root. Main thread, outside a running schedule.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui` or `corners`, or `ui` not attached) or
 *         DE_ERR_NOT_FOUND (`node` is not a live UI node, or its root is not a world panel with a
 *         valid size and a DeGlobalTransform).
 */
DE_API de_result de_ui_node_world_corners(de_ui *ui, de_entity node, de_dvec3 corners[4],
                                          de_entity *panel);

typedef enum de_ui_event_kind {
    DE_UI_EV_CLICK,
    DE_UI_EV_CHANGED,
    DE_UI_EV_SUBMIT,
    DE_UI_EV_FOCUS,
    DE_UI_EV_BLUR,
    DE_UI_EV_HOVER,
    DE_UI_EV_BIND_ITEM, /**< target is pooled row, value is the newly visible item index. */
    /** target is a DeUiColorPicker whose eyedropper was pressed. Answer with
     * de_ui_color_picker_sample(). */
    DE_UI_EV_EYEDROPPER,
    /** target is a DeUiDataGrid whose sortable header was clicked: action = the column id,
     * value = the column index. The app sorts its rows, then writes sort_column and sort. */
    DE_UI_EV_SORT,
    /** target is a DeUiDataGrid whose selection or cursor changed: value = the cursor row. */
    DE_UI_EV_SELECT,
    /** target is a DeUiContextMenu owner whose item was chosen: action = the item's loc id,
     * value = the item index (DENG-934). */
    DE_UI_EV_MENU_SELECT,
    /** target is a DeUiModalSheet that closed by Escape or a scrim tap (DENG-934). */
    DE_UI_EV_DISMISS,
    /** target is a text input whose DeUiAutocomplete suggestion was accepted: value = the
     * suggestion index. A CHANGED event follows (DENG-934). */
    DE_UI_EV_COMPLETE,
    /** target is a DeUiFloatingPanel that the player moved, docked or collapsed: value = its
     * de_ui_dock bits, plus 16 when collapsed. Read the full state with
     * de_ui_floating_panel_get() (DENG-1153). */
    DE_UI_EV_PANEL_RECT
} de_ui_event_kind;
typedef struct de_ui_event {
    de_ui_event_kind kind;
    de_entity target;
    de_name action;
    f32 value;
} de_ui_event;

/* ---------- Colour conversion and picker (DENG-931) ----------
 * A packed colour is 0xRRGGBBAA: sRGB-encoded 8-bit channels with straight (not premultiplied)
 * alpha, the form a stylesheet hex value uses. All conversions are pure, thread-safe and
 * allocation-free. Round trips are exact (PFL-R86.AC3):
 *   de_ui_hsv_to_rgba(de_ui_rgba_to_hsv(c), c & 0xFF) == c for every 8-bit RGBA value, and
 *   de_ui_color_from_hex() of de_ui_color_to_hex(c, true) gives c back. */
/** Bytes a hex buffer needs: "#RRGGBBAA" and the NUL terminator. */
#define DE_UI_HEX_MAX 10u
/** h in degrees [0, 360); s and v in [0, 1]. Grey has s == 0 and h == 0; black has v == 0. */
typedef struct de_ui_hsv {
    f32 h, s, v;
} de_ui_hsv;
DE_API de_ui_hsv de_ui_rgba_to_hsv(u32 rgba);
/** h wraps modulo 360; s and v clamp to [0, 1]; NaN components count as 0. Channels round to the
 * nearest 8-bit value. */
DE_API u32 de_ui_hsv_to_rgba(de_ui_hsv hsv, u8 alpha);
/** Write canonical upper-case "#RRGGBB", or "#RRGGBBAA" when `alpha` is true, and a NUL into
 * `out` (at least DE_UI_HEX_MAX bytes). @return the length without the NUL: 7 or 9. */
DE_API u32 de_ui_color_to_hex(u32 rgba, bool alpha, char *out);
/** Parse an optional '#' and 3 (RGB), 4 (RGBA), 6 (RRGGBB) or 8 (RRGGBBAA) hex digits in any
 * case, with surrounding ASCII white space allowed. Short forms repeat each digit; a missing
 * alpha is 0xFF. @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `rgba`) or DE_ERR_PARSE;
 * `*rgba` is written only on DE_OK. */
DE_API de_result de_ui_color_from_hex(de_str text, u32 *rgba);
/** The linear float colour that UI fills and DeUiStyle use (the stylesheet's sRGB decode). */
DE_API de_vec4 de_ui_color_linear(u32 rgba);

#define DE_UI_COLOR_SWATCH_MAX 16u
/** Colour picker widget: a saturation/value area, a hue strip, a preview, a hex field, an
 * optional alpha field (0-255), an optional eyedropper button and a swatch row. The picker
 * spawns and owns these parts as children; give the root a DeUiNode (and a DeUiText for the
 * fields' font). `rgba` is authoritative: writing it re-derives hue/saturation/value, keeping
 * hue (and saturation) where the colour has none. Writing only hue/saturation/value applies
 * them. Every user change sends DE_UI_EV_CHANGED with target = the picker and value =
 * (f32)(rgba >> 8), which is exact. Mouse, touch (pointer emulation) and pen drive the area and
 * the hue strip by drag; a cancelled drag restores the colour it started from. */
typedef struct DeUiColorPicker {
    u32 rgba;
    f32 hue, saturation, value;
    u32 swatches[DE_UI_COLOR_SWATCH_MAX];
    u32 swatch_count;
    bool alpha;      /**< Show the alpha field. Hidden alpha is still kept in `rgba`. */
    bool eyedropper; /**< Show the eyedropper button. */
} DeUiColorPicker;
/** Answer a DE_UI_EV_EYEDROPPER request. `rgba` (its alpha is ignored; the picker keeps its own)
 * is the colour the host sampled, or NULL when sampling was cancelled. Sends CHANGED when the
 * colour changes. The engine itself never captures the screen. Main thread.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL `ui`, or `picker` is not a live colour picker) or
 *         DE_ERR_BUSY (the picker has no eyedropper request pending). */
DE_API de_result de_ui_color_picker_sample(de_ui *ui, de_entity picker, const u32 *rgba);
/** True while `picker` waits for de_ui_color_picker_sample(). */
DE_API bool de_ui_color_picker_sampling(const de_ui *ui, de_entity picker);

/* ---------- Data grid (DENG-933) ----------
 * A virtualized table: a frozen header row and a body that builds only the visible rows (plus
 * two), so the per-frame cost depends on the viewport, not on row_count (PFL-R86.AC1). The grid
 * owns no data. The app gives it a de_ui_data_grid_source that writes the text of one cell on
 * request and accepts or rejects edits. The app also sorts: a header click sends DE_UI_EV_SORT
 * and the grid only shows the sort_column and sort that the app writes back.
 *
 * Rows and columns are display indices (0 .. row_count - 1, 0 .. column_count - 1). After the
 * app sorts or filters, it calls de_ui_data_grid_clear_selection() or selects again, and
 * de_ui_data_grid_invalidate() so the visible cells are read again.
 *
 * Input. Mouse, pen and touch use the shared pointer route (de_ui_pointer_inject() for a host
 * touch or pen source):
 * - Press on a cell: move the cursor there and focus the grid. With DE_UI_GRID_SELECT_ROWS the
 *   row is selected. With DE_UI_GRID_SELECT_MULTI, Shift selects the range from the anchor row
 *   and Ctrl or Cmd toggles the row (Ctrl+Shift adds the range). A mouse or pen drag selects the
 *   range from the press row. A second press on the same cell within 0.45 s starts editing
 *   when it is released.
 * - Touch: a drag scrolls the body (and, in a wide grid, the columns); a tap selects like a
 *   press. With touch_toggle (a "select" mode on a tablet) a tap toggles the row instead, and a
 *   double tap does not edit.
 * - Header click: a DE_UI_GRID_COLUMN_SORTABLE column sends DE_UI_EV_SORT. With
 *   DE_UI_GRID_SELECT_COLUMNS the click selects the column (Shift: range, Ctrl or Cmd: toggle);
 *   a sortable column then sorts only from the right 24 px of its header cell.
 * Keyboard, while the grid has focus: arrows, Page Up and Page Down move the cursor; Home and End
 * go to the first and last column, and with Ctrl or Cmd to the first and last row. Shift extends
 * the row range. Space toggles the cursor row, Shift+Space selects it, Ctrl+Space selects the
 * cursor column. Ctrl+A (or Cmd+A) selects all rows. Return or F2 edits the cursor cell. Keys do
 * not auto-repeat. In the editor, Return commits and Escape cancels. Moving focus away, opening
 * another editor, or scrolling the edited row out of view also commits; a value the source
 * rejects then is discarded.
 *
 * Horizontal scroll (DENG-963). When the columns are wider than the body, the header and the
 * rows scroll sideways together and a 10 px scrollbar appears under the body. A horizontal
 * wheel or trackpad swipe, or Shift with a vertical wheel, scrolls the columns while the pointer
 * is over the grid. Drag the thumb, or press the track to page by one view. Moving the cursor
 * (keys or de_ui_data_grid_set_cursor()) scrolls its column into view. In an RTL grid the first
 * column is at the right and the scroll mirrors. When the columns fit, there is no scrollbar and
 * the grid is unchanged.
 *
 * Selection is row ranges (at most DE_UI_GRID_RANGE_MAX disjoint ranges) or a column set; the
 * two are exclusive. The grid sends DE_UI_EV_SELECT when user input or a select call changes
 * the selection, or when user input moves the cursor. An accepted edit sends
 * DE_UI_EV_CHANGED with target = the grid, action = the column id, value = the row. No call
 * allocates. Call the functions below on the main thread, outside a running schedule. */
#define DE_UI_GRID_COLUMN_MAX 32u
#define DE_UI_GRID_RANGE_MAX 128u
/** Bytes of one cell's text, NUL included. Longer text is cut at a UTF-8 boundary. */
#define DE_UI_GRID_CELL_TEXT_MAX 256u
typedef enum de_ui_grid_column_flags {
    DE_UI_GRID_COLUMN_SORTABLE = 1u << 0, /**< A header click sends DE_UI_EV_SORT. */
    DE_UI_GRID_COLUMN_EDITABLE = 1u << 1  /**< Cells edit in place (needs a commit callback). */
} de_ui_grid_column_flags;
typedef enum de_ui_grid_select_flags {
    DE_UI_GRID_SELECT_ROWS = 1u << 0,    /**< Pressing a cell selects its row. */
    DE_UI_GRID_SELECT_COLUMNS = 1u << 1, /**< Clicking a header selects its column. */
    DE_UI_GRID_SELECT_MULTI = 1u << 2    /**< Ranges and toggles; otherwise one row or column. */
} de_ui_grid_select_flags;
typedef enum de_ui_grid_sort {
    DE_UI_GRID_SORT_NONE,
    DE_UI_GRID_SORT_ASCENDING,
    DE_UI_GRID_SORT_DESCENDING
} de_ui_grid_sort;
/** Flags a source cell callback returns. */
typedef enum de_ui_grid_cell_flags {
    DE_UI_GRID_CELL_ERROR = 1u << 0 /**< Draw the cell with an error border (invalid value). */
} de_ui_grid_cell_flags;
/** Data grid widget. Give the root a DeUiNode with a size (and a DeUiText for the cells' font).
 * The grid spawns and owns its header, body, row and cell nodes as children. Column i is
 * described by column_ids[i] (sent back in events), column_titles[i] (a localization id; the
 * header shows its translation, else the source's header text, else the id's string; an id with
 * no translation counts as missing, so the header never shows "[[id]]", DENG-1350),
 * column_widths[i] (reference pixels; 0 shares the free width) and column_flags[i]. */
typedef struct DeUiDataGrid {
    u32 row_count;
    f32 row_height;    /**< Reference pixels; 0 means 28. */
    f32 header_height; /**< Reference pixels; 0 means row_height. */
    de_name column_ids[DE_UI_GRID_COLUMN_MAX];
    de_name column_titles[DE_UI_GRID_COLUMN_MAX];
    f32 column_widths[DE_UI_GRID_COLUMN_MAX];
    u32 column_flags[DE_UI_GRID_COLUMN_MAX]; /**< de_ui_grid_column_flags */
    u32 column_count;                        /**< At most DE_UI_GRID_COLUMN_MAX. */
    u32 sort_column;                         /**< Shown with `sort`; the app sorts. */
    u32 sort;                                /**< de_ui_grid_sort */
    u32 select;                              /**< de_ui_grid_select_flags */
    bool read_only;                          /**< No cell edits, whatever the columns say. */
    bool touch_toggle;                       /**< A touch tap toggles its row (needs MULTI). */
    /** Wrap cell text and size each row to its tallest cell (DENG-1381). Default false: every row
     * is row_height tall and a long cell is clipped, exactly as before. When true, each cell
     * wraps at its column width less 6 px of padding on each side, and a row is as tall as its
     * tallest wrapped cell plus 4 px above and below, but never shorter than row_height. Rows
     * are measured with de_ui_measure_text, so the UI needs a text system (de_ui_desc.text);
     * without one, or before the first layout, rows stay row_height tall.
     *
     * Cost. The grid must read every cell of every row to size the rows, not only the visible
     * ones, so the source cell callback runs for all row_count x column_count cells. It does so
     * again only when the data changes (de_ui_data_grid_invalidate(), set_source, an edit), the
     * column widths or the wrap width change, row_count changes, or the font or UI scale
     * changes - never per frame. Row offsets are kept as a prefix sum, so scrolling, picking
     * and scroll-to-row cost O(log row_count). The body still builds only the visible rows. */
    bool wrap_cells;
} DeUiDataGrid;
typedef struct de_ui_data_grid_source {
    /** Write the text of (row, column) as a NUL-terminated string of at most `capacity` bytes
     * (DE_UI_GRID_CELL_TEXT_MAX). @return de_ui_grid_cell_flags. Called only for visible cells,
     * and again only after a rebind or de_ui_data_grid_invalidate(). */
    u32 (*cell)(void *user, u32 row, u32 column, char *text, u32 capacity);
    /** Optional header text for `column` when its title has no translation. */
    void (*header)(void *user, u32 column, char *text, u32 capacity);
    /** Accept an edit of (row, column). Return DE_OK to accept; any other result rejects it. On
     * Return the editor then stays open with an error border; on a blur the text is discarded.
     * NULL makes every cell read-only. */
    de_result (*commit)(void *user, u32 row, u32 column, de_str text);
    void *user;
} de_ui_data_grid_source;
typedef struct de_ui_data_grid_cell {
    u32 row, column;
} de_ui_data_grid_cell;
typedef struct de_ui_data_grid_range {
    u32 first, count;
} de_ui_data_grid_range;
typedef enum de_ui_grid_select_op {
    DE_UI_GRID_SET,    /**< Replace the selection with the range. */
    DE_UI_GRID_ADD,    /**< Add the range. */
    DE_UI_GRID_REMOVE, /**< Remove the range. */
    DE_UI_GRID_TOGGLE  /**< Toggle each index of the range. */
} de_ui_grid_select_op;
/** Set the data source (copied; `user` is borrowed). NULL clears it and the cells show empty.
 * The visible cells are read again in the next frame.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT (NULL `ui`, or `grid` is not a live DeUiDataGrid). */
DE_API de_result de_ui_data_grid_set_source(de_ui *ui, de_entity grid,
                                            const de_ui_data_grid_source *source);
/** Read the visible cells and headers again in the next frame (after the data changed). */
DE_API void de_ui_data_grid_invalidate(de_ui *ui, de_entity grid);
/** The cursor cell. @return false (and `*out` zeroed) when `grid` has no rows or columns. */
DE_API bool de_ui_data_grid_cursor(const de_ui *ui, de_entity grid, de_ui_data_grid_cell *out);
/** Move the cursor (clamped to the grid) and scroll it into view. Does not change the selection.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_ui_data_grid_set_cursor(de_ui *ui, de_entity grid, de_ui_data_grid_cell cell);
/** Change the row selection by `count` rows from `first` (clamped to row_count). A row change
 * clears the column selection. Sends DE_UI_EV_SELECT when the selection changes.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT, or DE_ERR_OUT_OF_MEMORY when the result would need
 *         more than DE_UI_GRID_RANGE_MAX ranges (the selection is then unchanged). */
DE_API de_result de_ui_data_grid_select_rows(de_ui *ui, de_entity grid, u32 first, u32 count,
                                             de_ui_grid_select_op op);
/** Change the column selection, like de_ui_data_grid_select_rows(). Clears the row selection.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT. */
DE_API de_result de_ui_data_grid_select_columns(de_ui *ui, de_entity grid, u32 first, u32 count,
                                                de_ui_grid_select_op op);
DE_API void de_ui_data_grid_clear_selection(de_ui *ui, de_entity grid);
DE_API bool de_ui_data_grid_row_selected(const de_ui *ui, de_entity grid, u32 row);
DE_API bool de_ui_data_grid_column_selected(const de_ui *ui, de_entity grid, u32 column);
/** Number of selected rows. */
DE_API u32 de_ui_data_grid_selected_row_count(const de_ui *ui, de_entity grid);
/** Copy up to `capacity` selected row ranges, in ascending order, into `out` (may be NULL).
 * @return the total number of ranges. */
DE_API u32 de_ui_data_grid_selected_ranges(const de_ui *ui, de_entity grid,
                                           de_ui_data_grid_range *out, u32 capacity);
/** The selected columns as a bit set (bit i is column i). */
DE_API u32 de_ui_data_grid_selected_columns(const de_ui *ui, de_entity grid);
/** Open the in-place editor on `cell`: move the cursor there, scroll it into view, and focus a
 * text field seeded with the cell text in the next frame.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (not a live grid, or the cell is out of range) or
 *         DE_ERR_UNSUPPORTED (read-only grid, column not editable, or no commit callback). */
DE_API de_result de_ui_data_grid_begin_edit(de_ui *ui, de_entity grid, de_ui_data_grid_cell cell);
/** True while an editor is open or pending; `out` (optional) gets its cell. */
DE_API bool de_ui_data_grid_editing(const de_ui *ui, de_entity grid, de_ui_data_grid_cell *out);
/** Close the editor without committing. */
DE_API void de_ui_data_grid_cancel_edit(de_ui *ui, de_entity grid);
/** The height of `row` in reference pixels, as the grid last measured it: row_height for every
 * row unless DeUiDataGrid.wrap_cells is set and the grid has measured its rows (after a frame
 * with a text system). A row past row_count, or a grid that is not live, answers 0. */
DE_API f32 de_ui_data_grid_row_height(const de_ui *ui, de_entity grid, u32 row);
/** The sort a click on `column` asks for: ascending, or descending when `column` is already
 * sorted ascending. A helper for a DE_UI_EV_SORT handler. */
DE_API de_ui_grid_sort de_ui_data_grid_next_sort(const DeUiDataGrid *grid, u32 column);

/* ---------- Node graph (DENG-932) ----------
 * A canvas for node-graph editors (PFL-R86): it pans, zooms, draws nodes, ports and bezier edges,
 * hit-tests them, and turns mouse, touch and pen input into edits (PFL-R85.AC1). The app owns
 * the graph. It gives the canvas a de_ui_node_graph_source that reports nodes and edges by index,
 * and it applies each de_ui_graph_edit the canvas sends (it moves, connects, disconnects,
 * selects or deletes). The canvas holds no copy of the graph. It reads the source every frame,
 * draws only what is inside its rect, and stores only the view (pan and zoom) in DeUiNodeGraph.
 *
 * Coordinates. Graph units are reference pixels at zoom 1. A graph point g is drawn at
 *   physical = rect.xy + (g - pan) * zoom * ui scale,
 * where rect is the canvas DeUiNode computed_rect. de_ui_node_graph_to_screen() and
 * de_ui_node_graph_from_screen() do this mapping. A node is a rect at `position` (its top-left)
 * with `width` (0 means 160) and a height of a 24-unit header, 20 units for each port row and an
 * 8-unit footer. Inputs are on the left edge and outputs on the right edge, one per row.
 *
 * Input (mouse and pen through the shared pointer route; touch through de_input touch pointer
 * emulation or de_ui_pointer_inject()):
 * - Press on a node: select it (Shift adds, Ctrl or Cmd toggles; a press on a selected node keeps
 *   the selection so a drag moves all of it). Drag: MOVE edits for the selected nodes.
 * - Drag from an output port, or from an input port with no edge: a wire follows the pointer and
 *   shows if the port under it can connect (green) or not (red). Release on a valid port: CONNECT.
 *   Release elsewhere: DROP_WIRE (an app can open a node menu there). Drag from a connected input
 *   port: DISCONNECT that edge and carry its wire from the output end.
 * - Press on an edge: select it. Press on empty space: mouse and pen draw a marquee that selects
 *   the nodes it touches (Shift adds, Ctrl or Cmd toggles); a click without a drag clears the
 *   selection. A one-finger touch drag on empty space pans instead (or draws the marquee with
 *   DE_UI_GRAPH_TOUCH_MARQUEE). Space+drag, middle-button drag and right-button drag also pan.
 * - Two fingers: pinch zooms about their midpoint and the midpoint pans (the graph point under
 *   the fingers stays under them). It cancels a node move or a wire in progress.
 * - Wheel zooms about the pointer (DE_UI_GRAPH_WHEEL_PANS: the wheel pans and Ctrl or Cmd+wheel
 *   zooms, for trackpads).
 * - Double click or double tap: ACTIVATE. Right click, or a 0.5 s touch hold that does not move:
 *   CONTEXT. With DE_UI_GRAPH_TOUCH_TOGGLE a tap toggles a node instead of selecting only it.
 * - Keys while the canvas has focus: Delete or Backspace sends DELETE for the selection, Ctrl+A
 *   (Cmd+A) selects every node, Escape cancels a drag.
 * Touch uses larger hit radii for ports and edges than mouse and pen. A touch on a port, node or
 * edge does the same edit as the mouse, so every edit is reachable by touch and by mouse.
 *
 * Drawing is solid quads and anti-aliased line segments, culled to the canvas rect. The canvas
 * shows less detail when zoomed out (no ports or titles under zoom 0.4, plain node rects under
 * 0.2) and it keeps under DE_UI_GRAPH_QUAD_BUDGET quads per frame. Edges get two thirds of the
 * budget, so a very dense graph drops edges before nodes (stats.truncated is then set). Titles are DeUiText children
 * (at most DE_UI_GRAPH_LABEL_MAX, for the visible nodes) that use the canvas DeUiText style.
 * Call the functions below on the main thread, outside a running schedule. No call allocates,
 * except that edits for large selections grow one scratch array. */
#define DE_UI_GRAPH_NONE 0xFFFFFFFFu
#define DE_UI_GRAPH_LABEL_MAX 128u
#define DE_UI_GRAPH_QUAD_BUDGET 24000u
typedef enum de_ui_graph_flags {
    DE_UI_GRAPH_READ_ONLY = 1u << 0,     /**< Pan, zoom and select only: no move or wiring. */
    DE_UI_GRAPH_WHEEL_PANS = 1u << 1,    /**< The wheel pans; Ctrl or Cmd+wheel zooms. */
    DE_UI_GRAPH_TOUCH_MARQUEE = 1u << 2, /**< A one-finger drag on empty space draws a marquee. */
    DE_UI_GRAPH_TOUCH_TOGGLE = 1u << 3,  /**< A touch tap toggles a node (a tablet select mode). */
    DE_UI_GRAPH_NO_GRID = 1u << 4        /**< No background grid. */
} de_ui_graph_flags;
/** Node graph canvas. Give it a DeUiNode with a size, and a DeUiText for the title font. The
 * canvas writes pan and zoom when the user pans or zooms; the app may write them too. */
typedef struct DeUiNodeGraph {
    de_vec2 pan;        /**< The graph point at the top-left of the canvas. */
    f32 zoom;           /**< 0 means 1. Kept in [min_zoom, max_zoom]. */
    f32 min_zoom;       /**< 0 means 0.1. */
    f32 max_zoom;       /**< 0 means 4. */
    f32 grid_spacing;   /**< Graph units between grid lines; 0 means 32. */
    u32 flags;          /**< de_ui_graph_flags */
} DeUiNodeGraph;
typedef enum de_ui_graph_node_flags {
    DE_UI_GRAPH_NODE_SELECTED = 1u << 0, /**< Drawn selected; drags move it. */
    DE_UI_GRAPH_NODE_ERROR = 1u << 1     /**< Drawn with an error border. */
} de_ui_graph_node_flags;
typedef enum de_ui_graph_edge_flags {
    DE_UI_GRAPH_EDGE_SELECTED = 1u << 0
} de_ui_graph_edge_flags;
typedef struct de_ui_graph_node {
    de_vec2 position; /**< Top-left, graph units. */
    f32 width;        /**< Graph units; 0 means 160. */
    u32 inputs, outputs;
    de_vec4 color;    /**< Header colour; zero alpha uses the default. */
    u32 flags;        /**< de_ui_graph_node_flags */
} de_ui_graph_node;
/** An edge from output port `from_port` of `from_node` to input port `to_port` of `to_node`. */
typedef struct de_ui_graph_edge {
    u32 from_node, from_port, to_node, to_port;
    de_vec4 color; /**< Zero alpha uses the default. */
    u32 flags;     /**< de_ui_graph_edge_flags */
} de_ui_graph_edge;
typedef enum de_ui_graph_hit_kind {
    DE_UI_GRAPH_HIT_NONE,
    DE_UI_GRAPH_HIT_NODE,
    DE_UI_GRAPH_HIT_INPUT,  /**< Input port `port` of `node`. */
    DE_UI_GRAPH_HIT_OUTPUT, /**< Output port `port` of `node`. */
    DE_UI_GRAPH_HIT_EDGE
} de_ui_graph_hit_kind;
typedef struct de_ui_graph_hit {
    u32 kind; /**< de_ui_graph_hit_kind */
    u32 node, port, edge; /**< DE_UI_GRAPH_NONE when they do not apply. */
} de_ui_graph_hit;
typedef enum de_ui_graph_edit_kind {
    DE_UI_GRAPH_EDIT_SELECT,     /**< Change the selection by `op` with nodes and edges. */
    DE_UI_GRAPH_EDIT_MOVE,       /**< Move `nodes` by `delta` (`phase` tells the drag stage). */
    DE_UI_GRAPH_EDIT_CONNECT,    /**< Add `edge` (can_connect accepted it). */
    DE_UI_GRAPH_EDIT_DISCONNECT, /**< Remove edge `edges[0]` (also in `edge`). */
    DE_UI_GRAPH_EDIT_DELETE,     /**< Delete `nodes` and `edges` (the selection). */
    DE_UI_GRAPH_EDIT_DROP_WIRE,  /**< A wire from `edge`'s output (or input) side was released
                                      on no valid port at `position`. */
    DE_UI_GRAPH_EDIT_CONTEXT,    /**< Right click or touch hold on `hit` at `position`. */
    DE_UI_GRAPH_EDIT_ACTIVATE    /**< Double click or double tap on `hit` at `position`. */
} de_ui_graph_edit_kind;
typedef enum de_ui_graph_select_op {
    DE_UI_GRAPH_SELECT_SET,    /**< Select exactly these (none: clear the selection). */
    DE_UI_GRAPH_SELECT_ADD,
    DE_UI_GRAPH_SELECT_TOGGLE
} de_ui_graph_select_op;
typedef enum de_ui_graph_move_phase {
    DE_UI_GRAPH_MOVE_BEGIN,  /**< The drag passed the slop; delta is the first step. */
    DE_UI_GRAPH_MOVE_UPDATE,
    DE_UI_GRAPH_MOVE_END,    /**< Release; delta is zero. Commit the move (one undo step). */
    DE_UI_GRAPH_MOVE_CANCEL  /**< Escape, pinch or a lost pointer: move the nodes back by -total. */
} de_ui_graph_move_phase;
/** One edit. Arrays are borrowed for the length of the callback. */
typedef struct de_ui_graph_edit {
    u32 kind;  /**< de_ui_graph_edit_kind */
    u32 op;    /**< SELECT: de_ui_graph_select_op */
    u32 phase; /**< MOVE: de_ui_graph_move_phase */
    const u32 *nodes;
    u32 node_count;
    const u32 *edges;
    u32 edge_count;
    de_ui_graph_edge edge; /**< CONNECT, DISCONNECT, DROP_WIRE (the free end is DE_UI_GRAPH_NONE) */
    de_vec2 delta;         /**< MOVE: graph units since the previous MOVE edit. */
    de_vec2 total;         /**< MOVE: graph units since BEGIN. */
    de_vec2 position;      /**< Graph point of the pointer (DROP_WIRE, CONTEXT, ACTIVATE). */
    de_ui_graph_hit hit;   /**< What was under the pointer (CONTEXT, ACTIVATE). */
    bool touch;            /**< The edit came from a touch. */
} de_ui_graph_edit;
typedef struct de_ui_node_graph_source {
    u32 (*node_count)(void *user);
    /** Describe node `index` (0 .. node_count - 1). Later nodes draw on top of earlier ones. */
    void (*node)(void *user, u32 index, de_ui_graph_node *out);
    u32 (*edge_count)(void *user); /**< Optional: NULL means no edges. */
    void (*edge)(void *user, u32 index, de_ui_graph_edge *out);
    /** Optional: write the title of node `index` (NUL-terminated, at most `capacity` bytes). It is
     * read when a title label is bound to the node and after de_ui_node_graph_invalidate(). */
    void (*title)(void *user, u32 index, char *text, u32 capacity);
    /** Optional: can the proposed edge be added? NULL accepts any output to input of another
     * node. Called while a wire is over a port, so keep it cheap. */
    bool (*can_connect)(void *user, const de_ui_graph_edge *edge);
    /** Optional: apply an edit. Called inside the UI frame; do not destroy the canvas here. */
    void (*edit)(void *user, const de_ui_graph_edit *edit);
    void *user;
} de_ui_node_graph_source;
/** Counts from the last drawn frame (for tests and tools). */
typedef struct de_ui_node_graph_stats {
    u32 visible_nodes, visible_edges, quads, labels;
    bool truncated; /**< The quad budget cut the frame short. */
} de_ui_node_graph_stats;
/** Set the source (copied; `user` is borrowed). NULL clears it. @return DE_OK or
 * DE_ERR_INVALID_ARGUMENT (NULL `ui`, or `graph` is not a live DeUiNodeGraph). */
DE_API de_result de_ui_node_graph_set_source(de_ui *ui, de_entity graph,
                                             const de_ui_node_graph_source *source);
/** Read the titles again in the next frame. */
DE_API void de_ui_node_graph_invalidate(de_ui *ui, de_entity graph);
/** Map a graph point to physical pixels, and back (see the mapping above). */
DE_API de_vec2 de_ui_node_graph_to_screen(const de_ui *ui, de_entity graph, de_vec2 point);
DE_API de_vec2 de_ui_node_graph_from_screen(const de_ui *ui, de_entity graph, de_vec2 physical);
/** Set the zoom (clamped) and keep the graph point under `physical` where it is. */
DE_API void de_ui_node_graph_zoom_at(de_ui *ui, de_entity graph, de_vec2 physical, f32 zoom);
/** Pan and zoom so that every node fits in the canvas with `margin` reference pixels around it.
 * The zoom is not raised above 1. Does nothing without nodes. */
DE_API void de_ui_node_graph_fit(de_ui *ui, de_entity graph, f32 margin);
/** Graph-unit rect (x, y, w, h) of `node`, and the graph point of one of its ports. */
DE_API de_vec4 de_ui_node_graph_node_rect(const de_ui_graph_node *node);
DE_API de_vec2 de_ui_node_graph_port_position(const de_ui_graph_node *node, bool output, u32 port);
/** What is under `physical`. Ports win over nodes, nodes over edges; later nodes over earlier.
 * `touch` uses the larger touch hit radii. */
DE_API de_ui_graph_hit de_ui_node_graph_hit_test(de_ui *ui, de_entity graph, de_vec2 physical,
                                                 bool touch);
/** Send DELETE for the selected nodes and edges (for a touch toolbar). @return the number of
 * selected items (0: nothing was sent). */
DE_API u32 de_ui_node_graph_delete_selection(de_ui *ui, de_entity graph);
/** True while a wire is dragged; `from` (optional) gets its fixed end and `valid` (optional) is
 * true when it is over a port it can connect to. */
DE_API bool de_ui_node_graph_wiring(const de_ui *ui, de_entity graph, de_ui_graph_hit *from,
                                    bool *valid);
DE_API de_ui_node_graph_stats de_ui_node_graph_last_stats(const de_ui *ui, de_entity graph);

/* ---------- Forms: validation, context menu, sheet, autocomplete (DENG-934) ----------
 * Four form pieces built on the popup and focus systems. All are headless-testable: they read
 * the shared pointer route (mouse, touch and injected pointers) and the focus system.
 */

/** Validation state of a form field. */
typedef enum de_ui_validation {
    DE_UI_VALIDATION_NONE,    /**< no state: no border, no message */
    DE_UI_VALIDATION_VALID,   /**< green border; the message, if any, is shown */
    DE_UI_VALIDATION_WARNING, /**< amber border and message */
    DE_UI_VALIDATION_ERROR    /**< red border and message */
} de_ui_validation;

/** A form field. Put it on the field's container (for example a column that holds a label and a
 * text input). The UI adds one inline message text node as the container's last child. It shows
 * `message` (a loc id) when the state is not NONE and the message is set, else it is hidden.
 * The message node has the style class "ui_field_valid", "ui_field_warning" or
 * "ui_field_error". The UI draws a state border around `control` (the container when `control`
 * is null). The border colour is green, amber or red; a sheet changes it with the border_color of
 * "panel.ui_field_mark_valid", "panel.ui_field_mark_warning" or "panel.ui_field_mark_error"
 * (DENG-1351). For an error text built at run time use de_ui_form_field_set_text(). The app runs
 * the validation itself and writes the result here or with
 * de_ui_form_field_set(). */
typedef struct DeUiFormField {
    u32 state;          /**< de_ui_validation */
    de_name message;    /**< loc id of the inline message; empty for none */
    de_entity control;  /**< the control that gets the border; null = the container */
} DeUiFormField;
/** Set the state and message of a field, adding DeUiFormField when missing. False when
 * `entity` is not a UI node or `state` is out of range. */
DE_API bool de_ui_form_field_set(de_ui *ui, de_entity entity, de_ui_validation state,
                                 de_name message);
#define DE_UI_FORM_LITERAL_MAX 160
/** Like de_ui_form_field_set(), but the inline message is the literal text `message` (not a loc
 * id; copied, at most DE_UI_FORM_LITERAL_MAX - 1 bytes). Use it for an error that is built at
 * run time. A null or empty `message` shows no message. The literal wins over
 * DeUiFormField.message until the next de_ui_form_field_set(), which clears it. (DENG-1350) */
DE_API bool de_ui_form_field_set_text(de_ui *ui, de_entity entity, de_ui_validation state,
                                      const char *message);
/** The state of a field; NONE when `entity` has no DeUiFormField. */
DE_API de_ui_validation de_ui_form_field_get(const de_ui *ui, de_entity entity);

#define DE_UI_MENU_ITEM_MAX 16
/** A context menu on any UI node. It opens on a right-click over the node, on a long press
 * (the pointer held still for `hold` seconds), on Shift+F10 or the Menu key while the node has
 * focus, or with de_ui_context_menu_open(). The menu is a modal popup: focus moves to the first
 * enabled item and stays in the menu. Up and Down move between items (Home and End go to the
 * first and last), Return selects, and Escape or a press outside closes it and restores focus.
 * Choosing an item sends DE_UI_EV_MENU_SELECT and closes the menu. A node with no widget tag
 * gets the "panel" tag so the pointer can hit it. */
typedef struct DeUiContextMenu {
    de_name items[DE_UI_MENU_ITEM_MAX]; /**< item labels (loc ids); also the event action */
    u32 item_count;
    u32 disabled; /**< bit i set: item i is shown but cannot be chosen */
    f32 hold;     /**< long-press time in seconds: 0 = 0.5 s, negative = no long press */
} DeUiContextMenu;
/** Open the menu of `target`. `at` is a point in UI pixels (the pointer space); a negative x
 * places the menu below the target. False when `target` has no items. */
DE_API bool de_ui_context_menu_open(de_ui *ui, de_entity target, de_vec2 at);
DE_API void de_ui_context_menu_close(de_ui *ui, de_entity target);
DE_API bool de_ui_context_menu_is_open(const de_ui *ui, de_entity target);

/** A modal sheet. The DeUiModalSheet node becomes a full-screen modal layer while `open` is true:
 * it covers the safe area, draws `scrim` behind its children and traps focus in them. Lay out
 * the sheet panel as a child (for example with justify END for a bottom sheet). Focus moves to
 * the first focusable child and goes back to the previous focus when the sheet closes. When
 * `dismissible` is true, Escape and a tap on the scrim (outside every child) set `open` to false
 * and send DE_UI_EV_DISMISS; when false, only the app closes it. Put the sheet at the top
 * level or under a parent that does not clip. */
typedef struct DeUiModalSheet {
    bool open;
    bool dismissible;
    de_vec4 scrim; /**< scrim colour; all zero = translucent black */
} DeUiModalSheet;
/** Open or close a sheet. Closing does not send DE_UI_EV_DISMISS. */
DE_API bool de_ui_modal_sheet_set_open(de_ui *ui, de_entity sheet, bool open);

/** Edges a floating panel is docked to (DENG-1153). A corner sets two bits. */
typedef enum de_ui_dock {
    DE_UI_DOCK_NONE = 0,
    DE_UI_DOCK_LEFT = 1,
    DE_UI_DOCK_TOP = 2,
    DE_UI_DOCK_RIGHT = 4,
    DE_UI_DOCK_BOTTOM = 8
} de_ui_dock;
/** A floating panel (DENG-1153): a top-level UI node that the player moves by its title bar.
 *
 * - Put DeUiFloatingPanel on a root DeUiNode (no UI parent) and set `title_bar` to a child node.
 *   The panel owns its DeUiAnchor: it adds one and writes it every frame, so do not author one.
 *   Its size comes from its DeUiNode width and height (or its content).
 * - Drag: a mouse, touch or de_ui_pointer_inject() press on the title bar (or on a plain panel,
 *   text or image node inside it) drags the panel. A drag starts after 4 reference pixels, and
 *   a drag release sends no CLICK. Buttons and other widgets in the title bar keep working.
 * - The panel always stays inside the safe area. When it is larger than the safe area, its
 *   top-left corner stays visible.
 * - Docking: a drag that ends the panel within `snap_distance` reference pixels of a safe-area
 *   edge snaps it to that edge (two edges at a corner). A docked edge stays attached when the
 *   viewport, the safe area, the UI scale or the panel size changes.
 * - Collapse: `collapsed` true hides every child except the title bar (display NONE) and lets
 *   the panel height fit the title bar. False restores the children and the authored height.
 *   Write the field or use de_ui_floating_panel_set().
 * - Keyboard: the title bar is focusable. While it has focus, the arrow keys move the panel by
 *   `key_step` reference pixels and Return or Space toggles `collapsed`. Moving to an edge with
 *   the keys docks the panel there.
 * - Stacking (DENG-1160): a press anywhere in a panel, or focus moving into it, raises it above the
 *   other floating panels. See de_ui_floating_panel_raise().
 * - Resize (DENG-1159, opt-in): with `resizable` false (the default) the content sizes the
 *   panel. With `resizable` true, a drag on `resize_grip` (a node inside the panel, usually in
 *   its bottom-right corner) moves the panel's right and bottom edges, and Shift with the arrow
 *   keys does the same by `key_step` while the title bar has focus. The size stays between
 *   `min_size` and `max_size` and inside the safe area. The panel then owns the width and height
 *   of its DeUiNode; it gives the authored values back when `resizable` goes false. While the
 *   panel is collapsed only the width changes. A resize keeps a docked left or top edge; a docked
 *   right or bottom edge stays docked only while that edge stays on the safe-area edge, and an
 *   edge resized to within `snap_distance` of the safe-area edge docks there.
 * - The size is kept in reference pixels, so it follows the UI scale. When the safe area becomes
 *   too small, the panel shrinks, and it goes back to the saved size when there is room again.
 * - DE_UI_EV_PANEL_RECT is sent when a drag or resize ends, an arrow key moves or resizes the
 *   panel, or Return or Space toggles it. Read the state with de_ui_floating_panel_get(), save
 *   it, and give it back to de_ui_floating_panel_set() on the next run.
 *
 * Positions are UI (output) pixels, so the panel behaves the same at every render scale. */
typedef struct DeUiFloatingPanel {
    de_entity title_bar; /**< child node that drags the panel; it gets DeUiFocusable */
    f32 snap_distance;   /**< reference pixels; 0 = 16, negative = no snapping */
    f32 key_step;        /**< reference pixels per arrow key press; 0 = 16 */
    bool collapsed;
    bool resizable;        /**< the player can resize the panel (DENG-1159); false = content size */
    de_entity resize_grip; /**< optional node inside the panel whose drag resizes it */
    de_vec2 min_size;      /**< reference pixels; an axis at 0 = 48 */
    de_vec2 max_size;      /**< reference pixels; an axis at 0 = only the safe area limits it */
} DeUiFloatingPanel;
/** The saved state of a floating panel. `rect` is x, y, width, height as fractions of the safe
 * area (0..1, origin at its top-left corner). `dock` is de_ui_dock bits. A width or height of 0
 * means "the content's size" (a resizable panel that was never resized on that axis). */
typedef struct de_ui_panel_rect {
    de_vec4 rect;
    u32 dock;
    bool collapsed;
} de_ui_panel_rect;
/** Read the state of `panel`. The size is the last laid-out size (zero before the first layout).
 * For a resizable panel it is the size the player chose (also while collapsed), or 0 on an axis
 * that was never resized and is collapsed. False when `panel` has no DeUiFloatingPanel or `out`
 * is NULL. */
DE_API bool de_ui_floating_panel_get(const de_ui *ui, de_entity panel, de_ui_panel_rect *out);
/** Restore a state from de_ui_floating_panel_get(), for example after a restart or with another
 * viewport size. The position comes from rect.x and rect.y. A resizable panel takes its size
 * from rect.z and rect.w (DENG-1159; an axis at 0 or not finite keeps the content's size), then
 * applies min_size, max_size and the safe area. A panel that is not resizable ignores them: its
 * content sets its size. Docked edges win over the position, and the panel is then kept inside
 * the safe area. Sends no event. Main thread. False when `panel` has no DeUiFloatingPanel,
 * `state` is NULL or rect.x or rect.y is not finite. */
DE_API bool de_ui_floating_panel_set(de_ui *ui, de_entity panel, const de_ui_panel_rect *state);
/** Draw `panel` above the other floating panels (DENG-1160). The player does the same by pressing
 * anywhere in a panel or by moving focus into it. A raised panel draws and takes the pointer
 * above every root that was never raised, and below popups, menus, modals and tooltips (nodes
 * with DeUiPopup). Once any panel was raised, those popups draw and take the pointer above all
 * roots. The order of other roots does not change. Raising the top
 * panel again does nothing. Not saved: the order starts again at the creation order on a restart.
 * Main thread. False when `panel` has no DeUiFloatingPanel. */
DE_API bool de_ui_floating_panel_raise(de_ui *ui, de_entity panel);
/** Put the root `root` (a DeUiNode with no UI parent) in a layer above every floating panel,
 * raised or not, for drawing and for the pointer: hit testing, hover, press capture and routing
 * all follow the draw order, so the overlay root takes the pointer above the panels and a press
 * on it does not raise one. Popups, menus, modals and tooltips (nodes with DeUiPopup) keep their
 * layer and stay above the overlay root. Several overlay roots keep their root order among
 * themselves. Off by default: a root that was never set draws and takes the pointer as before.
 * `above` false puts the root back (DENG-1229). Main thread. False when `root` is not a live
 * root node or ui is NULL. */
DE_API bool de_ui_overlay_root_set(de_ui *ui, de_entity root, bool above);
/** True when `root` was put above floating panels with de_ui_overlay_root_set(). */
DE_API bool de_ui_overlay_root_get(const de_ui *ui, de_entity root);

#define DE_UI_COMPLETE_MAX 8
#define DE_UI_COMPLETE_TEXT 64
/** Autocomplete for a text input. Add DeUiAutocomplete to the text input. When the text changes
 * (DE_UI_EV_CHANGED), give the suggestions with de_ui_autocomplete_set(). A popup below the
 * input lists them. While it is open and the input has focus, Up and Down move the highlight,
 * Return accepts the highlighted suggestion (with no highlight, Return submits as usual), and
 * Escape closes the list. A click or tap on a suggestion accepts it. Accepting replaces the
 * byte span [start, end) of the text with the suggestion, puts the caret after it, closes the
 * list and sends DE_UI_EV_COMPLETE, then DE_UI_EV_CHANGED. The list also closes when the input
 * loses focus. */
typedef struct DeUiAutocomplete {
    u32 max_visible; /**< rows shown; 0 = all (at most DE_UI_COMPLETE_MAX) */
} DeUiAutocomplete;
/** Replace the suggestions of `input` (UTF-8, each cut to DE_UI_COMPLETE_TEXT - 1 bytes on a
 * code point boundary, at most DE_UI_COMPLETE_MAX). `start` and `end` are the byte span that
 * an accepted suggestion replaces; they clamp to the text. A count of 0 closes the list. */
DE_API bool de_ui_autocomplete_set(de_ui *ui, de_entity input, const de_str *items, u32 count,
                                   u32 start, u32 end);
/** The highlighted suggestion, or UINT32_MAX when there is none or the list is closed. */
DE_API u32 de_ui_autocomplete_highlight(const de_ui *ui, de_entity input);

/* ---------- Pointer input: host injection (DENG-931, PFL-R85) and native pen (DENG-961) ----------
 * The UI routes the mouse (and touch through de_input pointer emulation) by itself each
 * PreUpdate. A pen (Apple Pencil, tablet, Windows Ink) needs no host code either: when the
 * de_input in de_ui_desc.input reports pen events (de_pen_events()), the PreUpdate pass routes
 * them here as kind PEN, with pressure, tilt, hover and the eraser, and leaves the mouse alone
 * while the pen is active. de_ui_pointer_last() then reports the pen's latest event (kind PEN, pressure) and de_ui_pen_last()
 * its tilt, hover, eraser and buttons.
 *
 * A host with its own touch or pen source can still inject events here instead; a host that
 * injects touch should turn pointer emulation off so a touch is not routed twice. Once a host
 * injects a PEN event, the native pen route turns itself off (de_ui_pen_native() is false), so a
 * host that injected by hand keeps working without a change. */
typedef enum de_ui_pointer_kind {
    DE_UI_POINTER_MOUSE,
    DE_UI_POINTER_TOUCH,
    DE_UI_POINTER_PEN
} de_ui_pointer_kind;
typedef enum de_ui_pointer_phase {
    DE_UI_POINTER_MOVE,
    DE_UI_POINTER_DOWN,
    DE_UI_POINTER_UP,
    DE_UI_POINTER_CANCEL, /**< Release without activation; a drag restores its start value. */
    DE_UI_POINTER_LEAVE   /**< The pointer left range (a hovering pen): clears the hover. */
} de_ui_pointer_phase;
typedef struct de_ui_pointer_input {
    de_ui_pointer_kind kind;
    de_ui_pointer_phase phase;
    de_vec2 position; /**< Window logical points, like de_mouse_position(). */
    f32 pressure;     /**< 0..1 for a pen; 0 when unknown. Recorded, not used for routing. */
} de_ui_pointer_input;
/** Route one pointer event now, as the PreUpdate pointer pass does. While an injected pointer is
 * down, the PreUpdate mouse pass leaves the capture alone. Injecting a PEN event turns the native
 * pen route off for this UI (see above). Main thread, outside a running schedule. @return true
 * when the UI consumed the event (it hit UI or UI holds the capture). */
DE_API bool de_ui_pointer_inject(de_ui *ui, const de_ui_pointer_input *input);
/** The most recent injected pointer event (kind, phase, position, pressure); zero before any. */
DE_API de_ui_pointer_input de_ui_pointer_last(const de_ui *ui);
/** What the pen reports beyond a de_ui_pointer_input: tilt, hover, eraser and barrel buttons. Set
 * by the native pen route with every pen event; a host that injects by hand has none (`valid`
 * false). */
typedef struct de_ui_pen_info {
    bool valid;         /**< The latest pen event came from the native route. */
    bool hover;         /**< In range and not touching. */
    bool eraser;        /**< The eraser end is in use. */
    u32 buttons;        /**< Barrel buttons held, bit 0 = button 1. */
    f32 tilt_x, tilt_y; /**< Degrees, -90..90 (+x right, +y down). */
    f32 altitude;       /**< Radians from the surface, 0 flat .. pi/2 upright. */
    f32 azimuth;        /**< Radians [0, 2 pi): the direction the pen leans towards (0 = +x). */
    f32 distance;       /**< Hover height 0..1. */
} de_ui_pen_info;
/** The latest native pen event's detail; zero (`valid` false) before one, and after a host
 * injected a pointer event by hand. */
DE_API de_ui_pen_info de_ui_pen_last(const de_ui *ui);
/** Turns the native pen route (de_input pen events into the pointer pass) on or off. On by
 * default. A host that injects PEN events itself need not call this: the first injection turns it
 * off. Turning it off while a native pen is down cancels that pointer. */
DE_API void de_ui_set_pen_native(de_ui *ui, bool on);
DE_API bool de_ui_pen_native(const de_ui *ui);

/**
 * UI navigation and action context policy. de_ui reads its "ui" action map in FixedUpdate and
 * applies navigation in PostUpdate ("ui.focus").
 *
 * | Mode       | "ui" map                 | de_ui moves focus on   | Open modal            |
 * | NONE       | released                 | pointer presses        | traps focus           |
 * | NON_MODAL  | passthrough; blocks      | keys, pad, presses     | traps focus, consumes |
 * |            | while a modal is open    |                        | bound inputs, Escape  |
 * |            |                          |                        | or pad B closes it    |
 * | MODAL      | always blocks            | keys, pad, presses     | as NON_MODAL          |
 * | GAME_FOCUS | released                 | nothing (game owns it) | traps focus           |
 *
 * In every mode a modal popup (DeUiPopup.modal, a DeUiModalSheet, a context menu) is a focus
 * trap: when it opens, focus moves to its first focusable node in tab order; de_ui_set_focus()
 * refuses nodes outside it; when it closes, focus goes back to the node focused before it
 * opened. A DeUiModalSheet covers the safe area, so it also takes the pointer from the nodes
 * below it. These rules do not depend on the mode.
 *
 * GAME_FOCUS (DENG-1240) is for a game with its own focus model (its own ring, keys and pad
 * mapping). de_ui reads no navigation input and does not move focus on pointer presses; the
 * exceptions are the modal trap rules above and widgets that need focus to work (a text input
 * that is activated, a data grid or node graph that is pressed, an open menu). Interaction
 * state (DeUiInteractionState.focused) follows the game's focus. The game reads all input, moves
 * focus with de_ui_set_focus() or de_ui_focus_next(), presses the focused node with
 * de_ui_activate(), sends its "back" input to de_ui_cancel(), and uses de_ui_modal_top() to
 * hold back its own world input while a modal is open.
 */
typedef enum de_ui_input_mode {
    DE_UI_INPUT_NONE,
    DE_UI_INPUT_NON_MODAL,
    DE_UI_INPUT_MODAL,
    DE_UI_INPUT_GAME_FOCUS
} de_ui_input_mode;
/** Defaults to NON_MODAL. Changes take effect at the next input frame boundary. NONE and
 * GAME_FOCUS also drop navigation input that was read but not yet applied. */
DE_API void de_ui_set_input_mode(de_ui *ui, de_ui_input_mode mode);
/** The current mode (NON_MODAL for a NULL `ui`). */
DE_API de_ui_input_mode de_ui_input_mode_get(const de_ui *ui);
/** The innermost open modal popup that traps focus, or null when no modal is open. It is
 * updated in PostUpdate ("ui.focus") and by de_ui_cancel(). Works offscreen. */
DE_API de_entity de_ui_modal_top(const de_ui *ui);
/** Does what the cancel input (Escape, pad B) does, in any mode (DENG-1240): the focused
 * widget's cancel action if it has one (close a dropdown, cancel a cell edit), else close the
 * topmost popup (a dismissible DeUiModalSheet then sends DE_UI_EV_DISMISS at the next
 * PostUpdate) and restore the focus from before it opened, else send DE_UI_EV_SUBMIT with action
 * "cancel" to the root of the focused node. Main thread, outside parallel schedules.
 * @return true when a widget or popup handled it; false when nothing did (the root event is
 *         still sent) or for a NULL `ui`. */
DE_API bool de_ui_cancel(de_ui *ui);
/** Moves focus to the next (or, with `previous`, the previous) focusable node in tab order, inside
 * the open modal when there is one, wrapping at the ends. Shows the focus ring. Main thread,
 * outside parallel schedules. @return the focused node after the call. */
DE_API de_entity de_ui_focus_next(de_ui *ui, bool previous);
/** Logical focus survives mouse movement; this reports whether its ring is visible. */
DE_API bool de_ui_focus_visible(const de_ui *ui);
/** Null clears focus. Non-null must be enabled, visible, focusable and in the active scope.
 * Main thread, outside parallel schedules. Focus/blur events are emitted on change. */
DE_API void de_ui_set_focus(de_ui *ui, de_entity e);
DE_API de_entity de_ui_focused(const de_ui *ui);
/* ---------- Accessibility (DENG-1327) ----------
 * de_ui keeps a platform-neutral accessibility tree (de_a11y_node, de_platform.h) for screen
 * readers. Nodes are mapped by what they are: DeUiButton -> BUTTON, DeUiToggle -> CHECKBOX,
 * DeUiSlider -> SLIDER, DeUiList -> LIST, DeUiText -> TEXT. A node with none of these is left
 * out and its children go to the nearest node above that is in the tree, unless it has a
 * DeUiAccessible with a label or a role. Labels, in order: DeUiAccessible.label; the node's own
 * DeUiText (localised as drawn); for a button, checkbox or slider the first DeUiText below it.
 * Text below a button, checkbox or slider that gave it its label is not a node of its own.
 * Nodes with display none (or below one), and nodes with DeUiAccessible.hidden (and below it),
 * are left out. Disabled state is inherited. The focused node (de_ui_focused) has
 * DE_A11Y_FOCUSED, so the tree follows focus.
 * The tree is rebuilt by de_ui_a11y_update(); when nothing changed it neither allocates nor
 * calls the platform. Node ids are the entity bits. */
/** Optional per-node override. role 0 (GROUP) = infer; any other de_a11y_role is forced. */
typedef struct DeUiAccessible {
    u32 role;        /**< de_a11y_role; zero infers the role from the widget */
    bool hidden;     /**< leave the node and its subtree out of the tree */
    char label[96];  /**< UTF-8; empty = take the node's text */
} DeUiAccessible;
/** Starts a PostUpdate system ("ui.a11y", after layout and focus) that keeps the tree and the
 * bridge current. Needs an attached UI. Without it, call de_ui_a11y_update() yourself. */
DE_API de_result de_ui_a11y_enable(de_ui *ui);
/** enable, then a screen-reader bridge for `window`. DE_ERR_UNSUPPORTED (no backend, headless,
 * not macOS) leaves the tree working without a bridge. */
DE_API de_result de_ui_a11y_attach_window(de_ui *ui, de_window window);
/** Gives the UI a bridge made with de_platform_a11y_create*() and de_ui_a11y_action as the
 * action callback with `ui` as user. The UI owns it from now on and destroys it (also when it is
 * replaced). `window` (may be zero) gives the pixel-to-point scale. NULL removes the bridge. */
DE_API void de_ui_a11y_set_bridge(de_ui *ui, de_platform_a11y *bridge, de_window window);
/** The de_a11y_action_fn for a bridge: presses a button or checkbox, steps a slider, as the
 * screen reader asks. `user` is the de_ui. Moves focus to the node first when it can take it. */
DE_API bool de_ui_a11y_action(void *user, u64 id, de_a11y_action action);
/** Rebuilds the tree from the current layout and state; pushes it to the bridge when it changed.
 * `*changed` (optional) tells whether it differs from the last call. Main thread. */
DE_API de_result de_ui_a11y_update(de_ui *ui, bool *changed);
/** The tree of the last update, in pre-order; valid until the next update. `*count` gets the
 * node count. */
DE_API const de_a11y_node *de_ui_a11y_nodes(const de_ui *ui, u32 *count);

/** Animate a reflected f32 field; accepts de_ui_easing values. Replacing the same field
 * begins from its current value. Invalid arguments set the error context. Main thread. */
DE_API void de_ui_tween(de_ui *ui, de_entity e, const char *property, f32 to, f32 seconds,
                        u32 easing);

/** Retained draw-list statistics from the last built/extracted/rendered frame. */
typedef struct de_ui_render_stats {
    u32 quads, draw_calls, roots, truncated;
    f32 build_extract_ms;
} de_ui_render_stats;
DE_API de_ui_render_stats de_ui_get_render_stats(const de_ui *ui);

/* ---------- Debug UI (Debug/Dev builds; backend per SPEC Q1) ---------- */
DE_API bool de_dbg_begin(const char *window_title, bool *open);
DE_API void de_dbg_end(void);
DE_API void de_dbg_text(const char *fmt, ...);
DE_API bool de_dbg_button(const char *label);
DE_API bool de_dbg_checkbox(const char *label, bool *v);
DE_API bool de_dbg_slider_f32(const char *label, f32 *v, f32 min, f32 max);
DE_API bool de_dbg_input_text(const char *label, char *buf, u32 buf_bytes);
DE_API bool de_dbg_tree_node(const char *label);
DE_API void de_dbg_tree_pop(void);
DE_API void de_dbg_plot(const char *label, const f32 *values, u32 count, f32 min, f32 max);
/* Edits any reflected object (used by the ECS inspector and cvar panel). */
DE_API bool de_dbg_inspect(const de_type_registry *types, de_type_id type, void *obj);

DE_EXTERN_C_END
#endif
