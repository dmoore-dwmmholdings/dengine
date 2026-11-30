/*
 * fuzz_json_core: the public JSON parser and writer (de_json.h, DENG-986) on untrusted bytes.
 *
 * Byte 0: bits 0-5 give the depth limit (1..64); bit 6 picks the pretty writer; bit 7 caps the
 * document at 4 KiB, so the out-of-memory path runs too. The rest is the JSON text. Besides "no
 * crash, no sanitizer report", each result is checked; a broken check aborts:
 *   - a parse error is DE_ERR_PARSE (or DE_ERR_OUT_OF_MEMORY with the cap), has a reason, an
 *     offset inside the text, and the line and column that the offset gives;
 *   - the same text parsed into an arena gives the same result;
 *   - writing the document and parsing that text gives a document that writes the same text.
 */
#include "de_fuzz.h"

#include <dengine/de_base.h>
#include <dengine/de_json.h>
#include <dengine/de_memory.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_json_core: %s\n", what);
    abort();
}

/* The line and column of `offset`, as de_json_error documents them. */
static void line_col(const char *p, size_t offset, u32 *line, u32 *col) {
    u32 l = 1, c = 1;
    for (size_t i = 0; i < offset; ++i) {
        if (p[i] == '\n') {
            ++l;
            c = 1;
        } else if (((unsigned char)p[i] & 0xC0u) != 0x80u) {
            ++c;
        }
    }
    *line = l;
    *col = c;
}

/* Writes `v` compact or pretty into a malloc'd copy. */
static char *write_copy(const de_json *v, bool pretty, size_t *len) {
    de_json_writer_desc wd = {0};
    wd.pretty = pretty;
    wd.max_depth = DE_JSON_DEPTH_MAX;
    de_json_writer *w = NULL;
    check(de_json_writer_create(&wd, &w) == DE_OK, "writer create");
    de_json_writer_value(w, v);
    de_str t = {NULL, 0};
    check(de_json_writer_text(w, &t) == DE_OK, "writer failed on a parsed document");
    char *copy = (char *)malloc(t.len + 1);
    check(copy != NULL, "no memory");
    memcpy(copy, t.ptr, t.len + 1);
    *len = t.len;
    de_json_writer_destroy(w);
    return copy;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    de_json_parse_desc d = {0};
    d.max_depth = 1u + (data[0] & 63u);
    d.max_memory = (data[0] & 0x80u) ? 4096u : 0u;
    const bool pretty = (data[0] & 0x40u) != 0;
    const size_t len = size - 1;
    char *text = (char *)malloc(len ? len : 1);
    check(text != NULL, "no memory");
    if (len)
        memcpy(text, data + 1, len);
    const de_str in = {text, len};

    de_json_doc *doc = NULL;
    de_json_error err;
    const de_result r = de_json_parse(&d, in, &doc, &err);

    /* The arena path agrees (it has no memory cap: compare only parse results). */
    de_arena *arena = NULL;
    de_arena_desc ad = {0};
    ad.reserve_bytes = (size_t)256 << 20;
    check(de_arena_create(&ad, &arena) == DE_OK, "arena create");
    const de_json *av = NULL;
    de_json_error aerr;
    const de_result ar = de_json_parse_arena(arena, &d, in, &av, &aerr);
    if (r != DE_ERR_OUT_OF_MEMORY) {
        check(ar == r, "arena parse disagrees");
        if (r == DE_ERR_PARSE)
            check(aerr.offset == err.offset && strcmp(aerr.reason, err.reason) == 0,
                  "arena parse error differs");
    }

    if (r != DE_OK) {
        check(doc == NULL, "a failed parse returned a document");
        check(r == DE_ERR_PARSE || (r == DE_ERR_OUT_OF_MEMORY && d.max_memory != 0),
              "unexpected parse result");
        check(err.reason != NULL && err.reason[0] != 0, "a parse error without a reason");
        check(err.offset <= len, "error offset outside the text");
        u32 l, c;
        line_col(text, err.offset, &l, &c);
        check(err.line == l && err.column == c, "wrong line or column");
        de_error_clear();
    } else {
        check(doc != NULL && de_json_doc_root(doc) != NULL, "no root");
        size_t n1 = 0, n2 = 0;
        char *t1 = write_copy(de_json_doc_root(doc), pretty, &n1);
        de_json_doc *doc2 = NULL;
        de_json_parse_desc d2 = {0};
        d2.max_depth = DE_JSON_DEPTH_MAX;
        d2.max_input = SIZE_MAX;
        check(de_json_parse(&d2, (de_str){t1, n1}, &doc2, NULL) == DE_OK,
              "the writer's text does not parse");
        char *t2 = write_copy(de_json_doc_root(doc2), pretty, &n2);
        check(n1 == n2 && memcmp(t1, t2, n1) == 0, "round trip changed the text");
        if (ar == DE_OK) {
            size_t n3 = 0;
            char *t3 = write_copy(av, pretty, &n3);
            check(n1 == n3 && memcmp(t1, t3, n1) == 0, "arena document differs");
            free(t3);
        }
        free(t2);
        free(t1);
        de_json_doc_destroy(doc2);
        de_json_doc_destroy(doc);
    }
    de_arena_destroy(arena);
    free(text);
    return 0;
}
