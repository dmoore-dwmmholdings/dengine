/* window_uikit.m: the UIKit part of orientation (iOS and iPadOS; DENG-888). Compiled with
 * -fobjc-arc. Kept to what C cannot do: reading the window scene's interface orientation and
 * asking UIKit to re-read the supported orientations. SDL reads the orientations themselves
 * from SDL_HINT_ORIENTATIONS (window_sdl.c sets it). Main thread only. */
#include "platform/sdl/sdl_internal.h"

#import <UIKit/UIKit.h>

static UIWindow *de__uiwindow(SDL_Window *win) {
    /* __bridge: SDL owns the window; no retain or release here. */
    void *p = SDL_GetPointerProperty(SDL_GetWindowProperties(win),
                                     SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    return p ? (__bridge UIWindow *)p : nil;
}

static de_orientation de__from_uikit(UIInterfaceOrientation o) {
    switch (o) {
    case UIInterfaceOrientationPortrait:
        return DE_ORIENTATION_PORTRAIT;
    case UIInterfaceOrientationPortraitUpsideDown:
        return DE_ORIENTATION_PORTRAIT_UPSIDE_DOWN;
    case UIInterfaceOrientationLandscapeLeft:
        return DE_ORIENTATION_LANDSCAPE_LEFT;
    case UIInterfaceOrientationLandscapeRight:
        return DE_ORIENTATION_LANDSCAPE_RIGHT;
    default:
        return DE_ORIENTATION_UNKNOWN;
    }
}

static UIInterfaceOrientationMask de__to_uikit_mask(u32 mask) {
    UIInterfaceOrientationMask m = 0;
    if (mask & DE_ORIENTATION_BIT(DE_ORIENTATION_PORTRAIT))
        m |= UIInterfaceOrientationMaskPortrait;
    if (mask & DE_ORIENTATION_BIT(DE_ORIENTATION_PORTRAIT_UPSIDE_DOWN))
        m |= UIInterfaceOrientationMaskPortraitUpsideDown;
    if (mask & DE_ORIENTATION_BIT(DE_ORIENTATION_LANDSCAPE_LEFT))
        m |= UIInterfaceOrientationMaskLandscapeLeft;
    if (mask & DE_ORIENTATION_BIT(DE_ORIENTATION_LANDSCAPE_RIGHT))
        m |= UIInterfaceOrientationMaskLandscapeRight;
    return m;
}

de_orientation de__platform_sdl_uikit_orientation(SDL_Window *win) {
    @autoreleasepool {
        UIWindow *w = de__uiwindow(win);
        UIWindowScene *scene = w ? w.windowScene : nil;
        return scene ? de__from_uikit(scene.interfaceOrientation) : DE_ORIENTATION_UNKNOWN;
    }
}

void de__platform_sdl_uikit_orientations_changed(SDL_Window *win, u32 mask) {
    @autoreleasepool {
        UIWindow *w = de__uiwindow(win);
        if (!w)
            return;
        /* UIKit asks the view controller (SDL: the hint) again. */
        [w.rootViewController setNeedsUpdateOfSupportedInterfaceOrientations];
        UIWindowScene *scene = w.windowScene;
        const de_orientation now = scene ? de__from_uikit(scene.interfaceOrientation)
                                         : DE_ORIENTATION_UNKNOWN;
        if (!scene || mask == 0 || (mask & DE_ORIENTATION_BIT(now)) != 0)
            return;
        /* The current orientation is no longer allowed: rotate now. UIKit picks one of the
         * mask's orientations that the bundle and the device also allow. */
        UIWindowSceneGeometryPreferencesIOS *prefs = [[UIWindowSceneGeometryPreferencesIOS alloc]
            initWithInterfaceOrientations:de__to_uikit_mask(mask)];
        [scene requestGeometryUpdateWithPreferences:prefs
                                       errorHandler:^(NSError *error) {
                                         DE_WARN(DE_LOG_CAT_PLATFORM,
                                                 "orientation: UIKit refused the rotation: %s",
                                                 error.localizedDescription.UTF8String);
                                       }];
    }
}
