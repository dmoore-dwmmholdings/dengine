/* motion_appkit.m: Reduce Motion on macOS (DENG-1004).
 *
 * NSWorkspace.accessibilityDisplayShouldReduceMotion (System Settings > Accessibility > Display >
 * Reduce motion). NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification marks a possible
 * change; the next pump reads the value again. The observer is added on first use and kept for
 * the life of the process (it only sets a flag). macOS has no device motion sensors: motion goes
 * through sdl/sensor_sdl.c and reports DE_ERR_UNSUPPORTED there.
 */
#import <AppKit/AppKit.h>

#include "platform/de_atomic.h"
#include "platform/motion_internal.h"

static de_atomic_u32 g_changed;
static id g_observer;

bool de__reduce_motion_os_query(void) {
    @autoreleasepool {
        return [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion] ? true
                                                                                     : false;
    }
}

bool de__reduce_motion_os_changed(void) {
    if (!g_observer) {
        @autoreleasepool {
            NSNotificationCenter *nc = [[NSWorkspace sharedWorkspace] notificationCenter];
            g_observer = [nc
                addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                            object:nil
                             queue:nil
                        usingBlock:^(NSNotification *n) {
                          (void)n;
                          de_atomic_store_u32(&g_changed, 1, DE_ATOMIC_RELEASE);
                        }];
        }
    }
    return de_atomic_exchange_u32(&g_changed, 0, DE_ATOMIC_ACQ_REL) != 0;
}
