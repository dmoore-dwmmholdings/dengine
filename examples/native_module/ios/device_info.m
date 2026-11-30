// device_info.m: the example's native module (DENG-988). Built into the iOS app by
// de_ios_native() in ../CMakeLists.txt, with ARC. Registers "device_info" before main().
#import <UIKit/UIKit.h>
#include <string.h>

#include "../device_info.h"

static char s_url[256];
static bool s_has_url;
static u32 s_events;

static void copy_out(NSString *s, char *out, size_t cap) {
    if (cap == 0)
        return;
    const char *u = s.UTF8String ? s.UTF8String : "";
    size_t n = strlen(u);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, u, n);
    out[n] = '\0';
}

static void model(char *out, size_t cap) {
    copy_out(UIDevice.currentDevice.model, out, cap);
}

static float battery(void) {
    return UIDevice.currentDevice.batteryLevel; // -1 when monitoring is off or unknown
}

static bool take_url(char *out, size_t cap) {
    if (!s_has_url)
        return false;
    copy_out(@(s_url), out, cap);
    s_has_url = false;
    return true;
}

static u32 events(void) {
    return s_events;
}

static const device_info_api k_api = {model, battery, take_url, events};

static void on_event(de_native_event ev, void *user) {
    (void)user;
    ++s_events;
    if (ev == DE_NATIVE_DID_FINISH_LAUNCHING)
        UIDevice.currentDevice.batteryMonitoringEnabled = YES;
    NSLog(@"device_info: %s", de_native_event_name(ev));
}

static bool on_open_url(const char *url, void *user) {
    (void)user;
    if (strncmp(url, "nativemod:", 10) != 0)
        return false; // not ours: the next module, or DE_EV_DROP_FILE for the game
    strncpy(s_url, url, sizeof s_url - 1);
    s_url[sizeof s_url - 1] = '\0';
    s_has_url = true;
    return true;
}

// The generic call: the same data for code that does not include device_info.h.
static de_result call(const char *method, const char *args, char *out, size_t cap, void *user) {
    (void)args;
    (void)user;
    if (strcmp(method, "model") == 0) {
        model(out, cap);
        return DE_OK;
    }
    if (strcmp(method, "system_version") == 0) {
        copy_out(UIDevice.currentDevice.systemVersion, out, cap);
        return DE_OK;
    }
    return DE_ERR_NOT_FOUND;
}

DE_NATIVE_MODULE(device_info_register) {
    de_native_register(&(de_native_module_desc){.name = DEVICE_INFO_MODULE,
                                                .api = &k_api,
                                                .on_event = on_event,
                                                .on_open_url = on_open_url,
                                                .call = call});
}
