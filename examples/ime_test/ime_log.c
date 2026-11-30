#include "ime_log.h"
#include <stdio.h>
#include <string.h>

/* Length of the UTF-8 sequence that starts with `lead`, 1 for a stray or invalid byte. */
static size_t seq_len(unsigned char lead) {
    if (lead >= 0xF0)
        return 4;
    if (lead >= 0xE0)
        return 3;
    if (lead >= 0xC0)
        return 2;
    return 1;
}

static uint32_t decode(const char *s, size_t n, size_t *used) {
    const unsigned char *p = (const unsigned char *)s;
    size_t len = seq_len(p[0]);
    if (len > n)
        len = n; /* truncated sequence: take what is there */
    uint32_t cp = len == 1 ? p[0] : len == 2 ? p[0] & 0x1Fu : len == 3 ? p[0] & 0x0Fu : p[0] & 0x07u;
    for (size_t i = 1; i < len; ++i)
        cp = cp << 6 | (p[i] & 0x3Fu);
    *used = len;
    return cp;
}

static uint32_t count_codepoints(const char *s, size_t n) {
    uint32_t count = 0;
    for (size_t i = 0; i < n;) {
        size_t used;
        (void)decode(s + i, n - i, &used);
        i += used;
        ++count;
    }
    return count;
}

/* Copies `s` (n bytes) into `dst`, cut on a code point boundary so that it fits IME_TEXT_MAX. */
static void keep(char dst[IME_TEXT_MAX], const char *s, size_t n) {
    size_t used = 0;
    while (used < n) {
        size_t len = seq_len((unsigned char)s[used]);
        if (len > n - used)
            len = n - used;
        if (used + len > IME_TEXT_MAX - 1)
            break;
        used += len;
    }
    memcpy(dst, s, used);
    dst[used] = '\0';
}

static void fill(ime_event *e, ime_kind kind, const char *s, size_t n, int32_t cursor,
                 int32_t length) {
    memset(e, 0, sizeof *e);
    e->kind = kind;
    e->bytes = (uint32_t)n;
    e->codepoints = count_codepoints(s, n);
    e->cursor = cursor;
    e->length = length;
    keep(e->text, s, n);
}

size_t ime_tracker_step(ime_tracker *t, const char *composition, int32_t cursor, int32_t length,
                        const char *committed, uint32_t committed_bytes,
                        ime_event out[IME_STEP_MAX]) {
    size_t n = 0;
    const size_t comp_len = composition != NULL ? strlen(composition) : 0;
    if (committed != NULL && committed_bytes > 0) {
        fill(&out[n++], IME_COMMIT, committed, committed_bytes, -1, -1);
        ++t->commits;
    }
    if (comp_len > 0) {
        char now[IME_TEXT_MAX];
        keep(now, composition, comp_len);
        if (!t->composing) {
            fill(&out[n++], IME_MARKED_START, composition, comp_len, cursor, length);
            ++t->starts;
        } else if (strcmp(now, t->text) != 0 || cursor != t->cursor || length != t->length) {
            fill(&out[n++], IME_MARKED_UPDATE, composition, comp_len, cursor, length);
            ++t->updates;
        }
        t->composing = true;
        t->cursor = cursor;
        t->length = length;
        memcpy(t->text, now, sizeof now);
    } else if (t->composing) {
        /* The composition is gone. With a commit in the same frame the IME accepted it. */
        if (n == 0) {
            fill(&out[n++], IME_MARKED_CANCEL, t->text, strlen(t->text), t->cursor, t->length);
            ++t->cancels;
        }
        t->composing = false;
        t->text[0] = '\0';
        t->cursor = t->length = 0;
    }
    return n;
}

size_t ime_event_format(const ime_event *e, char *out, size_t capacity) {
    static const char *const names[] = {"?", "marked-start", "marked-update", "marked-cancel",
                                        "commit"};
    if (capacity == 0)
        return 0;
    const size_t name_index = e->kind >= IME_MARKED_START && e->kind <= IME_COMMIT ? e->kind : 0;
    int w = snprintf(out, capacity, "%s %uB %ucp", names[name_index], (unsigned)e->bytes,
                     (unsigned)e->codepoints);
    size_t at = w < 0 ? 0 : (size_t)w < capacity ? (size_t)w : capacity - 1;
    /* At most 6 code points are listed. */
    const size_t text_len = strlen(e->text);
    uint32_t shown = 0;
    for (size_t i = 0; i < text_len && shown < 6;) {
        size_t used;
        uint32_t cp = decode(e->text + i, text_len - i, &used);
        i += used;
        ++shown;
        w = snprintf(out + at, capacity - at, " U+%04X", (unsigned)cp);
        if (w < 0)
            break;
        at += (size_t)w < capacity - at ? (size_t)w : capacity - at - 1;
    }
    if (e->codepoints > shown) {
        w = snprintf(out + at, capacity - at, " ...");
        if (w >= 0)
            at += (size_t)w < capacity - at ? (size_t)w : capacity - at - 1;
    }
    if (e->kind != IME_COMMIT) {
        w = snprintf(out + at, capacity - at, " cursor=%d sel=%d", (int)e->cursor, (int)e->length);
        if (w >= 0)
            at += (size_t)w < capacity - at ? (size_t)w : capacity - at - 1;
    }
    return at;
}

void ime_ring_push(ime_ring *r, const char *line) {
    snprintf(r->lines[r->head], IME_LINE_MAX, "#%u %s", (unsigned)(r->total + 1), line);
    r->head = (r->head + 1) % IME_RING_LINES;
    if (r->count < IME_RING_LINES)
        ++r->count;
    ++r->total;
}

void ime_ring_clear(ime_ring *r) {
    memset(r, 0, sizeof *r);
}

size_t ime_ring_join(const ime_ring *r, char *out, size_t capacity) {
    if (capacity == 0)
        return 0;
    size_t at = 0;
    out[0] = '\0';
    for (uint32_t i = 0; i < r->count; ++i) {
        const uint32_t slot = (r->head + IME_RING_LINES - r->count + i) % IME_RING_LINES;
        int w = snprintf(out + at, capacity - at, "%s%s", i > 0 ? "\n" : "", r->lines[slot]);
        if (w < 0)
            break;
        if ((size_t)w >= capacity - at) {
            at = capacity - 1;
            break;
        }
        at += (size_t)w;
    }
    return at;
}
