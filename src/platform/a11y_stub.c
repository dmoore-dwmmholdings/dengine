/* DENG-1327: no screen-reader backend on this platform (everything except macOS). The UI keeps
 * its neutral accessibility tree; it just has nowhere to send it. */
#include "platform/a11y_internal.h"
#include <dengine/de_debug.h>

de_result de_platform_a11y_create_view(void *ns_view, de_a11y_action_fn action, void *user,
                                       de_platform_a11y **out) {
    (void)ns_view;
    (void)action;
    (void)user;
    if (out)
        *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "accessibility bridge: not available on this platform");
}

de_result de_platform_a11y_set(de_platform_a11y *a11y, const de_a11y_node *nodes, u32 count,
                               f32 pixels_per_point) {
    (void)a11y;
    (void)nodes;
    (void)count;
    (void)pixels_per_point;
    return DE_ERR_UNSUPPORTED;
}

void de_platform_a11y_destroy(de_platform_a11y *a11y) {
    (void)a11y;
}
