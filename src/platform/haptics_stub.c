/* haptics_stub.c: device haptics on platforms without a backend (everything but iOS and iPadOS;
 * DENG-983). Every call checks its arguments exactly as the iOS backend does, so a bad call fails
 * the same way everywhere, then reports DE_ERR_UNSUPPORTED. */
#include "platform/haptics_internal.h"

static de_result de__unsupported(const char *fn) {
    return DE_FAIL(DE_ERR_UNSUPPORTED, "%s: device haptics are not supported here", fn);
}

bool de_haptics_is_supported(void) {
    return false;
}

de_result de_haptics_impact(de_haptic_impact_style style, f32 intensity) {
    DE_TRY(de_haptics_validate_impact(style, intensity));
    return de__unsupported("de_haptics_impact");
}

de_result de_haptics_notification(de_haptic_notify_type type) {
    DE_TRY(de__haptics_check_notify(type));
    return de__unsupported("de_haptics_notification");
}

de_result de_haptics_selection(void) {
    return de__unsupported("de_haptics_selection");
}

de_result de_haptics_prepare(void) {
    return de__unsupported("de_haptics_prepare");
}
