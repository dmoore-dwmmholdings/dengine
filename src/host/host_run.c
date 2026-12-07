/*
 * host_run.c: de_host_run (SPEC §10), the process from start to exit code.
 *
 * Start order (and the reverse at exit):
 *   de_prof_init (first, before any thread or long-lived mutex; DENG-94) → de_thread_set_name
 *   → de_log_init (DENG-150) → de_fs_init (before any virtual path; DENG-247)
 *   → `--dev-dir` mounted as dev:/ (DENG-143) → game.toml with its [cvars] → user:/config.toml →
 * command line → de_cvar_lock_startup → engine → [headless: stop handlers] → game attach → init →
 * register_types → register_systems → main loop → [headless: handlers restored] → shutdown → game
 * detach → engine destroy → de_fs_shutdown → de_log_shutdown → de_prof_shutdown (last, after every
 * thread has stopped). The profiler, the log and the VFS are process-wide: when the caller has
 * started one already (a test, a tool), the host uses it and leaves it running.
 *
 * Headless (DENG-95, headless.c): de_host_desc.headless (`dengine --headless`), any run of a
 * DE_HEADLESS build, or a platform without video. No window, GPU, renderer, audio or UI; the
 * event pump still runs. SIGINT/SIGTERM (POSIX) or a console Ctrl event (Windows) quit after the
 * current frame, and the run exits 0.
 *
 * Cvar precedence, lowest first: cvar defaults, game.toml [cvars], user:/config.toml, `+name
 * value` on the command line. All are startup values, so DE_CVAR_READONLY cvars take them.
 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* fopen: --dump-registry (DENG-875) */
#endif
#include "host/splash.h"
#include "host/host_internal.h"
#include "host/startup_trace.h" /* DENG-1322 */
#include "host/host_crash.h" /* DENG-96 */
#if DE_HAS_EDITOR_SERVICE
#include "host/editor/editor_internal.h" /* DENG-623 */
#endif

#include <dengine/de_debug.h>
#if DE_HAS_RENDER
#include "render/world/render_world.h"
#endif
#include "world/streaming/partition_editor.h" /* DENG-875: --dump-registry */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_CONFIG_TOML "user:/config.toml"

void de__host_log_error(const char *what) {
    de_log_category cat = de_log_register_category("host", DE_LOG_INFO);
    const de_error *err = de_error_last();
    if (err == NULL) {
        DE_ERROR(cat, "%s", what);
        return;
    }
    DE_ERROR(cat, "%s: %s [%s]", what, err->message, de_result_str(err->result));
    for (const de_error *c = err->cause; c != NULL; c = c->cause)
        DE_ERROR(cat, "  caused by: %s [%s]", c->message, de_result_str(c->result));
}

/* `<opt> <value>` or `<opt>=<value>` (opt: "--game-toml", "--dev-dir"); the last one wins. NULL
 * when absent. DE_ERR_INVALID_ARGUMENT for the option without a value. */
static de_result host_arg_value(int argc, char **argv, const char *opt, const char **out) {
    const size_t opt_len = strlen(opt);
    *out = NULL;
    for (int i = 1; i < argc && argv != NULL; ++i) {
        const char *arg = argv[i];
        if (arg == NULL || strncmp(arg, opt, opt_len) != 0)
            continue;
        if (arg[opt_len] == '=') {
            *out = arg + opt_len + 1;
        } else if (arg[opt_len] == '\0') {
            if (i + 1 >= argc || argv[i + 1] == NULL)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "command line: %s needs a value", opt);
            *out = argv[++i];
        }
    }
    if (*out != NULL && (*out)[0] == '\0')
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "command line: %s is empty", opt);
    return DE_OK;
}

/*
 * DENG-143: `--dev-dir <native dir>` mounts that directory as `dev:/` (writable, priority 0), the
 * project directory where the asset manifest and sources live (examples/minimal_game loads
 * dev:/assets.toml). de_fs_init mounts no dev:/ outside Debug and Dev; this explicit option also
 * works in Release (the headless CI jobs run the smoke tests there), but not in Shipping, which
 * loads packs only: there it is ignored with a warning. Sets *mounted when this run mounted it.
 */
static de_result host_mount_dev_dir(de__host *h, bool *mounted) {
    *mounted = false;
    const char *dir = NULL;
    DE_TRY(host_arg_value(h->desc.argc, h->desc.argv, "--dev-dir", &dir));
    if (dir == NULL)
        return DE_OK;
#if defined(DE_SHIPPING)
    DE_WARN(h->log, "--dev-dir %s ignored: Shipping builds have no dev:/", dir);
    return DE_OK;
#else
    de_result r = de_fs_mount("dev", dir, DE_MOUNT_WRITABLE, 0);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "--dev-dir %s: cannot mount it as dev:/", dir);
    *mounted = true;
    DE_INFO(h->log, "dev:/ is %s (--dev-dir)", dir);
    return DE_OK;
#endif
}

/* Project file, user config and command line, then the startup lock. */
static de_result host_load_config(de__host *h) {
    const char *arg_toml = NULL;
    DE_TRY(host_arg_value(h->desc.argc, h->desc.argv, "--game-toml", &arg_toml));
    h->game_toml = arg_toml != NULL            ? arg_toml
                   : h->desc.game_toml != NULL ? h->desc.game_toml
                                               : DE_HOST_DEFAULT_GAME_TOML;
    de_result r = de__game_config_load(h->game_toml, &h->config);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "project file %s", h->game_toml);

    /* A broken user config or command line value must not keep the game from starting: they
     * are logged, and the values that did apply stay. */
    r = de_cvar_load(HOST_CONFIG_TOML);
    if (r == DE_ERR_NOT_FOUND) {
        de_error_clear();
    } else if (r != DE_OK) {
        const de_error *err = de_error_last();
        DE_WARN(h->log, "%s: %s", HOST_CONFIG_TOML, err != NULL ? err->message : "failed");
        de_error_clear();
    }
    if (h->desc.argc > 0 && h->desc.argv != NULL) {
        r = de_cvar_apply_args(h->desc.argc, h->desc.argv);
        if (r != DE_OK) {
            const de_error *err = de_error_last();
            DE_WARN(h->log, "%s", err != NULL ? err->message : "command line: bad cvar value");
            de_error_clear();
        }
    }
    de_cvar_lock_startup();
    return DE_OK;
}

/*
 * DENG-875: `--dump-registry <native file>` writes the reflected type registry (the game's types
 * and components, and the engine's: ECS built-ins, render, streaming, physics) as a registry
 * dump (docs/formats/registry_dump.md) and ends the run before the main loop. `de-cook world
 * --registry <file>` reads it to find entity references by type. The option implies --headless.
 */
static de_result host_dump_registry(de_engine *e, const char *path) {
    (void)de_builtin_components(e->world);
    de_result r = DE_OK;
#if DE_HAS_RENDER
    r = de_render_register_components(e->world);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "--dump-registry: render components");
#endif
    r = de__wp_register_components(e->world, NULL, NULL, NULL);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "--dump-registry: streaming components");
    if (de__engine_attach_physics(e) != DE_OK) /* no physics build: no physics types */
        de_error_clear();

    de_mem_writer mw;
    de_mem_writer_init(&mw, NULL);
    de_writer w = de_writer_from_mem(&mw);
    r = de_type_registry_dump(e->types, &w);
    if (r != DE_OK) {
        de_mem_writer_free(&mw);
        return DE_FAIL_WRAP(r, "--dump-registry: writing the dump");
    }
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        de_mem_writer_free(&mw);
        return DE_FAIL(DE_ERR_IO, "--dump-registry: cannot open '%s' for writing", path);
    }
    const bool ok = fwrite(mw.data, 1, mw.size, f) == mw.size;
    const bool closed = fclose(f) == 0;
    de_mem_writer_free(&mw);
    if (!ok || !closed)
        return DE_FAIL(DE_ERR_IO, "--dump-registry: cannot write '%s'", path);
    return DE_OK;
}

/* Engine through shutdown. Returns DE_OK or the first failure (already wrapped). */
static de_result host_run_game(de__host *h) {
    de__engine_desc ed;
    memset(&ed, 0, sizeof ed);
    ed.config = &h->config;
    ed.headless = h->desc.headless;
    ed.offscreen = h->desc.offscreen;
    de_result r = de__engine_create(&ed, &h->engine);
    if (r != DE_OK)
        return r;
    de__startup_mark("engine_create");

    /* Windowless hosts still need graceful stop handling. Offscreen permits a renderer;
     * headless retains its separate no-GPU policy. */
    if (de__engine_from(h->engine)->headless || h->engine->offscreen) {
        r = de__headless_begin(h);
        if (r != DE_OK) {
            de__engine_destroy(h->engine);
            h->engine = NULL;
            return r;
        }
    }

    /* DENG-93: hot reload (Debug, Dev) makes the game attach from a copy of its library. */
    r = de__hot_reload_init(h);
    if (r == DE_OK)
        r = de__game_attach(h, &h->desc);
    if (r != DE_OK) {
        r = DE_FAIL_WRAP(r, "attaching the game");
        de__headless_end(h);
        de__hot_reload_shutdown(h);
        de__engine_destroy(h->engine);
        h->engine = NULL;
        return r;
    }
    de__startup_mark("game_attach");
    de__host_splash(h);
    de__startup_mark("splash");
    if (de_engine_quit_requested(h->engine)) {
        de__headless_end(h);
        de__engine_destroy(h->engine);
        h->engine = NULL;
        de__game_detach(h);
        de__hot_reload_shutdown(h);
        return DE_OK;
    }
    const de_game_api *api = h->api;
    const char *name = api->name != NULL ? api->name : h->config.name;
    de_engine *e = h->engine;
    (void)de__host_crash_attach(h); /* DENG-96: crash annotations, frame hook; logs a failure */

    /* DENG-835: `[physics] attach = true`: the game finds e->physics in init. Engine-owned
     * systems, so a hot reload keeps them. */
    if (h->config.physics_attach) {
        r = de__engine_attach_physics(e);
        if (r != DE_OK) {
            r = DE_FAIL_WRAP(r, "game.toml [physics] attach");
            de__headless_end(h);
            de__engine_destroy(h->engine);
            h->engine = NULL;
            de__game_detach(h);
            de__hot_reload_shutdown(h);
            return r;
        }
    }

    /* DENG-93: systems the game adds carry its owner tag, so a hot reload can remove them. */
    de__world_set_system_owner(e->world, DE__HOST_GAME_SYSTEM_OWNER);
    de_error_clear(); /* so a failed init without its own error context is told apart */
#if DE_HAS_EDITOR_SERVICE
    de__editor_preinit(h);
#endif
    r = api->init != NULL ? api->init(e) : DE_OK;
    if (r != DE_OK) {
        de__world_set_system_owner(e->world, DE__SYSTEM_OWNER_ENGINE);
        if (de_error_last() == NULL)
            r = DE_FAIL(r, "game '%s': init returned %s", name, de_result_str(r));
        else
            r = DE_FAIL_WRAP(r, "game '%s': init failed", name);
        /* No shutdown: init did not succeed. */
        de__headless_end(h);
        /* Game-defined asset unload/component hooks still need the loaded game code. */
        de__engine_destroy(h->engine);
        h->engine = NULL;
        de__game_detach(h);
        de__hot_reload_shutdown(h); /* DENG-93 */
        return r;
    }
    de__startup_mark("game_init");
    if (api->register_types != NULL)
        api->register_types(e, e->types);
    if (api->register_systems != NULL)
        api->register_systems(e, e->world);
    de__world_set_system_owner(e->world, DE__SYSTEM_OWNER_ENGINE); /* DENG-93 */

    /* DENG-875: --dump-registry writes the registry and skips the main loop. */
    const char *dump_path = NULL;
    r = host_arg_value(h->desc.argc, h->desc.argv, "--dump-registry", &dump_path);
    if (r == DE_OK && dump_path != NULL)
        r = host_dump_registry(e, dump_path);
    if (r != DE_OK || dump_path != NULL) {
        if (r == DE_OK)
            DE_INFO(h->log, "registry dump written to %s", dump_path);
        goto shutdown;
    }

    /* DENG-835: an editor session can author colliders (inspector, nav bake) in any game. A game
     * that attached a physics world of its own keeps it. A failure only costs the session its
     * physics components: logged, and the game runs. */
    if (de_engine_editor_session(e) && de__engine_attach_physics(e) != DE_OK) {
        de__host_log_error("editor session: no physics world");
        de_error_clear();
    }

#if DE_HAS_EDITOR_SERVICE
    /* DENG-623: `--editor-service <endpoint>` (DIDE engine sessions). */
    r = de__editor_start(h);
    if (r == DE_OK)
        r = de__loop_run(h);
    de__editor_stop(h);
#else
    r = de__loop_run(h);
#endif
shutdown:
    /* The previous handlers again: a second signal during shutdown is not swallowed. */
    de__headless_end(h);

#if DE_HAS_RENDER
    /* The final Extract may still be rendering game hooks/state on another thread. */
    if (e->renderer != NULL)
        de__render_world_wait_idle(e->renderer);
#endif
    /* A hot reload swapped the table behind h->api (DENG-93): `api` names the current game. */
    if (api->shutdown != NULL)
        api->shutdown(e);
    /* Keep the game library loaded through asset unloads and ECS component destruction. */
    de__engine_destroy(h->engine); /* sets no error: a loop failure stays de_error_last() */
    h->engine = NULL;
    de__game_detach(h);
    de__hot_reload_shutdown(h); /* DENG-93: after the copy is closed */
    return r;
}

/* DENG-1233: process-wide copy of the command line for de_app_argc / de_app_argv. */
static struct {
    int argc;
    char **argv;
} g_app_args;

void de__app_args_set(int argc, char **argv) {
    const de_allocator *a = de_heap_allocator();
    if (g_app_args.argv != NULL) { /* a second run in one process (tests): replace */
        for (int i = 0; i < g_app_args.argc; ++i)
            if (g_app_args.argv[i] != NULL)
                DE_FREE(a, g_app_args.argv[i], strlen(g_app_args.argv[i]) + 1);
        DE_FREE(a, g_app_args.argv, sizeof(char *) * (size_t)g_app_args.argc);
        g_app_args.argv = NULL;
        g_app_args.argc = 0;
    }
    if (argc <= 0 || argv == NULL)
        return;
    char **copy = (char **)DE_ALLOC(a, sizeof(char *) * (size_t)argc, DE_ALIGNOF(char *),
                                    DE_MEM_GENERAL);
    if (copy == NULL)
        return;
    for (int i = 0; i < argc; ++i) {
        copy[i] = NULL;
        if (argv[i] == NULL)
            continue;
        size_t n = strlen(argv[i]) + 1;
        copy[i] = (char *)DE_ALLOC(a, n, 1, DE_MEM_GENERAL);
        if (copy[i] != NULL)
            memcpy(copy[i], argv[i], n);
    }
    g_app_args.argv = copy;
    g_app_args.argc = argc;
}

int de_app_argc(void) {
    return g_app_args.argc;
}

const char *de_app_argv(int i) {
    if (g_app_args.argv == NULL || i < 0 || i >= g_app_args.argc)
        return NULL;
    return g_app_args.argv[i];
}

int de_host_run(const de_host_desc *desc) {
    de__host h;
    memset(&h, 0, sizeof h);
    if (desc != NULL)
        h.desc = *desc;
    de__startup_mark("host_enter");
    de__app_args_set(h.desc.argc, h.desc.argv);
    /* Custom static hosts receive the same pre-platform mode selection as the generated and
     * development executables. Never defer this until a game's init callback. */
    for (int i = 1; h.desc.argv != NULL && i < h.desc.argc; ++i) {
        if (h.desc.argv[i] != NULL && strcmp(h.desc.argv[i], "--offscreen") == 0)
            h.desc.offscreen = true;
        if (h.desc.argv[i] != NULL && strcmp(h.desc.argv[i], "--headless") == 0)
            h.desc.headless = true;
        /* DENG-875: a registry dump needs no window, GPU or audio. */
        if (h.desc.argv[i] != NULL && strncmp(h.desc.argv[i], "--dump-registry", 15) == 0)
            h.desc.headless = true;
    }
#if defined(DE_HEADLESS)
    h.desc.headless = true; /* a server build has no window, GPU, audio or UI to start */
#endif

    /* Process-wide services: start each one the caller has not. */
    bool own_prof = false;
    /* DENG-1322: DE_NO_PROFILER=1 leaves the profiler off (Tracy start is ~200 ms in Dev builds;
     * Shipping has none), so a startup measurement sees what a shipped game pays. */
    const char *no_prof = getenv("DE_NO_PROFILER");
    if (!de_prof_running() && !(no_prof != NULL && no_prof[0] == '1')) {
        own_prof = de_prof_init() == DE_OK; /* DE_ERR_UNSUPPORTED without a backend: fine */
        de_error_clear();
    }
    de__startup_mark("prof_init");
    de_thread_set_name("main");
    bool own_log = de_log_init(NULL) == DE_OK; /* DE_ERR_BUSY: the caller runs it */
    de_error_clear();
    de__startup_mark("log_init");
    h.log = de_log_register_category("host", DE_LOG_INFO);
    (void)de_log_register_category("game", DE_LOG_INFO);

    int exit_code = 0;
    bool own_fs = false;
    de_fs_desc fsd;
    memset(&fsd, 0, sizeof fsd);
    fsd.game_dir = h.desc.game_dir; /* NULL: the executable's directory */
    de_result r = de_fs_init(&fsd);
    if (r == DE_OK) {
        own_fs = true;
    } else if (r == DE_ERR_ALREADY_EXISTS) {
        de_error_clear();
        r = DE_OK;
    } else {
        r = DE_FAIL_WRAP(r, "file system init");
    }

    de__startup_mark("fs_init");
    de__startup_sample_cache(); /* DENG-1322: before any device fills the pipeline cache */
    bool dev_mounted = false; /* DENG-143: --dev-dir */
    if (r == DE_OK)
        r = host_mount_dev_dir(&h, &dev_mounted);
    if (r == DE_OK)
        r = host_load_config(&h);
    if (r == DE_OK)
        de__startup_mark("config");
    if (r == DE_OK)
        r = host_run_game(&h);
    if (r != DE_OK) {
        de__host_log_error("de_host_run failed");
        exit_code = 1;
    } else {
        DE_INFO(h.log, "%s exited normally (frames: %llu, FixedUpdate steps: %llu)", h.config.name,
                (unsigned long long)h.loop_frames, (unsigned long long)h.loop_fixed_steps);
    }

    if (dev_mounted && !own_fs) {
        const char *dir = NULL;
        (void)host_arg_value(h.desc.argc, h.desc.argv, "--dev-dir", &dir);
        if (dir != NULL)
            (void)de_fs_unmount("dev", dir);
    }
    if (own_fs)
        de_fs_shutdown();
    if (own_log)
        de_log_shutdown();
    else
        de_log_flush();
    if (own_prof)
        de_prof_shutdown();
    return exit_code;
}
