/* JSON parser and writer of the backend (DBE-R1: UTF-8 JSON requests and responses; DBE-R30:
 * per-value caps and "\u0000" handling, DENG-1025). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_memory.h>

#include "backend/backend_internal.h"
#include "de_test.h"

static de_backend_json_doc *parse(const char *text, de_backend_json_error *err) {
    de_backend_json_doc *doc = NULL;
    de_backend_json_error e = {0, NULL};
    const de_result r = de_backend_json_parse(NULL, de_str_from_cstr(text), 0, &doc, &e);
    if (err)
        *err = e;
    return r == DE_OK ? doc : NULL;
}

static const char *reason_of(const char *text) {
    de_backend_json_error e = {0, NULL};
    de_backend_json_doc *doc = parse(text, &e);
    if (doc) {
        de_backend_json_doc_destroy(doc);
        return "ok";
    }
    return e.reason ? e.reason : "(null)";
}

TEST(backend_json, parse_values) {
    de_backend_json_doc *doc =
        parse("{\"a\":[1,-2.5e3,true,false,null],\"s\":\"h\\u00e9\\ud83d\\ude00\\n\",\"o\":{}}",
              NULL);
    ASSERT_TRUE(doc != NULL);
    const de_backend_json *root = de_backend_json_doc_root(doc);
    ASSERT_EQ(de_backend_json_type_of(root), DE_BACKEND_JSON_OBJECT);
    EXPECT_EQ(de_backend_json_count(root), 3u);
    const de_backend_json *a = de_backend_json_get(root, "a");
    ASSERT_EQ(de_backend_json_count(a), 5u);
    i64 v = 0;
    EXPECT_TRUE(de_backend_json_i64(de_backend_json_at(a, 0), &v));
    EXPECT_EQ(v, 1);
    EXPECT_FLOAT_EQ(de_backend_json_number(de_backend_json_at(a, 1)), -2500.0, 1e-9);
    EXPECT_FALSE(de_backend_json_i64(de_backend_json_at(a, 1), &v));
    EXPECT_TRUE(de_backend_json_bool(de_backend_json_at(a, 2)));
    EXPECT_EQ(de_backend_json_type_of(de_backend_json_at(a, 4)), DE_BACKEND_JSON_NULL);
    const de_str s = de_backend_json_string(de_backend_json_get(root, "s"));
    EXPECT_EQ(s.len, (size_t)8);
    EXPECT_MEMEQ(s.ptr, "h\xc3\xa9\xf0\x9f\x98\x80\n", 8);
    EXPECT_TRUE(de_backend_json_get(root, "missing") == NULL);
    de_backend_json_doc_destroy(doc);
}

TEST(backend_json, rejects_bad_input) {
    EXPECT_STREQ(reason_of("{\"a\":1,\"a\":2}"), "duplicate_key");
    EXPECT_STREQ(reason_of("[1] x"), "trailing_characters");
    EXPECT_TRUE(strcmp(reason_of("01"), "ok") != 0);
    EXPECT_TRUE(strcmp(reason_of("[1,]"), "ok") != 0);
    EXPECT_TRUE(strcmp(reason_of("\"\xc0\xaf\""), "ok") != 0);      /* overlong UTF-8 */
    EXPECT_TRUE(strcmp(reason_of("\"\\ud800\""), "ok") != 0);       /* lone surrogate */
    EXPECT_TRUE(strcmp(reason_of("\"a\x01\""), "ok") != 0);         /* raw control */
    EXPECT_TRUE(strcmp(reason_of("'a'"), "ok") != 0);
    EXPECT_TRUE(strcmp(reason_of(""), "ok") != 0);
    EXPECT_STREQ(reason_of("[]"), "ok");
}

TEST(backend_json, depth_limit) {
    char deep[80];
    memset(deep, '[', 40);
    memset(deep + 40, ']', 40);
    de_backend_json_doc *doc = NULL;
    de_backend_json_error e = {0, NULL};
    EXPECT_NE(de_backend_json_parse(NULL, (de_str){deep, 80}, 32, &doc, &e), DE_OK);
    EXPECT_STREQ(e.reason, "too_deep");
    de_error_clear();
    ASSERT_EQ(de_backend_json_parse(NULL, (de_str){deep, 80}, 64, &doc, &e), DE_OK);
    de_backend_json_doc_destroy(doc);
}

TEST(backend_json, writer_roundtrip) {
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("n"));
    de_backend_jw_i64(jw, -42);
    de_backend_jw_key(jw, DE_STR("s"));
    de_backend_jw_string(jw, DE_STR("q\"\\\n\x01"));
    de_backend_jw_key(jw, DE_STR("a"));
    de_backend_jw_array_begin(jw);
    de_backend_jw_f64(jw, 0.5);
    de_backend_jw_bool(jw, true);
    de_backend_jw_null(jw);
    de_backend_jw_cstr(jw, NULL);
    de_backend_jw_array_end(jw);
    de_backend_jw_object_end(jw);
    de_str text = {NULL, 0};
    ASSERT_EQ(de_backend_jw_text(jw, &text), DE_OK);
    EXPECT_TRUE(de_str_eq(
        text, DE_STR("{\"n\":-42,\"s\":\"q\\\"\\\\\\n\\u0001\",\"a\":[0.5,true,null,null]}")));
    de_backend_json_doc *doc = NULL;
    de_backend_json_error e = {0, NULL};
    ASSERT_EQ(de_backend_json_parse(NULL, text, 0, &doc, &e), DE_OK);
    de_backend_json_doc_destroy(doc);
    de_backend_jw_destroy(jw);
}

TEST(backend_json, writer_refuses_misuse) {
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    de_backend_jw_object_begin(jw);
    de_backend_jw_i64(jw, 1); /* a value with no key */
    de_str text = {NULL, 0};
    EXPECT_NE(de_backend_jw_text(jw, &text), DE_OK);
    de_error_clear();
    de_backend_jw_destroy(jw);

    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    de_backend_jw_f64(jw, HUGE_VAL); /* +inf */
    EXPECT_NE(de_backend_jw_text(jw, &text), DE_OK);
    de_error_clear();
    de_backend_jw_destroy(jw);
}

/* ---------- Per-value caps (DENG-1025, DBE-R30) ---------- */

/* Parses `n` bytes into a fresh arena with `lim` (NULL = the backend defaults). Returns "ok" or
 * the reason. */
static const char *capped_n(const char *text, size_t n, const de__json_limits *lim) {
    de__barena a;
    de__barena_init(&a, de_heap_allocator(), 0, de__backend_tag());
    de_backend_json *root = NULL;
    de_backend_json_error e = {0, NULL};
    const de_result r = de__json_parse_capped(&a, (de_str){text, n}, 32, lim, &root, &e);
    de__barena_reset(&a);
    if (r == DE_OK)
        return "ok";
    if (r == DE_ERR_OUT_OF_MEMORY)
        de_error_clear();
    return e.reason ? e.reason : "(null)";
}

static const char *capped(const char *text, const de__json_limits *lim) {
    return capped_n(text, strlen(text), lim);
}

TEST(backend_json, string_cap_boundary) {
    const de__json_limits lim = {4, 0, 0, true, 0};
    EXPECT_STREQ(capped("\"abcd\"", &lim), "ok");
    EXPECT_STREQ(capped("\"abcde\"", &lim), "string_too_long");
    EXPECT_STREQ(capped("\"\"", &lim), "ok");
    /* Keys count too. */
    EXPECT_STREQ(capped("{\"abcd\":1}", &lim), "ok");
    EXPECT_STREQ(capped("{\"abcde\":1}", &lim), "string_too_long");
    /* The cap counts decoded bytes, not the escapes as written. */
    EXPECT_STREQ(capped("\"\\u00e9\\u00e9\"", &lim), "ok");             /* 4 bytes */
    EXPECT_STREQ(capped("\"\\u00e9\\u00e9a\"", &lim), "string_too_long"); /* 5 bytes */
    EXPECT_STREQ(capped("\"\\ud83d\\ude00\"", &lim), "ok");             /* 4 bytes */
    EXPECT_STREQ(capped("\"\\ud83d\\ude00a\"", &lim), "string_too_long");
    EXPECT_STREQ(capped("\"\\u20aca\"", &lim), "ok"); /* 3 + 1 */
    EXPECT_STREQ(capped("\"\\u20acab\"", &lim), "string_too_long");
    EXPECT_STREQ(capped("\"\\n\\t\\\\\\\"\"", &lim), "ok");
    EXPECT_STREQ(capped("\"\\n\\t\\\\\\\"x\"", &lim), "string_too_long");
    /* Raw UTF-8 counts its bytes. */
    EXPECT_STREQ(capped("\"\xc3\xa9\xc3\xa9\"", &lim), "ok");
    EXPECT_STREQ(capped("\"\xc3\xa9\xc3\xa9x\"", &lim), "string_too_long");
}

TEST(backend_json, string_cap_error_offset) {
    const de__json_limits lim = {4, 0, 0, true, 0};
    de__barena a;
    de__barena_init(&a, de_heap_allocator(), 0, de__backend_tag());
    de_backend_json *root = NULL;
    de_backend_json_error e = {0, NULL};
    EXPECT_EQ(de__json_parse_capped(&a, DE_STR("[1,\"abcde\"]"), 32, &lim, &root, &e),
              DE_ERR_PARSE);
    EXPECT_STREQ(e.reason, "string_too_long");
    EXPECT_EQ(e.offset, (size_t)4); /* just after the opening quote */
    de__barena_reset(&a);
}

TEST(backend_json, array_cap_boundary) {
    const de__json_limits lim = {0, 3, 0, true, 0};
    EXPECT_STREQ(capped("[1,2,3]", &lim), "ok");
    EXPECT_STREQ(capped("[1,2,3,4]", &lim), "too_many_elements");
    EXPECT_STREQ(capped("[]", &lim), "ok");
    /* Per array: nested arrays each get the cap. */
    EXPECT_STREQ(capped("[[1,2,3],[1,2,3],[1,2,3]]", &lim), "ok");
    EXPECT_STREQ(capped("[[1,2,3],[1,2,3,4]]", &lim), "too_many_elements");
    /* The array cap does not apply to objects. */
    EXPECT_STREQ(capped("{\"a\":1,\"b\":2,\"c\":3,\"d\":4}", &lim), "ok");
}

TEST(backend_json, member_cap_boundary) {
    const de__json_limits lim = {0, 0, 2, true, 0};
    EXPECT_STREQ(capped("{\"a\":1,\"b\":2}", &lim), "ok");
    EXPECT_STREQ(capped("{\"a\":1,\"b\":2,\"c\":3}", &lim), "too_many_members");
    EXPECT_STREQ(capped("{}", &lim), "ok");
    EXPECT_STREQ(capped("{\"a\":{\"x\":1,\"y\":2},\"b\":{\"x\":1,\"y\":2,\"z\":3}}", &lim),
                 "too_many_members");
    EXPECT_STREQ(capped("[1,2,3,4,5]", &lim), "ok");
}

/* The whole-document value cap (DENG-1149): the root, every element and every member value
 * count; keys do not. At the boundary and one over. */
TEST(backend_json, values_cap_boundary) {
    const de__json_limits lim = {0, 0, 0, true, 4};
    EXPECT_STREQ(capped("[1,2,3]", &lim), "ok");             /* 4 */
    EXPECT_STREQ(capped("[1,2,3,4]", &lim), "too_many_values"); /* 5 */
    EXPECT_STREQ(capped("1", &lim), "ok");
    EXPECT_STREQ(capped("{\"a\":1,\"b\":2,\"c\":3}", &lim), "ok");
    EXPECT_STREQ(capped("{\"a\":1,\"b\":2,\"c\":3,\"d\":4}", &lim), "too_many_values");
    /* Nested containers each count, and the total spans them. */
    EXPECT_STREQ(capped("[[],[1]]", &lim), "ok");
    EXPECT_STREQ(capped("[[1],[1]]", &lim), "too_many_values");
    EXPECT_STREQ(capped("{\"a\":{\"b\":{\"c\":0}}}", &lim), "ok");
    EXPECT_STREQ(capped("{\"a\":{\"b\":{\"c\":[0]}}}", &lim), "too_many_values");
    const de__json_limits one = {0, 0, 0, true, 1};
    EXPECT_STREQ(capped("[]", &one), "ok");
    EXPECT_STREQ(capped("[0]", &one), "too_many_values");
    /* The error offset points at the value that would be one too many. */
    de__barena a;
    de__barena_init(&a, de_heap_allocator(), 0, de__backend_tag());
    de_backend_json_error e = {0, NULL};
    de_backend_json *root = NULL;
    EXPECT_EQ(de__json_parse_capped(&a, DE_STR("[1,2,3, 4]"), 32, &lim, &root, &e), DE_ERR_PARSE);
    EXPECT_STREQ(e.reason, "too_many_values");
    EXPECT_EQ(e.offset, (size_t)8);
    de__barena_reset(&a);
}

/* The default value cap of de__json_parse: DE_BACKEND_JSON_VALUES_DEFAULT values, then one more. */
TEST(backend_json, default_values_cap) {
    const u32 vn = DE_BACKEND_JSON_VALUES_DEFAULT;
    /* Arrays of at most DE_BACKEND_JSON_ARRAY_DEFAULT - 1 zeros inside one outer array. */
    const u32 per = DE_BACKEND_JSON_ARRAY_DEFAULT - 1;
    const size_t cap = (size_t)vn * 2 + 64;
    char *t = malloc(cap);
    ASSERT_TRUE(t != NULL);
    for (int over = 0; over < 2; ++over) {
        const u32 leaves_total = vn + (u32)over; /* root + inner arrays + zeros */
        u32 inner = 0;
        while (1 + inner + (u32)((size_t)inner * per) < leaves_total)
            inner++;
        u32 zeros = leaves_total - 1 - inner;
        size_t n = 0;
        t[n++] = '[';
        for (u32 i = 0; i < inner; ++i) {
            if (i)
                t[n++] = ',';
            t[n++] = '[';
            const u32 k = zeros < per ? zeros : per;
            for (u32 j = 0; j < k; ++j) {
                if (j)
                    t[n++] = ',';
                t[n++] = '0';
            }
            zeros -= k;
            t[n++] = ']';
        }
        t[n++] = ']';
        ASSERT_TRUE(n <= cap);
        EXPECT_STREQ(capped_n(t, n, NULL), over ? "too_many_values" : "ok");
    }
    free(t);
}

/* "\u0000" is refused in strings and keys of untrusted input; the trusted parse keeps it. */
TEST(backend_json, nul_escape) {
    const de__json_limits strict = {0, 0, 0, true, 0};
    EXPECT_STREQ(capped("\"a\\u0000b\"", &strict), "nul_in_string");
    EXPECT_STREQ(capped("{\"k\\u0000\":1}", &strict), "nul_in_string");
    EXPECT_STREQ(capped("\"\\u0001\"", &strict), "ok");
    EXPECT_STREQ(capped("\"a\\u0000b\"", NULL), "nul_in_string"); /* the defaults refuse it */
    const de__json_limits none = {0, 0, 0, false, 0};
    EXPECT_STREQ(capped("\"a\\u0000b\"", &none), "ok");
    de_backend_json_doc *doc = NULL;
    ASSERT_EQ(de_backend_json_parse(NULL, DE_STR("\"a\\u0000b\""), 0, &doc, NULL), DE_OK);
    EXPECT_EQ(de_backend_json_string(de_backend_json_doc_root(doc)).len, (size_t)3);
    de_backend_json_doc_destroy(doc);
}

/* The defaults of de__json_parse, each at the boundary and one over. */
TEST(backend_json, default_caps) {
    const size_t sn = DE_BACKEND_JSON_STRING_DEFAULT;
    char *s = malloc(sn + 3);
    ASSERT_TRUE(s != NULL);
    s[0] = '"';
    memset(s + 1, 'a', sn + 1);
    s[sn + 1] = '"';
    EXPECT_STREQ(capped_n(s, sn + 2, NULL), "ok");
    s[sn + 1] = 'a';
    s[sn + 2] = '"';
    EXPECT_STREQ(capped_n(s, sn + 3, NULL), "string_too_long");
    free(s);

    const u32 an = DE_BACKEND_JSON_ARRAY_DEFAULT;
    char *arr = malloc((size_t)an * 2 + 3);
    ASSERT_TRUE(arr != NULL);
    arr[0] = '[';
    for (u32 i = 0; i <= an; ++i) {
        arr[1 + 2 * i] = '0';
        arr[2 + 2 * i] = ',';
    }
    arr[(size_t)an * 2] = ']';
    EXPECT_STREQ(capped_n(arr, (size_t)an * 2 + 1, NULL), "ok");
    arr[(size_t)an * 2] = ',';
    arr[(size_t)an * 2 + 2] = ']';
    EXPECT_STREQ(capped_n(arr, (size_t)an * 2 + 3, NULL), "too_many_elements");
    free(arr);

    const u32 mn = DE_BACKEND_JSON_MEMBERS_DEFAULT;
    const size_t cap = (size_t)(mn + 1) * 12 + 2;
    char *obj = malloc(cap);
    ASSERT_TRUE(obj != NULL);
    size_t n = 0;
    obj[n++] = '{';
    for (u32 i = 0; i < mn; ++i)
        n += (size_t)snprintf(obj + n, cap - n, "%s\"%05u\":0", i ? "," : "", (unsigned)i);
    obj[n] = '}';
    EXPECT_STREQ(capped_n(obj, n + 1, NULL), "ok");
    n += (size_t)snprintf(obj + n, cap - n, ",\"%05u\":0", (unsigned)mn);
    obj[n] = '}';
    EXPECT_STREQ(capped_n(obj, n + 1, NULL), "too_many_members");
    free(obj);
}
