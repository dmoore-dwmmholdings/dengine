/* de_text.h — fonts (MSDF + bitmap), shaping, layout, localization. SPEC.md §17.3. */
#ifndef DE_TEXT_H
#define DE_TEXT_H
#include "de_base.h"
#include "de_math.h"
#include "de_asset.h"
#include "de_render.h"
DE_EXTERN_C_BEGIN

typedef struct de_text_system de_text_system;
typedef struct de_text_layout de_text_layout;

DE_API de_result de_text_create(const de_allocator *a, de_asset_system *assets,
                                de_text_system **out);
DE_API void de_text_destroy(de_text_system *t);

/* Fallback chain: glyphs missing in font[0] are looked up in font[1], etc. */
DE_API void de_text_set_fallbacks(de_text_system *t, de_font primary, const de_font *fallbacks,
                                  u32 count);

/** Call once per frame after asset updates and before submitting text worker jobs. */
DE_API void de_text_update(de_text_system *t);
typedef struct de_font_metrics {
    f32 ascent, descent, line_gap;
    u32 generation;
} de_font_metrics;
/** Pixel metrics at size_px. NOT_FOUND for stale or not-yet-ready fonts. */
DE_API de_result de_text_font_metrics(de_text_system *t, de_font font, f32 size_px,
                                      de_font_metrics *out);

/* ---------- Shaping and layout ---------- */
typedef enum de_text_align {
    DE_ALIGN_START,
    DE_ALIGN_CENTER,
    DE_ALIGN_END,
    DE_ALIGN_JUSTIFY
} de_text_align;
typedef enum de_text_dir { DE_DIR_AUTO, DE_DIR_LTR, DE_DIR_RTL } de_text_dir;

typedef struct de_text_style {
    de_font font;
    f32 size_px; /* or meters for world text */
    de_vec4 color;
    f32 letter_spacing, line_height;
    f32 outline_width;
    de_vec4 outline_color; /* MSDF */
    f32 shadow_offset[2];
    de_vec4 shadow_color;
    const char *language; /* BCP-47; affects shaping and line breaking */
    u32 disable_features; /**< Bitmask DE_TEXT_DISABLE_*, zero enables defaults. */
} de_text_style;

enum {
    DE_TEXT_DISABLE_KERN = 1u,
    DE_TEXT_DISABLE_LIGA = 2u,
    DE_TEXT_DISABLE_CLIG = 4u,
    DE_TEXT_DISABLE_CALT = 8u
};

typedef struct de_text_layout_desc {
    de_str utf8;
    const de_text_style *style;
    f32 max_width; /* 0 = no wrap */
    de_text_align align;
    de_text_dir direction;
    bool pixel_snap; /* bitmap fonts / pixel art */
} de_text_layout_desc;

/* Bidi (UAX #9), shaping, line breaking (UAX #14), fallback resolution. Result is cached. */
/** NULL/default-heap allocations use the shared cache. Other allocators remain
 * caller-owned and uncached; release layouts before resetting their storage. */
DE_API de_result de_text_layout_build(de_text_system *t, const de_text_layout_desc *desc,
                                      const de_allocator *a, de_text_layout **out);
DE_API void de_text_layout_free(de_text_layout *l);
DE_API de_vec2 de_text_layout_size(const de_text_layout *l);
DE_API u32 de_text_layout_hit_test(const de_text_layout *l, de_vec2 point);    /* byte offset */
DE_API de_vec4 de_text_layout_caret(const de_text_layout *l, u32 byte_offset); /* x, y, w, h */
/** One line of a laid-out paragraph, in layout order (DENG-782). */
typedef struct de_text_line {
    u32 byte_start, byte_end; /**< UTF-8 range; includes trailing blanks and the line break. */
    f32 x, y;                 /**< Left edge of the visible glyphs; top of the line. */
    f32 width, height;        /**< Visible width (trailing blanks excluded); line height. */
} de_text_line;
/** Line breaks of `l`. Returns the line count and writes up to `capacity` lines to `out`
 * (NULL is valid only with zero capacity). The ranges are contiguous and cover the text. A blank
 * line has zero width. A NULL layout returns zero. No allocation. */
DE_API u32 de_text_layout_lines(const de_text_layout *l, de_text_line *out, u32 capacity);
/** UAX29 extended-grapheme UTF8 byte boundaries, including zero and end. Returns the
 * required count, writes up to capacity offsets (NULL is valid only with zero capacity).
 * Invalid UTF8 bytes use the layout decoder's one-byte U+FFFD replacement policy.
 * Empty input returns one boundary. Up to255bytes uses stack scratch only; larger inputs
 * allocate temporary heap scratch. Above INT32_MAX-1 bytes, invalid arguments or allocation
 * failure return zero and set the error context; no offsets are written on failure. */
DE_API u32 de_text_grapheme_offsets(de_str utf8, u32 *offsets, u32 capacity);

typedef struct de_glyph_quad {
    de_vec4 pos;
    de_vec4 uv;
    u32 atlas_page;
    de_vec4 color;
    de_font font; /**< Per-glyph fallback font; zero uses draw options.font. */
} de_glyph_quad;
DE_API u32 de_text_layout_quads(const de_text_layout *l, de_glyph_quad *out, u32 max);

/** Rendering is optional. A NULL renderer detaches and keeps CPU text usable. */
DE_API de_result de_text_attach(de_text_system *t, de_renderer *renderer, de_world *world);
typedef struct de_text_draw_opts {
    de_font font;
    de_vec4 clip_px; /**< x,y,width,height; zero width/height means the whole view. */
    f32 outline_width;
    de_vec4 outline_color;
    de_vec2 shadow_offset;
    de_vec4 shadow_color;
    bool pixel_snap;
} de_text_draw_opts;
/** Quad pos is x,y,width,height; uv is min-x,min-y,max-x,max-y. Submission order is stable. */
DE_API de_result de_text_draw(de_text_system *t, de_view view, const de_glyph_quad *quads,
                              u32 count, de_vec2 origin_px, const de_text_draw_opts *options);
DE_API de_gpu_texture de_text_page_texture(de_text_system *t, de_font font, u32 page);
/** Immutable page metadata copied during Extract; texture is optional without rendering. */
typedef struct de_text_page_info {
    de_gpu_texture texture;
    u32 width, height, generation;
    f32 distance_range;
    bool bitmap, pixel;
    /** The page's first atlas upload has been recorded; sampling it before that reads garbage. */
    bool initialized;
} de_text_page_info;
DE_API de_result de_text_get_page_info(de_text_system *t, de_font font, u32 page,
                                       de_text_page_info *out);
/** CPU atlas inspection, independent of a renderer. Page indices cover baked pages first,
 * followed by integrated runtime glyph pages. Dimensions describe the copied preview;
 * atlas_width/height are the original page size. Source revision distinguishes decoded font
 * lifetimes; generation is the current runtime diagnostic counter, not a content hash.
 * Single-channel coverage expands to opaque grayscale; four-channel bytes are preserved. */
typedef struct de_font_atlas_info {
    u64 source_revision;
    u32 width, height, atlas_width, atlas_height;
    u32 page_count, baked_page_count, generation;
    f32 distance_range;
    bool bitmap, pixel;
} de_font_atlas_info;
/** Main thread between schedules/asset updates. No allocation or borrowed pixel pointers.
 * max_edge=0 copies full resolution; 1..16384 fits the page within that edge with nearest
 * sampling. NULL rgba with capacity=0 queries metadata only. Otherwise capacity must hold
 * width*height*4 tightly packed RGBA8 bytes. Any failure leaves rgba and out untouched.
 * Query/copy are separate snapshots: requery if a reload changes the required capacity. */
DE_API de_result de_text_copy_font_atlas(de_text_system *t, de_font font, u32 page, u32 max_edge,
                                         void *rgba, u64 capacity, de_font_atlas_info *out);
/** Allocation-free generation pins; balance successful pins before destroying the text system. */
DE_API bool de_text_pin_font(de_text_system *t, de_font font);
DE_API void de_text_unpin_font(de_text_system *t, de_font font);

typedef struct DeWorldText {
    de_name loc_id;
    char literal[128];
    de_text_style style;
    f32 size_m;
    de_text_align align;
    bool billboard, lit, depth_test;
} DeWorldText;
typedef struct de_text_render_stats {
    u64 uploaded_bytes;
    u64 upload_failures; /**< Dirty rects that could not be staged; kept dirty and retried. */
    u32 uploads, draw_calls, glyphs;
} de_text_render_stats;
DE_API de_text_render_stats de_text_get_render_stats(const de_text_system *t);

typedef struct de_text_stats {
    u32 runtime_pending, runtime_generated, runtime_pages, cap_warnings, background_jobs;
} de_text_stats;
/** A snapshot of background glyph work and runtime atlas usage. */
DE_API de_text_stats de_text_get_stats(const de_text_system *t);

/* ---------- Localization ---------- */
DE_API de_result de_loc_set_locale(de_text_system *t,
                                   const char *locale); /* also updates asset overrides */
DE_API const char *de_loc_locale(const de_text_system *t);
/* Looks up a string ID in the active string table. Missing IDs return "[[id]]" in Dev. */
DE_API de_str de_loc(const de_text_system *t, de_name id);
typedef struct de_loc_arg {
    const char *name;
    enum { DE_LOC_ARG_STR, DE_LOC_ARG_INT, DE_LOC_ARG_FLOAT } kind;
    const char *s;
    i64 i;
    f64 f;
} de_loc_arg;
/* "{count} {count, plural, one{item} other{items}}" with CLDR plural rules. */
DE_API u32 de_loc_format(const de_text_system *t, de_name id, const de_loc_arg *args, u32 arg_count,
                         char *out, u32 out_bytes);
/** Format an inline UTF-8 pattern using the same allocation-free ICU subset as de_loc_format
 * and the text system's current published locale (NULL text:en). The span need not end in NUL.
 * Returns full needed bytes excluding NUL, truncating out at a UTF-8 boundary when necessary;
 * out==NULL queries the needed size. Invalid arguments/pattern return0 and set the error context,
 * clearing out when non-NULL with nonzero capacity, as de_loc_format does. */
DE_API u32 de_loc_format_pattern(const de_text_system *t, de_str pattern, const de_loc_arg *args,
                                 u32 arg_count, char *out, u32 out_bytes);
DE_API void de_loc_pseudo(de_text_system *t, bool enabled); /* pseudo-localization, Dev */

/** Main thread. Changes the project fallback locale (initially en); async switch on text update. */
DE_API de_result de_loc_set_default_locale(de_text_system *t, const char *locale);
/** Increments once when a ready locale/pseudo table set is published. */
DE_API u64 de_loc_generation(const de_text_system *t);

/* ---- Locale inspection and editor preview (DENG-781) ----
 * Main thread, between text updates. Each reads the published (active) locale set. */
#define DE_LOC_LOCALE_MAX 36u
typedef struct de_loc_locale_info {
    char locale[DE_LOC_LOCALE_MAX];
    u32 tables; /* string_table assets that have this locale */
} de_loc_locale_info;
/** Writes the locales of the published string tables, without duplicates, sorted by tag (byte
 * order), up to `capacity`. `count` gets the full count; it is 0 until a set is published. */
DE_API de_result de_loc_list_locales(const de_text_system *t, de_loc_locale_info *out, u32 capacity,
                                     u32 *count);
typedef struct de_loc_string {
    de_name key;
    const char *key_name; /* de_name_str(key): NULL when not interned, and in Release/Shipping */
    de_str value;         /* as de_loc returns it (pseudo-localized while pseudo is on) */
    const char *locale;   /* the locale in the fallback chain that supplied the value */
    u32 table;            /* index of the string_table asset, in asset ID order */
} de_loc_string;
/** Writes every string that de_loc resolves in the published set: the fallback chain in order
 * (locale, its parents, then the default locale), each table in asset ID order and each key
 * in hash order, keeping only the first value for a key. `count` gets the full count. The
 * pointers stay valid until the second text update after the next locale switch. */
DE_API de_result de_loc_read_strings(const de_text_system *t, de_loc_string *out, u32 capacity,
                                     u32 *count);
/** DENG-786: as de_loc_read_strings, and also writes the string_table asset of each string to
 * `table_assets[i]` (the asset behind de_loc_string.table). `table_assets` may be NULL only with
 * a capacity of 0. */
DE_API de_result de_loc_read_strings_with_tables(const de_text_system *t, de_loc_string *out,
                                                 de_asset_id *table_assets, u32 capacity,
                                                 u32 *count);
/** Editor preview: switches to `locale` (asynchronously, as de_loc_set_locale does, including
 * asset overrides) without changing the locale the game selected. While a preview is active,
 * de_loc_set_locale stores the game's choice; NULL ends the preview and switches back to it.
 * Ending a preview when none is active is DE_OK. */
DE_API de_result de_loc_preview_locale(de_text_system *t, const char *locale);
typedef struct de_loc_locale_state {
    char active[DE_LOC_LOCALE_MAX];   /* published set (de_loc_locale) */
    char selected[DE_LOC_LOCALE_MAX]; /* the game's de_loc_set_locale choice */
    char preview[DE_LOC_LOCALE_MAX];  /* "" when no preview is active */
    char fallback[DE_LOC_LOCALE_MAX]; /* de_loc_set_default_locale */
    u64 generation;
    bool previewing;
    bool pseudo;           /* de_loc_pseudo was last turned on (DENG-585) */
    bool pseudo_published; /* the published set is pseudo-localized; follows `pseudo` after
                              the asynchronous switch (wait for a new generation) */
} de_loc_locale_state;
DE_API de_result de_loc_get_locale_state(const de_text_system *t, de_loc_locale_state *out);

DE_EXTERN_C_END
#endif
