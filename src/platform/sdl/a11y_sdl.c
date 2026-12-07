/* DENG-1327: the window variant of the accessibility bridge. SDL headers stay in sdl/, so the
 * lookup of the native NSWindow or UIWindow is here; the bridge itself is a11y_appkit.m. */
#include "platform/sdl/sdl_internal.h"
#include "platform/a11y_internal.h"

de_result de_platform_a11y_create(de_window w, de_a11y_action_fn action, void *user,
                                  de_platform_a11y **out) {
    if (!out || !action)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_create: null out or action");
    *out = NULL;
#if defined(SDL_PLATFORM_MACOS)
    de_native_window native = de_window_native(w);
    if (!native.sdl_window)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: no native window");
    void *ns_window = SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window *)native.sdl_window),
                                             SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL);
    if (!ns_window)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: no NSWindow");
    return de__a11y_appkit_create_window(ns_window, action, user, out);
#elif defined(SDL_PLATFORM_IOS)
    de_native_window native = de_window_native(w);
    if (!native.sdl_window)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: no native window");
    void *ui_window = SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window *)native.sdl_window),
                                             SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    if (!ui_window)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: no UIWindow");
    return de__a11y_uikit_create_window(ui_window, action, user, out);
#else
    (void)w;
    (void)user;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "accessibility bridge: not available on this platform");
#endif
}
