/* native_module.c: a game that calls its own native module (DENG-988, de_native.h). On iOS the
 * Objective-C module ios/device_info.m is linked into the app by de_ios_native(); on desktop it
 * is not, and the game carries on without it. Open the app with nativemod://hello (Safari, or
 * `xcrun simctl openurl booted nativemod://hello`) to see the URL reach the module. */
#include <dengine/dengine.h>
#include <string.h>

#include "device_info.h"

static struct {
    de_log_category log;
    const device_info_api *dev;
    u32 events_seen;
} g;

static void game_update(de_system_ctx *ctx) {
    (void)ctx;
    if (g.dev == NULL)
        return;
    char url[256];
    if (g.dev->take_url(url, sizeof url))
        DE_INFO(g.log, "native_module: opened with %s", url);
    const u32 n = g.dev->events();
    if (n != g.events_seen) {
        g.events_seen = n;
        DE_INFO(g.log, "native_module: %u lifecycle events, battery %.2f", n,
                (double)g.dev->battery());
    }
}

static de_result game_init(de_engine *e) {
    (void)e;
    memset(&g, 0, sizeof g);
    g.log = de_log_register_category("game", DE_LOG_INFO);
    for (u32 i = 0; i < de_native_count(); ++i)
        DE_INFO(g.log, "native_module: module %s", de_native_name(i));

    g.dev = (const device_info_api *)de_native_api(DEVICE_INFO_MODULE);
    if (g.dev == NULL) {
        DE_INFO(g.log, "native_module: no %s module on this platform", DEVICE_INFO_MODULE);
        return DE_OK;
    }
    char model[64];
    g.dev->model(model, sizeof model);
    char version[32];
    const de_result r =
        de_native_call(DEVICE_INFO_MODULE, "system_version", NULL, version, sizeof version);
    DE_INFO(g.log, "native_module: %s, iOS %s", model, r == DE_OK ? version : "?");
    return DE_OK;
}

static void game_register_types(de_engine *e, de_type_registry *types) {
    (void)e;
    (void)types;
}

static void game_register_systems(de_engine *e, de_world *w) {
    de_system_desc sd;
    memset(&sd, 0, sizeof sd);
    sd.name = "native_module.update";
    sd.schedule = DE_SCHEDULE_UPDATE;
    sd.fn = game_update;
    sd.user = e;
    sd.flags = DE_SYSTEM_MAIN_THREAD;
    if (!DE_HANDLE_VALID(de_system_add(w, &sd)))
        DE_ERROR(g.log, "native_module: de_system_add failed");
}

static void game_shutdown(de_engine *e) {
    (void)e;
}

static const de_game_api g_api = {
    .api_version = DE_GAME_API_VERSION,
    .name = "native_module",
    .init = game_init,
    .shutdown = game_shutdown,
    .register_types = game_register_types,
    .register_systems = game_register_systems,
};

DE_GAME_EXPORT const de_game_api *de_game_get_api(void);
DE_GAME_EXPORT const de_game_api *de_game_get_api(void) {
    return &g_api;
}
