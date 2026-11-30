/* JSON parser and writer of the backend (DBE-R1: UTF-8 JSON requests and responses). */
#include <math.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_memory.h>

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
