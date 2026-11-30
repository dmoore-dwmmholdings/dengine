/* de_notify.h — local notifications (DENG-982). Part of the platform module (layer foundation).
 *
 * Schedules, replaces and cancels notifications that the OS shows later, while the app is in
 * the background or not running: reminders, "your crate is ready". There is no server and no
 * push. iOS and iPadOS use UNUserNotificationCenter (src/platform/notify_uikit.m). Every other
 * platform has the stub (src/platform/notify_stub.c): the calls check their arguments as on iOS,
 * then return DE_ERR_UNSUPPORTED, and de_notify_permission_state() gives
 * DE_NOTIFY_PERMISSION_UNSUPPORTED. A game can therefore call the same code everywhere.
 *
 *     de_notify_request_permission(0, on_permission, game);   // asks once; iOS remembers
 *     de_notify_schedule(&(de_notify_request){
 *         .id = "crate-ready", .title = "Your crate is ready", .body = "Come and open it.",
 *         .sound = true, .trigger = DE_NOTIFY_TRIGGER_INTERVAL, .interval_s = 4 * 3600.0});
 *     de_notify_cancel("crate-ready");                         // the player opened it early
 *
 * When the user taps a notification and the app opens (from the background or from a cold
 * start), the next de_platform_pump() returns DE_EV_NOTIFICATION_OPENED with the
 * notification's id in `path` (de_platform.h).
 *
 * Threads: main thread only. Results that the OS reports later (permission answers, a refused
 * schedule) arrive on the main thread during de_platform_pump(): the permission callback is
 * called there, and a refused schedule is logged as a warning (category DE_LOG_CAT_PLATFORM).
 * The calls do not need de_platform_init(), but the asynchronous results and the opened events
 * need a running pump. The module keeps a small static state (the OS notification centre is
 * process-wide); it allocates nothing.
 */
#ifndef DE_NOTIFY_H
#define DE_NOTIFY_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

/** Size of an id buffer, with the NUL: an id is 1 to DE_NOTIFY_ID_MAX - 1 bytes. */
#define DE_NOTIFY_ID_MAX 64u
/** Longest title, in bytes without the NUL. */
#define DE_NOTIFY_TITLE_MAX 255u
/** Longest body, in bytes without the NUL. */
#define DE_NOTIFY_BODY_MAX 2047u
/** Shortest interval of a repeating interval trigger, in seconds (an iOS rule). */
#define DE_NOTIFY_MIN_REPEAT_S 60.0
/** Notifications the OS keeps per app (iOS keeps the 64 that fire soonest and drops the rest). */
#define DE_NOTIFY_OS_PENDING_MAX 64u

/** What the user allowed. */
typedef enum de_notify_permission {
    DE_NOTIFY_PERMISSION_UNSUPPORTED,    /**< this platform has no local notifications */
    DE_NOTIFY_PERMISSION_UNKNOWN,        /**< not read from the OS yet (it answers in a pump) */
    DE_NOTIFY_PERMISSION_NOT_DETERMINED, /**< the user was never asked */
    DE_NOTIFY_PERMISSION_DENIED,         /**< the user said no; only the Settings app changes it */
    DE_NOTIFY_PERMISSION_AUTHORIZED,     /**< notifications are shown */
    DE_NOTIFY_PERMISSION_PROVISIONAL,    /**< shown quietly in the notification centre only */
    DE_NOTIFY_PERMISSION_EPHEMERAL       /**< App Clip: allowed for a limited time */
} de_notify_permission;

/** Options of de_notify_request_permission() (a bit mask). 0 asks for alert, badge and sound. */
typedef enum de_notify_option {
    DE_NOTIFY_OPTION_ALERT = 1u << 0,
    DE_NOTIFY_OPTION_BADGE = 1u << 1,
    DE_NOTIFY_OPTION_SOUND = 1u << 2,
    /** Ask for provisional permission: no prompt; notifications go quietly to the notification
     * centre until the user chooses. */
    DE_NOTIFY_OPTION_PROVISIONAL = 1u << 3
} de_notify_option;

/** All the de_notify_option bits. */
#define DE_NOTIFY_OPTION_ALL 0xFu

/** When a notification fires. */
typedef enum de_notify_trigger {
    DE_NOTIFY_TRIGGER_INTERVAL, /**< `interval_s` seconds from now (and then every `interval_s`
                                     seconds when `repeats`) */
    DE_NOTIFY_TRIGGER_CALENDAR  /**< the next time the wall clock matches `date` (and every
                                     match after it when `repeats`), in the device's time zone */
} de_notify_trigger;

/**
 * A calendar match for DE_NOTIFY_TRIGGER_CALENDAR. `year`, `month`, `day` and `weekday` are 0
 * for "any", so `{.hour = 9}` with `repeats` is every day at 09:00:00 and `{.weekday = 2,
 * .hour = 18, .minute = 30}` is every Monday at 18:30. `hour`, `minute` and `second` always
 * match. A zeroed date is every midnight.
 */
typedef struct de_notify_date {
    i32 year;    /**< 0 any, else 1..9999 */
    i32 month;   /**< 0 any, else 1..12 */
    i32 day;     /**< 0 any, else 1..31 (day of the month) */
    i32 weekday; /**< 0 any, else 1..7, 1 = Sunday (the Gregorian calendar's numbering) */
    i32 hour;    /**< 0..23 */
    i32 minute;  /**< 0..59 */
    i32 second;  /**< 0..59 */
} de_notify_date;

/** One notification for de_notify_schedule(). The strings are UTF-8 and are copied by the call. */
typedef struct de_notify_request {
    /** Required. Names the notification for de_notify_cancel() and DE_EV_NOTIFICATION_OPENED.
     * Scheduling an id that is already pending replaces it. */
    const char *id;
    const char *title; /**< may be NULL or empty when `body` is set */
    const char *body;  /**< may be NULL or empty when `title` is set */
    /** true: set the app icon's badge to `badge` when the notification is shown (0 clears it).
     * false: the badge is left as it is. */
    bool set_badge;
    u32 badge;  /**< at most INT32_MAX */
    bool sound; /**< play the default notification sound */
    de_notify_trigger trigger;
    f64 interval_s;      /**< DE_NOTIFY_TRIGGER_INTERVAL: > 0, finite; >= 60 when `repeats` */
    de_notify_date date; /**< DE_NOTIFY_TRIGGER_CALENDAR */
    bool repeats;
} de_notify_request;

/**
 * Called once with the answer to de_notify_request_permission(), on the main thread, during
 * de_platform_pump(). `result` is DE_OK when the OS answered (`state` is then the new state,
 * which may be DE_NOTIFY_PERMISSION_DENIED), or DE_ERR_IO when the OS reported an error.
 */
typedef void (*de_notify_permission_fn)(de_result result, de_notify_permission state, void *user);

/**
 * Asks the user for permission to show notifications. iOS shows its prompt only the first time;
 * later calls answer at once with the stored state. `options` is a de_notify_option mask (0 =
 * alert, badge and sound). `fn` may be NULL.
 * @return DE_OK (the answer comes through `fn`), DE_ERR_INVALID_ARGUMENT (unknown option bits),
 *         DE_ERR_BUSY (an earlier request has not been answered yet), or DE_ERR_UNSUPPORTED.
 */
DE_API de_result de_notify_request_permission(u32 options, de_notify_permission_fn fn, void *user);

/**
 * The permission state as last read from the OS. The module reads it when first used, after
 * every permission request and after every de_notify_refresh_permission(), so it is
 * DE_NOTIFY_PERMISSION_UNKNOWN until a pump after the first call. Never blocks.
 */
DE_API de_notify_permission de_notify_permission_state(void);

/**
 * Reads the permission state from the OS again (the user may have changed it in Settings while
 * the app was in the background). The new state is visible from a later de_platform_pump().
 * @return DE_OK or DE_ERR_UNSUPPORTED.
 */
DE_API de_result de_notify_refresh_permission(void);

/**
 * Checks `req` and hands it to the OS. Without permission the OS accepts the request but does
 * not show it. A request the OS refuses later is logged (see the top of this file).
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL request; missing or too long id; no title and no
 *         body; too long title or body; a bad trigger, interval, date field or badge), or
 *         DE_ERR_UNSUPPORTED (after the checks, on platforms without notifications).
 */
DE_API de_result de_notify_schedule(const de_notify_request *req);

/**
 * Cancels the pending notification `id` and removes it from the notification centre if it was
 * shown. An unknown id is not an error.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL, empty or too long id) or DE_ERR_UNSUPPORTED.
 */
DE_API de_result de_notify_cancel(const char *id);

/** Cancels every pending notification of the app and clears the shown ones.
 * @return DE_OK or DE_ERR_UNSUPPORTED. */
DE_API de_result de_notify_cancel_all(void);

/** Sets the app icon's badge now (0 clears it). Needs the badge permission to show.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (above INT32_MAX) or DE_ERR_UNSUPPORTED. */
DE_API de_result de_notify_set_badge(u32 count);

/** Whether a notification that fires while the app is in the foreground is shown (banner, list
 * and sound as requested). Default false, as on iOS: the game shows its own message. */
DE_API void de_notify_set_show_in_foreground(bool show);

/** Checks `req` like de_notify_schedule() does, without scheduling it. Works on every platform.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT (with a message in de_error_last()). */
DE_API de_result de_notify_validate(const de_notify_request *req);

/** The name of a permission state ("authorized"). Never NULL; unknown values give "?". */
DE_API const char *de_notify_permission_name(de_notify_permission p);

DE_EXTERN_C_END
#endif /* DE_NOTIFY_H */
