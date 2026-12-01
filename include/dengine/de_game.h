/* de_game.h — engine host, game module API, hot reload, main loop configuration. SPEC.md §10.
 *
 * A game exports one function:
 *   DE_GAME_EXPORT const de_game_api *de_game_get_api(void);
 * Dev builds load it from a DLL and hot-reload it. Shipping builds link it statically. */
#ifndef DE_GAME_H
#define DE_GAME_H
#include "de_base.h"
#include "de_memory.h"
#include "de_platform.h"
#include "de_task.h"
#include "de_reflect.h"
#include "de_ecs.h"
#include "de_asset.h"
DE_EXTERN_C_BEGIN

/* Forward declarations of optional modules (NULL when compiled out or disabled). */
typedef struct de_gpu_device de_gpu_device;
typedef struct de_renderer de_renderer;
typedef struct de_physics_world de_physics_world;
typedef struct de_physics2d_world de_physics2d_world;
typedef struct de_audio de_audio;
typedef struct de_input de_input;
typedef struct de_ui de_ui;
typedef struct de_text_system de_text_system;
typedef struct de_anim_system de_anim_system;
typedef struct de_nav de_nav;
typedef struct de_net_session de_net_session;
typedef struct de_steam de_steam;

/** Everything the game can reach; stable across hot reloads. The host creates the core,
 * window, input, assets and text. Games may create GPU, renderer and UI instances using the
 * public APIs and assign these fields: each non-NULL field transfers final shutdown ownership
 * to the host. The host finishes rendering, then destroys UI, input/text, assets/world, renderer,
 * GPU and window in dependency order. It does not create these optional instances for games.
 * A game that destroys an assigned instance itself must first respect its dependency/lifetime
 * requirements and set the field to NULL immediately afterward; otherwise shutdown destroys
 * it again. Stop rendering before destroying assets; the GPU and renderer allocator must
 * outlive both renderer and assets, even when the renderer itself is destroyed first.
 * Assign owned instances as soon as create succeeds, including during a failing init: the
 * host unwinds assigned fields even when init fails (shutdown is not called in that case).
 * Ownership of other optional module fields is unchanged. */
typedef struct de_engine {
    const de_allocator *allocator;
    de_task_system *tasks;
    de_type_registry *types;
    de_world *world;
    de_asset_system *assets;
    de_window window;
    de_gpu_device *gpu;    /* NULL on headless server */
    de_renderer *renderer; /* NULL on headless server */
    de_input *input;
    de_audio *audio;
    de_physics_world *physics;
    de_physics2d_world *physics2d;
    de_anim_system *anim;
    de_text_system *text;
    de_ui *ui;
    de_nav *nav;
    de_net_session *net; /* created by the game when needed */
    de_steam *steam;
    void *game_state; /* game-owned; survives hot reload */
    /** Host-selected windowless GPU mode. Read only; see de_host_desc.offscreen. */
    bool offscreen;
} de_engine;

/* ---------- Timing ---------- */
typedef enum de_timing_mode {
    DE_TIMING_FIXED,   /* fixed-step FixedUpdate + interpolated rendering */
    DE_TIMING_VARIABLE /* FixedUpdate once per frame with the frame delta */
} de_timing_mode;

/** Default de_timing.fixed_hz (game.toml `[timing] fixed_hz`). */
#define DE_TIMING_DEFAULT_FIXED_HZ 60u
/** Default de_timing.max_catchup_steps (game.toml `[timing] max_catchup_steps`). */
#define DE_TIMING_DEFAULT_MAX_CATCHUP_STEPS 4u
/** Default de_timing.time_scale (game.toml `[timing] time_scale`). */
#define DE_TIMING_DEFAULT_TIME_SCALE 1.0f
/** Default de_timing.frame_cap_hz (game.toml `[timing] frame_cap_hz`): uncapped / vsync. */
#define DE_TIMING_DEFAULT_FRAME_CAP_HZ 0u

/** Main loop timing. The defaults (DE_TIMING_DEFAULT_*, mode DE_TIMING_FIXED) are what an empty
 * game.toml gives. */
typedef struct de_timing {
    de_timing_mode mode;
    u32 fixed_hz;          /* default 60 */
    u32 max_catchup_steps; /* default 4 */
    f32 time_scale;        /* 1.0 */
    u32 frame_cap_hz;      /* 0 = uncapped / vsync */
} de_timing;

/**
 * Changes the main loop timing at runtime; the loop uses it from its next frame. `*t` is copied.
 * A `fixed_hz` of 0 means DE_TIMING_DEFAULT_FIXED_HZ, a `max_catchup_steps` of 0 means
 * DE_TIMING_DEFAULT_MAX_CATCHUP_STEPS; a negative or NaN `time_scale` means 1.0. A `time_scale`
 * of 0 pauses the simulation (no FixedUpdate; the interpolation alpha stays). A mode change
 * empties the fixed-step accumulator; a `fixed_hz` change keeps the time accumulated so far.
 * NULL `e` or `t` is ignored. Call it from the main thread (or a DE_SYSTEM_MAIN_THREAD system).
 */
DE_API void de_engine_set_timing(de_engine *e, const de_timing *t);
/** The timing the loop uses: game.toml's `[timing]`, or the last de_engine_set_timing().
 * Zeroed for a NULL `e`. */
DE_API de_timing de_engine_get_timing(const de_engine *e);
/** Asks the main loop to stop after the current frame; the host then calls `shutdown`.
 * Thread-safe (any thread, any system). NULL is ignored. */
DE_API void de_engine_request_quit(de_engine *e);
/** True once de_engine_request_quit() was called. Thread-safe. False for a NULL `e`. */
DE_API bool de_engine_quit_requested(const de_engine *e);
/** True when the engine runs as a DIDE engine session (a Dev build started with the editor
 * service: `--editor-service` and DE_EDITOR_TOKEN). The game window is then hidden (the IDE
 * shows the game in its views; DE_EDITOR_SHOW_WINDOW=1 keeps the window), and the editor opens
 * scenes itself, so a game may leave its level to it (DENG-647). False in other builds. */
DE_API bool de_engine_editor_session(const de_engine *e);

/* ---------- Game API ---------- */
/** Version of the de_game_api layout. The host refuses a game whose `api_version` differs
 * (DE_ERR_VERSION_MISMATCH), on first load and on hot reload; rebuild the game against these
 * headers. 2 (DENG-1127): `on_app_event` appended. */
#define DE_GAME_API_VERSION 2

typedef struct de_game_api {
    u32 api_version; /* DE_GAME_API_VERSION */
    const char *name;
    de_result (*init)(de_engine *e); /* first load only */
    void (*shutdown)(de_engine *e);
    void (*register_types)(de_engine *e, de_type_registry *types); /* every load */
    void (*register_systems)(de_engine *e, de_world *w);           /* every load */
    void (*on_unload)(de_engine *e); /* before a hot reload swaps code */
    void (*on_reload)(de_engine *e); /* after a hot reload */
    /** Optional (NULL: the game gets no app events from the host). Called once for every app
     * event (de_app_event, de_platform.h) the host receives from de_platform_pump() or from the
     * platform's app event callback, after the host's own handling of it (quit request, lifecycle
     * hooks, input, audio). Includes DE_EV_REDUCE_MOTION, DE_EV_WINDOW_FOCUS,
     * DE_EV_APP_BACKGROUND and the rest. Main thread, outside any schedule run, only while the
     * main loop runs (after `init`, before `shutdown`). `ev` and `ev->path` are valid only for
     * the call. Systems added here carry the game's owner tag, as in `register_systems`.
     * DE_EV_APP_BACKGROUND / TERMINATING / LOW_MEMORY can arrive from inside the OS callback on
     * iOS: return quickly. (DENG-1127, game API version 2) */
    void (*on_app_event)(de_engine *e, const de_app_event *ev);
} de_game_api;

#if defined(_WIN32)
#define DE_GAME_EXPORT __declspec(dllexport)
#else
#define DE_GAME_EXPORT __attribute__((visibility("default")))
#endif

/* ---------- Host configuration (game.toml, overridable from the command line) ---------- */

/** The project file de_host_run() reads when neither de_host_desc.game_toml nor the command line
 * (`--game-toml <vpath>`) names one. */
#define DE_HOST_DEFAULT_GAME_TOML "game:/game.toml"

/**
 * Read-only access to the command line given to de_host_run (de_host_desc.argc / argv), for game
 * code that has its own options. The host keeps a copy, so the strings outlive the caller's
 * argv. Before de_host_run, or without a command line, de_app_argc is 0 and de_app_argv is
 * NULL. `i` is 0 for the program name; out of range gives NULL. Thread-safe once the host runs.
 */
DE_API int de_app_argc(void);
DE_API const char *de_app_argv(int i);

typedef struct de_host_desc {
    const char *game_toml; /* virtual path; NULL = DE_HOST_DEFAULT_GAME_TOML */
    /** Dev: native path of the game library (`game.dll`, `libgame.so`, `libgame.dylib`), which
     * must export de_game_get_api(). Wins over `static_api`. When both are NULL, game.toml's
     * `[game] library` is loaded (relative to `game:/`; without an extension the platform name
     * is used: "game" → "libgame.dylib"). */
    const char *game_library;
    /** Shipping: de_game_get_api() of the statically linked game (de_add_game() generates the
     * main() that passes it). */
    const de_game_api *static_api;
    bool headless; /* dedicated server: no window, GPU, audio, UI */
    int argc;
    char **argv;
    /** Native directory for `game:/` (de_fs_desc.game_dir), which holds game.toml and the game's
     * data; NULL = the directory of the executable. `dengine --game <lib>` sets it to the game
     * library's directory. Ignored when the caller has called de_fs_init already. */
    const char *game_dir;
    /** Windowless GPU tools/tests. Starts the platform with events only, before game init;
     * no video driver, displays, windows or cursor capture can be created through the platform
     * API. Unlike headless, game-owned GPU/renderer instances and Extract remain available.
     * Create the renderer with window zero and views with explicit pixel-sized render targets;
     * game.toml's window dimensions/mode do not create a surface. Normal event pumping and
     * frame_cap_hz pacing remain; these timings do not measure display presentation.
     * Mutually exclusive with headless; unsupported in a DE_HEADLESS build. A caller-owned
     * platform must already be events-only, otherwise startup fails without changing it.
     * The game must not start another video subsystem or use native UI outside the engine. */
    bool offscreen;
    /** Omit the default startup splash. --no-splash/--splash override this;
     * headless, offscreen and editor sessions always omit it. --frames runs omit
     * it unless --splash is explicit. --splash-still uses a static 650ms mark. */
    bool skip_splash;
} de_host_desc;

/**
 * Runs the whole engine: create modules, load game, loop, shut down. A NULL `desc` is a zeroed
 * one (which has no game, so it fails).
 *
 * Order: de_prof_init, de_log_init and de_fs_init (each only when the caller has not started it
 * already; the host stops only what it started), then the project file (`--game-toml <vpath>`
 * on the command line, else `desc->game_toml`, else DE_HOST_DEFAULT_GAME_TOML; a missing file
 * gives the defaults) with its `[cvars]`, then `user:/config.toml` (de_cvar_load), the `+name
 * value` pairs of the command line (de_cvar_apply_args) and de_cvar_lock_startup. Then it
 * creates the engine, attaches the game (`api_version` must be DE_GAME_API_VERSION), and calls
 * `init`, `register_types`, `register_systems`, runs the main loop, calls `shutdown`, and
 * destroys everything in reverse order. `shutdown` is called only when `init` succeeded.
 *
 * `--offscreen` selects desc.offscreen before platform startup, including for custom static
 * hosts. `--headless` selects desc.headless; requesting both is an error.
 * Main thread only (the platform layer and the task system's worker 0 live there).
 * @return the process exit code: 0 on success, 1 on any failure (the error and its cause chain
 *         are logged in category "host").
 */
DE_API int de_host_run(const de_host_desc *desc);

DE_EXTERN_C_END
#endif
