/* de_native.h — game-owned native modules (DENG-988). Part of the platform module (layer
 * foundation).
 *
 * A game can add its own Objective-C, Swift or C code to its iOS app (StoreKit, Game Center, an
 * SDK, a UIKit view) and call it from game code. Two parts:
 *
 *   - Build: de_ios_native(<game> SOURCES ... FRAMEWORKS ... INFO_PLIST_FRAGMENTS ...) in the
 *     game's CMakeLists.txt adds the sources, frameworks and Info.plist keys to the iOS app
 *     (cmake/DeIos.cmake). It does nothing on other platforms.
 *   - Run time: this registry. The native code registers a module under a name. Game code looks
 *     the module up by name and calls it, through the module's own function table (`api`) or
 *     through the generic string call (de_native_call()). The engine forwards the app lifecycle
 *     and opened URLs (custom URL schemes, links) to every registered module.
 *
 * A native module, in Objective-C (compiled with ARC by de_ios_native()):
 *
 *     #include <dengine/de_native.h>
 *     typedef struct battery_api { float (*level)(void); } battery_api;
 *     static float level(void) { return UIDevice.currentDevice.batteryLevel; }
 *     static const battery_api k_api = {level};
 *     static void on_event(de_native_event ev, void *user) {
 *         if (ev == DE_NATIVE_DID_FINISH_LAUNCHING)
 *             UIDevice.currentDevice.batteryMonitoringEnabled = YES;
 *     }
 *     DE_NATIVE_MODULE(battery_register) {
 *         de_native_register(&(de_native_module_desc){
 *             .name = "battery", .api = &k_api, .on_event = on_event});
 *     }
 *
 * Game code, the same on every platform:
 *
 *     const battery_api *b = (const battery_api *)de_native_api("battery");
 *     float level = b ? b->level() : -1.0f;   // NULL: not linked (desktop, or another build)
 *
 * Swift cannot use the C macro: export a registration function with @_cdecl and call it from
 * game code (or from a C file with DE_NATIVE_MODULE). docs/ios/native-modules.md has the full
 * guide, with Swift.
 *
 * Lifecycle: on iOS and iPadOS the engine observes the UIApplication notifications and calls
 * every module's `on_event`, in registration order, on the main thread, at the moment UIKit
 * posts them (before the game's next frame). A module registered after the app finished
 * launching (from game code, for example) gets DE_NATIVE_DID_FINISH_LAUNCHING at once, then
 * DE_NATIVE_DID_BECOME_ACTIVE if the app is active. Other platforms send no events.
 *
 * URLs: when the app is opened with a URL (a URL scheme in CFBundleURLTypes, a universal link at
 * launch, a document), the engine offers it to every module's `on_open_url`, in registration
 * order, from inside de_platform_pump(). The first that returns true takes it: the pump then does
 * not report it as DE_EV_DROP_FILE. When no module takes it, the game gets DE_EV_DROP_FILE as
 * before. The string is the URL ("myapp://reward?id=3"), or the local path for a file URL, and is
 * only valid during the call. iOS and iPadOS only.
 *
 * Threads: main thread only. A DE_NATIVE_MODULE body runs before main(), which is single
 * threaded. Callbacks may register and unregister modules (a dispatch works on a copy of the
 * list, so a module added during a dispatch gets the next one).
 *
 * The registry is process-wide (registration happens before the engine starts, so there is no
 * engine object to hold it) and has fixed storage: at most DE_NATIVE_MAX_MODULES modules, no
 * allocation. It works on every platform, headless included, so game code and tests can use it
 * everywhere.
 */
#ifndef DE_NATIVE_H
#define DE_NATIVE_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

/** Most modules registered at once. */
#define DE_NATIVE_MAX_MODULES 32u
/** Longest module name, in bytes without the NUL. */
#define DE_NATIVE_NAME_MAX 63u

/** App lifecycle events, from the UIApplication notifications of the same names. */
typedef enum de_native_event {
    DE_NATIVE_DID_FINISH_LAUNCHING, /**< application:didFinishLaunchingWithOptions: returned */
    DE_NATIVE_DID_BECOME_ACTIVE,    /**< the app is active (in front, getting touches) */
    DE_NATIVE_WILL_RESIGN_ACTIVE,   /**< the app stops being active (a call, the app switcher) */
    DE_NATIVE_DID_ENTER_BACKGROUND, /**< the app is in the background; it may be suspended */
    DE_NATIVE_WILL_ENTER_FOREGROUND, /**< the app comes back from the background */
    DE_NATIVE_WILL_TERMINATE,       /**< the OS ends the app (not sent when it is suspended) */
    DE_NATIVE_LOW_MEMORY,           /**< a memory warning: free what can be rebuilt */
    DE_NATIVE_EVENT_COUNT
} de_native_event;

/**
 * A module's registration. Only `name` is required; `(de_native_module_desc){0}` with a name is
 * a module that game code can find but that has no API and gets no callbacks.
 */
typedef struct de_native_module_desc {
    /** The lookup name: 1..DE_NATIVE_NAME_MAX bytes of a-z, A-Z, 0-9, '_', '-' and '.'
     * ("storekit", "com.studio.ads"). Copied. Unique: a second module with the name fails. */
    const char *name;
    /** The module's own function table (a struct of function pointers that the module and the
     * game share in a header), returned by de_native_api(). Not copied: keep it alive (static
     * const) while the module is registered. May be NULL. */
    const void *api;
    /** Passed to the callbacks below. */
    void *user;
    /** App lifecycle events (see the file comment). May be NULL. */
    void (*on_event)(de_native_event ev, void *user);
    /** An opened URL. Return true to take it. May be NULL. */
    bool (*on_open_url)(const char *url, void *user);
    /**
     * The generic call, for code that cannot share a C header with the module (bindings, tools,
     * console commands): `method` and `args` are UTF-8 strings (the format of `args`, JSON or
     * anything else, is the module's choice; never NULL, may be empty). Write a NUL-terminated
     * reply of at most `out_cap` bytes to `out` (`out` is NULL when `out_cap` is 0). Return DE_OK,
     * or an error (DE_ERR_NOT_FOUND for an unknown method). May be NULL: de_native_call() then
     * gives DE_ERR_UNSUPPORTED.
     */
    de_result (*call)(const char *method, const char *args, char *out, size_t out_cap,
                      void *user);
} de_native_module_desc;

/**
 * Registers a native module. Main thread (or before main()).
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL desc, or a bad name); DE_ERR_ALREADY_EXISTS (the
 *         name is taken); DE_ERR_BUSY (DE_NATIVE_MAX_MODULES modules already).
 */
DE_API de_result de_native_register(const de_native_module_desc *desc);

/**
 * Removes a module. Its callbacks are not called after this returns.
 * @return DE_OK, DE_ERR_INVALID_ARGUMENT (NULL name) or DE_ERR_NOT_FOUND.
 */
DE_API de_result de_native_unregister(const char *name);

/** True when a module named `name` is registered. */
DE_API bool de_native_has(const char *name);

/** The `api` of the module named `name`, or NULL (not registered, or it has no API). */
DE_API const void *de_native_api(const char *name);

/**
 * Calls `method` on the module named `module` with the generic call (see `call` above). `args`
 * NULL is passed as "". With `out_cap` > 0, `out` is set to "" before the call, so it is a valid
 * string whatever the module does.
 * @return the module's result; DE_ERR_INVALID_ARGUMENT (NULL module or method, or `out` NULL with
 *         `out_cap` > 0); DE_ERR_NOT_FOUND (no such module); DE_ERR_UNSUPPORTED (it has no call).
 */
DE_API de_result de_native_call(const char *module, const char *method, const char *args,
                                char *out, size_t out_cap);

/** How many modules are registered. */
DE_API u32 de_native_count(void);

/** The name of the `index`-th module, in registration order, or NULL past the end. Valid until
 * that module is unregistered. */
DE_API const char *de_native_name(u32 index);

/** The event's name ("did_finish_launching"), or "?" for a value out of range. */
DE_API const char *de_native_event_name(de_native_event ev);

/**
 * Defines a function `fn` that runs before main(), for the registration of a C or Objective-C
 * module: `DE_NATIVE_MODULE(my_register) { de_native_register(&desc); }`. Put it in a source file
 * of the executable (de_ios_native() SOURCES do that): a constructor in a static library is not
 * linked unless something else in its object file is used. Objective-C code may use +load
 * instead.
 */
#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
#if defined(_WIN64)
#define DE__NATIVE_SYM_PREFIX ""
#else
#define DE__NATIVE_SYM_PREFIX "_"
#endif
#define DE__NATIVE_MODULE_(fn)                                                                     \
    static void fn(void);                                                                          \
    __declspec(allocate(".CRT$XCU")) void (*fn##_de_native_ptr)(void) = fn;                        \
    __pragma(comment(linker, "/include:" DE__NATIVE_SYM_PREFIX #fn "_de_native_ptr"))              \
    static void fn(void)
#else
#define DE__NATIVE_MODULE_(fn)                                                                     \
    static void fn(void) __attribute__((constructor));                                             \
    static void fn(void)
#endif
#define DE_NATIVE_MODULE(fn) DE__NATIVE_MODULE_(fn)

DE_EXTERN_C_END
#endif /* DE_NATIVE_H */
