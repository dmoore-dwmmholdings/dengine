/*
 * bench_table_pacing.c (DENG-1321): the card-table workloads of bench_table_frame (deck-browse,
 * table-deal, close-up-tilt) on screen, through the normal host loop (de_host_run), so that
 * DE_PACING_REPORT gives the DENG-1321 verdict (present interval, main-thread CPU frame time) of
 * each workload. The scene, the settings and the scripts are table_scene.h's, the same as the
 * offscreen report (simple preset, forward path, render scale 1, no upscaler, MSAA 4x, 52 cards,
 * 24 chips, key light, HUD stand-in). The host creates the window, the swapchain (VSYNC) and the
 * pacer; no frame cap is set, so the display clock sets the rate. The scene is handed to the
 * renderer from an Extract system (render world `filling`), in place of the ECS Extract.
 *
 * Opt-in (it opens a window): BENCH_PACING_WORKLOAD=deck-browse|table-deal|close-up-tilt, and
 * DE_PACING_REPORT=<absolute file> for the verdict line. BENCH_PACING_S is the run time (default
 * 12 s; the report drops the first 120 frames). The window is brought to the front (macOS,
 * osascript): a window behind another app has dropped drawables and no presented times.
 * One workload per process:
 *     for w in deck-browse table-deal close-up-tilt; do
 *       BENCH_PACING_WORKLOAD=$w DE_PACING_REPORT=/abs/pacing.txt bench_table_pacing; done
 */
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "table_scene.h"

#include <dengine/de_game.h>

#ifndef TABLE_PACING_DIR
#error "TABLE_PACING_DIR: the directory of game.toml"
#endif

static struct {
    tfx f;
    u32 workload;
    f64 run_s;
    u64 t0_ns;
    u32 frames;
    bool up;
} g_tp;

static void tp_env_hook(de_renderer *r, const de__render_world_frame *fr, void *user) {
    (void)fr;
    (void)user;
    /* After the kick's prepare, which resets the environment from the render world (none here). */
    if (g_tp.f.ibl.valid)
        de__lighting_set_environment(de__views_lighting(r), &g_tp.f.ibl);
}

static de_result tp_init(de_engine *e) {
#if defined(__APPLE__)
    setenv("MTL_DEBUG_LAYER", "0", 1); /* a perf run: no validation layer */
    const de_gpu_backend backend = DE_GPU_METAL;
#else
    const de_gpu_backend backend = DE_GPU_VULKAN;
#endif
    /* r.render_path=forward from the start, as game.toml [cvars] sets it for Playfoil. */
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path", (char *)"forward"};
    (void)de_cvar_apply_args(3, cv_args);
    DE_TRY(de_gpu_device_create(&(de_gpu_device_desc){.backend = backend}, &e->gpu));
    DE_TRY(de_renderer_create(&(de_renderer_desc){.device = e->gpu,
                                                  .window = e->window,
                                                  .assets = e->assets,
                                                  .types = e->types,
                                                  .msaa_samples = 4u},
                              &e->renderer));
    de_renderer_attach(e->renderer, e->world);
    /* The scene replaces the ECS Extract: its systems would take a frame buffer of their own
     * (de__rw_begin) that the handed-over scene frame then never returns. */
    for (u32 i = 0; i < 3u; ++i)
        de_system_set_enabled(e->world, e->renderer->render_world->systems[i], false);
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    de_renderer_set_settings(e->renderer, &st);

    tfx *f = &g_tp.f;
    tfx_setup(f);
    f->dev = e->gpu;
    f->r = e->renderer;
    f->ecs = e->world;
    g_tfb.width = 1280u;
    g_tfb.height = 800u;
    g_tfb.cards = 52u;
    g_tfb.chips = 24u;
    g_tfb.msaa = 4u;
    g_tfb.scale = 1.0f;
    tf_gpu_scene_bind(f);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tfr_home_read(f);
    tfr_show(f, g_tfr_cards[g_tp.workload], g_tp.workload != TFR_CLOSE);
    tfr_script(f, g_tp.workload, 0.0);
    de__render_world_set_frame_hook(f->r, tp_env_hook, NULL);
    g_tp.up = true;
    return DE_OK;
}

/* Extract: the scene frame of tf_frame, handed to the renderer for this frame's kick. */
static void tp_extract(de_system_ctx *ctx) {
    de_engine *e = (de_engine *)ctx->user;
    tfx *f = &g_tp.f;
    const u64 now = de_time_now_ns();
#if defined(__APPLE__)
    /* A window that is not on screen (behind another app's) has its drawables dropped, and a
     * dropped drawable has no presentedTime: the report would show present_n=0. The loop's warm-up
     * (the first 120 frames) covers the second this takes. Needs Automation access to System
     * Events; without it the window stays where it is. */
    if (++g_tp.frames == 5u)
        (void)system("osascript -e 'tell application \"System Events\" to set frontmost of "
                     "process \"bench_table_pacing\" to true' >/dev/null 2>&1");
#endif
    if (g_tp.t0_ns == 0)
        g_tp.t0_ns = now;
    const f64 t = (f64)(now - g_tp.t0_ns) * 1e-9;
    if (t >= g_tp.run_s) {
        de_engine_request_quit(e);
        return;
    }
    /* The scene is one buffer: the render thread must be done with the last frame before the
     * script edits it (the ECS Extract waits the same way, de__rw_begin). */
    de__render_world_wait_idle(f->r);
    tfr_script(f, g_tp.workload, t);
    world_begin(&f->scene);
    if (f->scene.f.dirty_instance_count == 0u)
        for (u32 i = 0; i < f->moved_count; ++i)
            f->scene.f.dirty_instances[f->scene.f.dirty_instance_count++] = f->moved[i];
    f->moved_count = 0;
    f->r->render_world->filling = &f->scene.f;
}

static void tp_types(de_engine *e, de_type_registry *registry) {
    (void)e;
    (void)registry;
}

static void tp_systems(de_engine *e, de_world *world) {
    de_system_desc d = {.name = "table_pacing.extract",
                        .schedule = DE_SCHEDULE_EXTRACT,
                        .fn = tp_extract,
                        .user = e,
                        .flags = DE_SYSTEM_MAIN_THREAD};
    (void)de_system_add(world, &d);
}

static void tp_shutdown(de_engine *e) {
    (void)e;
    if (g_tp.up)
        tfx_release_scene(&g_tp.f);
    g_tp.up = false;
}

TEST(table_pacing, windowed_workload) {
    const char *name = getenv("BENCH_PACING_WORKLOAD");
    if (!name || !*name)
        SKIP("BENCH_PACING_WORKLOAD=<deck-browse|table-deal|close-up-tilt> not set (opens a window)");
    g_tp.workload = TFR_COUNT;
    for (u32 w = 0; w < TFR_COUNT; ++w)
        if (strcmp(name, g_tfr_name[w]) == 0)
            g_tp.workload = w;
    ASSERT_TRUE(g_tp.workload < TFR_COUNT);
    g_tp.run_s = getenv("BENCH_PACING_S") ? atof(getenv("BENCH_PACING_S")) : 12.0;
    f64 l[3] = {0, 0, 0};
    printf("pacing run: workload=%s run_s=%.1f load=%.2f\n", name, g_tp.run_s,
           getloadavg(l, 1) >= 1 ? l[0] : -1.0);
    de_game_api api = {.api_version = DE_GAME_API_VERSION,
                       .name = "table_pacing",
                       .init = tp_init,
                       .shutdown = tp_shutdown,
                       .register_types = tp_types,
                       .register_systems = tp_systems};
    char *args[] = {(char *)"bench_table_pacing"};
    EXPECT_EQ(de_host_run(&(de_host_desc){.static_api = &api,
                                          .game_dir = TABLE_PACING_DIR,
                                          .game_toml = "game:/game.toml",
                                          .skip_splash = true,
                                          .argc = 1,
                                          .argv = args}),
              0);
}
