/* native_internal.h: the native module registry's engine side (de_native.h, DENG-988).
 *
 * native_common.c holds the registry and the dispatch. The backend that feeds it is native_uikit.m
 * on iOS and iPadOS (UIApplication notifications) and native_stub.c elsewhere (no events). The
 * event pump (sdl/events_sdl.c) offers opened URLs to the modules on iOS. Main thread only. */
#ifndef DE_PLATFORM_NATIVE_INTERNAL_H
#define DE_PLATFORM_NATIVE_INTERNAL_H

#include <dengine/de_native.h>

/** Records the app state change and calls every module's on_event, in registration order.
 * DE_NATIVE_DID_FINISH_LAUNCHING is sent once: a repeat is ignored. */
void de__native_dispatch_event(de_native_event ev);

/** Offers `url` to every module's on_open_url, in registration order. True when one took it. */
bool de__native_dispatch_open_url(const char *url);

/** Called by every de_native_register(): starts the backend (iOS: the notification observers,
 * when +load has not already). Also keeps the backend's object file linked. */
void de__native_backend_start(void);

/** Tests: empties the registry and forgets the app state (not launched, not active). */
void de__native_reset(void);

#endif /* DE_PLATFORM_NATIVE_INTERNAL_H */
