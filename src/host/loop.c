/*
 * loop.c: the main loop (SPEC §10.2). Owner: DENG-91.
 *
 * Startup once, then per frame:
 *   0. pacer begin, frame delta from the loop clock, timing changes (de_engine_set_timing) apply
 *   1. de_platform_pump (DE_EV_QUIT asks to quit; every app event also goes to
 *      de_input_app_event), input update (de_input_begin_frame, DENG-84), the asset system
 *      update (de_asset_system_update, DENG-143), frame-begin hooks
 *   2. First, PreUpdate
 *   3. FixedUpdate 0..N times (timing.c decides N, dt and alpha)
 *   4. Update, PostUpdate
 *   5. Extract, render thread kick (de__render_extract_and_kick, DENG-175)
 *   6. Last, frame-end hooks, frame arena swap, frame pacing
 *
 * Nothing here allocates per frame: the hook lists are fixed arrays in de__host, the event
 * buffer is on the stack, the timing state and the pacer are locals, and the frame arenas use
 * virtual memory. The only log calls in steady state are rate-limited warnings.
 */
#define _CRT_SECURE_NO_WARNINGS /* strtoull is fine; MSVC wants the _s forms otherwise */
#include "host/host_internal.h"
#include "host/timing.h"
#include "platform/present_stats.h"
#include "host/startup_trace.h" /* DENG-1322 */
#include "host/window_log.h" /* DENG-1000 */

#include <dengine/de_debug.h>
#include <dengine/de_anim.h>
#include "anim/anim_host.h"
#include <dengine/de_text.h>
#include <dengine/de_input.h> /* DENG-84 */
#if DE_HAS_AUDIO
#include <dengine/de_audio.h> /* DENG-892 */
#endif
#if DE_HAS_RENDER
#include "render/world/render_world.h" /* DENG-175: de__render_extract_and_kick */
#endif
#if DE_HAS_GPU
#include <dengine/de_gpu.h> /* DENG-886: de_gpu_wait_idle before a suspend */
#include "gpu/gpu_backend.h" /* DENG-920: de__gpu_pipeline_cache_save */
#endif

#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static const char *const k_schedule_names[DE_SCHEDULE_COUNT_] = {
    "Startup", "First", "PreUpdate", "FixedUpdate", "Update", "PostUpdate", "Extract", "Last"};

/* App events taken per de_platform_pump call; the loop calls again while the buffer fills. */
#define LOOP_EVENT_BATCH 16u

/* How long the loop sleeps between event pumps while the app is suspended (DENG-886). */
#define LOOP_SUSPENDED_PUMP_NS (50ull * 1000000ull)

/* The "fell behind" warning comes at most once per this much real time. */
#define LOOP_WARN_INTERVAL_NS (5ull * 1000000000ull)

/* ---- Hooks ------------------------------------------------------------------------------ */

static de_result loop_add_hook(de__loop_hook *list, u32 *count, de__loop_hook_fn fn, void *user,
                               const char *which) {
    if (fn == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__loop_add_%s_hook: fn is NULL", which);
    if (*count >= DE__LOOP_MAX_HOOKS)
        return DE_FAIL(DE_ERR_BUSY, "de__loop_add_%s_hook: %u hooks already (max)", which,
                       DE__LOOP_MAX_HOOKS);
    list[*count].fn = fn;
    list[*count].user = user;
    ++*count;
    return DE_OK;
}

de_result de__loop_add_frame_end_hook(de__host *h, de__loop_hook_fn fn, void *user) {
    if (h == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__loop_add_frame_end_hook: h is NULL");
    return loop_add_hook(h->loop_hooks.frame_end, &h->loop_hooks.frame_end_count, fn, user,
                         "frame_end");
}

de_result de__loop_add_frame_begin_hook(de__host *h, de__loop_hook_fn fn, void *user) {
    if (h == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__loop_add_frame_begin_hook: h is NULL");
    return loop_add_hook(h->loop_hooks.frame_begin, &h->loop_hooks.frame_begin_count, fn, user,
                         "frame_begin");
}

de_result de__loop_add_lifecycle_hook(de__host *h, de__lifecycle_hook_fn fn, void *user) {
    if (h == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__loop_add_lifecycle_hook: h is NULL");
    if (fn == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de__loop_add_lifecycle_hook: fn is NULL");
    de__loop_hooks *l = &h->loop_hooks;
    if (l->lifecycle_count >= DE__LOOP_MAX_HOOKS)
        return DE_FAIL(DE_ERR_BUSY, "de__loop_add_lifecycle_hook: %u hooks already (max)",
                       DE__LOOP_MAX_HOOKS);
    l->lifecycle[l->lifecycle_count].fn = fn;
    l->lifecycle[l->lifecycle_count].user = user;
    ++l->lifecycle_count;
    return DE_OK;
}

static void loop_lifecycle(de__host *h, de__lifecycle what) {
    for (u32 i = 0; i < h->loop_hooks.lifecycle_count; ++i)
        h->loop_hooks.lifecycle[i].fn(h, what, h->loop_hooks.lifecycle[i].user);
}

/* Runs one hook list in order. The count is read on every step, so a hook added by a hook runs
 * in the same pass. */
static de_result loop_run_hooks(de__host *h, const de__loop_hook *list, const u32 *count,
                                const char *which, u64 frame) {
    for (u32 i = 0; i < *count; ++i) {
        de_result r = list[i].fn(h, list[i].user);
        if (r != DE_OK)
            return DE_FAIL_WRAP(r, "main loop: frame %llu: %s hook %u", (unsigned long long)frame,
                                which, i);
    }
    return DE_OK;
}

/* ---- Command line ----------------------------------------------------------------------- */

/* `--frames N` or `--frames=N` (N >= 1); the last one wins. `*out` is left alone when absent. */
static de_result loop_arg_frames(int argc, char **argv, u64 *out) {
    static const char opt[] = "--frames";
    const size_t opt_len = sizeof opt - 1;
    for (int i = 1; i < argc && argv != NULL; ++i) {
        const char *arg = argv[i];
        if (arg == NULL || strncmp(arg, opt, opt_len) != 0)
            continue;
        const char *v;
        if (arg[opt_len] == '=') {
            v = arg + opt_len + 1;
        } else if (arg[opt_len] == '\0') {
            if (i + 1 >= argc || argv[i + 1] == NULL)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "command line: --frames needs a value");
            v = argv[++i];
        } else {
            continue; /* --framesfoo: not ours */
        }
        char *end = NULL;
        errno = 0;
        unsigned long long n = (v[0] >= '0' && v[0] <= '9') ? strtoull(v, &end, 10) : 0;
        if (end == NULL || end == v || *end != '\0' || errno != 0 || n == 0)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "command line: --frames needs a whole number of at least 1, not '%s'",
                           v);
        *out = (u64)n;
    }
    return DE_OK;
}

/* ---- Frame steps ------------------------------------------------------------------------ */

static u64 loop_now(const de__host *h) {
    return h->loop_clock != NULL ? h->loop_clock(h->loop_clock_user) : de_time_now_ns();
}

/* One profiler zone per schedule: DE_PROFILE_ZONE_BEGIN needs a string literal per call site. */
#define LOOP_ZONED_RUN(lit, s)                                                                     \
    do {                                                                                           \
        DE_PROFILE_ZONE_BEGIN(z_sched_, lit);                                                      \
        r = de_world_run_schedule(w, (s), dt, alpha);                                              \
        DE_PROFILE_ZONE_END(z_sched_);                                                             \
    } while (0)

static de_result loop_schedule(de_world *w, de_schedule s, f32 dt, f32 alpha, u64 frame) {
    de_result r = DE_OK;
    switch (s) {
    case DE_SCHEDULE_STARTUP:
        LOOP_ZONED_RUN("Startup", s);
        break;
    case DE_SCHEDULE_FIRST:
        LOOP_ZONED_RUN("First", s);
        break;
    case DE_SCHEDULE_PRE_UPDATE:
        LOOP_ZONED_RUN("PreUpdate", s);
        break;
    case DE_SCHEDULE_FIXED_UPDATE:
        LOOP_ZONED_RUN("FixedUpdate", s);
        break;
    case DE_SCHEDULE_UPDATE:
        LOOP_ZONED_RUN("Update", s);
        break;
    case DE_SCHEDULE_POST_UPDATE:
        LOOP_ZONED_RUN("PostUpdate", s);
        break;
    case DE_SCHEDULE_EXTRACT:
        LOOP_ZONED_RUN("Extract", s);
        break;
    case DE_SCHEDULE_LAST:
        LOOP_ZONED_RUN("Last", s);
        break;
    default:
        return DE_FAIL(DE_ERR_INTERNAL, "main loop: unknown schedule %d", (int)s);
    }
    if (r != DE_OK) {
        if (s == DE_SCHEDULE_STARTUP)
            return DE_FAIL_WRAP(r, "main loop: schedule Startup");
        return DE_FAIL_WRAP(r, "main loop: frame %llu: schedule %s", (unsigned long long)frame,
                            k_schedule_names[s]);
    }
    return DE_OK;
}

void de__loop_app_event(de__host *h, const de_app_event *ev) {
    switch (ev->kind) {
    case DE_EV_QUIT:
        DE_INFO(h->log, "quit requested by the platform");
        de_engine_request_quit(h->engine);
        break;
    case DE_EV_APP_BACKGROUND: /* DENG-886: iOS and iPadOS */
        if (ev->a != 0 && !h->loop_suspended) {
            /* No frame may be in flight when iOS suspends the app: GPU work from the
             * background is refused. The suspend hooks save before the OS can stop us. */
#if DE_HAS_RENDER
            if (h->engine->renderer != NULL)
                de__render_world_wait_idle(h->engine->renderer);
#endif
#if DE_HAS_GPU
            if (h->engine->gpu != NULL) {
                de_gpu_wait_idle(h->engine->gpu);
                /* DENG-920: iOS ends a suspended app without device destroy, so the pipeline
                 * cache is written now (only when pipelines were added since the last write). */
                (void)de__gpu_pipeline_cache_save(h->engine->gpu, false);
            }
#endif
            h->loop_suspended = true;
            ++h->loop_suspends;
            DE_INFO(h->log, "app suspended: the main loop is paused");
            loop_lifecycle(h, DE__LIFECYCLE_SUSPEND);
        } else if (ev->a == 0 && h->loop_suspended) {
            h->loop_suspended = false;
            ++h->loop_resumes;
            DE_INFO(h->log, "app resumed: the main loop runs again");
            loop_lifecycle(h, DE__LIFECYCLE_RESUME);
        }
        break;
    case DE_EV_APP_TERMINATING:
        DE_INFO(h->log, "the OS is ending the app");
#if DE_HAS_GPU
        /* DENG-920: the process may end before device destroy runs. */
        if (h->engine->gpu != NULL)
            (void)de__gpu_pipeline_cache_save(h->engine->gpu, false);
#endif
        loop_lifecycle(h, DE__LIFECYCLE_TERMINATE);
        de_engine_request_quit(h->engine);
        break;
    case DE_EV_LOW_MEMORY:
        DE_WARN(h->log, "the OS is low on memory: evicting unused assets");
#if DE_HAS_ASSETS
        if (h->engine->assets != NULL)
            de_asset_flush_unused(h->engine->assets);
#endif
        loop_lifecycle(h, DE__LIFECYCLE_LOW_MEMORY);
        break;
    case DE_EV_WINDOW_RESIZED: /* DENG-1000: confirm the screen fill in device logs */
        de__window_log_metrics(h->log, ev->window, "resize");
        break;
    case DE_EV_WINDOW_SAFE_AREA:
        de__window_log_metrics(h->log, ev->window, "safe area");
        break;
    default:
        break;
    }
    /* DENG-84: window focus reaches the input state (a focus loss releases held keys). */
    if (h->engine->input != NULL)
        de_input_app_event(h->engine->input, ev);
#if DE_HAS_AUDIO
    /* DENG-892: on iOS the background event stops the audio output before the OS suspends us. */
    if (h->engine->audio != NULL)
        de_audio_app_event(h->engine->audio, ev);
#endif
    /* DENG-1127: the game sees every event last, after the host has acted on it (game API v2).
     * `h->api` follows hot reloads (it points at h->game.table). Systems the game adds here
     * carry its owner tag, so the next hot reload removes them. */
    if (h->api != NULL && h->api->on_app_event != NULL) {
        de_world *w = h->engine->world;
        if (w != NULL)
            de__world_set_system_owner(w, DE__HOST_GAME_SYSTEM_OWNER);
        h->api->on_app_event(h->engine, ev);
        if (w != NULL)
            de__world_set_system_owner(w, DE__SYSTEM_OWNER_ENGINE);
    }
}

/* DENG-886: the platform calls this from inside the OS callback for the lifecycle events
 * (background, terminating, low memory), on the main thread, during de_platform_pump. iOS can
 * suspend the app as soon as that callback returns, so the suspend hooks (saves) run here,
 * not after the pump. */
static bool loop_app_event_now(const de_app_event *ev, void *user) {
    de__loop_app_event((de__host *)user, ev);
    return true;
}

/* Step 1: drains the platform's event queue (de__loop_app_event). DE_EV_QUIT (last window
 * closed, Cmd-Q, SIGINT, SIGTERM) asks the loop to stop after this frame. The app lifecycle
 * events pause and resume the loop (DENG-886). Window resize goes to the renderer. */
static void loop_pump(de__host *h) {
    de_app_event ev[LOOP_EVENT_BATCH];
    u32 n;
    do {
        n = de_platform_pump(ev, LOOP_EVENT_BATCH);
        for (u32 i = 0; i < n; ++i)
            de__loop_app_event(h, &ev[i]);
    } while (n == LOOP_EVENT_BATCH);
}

/* Step 1, second half: the input system's per-frame update (SPEC §15). The pump routed raw input
 * into the platform's ring; de_input_begin_frame drains it into the input state (DENG-84). The
 * action maps are evaluated later, by the input.actions system in PreUpdate. */
static void loop_input_update(de__host *h) {
    if (h->engine->input != NULL)
        de_input_begin_frame(h->engine->input);
}

/* Step 5, second half: kicks the render thread to record the extracted frame (DENG-175; a frame
 * error is logged by the renderer). Nothing without a renderer. */
static void loop_render_kick(de__host *h) {
#if DE_HAS_RENDER
    if (h->engine->renderer != NULL)
        (void)de__render_extract_and_kick(h->engine->renderer, h->engine->world);
#else
    (void)h;
#endif
}

/* Rate-limited "fell behind" warning state. */
typedef struct loop_drop_warn {
    u64 last_ns;    /* real time of the last warning; 0 = never */
    u64 dropped_ns; /* scaled ns dropped since the last warning */
    u32 frames;     /* frames that dropped time since the last warning */
} loop_drop_warn;

static void loop_note_drop(de__host *h, loop_drop_warn *dw, const de__timing_state *ts,
                           u64 dropped_ns) {
    dw->dropped_ns += dropped_ns;
    ++dw->frames;
    const u64 now = de_time_now_ns();
    if (dw->last_ns != 0 && now - dw->last_ns < LOOP_WARN_INTERVAL_NS)
        return;
    DE_WARN(h->log,
            "main loop fell behind: dropped %.1f ms of simulation time in %u frame(s) "
            "(timing.max_catchup_steps = %u at %u Hz)",
            (double)dw->dropped_ns * 1e-6, dw->frames, ts->timing.max_catchup_steps,
            ts->timing.fixed_hz);
    dw->last_ns = now;
    dw->dropped_ns = 0;
    dw->frames = 0;
}

/* DENG-1321: the PACING report. The first PACE_SKIP frames (warm-up) are dropped. The present
 * times are taken from the ring (empty on a backend that records none: then only the CPU part
 * is reported). Appends one line to `path` and logs it. */
#define LOOP_PACE_SKIP 120u
static void loop_pacing_report(de__host *h, const char *path, u64 *cpu, u32 cpu_n) {
    u64 *times = (u64 *)malloc((size_t)DE__PRESENT_RING_CAP * 2u * sizeof *times);
    if (!times)
        return;
    u64 *iv = times + DE__PRESENT_RING_CAP;
    u32 tn = de__present_ring_copy(times, DE__PRESENT_RING_CAP);
    const u32 ts = tn > LOOP_PACE_SKIP + 2u ? LOOP_PACE_SKIP : 0u;
    u32 ivn = de__pace_intervals(times + ts, tn - ts, iv);
    const u64 span_ns = tn > ts + 1u ? times[tn - 1] - times[ts] : 0;
    de__pace_summary ps, cs;
    de__pace_summarize(iv, ivn, &ps);
    const u32 cs0 = cpu_n > LOOP_PACE_SKIP + 2u ? LOOP_PACE_SKIP : 0u;
    de__pace_summarize(cpu + cs0, cpu_n - cs0, &cs);
    /* DENG-1348: the display's real rate, so a window below the display rate is not reported 0. */
    const u32 hz = h->engine && DE_HANDLE_VALID(h->engine->window)
                       ? de_window_display(h->engine->window).refresh_hz
                       : 0u;
    const de__pace_verdict v = de__pace_check_hz(&ps, &cs, span_ns, hz);
    char line[512];
    snprintf(
        line, sizeof line,
        "PACING display_hz=%u paced_hz=%u present_n=%u present_p50_ms=%.3f present_p95_ms=%.3f "
        "present_p99_ms=%.3f present_max_ms=%.3f over_16_7=%u span_s=%.2f "
        "cpu_n=%u cpu_p95_ms=%.3f cpu_p99_ms=%.3f present_ok=%d cpu_ok=%d",
        v.display_hz, v.paced_hz, ps.count, ps.p50_ms, ps.p95_ms, ps.p99_ms, ps.max_ms,
        ps.over_16_7, (double)span_ns * 1e-9, cs.count, cs.p95_ms, cs.p99_ms, (int)v.present_ok,
        (int)v.cpu_ok);
    DE_LOG(DE_LOG_INFO, h->log, "%s", line);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
    free(times);
}

static void loop_pacer_desc(u32 cap_hz, de_frame_pacer_desc *out) {
    memset(out, 0, sizeof *out);
    out->target_hz = cap_hz;
    out->mode = cap_hz != 0 ? DE_FRAME_PACER_CAP : DE_FRAME_PACER_NONE;
}

/* [timing] timing_critical_thread (DENG-726): the loop thread becomes timing-critical with the
 * frame period (60 Hz when uncapped), so the pacer's sleep wakes on time under CPU contention.
 * A refusal (Linux without real-time privileges) leaves normal scheduling and warns once.
 * Returns true when the loop changed the thread, so it undoes only its own change. */
static bool loop_timing_critical(de__host *h, u32 cap_hz, bool *warned) {
    de_thread_timing_desc td;
    memset(&td, 0, sizeof td);
    td.period_ns = cap_hz != 0 ? 1000000000ull / cap_hz : 0;
    de_result r = de_thread_set_timing_critical(&td);
    if (r == DE_OK)
        return true;
    if (!*warned) {
        const de_error *err = de_error_last();
        DE_LOG(DE_LOG_WARN, h->log,
               "main loop: timing.timing_critical_thread refused (%s); normal scheduling",
               err != NULL ? err->message : de_result_str(r));
    }
    *warned = true;
    de_error_clear();
    return false;
}

/* ---- The loop --------------------------------------------------------------------------- */

de_result de__loop_run(de__host *h) {
    if (h == NULL || h->engine == NULL || h->engine->world == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "main loop: no engine");
    de_engine *e = h->engine;
    de_world *w = e->world;
    if (h->log.id == 0)
        h->log = de_log_register_category("host", DE_LOG_INFO);
    h->loop_frames = 0;
    h->loop_suspended = false;
    h->loop_suspends = 0;
    h->loop_resumes = 0;

    u64 max_frames = h->loop_max_frames;
    DE_TRY(loop_arg_frames(h->desc.argc, h->desc.argv, &max_frames));

    /* Frame arenas are process-wide (Decision: Frame arenas and thread scratch are process-wide
     * core state). Like the other process-wide services, the loop creates them only when the
     * caller has not, and destroys only what it created. */
    bool own_arenas = false;
    de_result r = de_frame_arenas_init(0);
    if (r == DE_OK) {
        own_arenas = true;
    } else if (r == DE_ERR_ALREADY_EXISTS) {
        de_error_clear();
    } else {
        return DE_FAIL_WRAP(r, "main loop: frame arenas");
    }
    u64 frame = 0;
    de_frame_arena_begin(frame);

    /* [memory] frame_arena_mib: the frame arenas reserve their own address space, so this is a
     * budget, checked once per frame and warned about once per run. */
    const de__engine *ie = de__engine_from_const(e);
    const u64 arena_budget = (u64)ie->config.frame_arena_mib * 1024u * 1024u;
    bool arena_warned = false;

    de_timing t = de_engine_get_timing(e);
    de__timing_state ts;
    de__timing_init(&ts, &t);
    de_frame_pacer pacer;
    de_frame_pacer_desc pd;
    loop_pacer_desc(ts.timing.frame_cap_hz, &pd);
    de_frame_pacer_init(&pacer, &pd);
    const bool tc_wanted = ie->config.timing_critical_thread && !de_thread_is_timing_critical();
    bool tc_warned = false;
    bool tc_own = tc_wanted && loop_timing_critical(h, pd.target_hz, &tc_warned);
    loop_drop_warn dw;
    memset(&dw, 0, sizeof dw);

    /* Opt-in diagnostic only. Use absolute monotonic timestamps to correlate OS/Metal traces.
     * Disabled runs do no I/O or additional clock sampling. Buffered writes are not GPU cost. */
    const char *trace_path = getenv("DE_HOST_FRAME_TRACE");
    FILE *phase_trace = trace_path && *trace_path ? fopen(trace_path, "w") : NULL;
    char phase_buffer[65536];
    if (phase_trace) {
        setvbuf(phase_trace, phase_buffer, _IOFBF, sizeof phase_buffer);
        fputs("frame,start_ns,end_ns,real_dt_ns,pump_ns,assets_ns,text_ns,simulation_ns,extract_"
              "kick_ns,last_ns,pace_ns\n",
              phase_trace);
    }
    /* DENG-1321: DE_PACING_REPORT=<file> appends one PACING line at exit: present intervals
     * (the GPU backend's presented times) and the main thread's CPU frame time. Off: no clock
     * reads, no allocation, no handler. */
    const char *pacing_path = getenv("DE_PACING_REPORT");
    u64 *pace_cpu = NULL;
    u32 pace_cpu_n = 0;
    const u32 pace_cpu_cap = DE__PRESENT_RING_CAP;
    if (pacing_path && *pacing_path) {
        pace_cpu = (u64 *)malloc((size_t)pace_cpu_cap * sizeof *pace_cpu);
        if (pace_cpu)
            de__present_ring_enable(true);
    }
    de_platform_set_app_event_callback(loop_app_event_now, h);
    r = loop_schedule(w, DE_SCHEDULE_STARTUP, 0.0f, 0.0f, 0);

    u64 last_ns = loop_now(h);
    bool first = true;
    while (r == DE_OK && !de_engine_quit_requested(e) &&
           (max_frames == 0 || h->loop_frames < max_frames)) {
        u64 phase[9] = {0};
        const u64 pace_t0 = pace_cpu ? de_time_now_ns() : 0;
        if (phase_trace)
            phase[0] = de_time_now_ns();
        /* 0. Frame start. */
        de_frame_pacer_begin(&pacer);
        const u64 now_ns = loop_now(h);
        t = de_engine_get_timing(e);
        de__timing_set(&ts, &t);
        if (ts.timing.frame_cap_hz != pd.target_hz) {
            loop_pacer_desc(ts.timing.frame_cap_hz, &pd);
            de_frame_pacer_set(&pacer, &pd);
            if (tc_wanted) /* the period follows the cap */
                tc_own = loop_timing_critical(h, pd.target_hz, &tc_warned) || tc_own;
        }
        /* The first frame has no previous frame: it counts as one fixed step, so frame 0 runs
         * exactly one FixedUpdate (and variable mode gets a sensible dt) instead of none. */
        const u64 real_dt = first ? de__timing_step_ns(&ts) : now_ns - last_ns;
        last_ns = now_ns;
        first = false;
        de__timing_frame tf;
        de__timing_advance(&ts, real_dt, &tf);
        if (tf.dropped_ns != 0)
            loop_note_drop(h, &dw, &ts, tf.dropped_ns);

        /* 1. Events and input, then the frame-begin hooks. */
        {
            DE_PROFILE_ZONE_BEGIN(z_pump, "Pump");
            loop_pump(h);
            loop_input_update(h);
            DE_PROFILE_ZONE_END(z_pump);
        }
        if (phase_trace)
            phase[1] = de_time_now_ns();
        /* DENG-886: in the background only events run, a few times a second, until the app
         * is back in the foreground. The time away is not simulated: the clock restarts. */
        if (h->loop_suspended && !de_engine_quit_requested(e)) {
            de_sleep_ns(LOOP_SUSPENDED_PUMP_NS);
            last_ns = loop_now(h);
            continue;
        }
#if DE_HAS_ASSETS
        /* DENG-143: finished loads are published and their events queued before First, so this
         * frame's systems see the new load states; de.asset_events sends the events in First. */
        if (e->assets != NULL) {
            DE_PROFILE_ZONE_BEGIN(z_assets, "AssetUpdate");
            de_asset_system_update(e->assets, w);
            DE_PROFILE_ZONE_END(z_assets);
        }
#endif
        if (phase_trace)
            phase[2] = de_time_now_ns();
        if (e->text)
            de_text_update(e->text); /* DENG-257: publish font generations before workers. */
        if (phase_trace)
            phase[3] = de_time_now_ns();
        r = loop_run_hooks(h, h->loop_hooks.frame_begin, &h->loop_hooks.frame_begin_count,
                           "frame-begin", frame);
        if (r != DE_OK)
            break;

        /* 2. First, PreUpdate. The interpolation alpha belongs to the schedules after
         * FixedUpdate; before it they get 0. */
        r = loop_schedule(w, DE_SCHEDULE_FIRST, tf.frame_dt, 0.0f, frame);
        if (r == DE_OK)
            r = loop_schedule(w, DE_SCHEDULE_PRE_UPDATE, tf.frame_dt, 0.0f, frame);

        /* 3. FixedUpdate, 0..N times with the constant fixed dt (variable mode: once). */
        for (u32 i = 0; r == DE_OK && i < tf.steps; ++i)
            r = loop_schedule(w, DE_SCHEDULE_FIXED_UPDATE, tf.step_dt, 0.0f, frame);

        /* DENG-201: games may create or replace the optional renderer after host startup. */
        if (e->anim)
            de__anim_bind_renderer(e->anim, e->renderer);
        /* 4. Update, PostUpdate (transform propagation runs in PostUpdate). */
        if (r == DE_OK)
            r = loop_schedule(w, DE_SCHEDULE_UPDATE, tf.frame_dt, tf.alpha, frame);
        if (r == DE_OK)
            r = loop_schedule(w, DE_SCHEDULE_POST_UPDATE, tf.frame_dt, tf.alpha, frame);

        if (phase_trace)
            phase[4] = de_time_now_ns();
        /* 5. Extract into the render world, then start the render thread. */
        if (r == DE_OK)
            r = loop_schedule(w, DE_SCHEDULE_EXTRACT, tf.frame_dt, tf.alpha, frame);
        if (r == DE_OK)
            loop_render_kick(h);

        if (phase_trace)
            phase[5] = de_time_now_ns();
        /* 6. Last, frame-end hooks, frame arena swap, pacing. */
        if (r == DE_OK)
            r = loop_schedule(w, DE_SCHEDULE_LAST, tf.frame_dt, tf.alpha, frame);
        if (r != DE_OK)
            break;
        r = loop_run_hooks(h, h->loop_hooks.frame_end, &h->loop_hooks.frame_end_count, "frame-end",
                           frame);
        if (r != DE_OK)
            break;

        if (!arena_warned) {
            de_arena *fa = de_frame_arena();
            if (fa != NULL) {
                const de_arena_info ai = de_arena_get_info(fa);
                if ((u64)ai.used > arena_budget) {
                    DE_WARN(h->log,
                            "frame %llu used %.1f MiB of frame arena, more than "
                            "memory.frame_arena_mib = %u (warned once)",
                            (unsigned long long)frame, (double)ai.used / (1024.0 * 1024.0),
                            ie->config.frame_arena_mib);
                    arena_warned = true;
                }
            }
        }
        /* The next frame's arena is reset and made current: what frame N pushed stays valid
         * through frame N + count - 1 (count = 2: one frame in flight). */
        ++frame;
        de_frame_arena_begin(frame);
        ++h->loop_frames;
        if (h->loop_frames == 1) { /* DENG-1322: the first frame is submitted */
            f32 pipeline_ms = 0.0f;
#if DE_HAS_RENDER
            if (e->renderer != NULL)
                pipeline_ms = de_renderer_stats(e->renderer)->create_pipeline_ms;
#endif
            de__startup_report(pipeline_ms);
        }

        DE_PROFILE_FRAME(NULL);
        if (phase_trace)
            phase[6] = de_time_now_ns();
        const bool last_frame =
            de_engine_quit_requested(e) || (max_frames != 0 && h->loop_frames >= max_frames);
        if (pace_cpu) {
            /* Every frame is kept; the report drops the first LOOP_PACE_SKIP (warm-up). */
            if (pace_cpu_n < pace_cpu_cap)
                pace_cpu[pace_cpu_n++] = de_time_now_ns() - pace_t0;
        }
        if (!last_frame) {
            DE_PROFILE_ZONE_BEGIN(z_pace, "FramePacing");
            de_frame_pacer_wait(&pacer);
            DE_PROFILE_ZONE_END(z_pace);
        }
        if (phase_trace) {
            phase[7] = de_time_now_ns();
            fprintf(phase_trace, "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                    (unsigned long long)(frame - 1), (unsigned long long)phase[0],
                    (unsigned long long)phase[7], (unsigned long long)real_dt,
                    (unsigned long long)(phase[1] - phase[0]),
                    (unsigned long long)(phase[2] - phase[1]),
                    (unsigned long long)(phase[3] - phase[2]),
                    (unsigned long long)(phase[4] - phase[3]),
                    (unsigned long long)(phase[5] - phase[4]),
                    (unsigned long long)(phase[6] - phase[5]),
                    (unsigned long long)(phase[7] - phase[6]));
        }
        if (last_frame)
            break;
    }

    de_platform_set_app_event_callback(NULL, NULL);
    if (pace_cpu) {
        loop_pacing_report(h, pacing_path, pace_cpu, pace_cpu_n);
        free(pace_cpu);
        de__present_ring_enable(false);
    }
    if (phase_trace)
        fclose(phase_trace);
    if (tc_own)
        de_thread_clear_timing_critical();
    if (own_arenas)
        de_frame_arenas_shutdown();
    h->loop_fixed_steps = ts.steps_total; /* DENG-95: the host's exit summary */
    if (r == DE_OK)
        DE_LOG(DE_LOG_DEBUG, h->log, "main loop: %llu frames, %llu FixedUpdate steps",
               (unsigned long long)h->loop_frames, (unsigned long long)ts.steps_total);
    return r;
}
