/* events_sdl.c: de_platform_pump on SDL3: app/window events out, input events routed to the
 * input layer (SPEC §6, §17; DENG-245). */
#include "platform/sdl/sdl_internal.h"

#include "platform/motion_internal.h"
#include "platform/native_internal.h"
#include "platform/notify_internal.h"

#include <string.h>

/* ---------- Input routing ---------- */

bool de__platform_sdl_is_input_event(Uint32 type) {
    /* Keyboard and text (0x300), mouse (0x400), joystick (0x600), gamepad (0x650), touch and
     * pinch (0x700), clipboard (0x900); sensor (0x1200), pen (0x1300). */
    return (type >= SDL_EVENT_KEY_DOWN && type < SDL_EVENT_DROP_FILE) ||
           (type >= SDL_EVENT_SENSOR_UPDATE && type < SDL_EVENT_CAMERA_DEVICE_ADDED);
}

void de__platform_sdl_route_input(const SDL_Event *ev) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    if (!st)
        return;
    /* No hook only before de__platform_sdl_devices_init() or after its shutdown: discard. */
    if (st->input_hook)
        st->input_hook(ev, st->input_hook_user);
}

void de__platform_sdl_set_input_hook(de__platform_sdl_input_hook fn, void *user) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    if (!st)
        return;
    DE__PLATFORM_SDL_ASSERT_MAIN(st);
    st->input_hook = fn;
    st->input_hook_user = fn ? user : NULL;
}

/* ---------- App events ---------- */

/* Translates one non-input SDL event. Returns false when it is not an app event. */
static bool de__translate(de__platform_sdl_state *st, const SDL_Event *ev, de_app_event *out) {
    memset(out, 0, sizeof *out);
    switch (ev->type) {
    case SDL_EVENT_QUIT:
        out->kind = DE_EV_QUIT;
        return true;

    case SDL_EVENT_DISPLAY_ADDED:
    case SDL_EVENT_DISPLAY_REMOVED:
        de__platform_sdl_displays_refresh(st);
        out->kind = DE_EV_DISPLAY_CHANGED;
        out->a = de__platform_sdl_display_index(st, ev->display.displayID);
        out->b = ev->type == SDL_EVENT_DISPLAY_ADDED ? DE_DISPLAY_ADDED : DE_DISPLAY_REMOVED;
        return true;
    case SDL_EVENT_DISPLAY_ORIENTATION:
    case SDL_EVENT_DISPLAY_MOVED:
    case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
    case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
    case SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED:
    case SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED:
        out->kind = DE_EV_DISPLAY_CHANGED;
        out->a = de__platform_sdl_display_index(st, ev->display.displayID);
        out->b = DE_DISPLAY_MODE;
        return true;

    case SDL_EVENT_DROP_FILE: {
        const char *src = ev->drop.data ? ev->drop.data : "";
#if defined(SDL_PLATFORM_IOS)
        /* DENG-988: on iOS a drop is an opened URL (SDL's openURL and scene URL handlers). A game
         * native module may take it (de_native.h); then the game does not see it. */
        if (de__native_dispatch_open_url(src))
            return false;
#endif
        out->kind = DE_EV_DROP_FILE;
        out->window = de__platform_sdl_window_from_id(st, ev->drop.windowID);
        size_t n = strlen(src) + 1;
        char *copy = (char *)de_arena_push(st->paths, n, 1);
        if (!copy) {
            de_error_clear();
            DE_WARN(DE_LOG_CAT_PLATFORM, "pump: dropped file path of %zu bytes did not fit", n);
            return false;
        }
        memcpy(copy, src, n);
        out->path = copy;
        return true;
    }
    default:
        break;
    }

    if (ev->type < SDL_EVENT_WINDOW_FIRST || ev->type > SDL_EVENT_WINDOW_LAST)
        return false;

    /* Window events: only for engine windows. */
    de__platform_sdl_window *slot = de__platform_sdl_slot_from_id(st, ev->window.windowID);
    if (!slot)
        return false;
    out->window = de__platform_sdl_window_from_id(st, ev->window.windowID);
    switch (ev->type) {
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        out->kind = DE_EV_WINDOW_RESIZED;
        out->a = ev->window.data1 > 0 ? (u32)ev->window.data1 : 0u;
        out->b = ev->window.data2 > 0 ? (u32)ev->window.data2 : 0u;
        return true;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        out->kind = DE_EV_WINDOW_FOCUS;
        out->a = ev->type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        return true;
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_MAXIMIZED: {
        bool minimized = ev->type == SDL_EVENT_WINDOW_MINIMIZED;
        if (minimized == slot->minimized)
            return false; /* RESTORED after MAXIMIZED, or a repeat: no change to report */
        slot->minimized = minimized;
        out->kind = DE_EV_WINDOW_MINIMIZED;
        out->a = minimized;
        return true;
    }
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        out->kind = DE_EV_WINDOW_CLOSE;
        return true;
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        out->kind = DE_EV_DISPLAY_CHANGED;
        out->a = de__platform_sdl_display_index(st, (SDL_DisplayID)ev->window.data1);
        out->b = DE_DISPLAY_WINDOW_MOVED;
        return true;
    case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
        out->kind = DE_EV_DISPLAY_CHANGED;
        out->a = de__platform_sdl_display_index(st, SDL_GetDisplayForWindow(slot->sdl));
        out->b = DE_DISPLAY_HDR;
        return true;
    case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED: /* DENG-888 */
        out->kind = DE_EV_WINDOW_SAFE_AREA;
        return true;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        out->kind = DE_EV_DISPLAY_CHANGED;
        out->a = de__platform_sdl_display_index(st, SDL_GetDisplayForWindow(slot->sdl));
        out->b = DE_DISPLAY_SCALE;
        return true;
    default:
        return false;
    }
}

/* ---------- App lifecycle (DENG-886) ---------- */

/* SDL's six app lifecycle events, which SDL3 gives to event watches only (SDL_SendAppEvent);
 * an SDL_PushEvent() of one also queues it, and the pump skips that copy. */
static bool de__is_lifecycle(Uint32 type) {
    return type >= SDL_EVENT_TERMINATING && type <= SDL_EVENT_DID_ENTER_FOREGROUND;
}

/* The engine event for a lifecycle event. "Will enter background" (the app stops being active:
 * stop rendering and save now) and "did enter foreground" (active again) are the two that
 * matter; the "did enter background" and "will enter foreground" halves add nothing. */
static bool de__translate_lifecycle(Uint32 type, de_app_event *out) {
    memset(out, 0, sizeof *out);
    switch (type) {
    case SDL_EVENT_LOW_MEMORY:
        out->kind = DE_EV_LOW_MEMORY;
        return true;
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
        out->kind = DE_EV_APP_BACKGROUND;
        out->a = 1;
        return true;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        out->kind = DE_EV_APP_BACKGROUND;
        out->a = 0;
        return true;
    case SDL_EVENT_TERMINATING:
        out->kind = DE_EV_APP_TERMINATING;
        return true;
    default:
        return false;
    }
}

bool SDLCALL de__platform_sdl_app_event_watch(void *user, SDL_Event *ev) {
    de__platform_sdl_state *st = (de__platform_sdl_state *)user;
    de_app_event out;
    if (!st || !de__is_lifecycle(ev->type) || !de__translate_lifecycle(ev->type, &out))
        return true;
    /* UIKit calls on the main thread; the callback runs before the OS can suspend the app.
     * An event pushed from another thread goes to the ring, for the next pump. */
    if (st->app_event_fn && st->main_thread == de_thread_current_id() &&
        st->app_event_fn(&out, st->app_event_user))
        return true;
    SDL_LockSpinlock(&st->app_events_lock);
    if (st->app_event_count < (u32)(sizeof st->app_events / sizeof st->app_events[0]))
        st->app_events[st->app_event_count++] = out;
    SDL_UnlockSpinlock(&st->app_events_lock);
    return true;
}

void de_platform_set_app_event_callback(de_app_event_fn fn, void *user) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    if (!st)
        return;
    DE__PLATFORM_SDL_ASSERT_MAIN(st);
    st->app_event_fn = fn;
    st->app_event_user = fn ? user : NULL;
}

/* Moves up to `max` kept lifecycle events to `events` (all are dropped when max is 0). */
/* Moves up to `max` kept lifecycle events to `events`, oldest first. With `drop`, the events
 * are discarded instead (a pump with no buffer). */
static u32 de__take_lifecycle(de__platform_sdl_state *st, de_app_event *events, u32 max,
                              bool drop) {
    SDL_LockSpinlock(&st->app_events_lock);
    const u32 n = st->app_event_count < max ? st->app_event_count : max;
    if (n && !drop)
        memcpy(events, st->app_events, n * sizeof *events);
    const u32 rest = st->app_event_count - n;
    memmove(st->app_events, st->app_events + n, rest * sizeof *events);
    st->app_event_count = rest;
    SDL_UnlockSpinlock(&st->app_events_lock);
    return drop ? 0u : n;
}

u32 de_platform_pump(de_app_event *events, u32 max_events) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    if (!st)
        return 0;
    DE__PLATFORM_SDL_ASSERT_MAIN(st);
    if (!events)
        max_events = 0;

    /* The paths handed out by the previous pump expire now. */
    de_arena_reset(st->paths);

    u32 n = 0;
    SDL_Event ev;
    /* Once `events` is full, stop taking events from SDL, so the rest keep their order for the
     * next call. With max_events == 0 everything is drained and app events are discarded. */
    while ((max_events == 0 || n < max_events) && SDL_PollEvent(&ev)) {
        if (de__platform_sdl_is_input_event(ev.type)) {
            de__platform_sdl_route_input(&ev);
            continue;
        }
        /* A lifecycle event pushed with SDL_PushEvent is also queued: the watch kept it
         * already, so its place in the queue takes the oldest kept one (keeps the order). */
        if (de__is_lifecycle(ev.type)) {
            n += de__take_lifecycle(st, events ? events + n : NULL, 1, max_events == 0);
            continue;
        }
        de_app_event out;
        if (!de__translate(st, &ev, &out))
            continue;
        if (max_events)
            events[n++] = out;
    }
    /* Lifecycle events that UIKit sent only to the watch (SDL_SendAppEvent does not queue
     * them). Any left over when `events` is full wait for the next pump. */
    if (max_events == 0)
        de__take_lifecycle(st, NULL, ~0u, true);
    else
        n += de__take_lifecycle(st, events + n, max_events - n, false);
    /* Orientation changes (DENG-888), after the resize and safe-area events of the rotation. */
    n += de__platform_sdl_orientation_events(st, events ? events + n : NULL,
                                             max_events ? max_events - n : 0, max_events == 0);
    /* Notification taps (DENG-982): UIKit reported them while SDL pumped the run loop above. */
    n += de__notify_take_opened(events ? events + n : NULL, max_events ? max_events - n : 0,
                                max_events == 0, st->paths);
    /* Reduce Motion changes (DENG-1004): an OS notification or a poll since the last pump. With
     * `events` full, the change waits for the next pump. */
    if (max_events == 0)
        de__reduce_motion_take_event(NULL, 0, true);
    else if (n < max_events)
        n += de__reduce_motion_take_event(events + n, max_events - n, false);
    /* File dialogs that finished since the last pump (DENG-246, dialog_sdl.c). */
    de__platform_sdl_dialogs_dispatch();
    return n;
}
