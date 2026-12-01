/* json.c: strict RFC 8259 JSON parser and writer (DENG-986). The engine's one JSON parser: the
 * backend (src/backend/json.c) wraps it for request bodies (DENG-938, DBE-R1).
 *
 * The parser is recursive descent with an explicit depth limit, decodes strings into the
 * caller's memory, validates UTF-8 and surrogate pairs, and refuses duplicate object keys. A
 * parse error is input, not an engine fault, so it fills de_json_error and never sets the thread
 * error context. The writer escapes strings, writes compact or pretty text and refuses calls in
 * the wrong order. */
#include "core/de_json_internal.h"

#include <math.h>
#include <stdint.h>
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
    de__json_push_fn push;
    void *user;
    size_t err_pos;
    const char *reason; /* first failure */
    bool oom;
    de__json_limits lim; /* zero fields = no cap */
    u32 values;          /* values made so far, the root included (lim.max_values) */
} jparser;

static bool jfail(jparser *jp, const char *reason) {
    if (!jp->reason) {
        jp->err_pos = jp->pos;
        jp->reason = reason;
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
    void *p = jp->push(jp->user, size, align);
    if (!p)
        jp->oom = true;
    return p;
}

static bool parse_value(jparser *jp, de_json *out, u32 depth);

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
    /* First pass: find the end, and the decoded length so the string cap (DBE-R30) is checked
     * before allocating. The buffer is still sized by the raw span (decoded <= raw); the decoder
     * below re-checks the cap, so a wrong count can only refuse, never overrun. A "\uXXXX" counts
     * its UTF-8 length; a surrogate half counts 2, so a valid pair counts 4. Malformed escapes
     * count 1 per byte and fail in the second pass. */
    size_t end = jp->pos;
    size_t decoded = 0;
    while (end < jp->n && jp->p[end] != '"') {
        if (jp->p[end] == '\\' && end + 1 < jp->n && jp->p[end + 1] == 'u' && jp->n - end >= 6 &&
            hexval(jp->p[end + 2]) >= 0 && hexval(jp->p[end + 3]) >= 0 &&
            hexval(jp->p[end + 4]) >= 0 && hexval(jp->p[end + 5]) >= 0) {
            const u32 cp = ((u32)hexval(jp->p[end + 2]) << 12) |
                           ((u32)hexval(jp->p[end + 3]) << 8) |
                           ((u32)hexval(jp->p[end + 4]) << 4) | (u32)hexval(jp->p[end + 5]);
            const bool half = cp >= 0xD800u && cp <= 0xDFFFu;
            decoded += cp < 0x80u ? 1u : (cp < 0x800u || half) ? 2u : 3u;
            end += 6;
            continue;
        }
        if (jp->p[end] == '\\')
            end++;
        end++;
        decoded++;
    }
    if (end >= jp->n) {
        jp->pos = jp->n;
        return jfail(jp, "unterminated_string");
    }
    if (jp->lim.max_string && decoded > jp->lim.max_string)
        return jfail(jp, "string_too_long");
    char *buf = (char *)jalloc(jp, (end - jp->pos) + 1, 1);
    if (!buf)
        return jfail(jp, "out_of_memory");
    size_t o = 0;
    while (jp->pos < jp->n) {
        const unsigned char c = (unsigned char)jp->p[jp->pos];
        if (jp->lim.max_string && o > jp->lim.max_string)
            return jfail(jp, "string_too_long");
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
                /* A decoded NUL would cut the string short for every C-string consumer (keys
                 * looked up by const char *, SQLite text, logs), so untrusted input may refuse it
                 * (DENG-1025). The offset points just after the escape. */
                if (cp == 0 && jp->lim.reject_nul)
                    return jfail(jp, "nul_in_string");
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

static bool parse_number(jparser *jp, de_json *out) {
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
    out->type = DE_JSON_NUMBER;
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
    de_json value;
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

static bool parse_container(jparser *jp, de_json *out, u32 depth, bool object) {
    if (depth >= jp->max_depth)
        return jfail(jp, "too_deep");
    jp->pos++; /* '[' or '{' */
    out->type = object ? DE_JSON_OBJECT : DE_JSON_ARRAY;
    jnode *head = NULL, *tail = NULL;
    u32 count = 0;
    const char close = object ? '}' : ']';
    skip_ws(jp);
    if (jp->pos < jp->n && jp->p[jp->pos] == close) {
        jp->pos++;
        return true;
    }
    const u32 cap = object ? jp->lim.max_members : jp->lim.max_array;
    for (;;) {
        skip_ws(jp);
        /* The element cap (DBE-R30) is checked before the node for the next element exists. */
        if (cap && count >= cap)
            return jfail(jp, object ? "too_many_members" : "too_many_elements");
        /* The whole-document cap (DENG-1149) bounds the nodes nested containers can make: each
         * per-container cap alone still lets a body hold about body/2 values. */
        if (jp->lim.max_values && jp->values >= jp->lim.max_values)
            return jfail(jp, "too_many_values");
        jp->values++;
        jnode *nd = (jnode *)jalloc(jp, sizeof(jnode), DE_ALIGNOF(jnode));
        if (!nd)
            return jfail(jp, "out_of_memory");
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
    out->items = (de_json *)jalloc(jp, sizeof(de_json) * count,
                                           DE_ALIGNOF(de_json));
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

static bool parse_value(jparser *jp, de_json *out, u32 depth) {
    skip_ws(jp);
    if (jp->pos >= jp->n)
        return jfail(jp, "unexpected_end");
    switch (jp->p[jp->pos]) {
    case '{': return parse_container(jp, out, depth, true);
    case '[': return parse_container(jp, out, depth, false);
    case '"':
        out->type = DE_JSON_STRING;
        return parse_string(jp, &out->s, &out->slen);
    case 't':
        out->type = DE_JSON_TRUE;
        return match_lit(jp, "true");
    case 'f':
        out->type = DE_JSON_FALSE;
        return match_lit(jp, "false");
    case 'n':
        out->type = DE_JSON_NULL;
        return match_lit(jp, "null");
    default:
        if (jp->p[jp->pos] == '-' || is_digit(jp->p[jp->pos]))
            return parse_number(jp, out);
        return jfail(jp, "unexpected_character");
    }
}

/* Line and column (code points) of byte `off`, both 1-based and saturating. */
static void locate(const char *p, size_t n, size_t off, u32 *line, u32 *col) {
    u32 l = 1, c = 1;
    for (size_t i = 0; i < off && i < n; ++i) {
        const unsigned char ch = (unsigned char)p[i];
        if (ch == '\n') {
            if (l < UINT32_MAX)
                l++;
            c = 1;
        } else if ((ch & 0xC0u) != 0x80u && c < UINT32_MAX) {
            c++;
        }
    }
    *line = l;
    *col = c;
}

static void set_error(de_json_error *err, de_str text, size_t off, const char *reason) {
    err->offset = off;
    err->reason = reason;
    locate(text.ptr ? text.ptr : "", text.len, off, &err->line, &err->column);
}

de_result de__json_parse_with(de__json_push_fn push, void *user, de_str text, u32 max_depth,
                              de_json **out, de_json_error *err) {
    return de__json_parse_limited(push, user, text, max_depth, NULL, out, err);
}

de_result de__json_parse_limited(de__json_push_fn push, void *user, de_str text, u32 max_depth,
                                 const de__json_limits *limits, de_json **out,
                                 de_json_error *err) {
    de_json_error local;
    if (!err)
        err = &local;
    memset(err, 0, sizeof *err);
    jparser jp = {text.ptr ? text.ptr : "", text.len, 0, max_depth, push, user, 0, NULL, false,
                  {0, 0, 0, false, 0}, 1};
    if (limits)
        jp.lim = *limits;
    de_json *root = (de_json *)jalloc(&jp, sizeof *root, DE_ALIGNOF(de_json));
    bool ok = root != NULL;
    if (!ok)
        jfail(&jp, "out_of_memory");
    else
        ok = parse_value(&jp, root, 0);
    if (ok) {
        skip_ws(&jp);
        if (jp.pos != jp.n)
            ok = jfail(&jp, "trailing_characters");
    }
    if (!ok) {
        if (jp.oom) {
            set_error(err, text, jp.err_pos, "out_of_memory");
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "json: out of memory at byte %zu", jp.err_pos);
        }
        set_error(err, text, jp.err_pos, jp.reason);
        return DE_ERR_PARSE;
    }
    *out = root;
    return DE_OK;
}

/* Checks the shared parse settings. Fills the effective depth and input limit. */
static de_result check_desc(const char *fn, const de_json_parse_desc *desc, de_str text,
                            u32 *max_depth, size_t *max_input) {
    if (!text.ptr && text.len)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL text with a length", fn);
    const u32 d = desc ? desc->max_depth : 0;
    if (d > DE_JSON_DEPTH_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: max_depth %u > %u", fn, d, DE_JSON_DEPTH_MAX);
    *max_depth = d ? d : DE_JSON_DEPTH_DEFAULT;
    const size_t m = desc ? desc->max_input : 0;
    *max_input = m ? m : DE_JSON_INPUT_DEFAULT;
    return DE_OK;
}

/* ---------- Documents ---------- */

typedef struct jchunk {
    struct jchunk *next;
    size_t size; /* usable bytes after the header */
    size_t used;
} jchunk;

#define JCHUNK_MIN ((size_t)16 * 1024)
#define JCHUNK_GROW_MAX ((size_t)4 * 1024 * 1024)

struct de_json_doc {
    const de_allocator *alloc;
    u32 tag;
    jchunk *head;
    size_t total; /* bytes allocated, headers included */
    size_t cap;   /* 0 = none */
    de_json *root;
};

static size_t align_up(size_t v, size_t a) {
    return (v + (a - 1)) & ~(a - 1);
}

static void *doc_push(void *user, size_t size, size_t align) {
    de_json_doc *d = (de_json_doc *)user;
    if (align == 0)
        align = 1;
    if (size == 0)
        size = 1;
    jchunk *c = d->head;
    if (c) {
        const size_t base = (size_t)(c + 1);
        const size_t at = align_up(base + c->used, align) - base;
        if (at <= c->size && size <= c->size - at) {
            c->used = at + size;
            void *p = (char *)(c + 1) + at;
            memset(p, 0, size);
            return p;
        }
    }
    if (size > ((size_t)-1) / 4)
        return NULL;
    size_t want = size + align;
    if (want < JCHUNK_MIN)
        want = JCHUNK_MIN;
    if (c && want < c->size * 2 && c->size * 2 <= JCHUNK_GROW_MAX)
        want = c->size * 2;
    const size_t total = sizeof(jchunk) + want;
    if (d->cap && (total > d->cap || d->total > d->cap - total))
        return NULL;
    jchunk *n = (jchunk *)DE_ALLOC(d->alloc, total, 16, d->tag);
    if (!n)
        return NULL;
    n->next = d->head;
    n->size = want;
    n->used = 0;
    d->head = n;
    d->total += total;
    /* The new chunk has room: `want` covers the size plus the worst alignment padding. */
    const size_t base = (size_t)(n + 1);
    const size_t at = align_up(base, align) - base;
    n->used = at + size;
    void *p = (char *)(n + 1) + at;
    memset(p, 0, size);
    return p;
}

de_result de_json_parse(const de_json_parse_desc *desc, de_str text, de_json_doc **out,
                        de_json_error *err) {
    if (err)
        memset(err, 0, sizeof *err);
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_parse: NULL out");
    *out = NULL;
    u32 max_depth;
    size_t max_input;
    DE_TRY(check_desc("de_json_parse", desc, text, &max_depth, &max_input));
    if (text.len > max_input) {
        if (err)
            set_error(err, text, max_input, "too_large");
        return DE_ERR_PARSE;
    }
    const de_allocator *a = (desc && desc->allocator) ? desc->allocator : de_heap_allocator();
    const u32 tag = de_mem_register_tag("json");
    de_json_doc *doc = (de_json_doc *)DE_ALLOC(a, sizeof *doc, 16, tag);
    if (!doc)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_json_parse: no memory");
    memset(doc, 0, sizeof *doc);
    doc->alloc = a;
    doc->tag = tag;
    doc->cap = desc ? desc->max_memory : 0;
    const de_result r = de__json_parse_with(doc_push, doc, text, max_depth, &doc->root, err);
    if (r != DE_OK) {
        de_json_doc_destroy(doc);
        return r;
    }
    *out = doc;
    return DE_OK;
}

void de_json_doc_destroy(de_json_doc *doc) {
    if (!doc)
        return;
    jchunk *c = doc->head;
    while (c) {
        jchunk *next = c->next;
        DE_FREE(doc->alloc, c, sizeof(jchunk) + c->size);
        c = next;
    }
    DE_FREE(doc->alloc, doc, sizeof *doc);
}

const de_json *de_json_doc_root(const de_json_doc *doc) {
    return doc ? doc->root : NULL;
}

size_t de_json_doc_memory(const de_json_doc *doc) {
    return doc ? doc->total : 0;
}

static void *arena_push(void *user, size_t size, size_t align) {
    return de_arena_push_zero((de_arena *)user, size ? size : 1, align ? align : 1);
}

de_result de_json_parse_arena(de_arena *arena, const de_json_parse_desc *desc, de_str text,
                              const de_json **out, de_json_error *err) {
    if (err)
        memset(err, 0, sizeof *err);
    if (!arena || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_parse_arena: NULL argument");
    *out = NULL;
    u32 max_depth;
    size_t max_input;
    DE_TRY(check_desc("de_json_parse_arena", desc, text, &max_depth, &max_input));
    if (text.len > max_input) {
        if (err)
            set_error(err, text, max_input, "too_large");
        return DE_ERR_PARSE;
    }
    const de_arena_mark mark = de_arena_mark_get(arena);
    de_json *root = NULL;
    const de_result r = de__json_parse_with(arena_push, arena, text, max_depth, &root, err);
    if (r != DE_OK) {
        de_arena_reset_to(arena, mark);
        return r;
    }
    *out = root;
    return DE_OK;
}

size_t de_json_error_format(const de_json_error *err, char *buf, size_t buf_size) {
    int n;
    if (!err || !err->reason)
        n = snprintf(buf, buf_size, "no error");
    else
        n = snprintf(buf, buf_size, "line %u, column %u: %s", err->line, err->column,
                     err->reason);
    return n < 0 ? 0 : (size_t)n;
}

/* ---------- Reading values ---------- */

de_json_type de_json_type_of(const de_json *v) {
    return v ? (de_json_type)v->type : DE_JSON_NULL;
}

const char *de_json_type_name(de_json_type t) {
    static const char *const k_names[] = {"null",   "false", "true",  "number",
                                          "string", "array", "object"};
    return ((unsigned)t < sizeof k_names / sizeof k_names[0]) ? k_names[t] : "?";
}

bool de_json_is_null(const de_json *v) {
    return !v || v->type == DE_JSON_NULL;
}

bool de_json_as_bool(const de_json *v, bool *out) {
    if (!v || (v->type != DE_JSON_TRUE && v->type != DE_JSON_FALSE))
        return false;
    if (out)
        *out = v->type == DE_JSON_TRUE;
    return true;
}

bool de_json_as_f64(const de_json *v, f64 *out) {
    if (!v || v->type != DE_JSON_NUMBER)
        return false;
    if (out)
        *out = v->n;
    return true;
}

bool de_json_as_i64(const de_json *v, i64 *out) {
    if (!v || v->type != DE_JSON_NUMBER || !v->is_int)
        return false;
    if (out)
        *out = v->i;
    return true;
}

bool de_json_as_i32(const de_json *v, i32 *out) {
    i64 x;
    if (!de_json_as_i64(v, &x) || x < INT32_MIN || x > INT32_MAX)
        return false;
    if (out)
        *out = (i32)x;
    return true;
}

bool de_json_as_u32(const de_json *v, u32 *out) {
    i64 x;
    if (!de_json_as_i64(v, &x) || x < 0 || x > (i64)UINT32_MAX)
        return false;
    if (out)
        *out = (u32)x;
    return true;
}

bool de_json_as_string(const de_json *v, de_str *out) {
    if (!v || v->type != DE_JSON_STRING)
        return false;
    if (out)
        *out = (de_str){v->s, v->slen};
    return true;
}

bool de_json_bool_or(const de_json *v, bool def) {
    bool b = def;
    return de_json_as_bool(v, &b) ? b : def;
}

f64 de_json_f64_or(const de_json *v, f64 def) {
    f64 d = def;
    return de_json_as_f64(v, &d) ? d : def;
}

i64 de_json_i64_or(const de_json *v, i64 def) {
    i64 x = def;
    return de_json_as_i64(v, &x) ? x : def;
}

de_str de_json_string_or(const de_json *v, de_str def) {
    de_str s = def;
    return de_json_as_string(v, &s) ? s : def;
}

u32 de_json_count(const de_json *v) {
    if (!v || (v->type != DE_JSON_ARRAY && v->type != DE_JSON_OBJECT))
        return 0;
    return v->count;
}

const de_json *de_json_at(const de_json *v, u32 i) {
    if (i >= de_json_count(v))
        return NULL;
    return &v->items[i];
}

de_str de_json_key_at(const de_json *v, u32 i) {
    if (!v || v->type != DE_JSON_OBJECT || i >= v->count)
        return (de_str){NULL, 0};
    return v->keys[i];
}

const de_json *de_json_get_str(const de_json *v, de_str key) {
    if (!v || v->type != DE_JSON_OBJECT || (!key.ptr && key.len))
        return NULL;
    for (u32 i = 0; i < v->count; ++i) {
        if (de_str_eq(v->keys[i], key))
            return &v->items[i];
    }
    return NULL;
}

const de_json *de_json_get(const de_json *v, const char *key) {
    if (!key)
        return NULL;
    return de_json_get_str(v, de_str_from_cstr(key));
}

de_json_iter de_json_iter_begin(const de_json *v) {
    de_json_iter it = {de_json_count(v) ? v : NULL, 0};
    return it;
}

bool de_json_iter_next(de_json_iter *it, de_str *key, const de_json **value) {
    if (!it || !it->container || it->index >= it->container->count)
        return false;
    const u32 i = it->index++;
    if (key)
        *key = it->container->type == DE_JSON_OBJECT ? it->container->keys[i] : (de_str){NULL, 0};
    if (value)
        *value = &it->container->items[i];
    return true;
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

void de__json_writer_init(de_json_writer *w, const de_allocator *alloc,
                          const de_json_writer_desc *desc) {
    memset(w, 0, sizeof *w);
    de_strbuf_init(&w->buf, alloc);
    w->buf.tag = de_mem_register_tag("json");
    u32 d = desc ? desc->max_depth : 0;
    if (d == 0)
        d = DE_JSON_DEPTH_DEFAULT;
    w->max_depth = d > DE_JSON_DEPTH_MAX ? DE_JSON_DEPTH_MAX : d;
    w->pretty = desc && desc->pretty;
    u32 ind = desc ? desc->indent : 0;
    if (ind == 0)
        ind = 2;
    w->indent = ind > 16 ? 16 : ind;
}

void de__json_writer_free(de_json_writer *w) {
    de_strbuf_free(&w->buf);
}

void de_json_writer_reset(de_json_writer *w) {
    if (!w)
        return;
    de_strbuf_clear(&w->buf);
    w->depth = 0;
    w->need_comma = false;
    w->want_value = false;
    w->done = false;
    w->failed = false;
}

static void w_append(de_json_writer *w, const char *s, size_t n) {
    if (!w->failed && de_strbuf_append(&w->buf, (de_str){s, n}) != DE_OK)
        w->failed = true;
}

static void w_char(de_json_writer *w, char c) {
    if (!w->failed && de_strbuf_append_char(&w->buf, c) != DE_OK)
        w->failed = true;
}

/* Pretty mode: a line break and the indent of `depth` levels. */
static void w_newline(de_json_writer *w, u32 depth) {
    if (!w->pretty)
        return;
    static const char k_spaces[] = "                                "; /* 32 */
    w_char(w, '\n');
    size_t left = (size_t)depth * w->indent;
    while (left > 0 && !w->failed) {
        const size_t n = left < 32 ? left : 32;
        w_append(w, k_spaces, n);
        left -= n;
    }
}

/* Checks that a value may come now and writes the separator. */
static bool w_pre_value(de_json_writer *w) {
    if (!w || w->failed)
        return false;
    if (w->done) {
        w->failed = true;
        return false;
    }
    if (w->depth > 0 && w->stack[w->depth - 1] == 2) {
        if (!w->want_value) {
            w->failed = true; /* a value where a key is due */
            return false;
        }
        w->want_value = false;
        return true;
    }
    if (w->depth > 0) {
        if (w->need_comma)
            w_char(w, ',');
        w_newline(w, w->depth);
    }
    return !w->failed;
}

static void w_post_value(de_json_writer *w) {
    w->need_comma = true;
    if (w->depth == 0)
        w->done = true;
}

static void w_begin(de_json_writer *w, u8 kind, char c) {
    if (!w_pre_value(w))
        return;
    if (w->depth >= w->max_depth) {
        w->failed = true;
        return;
    }
    w_char(w, c);
    w->stack[w->depth++] = kind;
    w->need_comma = false;
}

static void w_end(de_json_writer *w, u8 kind, char c) {
    if (!w || w->failed)
        return;
    if (w->depth == 0 || w->stack[w->depth - 1] != kind || w->want_value) {
        w->failed = true;
        return;
    }
    if (w->need_comma) /* not empty */
        w_newline(w, w->depth - 1);
    w_char(w, c);
    w->depth--;
    w_post_value(w);
}

void de_json_writer_object_begin(de_json_writer *w) {
    w_begin(w, 2, '{');
}
void de_json_writer_object_end(de_json_writer *w) {
    w_end(w, 2, '}');
}
void de_json_writer_array_begin(de_json_writer *w) {
    w_begin(w, 1, '[');
}
void de_json_writer_array_end(de_json_writer *w) {
    w_end(w, 1, ']');
}

void de_json_writer_key(de_json_writer *w, de_str key) {
    if (!w || w->failed)
        return;
    if (w->depth == 0 || w->stack[w->depth - 1] != 2 || w->want_value) {
        w->failed = true;
        return;
    }
    if (w->need_comma)
        w_char(w, ',');
    w_newline(w, w->depth);
    if (w->failed || !de__json_append_string(&w->buf, key)) {
        w->failed = true;
        return;
    }
    w_char(w, ':');
    if (w->pretty)
        w_char(w, ' ');
    w->want_value = true;
}

void de_json_writer_key_cstr(de_json_writer *w, const char *key) {
    if (!key) {
        if (w)
            w->failed = true;
        return;
    }
    de_json_writer_key(w, de_str_from_cstr(key));
}

void de_json_writer_string(de_json_writer *w, de_str s) {
    if (!w_pre_value(w))
        return;
    if (!de__json_append_string(&w->buf, s)) {
        w->failed = true;
        return;
    }
    w_post_value(w);
}

void de_json_writer_cstr(de_json_writer *w, const char *s) {
    if (!s) {
        de_json_writer_null(w);
        return;
    }
    de_json_writer_string(w, de_str_from_cstr(s));
}

void de_json_writer_i64(de_json_writer *w, i64 v) {
    if (!w_pre_value(w))
        return;
    if (de_strbuf_appendf(&w->buf, "%lld", (long long)v) != DE_OK) {
        w->failed = true;
        return;
    }
    w_post_value(w);
}

void de_json_writer_u64(de_json_writer *w, u64 v) {
    if (!w_pre_value(w))
        return;
    if (de_strbuf_appendf(&w->buf, "%llu", (unsigned long long)v) != DE_OK) {
        w->failed = true;
        return;
    }
    w_post_value(w);
}

void de_json_writer_f64(de_json_writer *w, f64 v) {
    if (!isfinite(v)) {
        if (w)
            w->failed = true;
        return;
    }
    if (!w_pre_value(w))
        return;
    /* The fewest of 15..17 significant digits that read back as the same double. */
    char tmp[40];
    int n = 0;
    for (int prec = 15; prec <= 17; ++prec) {
        n = snprintf(tmp, sizeof tmp, "%.*g", prec, v);
        if (n <= 0 || (size_t)n >= sizeof tmp) {
            w->failed = true;
            return;
        }
        /* The C locale may use another decimal point; JSON always uses '.'. */
        for (int i = 0; i < n; ++i) {
            const char c = tmp[i];
            if (!((c >= '0' && c <= '9') || c == '-' || c == '+' || c == 'e' || c == 'E'))
                tmp[i] = '.';
        }
        f64 back = 0;
        if (prec == 17 || (de_str_to_f64((de_str){tmp, (size_t)n}, &back) == DE_OK && back == v))
            break;
    }
    w_append(w, tmp, (size_t)n);
    if (!w->failed)
        w_post_value(w);
}

void de_json_writer_bool(de_json_writer *w, bool v) {
    if (!w_pre_value(w))
        return;
    w_append(w, v ? "true" : "false", v ? 4u : 5u);
    if (!w->failed)
        w_post_value(w);
}

void de_json_writer_null(de_json_writer *w) {
    if (!w_pre_value(w))
        return;
    w_append(w, "null", 4);
    if (!w->failed)
        w_post_value(w);
}

void de_json_writer_value(de_json_writer *w, const de_json *v) {
    if (!w || w->failed)
        return;
    switch (de_json_type_of(v)) {
    case DE_JSON_NULL: de_json_writer_null(w); break;
    case DE_JSON_FALSE: de_json_writer_bool(w, false); break;
    case DE_JSON_TRUE: de_json_writer_bool(w, true); break;
    case DE_JSON_NUMBER:
        if (v->is_int)
            de_json_writer_i64(w, v->i);
        else
            de_json_writer_f64(w, v->n);
        break;
    case DE_JSON_STRING: de_json_writer_string(w, (de_str){v->s, v->slen}); break;
    case DE_JSON_ARRAY:
        de_json_writer_array_begin(w);
        for (u32 i = 0; i < v->count && !w->failed; ++i)
            de_json_writer_value(w, &v->items[i]);
        de_json_writer_array_end(w);
        break;
    case DE_JSON_OBJECT:
        de_json_writer_object_begin(w);
        for (u32 i = 0; i < v->count && !w->failed; ++i) {
            de_json_writer_key(w, v->keys[i]);
            de_json_writer_value(w, &v->items[i]);
        }
        de_json_writer_object_end(w);
        break;
    default: w->failed = true; break;
    }
}

bool de_json_writer_failed(const de_json_writer *w) {
    return !w || w->failed;
}

de_result de_json_writer_create(const de_json_writer_desc *desc, de_json_writer **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_writer_create: NULL out");
    *out = NULL;
    if (desc && (desc->max_depth > DE_JSON_DEPTH_MAX || desc->indent > 16))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_writer_create: max_depth %u or indent %u "
                       "out of range", desc->max_depth, desc->indent);
    const de_allocator *a = (desc && desc->allocator) ? desc->allocator : de_heap_allocator();
    de_json_writer *w =
        (de_json_writer *)DE_ALLOC(a, sizeof *w, 16, de_mem_register_tag("json"));
    if (!w)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_json_writer_create: no memory");
    de__json_writer_init(w, a, desc);
    w->heap = true;
    *out = w;
    return DE_OK;
}

void de_json_writer_destroy(de_json_writer *w) {
    if (!w || !w->heap)
        return;
    const de_allocator *a = w->buf.alloc;
    de__json_writer_free(w);
    DE_FREE(a, w, sizeof *w);
}

de_result de_json_writer_text(const de_json_writer *w, de_str *out) {
    if (!w || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_writer_text: NULL argument");
    if (w->failed || !w->done)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_json_writer_text: %s",
                       w->failed ? "the writer failed" : "the value is not complete");
    *out = de_strbuf_view(&w->buf);
    return DE_OK;
}
