/* notify_stub.c: local notifications on platforms without a backend (everything but iOS and
 * iPadOS; DENG-982). Every call checks its arguments exactly as the iOS backend does, so a bad
 * call fails the same way everywhere, then reports DE_ERR_UNSUPPORTED. */
#include "platform/notify_internal.h"

static de_result de__unsupported(const char *fn) {
    return DE_FAIL(DE_ERR_UNSUPPORTED, "%s: local notifications are not supported here", fn);
}

de_result de_notify_request_permission(u32 options, de_notify_permission_fn fn, void *user) {
    (void)fn;
    (void)user;
    DE_TRY(de__notify_check_options(options));
    return de__unsupported("de_notify_request_permission");
}

de_notify_permission de_notify_permission_state(void) {
    return DE_NOTIFY_PERMISSION_UNSUPPORTED;
}

de_result de_notify_refresh_permission(void) {
    return de__unsupported("de_notify_refresh_permission");
}

de_result de_notify_schedule(const de_notify_request *req) {
    DE_TRY(de_notify_validate(req));
    return de__unsupported("de_notify_schedule");
}

de_result de_notify_cancel(const char *id) {
    DE_TRY(de__notify_check_id(id, "de_notify_cancel"));
    return de__unsupported("de_notify_cancel");
}

de_result de_notify_cancel_all(void) {
    return de__unsupported("de_notify_cancel_all");
}

de_result de_notify_set_badge(u32 count) {
    if (count > 0x7FFFFFFFu)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify_set_badge: %u is above INT32_MAX",
                       count);
    return de__unsupported("de_notify_set_badge");
}
