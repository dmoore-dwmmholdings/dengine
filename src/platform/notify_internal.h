/* notify_internal.h: shared parts of local notifications (de_notify.h, DENG-982).
 *
 * notify_common.c holds the argument checks, the permission state and the queue of
 * "opened from a notification" ids that de_platform_pump() turns into DE_EV_NOTIFICATION_OPENED.
 * The backend is notify_uikit.m on iOS and iPadOS, notify_stub.c everywhere else. Every
 * function here is main-thread only, like the public API.
 */
#ifndef DE_PLATFORM_NOTIFY_INTERNAL_H
#define DE_PLATFORM_NOTIFY_INTERNAL_H

#include <dengine/de_memory.h>
#include <dengine/de_notify.h>
#include <dengine/de_platform.h>

/** Opened ids kept until a pump takes them. A full queue drops the oldest id. */
#define DE__NOTIFY_OPENED_MAX 8u

/** Checks a notification id: 1 .. DE_NOTIFY_ID_MAX - 1 bytes. DE_FAILs with `what` in the
 * message. */
de_result de__notify_check_id(const char *id, const char *what);

/** Checks a de_notify_request_permission() option mask. */
de_result de__notify_check_options(u32 options);

/** The cached permission state (set by the backend). */
void de__notify_set_permission(de_notify_permission p);
de_notify_permission de__notify_get_permission(void);

/** The foreground-presentation flag (de_notify_set_show_in_foreground). */
bool de__notify_show_in_foreground(void);

/** Queues `id` as opened (the backend calls it when the user taps a notification). An id that
 * is too long is cut at a UTF-8 code point boundary. */
void de__notify_push_opened(const char *id);

/**
 * Moves up to `max` queued opened ids, oldest first, to `out` as DE_EV_NOTIFICATION_OPENED
 * events whose `path` is copied into `strings` (the pump's per-pump arena). With `drop`, the
 * queue is emptied and nothing is written. An id that does not fit in `strings` is dropped
 * with a warning. Returns the number of events written.
 */
u32 de__notify_take_opened(de_app_event *out, u32 max, bool drop, de_arena *strings);

/** Number of queued opened ids (tests). */
u32 de__notify_opened_count(void);

/** Clears the queue, the permission cache and the flags (tests). */
void de__notify_reset(void);

#endif /* DE_PLATFORM_NOTIFY_INTERNAL_H */
