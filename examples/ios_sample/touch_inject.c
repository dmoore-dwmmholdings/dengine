/*
 * touch_inject.c: see touch_inject.h. On iOS it calls SDL's internal touch entry points
 * (SDL_AddTouch, SDL_SendTouch), which the static SDL3 that the engine links exports. They are
 * not in SDL's public headers, so their prototypes are declared here; they match SDL 3's
 * src/events/SDL_touch_c.h. The test only depends on them through this file.
 */
#include "touch_inject.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IOS
#include <SDL3/SDL.h>

/* From SDL3's src/events/SDL_touch_c.h (internal). */
extern int SDL_AddTouch(SDL_TouchID touchID, SDL_TouchDeviceType type, const char *name);
extern void SDL_SendTouch(Uint64 timestamp, SDL_TouchID id, SDL_FingerID fingerid,
                          SDL_Window *window, SDL_EventType type, float x, float y,
                          float pressure);

#define INJECT_TOUCH_ID  ((SDL_TouchID)0x0DE5A391)
#define INJECT_FINGER_ID ((SDL_FingerID)1)

bool ios_sample_touch_inject(bool down, float x, float y) {
    static bool added;
    int n = 0;
    SDL_Window **windows = SDL_GetWindows(&n);
    SDL_Window *window = windows != NULL && n > 0 ? windows[0] : NULL;
    SDL_free(windows);
    if (window == NULL)
        return false;
    if (!added) {
        if (SDL_AddTouch(INJECT_TOUCH_ID, SDL_TOUCH_DEVICE_DIRECT, "ios_sample injected") < 0)
            return false;
        added = true;
    }
    SDL_SendTouch(SDL_GetTicksNS(), INJECT_TOUCH_ID, INJECT_FINGER_ID, window,
                  down ? SDL_EVENT_FINGER_DOWN : SDL_EVENT_FINGER_UP, x, y, down ? 1.0f : 0.0f);
    return true;
}

#else

bool ios_sample_touch_inject(bool down, float x, float y) {
    (void)down;
    (void)x;
    (void)y;
    return false;
}

#endif
