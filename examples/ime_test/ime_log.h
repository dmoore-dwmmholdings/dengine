/* ime_log.h: the pure logic of the IME test example (DENG-1002). It turns what the engine reports
 * each frame (de_text_input_get(): the IME composition and the committed text) into the events
 * the owner checks by eye on a device: marked text started, changed, cancelled, and text
 * committed. It also keeps the last lines for the on-screen log. No engine types, so a headless
 * unit test (tests/unit/ui/test_ime_log.c) drives it directly. */
#ifndef IME_LOG_H
#define IME_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IME_TEXT_MAX   64 /* bytes kept of a composition or commit, with the NUL */
#define IME_STEP_MAX   3  /* most events one frame can give: commit, then a new composition */
#define IME_RING_LINES 10
#define IME_LINE_MAX   96

typedef enum ime_kind {
    IME_MARKED_START = 1, /* the composition went from empty to some text (marked text) */
    IME_MARKED_UPDATE,    /* the composition text, its cursor or its selected clause changed */
    IME_MARKED_CANCEL,    /* the composition ended with no commit (Escape, focus lost) */
    IME_COMMIT            /* text was committed (typed, or the IME accepted a composition) */
} ime_kind;

typedef struct ime_event {
    ime_kind kind;
    uint32_t bytes;      /* UTF-8 bytes of the full text (may exceed what `text` keeps) */
    uint32_t codepoints; /* code points of the full text */
    int32_t cursor;      /* composition cursor in code points; -1 unknown (commits: -1) */
    int32_t length;      /* selected code points after the cursor; -1 unknown */
    char text[IME_TEXT_MAX]; /* the text, cut on a code point boundary */
} ime_event;

typedef struct ime_tracker {
    bool composing;
    int32_t cursor, length;
    char text[IME_TEXT_MAX];
    uint32_t starts, updates, cancels, commits; /* totals, for the status line */
} ime_tracker;

/* One frame. `composition` and `committed` are UTF-8 and may be NULL (empty). Writes up to
 * IME_STEP_MAX events to `out` and returns the count. A commit comes before a composition that
 * starts in the same frame; a composition that ends in a frame with a commit is not a cancel. */
size_t ime_tracker_step(ime_tracker *t, const char *composition, int32_t cursor, int32_t length,
                        const char *committed, uint32_t committed_bytes, ime_event out[IME_STEP_MAX]);

/* "marked-start 3B 1cp U+3042 cursor=1 sel=0". Code points are shown as U+XXXX, because the
 * example's font has no CJK glyphs. Returns the length written, without the NUL. */
size_t ime_event_format(const ime_event *e, char *out, size_t capacity);

/* The last lines, oldest first. */
typedef struct ime_ring {
    char lines[IME_RING_LINES][IME_LINE_MAX];
    uint32_t head;  /* next slot */
    uint32_t count; /* lines held, at most IME_RING_LINES */
    uint32_t total; /* lines pushed since the start; each line is numbered with it */
} ime_ring;

void ime_ring_push(ime_ring *r, const char *line); /* numbers the line: "#12 text" */
void ime_ring_clear(ime_ring *r);
/* The held lines joined with '\n', oldest first, NUL-terminated. Returns the length. */
size_t ime_ring_join(const ime_ring *r, char *out, size_t capacity);

#endif
