/* native_uikit.m: the native module backend on iOS and iPadOS (de_native.h, DENG-988). Compiled
 * with -fobjc-arc.
 *
 * SDL owns the UIApplication and scene delegates, so the engine does not add delegate methods:
 * it observes the UIApplication notifications, which UIKit posts on the main thread for every
 * state change, also in a scene-based app. +load installs the observers before
 * UIApplicationMain() runs, so DE_NATIVE_DID_FINISH_LAUNCHING is never missed. The class is in
 * the object file of de__native_backend_start(), which de_native_register() calls, so it is linked
 * whenever a game registers a module.
 *
 * Opened URLs do not come through here: SDL's scene delegate turns them into SDL_EVENT_DROP_FILE,
 * and the event pump offers them to the modules (sdl/events_sdl.c).
 */
#include "platform/native_internal.h"

#import <UIKit/UIKit.h>

@interface DeNativeObserver : NSObject
@end

static NSMutableArray *g_observers;

static void de__native_observe(NSNotificationName name, de_native_event ev) {
    id token = [NSNotificationCenter.defaultCenter addObserverForName:name
                                                               object:nil
                                                                queue:nil
                                                           usingBlock:^(NSNotification *note) {
                                                             (void)note;
                                                             de__native_dispatch_event(ev);
                                                           }];
    [g_observers addObject:token];
}

static void de__native_install(void) {
    if (g_observers != nil)
        return;
    g_observers = [NSMutableArray array];
    de__native_observe(UIApplicationDidFinishLaunchingNotification,
                       DE_NATIVE_DID_FINISH_LAUNCHING);
    de__native_observe(UIApplicationDidBecomeActiveNotification, DE_NATIVE_DID_BECOME_ACTIVE);
    de__native_observe(UIApplicationWillResignActiveNotification, DE_NATIVE_WILL_RESIGN_ACTIVE);
    de__native_observe(UIApplicationDidEnterBackgroundNotification,
                       DE_NATIVE_DID_ENTER_BACKGROUND);
    de__native_observe(UIApplicationWillEnterForegroundNotification,
                       DE_NATIVE_WILL_ENTER_FOREGROUND);
    de__native_observe(UIApplicationWillTerminateNotification, DE_NATIVE_WILL_TERMINATE);
    de__native_observe(UIApplicationDidReceiveMemoryWarningNotification, DE_NATIVE_LOW_MEMORY);
}

@implementation DeNativeObserver
+ (void)load {
    de__native_install();
}
@end

void de__native_backend_start(void) {
    /* +load ran first in an app; this covers a registration from a library loaded later. Main
     * thread only, like the rest of the API. */
    de__native_install();
}
