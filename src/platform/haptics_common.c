/* haptics_common.c: argument checks and names shared by every haptics backend (DENG-983). */
#include "platform/haptics_internal.h"

#include <math.h>

const char *de_haptic_impact_style_name(de_haptic_impact_style s) {
    switch (s) {
    case DE_HAPTIC_IMPACT_LIGHT: return "light";
    case DE_HAPTIC_IMPACT_MEDIUM: return "medium";
    case DE_HAPTIC_IMPACT_HEAVY: return "heavy";
    case DE_HAPTIC_IMPACT_SOFT: return "soft";
    case DE_HAPTIC_IMPACT_RIGID: return "rigid";
    }
    return "?";
}

const char *de_haptic_notify_type_name(de_haptic_notify_type t) {
    switch (t) {
    case DE_HAPTIC_NOTIFY_SUCCESS: return "success";
    case DE_HAPTIC_NOTIFY_WARNING: return "warning";
    case DE_HAPTIC_NOTIFY_ERROR: return "error";
    }
    return "?";
}

de_result de_haptics_validate_impact(de_haptic_impact_style style, f32 intensity) {
    if ((int)style < (int)DE_HAPTIC_IMPACT_LIGHT || (int)style > (int)DE_HAPTIC_IMPACT_RIGID)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_haptics_impact: unknown style %d", (int)style);
    if (!isfinite(intensity) || intensity < 0.0f || intensity > 1.0f)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_haptics_impact: intensity %g is not in 0..1", (double)intensity);
    return DE_OK;
}

de_result de__haptics_check_notify(de_haptic_notify_type type) {
    if ((int)type < (int)DE_HAPTIC_NOTIFY_SUCCESS || (int)type > (int)DE_HAPTIC_NOTIFY_ERROR)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_haptics_notification: unknown type %d",
                       (int)type);
    return DE_OK;
}
