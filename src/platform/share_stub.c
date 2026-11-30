/* share_stub.c: the share sheet on platforms without a backend (everything but iOS and iPadOS;
 * DENG-984). de_share_present() checks its arguments exactly as the iOS backend does, so a bad
 * call fails the same way everywhere, then reports DE_ERR_UNSUPPORTED. The callback is never
 * called. */
#include "platform/share_internal.h"

bool de_share_is_supported(void) {
    return false;
}

de_result de_share_present(const de_share_request *req) {
    DE_TRY(de_share_validate(req));
    return DE_FAIL(DE_ERR_UNSUPPORTED, "de_share_present: the share sheet is not supported here");
}
