/*
 * bench_table_frame.c (DENG-1167, matched in DENG-1172): the whole renderer frame of Playfoil's
 * 3D play table at 1280 x 768 (playfoil_play_table_sample_3d at Playfoil ac03f20, mid-game with
 * 4 seats): the felt (sheen), the clear-coated wood rim, about 100 cards (clear-coated faces,
 * layered glossy and metallic backs) in four seats and a centre pile, the room floor, one
 * shadow-casting key light and the studio environment at intensity 2.5, with the settings of
 * Playfoil's table scene (tf_settings: render scale 2, then 1; shadows High). At engine 4eeedad5
 * it gives lighting.deferred 3.7 ms and vis.resolve 6.5 ms at scale 1 on an M-series Mac, against
 * 4.0 ms and 7.0 ms in the game (GPU frame 13.0 against 14.2 ms).
 * DENG-1174 and DENG-1178 added the rest of the reference's content, all generated in code (no
 * binary assets): the studio environment (tf_env: a procedural studio of softboxes, the game's
 * cube format, SH9 projected from it), the material textures at the game's sizes and formats
 * (tf_tex: BC7 felt, wood and card back art, an RGBA8 back mask, RGBA8 runtime card faces),
 * two-sided cards (a face and a back per card, as the game's two submeshes), the game's
 * anisotropy 16, and stand-ins for the game's UI passes (tf_ui: panels, images, text and an
 * atlas upload at DE_HOOK_UI; 97 passes here, as in the game).
 * Not modelled: the exact game UI content and pass list (Playfoil's own overlay; tf_ui is a
 * stand-in of similar coverage), the GGX prefilter of the environment's mips (box-filtered here;
 * the cost is the same) and the game's card mesh density.
 * DENG-1203: on Metal a render pass's span used to start at its vertex stage, which can begin long
 * before the passes ahead of it end, so bench.ui.panels and bench.ui.images read 3.6-7.9 ms each
 * at scale 1 (the same value; the real cost is about 0.01-0.2 ms). It now starts at the pass's
 * fragment stage, and the passes plus the gaps add up to gpu_ms again.
 *
 * A perf note, never a gate: CTest perf.render_table_frame (labels perf;bench;render;gpu) fails
 * only when a frame fails. It prints, for the frames it times:
 *   - the frame time (start to start; the loop is GPU-bound, so this is the GPU throughput),
 *   - de_render_stats.gpu_ms and the per-pass breakdown: the passes plus the time between
 *     passes (gpu_gap_ms) add up to gpu_ms; gpu_ms plus the time between graphs (gpu_idle_ms)
 *     is gpu_frame_ms, the first graph's start to the last graph's end,
 *   - the same frame time with r.rg_gpu_timers 0 (what the timers themselves cost).
 * By hand, with the load average next to it (Metal only):
 *     uptime; build/<preset>/tests/unit/render/bench_table_frame
 * DENG-1219: BENCH_WORLD_PANELS=1 also runs perf_world_panels_metal: the same frame plus 8 real
 * DeUiWorldPanel plates (Playfoil's diegetic HUD plates), timed in interleaved pairs with one
 * render pass per panel and with the batched passes. Off by default; the numbers above are
 * unchanged.
 * DENG-1218: BENCH_CARD_FINISHES=1 gives the face-up card faces Playfoil's four card finishes
 * (glossy, matte, holo and metallic, round robin; tf_scene), which widen the material mix the
 * lighting pass covers. Off by default; the scene, the numbers and the hashes above are unchanged.
 * DENG-1372: BENCH_CONTACT_SHADOWS=1 puts Playfoil's contact-shadow quad (blended, lit black,
 * specular 0) under each card, as the play table does (tf_scene). Off by default.
 */
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "table_scene.h"

static int cmp_f64(const void *a, const void *b) {
    const f64 x = *(const f64 *)a, y = *(const f64 *)b;
    return x < y ? -1 : x > y;
}

/* Runs TF_FRAMES frames after TF_WARM and prints frame p50 / mean and the GPU mean; with
 * `breakdown`, also the last frame's passes (every one) and the gaps. */
static void tf_measure(tfx *f, const char *what, bool breakdown) {
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    f64 ms[TF_FRAMES], gpu = 0.0, sum = 0.0, wait = 0.0;
    u64 last = de_time_now_ns();
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const u64 now = de_time_now_ns();
        ms[i] = (f64)(now - last) * 1e-6;
        last = now;
        sum += ms[i];
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        wait += st->frame_wait_ms;
    }
    qsort(ms, TF_FRAMES, sizeof ms[0], cmp_f64);
    printf("perf note: %s: %u x %u, %u frames: frame p50 %.2f ms, mean %.2f ms, p95 %.2f ms; "
           "gpu mean %.2f ms; fence wait mean %.2f ms\n",
           what, g_tfb.width, g_tfb.height, TF_FRAMES, ms[TF_FRAMES / 2], sum / TF_FRAMES,
           ms[TF_FRAMES * 95 / 100], gpu / TF_FRAMES, wait / TF_FRAMES);
    if (!breakdown)
        return;
    /* DENG-1184: one indirect dispatch per material model that may have tiles. */
    printf("  vis.resolve dispatches: %u\n", de__vis_resolve_dispatches(de__views_vis(f->r)));
    const de_render_stats *st = de_renderer_stats(f->r);
    f64 passes = 0.0;
    for (u32 i = 0; i < st->pass_count; ++i) {
        passes += st->pass_gpu_ms[i];
        printf("  %-36s %7.3f ms\n", st->pass_names[i], (double)st->pass_gpu_ms[i]);
    }
    printf("  %-36s %7.3f ms\n", "(passes)", passes);
    printf("  %-36s %7.3f ms\n", "(gaps between passes)", (double)st->gpu_gap_ms);
    printf("  %-36s %7.3f ms\n", "(idle between graphs)", (double)st->gpu_idle_ms);
    printf("  %-36s %7.3f ms  (passes + gaps = %.3f ms)\n", "(gpu_ms)", (double)st->gpu_ms,
           passes + st->gpu_gap_ms);
    printf("  %-36s %7.3f ms  (gpu_ms + idle = %.3f ms)\n", "(gpu_frame_ms)",
           (double)st->gpu_frame_ms, (double)(st->gpu_ms + st->gpu_idle_ms));
}

/* DENG-1172: per-target output hashes. A view stage after the lighting slot copies the HDR
 * lighting target (and the split diffuse / specular targets, when the frame has them) into a
 * readback buffer; the offscreen output is copied after the frame. Equal FNV-1a hashes before and
 * after a lighting change mean identical output. Armed for one frame by tf_hash only. */
enum { TF_HASH_LIGHTING, TF_HASH_DIFFUSE, TF_HASH_SPECULAR, TF_HASH_TARGETS };

typedef struct tf_hash_item {
    de_rg_resource r;
    u64 off;
    u32 pitch, w, h;
    bool live;
} tf_hash_item;

static struct {
    de_gpu_device *dev;
    de_gpu_buffer rb;
    u64 rb_size;
    bool armed;
    tf_hash_item it[TF_HASH_TARGETS];
} g_th;

static u64 tf_fnv(const u8 *m, u64 off, u32 pitch, u32 row_bytes, u32 h) {
    u64 x = 1469598103934665603ull;
    for (u32 y = 0; y < h; ++y)
        for (u32 i = 0; i < row_bytes; ++i)
            x = (x ^ m[off + (u64)y * pitch + i]) * 1099511628211ull;
    return x;
}

static void tf_hash_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    (void)user;
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
        if (g_th.it[i].live)
            de_gpu_cmd_copy_texture_to_buffer(cmd, g_th.rb, g_th.it[i].off, g_th.it[i].pitch,
                                              de_rg_texture(pass, g_th.it[i].r), 0, 0);
}

static void tf_hash_stage(de__view_frame *vf, void *user) {
    (void)user;
    if (!g_th.armed)
        return;
    de__lighting_context *lc = de__lighting_frame_context(de__views_lighting(vf->renderer),
                                                          vf->view, vf->graph, vf->frame_index);
    if (lc == NULL || !lc->lit)
        return;
    const de_rg_resource src[TF_HASH_TARGETS] = {lc->target, lc->diffuse, lc->specular};
    u64 at = 0;
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i) {
        tf_hash_item *it = &g_th.it[i];
        it->live = src[i].id != 0;
        it->r = src[i];
        it->w = lc->width;
        it->h = lc->height;
        it->pitch = (lc->width * 8u + 255u) & ~255u; /* RGBA16F */
        it->off = at;
        if (it->live)
            at += (u64)it->pitch * it->h;
    }
    if (at > g_th.rb_size) {
        if (DE_HANDLE_VALID(g_th.rb))
            de_gpu_buffer_destroy(g_th.dev, g_th.rb);
        g_th.rb = de_gpu_buffer_create(g_th.dev, &(de_gpu_buffer_desc){.size = at,
                                                                       .usage = DE_USAGE_COPY_DST,
                                                                       .memory = DE_MEM_READBACK,
                                                                       .name = "bench hash"});
        g_th.rb_size = DE_HANDLE_VALID(g_th.rb) ? at : 0;
    }
    if (!DE_HANDLE_VALID(g_th.rb))
        return;
    de_rg_pass *p = de_rg_add_pass(vf->graph, "bench.hash", DE_QUEUE_GRAPHICS, tf_hash_execute, NULL);
    de_rg_pass_side_effect(p);
    for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
        if (g_th.it[i].live)
            de_rg_read(p, g_th.it[i].r, DE_ACCESS_COPY_SRC);
    de_rg_write(p, de_rg_import_buffer(vf->graph, g_th.rb, DE_ACCESS_NONE), DE_ACCESS_COPY_DST);
}

/* One more frame with the hash stage armed; prints the lighting targets' and the output's hashes. */
static void tf_hash_get(tfx *f, const char *what, u64 hashes[TF_HASH_TARGETS + 1]) {
    memset(g_th.it, 0, sizeof g_th.it);
    memset(hashes, 0, (TF_HASH_TARGETS + 1) * sizeof hashes[0]);
    g_th.armed = true;
    tf_frame(f);
    g_th.armed = false;
    de_gpu_wait_idle(f->dev);
    static const char *const names[TF_HASH_TARGETS] = {"lighting", "diffuse", "specular"};
    printf("perf note: %s output hashes:", what);
    if (DE_HANDLE_VALID(g_th.rb)) {
        const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, g_th.rb);
        for (u32 i = 0; i < TF_HASH_TARGETS; ++i)
            if (m != NULL && g_th.it[i].live) {
                hashes[i] = tf_fnv(m, g_th.it[i].off, g_th.it[i].pitch, g_th.it[i].w * 8u,
                                   g_th.it[i].h);
                printf(" %s %016llx", names[i], (unsigned long long)hashes[i]);
            }
    }
    /* The offscreen output (RGBA8, left in DE__RENDER_OFFSCREEN_FINAL_ACCESS = COPY_SRC). */
    const u32 pitch = (TF_WIDTH * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TF_HEIGHT,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench output hash"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench output hash");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    if (m != NULL) {
        hashes[TF_HASH_TARGETS] = tf_fnv(m, 0, pitch, TF_WIDTH * 4u, TF_HEIGHT);
        printf(" output %016llx", (unsigned long long)hashes[TF_HASH_TARGETS]);
    }
    printf("\n");
    de_gpu_buffer_destroy(f->dev, out);
}

static void tf_hash(tfx *f, const char *what) {
    u64 hashes[TF_HASH_TARGETS + 1];
    tf_hash_get(f, what, hashes);
}

/* Whether the last frame ran a pass called `name`. */
static bool tf_has_pass(tfx *f, const char *name) {
    const de_render_stats *st = de_renderer_stats(f->r);
    for (u32 p = 0; p < st->pass_count; ++p)
        if (strcmp(st->pass_names[p], name) == 0)
            return true;
    return false;
}

/* DENG-1219: 8 world panels, the HUD plates of Playfoil's seats: 0.36 x 0.12 m at 256 px/m,
 * translucent, depth-tested, tilted towards the seat camera, over the table. */
static void tf_world_panels(tfx *f) {
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->r, .reference_height = TF_HEIGHT,
                                         .max_nodes = 64},
                           &f->world_ui),
              DE_OK);
    de_ui_attach(f->world_ui, f->ecs);
    de_component panel = de_component_find(f->ecs, "DeUiWorldPanel");
    ASSERT_TRUE(panel.id);
    const de_quat tilt = de_quat_axis_angle((de_vec3){1, 0, 0}, 0.88f);
    for (u32 i = 0; i < 8; ++i) {
        de_entity e;
        ASSERT_EQ(de_entity_spawn_with(f->ecs, &f->world_ui->ids.node, 1, &e), DE_OK);
        *(DeUiWorldPanel *)de_entity_add(f->ecs, e, panel) = (DeUiWorldPanel){
            .size_m = {0.36f, 0.12f}, .pixels_per_meter = 256, .depth_test = true};
        *(DeUiStyle *)de_entity_add(f->ecs, e, f->world_ui->ids.style) =
            (DeUiStyle){.background = {0.08f, 0.1f, 0.14f, 0.72f}, .opacity = 1};
        DeTransform t = de_transform_identity();
        t.position = (de_dvec3){-0.95 + 0.27 * (f64)(i % 8), i & 1 ? 0.55 : -0.45, 0.2};
        t.rotation = tilt;
        *(DeTransform *)de_entity_add(f->ecs, e, f->world_ui->hierarchy.transform) = t;
    }
    for (u32 i = 0; i < 2; ++i)
        ASSERT_EQ(de_world_run_schedule(f->ecs, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
}

typedef struct tf_panel_run {
    f64 gpu, panels, gaps;
    u32 passes, draws;
} tf_panel_run;

/* TF_FRAMES frames after TF_WARM: means of gpu_ms, of the UI.WorldPanel passes and of the gaps. */
static tf_panel_run tf_measure_panels(tfx *f) {
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_panel_run run = {0};
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const de_render_stats *st = de_renderer_stats(f->r);
        run.gpu += st->gpu_ms;
        run.gaps += st->gpu_gap_ms;
        run.passes = 0;
        for (u32 p = 0; p < st->pass_count; ++p)
            if (strcmp(st->pass_names[p], "UI.WorldPanel") == 0) {
                run.panels += st->pass_gpu_ms[p];
                ++run.passes;
            }
    }
    run.gpu /= TF_FRAMES;
    run.panels /= TF_FRAMES;
    run.gaps /= TF_FRAMES;
    run.draws = de_ui_get_render_stats(f->world_ui).draw_calls;
    return run;
}

TEST_F(table_frame, perf_world_panels_metal, tfx) {
    const char *on = getenv("BENCH_WORLD_PANELS");
    if (!on || strcmp(on, "1") != 0)
        SKIP("BENCH_WORLD_PANELS=1 not set");
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tf_world_panels(f);
    tf_settings(f, 1.0f);
    enum { PAIRS = 7 };
    f64 gpu[2][PAIRS], panels[2][PAIRS], gaps[2][PAIRS];
    u32 passes[2] = {0, 0}, draws[2] = {0, 0};
    for (u32 k = 0; k < PAIRS; ++k)
        for (u32 j = 0; j < 2; ++j) {
            const u32 mode = (k & 1) ? 1u - j : j; /* 0 one pass per panel, 1 batched */
            ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, mode == 0));
            const tf_panel_run run = tf_measure_panels(f);
            gpu[mode][k] = run.gpu;
            panels[mode][k] = run.panels;
            gaps[mode][k] = run.gaps;
            passes[mode] = run.passes;
            draws[mode] = run.draws;
        }
    static const char *const name[2] = {"one pass per panel", "batched"};
    for (u32 mode = 0; mode < 2; ++mode) {
        qsort(gpu[mode], PAIRS, sizeof(f64), cmp_f64);
        qsort(panels[mode], PAIRS, sizeof(f64), cmp_f64);
        qsort(gaps[mode], PAIRS, sizeof(f64), cmp_f64);
        printf("perf note: 8 world panels, scale 1, %s: %u UI.WorldPanel passes, %u draws; "
               "medians of %u runs: gpu %.3f ms, UI.WorldPanel %.3f ms, gaps %.3f ms\n",
               name[mode], passes[mode], draws[mode], PAIRS, gpu[mode][PAIRS / 2],
               panels[mode][PAIRS / 2], gaps[mode][PAIRS / 2]);
    }
    for (u32 mode = 0; mode < 2; ++mode) {
        ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, mode == 0));
        tf_frame(f);
        tf_hash(f, name[mode]); /* twice: a steady hash makes the two modes comparable */
        tf_hash(f, name[mode]);
    }
    ASSERT_TRUE(de_ui__world_set_unbatched(f->world_ui, false));
    EXPECT_EQ(draws[0], 8u);
    EXPECT_EQ(draws[1], 8u);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* ---- DENG-1276: GPU baseline matrix ----------------------------------------------------------
 * BENCH_BASELINE=1 runs ONE configuration (perf_baseline_metal) and prints a "BASELINE" line and
 * one "BASELINE.pass" line per pass (mean ms over TF_FRAMES). Knobs, all optional:
 *   BENCH_W, BENCH_H (output size, default 1280 x 768), BENCH_SCALE (render_scale, 2), BENCH_MSAA,
 *   BENCH_FIF (frames in flight, 2), BENCH_PIPELINED (r.pipelined, 0), BENCH_CARDS (100),
 *   BENCH_LIGHTS (extra point lights, 0), BENCH_FILL_LIGHTS (unshadowed fill directionals, 0..2), BENCH_SET ("key=int,..." over the render settings:
 *   tier, shadows, ao, reflections, gi, volumetrics, sss, upscaler, aa, rt_shadows, aniso),
 *   BENCH_CVARS ("name=value,..." engine cvars, for example r.rt.restir_di=1), BENCH_NOENV (1: no
 *   environment), BENCH_SET also takes disabled_passes (DE_RENDER_PASS_OFF_* mask) and
 *   render_path (DE_RENDER_PATH_*, DENG-1311).
 * Without BENCH_BASELINE the test skips, and perf_1280x768_metal skips when it is set. */
static u32 tfb_u32(const char *name, u32 def) {
    const char *v = getenv(name);
    return v && *v ? (u32)strtoul(v, NULL, 10) : def;
}

static bool tfb_on(void) {
    const char *v = getenv("BENCH_BASELINE");
    return v != NULL && strcmp(v, "1") == 0;
}

static void tfb_apply_set(de_render_settings *s, const char *list) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = 0;
        const int v = atoi(eq + 1);
        if (!strcmp(tok, "tier")) s->tier = (de_tier)v;
        else if (!strcmp(tok, "shadows")) s->shadows = (de_quality)v;
        else if (!strcmp(tok, "ao")) s->ao = (de_quality)v;
        else if (!strcmp(tok, "reflections")) s->reflections = (de_quality)v;
        else if (!strcmp(tok, "gi")) s->gi = (de_quality)v;
        else if (!strcmp(tok, "volumetrics")) s->volumetrics = (de_quality)v;
        else if (!strcmp(tok, "sss")) s->sss = (de_quality)v;
        else if (!strcmp(tok, "upscaler")) s->upscaler = (de_upscaler)v;
        else if (!strcmp(tok, "aa")) s->aa = (de_antialias)v;
        else if (!strcmp(tok, "rt_shadows")) s->rt_shadows = v != 0;
        else if (!strcmp(tok, "aniso")) s->max_anisotropy = (f32)v;
        else if (!strcmp(tok, "disabled_passes")) s->disabled_passes = (u32)v;
        else if (!strcmp(tok, "render_path")) s->render_path = (de_render_path)v;
        else if (!strcmp(tok, "simple")) *s = de_render_settings_preset_simple();
    }
}

static void tfb_apply_cvars(const char *list) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = 0;
        (void)de_cvar_set(de_cvar_find(tok), eq + 1);
    }
}

/* DENG-1280: BENCH_DYNRES_MS=16.6 runs the table scene with the dynamic-resolution controller on
 * (BENCH_W, BENCH_H, BENCH_SCALE (1) and BENCH_DYNRES_MIN (0.5) as above) for BENCH_DYNRES_FRAMES
 * frames (240) and prints "DYNRES frame= scale= gpu_ms=" every 10th frame and a "DYNRES summary"
 * line over the last 60: the scale range, and the GPU frame time p50 and p95 (ms). */
TEST_F(table_frame, perf_dynres_metal, tfx) {
    const char *tg = getenv("BENCH_DYNRES_MS");
    if (!tg || !*tg)
        SKIP("BENCH_DYNRES_MS not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = 0u;
    g_tfb.fif = 2u;
    g_tfb.extra_lights = 0u;
    g_tfb.fill_lights = 0u;
    g_tfb.pipelined = false;
    const char *sc = getenv("BENCH_SCALE");
    g_tfb.scale = sc && *sc ? (f32)atof(sc) : 1.0f;
    tf_open(f, DE_GPU_METAL);
    de_render_settings st = de_renderer_get_settings(f->r);
    st.dynamic_res_target_ms = (f32)atof(tg);
    const char *mn = getenv("BENCH_DYNRES_MIN");
    if (mn && *mn)
        st.dynamic_res_min_scale = (f32)atof(mn);
    de_renderer_set_settings(f->r, &st);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    const u32 frames = tfb_u32("BENCH_DYNRES_FRAMES", 240u);
    static f64 gpu[4096];
    static f32 scl[4096];
    const u32 n = frames < 4096u ? frames : 4096u;
    for (u32 i = 0; i < n; ++i) {
        tf_frame(f);
        const de_render_stats *rs = de_renderer_stats(f->r);
        gpu[i] = rs->gpu_ms;
        scl[i] = rs->dynamic_res_scale;
        if (i % 10u == 0u)
            printf("DYNRES frame=%u scale=%.4f gpu_ms=%.2f\n", i, (double)scl[i], gpu[i]);
    }
    const u32 tail = n < 60u ? n : 60u;
    f64 v[60];
    f32 lo = scl[n - 1], hi = scl[n - 1];
    for (u32 i = 0; i < tail; ++i) {
        v[i] = gpu[n - tail + i];
        if (scl[n - tail + i] < lo)
            lo = scl[n - tail + i];
        if (scl[n - tail + i] > hi)
            hi = scl[n - tail + i];
    }
    qsort(v, tail, sizeof v[0], cmp_f64);
    printf("DYNRES summary out=%ux%u target=%.1f scale_last60=[%.4f,%.4f] gpu_p50=%.2f gpu_p95=%.2f\n",
           g_tfb.width, g_tfb.height, atof(tg), (double)lo, (double)hi, v[tail / 2],
           v[(tail * 95u) / 100u]);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* DENG-1291 / DENG-1293: idle cost of the table scene. BENCH_IDLE=1 renders the scene still for
 * BENCH_IDLE_FRAMES frames (120) and prints the GPU ms per second and the scene upload bytes per
 * frame, first with the view running ("IDLE running"), then, when the renderer has render on
 * demand, with it on and the view paused ("IDLE paused"). Each line: gpu_ms_per_s= and
 * upload_bytes_per_frame= over the frames after the warm-up. */
static void tf_idle_run(tfx *f, const char *what, u32 frames) {
    f64 gpu = 0.0, up = 0.0;
    const u64 t0 = de_time_now_ns();
    for (u32 i = 0; i < frames; ++i) {
        tf_frame(f);
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        up += (f64)st->gpu_scene_upload_bytes;
    }
    const f64 secs = (f64)(de_time_now_ns() - t0) * 1e-9;
    printf("IDLE %s: frames=%u wall_s=%.2f gpu_ms_per_s=%.2f upload_bytes_per_frame=%.1f\n", what,
           frames, secs, gpu / secs, up / frames);
}

TEST_F(table_frame, perf_idle_metal, tfx) {
    if (tfb_u32("BENCH_IDLE", 0u) == 0u)
        SKIP("BENCH_IDLE=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = 0u;
    g_tfb.fif = 2u;
    g_tfb.extra_lights = 0u;
    g_tfb.fill_lights = 0u;
    g_tfb.pipelined = false;
    g_tfb.scale = 1.0f;
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    const u32 frames = tfb_u32("BENCH_IDLE_FRAMES", 120u);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_idle_run(f, "running", frames);
    /* Render on demand, view paused: one frame composites the pause, then nothing is drawn. */
    de_renderer_set_render_on_demand(f->r, true);
    de_view_set_paused(f->r, de_renderer_main_view(f->r), true);
    tf_frame(f);
    tf_frame(f);
    tf_idle_run(f, "paused", frames);
    printf("IDLE frames_skipped=%llu\n", (unsigned long long)de_renderer_stats(f->r)->frames_skipped);
    /* Resume: the frame renders again. */
    de_view_set_paused(f->r, de_renderer_main_view(f->r), false);
    tf_frame(f);
    ASSERT_TRUE(!de_renderer_stats(f->r)->frame_skipped);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

#define TFB_PASSES_MAX 256u
TEST_F(table_frame, perf_baseline_metal, tfx) {
    if (!tfb_on())
        SKIP("BENCH_BASELINE=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", TF_WIDTH);
    g_tfb.height = tfb_u32("BENCH_H", TF_HEIGHT);
    g_tfb.cards = tfb_u32("BENCH_CARDS", TF_CARDS);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 0u);
    g_tfb.fif = tfb_u32("BENCH_FIF", 2u);
    g_tfb.extra_lights = tfb_u32("BENCH_LIGHTS", 0u);
    g_tfb.fill_lights = tfb_u32("BENCH_FILL_LIGHTS", 0u);
    g_tfb.pipelined = tfb_u32("BENCH_PIPELINED", 0u) != 0u;
    const char *sc = getenv("BENCH_SCALE");
    g_tfb.scale = sc && *sc ? (f32)atof(sc) : 2.0f;
    tf_open(f, DE_GPU_METAL);
    if (getenv("BENCH_CVARS"))
        tfb_apply_cvars(getenv("BENCH_CVARS"));
    if (getenv("BENCH_SET")) {
        de_render_settings s = de_renderer_get_settings(f->r);
        tfb_apply_set(&s, getenv("BENCH_SET"));
        de_renderer_set_settings(f->r, &s);
    }
    tf_scene(f);
    if (tfb_u32("BENCH_NOENV", 0u) == 0u) /* BENCH_NOENV=1: no environment (no IBL lookups) */
        tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    static char names[TFB_PASSES_MAX][64];
    static f64 sum_ms[TFB_PASSES_MAX], min_ms[TFB_PASSES_MAX];
    u32 n = 0;
    static f64 gpu_ms[TF_FRAMES]; /* sorted for the p95 the DENG-1311 budget is stated in */
    f64 ms[TF_FRAMES], gpu = 0.0, total = 0.0, wait = 0.0, rec = 0.0, idle = 0.0, gap = 0.0;
    u64 last = de_time_now_ns();
    for (u32 i = 0; i < TF_FRAMES; ++i) {
        tf_frame(f);
        const u64 now = de_time_now_ns();
        ms[i] = (f64)(now - last) * 1e-6;
        last = now;
        total += ms[i];
        const de_render_stats *st = de_renderer_stats(f->r);
        gpu += st->gpu_ms;
        gpu_ms[i] = st->gpu_ms;
        wait += st->frame_wait_ms;
        rec += st->cpu_record_ms;
        idle += st->gpu_idle_ms;
        gap += st->gpu_gap_ms;
        for (u32 p = 0; p < st->pass_count; ++p) {
            u32 k = 0;
            while (k < n && strcmp(names[k], st->pass_names[p]) != 0)
                ++k;
            if (k == n && n < TFB_PASSES_MAX) {
                snprintf(names[n], sizeof names[0], "%s", st->pass_names[p]);
                sum_ms[n] = 0.0;
                min_ms[n++] = 1e9;
            }
            if (k < n) {
                sum_ms[k] += (f64)st->pass_gpu_ms[p];
                /* DENG-1338: the minimum is the least contended sample when other apps share the GPU. */
                if ((f64)st->pass_gpu_ms[p] < min_ms[k])
                    min_ms[k] = (f64)st->pass_gpu_ms[p];
            }
        }
    }
    qsort(ms, TF_FRAMES, sizeof ms[0], cmp_f64);
    qsort(gpu_ms, TF_FRAMES, sizeof gpu_ms[0], cmp_f64);
    const u32 w = g_tfb.width, h = g_tfb.height;
    printf("BASELINE out=%ux%u scale=%.2f msaa_req=%u msaa_used=%u fif=%u pipelined=%u cards=%u "
           "lights=%u set=\"%s\" cvars=\"%s\" frame_p50=%.2f frame_mean=%.2f gpu_mean=%.2f "
           "gpu_p95=%.2f gpu_min=%.2f gap=%.2f idle=%.2f wait=%.2f record=%.2f passes=%u\n",
           w, h, (double)g_tfb.scale, g_tfb.msaa, de_renderer_msaa_samples(f->r), g_tfb.fif,
           g_tfb.pipelined, g_tfb.cards, 1u + g_tfb.extra_lights,
           getenv("BENCH_SET") ? getenv("BENCH_SET") : "",
           getenv("BENCH_CVARS") ? getenv("BENCH_CVARS") : "", ms[TF_FRAMES / 2],
           total / TF_FRAMES, gpu / TF_FRAMES, gpu_ms[(TF_FRAMES * 95u) / 100u], gpu_ms[0],
           gap / TF_FRAMES, idle / TF_FRAMES, wait / TF_FRAMES, rec / TF_FRAMES, n);
    for (u32 k = 0; k < n; ++k)
        printf("BASELINE.pass %-40s %.3f min=%.3f\n", names[k], sum_ms[k] / TF_FRAMES, min_ms[k]);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

/* DENG-1279: the table has clearcoat faces and sheen felt, so the resolve writes the pixels'
 * material slots and lighting reads the slots' compact records (r.lighting.material_slots 1, the
 * default). The lighting targets and the output must hash the same as with the vis-ID walk
 * (r.lighting.material_slots 0). Not a perf run: it needs no BENCH_ knob and skips on its own
 * where Metal is missing (tf_open). */
TEST_F(table_frame, material_slots_identical_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    /* Contact shadows jitter with the frame index: without shadows two frames hash the same. */
    de_render_settings st = de_renderer_get_settings(f->r);
    st.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &st);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    u64 on[TF_HASH_TARGETS + 1], off[TF_HASH_TARGETS + 1];
    tf_hash_get(f, "material slots on", on);
    tf_hash_get(f, "material slots on", on);
    EXPECT_TRUE(tf_has_pass(f, "lighting.material_records"));
    ASSERT_EQ(de_cvar_set(de_cvar_find("r.lighting.material_slots"), "0"), DE_OK);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    tf_hash_get(f, "material slots off", off);
    tf_hash_get(f, "material slots off", off);
    EXPECT_FALSE(tf_has_pass(f, "lighting.material_records"));
    EXPECT_NE(on[TF_HASH_LIGHTING], 0u);
    for (u32 i = 0; i < TF_HASH_TARGETS + 1; ++i)
        EXPECT_EQ(on[i], off[i]);
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* DENG-1311: the offscreen output (RGBA8, TF_WIDTH x TF_HEIGHT) read back into `dst`, packed. */
static void tf_read_output(tfx *f, u8 *dst) {
    const u32 pitch = (TF_WIDTH * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TF_HEIGHT,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench output read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench output read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < TF_HEIGHT; ++y)
        memcpy(dst + (u64)y * TF_WIDTH * 4u, m + (u64)y * pitch, TF_WIDTH * 4u);
    de_gpu_buffer_destroy(f->dev, out);
}

/* BENCH_FWD_DUMP=<dir>: the golden's two outputs as <dir>/<what>.ppm, to look at a failure. */
static void tf_dump_ppm(const char *what, const u8 *rgba) {
    const char *dir = getenv("BENCH_FWD_DUMP");
    if (dir == NULL || *dir == 0)
        return;
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", dir, what);
    FILE *fp = fopen(path, "wb");
    if (fp == NULL)
        return;
    fprintf(fp, "P6\n%u %u\n255\n", TF_WIDTH, TF_HEIGHT);
    for (u32 i = 0; i < TF_WIDTH * TF_HEIGHT; ++i)
        fwrite(rgba + i * 4u, 1, 3, fp);
    fclose(fp);
}

static void tf_set_path(tfx *f, de_render_path path) {
    de_render_settings st = de_renderer_get_settings(f->r);
    st.render_path = path;
    de_renderer_set_settings(f->r, &st);
}

/* DENG-1311: the forward path's golden against the deferred path. The forward frame is
 * deterministic (two frames hash the same), runs forward.opaque and none of the visibility-buffer
 * resolve, and its output stays close to the deferred output: the two paths share materials,
 * lights, shadows, sky, transparents and post, and differ only where the forward path drops
 * effects (contact shadows, SSS, the full material models) and in rasterisation details. */
TEST_F(table_frame, forward_matches_deferred_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    /* Contact shadows jitter with the frame index: without shadows two frames hash the same. */
    de_render_settings st = de_renderer_get_settings(f->r);
    st.shadows = DE_QUALITY_OFF;
    de_renderer_set_settings(f->r, &st);
    static u8 deferred[TF_WIDTH * TF_HEIGHT * 4u], forward[TF_WIDTH * TF_HEIGHT * 4u];
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    tf_read_output(f, deferred);
    tf_set_path(f, DE_RENDER_PATH_FORWARD);
    EXPECT_EQ(de_renderer_get_settings(f->r).render_path, DE_RENDER_PATH_FORWARD);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    u64 a[TF_HASH_TARGETS + 1], b[TF_HASH_TARGETS + 1];
    tf_hash_get(f, "forward", a);
    tf_hash_get(f, "forward", b);
    EXPECT_TRUE(tf_has_pass(f, "forward.opaque"));
    EXPECT_TRUE(tf_has_pass(f, "forward.depth"));
    EXPECT_FALSE(tf_has_pass(f, "vis.resolve"));
    EXPECT_NE(a[TF_HASH_LIGHTING], 0u);
    for (u32 i = 0; i < TF_HASH_TARGETS + 1; ++i)
        EXPECT_EQ(a[i], b[i]);
    tf_read_output(f, forward);
    tf_dump_ppm("forward", forward);
    tf_dump_ppm("deferred", deferred);
    /* Mean absolute difference per channel (RGB, 0..255) and the share of pixels off by more
     * than 24 in any channel: the golden's tolerance. */
    u64 sum = 0, far = 0;
    for (u32 i = 0; i < TF_WIDTH * TF_HEIGHT; ++i) {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c) {
            const int d = (int)forward[i * 4u + c] - (int)deferred[i * 4u + c];
            const u32 ad = (u32)(d < 0 ? -d : d);
            sum += ad;
            worst = ad > worst ? ad : worst;
        }
        far += worst > 24u;
    }
    const f64 mean = (f64)sum / (3.0 * TF_WIDTH * TF_HEIGHT);
    const f64 share = (f64)far / (f64)(TF_WIDTH * TF_HEIGHT);
    printf("perf note: forward vs deferred output: mean abs diff %.3f / 255, %.4f of pixels off "
           "by more than 24\n",
           mean, share);
    EXPECT_TRUE(mean < TF_FWD_MEAN_MAX);
    EXPECT_TRUE(share < TF_FWD_FAR_MAX);
    /* Back to deferred: the view's graph goes back to the visibility buffer. The stats lag the
     * submitted frame by the frames in flight, so run a few frames before looking. */
    tf_set_path(f, DE_RENDER_PATH_DEFERRED);
    for (u32 i = 0; i < 4; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    EXPECT_FALSE(tf_has_pass(f, "forward.opaque"));
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* DENG-1344: the view depth (vis.depth) after the opaque passes, read back by a view stage at the
 * start of the transparent slot. Sky, fog, transparents, world panels, shadows and post all read
 * it, so a corrupt depth drops them out. */
static struct {
    de_gpu_device *dev;
    de_gpu_buffer rb;
    u64 rb_size;
    bool armed, live;
    de_rg_resource r;
    u32 pitch, w, h;
} g_td;

static void tf_depth_execute(de_gpu_cmd *cmd, const de_rg_pass *pass, void *user) {
    (void)user;
    de_gpu_cmd_copy_texture_to_buffer(cmd, g_td.rb, 0, g_td.pitch, de_rg_texture(pass, g_td.r), 0,
                                      0);
}

static void tf_depth_stage(de__view_frame *vf, void *user) {
    (void)user;
    if (!g_td.armed)
        return;
    de__vis_context *vc = de__vis_frame_context(de__views_vis(vf->renderer), vf->view, vf->graph,
                                                vf->frame_index);
    if (vc == NULL || vc->depth.id == 0)
        return;
    g_td.r = vc->depth;
    g_td.w = vc->depth_width;
    g_td.h = vc->depth_height;
    g_td.pitch = (g_td.w * 4u + 255u) & ~255u; /* D32 */
    const u64 size = (u64)g_td.pitch * g_td.h;
    if (size > g_td.rb_size) {
        if (DE_HANDLE_VALID(g_td.rb))
            de_gpu_buffer_destroy(g_td.dev, g_td.rb);
        g_td.rb = de_gpu_buffer_create(g_td.dev, &(de_gpu_buffer_desc){.size = size,
                                                                       .usage = DE_USAGE_COPY_DST,
                                                                       .memory = DE_MEM_READBACK,
                                                                       .name = "bench depth"});
        g_td.rb_size = DE_HANDLE_VALID(g_td.rb) ? size : 0;
    }
    if (!DE_HANDLE_VALID(g_td.rb))
        return;
    de_rg_pass *p =
        de_rg_add_pass(vf->graph, "bench.depth", DE_QUEUE_GRAPHICS, tf_depth_execute, NULL);
    de_rg_pass_side_effect(p);
    de_rg_read(p, g_td.r, DE_ACCESS_COPY_SRC);
    de_rg_write(p, de_rg_import_buffer(vf->graph, g_td.rb, DE_ACCESS_NONE), DE_ACCESS_COPY_DST);
    g_td.live = true;
}

/* One more frame with the depth stage armed; copies the depth into `out` (w * h floats). */
static void tf_depth_get(tfx *f, f32 *out, u32 *w, u32 *h) {
    g_td.live = false;
    g_td.armed = true;
    tf_frame(f);
    g_td.armed = false;
    de_gpu_wait_idle(f->dev);
    *w = *h = 0;
    ASSERT_TRUE(g_td.live);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, g_td.rb);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < g_td.h; ++y)
        memcpy(out + (u64)y * g_td.w, m + (u64)y * g_td.pitch, g_td.w * 4u);
    *w = g_td.w;
    *h = g_td.h;
}

/* DENG-1344: forward at MSAA 4 resolves its MSAA depth into vis.depth (DENG-1336) instead of
 * drawing a single-sample depth prepass. The resolved depth must match the deferred path's depth
 * (the same scene: cards, chips, felt, world panels, shadows on) everywhere but at silhouettes,
 * where the max-of-samples resolve and the single-sample raster legitimately differ. Before the
 * fix the MSAA depth shared heap bytes with post.tonemap (render-graph aliasing), and the
 * stale bytes came through the resolve as NaN or wrong depth in the top rows of vis.depth, so
 * world panels, cards and shadows dropped out there. */
TEST_F(table_frame, forward_depth_resolve_matches_deferred_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    g_tfb.width = TF_WIDTH;
    g_tfb.height = TF_HEIGHT;
    g_tfb.msaa = 4u;
    g_tfb.fif = 2u;
    g_tfb.scale = 1.0f;
    g_tfb.pipelined = false;
    tf_open(f, DE_GPU_METAL);
    if (f->r->msaa_samples < 4u) {
        g_tfb.msaa = 0u;
        g_tfb.scale = 2.0f;
        SKIP("MSAA 4 not available");
    }
    const bool resolve = de_gpu_get_caps(f->dev)->depth_resolve;
    g_td.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.depth",
                                      tf_depth_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tf_world_panels(f);
    de_render_settings st = de_renderer_get_settings(f->r);
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    st.dynamic_res_target_ms = 0;
    de_renderer_set_settings(f->r, &st);
    static f32 deferred[TF_WIDTH * TF_HEIGHT], forward[TF_WIDTH * TF_HEIGHT];
    u32 dw = 0, dh = 0, fw = 0, fh = 0;
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "vis.resolve"));
    tf_depth_get(f, deferred, &dw, &dh);
    tf_set_path(f, DE_RENDER_PATH_FORWARD);
    for (u32 i = 0; i < TF_WARM; ++i)
        tf_frame(f);
    EXPECT_TRUE(tf_has_pass(f, "forward.opaque"));
    EXPECT_TRUE(tf_has_pass(f, "forward.depth_msaa"));
    EXPECT_EQ(tf_has_pass(f, "forward.depth"), !resolve);
    /* Several frames: a race or a stale alias shows in some frames only. */
    u64 worst_bad = 0, worst_holes = 0;
    for (u32 run = 0; run < 4u; ++run) {
        tf_depth_get(f, forward, &fw, &fh);
        ASSERT_EQ(fw, dw);
        ASSERT_EQ(fh, dh);
        ASSERT_TRUE(dw > 0 && dw <= TF_WIDTH && dh <= TF_HEIGHT);
        /* bad: differs by more than 2 % of the deferred depth (reverse-Z, 0 = far). holes: the
         * deferred depth has geometry and the forward depth reads far, or the other way round. */
        u64 bad = 0, holes = 0, geo = 0;
        for (u32 i = 0; i < dw * dh; ++i) {
            const f32 a = deferred[i], b = forward[i];
            const f32 d = a > b ? a - b : b - a;
            const f32 m = a > b ? a : b;
            geo += a > 0.0f;
            const bool nan = a != a || b != b;
            bad += nan || d > 0.02f * m + 1e-6f;
            holes += nan || (a > 0.0f) != (b > 0.0f);
        }
        const f64 n = (f64)dw * dh;
        printf("perf note: forward msaa4 depth (%s) vs deferred, frame %u: %.4f of pixels off, "
               "%.4f holes, geometry %.3f\n",
               resolve ? "resolve" : "prepass", run, (f64)bad / n, (f64)holes / n, (f64)geo / n);
        EXPECT_TRUE(geo > dw * dh / 4u);
        worst_bad = bad > worst_bad ? bad : worst_bad;
        worst_holes = holes > worst_holes ? holes : worst_holes;
    }
    /* Silhouettes only: well under 1 % of a 1280 x 768 frame. Blocky corruption is tens of %. */
    EXPECT_TRUE((f64)worst_bad < 0.01 * dw * dh);
    EXPECT_TRUE((f64)worst_holes < 0.005 * dw * dh);
    tf_set_path(f, DE_RENDER_PATH_DEFERRED);
    de__view_unregister_stage(f->r, tf_depth_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    de_gpu_wait_idle(f->dev);
    if (DE_HANDLE_VALID(g_td.rb))
        de_gpu_buffer_destroy(f->dev, g_td.rb);
    memset(&g_td, 0, sizeof g_td);
    g_tfb.msaa = 0u;
    g_tfb.scale = 2.0f;
}

/* DENG-1311: BENCH_FORWARD=1 measures the forward path against the deferred path in one process,
 * alternating them (A B, B A, ...) so load on a shared machine hits both alike. Output size
 * BENCH_W x BENCH_H (default 2560 x 1600), render scale 1, BENCH_MSAA samples (default 4).
 * Prints one RESULT line per path: the median over the runs of each run's GPU p95. */
/* Per-pass GPU time summed over a path's measured frames, for the top-5 breakdown. */
typedef struct tf_pass_sum {
    u32 count;
    char name[128][48]; /* above the deferred frame's 93 passes */
    f64 ms[128];
} tf_pass_sum;

static void tf_pass_add(tf_pass_sum *t, const de_render_stats *st) {
    for (u32 p = 0; p < st->pass_count; ++p) {
        u32 i = 0;
        while (i < t->count && strcmp(t->name[i], st->pass_names[p]) != 0)
            ++i;
        if (i == t->count) {
            if (t->count == 128u)
                continue;
            snprintf(t->name[i], sizeof t->name[i], "%s", st->pass_names[p]);
            t->ms[i] = 0.0;
            ++t->count;
        }
        t->ms[i] += st->pass_gpu_ms[p];
    }
}

static void tf_pass_top(const char *path, const tf_pass_sum *t, f64 frames, f64 gap, u32 passes,
                        u64 skipped) {
    bool used[128] = {false};
    /* BENCH_PASSES_TOP: how many passes to list (default 5; a large value lists them all). */
    const u32 top = tfb_u32("BENCH_PASSES_TOP", 5u);
    printf("PASSES path=%s passes=%u gap=%.2f skipped=%llu top%u:", path, passes, gap / frames,
           (unsigned long long)skipped, top);
    for (u32 k = 0; k < top && k < t->count; ++k) {
        u32 best = 0;
        f64 v = -1.0;
        for (u32 i = 0; i < t->count; ++i)
            if (!used[i] && t->ms[i] > v) {
                v = t->ms[i];
                best = i;
            }
        used[best] = true;
        printf(" %s=%.2f", t->name[best], v / frames);
    }
    printf("\n");
}

TEST_F(table_frame, perf_forward_metal, tfx) {
    const char *on = getenv("BENCH_FORWARD");
    if (!on || strcmp(on, "1") != 0)
        SKIP("BENCH_FORWARD=1 not set");
    g_tfb.width = tfb_u32("BENCH_W", 2560u);
    g_tfb.height = tfb_u32("BENCH_H", 1600u);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 4u);
    g_tfb.scale = 1.0f;
    tf_open(f, DE_GPU_METAL);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    enum { RUNS_MAX = 7 };
    /* BENCH_RUNS (1 to 7, default 7): fewer runs for a quick look; the RESULT is their median. */
    u32 RUNS = tfb_u32("BENCH_RUNS", RUNS_MAX);
    RUNS = RUNS < 1u ? 1u : RUNS > RUNS_MAX ? RUNS_MAX : RUNS;
    static f64 gpu[TF_FRAMES];
    f64 p95[2][RUNS_MAX], p50[2][RUNS_MAX], main_ms[2][RUNS_MAX];
    static const char *const main_pass[2] = {"lighting.deferred", "forward.opaque"};
    static tf_pass_sum sums[2];
    memset(sums, 0, sizeof sums);
    f64 gap[2] = {0.0, 0.0};
    u32 passes[2] = {0u, 0u};
    const u64 skipped0 = de_renderer_stats(f->r)->frames_skipped;
    for (u32 k = 0; k < RUNS; ++k)
        for (u32 j = 0; j < 2; ++j) {
            const u32 mode = (k & 1) ? 1u - j : j;
            tf_set_path(f, (de_render_path)mode);
            for (u32 i = 0; i < TF_WARM; ++i)
                tf_frame(f);
            main_ms[mode][k] = 0.0;
            for (u32 i = 0; i < TF_FRAMES; ++i) {
                tf_frame(f);
                const de_render_stats *st = de_renderer_stats(f->r);
                gpu[i] = st->gpu_ms;
                tf_pass_add(&sums[mode], st);
                gap[mode] += st->gpu_gap_ms;
                passes[mode] = st->pass_count;
                for (u32 p = 0; p < st->pass_count; ++p)
                    if (strcmp(st->pass_names[p], main_pass[mode]) == 0)
                        main_ms[mode][k] += st->pass_gpu_ms[p] / (f64)TF_FRAMES;
            }
            qsort(gpu, TF_FRAMES, sizeof gpu[0], cmp_f64);
            p95[mode][k] = gpu[(TF_FRAMES * 95u) / 100u];
            p50[mode][k] = gpu[TF_FRAMES / 2u];
        }
    static const char *const name[2] = {"deferred", "forward"};
    for (u32 mode = 0; mode < 2; ++mode) {
        qsort(p95[mode], RUNS, sizeof(f64), cmp_f64);
        qsort(p50[mode], RUNS, sizeof(f64), cmp_f64);
        qsort(main_ms[mode], RUNS, sizeof(f64), cmp_f64);
        printf("RESULT path=%s out=%ux%u scale=1 msaa=%u gpu_p95=%.2f gpu_p50=%.2f %s=%.2f "
               "(medians of %u alternating runs of %u frames)\n",
               name[mode], g_tfb.width, g_tfb.height, de_renderer_msaa_samples(f->r),
               p95[mode][RUNS / 2], p50[mode][RUNS / 2], main_pass[mode], main_ms[mode][RUNS / 2],
               RUNS, TF_FRAMES);
        tf_pass_top(name[mode], &sums[mode], (f64)(RUNS * TF_FRAMES), gap[mode], passes[mode],
                    de_renderer_stats(f->r)->frames_skipped - skipped0);
    }
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
}

TEST_F(table_frame, perf_1280x768_metal, tfx) {
    if (tfb_on())
        SKIP("BENCH_BASELINE=1: see perf_baseline_metal");
    tf_open(f, DE_GPU_METAL);
    if (tf_card_finishes())
        printf("perf note: BENCH_CARD_FINISHES=1: face-up cards glossy, matte, holo and metallic "
               "(DENG-1218); the hashes below are not the default ones\n");
    g_th.dev = f->dev;
    ASSERT_EQ(de__view_register_stage(f->r, DE__VIEW_SLOT_TRANSPARENT, -1000000, "bench.hash",
                                      tf_hash_stage, NULL),
              DE_OK);
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tf_measure(f, "table, scale 2, timers on", true);
    tf_hash(f, "table, scale 2");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 2, timers off", false);
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "1");
    tf_settings(f, 1.0f);
    tf_measure(f, "table, scale 1, timers on", true);
    tf_hash(f, "table, scale 1");
    (void)de_cvar_set(de_cvar_find("r.rg_gpu_timers"), "0");
    tf_measure(f, "table, scale 1, timers off", false);
    de__view_unregister_stage(f->r, tf_hash_stage, NULL);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    if (DE_HANDLE_VALID(g_th.rb)) {
        de_gpu_wait_idle(f->dev);
        de_gpu_buffer_destroy(f->dev, g_th.rb);
    }
    memset(&g_th, 0, sizeof g_th);
}

/* ---- DENG-1316: the card-table benchmark report (acceptance harness of DENG-1314) ----------------
 * The same table as above, configured as Playfoil runs it: the simple preset
 * (de_render_settings_preset_simple), r.render_path=forward set before the renderer is created
 * (as game.toml [cvars] does), render scale 1, no upscaler, MSAA 4x, 52 cards, 24 chips, one
 * shadow-casting directional light and the de_ui-style HUD of tf_ui. Three scripted workloads,
 * each with a warm-up then a sample (3 s and 10 s; BENCH_WARM_S, BENCH_SAMPLE_S):
 *   deck-browse    all 52 cards on the table, the camera sweeping over it
 *   table-deal     16 cards flying from the deck to the seats, looping
 *   close-up-tilt  one card filling the frame, the camera tilting over it
 * Cards a workload does not show are parked below the floor (culled), so "cards" is what is drawn.
 * Output (BENCH_REPORT=<dir>; default off): <dir>/benchmark.txt in the format of the Bevy port's
 * verification/final-benchmark/benchmark.txt, plus CPU, GPU and interval percentile lines;
 * <dir>/frames.csv (every sampled frame); <dir>/<workload>.png (the last sampled frame). The
 * offscreen target has no swapchain: "present interval" is the start-to-start frame interval and
 * the present mode reads "offscreen". BENCH_STARTUP=<file> appends the lines of
 * tools/diagnostics/startup_bench.sh (the host's startup trace, DENG-1322) to the header, and
 * tools/diagnostics/card_table_bench.sh runs both. BENCH_REPORT_SMOKE=1 is the 1 s CTest smoke:
 * 0.3 s warm-up, 1 s sample, checks the files exist and that every workload drew frames.
 * Load above about 8 makes the numbers UNVERIFIED (the header says so). */
#define TFR_FRAMES_MAX 40000u

typedef struct tfr_frame {
    f32 interval_ms, cpu_ms, gpu_ms;
} tfr_frame;

typedef struct tfr_stats {
    u32 frames, over_16, over_20;
    f64 p50, p95, p99, worst;
} tfr_stats;

static f64 tfr_env_f(const char *name, f64 def) {
    const char *v = getenv(name);
    return v && *v ? atof(v) : def;
}

static f64 tfr_load(void) {
    f64 l[3] = {0, 0, 0};
    return getloadavg(l, 1) >= 1 ? l[0] : -1.0;
}

static tfr_stats tfr_pct(const f32 *v, u32 n, f64 *scratch, f32 over_a, f32 over_b) {
    tfr_stats s = {.frames = n};
    if (n == 0u)
        return s;
    for (u32 i = 0; i < n; ++i) {
        scratch[i] = (f64)v[i];
        s.over_16 += v[i] > over_a;
        s.over_20 += v[i] > over_b;
    }
    qsort(scratch, n, sizeof scratch[0], cmp_f64);
    s.p50 = scratch[n / 2u];
    s.p95 = scratch[(u64)n * 95u / 100u];
    s.p99 = scratch[(u64)n * 99u / 100u];
    s.worst = scratch[n - 1u];
    return s;
}

/* The offscreen target as tightly packed RGBA8 (w * h * 4 bytes, malloc'd); NULL on failure. */
static u8 *tfr_read(tfx *f) {
    const u32 w = g_tfb.width, h = g_tfb.height, pitch = (w * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * h,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "bench report read"});
    if (!DE_HANDLE_VALID(out))
        return NULL;
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "bench report read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    if (de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                            &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}) != DE_OK) {
        de_gpu_buffer_destroy(f->dev, out);
        return NULL;
    }
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    u8 *px = m != NULL ? (u8 *)malloc((size_t)w * h * 4u) : NULL;
    if (px != NULL)
        for (u32 y = 0; y < h; ++y)
            memcpy(px + (size_t)y * w * 4u, m + (size_t)y * pitch, (size_t)w * 4u);
    de_gpu_buffer_destroy(f->dev, out);
    return px;
}

/* DENG-1375: a still of workload `w` at script time `t` that does not depend on how many frames
 * were drawn before. The shadow filters (PCSS rotation, contact-shadow jitter) are seeded with
 * `frame_index & 1023`, so the frames are drawn until the next frame index is a multiple of 1024
 * (at least 16, so the history holds only this pose), then eight settle frames run with the same
 * index sequence every time. Same binary, same script time: same bytes. */
static void tfr_still(tfx *f, u32 w, f64 t) {
    u32 n = 0;
    do {
        tfr_script(f, w, t);
        tf_frame(f);
        ++n;
    } while (n < 16u || (f->r->frame_index & 1023u) != 0u);
    for (u32 k = 0; k < 8u; ++k) {
        tfr_script(f, w, t);
        tf_frame(f);
    }
}

static void tfr_png(tfx *f, const char *dir, const char *name) {
    const u32 w = g_tfb.width, h = g_tfb.height;
    u8 *px = tfr_read(f);
    ASSERT_TRUE(px != NULL);
    de_image_png png;
    ASSERT_EQ(de_image_encode_png(px, w, h, DE_IMAGE_PIXELS_RGBA8, NULL, &png), DE_OK);
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    FILE *fp = fopen(path, "wb");
    ASSERT_TRUE(fp != NULL);
    EXPECT_EQ(fwrite(png.data, 1, (size_t)png.size, fp), (size_t)png.size);
    fclose(fp);
    free(px);
    de_image_png_free(&png);
}

static tfr_frame g_tfr_fr[TFR_COUNT][TFR_FRAMES_MAX];
static u32 g_tfr_n[TFR_COUNT];

/* DENG-1375: a still capture is deterministic: the same script time gives the same bytes after
 * different amounts of other work (so at different frame indices), for all three views. */
TEST_F(table_frame, still_deterministic_metal, tfx) {
    g_tfb.width = 640u;
    g_tfb.height = 400u;
    g_tfb.cards = 52u;
    g_tfb.chips = 24u;
    g_tfb.msaa = 4u;
    g_tfb.fif = 2u;
    g_tfb.extra_lights = 0u;
    g_tfb.fill_lights = 0u;
    g_tfb.pipelined = false;
    g_tfb.scale = 1.0f;
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path", (char *)"forward"};
    (void)de_cvar_apply_args(3, cv_args);
    tf_open(f, DE_GPU_METAL);
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    de_renderer_set_settings(f->r, &st);
    /* High shadow quality: the PCSS rotation and contact-shadow jitter are frame-index seeded. */
    (void)de_cvar_set(de_cvar_find("r.shadow_quality"), "high");
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tfr_home_read(f);
    const f64 still = 1.7;
    const size_t bytes = (size_t)g_tfb.width * g_tfb.height * 4u;
    for (u32 w = 0; w < TFR_COUNT; ++w) {
        tfr_show(f, g_tfr_cards[w], w != TFR_CLOSE);
        for (u32 i = 0; i < 5u + 7u * w; ++i) { /* some other work first, odd frame counts */
            tfr_script(f, w, 0.31 * (f64)i);
            tf_frame(f);
        }
        tfr_still(f, w, still);
        u8 *a = tfr_read(f);
        ASSERT_TRUE(a != NULL);
        for (u32 i = 0; i < 37u + 11u * w; ++i) {
            tfr_script(f, w, still + 0.5 + 0.13 * (f64)i);
            tf_frame(f);
        }
        tfr_still(f, w, still);
        u8 *b = tfr_read(f);
        ASSERT_TRUE(b != NULL);
        u32 diff = 0, worst = 0;
        for (size_t i = 0; i < bytes; ++i) {
            const u32 d = a[i] > b[i] ? a[i] - b[i] : b[i] - a[i];
            diff += d != 0u;
            worst = d > worst ? d : worst;
        }
        printf("still %s: %u bytes differ, worst %u/255\n", g_tfr_name[w], diff, worst);
        EXPECT_EQ(diff, 0u);
        free(a);
        free(b);
    }
}

TEST_F(table_frame, report_card_table_metal, tfx) {
    const char *dir = getenv("BENCH_REPORT");
    if (!dir || !*dir)
        SKIP("BENCH_REPORT=<dir> not set");
    /* DENG-1348: opt-in: the gate runs only with DE_PERF_GATE=1 in the caller's environment. */
    if (tfr_env_f("BENCH_GATE_P95_MS", 0.0) > 0.0 &&
        !(getenv("DE_PERF_GATE") && strcmp(getenv("DE_PERF_GATE"), "1") == 0))
        SKIP("BENCH_GATE_P95_MS: set DE_PERF_GATE=1 to run the GPU p95 gate");
    const bool smoke = getenv("BENCH_REPORT_SMOKE") && *getenv("BENCH_REPORT_SMOKE") == '1';
    const f64 warm_s = tfr_env_f("BENCH_WARM_S", smoke ? 0.3 : 3.0);
    const f64 sample_s = tfr_env_f("BENCH_SAMPLE_S", smoke ? 1.0 : 10.0);
    g_tfb.width = tfb_u32("BENCH_W", 1280u);
    g_tfb.height = tfb_u32("BENCH_H", 800u);
    /* DENG-1348: BENCH_CARDS, BENCH_CHIPS and BENCH_LIGHTS (extra point lights) size the table;
     * the defaults are the DENG-1316 report's. */
    g_tfb.cards = tfb_u32("BENCH_CARDS", 52u);
    g_tfb.chips = tfb_u32("BENCH_CHIPS", 24u);
    g_tfb.msaa = tfb_u32("BENCH_MSAA", 4u);
    g_tfb.fif = 2u;
    g_tfb.extra_lights = tfb_u32("BENCH_LIGHTS", 0u);
    g_tfb.fill_lights = tfb_u32("BENCH_FILL_LIGHTS", 0u);
    g_tfb.pipelined = false;
    g_tfb.scale = 1.0f;
    /* r.render_path=forward from the start, as game.toml [cvars] sets it for Playfoil. */
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path", (char *)"forward"};
    (void)de_cvar_apply_args(3, cv_args);
    const u64 t_start = de_time_now_ns();
    tf_open(f, DE_GPU_METAL);
    /* The simple preset; tf_open's Playfoil-table settings are replaced, the create-time path stays. */
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    de_renderer_set_settings(f->r, &st);
    if (getenv("BENCH_CVARS")) /* DENG-1348: engine cvars, as perf_render takes them */
        tfb_apply_cvars(getenv("BENCH_CVARS"));
    tf_scene(f);
    tf_env(f);
    tf_ui(f, TF_TEX_FACE0, TF_TEX_BACK, TF_TEX_FELT);
    tfr_home_read(f);
    tfr_script(f, TFR_DECK, 0.0);
    tf_frame(f);
    const f64 startup_ms = (f64)(de_time_now_ns() - t_start) * 1e-6;
    st = de_renderer_get_settings(f->r);
    EXPECT_EQ((u32)st.render_path, (u32)DE_RENDER_PATH_FORWARD);
    /* r->msaa_samples, not de_renderer_msaa_samples: a forward-at-create renderer has no vis buffer
     * to ask, and the forward pass draws with r->msaa_samples. */
    EXPECT_EQ(f->r->msaa_samples, g_tfb.msaa);
    const f64 load = tfr_load();
    f64 *scratch = (f64 *)malloc(sizeof(f64) * TFR_FRAMES_MAX);
    ASSERT_TRUE(scratch != NULL);
    tfr_stats iv[TFR_COUNT], cpu[TFR_COUNT], gpu[TFR_COUNT];
    /* DENG-1348: the per-pass GPU breakdown of each workload. */
    static tf_pass_sum psum[TFR_COUNT];
    memset(psum, 0, sizeof psum);
    char png_dir[512];
    snprintf(png_dir, sizeof png_dir, "%s", dir);
    for (u32 w = 0; w < TFR_COUNT; ++w) {
        tfr_show(f, g_tfr_cards[w], w != TFR_CLOSE);
        f64 t0 = (f64)de_time_now_ns() * 1e-9, now = t0;
        while (now - t0 < warm_s) {
            tfr_script(f, w, now - t0);
            tf_frame(f);
            now = (f64)de_time_now_ns() * 1e-9;
        }
        t0 = now;
        u64 last = de_time_now_ns();
        g_tfr_n[w] = 0;
        while (now - t0 < sample_s && g_tfr_n[w] < TFR_FRAMES_MAX) {
            tfr_script(f, w, now - t0);
            tf_frame(f);
            const u64 n = de_time_now_ns();
            const de_render_stats *rs = de_renderer_stats(f->r);
            tf_pass_add(&psum[w], rs);
            g_tfr_fr[w][g_tfr_n[w]++] = (tfr_frame){(f32)((f64)(n - last) * 1e-6),
                                                    rs->cpu_record_ms, rs->gpu_ms};
            last = n;
            now = (f64)n * 1e-9;
        }
        ASSERT_TRUE(g_tfr_n[w] > 0u);
        /* DENG-1348: BENCH_STILL_S=<s> captures the workload at script time s (after the sample,
         * eight frames to settle the history), so two builds' captures compare pixel for pixel. */
        if (getenv("BENCH_STILL_S") != NULL) {
            const f64 still = atof(getenv("BENCH_STILL_S"));
            tfr_still(f, w, still);
        }
        tfr_png(f, png_dir, g_tfr_name[w]);
        f32 *v = (f32 *)malloc(sizeof(f32) * g_tfr_n[w]);
        ASSERT_TRUE(v != NULL);
        for (u32 k = 0; k < 3u; ++k) {
            for (u32 i = 0; i < g_tfr_n[w]; ++i)
                v[i] = k == 0u ? g_tfr_fr[w][i].interval_ms
                       : k == 1u ? g_tfr_fr[w][i].cpu_ms
                                 : g_tfr_fr[w][i].gpu_ms;
            const tfr_stats s = tfr_pct(v, g_tfr_n[w], scratch, 16.67f, 20.0f);
            if (k == 0u)
                iv[w] = s;
            else if (k == 1u)
                cpu[w] = s;
            else
                gpu[w] = s;
        }
        free(v);
    }
    free(scratch);
    char path[600];
    snprintf(path, sizeof path, "%s/benchmark.txt", dir);
    FILE *fp = fopen(path, "w");
    ASSERT_TRUE(fp != NULL);
    const de_gpu_caps *caps = de_gpu_get_caps(f->dev);
    fprintf(fp, "DEngine card-table bench | %s (Metal) | %u logical x %u logical | %u x %u drawable "
                "| scale %.2f | offscreen (no swapchain) | no display rate | %.0f ms startup "
                "(device, renderer, scene, first frame) | path forward, simple preset, MSAA %ux, "
                "no upscaler, skip_splash%s\n",
            caps->device_name, g_tfb.width, g_tfb.height, g_tfb.width, g_tfb.height,
            (double)g_tfb.scale, startup_ms, f->r->msaa_samples,
            load >= 8.0 ? " | UNVERIFIED (load average >= 8)" : "");
    const char *sf = getenv("BENCH_STARTUP");
    if (sf && *sf) {
        FILE *in = fopen(sf, "r");
        char line[1024];
        while (in && fgets(line, sizeof line, in))
            fprintf(fp, "startup: %s", line[strlen(line) - 1] == '\n' ? line : strcat(line, "\n"));
        if (in)
            fclose(in);
    }
    fprintf(fp, "\nWarm-up %.4g s, sample %.4g s per workload. Frame intervals are start to start "
                "of the frame loop (offscreen, GPU-bound); no presentation.\n",
            warm_s, sample_s);
    for (u32 w = 0; w < TFR_COUNT; ++w) {
        const f64 fps = iv[w].frames ? 1000.0 / (f64)(sample_s * 1000.0 / iv[w].frames) : 0.0;
        fprintf(fp, "%s: %u frames, %u peak rendered cards, %.1f FPS, p50 %.2f ms, p95 %.2f ms, "
                    "p99 %.2f ms, worst %.2f ms, >16.67 ms %u, >20 ms %u\n",
                g_tfr_name[w], iv[w].frames, g_tfr_cards[w], fps, iv[w].p50, iv[w].p95, iv[w].p99,
                iv[w].worst, iv[w].over_16, iv[w].over_20);
        fprintf(fp, "  cpu (render record): p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, worst %.2f ms\n",
                cpu[w].p50, cpu[w].p95, cpu[w].p99, cpu[w].worst);
        fprintf(fp, "  gpu: p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, worst %.2f ms, >16.67 ms %u, "
                    ">20 ms %u\n",
                gpu[w].p50, gpu[w].p95, gpu[w].p99, gpu[w].worst, gpu[w].over_16, gpu[w].over_20);
        fprintf(fp, "  passes (mean ms):");
        for (u32 i = 0; i < psum[w].count; ++i)
            if (psum[w].ms[i] / (f64)g_tfr_n[w] >= 0.05)
                fprintf(fp, " %s=%.2f", psum[w].name[i], psum[w].ms[i] / (f64)g_tfr_n[w]);
        fprintf(fp, "\n");
        printf("REPORT workload=%s %ux%u cards=%u chips=%u lights=%u load=%.2f gpu_p50=%.2f "
               "gpu_p95=%.2f\n",
               g_tfr_name[w], g_tfb.width, g_tfb.height, g_tfb.cards, g_tfb.chips,
               1u + g_tfb.extra_lights, load, gpu[w].p50, gpu[w].p95);
        tf_pass_top(g_tfr_name[w], &psum[w], (f64)g_tfr_n[w], 0.0, psum[w].count, 0u);
    }
    fclose(fp);
    snprintf(path, sizeof path, "%s/frames.csv", dir);
    fp = fopen(path, "w");
    ASSERT_TRUE(fp != NULL);
    fprintf(fp, "workload,frame_ms,cpu_ms,gpu_ms,visible_mesh_cards\n");
    for (u32 w = 0; w < TFR_COUNT; ++w)
        for (u32 i = 0; i < g_tfr_n[w]; ++i)
            fprintf(fp, "%s,%.3f,%.3f,%.3f,%u\n", g_tfr_name[w], (double)g_tfr_fr[w][i].interval_ms,
                    (double)g_tfr_fr[w][i].cpu_ms, (double)g_tfr_fr[w][i].gpu_ms, g_tfr_cards[w]);
    fclose(fp);
    printf("perf note: card-table report written to %s (startup %.0f ms, load %.1f)\n", dir,
           startup_ms, load);
    ASSERT_EQ(de_render_remove_hook(f->r, DE_HOOK_UI, tf_ui_hook, f), DE_OK);
    /* DENG-1348: the opt-in gate. With BENCH_GATE_P95_MS set, a workload whose GPU p95 is above it
     * fails; at a load average of 8 or more the gate cannot be trusted and the test skips. */
    const f64 gate = tfr_env_f("BENCH_GATE_P95_MS", 0.0);
    if (gate > 0.0) {
        if (load >= 8.0)
            SKIP("BENCH_GATE_P95_MS: load average >= 8, UNVERIFIED");
        for (u32 w = 0; w < TFR_COUNT; ++w) {
            if (gpu[w].p95 > gate)
                printf("GATE FAIL workload=%s gpu_p95=%.2f > %.2f ms\n", g_tfr_name[w], gpu[w].p95,
                       gate);
            EXPECT_TRUE(gpu[w].p95 <= gate);
        }
    }
}

/* ---- DENG-1320: a stack of near-coplanar cards keeps a stable draw order ------------------------
 * 20 unlit opaque cards (0.3 m, each its own colour) lie in a stack 0.05 mm apart (or coplanar),
 * rotated about the vertical, under a camera 0.5 m above that moves a little every frame, in the
 * forward path (the simple preset, scale 1, no upscaler) at MSAA 1 and 4. DeMeshRenderer.sort_key
 * (here the instance's sort_key array) decides which card shows on top where cards overlap:
 *   A: the keys run against the heights (the lowest card has the highest key, two keys apart:
 *      the bias of a key step, 2^-13 of the distance, is 0.06 mm here, more than the 0.05 mm gap),
 *   B: every card at the same height, a key per card.
 * Over 120 frames of each, every sample point away from a card edge shows the card with the
 * highest key among those covering it (compared to that card drawn alone), and two static frames
 * are byte-identical. Metal only, as the rest of this file. */
#define TFS_CARDS  20u
#define TFS_W      320u
#define TFS_H      240u
#define TFS_FRAMES 120u
#define TFS_HALF   0.15f
#define TFS_MARGIN 0.006f
#define TFS_HEIGHT 0.5f
#define TFS_FOV    0.9f

static void tfs_card_pose(u32 i, f32 *cx, f32 *cy, f32 *yaw) {
    *cx = 0.012f * cosf((f32)i * 1.3f);
    *cy = 0.012f * sinf((f32)i * 1.3f);
    *yaw = (f32)i * 0.31f;
}

static void tfs_place(tfx *f, u32 i, f32 z, i16 key, bool present) {
    f32 cx, cy, yaw;
    tfs_card_pose(i, &cx, &cy, &yaw);
    const de_affine xf = present ? trs((de_vec3){cx, cy, z}, (de_vec3){0, 0, 1}, yaw, 1.0f)
                                 : at(100.0f + (f32)i, 100.0f, 0.0f);
    tfr_move(f, i, xf);
    f->scene.f.instances.sort_key[i] = key;
}

static void tfs_camera(tfx *f, f32 ex, f32 ey, f32 ez) {
    const de_vec3 eye = {ex, ey, ez};
    const de_mat4 view = de_m4_look_at(eye, (de_vec3){ex, ey, 0.0f}, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

static void tfs_read(tfx *f, u8 *dst) {
    const u32 pitch = (TFS_W * 4u + 255u) & ~255u;
    de_gpu_buffer out = de_gpu_buffer_create(
        f->dev, &(de_gpu_buffer_desc){.size = (u64)pitch * TFS_H,
                                      .usage = DE_USAGE_COPY_DST,
                                      .memory = DE_MEM_READBACK,
                                      .name = "card stack read"});
    ASSERT_TRUE(DE_HANDLE_VALID(out));
    de_gpu_cmd *cmd = de_gpu_cmd_begin(f->dev, DE_QUEUE_GRAPHICS, "card stack read");
    de_gpu_cmd_copy_texture_to_buffer(cmd, out, 0, pitch, f->r->offscreen, 0, 0);
    ASSERT_EQ(de_gpu_queue_submit(f->dev, DE_QUEUE_GRAPHICS,
                                  &(de_gpu_submit){.cmds = &cmd, .cmd_count = 1}),
              DE_OK);
    de_gpu_wait_idle(f->dev);
    const u8 *m = (const u8 *)de_gpu_buffer_map(f->dev, out);
    ASSERT_TRUE(m != NULL);
    for (u32 y = 0; y < TFS_H; ++y)
        memcpy(dst + (u64)y * TFS_W * 4u, m + (u64)y * pitch, TFS_W * 4u);
    de_gpu_buffer_destroy(f->dev, out);
}

/* Checks one frame at camera (ex, ey): each sample point away from every card edge shows the card
 * with the highest key among those covering it. Returns the number of points checked. */
static u32 tfs_check(const u8 *img, const u32 ref[TFS_CARDS], const i16 key[TFS_CARDS], f32 ex,
                     f32 ey, u32 *bad) {
    const f32 hh = TFS_HEIGHT * tanf(TFS_FOV * 0.5f);
    u32 checked = 0;
    for (i32 gy = -8; gy <= 8; ++gy)
        for (i32 gx = -8; gx <= 8; ++gx) {
            const f32 x = 0.02f * (f32)gx, y = 0.02f * (f32)gy;
            i32 top = -1;
            bool ambiguous = false;
            for (u32 i = 0; i < TFS_CARDS; ++i) {
                f32 cx, cy, yaw;
                tfs_card_pose(i, &cx, &cy, &yaw);
                const f32 c = cosf(yaw), s = sinf(yaw);
                const f32 lx = c * (x - cx) + s * (y - cy), ly = -s * (x - cx) + c * (y - cy);
                const f32 inside = TFS_HALF - fmaxf(fabsf(lx), fabsf(ly));
                if (fabsf(inside) < TFS_MARGIN)
                    ambiguous = true;
                if (inside > 0 && (top < 0 || key[i] > key[top]))
                    top = (i32)i;
            }
            if (ambiguous || top < 0)
                continue;
            const f32 px = (f32)TFS_W * 0.5f + (x - ex) / hh * ((f32)TFS_H * 0.5f);
            const f32 py = (f32)TFS_H * 0.5f - (y - ey) / hh * ((f32)TFS_H * 0.5f);
            if (px < 2 || py < 2 || px > (f32)TFS_W - 3 || py > (f32)TFS_H - 3)
                continue;
            const u8 *p = img + ((u64)(u32)py * TFS_W + (u32)px) * 4u;
            u32 got;
            memcpy(&got, p, 4);
            checked++;
            if (got != ref[top] && (*bad)++ < 4u)
                printf("point %.2f,%.2f: got %08x want %08x (card %d)\n", (double)x, (double)y,
                       got, ref[top], top);
        }
    return checked;
}

/* The renderer, the 20 cards (parked at the origin) and the camera, forward path, scale 1. */
static void tfs_open_path(tfx *f, u32 msaa, bool deferred) {
    g_tfb.width = TFS_W;
    g_tfb.height = TFS_H;
    g_tfb.msaa = msaa;
    g_tfb.fif = 2u;
    g_tfb.scale = 1.0f;
    g_tfb.pipelined = false;
    char *cv_args[] = {(char *)"bench", (char *)"+r.render_path",
                       (char *)(deferred ? "deferred" : "forward")};
    (void)de_cvar_apply_args(3, cv_args);
    tf_open(f, DE_GPU_METAL);
    de_render_settings st = de_render_settings_preset_simple();
    st.render_path = deferred ? DE_RENDER_PATH_DEFERRED : DE_RENDER_PATH_FORWARD;
    st.render_scale = 1.0f;
    st.upscaler = DE_UPSCALE_NONE;
    st.dynamic_res_target_ms = 0;
    de_renderer_set_settings(f->r, &st);
    world_init(&f->scene, TFS_CARDS + 4u);
    f->scene_live = true;
    const u32 quad = tf_mesh_plane(f, 1, 1, 0.3f);
    for (u32 i = 0; i < TFS_CARDS; ++i) {
        const u32 m = material_add(0.5f, 0.5f, 0.0f, 0.5f);
        g_mat[m - 1].standard.base_color = (de_vec4){0.15f + 0.04f * (f32)i, 0.9f - 0.04f * (f32)i,
                                                     0.2f + 0.05f * (f32)((i * 7u) % 10u), 1.0f};
        g_mat[m - 1].standard.unlit = true;
        g_mat[m - 1].standard.double_sided = true;
        world_set(&f->scene, i, quad, at(0, 0, 0), m);
    }
    f->camera = (de__rw_view){
        .entity = 100, .camera = {.near_z = 0.05f, .fov_y = TFS_FOV, .exposure_ev100 = 0.0f}};
    tfs_camera(f, 0, 0, TFS_HEIGHT);
    f->scene.f.views = &f->camera;
    f->scene.f.view_count = 1;
    EXPECT_EQ(f->r->msaa_samples, msaa);
}

static void tfs_open(tfx *f, u32 msaa) {
    tfs_open_path(f, msaa, false);
}

/* DENG-1345: the same stack on the deferred (vis-buffer) path; `deferred` picks it. */
static void tfs_run(tfx *f, u32 msaa, bool deferred) {
    tfs_open_path(f, msaa, deferred);

    static u8 img[TFS_W * TFS_H * 4u], img2[TFS_W * TFS_H * 4u];
    u32 ref[TFS_CARDS];
    i16 key[TFS_CARDS];
    /* Each card drawn alone gives its colour. */
    for (u32 c = 0; c < TFS_CARDS; ++c) {
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, 0, i == c);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        memcpy(&ref[c], img + ((u64)(TFS_H / 2u) * TFS_W + TFS_W / 2u) * 4u, 4);
        for (u32 k = 0; k < c; ++k)
            ASSERT_TRUE(ref[k] != ref[c]); /* every card is told apart */
    }
    for (u32 scenario = 0; scenario < 2u; ++scenario) {
        u32 checked = 0, bad = 0;
        for (u32 i = 0; i < TFS_CARDS; ++i) {
            key[i] = scenario == 0u ? (i16)(2u * (TFS_CARDS - 1u - i)) : (i16)i;
            tfs_place(f, i, scenario == 0u ? 0.00005f * (f32)i : 0.0f, key[i], true);
        }
        for (u32 n = 0; n < TFS_FRAMES; ++n) {
            const f32 t = (f32)n;
            const f32 ex = 0.01f * sinf(t * 0.37f), ey = 0.01f * cosf(t * 0.53f);
            tfs_camera(f, ex, ey, TFS_HEIGHT + 0.004f * sinf(t * 0.2f));
            tf_frame(f);
            tfs_read(f, img);
            checked += tfs_check(img, ref, key, ex, ey, &bad);
        }
        printf("card stack %s, MSAA %u: %u points over %u frames, %u wrong\n",
               scenario == 0u ? "A (keys against heights)" : "B (coplanar)", msaa, checked,
               TFS_FRAMES, bad);
        EXPECT_GT(checked, TFS_FRAMES * 50u);
        EXPECT_EQ(bad, 0u);
        /* Static: two identical frames match exactly. */
        tfs_camera(f, 0.004f, -0.003f, TFS_HEIGHT);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        tf_frame(f);
        tfs_read(f, img2);
        EXPECT_EQ(memcmp(img, img2, sizeof img), 0);
    }
    (void)de_cvar_set(de_cvar_find("r.render_path"), "deferred");
}

TEST_F(table_frame, forward_card_stack_order_msaa1_metal, tfx) {
    tfs_run(f, 1u, false);
}

TEST_F(table_frame, forward_card_stack_order_msaa4_metal, tfx) {
    tfs_run(f, 4u, false);
}

TEST_F(table_frame, forward_card_stack_order_deferred_msaa1_metal, tfx) {
    tfs_run(f, 1u, true);
}

TEST_F(table_frame, forward_card_stack_order_deferred_msaa4_metal, tfx) {
    tfs_run(f, 4u, true);
}

/* ---- DENG-1346: a world panel keyed above a keyed card stack stays on top ----------------------
 * The stack of scenario B (coplanar, key = card index, 0..19) with a small opaque DeUiWorldPanel
 * 0.5 mm above it. With key 0 the cards' depth bias (key x 2^-13 of the distance, 1.2 mm for key
 * 19 at 0.5 m) puts them over the panel; with DeUiWorldPanel.sort_key 40 the panel shows over the
 * whole stack. The camera looks at the panel at pitch 0, 30 and 60 degrees. The reference is the
 * panel alone under the same camera: the sample points inside the panel match it exactly, and two
 * static frames are byte-identical. Metal only, as the rest of this file. */
static void tfs_pitch_camera(tfx *f, f32 pitch) {
    const de_vec3 eye = {0.0f, -TFS_HEIGHT * sinf(pitch), TFS_HEIGHT * cosf(pitch)};
    const de_mat4 view = de_m4_look_at(eye, (de_vec3){0, 0, 0}, (de_vec3){0, 1, 0});
    const de_mat4 inv = de_m4_inverse_affine(&view);
    f->camera.transform = de_affine_from_m4(&inv);
    f->camera.offset = eye;
    de_mat3 rot;
    memcpy(rot.m, f->camera.transform.m, sizeof rot.m);
    f->camera.rotation = de_quat_from_m3(&rot);
}

static de_entity tfs_panel(tfx *f, i16 key) {
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.renderer = f->r, .reference_height = TFS_H,
                                         .max_nodes = 16},
                           &f->world_ui),
              (de_result)DE_OK);
    de_ui_attach(f->world_ui, f->ecs);
    de_entity e = {0};
    ASSERT_EQ(de_entity_spawn_with(f->ecs, &f->world_ui->ids.node, 1, &e), DE_OK);
    *(DeUiWorldPanel *)de_entity_add(f->ecs, e, de_component_find(f->ecs, "DeUiWorldPanel")) =
        (DeUiWorldPanel){.size_m = {0.08f, 0.08f},
                         .pixels_per_meter = 256,
                         .depth_test = true,
                         .sort_key = key};
    *(DeUiStyle *)de_entity_add(f->ecs, e, f->world_ui->ids.style) =
        (DeUiStyle){.background = {1.0f, 0.0f, 1.0f, 1.0f}, .opacity = 1};
    DeTransform t = de_transform_identity();
    t.position = (de_dvec3){0, 0, 0.0005};
    *(DeTransform *)de_entity_add(f->ecs, e, f->world_ui->hierarchy.transform) = t;
    for (u32 i = 0; i < 2; ++i)
        ASSERT_EQ(de_world_run_schedule(f->ecs, DE_SCHEDULE_POST_UPDATE, 1.f / 60, 0), DE_OK);
    return e;
}

#define TFS_PANEL_PTS 9u
static void tfs_panel_points(const u8 *img, u32 out[TFS_PANEL_PTS]) {
    u32 n = 0;
    for (i32 dy = -1; dy <= 1; ++dy)
        for (i32 dx = -1; dx <= 1; ++dx)
            memcpy(&out[n++], img + (((i64)TFS_H / 2 + 6 * dy) * TFS_W + (i64)TFS_W / 2 + 6 * dx) * 4,
                   4);
}

static u32 tfs_panel_scenario(tfx *f, i16 key, const f32 pitch[3], bool expect_on_top) {
    static u8 img[TFS_W * TFS_H * 4u], img2[TFS_W * TFS_H * 4u];
    u32 wrong = 0;
    for (u32 pi = 0; pi < 3u; ++pi) {
        tfs_pitch_camera(f, pitch[pi]);
        /* The panel alone. */
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, (i16)i, false);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        u32 ref[TFS_PANEL_PTS], got[TFS_PANEL_PTS];
        tfs_panel_points(img, ref);
        /* The stack under it. */
        for (u32 i = 0; i < TFS_CARDS; ++i)
            tfs_place(f, i, 0.0f, (i16)i, true);
        tf_frame(f);
        tf_frame(f);
        tfs_read(f, img);
        tfs_panel_points(img, got);
        for (u32 k = 0; k < TFS_PANEL_PTS; ++k)
            wrong += got[k] != ref[k];
        tf_frame(f);
        tfs_read(f, img2);
        EXPECT_EQ(memcmp(img, img2, sizeof img), 0);
    }
    printf("panel key %d over the stack: %u of %u points are not the panel\n", (int)key, wrong,
           3u * TFS_PANEL_PTS);
    if (expect_on_top)
        EXPECT_EQ(wrong, 0u);
    return wrong;
}

static void tfs_panel_run(tfx *f, i16 key, bool expect_on_top) {
    tfs_open(f, 1u);
    (void)tfs_panel(f, key);
    const f32 pitch[3] = {0.0f, 0.5236f, 1.0472f};
    const u32 wrong = tfs_panel_scenario(f, key, pitch, expect_on_top);
    if (!expect_on_top) /* the control: without a key the cards do win, so the test can fail */
        EXPECT_TRUE(wrong > 0u);
    (void)de_cvar_set(de_cvar_find("r.render_path"), "deferred");
}

TEST_F(table_frame, forward_panel_key_over_card_stack_metal, tfx) {
    tfs_panel_run(f, 40, true);
}

TEST_F(table_frame, forward_panel_without_key_loses_to_card_stack_metal, tfx) {
    tfs_panel_run(f, 0, false);
}
