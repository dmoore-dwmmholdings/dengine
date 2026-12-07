/*
 * engine.c: de_engine create/destroy (SPEC §10.1, §4.2) and the de_engine calls of de_game.h.
 *
 * The engine owns every module it creates and creates each one with its allocator (§4.2: no
 * hidden globals). The process-wide services (profiler, log, VFS, cvar registry) are not
 * created here: de_host_run starts them before the engine and stops them after it.
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS /* getenv: editor sessions (DENG-647) */
#endif
#include "host/engine_internal.h"
#include "host/host_crash.h" /* DENG-96 */
#include "host/startup_trace.h" /* DENG-1322 */
#include "host/host_packs.h" /* DENG-213 */
#include "host/window_log.h" /* DENG-1000 */

#include <dengine/de_debug.h>
#include <dengine/de_anim.h>
#include "anim/anim_host.h"
#include <dengine/de_gameplay.h> /* DENG-80: de_tilemap_attach */
#include <dengine/de_text.h>
#include <dengine/de_input.h> /* DENG-84 */
#include <dengine/de_math.h>
#if DE_HAS_RENDER
#include <dengine/de_render.h>
#include "render/world/render_world.h"
#endif
#if DE_HAS_GPU
#include <dengine/de_gpu.h>
#endif
#if DE_HAS_UI
#include <dengine/de_ui.h>
#endif
#if DE_HAS_PHYSICS
#include <dengine/de_physics.h> /* DENG-835 */
#endif

#include <stdlib.h> /* getenv: editor sessions (DENG-647) */
#include <string.h>

/* Release owned modules in dependency order, including game-created GPU/renderer/UI.
 * NULL members are skipped, so this also unwinds partial engine or game initialisation. */
static void engine_teardown(de__engine *e) {
#if DE_HAS_RENDER
    /* Finish the last pipelined frame before releasing its UI/text/assets. Destroying the
     * render-world bridge stops its thread; the renderer/uploader itself must outlive assets. */
    if (e->pub.renderer != NULL)
        de__render_world_destroy(e->pub.renderer);
#endif
#if DE_HAS_UI
    if (e->pub.ui != NULL) {
        de_ui_destroy(e->pub.ui);
        e->pub.ui = NULL;
    }
#endif
    /* DENG-84: input, created after the world: detached from the world (its two systems and its
     * resource) before the world goes away. */
    if (e->pub.input != NULL) {
        de_input_detach(e->pub.input);
        de_input_destroy(e->pub.input);
        e->pub.input = NULL;
    }
    if (e->pub.anim) {
        de_anim_destroy(e->pub.anim);
        e->pub.anim = NULL;
    }
    if (e->pub.text) {
        de_text_destroy(e->pub.text);
        e->pub.text = NULL;
    }
#if DE_HAS_ASSETS
    /* DENG-143: before the world, which it detaches from (system, resource), and before the I/O
     * threads its loads use. */
    if (e->pub.assets != NULL) {
        de_asset_system_destroy(e->pub.assets);
        e->pub.assets = NULL;
    }
#endif
    /* Game component destructors may still release their own GPU resources. */
    if (e->pub.world != NULL) {
        de_world_destroy(e->pub.world);
        e->pub.world = NULL;
    }
#if DE_HAS_PHYSICS
    /* DENG-835: after the world, whose systems and resource point to it; before the task system
     * its step may use. */
    if (e->owned_physics != NULL) {
        if (e->pub.physics == e->owned_physics)
            e->pub.physics = NULL;
        de_physics_destroy(e->owned_physics);
        e->owned_physics = NULL;
    }
#endif
#if DE_HAS_RENDER
    if (e->pub.renderer != NULL) {
        de_renderer_destroy(e->pub.renderer);
        e->pub.renderer = NULL;
    }
#endif
#if DE_HAS_GPU
    if (e->pub.gpu != NULL) {
        de_gpu_device_destroy(e->pub.gpu);
        e->pub.gpu = NULL;
    }
#endif
    if (DE_HANDLE_VALID(e->pub.window)) {
        de_window_destroy(e->pub.window);
        e->pub.window = (de_window){0};
    }
#if DE_HAS_ASSETS
    if (e->owns_io) {
        de_io_shutdown();
        e->owns_io = false;
    }
#endif
    if (e->pub.types != NULL) {
        de_type_registry_destroy(e->pub.types);
        e->pub.types = NULL;
    }
    if (e->pub.tasks != NULL) {
        de_task_system_destroy(e->pub.tasks); /* joins the workers */
        e->pub.tasks = NULL;
    }
    if (e->owns_platform) {
        de_platform_shutdown();
        e->owns_platform = false;
    }
    /* Log categories and cvars are process-wide and live on. */
    const de_allocator *a = e->pub.allocator;
    DE_FREE(a, e, sizeof *e);
}

/* Wraps the failed step's error, unwinds, and returns the step's result. */
static de_result engine_fail(de__engine *e, de_result r, const char *step) {
    r = DE_FAIL_WRAP(r, "engine create: %s", step);
    engine_teardown(e);
    return r;
}

de_result de__engine_create(const de__engine_desc *d, de_engine **out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__engine_create: out is NULL");
    *out = NULL;
    de__engine_desc desc;
    if (d != NULL)
        desc = *d;
    else
        memset(&desc, 0, sizeof desc);
    if (desc.offscreen && desc.headless)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "engine create: offscreen and headless conflict");
#if defined(DE_HEADLESS)
    if (desc.offscreen)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "engine create: offscreen GPU needs a non-headless build");
#endif

    /* 1. Allocator. */
    const de_allocator *a = desc.allocator != NULL ? desc.allocator : de_heap_allocator();
    de__engine *e = DE_NEW(a, de__engine, DE_MEM_GENERAL);
    if (e == NULL)
        return DE_FAIL_WRAP(DE_ERR_OUT_OF_MEMORY, "engine create: the engine (%zu bytes)",
                            sizeof(de__engine));
    memset(e, 0, sizeof *e);
    e->pub.allocator = a;
    if (desc.config != NULL)
        e->config = *desc.config;
    else
        de__game_config_defaults(&e->config);
    e->timing = e->config.timing;
    de_atomic_init_u32(&e->quit, 0);
    e->headless = desc.headless;
    e->pub.offscreen = desc.offscreen;

    /* 2. Log categories. Process-wide: registering an existing name returns it. */
    e->log_host = de_log_register_category("host", DE_LOG_INFO);
    e->log_game = de_log_register_category("game", DE_LOG_INFO);

    /* 3. Cvars: one process-wide registry, created on first use (Decision: Cvars are one
     * process-wide registry with lock-free getters). game.toml's [cvars], user:/config.toml and
     * the command line were applied by de_host_run before the engine; nothing to create. */

    /* 4. Platform. */
    de_platform_desc pd;
    memset(&pd, 0, sizeof pd);
    pd.app_name = e->config.name;
    pd.flags = desc.headless || desc.offscreen ? (u32)DE_PLATFORM_HEADLESS : 0u;
    pd.allocator = a;
    de_result r = de_platform_init(&pd);
    if (r == DE_OK) {
        e->owns_platform = true;
    } else if (r == DE_ERR_BUSY) {
        /* A video platform may already have activated the application. It cannot become a
         * windowless host retroactively, nor may this host shut down the caller's platform. */
        if (desc.offscreen && !de_platform_headless())
            return engine_fail(e, DE_ERR_BUSY, "offscreen requires an events-only platform");
        /* The caller (a tool, an editor, a test) runs the platform already: use it, and leave
         * its shutdown to the caller. */
        de_error_clear();
        DE_LOG(DE_LOG_DEBUG, e->log_host, "platform already initialised; the engine uses it");
    } else {
        return engine_fail(e, r, "platform init");
    }
    if (de_platform_headless() && !desc.offscreen)
        e->headless = true;
    de__startup_mark("platform_init");
    /* 4b. Crash reports and the `quit` command (DENG-96, host_crash.c); never fails. */
    de__host_crash_engine_init(e);

    /* 5. Task system. The calling thread becomes frame worker 0 and runs tasks (deterministic
     * FixedUpdate systems among them), so it takes the deterministic FP mode first, like every
     * worker does (SPEC §5.7 rule 4; de_task_system_create checks it). */
    de_fp_env_init_thread();
    de_task_system_desc td;
    memset(&td, 0, sizeof td);
    td.worker_count = e->config.task_workers;
    td.allocator = a;
    r = de_task_system_create(&td, &e->pub.tasks);
    if (r != DE_OK)
        return engine_fail(e, r, "task system");

    /* 6. Type registry. */
    r = de_type_registry_create(a, &e->pub.types);
    if (r != DE_OK)
        return engine_fail(e, r, "type registry");

    /* 7. ECS world, on the task system. */
    de_world_desc wd;
    memset(&wd, 0, sizeof wd);
    wd.allocator = a;
    wd.types = e->pub.types;
    wd.tasks = e->pub.tasks;
    r = de_world_create(&wd, &e->pub.world);
    if (r != DE_OK)
        return engine_fail(e, r, "ECS world");

    /* 7b. The ECS built-ins (DeTransform, DeGlobalTransform, DeChildOf, DeChildren and the
     * de.transform_propagate PostUpdate system; DENG-351) register on first use. Their component
     * ids are part of the determinism contract, so the engine registers them at one fixed point:
     * right after the world, before the game registers anything and before any schedule runs
     * (Decision: ECS built-in components are registered on first use). */
    de_error_clear();
    de_builtin_component_ids builtins = de_builtin_components(e->pub.world);
    if (!DE_HANDLE_VALID(builtins.transform)) {
        const de_error *err = de_error_last();
        return engine_fail(e, err != NULL ? err->result : DE_ERR_INTERNAL,
                           "ECS built-in components");
    }

#if DE_HAS_ASSETS
    /* 7c. Assets (DENG-143). The process I/O threads first: the asset pipeline uses them, and
     * starts and stops its own only when nobody runs them, which would stop them under any other
     * user. A caller that runs them already keeps them. */
    de_io_desc iod;
    memset(&iod, 0, sizeof iod);
    iod.thread_count = e->config.asset_io_threads;
    r = de_io_init(&iod);
    if (r == DE_OK) {
        e->owns_io = true;
    } else if (r == DE_ERR_ALREADY_EXISTS) {
        de_error_clear();
    } else {
        return engine_fail(e, r, "I/O threads");
    }
    de_asset_system_desc ad;
    memset(&ad, 0, sizeof ad);
    ad.allocator = a;
    ad.tasks = e->pub.tasks;
#if defined(DE_SHIPPING)
    ad.mode = DE_ASSET_MODE_PACKED; /* cooked data from packs only (S08) */
#else
    ad.mode = DE_ASSET_MODE_SOURCE;
#endif
    ad.io_threads = e->config.asset_io_threads;
    ad.hot_reload = e->config.asset_hot_reload;
    ad.locale = e->config.asset_locale[0] != '\0' ? e->config.asset_locale : NULL;
    ad.types = e->pub.types; /* DENG-215: the scene and prefab importer reads components here */
    r = de_asset_system_create(&ad, &e->pub.assets);
    if (r != DE_OK)
        return engine_fail(e, r, "asset system");
    /* DENG-213: a packed game reads only packs. Every .dpak file of game:/ is mounted at
     * priority 0 in file-name order (later names override earlier ones); see host_packs.h. A
     * missing game:/ (an engine made without de_fs_init) counts as no pack.
     * DENG-789: Release has no cooker either, so it mounts game:/'s packs too (the ones
     * de_add_game(ASSETS) cooks); a mounted pack overrides the manifests' sources. Release
     * without a pack is not an error: a game may load nothing but raw files. */
    bool mount_packs = ad.mode == DE_ASSET_MODE_PACKED;
#if !DE_HAS_COOKER
    mount_packs = true;
#endif
    if (mount_packs) {
        u32 packs = 0;
        r = de__host_mount_packs(e->pub.assets, DE__HOST_PACK_DIR, a, &packs);
        if (r == DE_ERR_NOT_FOUND && packs == 0)
            de_error_clear();
        else if (r != DE_OK)
            return engine_fail(e, r, "packs");
        if (packs == 0) {
            if (ad.mode == DE_ASSET_MODE_PACKED)
                DE_LOG(DE_LOG_WARN, e->log_host,
                       "no .dpak pack in %s: a packed build loads assets from packs only",
                       DE__HOST_PACK_DIR);
        } else
            DE_LOG(DE_LOG_INFO, e->log_host, "mounted %u pack%s from %s", (unsigned)packs,
                   packs == 1 ? "" : "s", DE__HOST_PACK_DIR);
    }
    /* The first update with the world attaches the system to it (the de_asset_event type, the
     * DeAssetSystemRef resource, the de.asset_events system in First). Here, at a fixed point
     * before the game, so register_systems can name the event type and the resource, and so the
     * engine owns the system (a hot reload removes only the game's systems). Nothing is loaded
     * yet, so the update does nothing else. */
    de_error_clear();
    de_asset_system_update(e->pub.assets, e->pub.world);
    if (!DE_HANDLE_VALID(de_asset_event_type(e->pub.assets)))
        return engine_fail(e, DE_ERR_OUT_OF_MEMORY, "asset events");
#endif

    de__startup_mark("assets_init");
    /* 7d. Input (DENG-84). After the world, which it joins as the de_input_resource resource
     * with the input.actions (PreUpdate) and input.fixed_tick (FixedUpdate) systems, at a fixed
     * point before the game registers its systems. The input follows the focus window (desc
     * window 0), so it needs no window here; headless runs get an input state that sees no
     * events. The loop feeds it (loop.c). */
    de_input_desc indesc;
    memset(&indesc, 0, sizeof indesc);
    indesc.allocator = a;
    r = de_input_create(&indesc, &e->pub.input);
    if (r != DE_OK)
        return engine_fail(e, r, "input");
    r = de_input_attach(e->pub.input, e->pub.world);
    if (r != DE_OK)
        return engine_fail(e, r, "input attach");

    /* DENG-257: text also supports headless localization/layout. The loader's allocator
     * outlives text and remains valid until the asset system has unloaded fonts. */
    r = de_text_create(a, e->pub.assets, &e->pub.text);
    if (r != DE_OK)
        return engine_fail(e, r, "text");

    de__startup_mark("text_init");

    /* DENG-201: visual clip playback also runs without a renderer on headless hosts. */
    r = de_anim_create(a, e->pub.assets, &e->pub.anim);
    if (r != DE_OK)
        return engine_fail(e, r, "animation");
    de_anim_set_task_system(e->pub.anim, e->pub.tasks);
    de__anim_bind_renderer(e->pub.anim, e->pub.renderer);
    de_anim_attach(e->pub.anim, e->pub.world);

    /* DENG-80: tilemaps (the `tilemap` asset type, DeTilemap, `tilemap.update`). Side view, the
     * renderer's default 2D plane; a top-down game detaches and attaches again with its desc. */
    r = de_tilemap_attach(e->pub.world, e->pub.assets, NULL);
    if (r != DE_OK)
        return engine_fail(e, r, "tilemap");

    /* 8. Select the surface before window creation: game init can create its renderer on
     * this same window. D3D12 and explicit "none" need no API-specific surface. */
    if (!e->headless && !desc.offscreen) {
        de_window_desc wnd;
        memset(&wnd, 0, sizeof wnd);
        wnd.title = e->config.window_title[0] != '\0' ? e->config.window_title : e->config.name;
        wnd.width = e->config.window_width;
        wnd.height = e->config.window_height;
        wnd.mode = e->config.window_mode;
        wnd.display_index = -1;
        wnd.resizable = true;
        wnd.high_dpi = e->config.window_high_dpi;
        /* DENG-647: an editor session shows the game in the IDE, not in a window of its own. */
        if (de_engine_editor_session(&e->pub)) {
            const char *show = getenv("DE_EDITOR_SHOW_WINDOW");
            wnd.hidden = show == NULL || show[0] != '1';
        }
        wnd.surface = e->config.window_surface;
        if (e->config.window_surface_auto) {
            wnd.surface = DE_WINDOW_SURFACE_NONE;
#if DE_HAS_RENDER
            de_gpu_backend backend = de_gpu_platform_default_backend();
            if (backend == DE_GPU_METAL)
                wnd.surface = DE_WINDOW_SURFACE_METAL;
            else if (backend == DE_GPU_VULKAN)
                wnd.surface = DE_WINDOW_SURFACE_VULKAN;
#endif
        }
        wnd.orientations = e->config.window_orientations; /* DENG-888 */
        r = de_window_create(&wnd, &e->pub.window);
        if (r != DE_OK)
            return engine_fail(e, r, "window");
        /* DENG-888: system UI from game.toml (no effect on desktop). */
        if (e->config.window_home_indicator != DE_HOME_INDICATOR_DEFAULT)
            (void)de_window_set_home_indicator(e->pub.window, e->config.window_home_indicator);
        if (e->config.window_status_bar &&
            de_window_set_status_bar(e->pub.window, true) != DE_OK) {
            const de_error *err = de_error_last();
            DE_LOG(DE_LOG_WARN, e->log_host, "window: could not show the status bar: %s",
                   err ? err->message : "unknown error");
            de_error_clear();
        }
        /* DENG-1000: once at startup; the loop logs each resize and safe-area change. */
        de__window_log_metrics(e->log_host, e->pub.window, "startup");
    }

    de__startup_mark("window");
    DE_LOG(DE_LOG_DEBUG, e->log_host, "engine created: %u frame workers%s",
           de_task_worker_count(e->pub.tasks), e->headless ? ", headless" : "");
    *out = &e->pub;
    return DE_OK;
}

void de__engine_destroy(de_engine *e) {
    if (e == NULL)
        return;
    engine_teardown(de__engine_from(e));
}

de_result de__engine_attach_physics(de_engine *pub) {
    if (pub == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__engine_attach_physics: NULL engine");
#if DE_HAS_PHYSICS
    if (pub->physics != NULL || pub->world == NULL)
        return DE_OK;
    const de_type_id t = de_type_find(pub->types, "DePhysicsWorld");
    if (DE_HANDLE_VALID(t) && DE_HANDLE_VALID(de_resource_find(pub->world, t)))
        return DE_OK; /* the game attached a physics world of its own */
    de__engine *e = de__engine_from(pub);
    de_physics_desc pd;
    memset(&pd, 0, sizeof pd);
    pd.allocator = pub->allocator;
    pd.tasks = pub->tasks;
    de_physics_world *p = NULL;
    de_result r = de_physics_create(&pd, &p);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "host physics world");
    r = de_physics_attach(p, pub->world, pub->types);
    if (r != DE_OK) {
        /* A partly attached world may have left its resource behind: keep the world alive with
         * the ECS world (destroyed after it), but do not hand it to the game. */
        e->owned_physics = p;
        return DE_FAIL_WRAP(r, "attaching the host physics world");
    }
    e->owned_physics = p;
    pub->physics = p;
    DE_LOG(DE_LOG_INFO, e->log_host, "physics: the host attached a 3D physics world");
    return DE_OK;
#else
    return DE_OK;
#endif
}

/* ---- de_game.h -------------------------------------------------------------------------- */

void de_engine_set_timing(de_engine *e, const de_timing *t) {
    if (e == NULL || t == NULL)
        return;
    de_timing v = *t;
    if (v.fixed_hz == 0)
        v.fixed_hz = DE_TIMING_DEFAULT_FIXED_HZ;
    if (v.max_catchup_steps == 0) /* DENG-91: zero fields keep their defaults */
        v.max_catchup_steps = DE_TIMING_DEFAULT_MAX_CATCHUP_STEPS;
    if (!(v.time_scale >= 0.0f)) /* negative or NaN */
        v.time_scale = DE_TIMING_DEFAULT_TIME_SCALE;
    de__engine_from(e)->timing = v;
}

de_timing de_engine_get_timing(const de_engine *e) {
    if (e == NULL) {
        de_timing zero;
        memset(&zero, 0, sizeof zero);
        return zero;
    }
    return de__engine_from_const(e)->timing;
}

void de_engine_request_quit(de_engine *e) {
    if (e == NULL)
        return;
    de_atomic_store_u32(&de__engine_from(e)->quit, 1u, DE_ATOMIC_RELEASE);
}

bool de_engine_editor_session(const de_engine *e) {
    (void)e;
#if DE_HAS_EDITOR_SERVICE
    const char *token = getenv("DE_EDITOR_TOKEN");
    return token != NULL && token[0] != '\0';
#else
    return false;
#endif
}

bool de_engine_quit_requested(const de_engine *e) {
    if (e == NULL)
        return false;
    return de_atomic_load_u32(&de__engine_from_const(e)->quit, DE_ATOMIC_ACQUIRE) != 0;
}
