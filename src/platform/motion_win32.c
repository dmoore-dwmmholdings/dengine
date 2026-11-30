/* motion_win32.c: Reduce Motion on Windows (DENG-1004).
 *
 * Windows has no "reduce motion" flag. The closest is "Show animations in Windows" (Settings >
 * Accessibility > Visual effects), SPI_GETCLIENTAREAANIMATION: animations off means reduce
 * motion, so the value is inverted. A change arrives as WM_SETTINGCHANGE, which is sent straight
 * to window procedures and does not pass through SDL's message hook, so the pump polls instead:
 * at most once a second, and the call only reads a cached system value.
 */
#include "platform/motion_internal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifndef SPI_GETCLIENTAREAANIMATION
#define SPI_GETCLIENTAREAANIMATION 0x1042
#endif

#define DE__REDUCE_POLL_MS 1000u

static ULONGLONG g_next_poll;

bool de__reduce_motion_os_query(void) {
    BOOL animations = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0))
        return false; /* older Windows: no such setting, animations on */
    return animations == FALSE;
}

bool de__reduce_motion_os_changed(void) {
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_poll)
        return false;
    g_next_poll = now + DE__REDUCE_POLL_MS;
    return true;
}
