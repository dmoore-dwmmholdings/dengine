/* de_json_internal.h: the layout of JSON values and writers, and the parser entry with a custom
 * allocation callback (DENG-986). For core's json.c and for modules that reuse the parser with
 * their own memory (the backend parses into its request arena). Not a public header. */
#ifndef DE_JSON_INTERNAL_H
#define DE_JSON_INTERNAL_H

#include <dengine/de_json.h>
#include <dengine/de_memory.h>

#include "core/de_strbuf.h"

struct de_json {
    u8 type;     /* de_json_type */
    bool is_int; /* a number without fraction or exponent that fits i64 */
    u32 count;   /* array elements / object members */
    i64 i;
    f64 n;
    const char *s; /* string bytes (decoded, NUL-terminated) */
    size_t slen;
    struct de_json *items; /* array elements / member values */
    de_str *keys;          /* member keys (objects) */
};

/* Returns `size` zeroed bytes aligned to `align`, or NULL when out of memory. */
typedef void *(*de__json_push_fn)(void *user, size_t size, size_t align);

/* Per-value caps for untrusted input (DENG-1025, DBE-R30). A zero field means no cap. Each cap is
 * checked before the parser allocates for the value:
 *   max_string   decoded bytes of one string or key; over it: reason "string_too_long"
 *   max_array    elements of one array; over it: reason "too_many_elements"
 *   max_members  members of one object; over it: reason "too_many_members"
 *   reject_nul   refuse "\u0000" in strings and keys: reason "nul_in_string"
 *   max_values   values in the whole document, the root included (every element and member
 *                value; keys are not values); over it: reason "too_many_values" (DENG-1149) */
typedef struct de__json_limits {
    size_t max_string;
    u32 max_array;
    u32 max_members;
    bool reject_nul;
    u32 max_values;
} de__json_limits;

/* Parses `text` (no input-size check: the caller applies it) with every allocation from `push`.
 * `max_depth` must be 1..DE_JSON_DEPTH_MAX. `err` is always filled (cleared on success). On a
 * failed push returns DE_ERR_OUT_OF_MEMORY (error context set) with reason "out_of_memory";
 * otherwise DE_ERR_PARSE without touching the error context. No per-value caps. */
de_result de__json_parse_with(de__json_push_fn push, void *user, de_str text, u32 max_depth,
                              de_json **out, de_json_error *err);
/* The same with per-value caps. `limits` NULL = no caps. */
de_result de__json_parse_limited(de__json_push_fn push, void *user, de_str text, u32 max_depth,
                                 const de__json_limits *limits, de_json **out,
                                 de_json_error *err);

/* Appends a JSON string literal (with quotes) for `s`; false when `s` is not valid UTF-8 or
 * growing failed. */
bool de__json_append_string(de_strbuf *b, de_str s);
/* Strict UTF-8 check (no overlongs, no surrogates, at most U+10FFFF). */
bool de__utf8_valid(const char *p, size_t n);

/* A writer. Embeddable (the backend keeps one in each response): de__json_writer_init and
 * de__json_writer_free manage an embedded writer; de_json_writer_create a heap one. Other
 * modules may append raw, already valid JSON to `buf` and then adjust the state flags. */
struct de_json_writer {
    de_strbuf buf;
    u8 stack[DE_JSON_DEPTH_MAX]; /* 1 = array, 2 = object */
    u32 depth;
    u32 max_depth;
    u32 indent; /* spaces per level when pretty */
    bool pretty;
    bool need_comma;
    bool want_value; /* in an object: a key was written, the value is due */
    bool done;       /* the top-level value is complete */
    bool failed;
    bool heap; /* made by de_json_writer_create */
};

/* `desc` NULL = compact with the default depth. Never fails (allocates lazily). An out-of-range
 * setting is clamped. */
void de__json_writer_init(de_json_writer *w, const de_allocator *alloc,
                          const de_json_writer_desc *desc);
void de__json_writer_free(de_json_writer *w);

#endif /* DE_JSON_INTERNAL_H */
