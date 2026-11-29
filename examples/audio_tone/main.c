/* audio_tone: a 440 Hz tone through de_audio, with the app lifecycle wired in (DENG-892).
 *
 *   audio_tone [--seconds N] [--backend default|null] [--category ambient|solo|playback]
 *              [--mix] [--background-audio] [--headless] [--interrupt]
 *
 * It plays a sine tone with de_audio_play_procedural and prints the audio clock, the underruns
 * and de_audio_output_paused() twice a second. The app lifecycle reaches the audio system the
 * way a game should wire it: de_platform_set_app_event_callback() forwards every lifecycle event
 * to de_audio_app_event() at the moment the OS sends it, so the output stops before iOS
 * suspends the app (the engine's host does the same for games, in src/host/loop.c).
 *
 * iOS and iPadOS: an app bundle (audio_tone.app) for tools/ios/audio_smoke.sh. --interrupt posts
 * a fake AVAudioSessionInterruptionNotification (began after 2 s, ended after 3 s; ios_fake.m),
 * because the simulator cannot ring. The "audio:" log lines show the session, the RemoteIO
 * stream and the pauses; "audio_tone: done" ends a run that had no error.
 *
 * Exit status: 0 done, 1 failure, 2 usage.
 */
#include <dengine/de_audio.h>
#include <dengine/de_base.h>
#include <dengine/de_platform.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define TONE_IOS 1
void tone_post_fake_interruption(int began); /* ios_fake.m */
#else
#define TONE_IOS 0
#endif

#define TONE_RATE      48000u
#define TONE_HZ        440.0
#define TONE_GAIN      0.2f
#define REPORT_NS      (500ull * 1000000ull)
#define LOOP_SLEEP_NS  (10ull * 1000000ull)
#define PI_D           3.14159265358979323846

typedef struct options {
    u32 seconds; /* 0 = until quit */
    de_audio_backend backend;
    de_audio_session_desc session;
    bool headless, interrupt;
} options;

typedef struct tone {
    double phase; /* audio thread only */
} tone;

typedef struct app {
    options o;
    de_audio *audio;
    u32 errors;
} app;

static void gen_tone(f32 *out, u32 frames, u32 channels, void *user) {
    tone *t = user;
    const double step = 2.0 * PI_D * TONE_HZ / (double)TONE_RATE;
    for (u32 i = 0; i < frames; ++i) {
        const f32 v = TONE_GAIN * (f32)sin(t->phase);
        t->phase += step;
        if (t->phase >= 2.0 * PI_D)
            t->phase -= 2.0 * PI_D;
        for (u32 c = 0; c < channels; ++c)
            out[i * channels + c] = v;
    }
}

/* The OS lifecycle, on the main thread, before the OS may suspend the app. */
static bool on_app_event(const de_app_event *ev, void *user) {
    app *a = user;
    de_audio_app_event(a->audio, ev);
    return false; /* the pump reports it too */
}

static void count_errors(const de_log_record *r, void *user) {
    if (r->level >= DE_LOG_ERROR)
        ++((app *)user)->errors;
}

static int usage(void) {
    fprintf(stderr, "usage: audio_tone [--seconds N] [--backend default|null] "
                    "[--category ambient|solo|playback] [--mix] [--background-audio] "
                    "[--headless] [--interrupt]\n");
    return 2;
}

static int parse(int argc, char **argv, options *o) {
    memset(o, 0, sizeof *o);
    o->backend = DE_AUDIO_DEFAULT;
    for (int i = 1; i < argc; ++i) {
        const char *s = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(s, "--seconds") == 0 && v) {
            o->seconds = (u32)strtoul(v, NULL, 10);
            ++i;
        } else if (strcmp(s, "--backend") == 0 && v) {
            if (strcmp(v, "null") == 0)
                o->backend = DE_AUDIO_NULL;
            else if (strcmp(v, "default") != 0)
                return usage();
            ++i;
        } else if (strcmp(s, "--category") == 0 && v) {
            if (strcmp(v, "ambient") == 0)
                o->session.category = DE_AUDIO_SESSION_AMBIENT;
            else if (strcmp(v, "solo") == 0)
                o->session.category = DE_AUDIO_SESSION_SOLO_AMBIENT;
            else if (strcmp(v, "playback") == 0)
                o->session.category = DE_AUDIO_SESSION_PLAYBACK;
            else
                return usage();
            ++i;
        } else if (strcmp(s, "--mix") == 0) {
            o->session.mix_with_others = true;
        } else if (strcmp(s, "--background-audio") == 0) {
            o->session.background_audio = true;
        } else if (strcmp(s, "--headless") == 0) {
            o->headless = true;
        } else if (strcmp(s, "--interrupt") == 0) {
            o->interrupt = true;
        } else if (strncmp(s, "-NS", 3) == 0 || strncmp(s, "-Apple", 6) == 0) {
            if (v && v[0] != '-')
                ++i; /* arguments iOS adds */
        } else {
            return usage();
        }
    }
    return 0;
}

static void report(app *a, u64 start_ns) {
    const de_audio_stats st = de_audio_get_stats(a->audio);
    printf("audio_tone: t=%.1fs clock=%llu underruns=%u paused=0x%x\n",
           (double)(de_time_now_ns() - start_ns) / 1e9, (unsigned long long)de_audio_clock(a->audio),
           st.underruns, de_audio_output_paused(a->audio));
}

static int run(app *a) {
    bool platform = false;
    de_window window = {0};
    if (!a->o.headless) {
        if (de_platform_init(&(de_platform_desc){.app_name = "audio_tone"}) != DE_OK) {
            fprintf(stderr, "audio_tone: de_platform_init failed (no display? try --headless)\n");
            return 1;
        }
        platform = true;
        /* iOS needs a window to be the foreground app; nobody renders into it. */
        de_window_desc wd = {.title = "audio_tone", .width = 640, .height = 360,
                             .display_index = -1, .high_dpi = true};
        if (de_window_create(&wd, &window) != DE_OK) {
            fprintf(stderr, "audio_tone: de_window_create failed\n");
            de_platform_shutdown();
            return 1;
        }
    }
    de_audio_desc ad;
    memset(&ad, 0, sizeof ad);
    ad.backend = a->o.backend;
    ad.sample_rate = TONE_RATE;
    ad.session = a->o.session;
    int rc = 0;
    if (de_audio_create(&ad, &a->audio) != DE_OK) {
        fprintf(stderr, "audio_tone: de_audio_create failed\n");
        rc = 1;
        goto out;
    }
    if (platform)
        de_platform_set_app_event_callback(on_app_event, a);
    static tone t; /* the audio thread's */
    de_voice v = de_audio_play_procedural(a->audio, gen_tone, &t, 1, de_audio_master(a->audio));
    if (!DE_HANDLE_VALID(v)) {
        fprintf(stderr, "audio_tone: de_audio_play_procedural failed\n");
        rc = 1;
        goto out;
    }
    printf("audio_tone: playing %.0f Hz\n", TONE_HZ);
    const u64 start = de_time_now_ns();
    u64 next_report = start;
    int fake_step = 0;
    bool quit = false;
    while (!quit) {
        const u64 now = de_time_now_ns();
        if (a->o.seconds != 0 && now - start >= (u64)a->o.seconds * 1000000000ull)
            break;
        de_app_event ev[16];
        const u32 n = platform ? de_platform_pump(ev, 16) : 0u;
        for (u32 i = 0; i < n; ++i) {
            if (ev[i].kind == DE_EV_QUIT || ev[i].kind == DE_EV_WINDOW_CLOSE ||
                ev[i].kind == DE_EV_APP_TERMINATING)
                quit = true;
            if (ev[i].kind == DE_EV_APP_BACKGROUND)
                printf("audio_tone: app %s\n", ev[i].a ? "background" : "foreground");
        }
#if TONE_IOS
        if (a->o.interrupt && fake_step == 0 && now - start >= 2000000000ull) {
            printf("audio_tone: posting a fake interruption (began)\n");
            tone_post_fake_interruption(1);
            fake_step = 1;
        } else if (a->o.interrupt && fake_step == 1 && now - start >= 3000000000ull) {
            printf("audio_tone: posting a fake interruption (ended)\n");
            tone_post_fake_interruption(0);
            fake_step = 2;
        }
#else
        (void)fake_step;
#endif
        if (now >= next_report) {
            report(a, start);
            next_report = now + REPORT_NS;
        }
        de_sleep_ns(LOOP_SLEEP_NS);
    }
    report(a, start);
    if (de_audio_clock(a->audio) == 0) {
        fprintf(stderr, "audio_tone: the audio clock never moved\n");
        rc = 1;
    }
out:
    if (platform)
        de_platform_set_app_event_callback(NULL, NULL);
    de_audio_destroy(a->audio);
    a->audio = NULL;
    if (DE_HANDLE_VALID(window))
        de_window_destroy(window);
    if (platform)
        de_platform_shutdown();
    return rc;
}

static int tone_main(int argc, char **argv) {
    static app a;
#if TONE_IOS
    setvbuf(stdout, NULL, _IOLBF, 0); /* the simulator's console is not a terminal */
#endif
    int rc = parse(argc, argv, &a.o);
    if (rc != 0)
        return rc;
    (void)de_log_init(NULL);
    de_log_add_sink(count_errors, &a);
    rc = run(&a);
    de_log_flush();
    if (rc == 0 && a.errors != 0) {
        fprintf(stderr, "audio_tone: %u error(s) were logged\n", a.errors);
        rc = 1;
    }
    de_log_shutdown();
    if (rc == 0)
        printf("audio_tone: done\n");
    fflush(stdout);
    return rc;
}

int main(int argc, char **argv) {
    return de_platform_run_main(argc, argv, tone_main);
}
