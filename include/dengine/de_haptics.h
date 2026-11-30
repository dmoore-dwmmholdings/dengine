/* de_haptics.h — device haptic feedback (DENG-983). Part of the platform module (layer foundation).
 *
 * Short taps for UI and game events: an impact (a button, a collision), a notification pattern
 * (success, warning, error) and a selection tick (a picker or a slider step). iOS and iPadOS use
 * UIFeedbackGenerator (src/platform/haptics_uikit.m). Every other platform has the stub
 * (src/platform/haptics_stub.c): the calls check their arguments as on iOS, then return
 * DE_ERR_UNSUPPORTED, and de_haptics_is_supported() gives false. A game can therefore call the
 * same code everywhere and ignore the result of a tap.
 *
 *     if (de_haptics_is_supported())
 *         de_haptics_impact(DE_HAPTIC_IMPACT_MEDIUM, 1.0f);
 *     de_haptics_notification(DE_HAPTIC_NOTIFY_SUCCESS);
 *     de_haptics_selection();
 *
 * This is the device's own haptic engine. Gamepad rumble is in de_input.h.
 *
 * Threads: main thread only, like the rest of the platform module. The iOS backend calls
 * UIFeedbackGenerator on the main thread (a call from another thread is queued to it). Taps are
 * fire and forget: there is no result from the OS. Allocates nothing.
 */
#ifndef DE_HAPTICS_H
#define DE_HAPTICS_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

/** Weight of an impact (UIImpactFeedbackStyle). */
typedef enum de_haptic_impact_style {
    DE_HAPTIC_IMPACT_LIGHT,
    DE_HAPTIC_IMPACT_MEDIUM,
    DE_HAPTIC_IMPACT_HEAVY,
    DE_HAPTIC_IMPACT_SOFT, /**< a dull, cushioned tap */
    DE_HAPTIC_IMPACT_RIGID /**< a sharp, hard tap */
} de_haptic_impact_style;

/** Pattern of a notification feedback (UINotificationFeedbackType). */
typedef enum de_haptic_notify_type {
    DE_HAPTIC_NOTIFY_SUCCESS,
    DE_HAPTIC_NOTIFY_WARNING,
    DE_HAPTIC_NOTIFY_ERROR
} de_haptic_notify_type;

/** Whether this device can play haptics. false on every platform without a backend, and on iOS
 * devices without a haptic engine (some iPads and the Simulator). Cheap; may be called every
 * frame. */
DE_API bool de_haptics_is_supported(void);

/**
 * Plays an impact. `intensity` is 0..1 (finite); 1 is the style's normal strength.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (unknown style; intensity NaN or outside 0..1), or
 *         DE_ERR_UNSUPPORTED (after the checks, when de_haptics_is_supported() is false).
 */
DE_API de_result de_haptics_impact(de_haptic_impact_style style, f32 intensity);

/**
 * Plays a success, warning or error pattern.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (unknown type) or DE_ERR_UNSUPPORTED.
 */
DE_API de_result de_haptics_notification(de_haptic_notify_type type);

/** Plays the light tick of a selection change (a picker row, a slider step).
 * @return DE_OK or DE_ERR_UNSUPPORTED. */
DE_API de_result de_haptics_selection(void);

/** Tells the OS a tap is coming soon so that it can wake the haptic engine and cut the latency.
 * Optional; a no-op where haptics are unsupported.
 * @return DE_OK or DE_ERR_UNSUPPORTED. */
DE_API de_result de_haptics_prepare(void);

/** Checks the arguments of de_haptics_impact() without playing. Works on every platform.
 * @return DE_OK or DE_ERR_INVALID_ARGUMENT (with a message in de_error_last()). */
DE_API de_result de_haptics_validate_impact(de_haptic_impact_style style, f32 intensity);

/** The name of an impact style ("medium"). Never NULL; unknown values give "?". */
DE_API const char *de_haptic_impact_style_name(de_haptic_impact_style s);

/** The name of a notification type ("success"). Never NULL; unknown values give "?". */
DE_API const char *de_haptic_notify_type_name(de_haptic_notify_type t);

DE_EXTERN_C_END
#endif /* DE_HAPTICS_H */
