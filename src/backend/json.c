/* json.c: JSON for the backend (DENG-938, DBE-R1; DBE §8: UTF-8 JSON, depth 32).
 *
 * Since DENG-986 the parser and writer are core's (src/core/json.c, include/dengine/de_json.h):
 * this file keeps the backend's public names (de_backend_json_*, de_backend_jw_*) as thin
 * wrappers, and parses request bodies into the request arena. Same rules as before: strict
 * RFC 8259, UTF-8 and surrogate checks, no duplicate keys, an explicit depth limit; a parse error
 * fills de_backend_json_error and never sets the thread error context. Untrusted text also gets
 * per-value caps and "\u0000" refused (DENG-1025, DBE-R30); de_backend_json_parse does not. */
#include "backend/backend_internal.h"

#include <string.h>

/* Each enumerator is checked against its ordinal, not against the other enum (MSVC C5287). */
_Static_assert(DE_BACKEND_JSON_NULL == 0 && DE_JSON_NULL == 0 &&
                   DE_BACKEND_JSON_FALSE == 1 && DE_JSON_FALSE == 1 &&
                   DE_BACKEND_JSON_TRUE == 2 && DE_JSON_TRUE == 2 &&
                   DE_BACKEND_JSON_NUMBER == 3 && DE_JSON_NUMBER == 3 &&
                   DE_BACKEND_JSON_STRING == 4 && DE_JSON_STRING == 4 &&
                   DE_BACKEND_JSON_ARRAY == 5 && DE_JSON_ARRAY == 5 &&
                   DE_BACKEND_JSON_OBJECT == 6 && DE_JSON_OBJECT == 6,
               "de_backend_json_type must match de_json_type");
_Static_assert(DE_BACKEND_JSON_DEPTH_MAX <= DE_JSON_DEPTH_MAX,
               "the backend depth limit must fit the core parser");

/* ---------- Parser ---------- */

static void *barena_push(void *user, size_t size, size_t align) {
    return de__barena_push((de__barena *)user, size, align);
}

const de__json_limits de__backend_json_limits_default = {
    DE_BACKEND_JSON_STRING_DEFAULT, DE_BACKEND_JSON_ARRAY_DEFAULT, DE_BACKEND_JSON_MEMBERS_DEFAULT,
    true, DE_BACKEND_JSON_VALUES_DEFAULT};

de_result de__json_parse(de__barena *arena, de_str text, u32 max_depth, de_backend_json **out,
                         de_backend_json_error *err) {
    return de__json_parse_capped(arena, text, max_depth, NULL, out, err);
}

de_result de__json_parse_capped(de__barena *arena, de_str text, u32 max_depth,
                                const de__json_limits *limits, de_backend_json **out,
                                de_backend_json_error *err) {
    de_json_error e;
    de_json *root = NULL;
    const de_result r = de__json_parse_limited(barena_push, arena, text, max_depth,
                                               limits ? limits : &de__backend_json_limits_default,
                                               &root, &e);
    if (err) {
        err->offset = e.offset;
        err->reason = e.reason;
    }
    if (r == DE_OK)
        *out = (de_backend_json *)(void *)root;
    return r;
}

/* ---------- Public DOM API ---------- */

struct de_backend_json_doc {
    de__barena arena;
    const de_allocator *alloc;
    de_backend_json *root;
};

de_result de_backend_json_parse(const de_allocator *allocator, de_str text, u32 max_depth,
                                de_backend_json_doc **out, de_backend_json_error *err) {
    if (!out || (!text.ptr && text.len))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_json_parse: NULL argument");
    *out = NULL;
    if (max_depth == 0)
        max_depth = DE_BACKEND_JSON_DEPTH_DEFAULT;
    if (max_depth > DE_BACKEND_JSON_DEPTH_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_json_parse: max_depth %u > %u",
                       max_depth, DE_BACKEND_JSON_DEPTH_MAX);
    const de_allocator *a = allocator ? allocator : de_heap_allocator();
    const u32 tag = de__backend_tag();
    de_backend_json_doc *doc = (de_backend_json_doc *)DE_ALLOC(a, sizeof *doc, 16, tag);
    if (!doc)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_json_parse: no memory");
    memset(doc, 0, sizeof *doc);
    doc->alloc = a;
    de__barena_init(&doc->arena, a, 0, tag);
    /* Trusted text (stored rows, configuration): no per-value caps, "\u0000" allowed. */
    static const de__json_limits k_none = {0, 0, 0, false, 0};
    const de_result r =
        de__json_parse_capped(&doc->arena, text, max_depth, &k_none, &doc->root, err);
    if (r != DE_OK) {
        de_backend_json_doc_destroy(doc);
        return r;
    }
    *out = doc;
    return DE_OK;
}

void de_backend_json_doc_destroy(de_backend_json_doc *doc) {
    if (!doc)
        return;
    de__barena_reset(&doc->arena);
    DE_FREE(doc->alloc, doc, sizeof *doc);
}

const de_backend_json *de_backend_json_doc_root(const de_backend_json_doc *doc) {
    return doc ? doc->root : NULL;
}

de_backend_json_type de_backend_json_type_of(const de_backend_json *v) {
    return (de_backend_json_type)de_json_type_of(de__bjson(v));
}

bool de_backend_json_bool(const de_backend_json *v) {
    return de_json_bool_or(de__bjson(v), false);
}

f64 de_backend_json_number(const de_backend_json *v) {
    return de_json_f64_or(de__bjson(v), 0.0);
}

bool de_backend_json_i64(const de_backend_json *v, i64 *out) {
    return de_json_as_i64(de__bjson(v), out);
}

de_str de_backend_json_string(const de_backend_json *v) {
    return de_json_string_or(de__bjson(v), (de_str){NULL, 0});
}

u32 de_backend_json_count(const de_backend_json *v) {
    return de_json_count(de__bjson(v));
}

const de_backend_json *de_backend_json_at(const de_backend_json *v, u32 i) {
    return (const de_backend_json *)(const void *)de_json_at(de__bjson(v), i);
}

de_str de_backend_json_key_at(const de_backend_json *v, u32 i) {
    return de_json_key_at(de__bjson(v), i);
}

const de_backend_json *de_backend_json_get(const de_backend_json *v, const char *key) {
    return (const de_backend_json *)(const void *)de_json_get(de__bjson(v), key);
}

/* ---------- Writer ---------- */

void de__jw_init(de_backend_jw *jw, const de_allocator *alloc) {
    memset(jw, 0, sizeof *jw);
    de__json_writer_init(&jw->w, alloc, NULL);
}

void de__jw_free(de_backend_jw *jw) {
    de__json_writer_free(&jw->w);
}

void de__jw_clear(de_backend_jw *jw) {
    de_json_writer_reset(&jw->w);
}

/* NULL-safe: a NULL backend writer is a NULL core writer, which every call ignores. */
static de_json_writer *core_w(de_backend_jw *jw) {
    return jw ? &jw->w : NULL;
}

void de_backend_jw_object_begin(de_backend_jw *jw) {
    de_json_writer_object_begin(core_w(jw));
}
void de_backend_jw_object_end(de_backend_jw *jw) {
    de_json_writer_object_end(core_w(jw));
}
void de_backend_jw_array_begin(de_backend_jw *jw) {
    de_json_writer_array_begin(core_w(jw));
}
void de_backend_jw_array_end(de_backend_jw *jw) {
    de_json_writer_array_end(core_w(jw));
}
void de_backend_jw_key(de_backend_jw *jw, de_str key) {
    de_json_writer_key(core_w(jw), key);
}
void de_backend_jw_string(de_backend_jw *jw, de_str s) {
    de_json_writer_string(core_w(jw), s);
}
void de_backend_jw_cstr(de_backend_jw *jw, const char *s) {
    de_json_writer_cstr(core_w(jw), s);
}
void de_backend_jw_i64(de_backend_jw *jw, i64 v) {
    de_json_writer_i64(core_w(jw), v);
}
void de_backend_jw_f64(de_backend_jw *jw, f64 v) {
    de_json_writer_f64(core_w(jw), v);
}
void de_backend_jw_bool(de_backend_jw *jw, bool v) {
    de_json_writer_bool(core_w(jw), v);
}
void de_backend_jw_null(de_backend_jw *jw) {
    de_json_writer_null(core_w(jw));
}
void de_backend_jw_value(de_backend_jw *jw, const de_backend_json *v) {
    if (!v) {
        de_json_writer_null(core_w(jw));
        return;
    }
    de_json_writer_value(core_w(jw), de__bjson(v));
}

de_result de_backend_jw_create(const de_allocator *allocator, de_backend_jw **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_jw_create: NULL out");
    const de_allocator *a = allocator ? allocator : de_heap_allocator();
    de_backend_jw *jw = (de_backend_jw *)DE_ALLOC(a, sizeof *jw, 16, de__backend_tag());
    if (!jw)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_jw_create: no memory");
    de__jw_init(jw, a);
    jw->standalone = true;
    *out = jw;
    return DE_OK;
}

void de_backend_jw_destroy(de_backend_jw *jw) {
    if (!jw || !jw->standalone)
        return;
    const de_allocator *a = jw->w.buf.alloc;
    de__jw_free(jw);
    DE_FREE(a, jw, sizeof *jw);
}

de_result de_backend_jw_text(const de_backend_jw *jw, de_str *out) {
    if (!jw || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_jw_text: NULL argument");
    return de_json_writer_text(&jw->w, out);
}
