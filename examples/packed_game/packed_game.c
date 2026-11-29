/*
 * packed_game.c: a game that ships its own cooked assets in game.dpak (DENG-789, DENG-889,
 * DENG-893). The packaging example: built with de_add_game(ASSETS assets.toml IOS_BUNDLE ...)
 * (CMakeLists.txt), so it is a game library or executable on desktop and a .app on iOS.
 *
 * It registers the `shader` type, loads its manifest from game:/, requests its shader and takes
 * the Metal (Apple) or SPIR-V code, then logs once:
 *   packed_game: shader ready (<metallib|spirv> vs <n> ps <n>)
 * and its window size, then keeps running until the host stops it (`--frames N`, or the window
 * closes; game.toml caps the loop at 60 Hz, as nothing draws). Where the shader comes from:
 * Debug and Dev desktop builds cook shaders/tint.slang in-process; Release, Shipping and every
 * iOS build read game.dpak, which the host mounts from game:/ (it logs
 * "mounted 1 pack from game:/"). On iOS game:/ is the app bundle.
 */
#include <dengine/de_asset.h>
#include <dengine/de_game.h>
#include <dengine/de_platform.h>
#include <dengine/de_shader.h>
#include <stdio.h>
#include <string.h>

#define PACKED_GAME_SHADER     "shaders/packed_game_tint"
#define PACKED_GAME_TIMEOUT_NS (90ull * 1000000000ull)

static de_log_category g_log;
static de_load_handle g_load;
static u64 g_start;
static bool g_done;

static void report(de_engine *e, de_load_state st) {
    g_done = true;
    if (st != DE_LOAD_READY) {
        de_load_info info;
        (void)de_asset_status(e->assets, g_load, &info);
        DE_ERROR(g_log, "packed_game: FAILED: shader not loaded (state %d): %s", (int)st,
                 st == DE_LOAD_PENDING || st == DE_LOAD_LOADING ? "timed out"
                                                                : info.first_error_msg);
        return;
    }
#if defined(__APPLE__)
    const de_gpu_backend backend = DE_GPU_METAL;
    const char *name = "metallib";
#else
    const de_gpu_backend backend = DE_GPU_VULKAN;
    const char *name = "spirv";
#endif
    de_shader sh = de_asset_shader(e->assets, de_asset_id_from(PACKED_GAME_SHADER));
    de_gpu_shader_blob vs, ps;
    if (de_shader_get_code(e->assets, sh, backend, 0, "vs_main", &vs, NULL) != DE_OK ||
        vs.size == 0 ||
        de_shader_get_code(e->assets, sh, backend, 0, "ps_main", &ps, NULL) != DE_OK ||
        ps.size == 0) {
        const de_error *err = de_error_last();
        DE_ERROR(g_log, "packed_game: FAILED: no %s code: %s", name,
                 err != NULL ? err->message : "?");
        return;
    }
    DE_INFO(g_log, "packed_game: shader ready (%s vs %llu ps %llu)", name,
            (unsigned long long)vs.size, (unsigned long long)ps.size);
    if (DE_HANDLE_VALID(e->window)) {
        /* tools/ios/sim_smoke.sh takes its screenshot once a "window ... pixels" line appears. */
        u32 w = 0, h = 0;
        de_window_size_pixels(e->window, &w, &h);
        DE_INFO(g_log, "packed_game: window %ux%u pixels", w, h);
    }
}

static void game_update(de_system_ctx *ctx) {
    de_engine *e = (de_engine *)ctx->user;
    if (g_done)
        return;
    de_load_state st = de_asset_status(e->assets, g_load, NULL);
    bool final = st != DE_LOAD_PENDING && st != DE_LOAD_LOADING;
    if (final || de_time_now_ns() - g_start >= PACKED_GAME_TIMEOUT_NS)
        report(e, st);
}

static de_result game_init(de_engine *e) {
    g_log = de_log_register_category("game", DE_LOG_INFO);
    /* The renderer does not register the type (de_shader.h): a game that loads shaders does. */
    DE_TRY(de_shader_register_type(e->assets, NULL));
    DE_TRY(de_asset_manifest_load(e->assets, "game:/assets.toml"));
    g_load = de_asset_load(e->assets, de_asset_id_from(PACKED_GAME_SHADER), 0);
    if (!DE_HANDLE_VALID(g_load))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "packed_game: de_asset_load failed");
    g_start = de_time_now_ns();
    return DE_OK;
}

static void game_register_types(de_engine *e, de_type_registry *types) {
    (void)e;
    (void)types;
}

static void game_register_systems(de_engine *e, de_world *w) {
    de_system_desc sd;
    memset(&sd, 0, sizeof sd);
    sd.name = "packed_game.update";
    sd.schedule = DE_SCHEDULE_UPDATE;
    sd.fn = game_update;
    sd.user = e;
    sd.flags = DE_SYSTEM_MAIN_THREAD;
    if (!DE_HANDLE_VALID(de_system_add(w, &sd)))
        DE_ERROR(g_log, "packed_game: de_system_add failed");
}

static void game_shutdown(de_engine *e) {
    if (DE_HANDLE_VALID(g_load))
        de_asset_release(e->assets, g_load);
}

static const de_game_api g_api = {
    .api_version = DE_GAME_API_VERSION,
    .name = "packed_game",
    .init = game_init,
    .shutdown = game_shutdown,
    .register_types = game_register_types,
    .register_systems = game_register_systems,
};

DE_GAME_EXPORT const de_game_api *de_game_get_api(void);
DE_GAME_EXPORT const de_game_api *de_game_get_api(void) {
    return &g_api;
}
