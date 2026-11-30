/* Unit tests: the public JSON API (de_json.h): parse, accessors, iteration, errors with line and
 * column, limits, arena parsing and the writer. DENG-986. */
#include "de_test.h"

#include <dengine/de_base.h>
#include <dengine/de_json.h>
#include <dengine/de_memory.h>

#include "test_counting_alloc.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static de_str cs(const char *s) {
    return (de_str){s, strlen(s)};
}

/* Parses `text` with the defaults; the test fails when it does not parse. */
static de_json_doc *parse_ok(const char *text) {
    de_json_doc *doc = NULL;
    de_json_error err;
    const de_result r = de_json_parse(NULL, cs(text), &doc, &err);
    EXPECT_EQ(r, DE_OK);
    EXPECT_TRUE(err.reason == NULL);
    return doc;
}

/* Parses `text` with `desc` and expects DE_ERR_PARSE; returns the error. */
static de_json_error parse_bad(const de_json_parse_desc *desc, const char *text) {
    de_json_doc *doc = (de_json_doc *)(uintptr_t)1;
    de_json_error err;
    memset(&err, 0, sizeof err);
    EXPECT_EQ(de_json_parse(desc, cs(text), &doc, &err), DE_ERR_PARSE);
    EXPECT_TRUE(doc == NULL);
    EXPECT_TRUE(err.reason != NULL);
    return err;
}

static bool str_eq(de_str s, const char *c) {
    return s.len == strlen(c) && (s.len == 0 || memcmp(s.ptr, c, s.len) == 0);
}

/* ---------- Parsing and accessors ---------- */

TEST(json, parse_scalars) {
    de_json_doc *doc = parse_ok(" null ");
    EXPECT_EQ(de_json_type_of(de_json_doc_root(doc)), DE_JSON_NULL);
    EXPECT_TRUE(de_json_is_null(de_json_doc_root(doc)));
    de_json_doc_destroy(doc);

    doc = parse_ok("true");
    bool b = false;
    EXPECT_TRUE(de_json_as_bool(de_json_doc_root(doc), &b));
    EXPECT_TRUE(b);
    de_json_doc_destroy(doc);

    doc = parse_ok("-12.5e1");
    f64 f = 0;
    EXPECT_TRUE(de_json_as_f64(de_json_doc_root(doc), &f));
    EXPECT_FLOAT_EQ(f, -125.0, 0.0);
    i64 i = 0;
    EXPECT_FALSE(de_json_as_i64(de_json_doc_root(doc), &i)); /* has an exponent */
    de_json_doc_destroy(doc);

    doc = parse_ok("\"h\\u00e9\\ud83d\\ude00\"");
    de_str s = {NULL, 0};
    EXPECT_TRUE(de_json_as_string(de_json_doc_root(doc), &s));
    EXPECT_TRUE(str_eq(s, "h\xc3\xa9\xf0\x9f\x98\x80"));
    EXPECT_EQ(s.ptr[s.len], '\0');
    de_json_doc_destroy(doc);
}

TEST(json, integers) {
    de_json_doc *doc = parse_ok("[9223372036854775807, -9223372036854775808, 4294967295, -1, 2.0]");
    const de_json *r = de_json_doc_root(doc);
    ASSERT_EQ(de_json_count(r), 5u);
    i64 i = 0;
    EXPECT_TRUE(de_json_as_i64(de_json_at(r, 0), &i));
    EXPECT_EQ(i, INT64_MAX);
    EXPECT_TRUE(de_json_as_i64(de_json_at(r, 1), &i));
    EXPECT_EQ(i, INT64_MIN);
    u32 u = 0;
    EXPECT_TRUE(de_json_as_u32(de_json_at(r, 2), &u));
    EXPECT_EQ(u, 4294967295u);
    i32 i32v = 0;
    EXPECT_FALSE(de_json_as_i32(de_json_at(r, 2), &i32v)); /* out of range */
    EXPECT_FALSE(de_json_as_u32(de_json_at(r, 3), &u));    /* negative */
    EXPECT_TRUE(de_json_as_i32(de_json_at(r, 3), &i32v));
    EXPECT_EQ(i32v, -1);
    EXPECT_EQ(de_json_i64_or(de_json_at(r, 4), 7), 7); /* "2.0" is not an integer */
    EXPECT_FLOAT_EQ(de_json_f64_or(de_json_at(r, 4), 0.0), 2.0, 0.0);
    de_json_doc_destroy(doc);
}

TEST(json, objects_and_defaults) {
    de_json_doc *doc = parse_ok("{\"name\":\"ship\",\"hp\":30,\"tags\":[\"a\",\"b\"],\"on\":false}");
    const de_json *r = de_json_doc_root(doc);
    EXPECT_EQ(de_json_type_of(r), DE_JSON_OBJECT);
    EXPECT_EQ(de_json_count(r), 4u);
    EXPECT_TRUE(str_eq(de_json_key_at(r, 2), "tags"));
    EXPECT_TRUE(str_eq(de_json_string_or(de_json_get(r, "name"), DE_STR("?")), "ship"));
    EXPECT_EQ(de_json_i64_or(de_json_get(r, "hp"), 0), 30);
    EXPECT_EQ(de_json_bool_or(de_json_get(r, "on"), true), false);
    EXPECT_TRUE(de_json_get(r, "missing") == NULL);
    EXPECT_TRUE(de_json_get_str(r, DE_STR("tags")) == de_json_at(r, 2));
    /* Missing values and wrong types give the defaults; NULL is safe everywhere. */
    EXPECT_EQ(de_json_i64_or(de_json_get(r, "missing"), -3), -3);
    EXPECT_TRUE(str_eq(de_json_string_or(de_json_get(r, "hp"), DE_STR("x")), "x"));
    EXPECT_EQ(de_json_count(NULL), 0u);
    EXPECT_TRUE(de_json_at(r, 99) == NULL);
    EXPECT_TRUE(de_json_get(NULL, "a") == NULL);
    EXPECT_EQ(de_json_type_of(NULL), DE_JSON_NULL);
    EXPECT_STREQ(de_json_type_name(DE_JSON_OBJECT), "object");
    EXPECT_STREQ(de_json_type_name(DE_JSON_STRING), "string");
    de_json_doc_destroy(doc);
}

TEST(json, iteration) {
    de_json_doc *doc = parse_ok("{\"x\":1,\"y\":[true,null],\"z\":\"s\"}");
    const de_json *r = de_json_doc_root(doc);
    const char *keys[] = {"x", "y", "z"};
    de_json_iter it = de_json_iter_begin(r);
    de_str k;
    const de_json *v;
    u32 n = 0;
    while (de_json_iter_next(&it, &k, &v)) {
        ASSERT_LT(n, 3u);
        EXPECT_TRUE(str_eq(k, keys[n]));
        EXPECT_TRUE(v == de_json_at(r, n));
        ++n;
    }
    EXPECT_EQ(n, 3u);

    it = de_json_iter_begin(de_json_get(r, "y"));
    n = 0;
    while (de_json_iter_next(&it, &k, &v)) {
        EXPECT_EQ(k.len, (size_t)0);
        ++n;
    }
    EXPECT_EQ(n, 2u);

    it = de_json_iter_begin(de_json_get(r, "z")); /* a scalar yields nothing */
    EXPECT_FALSE(de_json_iter_next(&it, NULL, NULL));
    it = de_json_iter_begin(NULL);
    EXPECT_FALSE(de_json_iter_next(&it, NULL, &v));
    de_json_doc_destroy(doc);
}

/* ---------- Errors ---------- */

TEST(json, errors_have_reason_line_and_column) {
    de_json_error e = parse_bad(NULL, "[1,\n 2,\n x]");
    EXPECT_STREQ(e.reason, "unexpected_character");
    EXPECT_EQ(e.offset, (size_t)9);
    EXPECT_EQ(e.line, 3u);
    EXPECT_EQ(e.column, 2u);

    /* Columns count code points: "é" is two bytes but one column. */
    e = parse_bad(NULL, "{\"\xc3\xa9\":1 2}");
    EXPECT_STREQ(e.reason, "expected_comma_or_brace");
    EXPECT_EQ(e.line, 1u);
    EXPECT_EQ(e.column, 8u);

    EXPECT_STREQ(parse_bad(NULL, "{\"a\":1,\"a\":2}").reason, "duplicate_key");
    EXPECT_STREQ(parse_bad(NULL, "[1] x").reason, "trailing_characters");
    EXPECT_STREQ(parse_bad(NULL, "01").reason, "leading_zero");
    EXPECT_STREQ(parse_bad(NULL, "\"\\x\"").reason, "invalid_escape");
    EXPECT_STREQ(parse_bad(NULL, "\"\\ud800\"").reason, "lone_surrogate");
    EXPECT_STREQ(parse_bad(NULL, "\"\xc0\xaf\"").reason, "invalid_utf8");
    EXPECT_STREQ(parse_bad(NULL, "\"a\nb\"").reason, "control_character_in_string");
    EXPECT_STREQ(parse_bad(NULL, "[1,]").reason, "unexpected_character");
    EXPECT_STREQ(parse_bad(NULL, "nul").reason, "invalid_literal");
    EXPECT_STREQ(parse_bad(NULL, "1e999").reason, "number_out_of_range");
    EXPECT_STREQ(parse_bad(NULL, "").reason, "unexpected_end");
    EXPECT_STREQ(parse_bad(NULL, "{\"a\" 1}").reason, "expected_colon");
    EXPECT_STREQ(parse_bad(NULL, "{1:2}").reason, "expected_key");

    char buf[64];
    e = parse_bad(NULL, "[1,\n 2,\n x]");
    const size_t need = de_json_error_format(&e, buf, sizeof buf);
    EXPECT_STREQ(buf, "line 3, column 2: unexpected_character");
    EXPECT_EQ(need, strlen(buf));
    char tiny[8];
    EXPECT_EQ(de_json_error_format(&e, tiny, sizeof tiny), need); /* cut, but says the full size */
    EXPECT_EQ(tiny[7], '\0');
}

TEST(json, parse_error_leaves_error_context_alone) {
    de_error_clear();
    (void)parse_bad(NULL, "{");
    EXPECT_TRUE(de_error_last() == NULL);
}

TEST(json, invalid_arguments) {
    de_json_doc *doc = NULL;
    EXPECT_EQ(de_json_parse(NULL, cs("1"), NULL, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_json_parse(NULL, (de_str){NULL, 3}, &doc, NULL), DE_ERR_INVALID_ARGUMENT);
    de_json_parse_desc d = {0};
    d.max_depth = DE_JSON_DEPTH_MAX + 1;
    EXPECT_EQ(de_json_parse(&d, cs("1"), &doc, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(doc == NULL);
    de_error_clear();
}

/* ---------- Limits ---------- */

static char *nested(u32 depth) {
    char *s = (char *)malloc(2u * depth + 1u);
    for (u32 i = 0; i < depth; ++i) {
        s[i] = '[';
        s[2u * depth - 1u - i] = ']';
    }
    s[2u * depth] = '\0';
    return s;
}

TEST(json, depth_limit) {
    char *s40 = nested(40);
    de_json_parse_desc d = {0};
    d.max_depth = 32;
    EXPECT_STREQ(parse_bad(&d, s40).reason, "too_deep");
    d.max_depth = 40;
    de_json_doc *doc = NULL;
    EXPECT_EQ(de_json_parse(&d, cs(s40), &doc, NULL), DE_OK);
    de_json_doc_destroy(doc);
    free(s40);

    /* The default is 64; the hard maximum 256 is never exceeded (no stack overflow). */
    char *s65 = nested(65);
    EXPECT_STREQ(parse_bad(NULL, s65).reason, "too_deep");
    free(s65);
    char *deep = nested(100000);
    d.max_depth = DE_JSON_DEPTH_MAX;
    EXPECT_STREQ(parse_bad(&d, deep).reason, "too_deep");
    free(deep);
}

TEST(json, size_limit) {
    de_json_parse_desc d = {0};
    d.max_input = 4;
    de_json_error e = parse_bad(&d, "[1,2]");
    EXPECT_STREQ(e.reason, "too_large");
    EXPECT_EQ(e.offset, (size_t)4);
    de_json_doc *doc = NULL;
    EXPECT_EQ(de_json_parse(&d, cs("[12]"), &doc, NULL), DE_OK);
    de_json_doc_destroy(doc);
    d.max_input = SIZE_MAX;
    EXPECT_EQ(de_json_parse(&d, cs("[12]"), &doc, NULL), DE_OK);
    de_json_doc_destroy(doc);
}

TEST(json, memory_cap_and_allocator) {
    test_counting_alloc ca;
    test_counting_init(&ca);
    de_json_parse_desc d = {0};
    d.allocator = &ca.iface;
    de_json_doc *doc = NULL;
    EXPECT_EQ(de_json_parse(&d, cs("{\"a\":[1,2,3],\"b\":\"text\"}"), &doc, NULL), DE_OK);
    EXPECT_GT(ca.live_bytes, (u64)0);
    EXPECT_GT(de_json_doc_memory(doc), (size_t)0);
    de_json_doc_destroy(doc);
    EXPECT_EQ(ca.live_bytes, (u64)0);
    EXPECT_EQ(ca.size_errors, (u64)0);

    /* A document over max_memory fails cleanly. */
    char *big = (char *)malloc(200002);
    big[0] = '[';
    for (u32 i = 0; i < 50000; ++i)
        memcpy(big + 1 + 4 * i, "1.5,", 4);
    big[200000] = ']'; /* replaces the last comma */
    big[200001] = '\0';
    d.max_memory = 64 * 1024;
    de_json_error e;
    EXPECT_EQ(de_json_parse(&d, cs(big), &doc, &e), DE_ERR_OUT_OF_MEMORY);
    EXPECT_STREQ(e.reason, "out_of_memory");
    EXPECT_TRUE(doc == NULL);
    EXPECT_EQ(ca.live_bytes, (u64)0);
    de_error_clear();
    d.max_memory = 0;
    EXPECT_EQ(de_json_parse(&d, cs(big), &doc, &e), DE_OK);
    EXPECT_EQ(de_json_count(de_json_doc_root(doc)), 50000u);
    de_json_doc_destroy(doc);
    free(big);

    /* A failing allocator is out of memory, never a crash or a leak. */
    for (i64 budget = 0; budget < 4; ++budget) {
        ca.fail_after = budget;
        const de_result r = de_json_parse(&d, cs("{\"k\":[\"v\",[1,2]]}"), &doc, NULL);
        if (r == DE_OK)
            de_json_doc_destroy(doc);
        else
            EXPECT_EQ(r, DE_ERR_OUT_OF_MEMORY);
        de_error_clear();
    }
    ca.fail_after = -1;
    EXPECT_EQ(ca.live_bytes, (u64)0);
}

TEST(json, arena_parse) {
    de_arena *arena = NULL;
    de_arena_desc ad = {0};
    ad.reserve_bytes = (size_t)1 << 24;
    ASSERT_EQ(de_arena_create(&ad, &arena), DE_OK);
    const de_arena_mark m0 = de_arena_mark_get(arena);

    const de_json *v = NULL;
    de_json_error e;
    EXPECT_EQ(de_json_parse_arena(arena, NULL, cs("{\"a\":[1,{\"b\":null}]}"), &v, &e), DE_OK);
    ASSERT_TRUE(v != NULL);
    EXPECT_EQ(de_json_count(de_json_get(v, "a")), 2u);
    const de_arena_mark m1 = de_arena_mark_get(arena);

    /* A failed parse leaves the arena where it was. */
    const de_json *bad = (const de_json *)(uintptr_t)1;
    EXPECT_EQ(de_json_parse_arena(arena, NULL, cs("{\"a\":[1,2,"), &bad, &e), DE_ERR_PARSE);
    EXPECT_TRUE(bad == NULL);
    EXPECT_STREQ(e.reason, "unexpected_end");
    EXPECT_EQ(de_arena_mark_get(arena).pos, m1.pos);
    de_arena_reset_to(arena, m0);
    de_arena_destroy(arena);
}

/* ---------- Writer ---------- */

static const char *text_of(de_json_writer *w) {
    de_str t = {NULL, 0};
    if (de_json_writer_text(w, &t) != DE_OK)
        return NULL;
    return t.ptr;
}

TEST(json, writer_compact) {
    de_json_writer *w = NULL;
    ASSERT_EQ(de_json_writer_create(NULL, &w), DE_OK);
    de_json_writer_object_begin(w);
    de_json_writer_key_cstr(w, "n");
    de_json_writer_i64(w, -42);
    de_json_writer_key_cstr(w, "u");
    de_json_writer_u64(w, UINT64_MAX);
    de_json_writer_key_cstr(w, "s");
    de_json_writer_cstr(w, "q\"\\\n\x01");
    de_json_writer_key_cstr(w, "a");
    de_json_writer_array_begin(w);
    de_json_writer_f64(w, 0.5);
    de_json_writer_f64(w, 0.1);
    de_json_writer_bool(w, true);
    de_json_writer_null(w);
    de_json_writer_cstr(w, NULL);
    de_json_writer_array_end(w);
    de_json_writer_key_cstr(w, "e");
    de_json_writer_object_begin(w);
    de_json_writer_object_end(w);
    de_json_writer_object_end(w);
    EXPECT_STREQ(text_of(w), "{\"n\":-42,\"u\":18446744073709551615,\"s\":\"q\\\"\\\\\\n\\u0001\","
                             "\"a\":[0.5,0.1,true,null,null],\"e\":{}}");
    de_json_writer_destroy(w);
}

TEST(json, writer_pretty) {
    de_json_writer_desc wd = {0};
    wd.pretty = true;
    de_json_writer *w = NULL;
    ASSERT_EQ(de_json_writer_create(&wd, &w), DE_OK);
    de_json_writer_object_begin(w);
    de_json_writer_key_cstr(w, "a");
    de_json_writer_i64(w, 1);
    de_json_writer_key_cstr(w, "b");
    de_json_writer_array_begin(w);
    de_json_writer_i64(w, 2);
    de_json_writer_array_begin(w);
    de_json_writer_array_end(w);
    de_json_writer_array_end(w);
    de_json_writer_object_end(w);
    EXPECT_STREQ(text_of(w), "{\n  \"a\": 1,\n  \"b\": [\n    2,\n    []\n  ]\n}");

    de_json_writer_reset(w);
    de_json_writer_i64(w, 7);
    EXPECT_STREQ(text_of(w), "7");
    de_json_writer_destroy(w);

    wd.indent = 4;
    ASSERT_EQ(de_json_writer_create(&wd, &w), DE_OK);
    de_json_writer_array_begin(w);
    de_json_writer_null(w);
    de_json_writer_array_end(w);
    EXPECT_STREQ(text_of(w), "[\n    null\n]");
    de_json_writer_destroy(w);

    wd.indent = 17;
    EXPECT_EQ(de_json_writer_create(&wd, &w), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

TEST(json, writer_misuse_fails) {
    de_json_writer *w = NULL;
    ASSERT_EQ(de_json_writer_create(NULL, &w), DE_OK);
    de_str t;

    de_json_writer_object_begin(w);
    de_json_writer_i64(w, 1); /* a value without a key */
    EXPECT_TRUE(de_json_writer_failed(w));
    EXPECT_EQ(de_json_writer_text(w, &t), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();

    de_json_writer_reset(w);
    EXPECT_FALSE(de_json_writer_failed(w));
    de_json_writer_array_begin(w);
    EXPECT_EQ(de_json_writer_text(w, &t), DE_ERR_INVALID_ARGUMENT); /* not complete */
    de_error_clear();
    de_json_writer_key_cstr(w, "k"); /* a key in an array */
    EXPECT_TRUE(de_json_writer_failed(w));

    de_json_writer_reset(w);
    de_json_writer_f64(w, INFINITY);
    EXPECT_TRUE(de_json_writer_failed(w));
    de_json_writer_reset(w);
    de_json_writer_f64(w, NAN);
    EXPECT_TRUE(de_json_writer_failed(w));

    de_json_writer_reset(w);
    de_json_writer_string(w, (de_str){"\xff", 1}); /* not UTF-8 */
    EXPECT_TRUE(de_json_writer_failed(w));

    de_json_writer_reset(w);
    de_json_writer_i64(w, 1);
    de_json_writer_i64(w, 2); /* a second top-level value */
    EXPECT_TRUE(de_json_writer_failed(w));

    de_json_writer_reset(w);
    de_json_writer_array_end(w); /* nothing open */
    EXPECT_TRUE(de_json_writer_failed(w));
    de_json_writer_destroy(w);

    /* Too deep for the writer's limit. */
    de_json_writer_desc wd = {0};
    wd.max_depth = 2;
    ASSERT_EQ(de_json_writer_create(&wd, &w), DE_OK);
    de_json_writer_array_begin(w);
    de_json_writer_array_begin(w);
    EXPECT_FALSE(de_json_writer_failed(w));
    de_json_writer_array_begin(w);
    EXPECT_TRUE(de_json_writer_failed(w));
    de_json_writer_destroy(w);

    /* NULL writers are ignored. */
    de_json_writer_null(NULL);
    de_json_writer_destroy(NULL);
    EXPECT_TRUE(de_json_writer_failed(NULL));
}

TEST(json, f64_round_trips) {
    static const f64 k_values[] = {0.0, -0.0, 1.0, 0.1, 1.0 / 3.0, 1e300, -2.5e-308,
                                   5e-324, 1.7976931348623157e308, 123456789.125, 0.30000000000000004};
    de_json_writer *w = NULL;
    ASSERT_EQ(de_json_writer_create(NULL, &w), DE_OK);
    for (size_t i = 0; i < sizeof k_values / sizeof k_values[0]; ++i) {
        de_json_writer_reset(w);
        de_json_writer_f64(w, k_values[i]);
        de_str t = {NULL, 0};
        ASSERT_EQ(de_json_writer_text(w, &t), DE_OK);
        de_json_doc *doc = NULL;
        ASSERT_EQ(de_json_parse(NULL, t, &doc, NULL), DE_OK);
        EXPECT_TRUE(de_json_f64_or(de_json_doc_root(doc), 99.0) == k_values[i]);
        de_json_doc_destroy(doc);
    }
    de_json_writer_reset(w);
    de_json_writer_f64(w, 0.1);
    EXPECT_STREQ(text_of(w), "0.1");
    de_json_writer_destroy(w);
}

TEST(json, document_round_trip_pretty_and_compact) {
    const char *src = "{\"id\":7,\"name\":\"\xe2\x82\xac\\t\",\"pos\":[1.25,-3,1e-7],"
                      "\"flags\":{\"a\":true,\"b\":null},\"list\":[[],{},[[1]]]}";
    de_json_doc *a = parse_ok(src);
    for (int pretty = 0; pretty < 2; ++pretty) {
        de_json_writer_desc wd = {0};
        wd.pretty = pretty != 0;
        de_json_writer *w = NULL;
        ASSERT_EQ(de_json_writer_create(&wd, &w), DE_OK);
        de_json_writer_value(w, de_json_doc_root(a));
        de_str t = {NULL, 0};
        ASSERT_EQ(de_json_writer_text(w, &t), DE_OK);
        de_json_doc *b = NULL;
        ASSERT_EQ(de_json_parse(NULL, t, &b, NULL), DE_OK);
        /* Writing the reparsed document gives the same text again. */
        de_json_writer *w2 = NULL;
        ASSERT_EQ(de_json_writer_create(&wd, &w2), DE_OK);
        de_json_writer_value(w2, de_json_doc_root(b));
        de_str t2 = {NULL, 0};
        ASSERT_EQ(de_json_writer_text(w2, &t2), DE_OK);
        EXPECT_EQ(t.len, t2.len);
        EXPECT_TRUE(t.len == t2.len && memcmp(t.ptr, t2.ptr, t.len) == 0);
        if (!pretty)
            EXPECT_STREQ(t.ptr, "{\"id\":7,\"name\":\"\xe2\x82\xac\\t\",\"pos\":[1.25,-3,1e-07],"
                                "\"flags\":{\"a\":true,\"b\":null},\"list\":[[],{},[[1]]]}");
        de_json_writer_destroy(w2);
        de_json_writer_destroy(w);
        de_json_doc_destroy(b);
    }
    de_json_doc_destroy(a);
}
