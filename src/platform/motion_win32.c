/* motion_win32.c: Reduce Motion on Windows (DENG-1004, DENG-1120).
 *
 * Windows has no "reduce motion" flag. The closest is "Show animations in Windows" (Settings >
 * Accessibility > Visual effects), SPI_GETCLIENTAREAANIMATION: animations off means reduce
 * motion, so the value is inverted. A change arrives as WM_SETTINGCHANGE (wParam
 * SPI_SETCLIENTAREAANIMATION), which Windows sends straight to window procedures and which does
 * not pass through SDL's message hook. So the backend owns a hidden message-only window
 * (HWND_MESSAGE) that receives the broadcast. Its window proc hands the message to
 * de__reduce_motion_win32_message() (motion_common.c, tested headless), which marks the setting
 * dirty; the next pump re-reads it and emits DE_EV_REDUCE_MOTION. There is no polling.
 *
 * A window on the main thread is dispatched by whatever pumps that thread's queue (SDL does it in
 * SDL_PumpEvents); de__reduce_motion_os_changed() also drains this window's messages itself, so
 * it does not depend on the order of the two.
 */
#include "platform/motion_internal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifndef SPI_GETCLIENTAREAANIMATION
#define SPI_GETCLIENTAREAANIMATION 0x1042
#endif

static HWND g_hwnd;
static bool g_hwnd_failed;

static LRESULT CALLBACK de__reduce_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (de__reduce_motion_win32_message((u32)msg, (uintptr_t)wp, (intptr_t)lp))
        return 0;
    return DefWindowProcW(h, msg, wp, lp);
}

static void de__reduce_listen(void) {
    if (g_hwnd || g_hwnd_failed)
        return;
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = de__reduce_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"DEngineReduceMotion";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        g_hwnd_failed = true;
        return;
    }
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                             wc.hInstance, NULL);
    if (!g_hwnd)
        g_hwnd_failed = true; /* the setting then stays at its start-up value */
}

bool de__reduce_motion_os_query(void) {
    BOOL animations = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0))
        return false; /* older Windows: no such setting, animations on */
    return animations == FALSE;
}

bool de__reduce_motion_os_changed(void) {
    /* The proc marks the shared dirty flag, which de__reduce_motion_take_event() reads after this
     * call; the return value only needs to report what this call itself learned. */
    de__reduce_listen();
    if (!g_hwnd)
        return false;
    MSG m;
    while (PeekMessageW(&m, g_hwnd, 0, 0, PM_REMOVE))
        DispatchMessageW(&m);
    return false;
}
