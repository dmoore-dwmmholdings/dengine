/*
 * fuzz_json: the backend JSON parser and writer (DENG-941, DBE-R34) on untrusted bytes.
 *
 * Byte 0: bits 0-5 give the depth limit (1..64); bits 6-7 the arena cap (none, 64 KiB, 4 KiB,
 * 256 bytes), so the out-of-memory paths run too. The rest is the JSON text. Besides "no crash, no
 * sanitizer report", each result is checked; a broken check aborts:
 *   - a parse error has a reason and an offset inside the text, and is DE_ERR_PARSE or (with a
 *     cap) DE_ERR_OUT_OF_MEMORY;
 *   - a parsed document nests at most the depth limit, every string and key is valid UTF-8, every
 *     number is finite, and an object has no duplicate keys;
 *   - writing the document back with the response writer and parsing that text gives the same
 *     document (same types, counts, keys, strings and numbers; "-0" may come back as 0).
 */
#include "de_fuzz.h"

#include "backend/backend_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_json: %s\n", what);
    abort();
}

static void validate(const de_json *v, u32 depth, u32 max_depth) {
    switch (v->type) {
    case DE_BACKEND_JSON_NULL:
    case DE_BACKEND_JSON_FALSE:
    case DE_BACKEND_JSON_TRUE:
        break;
    case DE_BACKEND_JSON_NUMBER:
        check(isfinite(v->n), "number not finite");
        break;
    case DE_BACKEND_JSON_STRING:
        check(v->slen == 0 || v->s != NULL, "string without bytes");
        check(de__utf8_valid(v->s ? v->s : "", v->slen), "string not UTF-8");
        break;
    case DE_BACKEND_JSON_ARRAY:
    case DE_BACKEND_JSON_OBJECT:
        check(depth < max_depth, "nested deeper than the limit");
        check(v->count == 0 || v->items != NULL, "container without items");
        for (u32 i = 0; i < v->count; ++i) {
            if (v->type == DE_BACKEND_JSON_OBJECT) {
                const de_str k = v->keys[i];
                check(de__utf8_valid(k.ptr ? k.ptr : "", k.len), "key not UTF-8");
                /* Duplicates are refused; checking all pairs is quadratic, so only small objects.
                 */
                if (v->count <= 64) {
                    for (u32 j = 0; j < i; ++j)
                        check(v->keys[j].len != k.len ||
                                  (k.len && memcmp(v->keys[j].ptr, k.ptr, k.len) != 0),
                              "duplicate key");
                }
            }
            validate(&v->items[i], depth + 1, max_depth);
        }
        break;
    default:
        check(0, "bad type");
    }
}

static void write_value(de_backend_jw *jw, const de_json *v) {
    switch (v->type) {
    case DE_BACKEND_JSON_NULL:
        de_backend_jw_null(jw);
        break;
    case DE_BACKEND_JSON_FALSE:
        de_backend_jw_bool(jw, false);
        break;
    case DE_BACKEND_JSON_TRUE:
        de_backend_jw_bool(jw, true);
        break;
    case DE_BACKEND_JSON_NUMBER:
        if (v->is_int)
            de_backend_jw_i64(jw, v->i);
        else
            de_backend_jw_f64(jw, v->n);
        break;
    case DE_BACKEND_JSON_STRING:
        de_backend_jw_string(jw, (de_str){v->s, v->slen});
        break;
    case DE_BACKEND_JSON_ARRAY:
        de_backend_jw_array_begin(jw);
        for (u32 i = 0; i < v->count; ++i)
            write_value(jw, &v->items[i]);
        de_backend_jw_array_end(jw);
        break;
    case DE_BACKEND_JSON_OBJECT:
        de_backend_jw_object_begin(jw);
        for (u32 i = 0; i < v->count; ++i) {
            de_backend_jw_key(jw, v->keys[i]);
            write_value(jw, &v->items[i]);
        }
        de_backend_jw_object_end(jw);
        break;
    default:
        break;
    }
}

static void same(const de_json *a, const de_json *b) {
    check(a->type == b->type, "round trip changed a type");
    switch (a->type) {
    case DE_BACKEND_JSON_NUMBER:
        if (a->is_int)
            check(b->is_int && a->i == b->i, "round trip changed an integer");
        else
            check(a->n == b->n, "round trip changed a number");
        break;
    case DE_BACKEND_JSON_STRING:
        check(a->slen == b->slen && (a->slen == 0 || memcmp(a->s, b->s, a->slen) == 0),
              "round trip changed a string");
        break;
    case DE_BACKEND_JSON_ARRAY:
    case DE_BACKEND_JSON_OBJECT:
        check(a->count == b->count, "round trip changed a count");
        for (u32 i = 0; i < a->count; ++i) {
            if (a->type == DE_BACKEND_JSON_OBJECT)
                check(a->keys[i].len == b->keys[i].len &&
                          (a->keys[i].len == 0 ||
                           memcmp(a->keys[i].ptr, b->keys[i].ptr, a->keys[i].len) == 0),
                      "round trip changed a key");
            same(&a->items[i], &b->items[i]);
        }
        break;
    default:
        break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    const u32 max_depth = 1u + (data[0] & 63u);
    static const size_t k_caps[4] = {0, 65536, 4096, 256};
    const size_t cap = k_caps[data[0] >> 6];
    const size_t len = size - 1;
    char *text = (char *)malloc(len ? len : 1);
    check(text != NULL, "no memory");
    if (len)
        memcpy(text, data + 1, len);

    de__barena arena;
    de__barena_init(&arena, de_heap_allocator(), cap, de__backend_tag());
    de_backend_json *root = NULL;
    de_backend_json_error err = {0, NULL};
    const de_result r = de__json_parse(&arena, (de_str){text, len}, max_depth, &root, &err);
    if (r != DE_OK) {
        if (r == DE_ERR_OUT_OF_MEMORY) {
            check(cap != 0, "out of memory without a cap");
            de_error_clear();
        } else {
            check(r == DE_ERR_PARSE, "unexpected parse result");
            check(err.reason != NULL && err.reason[0] != 0, "a parse error without a reason");
            check(err.offset <= len, "error offset outside the text");
        }
        de__barena_reset(&arena);
        free(text);
        return 0;
    }
    check(root != NULL, "no root");
    validate(de__bjson(root), 0, max_depth);

    /* Round trip through the writer (its own stack holds DE_JSON_DEPTH_MAX levels). */
    de_backend_jw *jw = NULL;
    check(de_backend_jw_create(de_heap_allocator(), &jw) == DE_OK, "writer create");
    write_value(jw, de__bjson(root));
    de_str out = {NULL, 0};
    check(de_backend_jw_text(jw, &out) == DE_OK, "writer failed on a parsed document");
    char *copy = (char *)malloc(out.len ? out.len : 1);
    check(copy != NULL, "no memory");
    if (out.len)
        memcpy(copy, out.ptr, out.len);
    const size_t copy_len = out.len;
    de_backend_jw_destroy(jw);

    de__barena arena2;
    de__barena_init(&arena2, de_heap_allocator(), 0, de__backend_tag());
    de_backend_json *root2 = NULL;
    de_backend_json_error err2 = {0, NULL};
    check(de__json_parse(&arena2, (de_str){copy, copy_len}, max_depth, &root2, &err2) == DE_OK,
          "the writer's text does not parse");
    same(de__bjson(root), de__bjson(root2));

    free(copy);
    de__barena_reset(&arena2);
    de__barena_reset(&arena);
    free(text);
    return 0;
}
