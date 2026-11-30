# Game native modules on iOS

DENG-988, engine gap G9 of the Cratewave port plan. A game can add its own Objective-C, Swift or C
code to its iOS app and call that code from game code. Examples: StoreKit, Game Center, an ads or
analytics SDK, a UIKit view. Building for iOS is in [`building.md`](../building.md), "iOS and
iPadOS". Signing is in [`signing.md`](signing.md).

There are two parts:

| Part | Where | What it does |
|---|---|---|
| Build hook | `de_ios_native()` in `cmake/DeIos.cmake` | Adds sources, frameworks, libraries, Info.plist keys and URL schemes to the app. Does nothing on other platforms. |
| Run-time registry | `include/dengine/de_native.h` | The native code registers a module by name. Game code finds the module by name and calls it. The engine forwards the app lifecycle and opened URLs to every module. |

The example is `examples/native_module`: an Objective-C module (`ios/device_info.m`) that the
game (`native_module.c`) calls on iOS and does without on desktop.

## The build hook

In the game's `CMakeLists.txt`, after `de_add_game()`:

```cmake
de_add_game(NAME mygame SOURCES game.c GAME_TOML game.toml)
de_ios_native(mygame
              SOURCES ios/store.m ios/Analytics.swift
              FRAMEWORKS StoreKit
              WEAK_FRAMEWORKS AppTrackingTransparency
              LIBRARIES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libsdk.a"
              INCLUDE_DIRS third_party/sdk/include
              INFO_PLIST_FRAGMENTS ios/Info-extra.plist
              URL_SCHEMES mygame
              SWIFT_BRIDGING_HEADER ios/Bridging.h)
```

| Argument | Meaning |
|---|---|
| `SOURCES` | C, Objective-C (`.m`, `.mm`) and Swift (`.swift`) files, added to the app's executable. `.m` and `.mm` are built with ARC. `NO_ARC` turns ARC off. |
| `FRAMEWORKS` | Frameworks to link, by name (`StoreKit`, `GameKit`). |
| `WEAK_FRAMEWORKS` | Frameworks linked weakly. Use these for frameworks that older iOS versions do not have, and check at run time that the class exists. |
| `LIBRARIES` | Other link items: static libraries, CMake targets, `-l` flags. |
| `INCLUDE_DIRS`, `DEFINITIONS` | Include directories and compile definitions of the executable. |
| `INFO_PLIST_FRAGMENTS` | Plist files merged into the app's Info.plist. See below. |
| `URL_SCHEMES` | Custom URL schemes. `mygame` makes iOS open the app for `mygame://...`. |
| `SWIFT_BRIDGING_HEADER` | An Objective-C header imported by the Swift sources (`-import-objc-header`). |

Notes:

- The target is the app's executable: the `NAME` of `de_add_game()`, or an `add_executable()`
  target given to `de_ios_bundle()`.
- You can call `de_ios_native()` before or after `de_add_game()`, and more than once. The lists
  add up.
- On other platforms the call does nothing. You do not need an `if(IOS)` around it.
- Swift needs `enable_language(Swift)` in the game's top-level `CMakeLists.txt`. Without it,
  configure stops with a message.
- Code that is not in `de_ios_native()` SOURCES (a static library, for example) must keep its
  registration linked. A constructor in an object file that nothing else uses is dropped by the
  linker.

### Info.plist fragments

`tools/ios/merge_plist.py` merges each fragment into the configured Info.plist template, in order.
This happens before the asset catalog keys and the Xcode `DT*` keys are added. The rules, per key
(and inside dictionaries):

- A key that the template does not have is added.
- An array in both: the fragment's items are appended, except items that are already there.
- A dictionary in both: merged with these same rules.
- Any other value: the fragment's value replaces the template's value.

Use fragments for usage descriptions (`NSCameraUsageDescription`,
`NSUserTrackingUsageDescription`), `LSApplicationQueriesSchemes`, `SKAdNetworkItems`, an SDK's app
ID, and `ITSAppUsesNonExemptEncryption`. Fragments and URL schemes need Python 3.9 or later on the
build machine (macOS has it with the Xcode command line tools).

`URL_SCHEMES` adds one `CFBundleURLTypes` entry, named after the bundle ID. To add more entries,
or entries with roles, write `CFBundleURLTypes` in a fragment instead.

The `ios_native_modules` check (`ctest -L check`) builds a simulator app with fragments, a scheme
and frameworks, and checks the result.

## The registry

A module in Objective-C. Put the shared function table in a header that the game includes too:

```objc
// ios/store.m
#import <StoreKit/StoreKit.h>
#include <dengine/de_native.h>
#include "../store_api.h"            // typedef struct store_api { bool (*can_pay)(void); } store_api;

static bool can_pay(void) { return SKPaymentQueue.canMakePayments; }
static const store_api k_api = {can_pay};

static void on_event(de_native_event ev, void *user) {
    if (ev == DE_NATIVE_DID_FINISH_LAUNCHING) { /* start the SDK */ }
}

static bool on_open_url(const char *url, void *user) {
    return strncmp(url, "mygame://store", 14) == 0; // true: taken, the game does not see it
}

DE_NATIVE_MODULE(store_register) {
    de_native_register(&(de_native_module_desc){
        .name = "store", .api = &k_api, .on_event = on_event, .on_open_url = on_open_url});
}
```

Game code. It is the same on every platform:

```c
#include <dengine/dengine.h>
#include "store_api.h"

const store_api *store = (const store_api *)de_native_api("store");
if (store != NULL && store->can_pay()) { /* show the shop */ }
```

`de_native_api()` gives NULL when the module is not linked: on desktop, in headless runs, in
tests. Always handle NULL.

### The generic call

Code that cannot share a C header with the module (script bindings, the console, tools) can use
the generic call instead:

```c
char reply[128];
de_result r = de_native_call("store", "price", "{\"id\":\"coins_100\"}", reply, sizeof reply);
```

The module's `call` callback gets the method and the arguments as UTF-8 strings, and writes a
NUL-terminated reply. The module chooses the format (JSON, `key=value`, anything). It returns
`DE_ERR_NOT_FOUND` for a method that it does not know. `de_native_call()` gives `DE_ERR_NOT_FOUND`
when there is no such module, and `DE_ERR_UNSUPPORTED` when the module has no `call`.

### Swift

Swift cannot use the `DE_NATIVE_MODULE` macro. Export a registration function with `@_cdecl` and
call it from a C file of the executable:

```swift
// ios/Analytics.swift (bridging header: ios/Bridging.h, which includes <dengine/de_native.h>)
@_cdecl("analytics_register")
public func analyticsRegister() {
    var desc = de_native_module_desc()
    desc.on_event = { ev, _ in Analytics.shared.handle(ev) }
    "analytics".withCString { name in
        desc.name = name
        _ = de_native_register(&desc) // the name is copied
    }
}
```

```c
// ios/analytics_boot.c, in the same de_ios_native() SOURCES
#include <dengine/de_native.h>
void analytics_register(void);
DE_NATIVE_MODULE(analytics_boot) { analytics_register(); }
```

Keep `api` tables alive for as long as the module is registered: `static` storage in C or
Objective-C, a global `UnsafeMutablePointer` in Swift.

## Lifecycle events

On iOS and iPadOS the engine observes the `UIApplication` notifications and calls every module's
`on_event`. Modules are called in registration order, on the main thread, when UIKit posts the
notification.

| Event | Notification |
|---|---|
| `DE_NATIVE_DID_FINISH_LAUNCHING` | `UIApplicationDidFinishLaunchingNotification` |
| `DE_NATIVE_DID_BECOME_ACTIVE` | `UIApplicationDidBecomeActiveNotification` |
| `DE_NATIVE_WILL_RESIGN_ACTIVE` | `UIApplicationWillResignActiveNotification` |
| `DE_NATIVE_DID_ENTER_BACKGROUND` | `UIApplicationDidEnterBackgroundNotification` |
| `DE_NATIVE_WILL_ENTER_FOREGROUND` | `UIApplicationWillEnterForegroundNotification` |
| `DE_NATIVE_WILL_TERMINATE` | `UIApplicationWillTerminateNotification` |
| `DE_NATIVE_LOW_MEMORY` | `UIApplicationDidReceiveMemoryWarningNotification` |

A module that registers after launch (from game code, for example) gets
`DE_NATIVE_DID_FINISH_LAUNCHING` at once, and then `DE_NATIVE_DID_BECOME_ACTIVE` if the app is
active. Other platforms send no events.

The game itself still gets the lifecycle through its usual engine events. `on_event` is for the
native code (an SDK that must start at launch, or pause in the background).

## Opened URLs

When the app is opened with a URL, the engine offers the URL to every module's `on_open_url`, in
registration order. The URL can come from a scheme in `CFBundleURLTypes`, a universal link at
launch, or a document. This happens inside `de_platform_pump()`, on the main thread.

- The first module that returns true takes the URL. The game does not get it.
- When no module takes it, the game gets `DE_EV_DROP_FILE` with the URL, as before.
- The string is the URL (`mygame://reward?id=3`), or the local path for a `file://` URL. It is
  valid only during the call. Copy it to keep it.

## Limits

- Main thread only. A `DE_NATIVE_MODULE` body runs before `main()`.
- At most `DE_NATIVE_MAX_MODULES` (32) modules. Names are 1 to 63 bytes of `a-z A-Z 0-9 _ - .`,
  and unique.
- Callbacks may register and unregister modules. A module added during a dispatch gets the next
  dispatch.
- A universal link that arrives while the app is running (`continueUserActivity`) does not reach
  the modules yet: SDL does not forward it.
- Push notifications, background fetch and other `UIApplicationDelegate` methods without a
  notification are not forwarded. A module can observe the notifications it needs itself, or
  use the framework's own delegate (for example `UNUserNotificationCenter.delegate`).
- Android has no hook yet.
