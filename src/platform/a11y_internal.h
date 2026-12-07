#ifndef DE_PLATFORM_A11Y_INTERNAL_H
#define DE_PLATFORM_A11Y_INTERNAL_H
#include <dengine/de_platform.h>

/* macOS only (a11y_appkit.m): a bridge on the content view of an NSWindow. Used by
 * sdl/a11y_sdl.c, which owns the SDL-to-NSWindow lookup. */
de_result de__a11y_appkit_create_window(void *ns_window, de_a11y_action_fn action, void *user,
                                        de_platform_a11y **out);

/* iOS and iPadOS only (a11y_uikit.m): a bridge on the root view of a UIWindow. Used by
 * sdl/a11y_sdl.c, which owns the SDL-to-UIWindow lookup. */
de_result de__a11y_uikit_create_window(void *ui_window, de_a11y_action_fn action, void *user,
                                       de_platform_a11y **out);
#endif
