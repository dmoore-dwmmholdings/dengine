/* de_json.h — strict JSON parse and write (DENG-986). Part of the core module (layer foundation).
 *
 * One parser for the whole engine: the backend service (de_backend.h) uses this same code for its
 * request bodies, so both get the same rules and the same fuzzing.
 *
 * Parsing is strict RFC 8259 over UTF-8: one value, no comments, no trailing commas, no leading
 * zeros, no NaN or Infinity, no single quotes, no raw control characters in strings, no invalid
 * UTF-8, no lone surrogates and no duplicate object keys. Whitespace may surround the value.
 * Limits keep untrusted input safe: nesting depth, input size and (for a document) memory.
 *
 *     de_json_doc *doc = NULL;
 *     de_json_error err;
 *     if (de_json_parse(NULL, text, &doc, &err) != DE_OK) {
 *         char msg[128];
 *         de_json_error_format(&err, msg, sizeof msg); // "line 3, column 7: invalid_escape"
 *         ...
 *     }
 *     const de_json *root = de_json_doc_root(doc);
 *     i64 coins = de_json_i64_or(de_json_get(root, "coins"), 0);
 *     de_json_iter it = de_json_iter_begin(de_json_get(root, "items"));
 *     de_str key;
 *     const de_json *v;
 *     while (de_json_iter_next(&it, &key, &v)) { ... }
 *     de_json_doc_destroy(doc);
 *
 * A value lives as long as its document (de_json_parse) or until its arena is reset
 * (de_json_parse_arena). Values are read-only. Strings are decoded UTF-8; they also carry a NUL
 * after the last byte, but may contain NUL bytes ("\u0000"), so use the length.
 *
 * Every accessor takes NULL and a value of the wrong type: it then gives the documented default
 * (false, 0, an empty view, NULL). A missing key therefore reads like JSON null.
 *
 * The writer (de_json_writer) streams one value as compact or pretty text. Calls in the wrong
 * order put it into a failed state, which de_json_writer_text() reports.
 *
 * Threads: a document, a value and a writer may be read from any thread, but are not
 * synchronised. Parsing touches no global state.
 */
#ifndef DE_JSON_H
#define DE_JSON_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator;
struct de_arena;

/** The type of a JSON value. The order matches de_backend_json_type. */
typedef enum de_json_type {
    DE_JSON_NULL = 0,
    DE_JSON_FALSE,
    DE_JSON_TRUE,
    DE_JSON_NUMBER,
    DE_JSON_STRING,
    DE_JSON_ARRAY,
    DE_JSON_OBJECT
} de_json_type;

/** A parsed JSON value, owned by its document or arena. */
typedef struct de_json de_json;
/** A parsed document: owns all its values. */
typedef struct de_json_doc de_json_doc;

/** Default nesting depth when a desc gives 0. */
#define DE_JSON_DEPTH_DEFAULT 64u
/** Largest nesting depth a parser or writer accepts (the parser recurses once per level). */
#define DE_JSON_DEPTH_MAX 256u
/** Default largest input, in bytes, when a desc gives 0 (64 MiB). */
#define DE_JSON_INPUT_DEFAULT ((size_t)64 * 1024 * 1024)

/** Parse settings. `(de_json_parse_desc){0}` and NULL give the defaults. */
typedef struct de_json_parse_desc {
    /** For de_json_parse: where the document's memory comes from. NULL = de_heap_allocator().
     * Ignored by de_json_parse_arena. */
    const struct de_allocator *allocator;
    /** Deepest nesting of arrays and objects. 0 = DE_JSON_DEPTH_DEFAULT; above DE_JSON_DEPTH_MAX
     * is DE_ERR_INVALID_ARGUMENT. `[]` is depth 1. */
    u32 max_depth;
    /** Largest input in bytes. 0 = DE_JSON_INPUT_DEFAULT; SIZE_MAX = no limit. Longer input is a
     * parse error with reason "too_large". */
    size_t max_input;
    /** For de_json_parse: most bytes the document may allocate. 0 = no cap. Over the cap the
     * parse fails with DE_ERR_OUT_OF_MEMORY and reason "out_of_memory". */
    size_t max_memory;
} de_json_parse_desc;

/**
 * Where and why a parse failed. `line` and `column` start at 1; a line ends at '\n'; the column
 * counts UTF-8 code points, so it matches what an editor shows for ASCII and most text.
 */
typedef struct de_json_error {
    size_t offset;      /**< byte offset of the failure in the input */
    u32 line;           /**< 1-based line of `offset` */
    u32 column;         /**< 1-based column (code points) of `offset` */
    const char *reason; /**< static snake_case reason, such as "invalid_escape"; NULL if none */
} de_json_error;

/**
 * Parses `text` as one JSON value into a new document.
 *
 * @param desc NULL for the defaults.
 * @param err  Optional. Filled on DE_ERR_PARSE and DE_ERR_OUT_OF_MEMORY; cleared on success.
 * @return DE_OK; DE_ERR_PARSE (bad input, too deep, too large; the thread error context is not
 *         set, because bad input is not an engine fault); DE_ERR_OUT_OF_MEMORY (the allocator
 *         failed or `max_memory` was reached); DE_ERR_INVALID_ARGUMENT (NULL `out`, a NULL
 *         `text.ptr` with a length, or `max_depth` above DE_JSON_DEPTH_MAX). `*out` is NULL on
 *         failure.
 */
DE_API de_result de_json_parse(const de_json_parse_desc *desc, de_str text, de_json_doc **out,
                               de_json_error *err);
/** Frees a document and every value in it. NULL is ignored. */
DE_API void de_json_doc_destroy(de_json_doc *doc);
/** The root value of a document; NULL for a NULL document. */
DE_API const de_json *de_json_doc_root(const de_json_doc *doc);
/** Bytes the document allocated (chunk headers included). */
DE_API size_t de_json_doc_memory(const de_json_doc *doc);

/**
 * Parses `text` with every value pushed onto `arena` (for example the frame arena or a scratch
 * arena), so there is nothing to free. The values stay valid until the arena is reset below
 * them. On failure the arena is reset to where it was before the call. `desc->allocator` and
 * `desc->max_memory` are ignored; the arena's reservation is the memory cap. Same results as
 * de_json_parse.
 */
DE_API de_result de_json_parse_arena(struct de_arena *arena, const de_json_parse_desc *desc,
                                     de_str text, const de_json **out, de_json_error *err);

/**
 * Writes "line L, column C: reason" (or "no error") into `buf`, NUL-terminated and cut to fit.
 * @return the length the full message needs, without the NUL (like snprintf).
 */
DE_API size_t de_json_error_format(const de_json_error *err, char *buf, size_t buf_size);

/* ---------- Reading values ---------- */

/** The type of `v`. NULL (for example a missing key) reads as DE_JSON_NULL. */
DE_API de_json_type de_json_type_of(const de_json *v);
/** The name of a type ("object"). Never NULL; unknown values give "?". */
DE_API const char *de_json_type_name(de_json_type t);
/** True when `v` is NULL or JSON null. */
DE_API bool de_json_is_null(const de_json *v);

/** True and `*out` set when `v` is true or false. */
DE_API bool de_json_as_bool(const de_json *v, bool *out);
/** True and `*out` set when `v` is a number (any number, integer or not). */
DE_API bool de_json_as_f64(const de_json *v, f64 *out);
/** True and `*out` set when `v` is an integer number (no fraction or exponent) that fits i64. */
DE_API bool de_json_as_i64(const de_json *v, i64 *out);
/** Like de_json_as_i64, and the value must fit i32. */
DE_API bool de_json_as_i32(const de_json *v, i32 *out);
/** Like de_json_as_i64, and the value must fit u32 (no negative numbers). */
DE_API bool de_json_as_u32(const de_json *v, u32 *out);
/** True and `*out` set when `v` is a string (decoded UTF-8; NUL-terminated but may hold NULs). */
DE_API bool de_json_as_string(const de_json *v, de_str *out);

/** The value, or `def` when `v` is missing or of another type. */
DE_API bool de_json_bool_or(const de_json *v, bool def);
DE_API f64 de_json_f64_or(const de_json *v, f64 def);
DE_API i64 de_json_i64_or(const de_json *v, i64 def);
/** The string, or `def` when `v` is not a string. */
DE_API de_str de_json_string_or(const de_json *v, de_str def);

/** Number of elements (array) or members (object); 0 for anything else. */
DE_API u32 de_json_count(const de_json *v);
/** Element or member value `i`, in document order; NULL when out of range or not a container. */
DE_API const de_json *de_json_at(const de_json *v, u32 i);
/** Key of member `i` of an object, in document order; an empty view otherwise. */
DE_API de_str de_json_key_at(const de_json *v, u32 i);
/** The member named `key` (NUL-terminated); NULL when absent or `v` is not an object. Linear. */
DE_API const de_json *de_json_get(const de_json *v, const char *key);
/** The member named `key` (any bytes); NULL when absent or `v` is not an object. Linear. */
DE_API const de_json *de_json_get_str(const de_json *v, de_str key);

/** Iterates the elements of an array or the members of an object, in document order. */
typedef struct de_json_iter {
    const de_json *container;
    u32 index;
} de_json_iter;

/** An iterator over `v`. A NULL `v` or a scalar gives an iterator that yields nothing. */
DE_API de_json_iter de_json_iter_begin(const de_json *v);
/**
 * Moves to the next element or member. `key` (optional) gets the member key, or an empty view
 * for an array element; `value` (optional) gets the value.
 * @return false when there is nothing left.
 */
DE_API bool de_json_iter_next(de_json_iter *it, de_str *key, const de_json **value);

/* ---------- Writing ---------- */

/** A streaming writer for one JSON value. */
typedef struct de_json_writer de_json_writer;

/** Writer settings. `(de_json_writer_desc){0}` and NULL give a compact writer on the heap. */
typedef struct de_json_writer_desc {
    const struct de_allocator *allocator; /**< NULL = de_heap_allocator() */
    /** Pretty output: one element or member per line, indented, and ": " after keys. */
    bool pretty;
    /** Spaces per level when pretty. 0 = 2; at most 16. */
    u32 indent;
    /** Deepest nesting the writer accepts. 0 = DE_JSON_DEPTH_DEFAULT; at most DE_JSON_DEPTH_MAX.
     */
    u32 max_depth;
} de_json_writer_desc;

/** Creates a writer. DE_ERR_INVALID_ARGUMENT for a NULL `out` or an out-of-range setting. */
DE_API de_result de_json_writer_create(const de_json_writer_desc *desc, de_json_writer **out);
/** Frees a writer and its text. NULL is ignored. */
DE_API void de_json_writer_destroy(de_json_writer *w);
/** Empties the writer (and clears a failure) so it can write a new value; keeps its memory. */
DE_API void de_json_writer_reset(de_json_writer *w);

DE_API void de_json_writer_object_begin(de_json_writer *w);
DE_API void de_json_writer_object_end(de_json_writer *w);
DE_API void de_json_writer_array_begin(de_json_writer *w);
DE_API void de_json_writer_array_end(de_json_writer *w);
/** The next member's key. Fails the writer outside an object or when a value is due. */
DE_API void de_json_writer_key(de_json_writer *w, de_str key);
/** de_json_writer_key with a NUL-terminated key. */
DE_API void de_json_writer_key_cstr(de_json_writer *w, const char *key);
/** A string value. Fails the writer when `s` is not valid UTF-8. */
DE_API void de_json_writer_string(de_json_writer *w, de_str s);
/** A NUL-terminated string value; NULL writes null. */
DE_API void de_json_writer_cstr(de_json_writer *w, const char *s);
DE_API void de_json_writer_i64(de_json_writer *w, i64 v);
DE_API void de_json_writer_u64(de_json_writer *w, u64 v);
/** A number with the fewest significant digits (15 to 17) that read back as the same double,
 * so 0.1 writes "0.1". NaN and infinities fail the writer (JSON has no such values). */
DE_API void de_json_writer_f64(de_json_writer *w, f64 v);
DE_API void de_json_writer_bool(de_json_writer *w, bool v);
DE_API void de_json_writer_null(de_json_writer *w);
/** Writes a parsed value (deeply), keeping member order. NULL writes null. */
DE_API void de_json_writer_value(de_json_writer *w, const de_json *v);
/** True once a call failed (wrong order, too deep, bad UTF-8, a non-finite number, no memory). */
DE_API bool de_json_writer_failed(const de_json_writer *w);

/**
 * The finished text: exactly one complete value. DE_ERR_INVALID_ARGUMENT (error context set)
 * when the writer failed or the value is not complete yet. The view is NUL-terminated and stays
 * valid until the next write, reset or destroy.
 */
DE_API de_result de_json_writer_text(const de_json_writer *w, de_str *out);

DE_EXTERN_C_END
#endif /* DE_JSON_H */
