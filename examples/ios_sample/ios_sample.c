/*
 * ios_sample.c: the iOS and iPadOS sample game (DENG-891). One small game that uses the iOS
 * features together, so tools/ios/run_sim_tests.sh can check them on iPhone and iPad simulators:
 *
 * - touch: a tap on the HUD button plays a beep and changes the colours (de_gestures, DENG-887);
 * - a HUD that keeps inside the safe area (de_window_safe_area_points, DENG-888): a top bar, a
 *   bottom bar and a button in the middle, laid out again when the safe area changes;
 * - rotation: it logs every orientation change, and `+sample.rotate N` asks for landscape at
 *   frame N and for portrait at frame 2N (de_window_set_orientations, DENG-888);
 * - audio: a procedural voice through de_audio, created as e->audio so the host stops and starts
 *   it with the app lifecycle (DENG-892);
 * - a cooked dpak: its shader (shaders/rect.slang) is in game.dpak in the app bundle (DENG-889);
 * - an ASTC texture: on iOS the pack holds textures/badge.png cooked as ASTC, which the game
 *   loads into a GPU texture (sample_texture.c, DENG-895).
 *
 * Built with de_add_game(ASSETS ... IOS_BUNDLE ...), so it is ios_sample.app on iOS and a game
 * library or executable on desktop. On the iOS simulator the GPU is below the Base tier: the
 * game then draws clear-only frames (the clear colour still follows the taps and the
 * orientation) and logs the HUD rectangles instead of drawing them.
 *
 * Command-line cvars (`+name value`): sample.rotate (frames; 0 = never), sample.tap (frames
 * after start at which the game injects a tap at the button centre through SDL's touch path;
 * iOS only, as simctl cannot touch the screen; 0 = never). The log lines that the simulator
 * tests look for all start with "ios_sample: ".
 */
#include <dengine/de_asset.h>
#include <dengine/de_audio.h>
#include <dengine/de_debug.h>
#include <dengine/de_game.h>
#include <dengine/de_gpu.h>
#include <dengine/de_input.h>
#include <dengine/de_platform.h>
#include <dengine/de_shader.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "sample_texture.h"
#include "touch_inject.h"

#define SAMPLE_SHADER      "shaders/ios_sample_rect"
#define SAMPLE_TIMEOUT_NS  (90ull * 1000000000ull)
#define SAMPLE_WAIT_NS     (2ull * 1000000000ull)
#define SAMPLE_GAP_NS      (1000ull * 1000000ull) /* a frame gap this long is a pause */
#define FRAMES_IN_FLIGHT   2u
#define BEEP_RATE          48000u
#define BEEP_FRAMES        (BEEP_RATE / 8u) /* 125 ms */
#define BAR_PT             44.0f
#define BUTTON_W_PT        200.0f
#define BUTTON_H_PT        64.0f
#define PI_F               3.14159265f

typedef struct rect {
    f32 x0, y0, x1, y1; /* points, origin top left */
} rect;

typedef struct hud {
    rect top, bottom, button;
} hud;

typedef struct beep {
    _Atomic u32 start; /* bumped by the game thread; the audio thread starts a beep on a change */
    u32 seen;          /* audio thread only */
    u32 left;          /* audio thread only: frames of the beep still to play */
    f32 phase;         /* audio thread only */
} beep;

typedef struct sample {
    de_log_category log;
    de_cvar cv_rotate, cv_tap;
    de_load_handle load;
    u64 start_ns, last_frame_ns;
    bool shader_done;
    /* GPU */
    bool clear_only;
    de_gpu_swapchain sc;
    de_gpu_fence fence;
    de_gpu_pipeline pipe;
    u64 submitted;
    u32 width, height; /* swapchain pixels */
    /* window state, as last logged */
    de_orientation orientation;
    de_window_insets safe;
    u32 width_pt, height_pt;
    hud hud;
    /* game state */
    u64 frame;
    u32 taps, presses, rotations, pauses;
    i32 tap_frame; /* the frame at which an injected tap goes up; -1 = none pending */
    /* audio */
    beep beep;
    de_voice voice;
    u32 audio_paused;
} sample;

static sample g;

/* ---------- Audio ---------- */

/* The audio thread: silence, and a short 880 Hz beep with a linear fade after each start. */
static void gen_beep(f32 *out, u32 frames, u32 channels, void *user) {
    beep *b = user;
    const u32 start = atomic_load_explicit(&b->start, memory_order_acquire);
    if (start != b->seen) {
        b->seen = start;
        b->left = BEEP_FRAMES;
        b->phase = 0.0f;
    }
    const f32 step = 2.0f * PI_F * 880.0f / (f32)BEEP_RATE;
    for (u32 i = 0; i < frames; ++i) {
        f32 v = 0.0f;
        if (b->left > 0) {
            v = 0.2f * sinf(b->phase) * ((f32)b->left / (f32)BEEP_FRAMES);
            b->phase += step;
            if (b->phase >= 2.0f * PI_F)
                b->phase -= 2.0f * PI_F;
            --b->left;
        }
        for (u32 c = 0; c < channels; ++c)
            out[i * channels + c] = v;
    }
}

static void start_audio(de_engine *e) {
    if (e->audio == NULL) {
        de_audio_desc ad;
        memset(&ad, 0, sizeof ad);
        ad.sample_rate = BEEP_RATE;
        if (de_audio_create(&ad, &e->audio) != DE_OK) {
            const de_error *err = de_error_last();
            DE_WARN(g.log, "ios_sample: no audio: %s", err != NULL ? err->message : "?");
            e->audio = NULL;
            return;
        }
    }
    g.voice = de_audio_play_procedural(e->audio, gen_beep, &g.beep, 1, de_audio_master(e->audio));
    if (DE_HANDLE_VALID(g.voice))
        DE_INFO(g.log, "ios_sample: audio playing (%u Hz)", BEEP_RATE);
    else
        DE_WARN(g.log, "ios_sample: de_audio_play_procedural failed");
}

/* ---------- Layout ---------- */

static const char *orientation_name(de_orientation o) {
    switch (o) {
    case DE_ORIENTATION_PORTRAIT:
        return "portrait";
    case DE_ORIENTATION_PORTRAIT_UPSIDE_DOWN:
        return "portrait_upside_down";
    case DE_ORIENTATION_LANDSCAPE_LEFT:
        return "landscape_left";
    case DE_ORIENTATION_LANDSCAPE_RIGHT:
        return "landscape_right";
    default:
        return "unknown";
    }
}

/* The HUD inside the safe area of a `w` x `h` point window. */
static hud layout(u32 w, u32 h, de_window_insets s) {
    const f32 l = (f32)s.left, t = (f32)s.top, r = (f32)w - (f32)s.right,
              b = (f32)h - (f32)s.bottom;
    const f32 cx = 0.5f * (l + r), cy = 0.5f * (t + b);
    hud o;
    o.top = (rect){l, t, r, t + BAR_PT};
    o.bottom = (rect){l, b - BAR_PT, r, b};
    o.button = (rect){cx - 0.5f * BUTTON_W_PT, cy - 0.5f * BUTTON_H_PT, cx + 0.5f * BUTTON_W_PT,
                      cy + 0.5f * BUTTON_H_PT};
    return o;
}

static bool inside(rect r, de_vec2 p) {
    return p.x >= r.x0 && p.x < r.x1 && p.y >= r.y0 && p.y < r.y1;
}

/* Logs the window state and lays the HUD out again when the orientation, size or safe area
 * changed. The first line ("window ... pixels") tells tools/ios/sim_smoke.sh the game draws. */
static void watch_window(de_engine *e) {
    const de_orientation o = de_window_orientation(e->window);
    const de_window_insets s = de_window_safe_area_points(e->window);
    u32 pw = 0, ph = 0, vw = 0, vh = 0;
    de_window_size_pixels(e->window, &pw, &ph);
    de_window_size_points(e->window, &vw, &vh);
    const bool first = g.frame == 0;
    const bool turned = !first && o != g.orientation;
    const bool moved = memcmp(&s, &g.safe, sizeof s) != 0 || vw != g.width_pt || vh != g.height_pt;
    if (!first && !turned && !moved)
        return;
    if (first) {
        DE_INFO(g.log, "ios_sample: window %ux%u pixels, %ux%u points", pw, ph, vw, vh);
    }
    char why[48];
    if (first)
        snprintf(why, sizeof why, "%s", "start");
    else if (turned)
        snprintf(why, sizeof why, "rotated from %s", orientation_name(g.orientation));
    else
        snprintf(why, sizeof why, "%s", "safe area changed");
    if (turned)
        ++g.rotations;
    DE_INFO(g.log,
            "ios_sample: orientation %s (%s): size %ux%u pt; safe area (l,t,r,b) %u,%u,%u,%u pt",
            orientation_name(o), why, vw, vh, s.left, s.top, s.right, s.bottom);
    g.orientation = o;
    g.safe = s;
    g.width_pt = vw;
    g.height_pt = vh;
    g.hud = layout(vw, vh, s);
    const hud *h = &g.hud;
    DE_INFO(g.log,
            "ios_sample: hud top %.0f,%.0f-%.0f,%.0f bottom %.0f,%.0f-%.0f,%.0f button "
            "%.0f,%.0f-%.0f,%.0f pt",
            (double)h->top.x0, (double)h->top.y0, (double)h->top.x1, (double)h->top.y1,
            (double)h->bottom.x0, (double)h->bottom.y0, (double)h->bottom.x1,
            (double)h->bottom.y1, (double)h->button.x0, (double)h->button.y0,
            (double)h->button.x1, (double)h->button.y1);
}

/* ---------- GPU ---------- */

static void make_pipeline(de_engine *e) {
#if defined(__APPLE__)
    const de_gpu_backend backend = DE_GPU_METAL;
#else
    const de_gpu_backend backend = DE_GPU_VULKAN;
#endif
    de_shader sh = de_asset_shader(e->assets, de_asset_id_from(SAMPLE_SHADER));
    de_gpu_pipeline_desc pd = {.kind = DE_PIPE_GRAPHICS,
                               .color_formats = {DE_FMT_BGRA8_SRGB},
                               .color_count = 1,
                               .cull = DE_CULL_NONE,
                               .name = SAMPLE_SHADER};
    de_shader_reflection vs, ps;
    if (de_shader_get_code(e->assets, sh, backend, 0, "vs_main", &pd.vs, &vs) != DE_OK ||
        de_shader_get_code(e->assets, sh, backend, 0, "ps_main", &pd.ps, &ps) != DE_OK) {
        const de_error *err = de_error_last();
        DE_ERROR(g.log, "ios_sample: FAILED: no shader code: %s", err != NULL ? err->message : "?");
        return;
    }
    pd.push_constant_bytes = vs.push_constant_bytes > ps.push_constant_bytes
                                 ? vs.push_constant_bytes
                                 : ps.push_constant_bytes;
    g.pipe = de_gpu_pipeline_create(e->gpu, &pd);
    if (!DE_HANDLE_VALID(g.pipe))
        DE_ERROR(g.log, "ios_sample: FAILED: de_gpu_pipeline_create");
}

/* Once the shader has loaded (from game.dpak on iOS): the pipeline, unless frames are
 * clear-only. "shader ready" is logged either way: it proves the cooked pack was read. */
static void watch_shader(de_engine *e) {
    if (g.shader_done)
        return;
    de_load_info info;
    const de_load_state st = de_asset_status(e->assets, g.load, &info);
    const bool final = st != DE_LOAD_PENDING && st != DE_LOAD_LOADING;
    if (!final && de_time_now_ns() - g.start_ns < SAMPLE_TIMEOUT_NS)
        return;
    g.shader_done = true;
    if (st != DE_LOAD_READY) {
        DE_ERROR(g.log, "ios_sample: FAILED: shader not loaded (state %d): %s", (int)st,
                 final ? info.first_error_msg : "timed out");
        return;
    }
    DE_INFO(g.log, "ios_sample: shader ready");
    if (!g.clear_only && e->gpu != NULL)
        make_pipeline(e);
}

static void push_rect(de_gpu_cmd *c, rect r, const f32 color[4]) {
    if (g.width_pt == 0 || g.height_pt == 0)
        return;
    /* Points to normalized device coordinates (y up). */
    const f32 sx = 2.0f / (f32)g.width_pt, sy = 2.0f / (f32)g.height_pt;
    const struct {
        f32 rect[4];
        f32 color[4];
    } pc = {{r.x0 * sx - 1.0f, 1.0f - r.y1 * sy, r.x1 * sx - 1.0f, 1.0f - r.y0 * sy},
            {color[0], color[1], color[2], color[3]}};
    de_gpu_cmd_push_constants(c, &pc, sizeof pc);
    de_gpu_cmd_draw(c, 6, 1, 0, 0);
}

/* The palette, in linear colour: one background per tap count, a tint per orientation. */
static void background(f32 out[4]) {
    static const f32 k[4][3] = {
        {0.02f, 0.06f, 0.16f}, {0.10f, 0.02f, 0.12f}, {0.01f, 0.10f, 0.05f}, {0.14f, 0.07f, 0.01f}};
    const f32 *c = k[g.presses % 4u];
    const bool land = g.orientation == DE_ORIENTATION_LANDSCAPE_LEFT ||
                      g.orientation == DE_ORIENTATION_LANDSCAPE_RIGHT;
    out[0] = c[0] + (land ? 0.10f : 0.0f);
    out[1] = c[1];
    out[2] = c[2];
    out[3] = 1.0f;
}

static void draw(de_engine *e) {
    if (e->gpu == NULL || !DE_HANDLE_VALID(g.sc))
        return;
    if (g.submitted >= FRAMES_IN_FLIGHT &&
        de_gpu_fence_wait(e->gpu, g.fence, g.submitted + 1u - FRAMES_IN_FLIGHT, SAMPLE_WAIT_NS) !=
            DE_OK) {
        DE_ERROR(g.log, "ios_sample: de_gpu_fence_wait timed out");
        return;
    }
    u32 pw = 0, ph = 0;
    de_window_size_pixels(e->window, &pw, &ph);
    if (pw > 0 && ph > 0 && (pw != g.width || ph != g.height)) {
        if (de_gpu_swapchain_resize(e->gpu, g.sc, pw, ph) == DE_OK) {
            g.width = pw;
            g.height = ph;
        }
    }
    de_gpu_texture target;
    const de_result r = de_gpu_swapchain_acquire(e->gpu, g.sc, &target);
    if (r == DE_ERR_BUSY) { /* minimised, or the size changed: next frame */
        de_error_clear();
        return;
    }
    if (r != DE_OK) {
        DE_ERROR(g.log, "ios_sample: de_gpu_swapchain_acquire failed");
        return;
    }
    de_gpu_cmd *c = de_gpu_cmd_begin(e->gpu, DE_QUEUE_GRAPHICS, "ios_sample frame");
    if (c == NULL)
        return;
    de_gpu_barrier b = {
        .texture = target, .before = DE_ACCESS_NONE, .after = DE_ACCESS_RENDER_TARGET};
    de_gpu_cmd_barriers(c, &b, 1);
    de_gpu_attachment color = {.texture = target, .clear = true, .store = true};
    background(color.clear_color);
    de_gpu_cmd_begin_render(c, &color, 1, NULL);
    if (!g.clear_only && DE_HANDLE_VALID(g.pipe)) {
        static const f32 bar[4] = {0.05f, 0.05f, 0.07f, 1.0f};
        static const f32 button[2][4] = {{0.10f, 0.45f, 0.90f, 1.0f}, {0.95f, 0.55f, 0.05f, 1.0f}};
        de_gpu_cmd_set_pipeline(c, g.pipe);
        push_rect(c, g.hud.top, bar);
        push_rect(c, g.hud.bottom, bar);
        push_rect(c, g.hud.button, button[g.presses % 2u]);
    }
    de_gpu_cmd_end_render(c);
    b.before = DE_ACCESS_RENDER_TARGET;
    b.after = DE_ACCESS_PRESENT;
    de_gpu_cmd_barriers(c, &b, 1);
    de_gpu_submit s = {.cmds = &c, .cmd_count = 1, .signal = g.fence, .signal_value = ++g.submitted};
    if (de_gpu_queue_submit(e->gpu, DE_QUEUE_GRAPHICS, &s) != DE_OK)
        DE_ERROR(g.log, "ios_sample: de_gpu_queue_submit failed");
    else if (de_gpu_swapchain_present(e->gpu, g.sc) != DE_OK)
        DE_ERROR(g.log, "ios_sample: de_gpu_swapchain_present failed");
}

static void start_gpu(de_engine *e) {
    if (!DE_HANDLE_VALID(e->window))
        return; /* headless: no window to draw in */
    if (e->gpu == NULL &&
        de_gpu_device_create(&(de_gpu_device_desc){.backend = de_gpu_platform_default_backend()},
                             &e->gpu) != DE_OK) {
        const de_error *err = de_error_last();
        DE_WARN(g.log, "ios_sample: no GPU device: %s", err != NULL ? err->message : "?");
        e->gpu = NULL;
        return;
    }
    const de_gpu_caps *caps = de_gpu_get_caps(e->gpu);
    de_gpu_tier_report tier;
    de_gpu_evaluate_tier(caps, &tier);
    g.clear_only = !tier.base_ok;
    DE_INFO(g.log, "ios_sample: %s on %s%s", de_gpu_backend_name(caps->backend), caps->device_name,
            g.clear_only ? ": below the Base tier, clear-only frames" : "");
    g.fence = de_gpu_fence_create(e->gpu, 0);
    de_window_size_pixels(e->window, &g.width, &g.height);
    g.sc = de_gpu_swapchain_create(e->gpu, &(de_gpu_swapchain_desc){.window = e->window});
    if (!DE_HANDLE_VALID(g.fence) || !DE_HANDLE_VALID(g.sc))
        DE_ERROR(g.log, "ios_sample: FAILED: creating the swapchain");
}

/* ---------- Frame ---------- */

static void handle_touch(de_engine *e) {
    if (e->input == NULL)
        return;
    const u32 n = de_touch_count(e->input);
    for (u32 i = 0; i < n; ++i) {
        de_touch t;
        if (de_touch_at(e->input, i, &t) && t.began)
            DE_INFO(g.log, "ios_sample: touch began at %.0f,%.0f pt", (double)t.position_pt.x,
                    (double)t.position_pt.y);
    }
    const de_gesture *gs = NULL;
    const u32 count = de_gestures(e->input, &gs);
    for (u32 i = 0; i < count; ++i) {
        if (gs[i].kind != DE_GESTURE_TAP)
            continue;
        ++g.taps;
        DE_INFO(g.log, "ios_sample: tap at %.0f,%.0f pt", (double)gs[i].position.x,
                (double)gs[i].position.y);
        if (inside(g.hud.button, gs[i].position)) {
            ++g.presses;
            atomic_fetch_add_explicit(&g.beep.start, 1u, memory_order_release);
            DE_INFO(g.log, "ios_sample: button pressed (%u): beep", g.presses);
        }
    }
}

/* `+sample.tap N`: a finger down at the button centre at frame N and up 3 frames later. */
static void inject_tap(de_engine *e) {
    const i64 at = de_cvar_int(g.cv_tap);
    if (at <= 0 || g.width_pt == 0 || g.height_pt == 0)
        return;
    const f32 x = 0.5f * (g.hud.button.x0 + g.hud.button.x1) / (f32)g.width_pt;
    const f32 y = 0.5f * (g.hud.button.y0 + g.hud.button.y1) / (f32)g.height_pt;
    if (g.frame == (u64)at) {
        if (!ios_sample_touch_inject(true, x, y)) {
            DE_WARN(g.log, "ios_sample: touch injection is not available on this platform");
            return;
        }
        DE_INFO(g.log, "ios_sample: injecting a tap at %.2f,%.2f of the window", (double)x,
                (double)y);
        g.tap_frame = (i32)at + 3;
    } else if (g.tap_frame >= 0 && g.frame == (u64)g.tap_frame) {
        (void)ios_sample_touch_inject(false, x, y);
        g.tap_frame = -1;
    }
    (void)e;
}

static void rotate(de_engine *e) {
    const i64 n = de_cvar_int(g.cv_rotate);
    if (n <= 0 || (g.frame != (u64)n && g.frame != 2u * (u64)n))
        return;
    const bool land = g.frame == (u64)n;
    DE_INFO(g.log, "ios_sample: requesting %s", land ? "landscape" : "portrait");
    if (de_window_set_orientations(e->window, land ? DE_ORIENTATIONS_LANDSCAPE
                                                   : DE_ORIENTATIONS_PORTRAIT) != DE_OK)
        DE_ERROR(g.log, "ios_sample: de_window_set_orientations failed");
}

/* The host stops calling systems while the app is in the background (DENG-886): a long gap
 * between two frames is that pause. The audio output state is logged when it changes. */
static void watch_lifecycle(de_engine *e) {
    const u64 now = de_time_now_ns();
    if (g.last_frame_ns != 0 && now - g.last_frame_ns >= SAMPLE_GAP_NS) {
        ++g.pauses;
        DE_INFO(g.log, "ios_sample: running again after a %.1f s pause (frame %llu)",
                (double)(now - g.last_frame_ns) / 1e9, (unsigned long long)g.frame);
    }
    g.last_frame_ns = now;
    if (e->audio != NULL) {
        const u32 p = de_audio_output_paused(e->audio);
        if (p != g.audio_paused)
            DE_INFO(g.log, "ios_sample: audio output paused 0x%x", p);
        g.audio_paused = p;
    }
}

static void game_update(de_system_ctx *ctx) {
    de_engine *e = (de_engine *)ctx->user;
    watch_lifecycle(e);
    if (DE_HANDLE_VALID(e->window)) {
        watch_window(e);
        rotate(e);
        inject_tap(e);
    }
    handle_touch(e);
    watch_shader(e);
#if IOS_SAMPLE_TEXTURE
    sample_texture_watch(e, SAMPLE_TIMEOUT_NS);
#endif
    draw(e);
    ++g.frame;
}

/* ---------- Game API ---------- */

static de_result game_init(de_engine *e) {
    memset(&g, 0, sizeof g);
    g.tap_frame = -1;
    g.log = de_log_register_category("game", DE_LOG_INFO);
    g.cv_rotate = de_cvar_register(&(de_cvar_desc){
        .name = "sample.rotate",
        .help = "ios_sample: landscape at this frame, portrait at twice it (0 = never)",
        .type = DE_CVAR_INT});
    g.cv_tap = de_cvar_register(&(de_cvar_desc){
        .name = "sample.tap",
        .help = "ios_sample: inject a tap on the button at this frame (iOS; 0 = never)",
        .type = DE_CVAR_INT});
    /* The renderer is not used, so the game registers the shader type itself (de_shader.h). */
    DE_TRY(de_shader_register_type(e->assets, NULL));
#if IOS_SAMPLE_TEXTURE
    DE_TRY(sample_texture_register(e, g.log));
#endif
    DE_TRY(de_asset_manifest_load(e->assets, "game:/assets.toml"));
    g.load = de_asset_load(e->assets, de_asset_id_from(SAMPLE_SHADER), 0);
    if (!DE_HANDLE_VALID(g.load))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "ios_sample: de_asset_load failed");
    g.start_ns = de_time_now_ns();
    start_gpu(e);
#if IOS_SAMPLE_TEXTURE
    sample_texture_start(e);
#endif
    start_audio(e);
    return DE_OK;
}

static void game_register_types(de_engine *e, de_type_registry *types) {
    (void)e;
    (void)types;
}

static void game_register_systems(de_engine *e, de_world *w) {
    de_system_desc sd;
    memset(&sd, 0, sizeof sd);
    sd.name = "ios_sample.update";
    sd.schedule = DE_SCHEDULE_UPDATE;
    sd.fn = game_update;
    sd.user = e;
    sd.flags = DE_SYSTEM_MAIN_THREAD;
    if (!DE_HANDLE_VALID(de_system_add(w, &sd)))
        DE_ERROR(g.log, "ios_sample: de_system_add failed");
}

static void game_shutdown(de_engine *e) {
    const bool heard = e->audio != NULL && de_audio_clock(e->audio) > 0;
#if IOS_SAMPLE_TEXTURE
    sample_texture_stop(e);
#endif
    if (e->gpu != NULL) {
        de_gpu_wait_idle(e->gpu);
        if (DE_HANDLE_VALID(g.pipe))
            de_gpu_pipeline_destroy(e->gpu, g.pipe);
        if (DE_HANDLE_VALID(g.sc))
            de_gpu_swapchain_destroy(e->gpu, g.sc);
        if (DE_HANDLE_VALID(g.fence))
            de_gpu_fence_destroy(e->gpu, g.fence);
    }
    if (e->audio != NULL) { /* the host does not destroy the audio system */
        de_audio_destroy(e->audio);
        e->audio = NULL;
    }
    if (DE_HANDLE_VALID(g.load))
        de_asset_release(e->assets, g.load);
    DE_INFO(g.log,
            "ios_sample: done (frames %llu, taps %u, presses %u, rotations %u, pauses %u, "
            "audio %s)",
            (unsigned long long)g.frame, g.taps, g.presses, g.rotations, g.pauses,
            heard ? "clock moved" : "silent");
}

static const de_game_api g_api = {
    .api_version = DE_GAME_API_VERSION,
    .name = "ios_sample",
    .init = game_init,
    .shutdown = game_shutdown,
    .register_types = game_register_types,
    .register_systems = game_register_systems,
};

DE_GAME_EXPORT const de_game_api *de_game_get_api(void);
DE_GAME_EXPORT const de_game_api *de_game_get_api(void) {
    return &g_api;
}
