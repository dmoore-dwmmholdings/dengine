/* device_info.h: the function table of the example's native module (DENG-988), shared by the
 * Objective-C module (ios/device_info.m) and the game (native_module.c). */
#ifndef NATIVE_MODULE_DEVICE_INFO_H
#define NATIVE_MODULE_DEVICE_INFO_H
#include <dengine/de_native.h>

#define DEVICE_INFO_MODULE "device_info"

typedef struct device_info_api {
    /** The device model ("iPhone", "iPad"), written to `out` (NUL-terminated, cut to `cap`). */
    void (*model)(char *out, size_t cap);
    /** The battery level, 0..1, or -1 when unknown (the simulator). */
    float (*battery)(void);
    /** Takes the last nativemod:// URL the app was opened with, or returns false. */
    bool (*take_url)(char *out, size_t cap);
    /** How many lifecycle events the module has seen. */
    u32 (*events)(void);
} device_info_api;

#endif
