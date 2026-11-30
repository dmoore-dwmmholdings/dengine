/* json.c: strict RFC 8259 JSON for the backend (DENG-938, DBE-R1; DBE §8: UTF-8 JSON, depth 32).
 *
 * The parser is recursive descent with an explicit depth limit, decodes strings into the arena,
 * validates UTF-8 and surrogate pairs, and refuses duplicate object keys. A parse error is request
 * input, not an engine fault, so it fills de_backend_json_error and never sets the thread error
 * context. The writer escapes strings and refuses calls in the wrong order. */
#include "backend/backend_internal.h"

#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- UTF-8 ---------- */

/* Decodes one UTF-8 sequence at p[0..n). Returns its length (1..4) and the code point, or 0 when
 * the sequence is invalid (overlong, a surrogate, above U+10FFFF, truncated). */
static size_t utf8_decode(const unsigned char *p, size_t n, u32 *cp) {
    const unsigned char c = p[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    size_t len;
    u32 v, min;
    if (c >= 0xC2 && c <= 0xDF) {
        len = 2;
        v = c & 0x1Fu;
        min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        v = c & 0x0Fu;
        min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        v = c & 0x07u;
        min = 0x10000;
    } else {
        return 0;
    }
    if (n < len)
        return 0;
    for (size_t i = 1; i < len; ++i) {
        if ((p[i] & 0xC0u) != 0x80u)
            return 0;
        v = (v << 6) | (p[i] & 0x3Fu);
    }
    if (v < min || v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu))
        return 0;
    *cp = v;
    return len;
}

bool de__utf8_valid(const char *p, size_t n) {
    const unsigned char *u = (const unsigned char *)p;
    size_t i = 0;
    while (i < n) {
        u32 cp;
        const size_t l = utf8_decode(u + i, n - i, &cp);
        if (l == 0)
            return false;
        i += l;
    }
    return true;
}

static size_t utf8_encode(u32 cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---------- Parser ---------- */

typedef struct jparser {
    const char *p;
    size_t n;
    size_t pos;
    u32 max_depth;
    de__barena *arena;
    de_backend_json_error *err;
    bool oom;
} jparser;

static bool jfail(jparser *jp, const char *reason) {
    if (jp->err && !jp->err->reason) {
        jp->err->offset = jp->pos;
        jp->err->reason = reason;
    }
    return false;
}

static void skip_ws(jparser *jp) {
    while (jp->pos < jp->n) {
        const char c = jp->p[jp->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            jp->pos++;
        else
            break;
    }
}

static void *jalloc(jparser *jp, size_t size, size_t align) {
    void *p = de__barena_push(jp->arena, size, align);
    if (!p)
        jp->oom = true;
    return p;
}

static bool parse_value(jparser *jp, de_backend_json *out, u32 depth);

static int hexval(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool read_hex4(jparser *jp, u32 *out) {
    if (jp->n - jp->pos < 4)
        return jfail(jp, "invalid_escape");
    u32 v = 0;
    for (int i = 0; i < 4; ++i) {
        const int h = hexval(jp->p[jp->pos + (size_t)i]);
        if (h < 0)
            return jfail(jp, "invalid_escape");
        v = (v << 4) | (u32)h;
    }
    jp->pos += 4;
    *out = v;
    return true;
}

/* At the opening quote. Decodes into the arena. */
static bool parse_string(jparser *jp, const char **out, size_t *out_len) {
    jp->pos++; /* '"' */
    /* First pass: find the end and the decoded length bound (decoded <= raw). */
    size_t end = jp->pos;
    while (end < jp->n && jp->p[end] != '"') {
        if (jp->p[end] == '\\')
            end++;
        end++;
    }
    if (end >= jp->n) {
        jp->pos = jp->n;
        return jfail(jp, "unterminated_string");
    }
    char *buf = (char *)jalloc(jp, (end - jp->pos) + 1, 1);
    if (!buf)
        return jfail(jp, "out_of_memory");
    size_t o = 0;
    while (jp->pos < jp->n) {
        const unsigned char c = (unsigned char)jp->p[jp->pos];
        if (c == '"') {
            jp->pos++;
            buf[o] = 0;
            *out = buf;
            *out_len = o;
            return true;
        }
        if (c < 0x20)
            return jfail(jp, "control_character_in_string");
        if (c == '\\') {
            jp->pos++;
            if (jp->pos >= jp->n)
                return jfail(jp, "invalid_escape");
            const char e = jp->p[jp->pos++];
            switch (e) {
            case '"': buf[o++] = '"'; break;
            case '\\': buf[o++] = '\\'; break;
            case '/': buf[o++] = '/'; break;
            case 'b': buf[o++] = '\b'; break;
            case 'f': buf[o++] = '\f'; break;
            case 'n': buf[o++] = '\n'; break;
            case 'r': buf[o++] = '\r'; break;
            case 't': buf[o++] = '\t'; break;
            case 'u': {
                u32 cp;
                if (!read_hex4(jp, &cp))
                    return false;
                if (cp >= 0xDC00u && cp <= 0xDFFFu)
                    return jfail(jp, "lone_surrogate");
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    u32 lo;
                    if (jp->n - jp->pos < 2 || jp->p[jp->pos] != '\\' ||
                        jp->p[jp->pos + 1] != 'u')
                        return jfail(jp, "lone_surrogate");
                    jp->pos += 2;
                    if (!read_hex4(jp, &lo))
                        return false;
                    if (lo < 0xDC00u || lo > 0xDFFFu)
                        return jfail(jp, "lone_surrogate");
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                }
                /* "\uXXXX" is 6 raw bytes, its UTF-8 at most 3; a pair is 12 raw, 4 UTF-8. */
                o += utf8_encode(cp, buf + o);
                break;
            }
            default:
                jp->pos--;
                return jfail(jp, "invalid_escape");
            }
            continue;
        }
        u32 cp;
        const size_t l =
            utf8_decode((const unsigned char *)jp->p + jp->pos, jp->n - jp->pos, &cp);
        if (l == 0)
            return jfail(jp, "invalid_utf8");
        memcpy(buf + o, jp->p + jp->pos, l);
        o += l;
        jp->pos += l;
    }
    return jfail(jp, "unterminated_string");
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static bool parse_number(jparser *jp, de_backend_json *out) {
    const size_t start = jp->pos;
    bool is_int = true;
    if (jp->pos < jp->n && jp->p[jp->pos] == '-')
        jp->pos++;
    if (jp->pos >= jp->n || !is_digit(jp->p[jp->pos]))
        return jfail(jp, "invalid_number");
    if (jp->p[jp->pos] == '0') {
        jp->pos++;
        if (jp->pos < jp->n && is_digit(jp->p[jp->pos]))
            return jfail(jp, "leading_zero");
    } else {
        while (jp->pos < jp->n && is_digit(jp->p[jp->pos]))
            jp->pos++;
    }
    if (jp->pos < jp->n && jp->p[jp->pos] == '.') {
        is_int = false;
        jp->pos++;
        if (jp->pos >= jp->n || !is_digit(jp->p[jp->pos]))
            return jfail(jp, "invalid_number");
        while (jp->pos < jp->n && is_digit(jp->p[jp->pos]))
            jp->pos++;
    }
    if (jp->pos < jp->n && (jp->p[jp->pos] == 'e' || jp->p[jp->pos] == 'E')) {
        is_int = false;
        jp->pos++;
        if (jp->pos < jp->n && (jp->p[jp->pos] == '+' || jp->p[jp->pos] == '-'))
            jp->pos++;
        if (jp->pos >= jp->n || !is_digit(jp->p[jp->pos]))
            return jfail(jp, "invalid_number");
        while (jp->pos < jp->n && is_digit(jp->p[jp->pos]))
            jp->pos++;
    }
    const de_str text = {jp->p + start, jp->pos - start};
    out->type = DE_BACKEND_JSON_NUMBER;
    f64 d = 0;
    if (de_str_to_f64(text, &d) != DE_OK || !isfinite(d)) {
        de_error_clear();
        jp->pos = start;
        return jfail(jp, "number_out_of_range");
    }
    out->n = d;
    if (is_int) {
        i64 iv;
        if (de_str_to_i64(text, &iv) == DE_OK) {
            out->is_int = true;
            out->i = iv;
        } else {
            de_error_clear();
        }
    }
    return true;
}

static bool match_lit(jparser *jp, const char *lit) {
    const size_t l = strlen(lit);
    if (jp->n - jp->pos < l || memcmp(jp->p + jp->pos, lit, l) != 0)
        return jfail(jp, "invalid_literal");
    jp->pos += l;
    return true;
}

typedef struct jnode {
    struct jnode *next;
    de_backend_json value;
    de_str key;
} jnode;

static int key_cmp(const void *a, const void *b) {
    const de_str *x = (const de_str *)a, *y = (const de_str *)b;
    const size_t m = x->len < y->len ? x->len : y->len;
    const int c = m ? memcmp(x->ptr, y->ptr, m) : 0;
    if (c != 0)
        return c;
    return (x->len > y->len) - (x->len < y->len);
}

static bool parse_container(jparser *jp, de_backend_json *out, u32 depth, bool object) {
    if (depth >= jp->max_depth)
        return jfail(jp, "too_deep");
    jp->pos++; /* '[' or '{' */
    out->type = object ? DE_BACKEND_JSON_OBJECT : DE_BACKEND_JSON_ARRAY;
    jnode *head = NULL, *tail = NULL;
    u32 count = 0;
    const char close = object ? '}' : ']';
    skip_ws(jp);
    if (jp->pos < jp->n && jp->p[jp->pos] == close) {
        jp->pos++;
        return true;
    }
    for (;;) {
        jnode *nd = (jnode *)jalloc(jp, sizeof(jnode), DE_ALIGNOF(jnode));
        if (!nd)
            return jfail(jp, "out_of_memory");
        skip_ws(jp);
        if (object) {
            if (jp->pos >= jp->n || jp->p[jp->pos] != '"')
                return jfail(jp, "expected_key");
            if (!parse_string(jp, &nd->key.ptr, &nd->key.len))
                return false;
            skip_ws(jp);
            if (jp->pos >= jp->n || jp->p[jp->pos] != ':')
                return jfail(jp, "expected_colon");
            jp->pos++;
            skip_ws(jp);
        }
        if (!parse_value(jp, &nd->value, depth + 1))
            return false;
        if (count == UINT32_MAX)
            return jfail(jp, "too_many_elements");
        count++;
        if (tail)
            tail->next = nd;
        else
            head = nd;
        tail = nd;
        skip_ws(jp);
        if (jp->pos >= jp->n)
            return jfail(jp, "unexpected_end");
        const char c = jp->p[jp->pos];
        if (c == ',') {
            jp->pos++;
            continue;
        }
        if (c == close) {
            jp->pos++;
            break;
        }
        return jfail(jp, object ? "expected_comma_or_brace" : "expected_comma_or_bracket");
    }
    out->count = count;
    out->items = (de_backend_json *)jalloc(jp, sizeof(de_backend_json) * count,
                                           DE_ALIGNOF(de_backend_json));
    if (!out->items)
        return jfail(jp, "out_of_memory");
    if (object) {
        out->keys = (de_str *)jalloc(jp, sizeof(de_str) * count, DE_ALIGNOF(de_str));
        if (!out->keys)
            return jfail(jp, "out_of_memory");
    }
    u32 i = 0;
    for (jnode *nd = head; nd; nd = nd->next, ++i) {
        out->items[i] = nd->value;
        if (object)
            out->keys[i] = nd->key;
    }
    if (object && count > 1) {
        de_str *sorted = (de_str *)jalloc(jp, sizeof(de_str) * count, DE_ALIGNOF(de_str));
        if (!sorted)
            return jfail(jp, "out_of_memory");
        memcpy(sorted, out->keys, sizeof(de_str) * count);
        qsort(sorted, count, sizeof(de_str), key_cmp);
        for (u32 k = 1; k < count; ++k) {
            if (key_cmp(&sorted[k - 1], &sorted[k]) == 0)
                return jfail(jp, "duplicate_key");
        }
    }
    return true;
}

static bool parse_value(jparser *jp, de_backend_json *out, u32 depth) {
    skip_ws(jp);
    if (jp->pos >= jp->n)
        return jfail(jp, "unexpected_end");
    switch (jp->p[jp->pos]) {
    case '{': return parse_container(jp, out, depth, true);
    case '[': return parse_container(jp, out, depth, false);
    case '"':
        out->type = DE_BACKEND_JSON_STRING;
        return parse_string(jp, &out->s, &out->slen);
    case 't':
        out->type = DE_BACKEND_JSON_TRUE;
        return match_lit(jp, "true");
    case 'f':
        out->type = DE_BACKEND_JSON_FALSE;
        return match_lit(jp, "false");
    case 'n':
        out->type = DE_BACKEND_JSON_NULL;
        return match_lit(jp, "null");
    default:
        if (jp->p[jp->pos] == '-' || is_digit(jp->p[jp->pos]))
            return parse_number(jp, out);
        return jfail(jp, "unexpected_character");
    }
}

de_result de__json_parse(de__barena *arena, de_str text, u32 max_depth, de_backend_json **out,
                         de_backend_json_error *err) {
    de_backend_json_error local = {0, NULL};
    if (!err)
        err = &local;
    err->offset = 0;
    err->reason = NULL;
    jparser jp = {text.ptr ? text.ptr : "", text.len, 0, max_depth, arena, err, false};
    de_backend_json *root =
        (de_backend_json *)de__barena_push(arena, sizeof *root, DE_ALIGNOF(de_backend_json));
    if (!root)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backend: json arena exhausted");
    bool ok = parse_value(&jp, root, 0);
    if (ok) {
        skip_ws(&jp);
        if (jp.pos != jp.n)
            ok = jfail(&jp, "trailing_characters");
    }
    if (!ok) {
        if (jp.oom)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backend: json arena exhausted");
        return DE_ERR_PARSE;
    }
    *out = root;
    return DE_OK;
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
    const de_result r = de__json_parse(&doc->arena, text, max_depth, &doc->root, err);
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
    return v ? (de_backend_json_type)v->type : DE_BACKEND_JSON_NULL;
}

bool de_backend_json_bool(const de_backend_json *v) {
    return v && v->type == DE_BACKEND_JSON_TRUE;
}

f64 de_backend_json_number(const de_backend_json *v) {
    return (v && v->type == DE_BACKEND_JSON_NUMBER) ? v->n : 0.0;
}

bool de_backend_json_i64(const de_backend_json *v, i64 *out) {
    if (!v || v->type != DE_BACKEND_JSON_NUMBER || !v->is_int)
        return false;
    if (out)
        *out = v->i;
    return true;
}

de_str de_backend_json_string(const de_backend_json *v) {
    if (!v || v->type != DE_BACKEND_JSON_STRING)
        return (de_str){NULL, 0};
    return (de_str){v->s, v->slen};
}

u32 de_backend_json_count(const de_backend_json *v) {
    if (!v || (v->type != DE_BACKEND_JSON_ARRAY && v->type != DE_BACKEND_JSON_OBJECT))
        return 0;
    return v->count;
}

const de_backend_json *de_backend_json_at(const de_backend_json *v, u32 i) {
    if (i >= de_backend_json_count(v))
        return NULL;
    return &v->items[i];
}

de_str de_backend_json_key_at(const de_backend_json *v, u32 i) {
    if (!v || v->type != DE_BACKEND_JSON_OBJECT || i >= v->count)
        return (de_str){NULL, 0};
    return v->keys[i];
}

const de_backend_json *de_backend_json_get(const de_backend_json *v, const char *key) {
    if (!v || v->type != DE_BACKEND_JSON_OBJECT || !key)
        return NULL;
    const de_str k = de_str_from_cstr(key);
    for (u32 i = 0; i < v->count; ++i) {
        if (de_str_eq(v->keys[i], k))
            return &v->items[i];
    }
    return NULL;
}

/* ---------- Writer ---------- */

bool de__json_append_string(de_strbuf *b, de_str s) {
    if (s.len && !s.ptr)
        return false;
    if (!de__utf8_valid(s.ptr, s.len))
        return false;
    if (de_strbuf_append_char(b, '"') != DE_OK)
        return false;
    size_t run = 0; /* start of the current run of bytes copied as they are */
    for (size_t i = 0; i < s.len; ++i) {
        const unsigned char c = (unsigned char)s.ptr[i];
        if (c >= 0x20 && c != '"' && c != '\\')
            continue;
        if (i > run && de_strbuf_append(b, (de_str){s.ptr + run, i - run}) != DE_OK)
            return false;
        run = i + 1;
        de_result r;
        switch (c) {
        case '"': r = de_strbuf_append_cstr(b, "\\\""); break;
        case '\\': r = de_strbuf_append_cstr(b, "\\\\"); break;
        case '\n': r = de_strbuf_append_cstr(b, "\\n"); break;
        case '\r': r = de_strbuf_append_cstr(b, "\\r"); break;
        case '\t': r = de_strbuf_append_cstr(b, "\\t"); break;
        case '\b': r = de_strbuf_append_cstr(b, "\\b"); break;
        case '\f': r = de_strbuf_append_cstr(b, "\\f"); break;
        default: r = de_strbuf_appendf(b, "\\u%04x", (unsigned)c); break;
        }
        if (r != DE_OK)
            return false;
    }
    if (s.len > run && de_strbuf_append(b, (de_str){s.ptr + run, s.len - run}) != DE_OK)
        return false;
    return de_strbuf_append_char(b, '"') == DE_OK;
}

void de__jw_init(de_backend_jw *jw, const de_allocator *alloc) {
    memset(jw, 0, sizeof *jw);
    de_strbuf_init(&jw->buf, alloc);
}

void de__jw_free(de_backend_jw *jw) {
    de_strbuf_free(&jw->buf);
}

void de__jw_clear(de_backend_jw *jw) {
    de_strbuf_clear(&jw->buf);
    jw->depth = 0;
    jw->need_comma = false;
    jw->want_value = false;
    jw->done = false;
    jw->failed = false;
}

/* Checks that a value may come now and writes the separator. */
static bool jw_pre_value(de_backend_jw *jw) {
    if (!jw || jw->failed)
        return false;
    if (jw->done) {
        jw->failed = true;
        return false;
    }
    if (jw->depth > 0 && jw->stack[jw->depth - 1] == 2) {
        if (!jw->want_value) {
            jw->failed = true; /* a value where a key is due */
            return false;
        }
        jw->want_value = false;
        return true;
    }
    if (jw->need_comma && de_strbuf_append_char(&jw->buf, ',') != DE_OK) {
        jw->failed = true;
        return false;
    }
    return true;
}

static void jw_post_value(de_backend_jw *jw) {
    jw->need_comma = true;
    if (jw->depth == 0)
        jw->done = true;
}

static void jw_raw(de_backend_jw *jw, const char *s) {
    if (de_strbuf_append_cstr(&jw->buf, s) != DE_OK)
        jw->failed = true;
}

static void jw_begin(de_backend_jw *jw, u8 kind, char c) {
    if (!jw_pre_value(jw))
        return;
    if (jw->depth >= DE__JW_STACK_MAX) {
        jw->failed = true;
        return;
    }
    if (de_strbuf_append_char(&jw->buf, c) != DE_OK) {
        jw->failed = true;
        return;
    }
    jw->stack[jw->depth++] = kind;
    jw->need_comma = false;
}

static void jw_end(de_backend_jw *jw, u8 kind, char c) {
    if (!jw || jw->failed)
        return;
    if (jw->depth == 0 || jw->stack[jw->depth - 1] != kind || jw->want_value) {
        jw->failed = true;
        return;
    }
    if (de_strbuf_append_char(&jw->buf, c) != DE_OK) {
        jw->failed = true;
        return;
    }
    jw->depth--;
    jw_post_value(jw);
}

void de_backend_jw_object_begin(de_backend_jw *jw) {
    jw_begin(jw, 2, '{');
}
void de_backend_jw_object_end(de_backend_jw *jw) {
    jw_end(jw, 2, '}');
}
void de_backend_jw_array_begin(de_backend_jw *jw) {
    jw_begin(jw, 1, '[');
}
void de_backend_jw_array_end(de_backend_jw *jw) {
    jw_end(jw, 1, ']');
}

void de_backend_jw_key(de_backend_jw *jw, de_str key) {
    if (!jw || jw->failed)
        return;
    if (jw->depth == 0 || jw->stack[jw->depth - 1] != 2 || jw->want_value) {
        jw->failed = true;
        return;
    }
    if (jw->need_comma && de_strbuf_append_char(&jw->buf, ',') != DE_OK) {
        jw->failed = true;
        return;
    }
    if (!de__json_append_string(&jw->buf, key) || de_strbuf_append_char(&jw->buf, ':') != DE_OK) {
        jw->failed = true;
        return;
    }
    jw->want_value = true;
}

void de_backend_jw_string(de_backend_jw *jw, de_str s) {
    if (!jw_pre_value(jw))
        return;
    if (!de__json_append_string(&jw->buf, s)) {
        jw->failed = true;
        return;
    }
    jw_post_value(jw);
}

void de_backend_jw_cstr(de_backend_jw *jw, const char *s) {
    if (!s) {
        de_backend_jw_null(jw);
        return;
    }
    de_backend_jw_string(jw, de_str_from_cstr(s));
}

void de_backend_jw_i64(de_backend_jw *jw, i64 v) {
    if (!jw_pre_value(jw))
        return;
    if (de_strbuf_appendf(&jw->buf, "%lld", (long long)v) != DE_OK) {
        jw->failed = true;
        return;
    }
    jw_post_value(jw);
}

void de_backend_jw_f64(de_backend_jw *jw, f64 v) {
    if (!isfinite(v)) {
        if (jw)
            jw->failed = true;
        return;
    }
    if (!jw_pre_value(jw))
        return;
    char tmp[40];
    const int n = snprintf(tmp, sizeof tmp, "%.17g", v);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        jw->failed = true;
        return;
    }
    /* The C locale may use another decimal point; JSON always uses '.'. */
    for (int i = 0; i < n; ++i) {
        const char c = tmp[i];
        if (!((c >= '0' && c <= '9') || c == '-' || c == '+' || c == 'e' || c == 'E'))
            tmp[i] = '.';
    }
    jw_raw(jw, tmp);
    jw_post_value(jw);
}

void de_backend_jw_bool(de_backend_jw *jw, bool v) {
    if (!jw_pre_value(jw))
        return;
    jw_raw(jw, v ? "true" : "false");
    jw_post_value(jw);
}

void de_backend_jw_null(de_backend_jw *jw) {
    if (!jw_pre_value(jw))
        return;
    jw_raw(jw, "null");
    jw_post_value(jw);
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
    const de_allocator *a = jw->buf.alloc;
    de__jw_free(jw);
    DE_FREE(a, jw, sizeof *jw);
}

de_result de_backend_jw_text(const de_backend_jw *jw, de_str *out) {
    if (!jw || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_jw_text: NULL argument");
    if (jw->failed || !jw->done)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_jw_text: %s",
                       jw->failed ? "the writer failed" : "the value is not complete");
    *out = de_strbuf_view(&jw->buf);
    return DE_OK;
}
