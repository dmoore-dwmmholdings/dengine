/* notify_common.c: argument checks, permission cache and the opened-id queue of local
 * notifications (de_notify.h, DENG-982). Portable C; the OS part is notify_uikit.m (iOS) or
 * notify_stub.c. */
#include "platform/notify_internal.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct de__notify_state {
    de_notify_permission permission;
    bool show_in_foreground;
    u32 opened_head, opened_count;
    char opened[DE__NOTIFY_OPENED_MAX][DE_NOTIFY_ID_MAX];
} de__notify_state;

/* Process-wide like the OS notification centre it mirrors. Zero is a valid start state, but the
 * backend sets the real permission state on first use. */
static de__notify_state g_notify;

/* ---------- Checks ---------- */

/* Length of `s` up to `limit + 1` bytes, so a very long string is not walked to its end. */
static size_t de__bounded_len(const char *s, size_t limit) {
    size_t n = 0;
    while (n <= limit && s[n] != '\0')
        ++n;
    return n;
}

/* Whether the first `n` bytes of `s` are well-formed UTF-8 (no overlongs, no surrogates,
 * nothing above U+10FFFF). The OS strings are built from UTF-8 and refuse anything else. */
static bool de__utf8_ok(const char *s, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i < n) {
        const unsigned c = p[i];
        size_t len;
        unsigned cp;
        if (c < 0x80u) {
            ++i;
            continue;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            len = 2;
            cp = c & 0x1Fu;
        } else if (c >= 0xE0u && c <= 0xEFu) {
            len = 3;
            cp = c & 0x0Fu;
        } else if (c >= 0xF0u && c <= 0xF4u) {
            len = 4;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (n - i < len)
            return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0u) != 0x80u)
                return false;
            cp = (cp << 6) | (p[i + k] & 0x3Fu);
        }
        if ((len == 3 && cp < 0x800u) || (len == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) ||
            (cp >= 0xD800u && cp <= 0xDFFFu))
            return false;
        i += len;
    }
    return true;
}

de_result de__notify_check_id(const char *id, const char *what) {
    if (id == NULL || id[0] == '\0')
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: the id is NULL or empty", what);
    const size_t n = de__bounded_len(id, DE_NOTIFY_ID_MAX - 1u);
    if (n > DE_NOTIFY_ID_MAX - 1u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: the id is longer than %u bytes", what,
                       DE_NOTIFY_ID_MAX - 1u);
    if (!de__utf8_ok(id, n))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: the id is not valid UTF-8", what);
    return DE_OK;
}

de_result de__notify_check_options(u32 options) {
    if ((options & ~(u32)DE_NOTIFY_OPTION_ALL) != 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_notify_request_permission: unknown option bits 0x%x",
                       options & ~(u32)DE_NOTIFY_OPTION_ALL);
    return DE_OK;
}

static bool de__in(i32 v, i32 lo, i32 hi) {
    return v >= lo && v <= hi;
}

static de_result de__check_date(const de_notify_date *d) {
    /* 0 is "any" for the date fields; the time fields always match. */
    if (d->year != 0 && !de__in(d->year, 1, 9999))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: year %d is not 0 or 1..9999",
                       (int)d->year);
    if (!de__in(d->month, 0, 12))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: month %d is not 0..12", (int)d->month);
    if (!de__in(d->day, 0, 31))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: day %d is not 0..31", (int)d->day);
    if (!de__in(d->weekday, 0, 7))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: weekday %d is not 0..7",
                       (int)d->weekday);
    if (!de__in(d->hour, 0, 23))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: hour %d is not 0..23", (int)d->hour);
    if (!de__in(d->minute, 0, 59))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: minute %d is not 0..59",
                       (int)d->minute);
    if (!de__in(d->second, 0, 59))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: second %d is not 0..59",
                       (int)d->second);
    /* A month with fewer days: day 31 of month 2 never matches, so the OS would keep it
     * pending forever. */
    static const i32 max_day[13] = {31, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (d->day > max_day[d->month])
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: month %d has no day %d",
                       (int)d->month, (int)d->day);
    return DE_OK;
}

de_result de_notify_validate(const de_notify_request *req) {
    if (req == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify: the request is NULL");
    DE_TRY(de__notify_check_id(req->id, "de_notify"));
    const size_t title = req->title ? de__bounded_len(req->title, DE_NOTIFY_TITLE_MAX) : 0;
    const size_t body = req->body ? de__bounded_len(req->body, DE_NOTIFY_BODY_MAX) : 0;
    if (title == 0 && body == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': no title and no body", req->id);
    if (title > DE_NOTIFY_TITLE_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': the title is longer than %u bytes",
                       req->id, DE_NOTIFY_TITLE_MAX);
    if (body > DE_NOTIFY_BODY_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': the body is longer than %u bytes",
                       req->id, DE_NOTIFY_BODY_MAX);
    if (!de__utf8_ok(req->title ? req->title : "", title) ||
        !de__utf8_ok(req->body ? req->body : "", body))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': the title or body is not UTF-8",
                       req->id);
    if (req->set_badge && req->badge > (u32)INT32_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': badge %u is above INT32_MAX",
                       req->id, req->badge);
    switch (req->trigger) {
    case DE_NOTIFY_TRIGGER_INTERVAL:
        if (!isfinite(req->interval_s) || !(req->interval_s > 0.0))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_notify '%s': interval_s must be finite and above 0", req->id);
        if (req->repeats && req->interval_s < DE_NOTIFY_MIN_REPEAT_S)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_notify '%s': a repeating interval must be at least %.0f s",
                           req->id, DE_NOTIFY_MIN_REPEAT_S);
        return DE_OK;
    case DE_NOTIFY_TRIGGER_CALENDAR:
        return de__check_date(&req->date);
    default:
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify '%s': unknown trigger %d", req->id,
                       (int)req->trigger);
    }
}

const char *de_notify_permission_name(de_notify_permission p) {
    switch (p) {
    case DE_NOTIFY_PERMISSION_UNSUPPORTED:
        return "unsupported";
    case DE_NOTIFY_PERMISSION_UNKNOWN:
        return "unknown";
    case DE_NOTIFY_PERMISSION_NOT_DETERMINED:
        return "not determined";
    case DE_NOTIFY_PERMISSION_DENIED:
        return "denied";
    case DE_NOTIFY_PERMISSION_AUTHORIZED:
        return "authorized";
    case DE_NOTIFY_PERMISSION_PROVISIONAL:
        return "provisional";
    case DE_NOTIFY_PERMISSION_EPHEMERAL:
        return "ephemeral";
    }
    return "?";
}

/* ---------- State ---------- */

void de__notify_set_permission(de_notify_permission p) {
    g_notify.permission = p;
}

de_notify_permission de__notify_get_permission(void) {
    return g_notify.permission;
}

void de_notify_set_show_in_foreground(bool show) {
    g_notify.show_in_foreground = show;
}

bool de__notify_show_in_foreground(void) {
    return g_notify.show_in_foreground;
}

/* ---------- Opened queue ---------- */

void de__notify_push_opened(const char *id) {
    if (id == NULL)
        id = "";
    if (g_notify.opened_count == DE__NOTIFY_OPENED_MAX) {
        DE_WARN(DE_LOG_CAT_PLATFORM, "notify: opened queue full, dropping the oldest id");
        g_notify.opened_head = (g_notify.opened_head + 1u) % DE__NOTIFY_OPENED_MAX;
        --g_notify.opened_count;
    }
    const u32 slot = (g_notify.opened_head + g_notify.opened_count) % DE__NOTIFY_OPENED_MAX;
    char *dst = g_notify.opened[slot];
    size_t n = de__bounded_len(id, DE_NOTIFY_ID_MAX - 1u);
    if (n > DE_NOTIFY_ID_MAX - 1u) {
        n = DE_NOTIFY_ID_MAX - 1u;
        /* Do not end inside a UTF-8 sequence: back up over continuation bytes. */
        while (n > 0 && ((unsigned char)id[n] & 0xC0u) == 0x80u)
            --n;
    }
    memcpy(dst, id, n);
    dst[n] = '\0';
    ++g_notify.opened_count;
}

u32 de__notify_take_opened(de_app_event *out, u32 max, bool drop, de_arena *strings) {
    if (drop) {
        g_notify.opened_head = 0;
        g_notify.opened_count = 0;
        return 0;
    }
    u32 n = 0;
    while (n < max && g_notify.opened_count > 0) {
        const char *id = g_notify.opened[g_notify.opened_head];
        g_notify.opened_head = (g_notify.opened_head + 1u) % DE__NOTIFY_OPENED_MAX;
        --g_notify.opened_count;
        const size_t len = strlen(id) + 1;
        char *copy = strings ? (char *)de_arena_push(strings, len, 1) : NULL;
        if (copy == NULL) {
            de_error_clear();
            DE_WARN(DE_LOG_CAT_PLATFORM, "notify: opened id '%s' did not fit, dropped", id);
            continue;
        }
        memcpy(copy, id, len);
        memset(&out[n], 0, sizeof out[n]);
        out[n].kind = DE_EV_NOTIFICATION_OPENED;
        out[n].path = copy;
        ++n;
    }
    return n;
}

u32 de__notify_opened_count(void) {
    return g_notify.opened_count;
}

void de__notify_reset(void) {
    memset(&g_notify, 0, sizeof g_notify);
}
