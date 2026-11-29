/* test_session.c: the audio session state machine and output pausing (DENG-892).
 *
 * The state machine (de__audio_session_next) is tested as a table. The pausing is tested on the
 * realtime null device with a fake session (de__audio_create_opts.test_session) that counts
 * activations and deactivations, can fail an activation, and hands the test the device manager's
 * `input` callback, the one the AVAudioSession notifications call on iOS. */
#include "audio_test_util.h"

#include <string.h>

/* ---- State machine --------------------------------------------------------------------------- */

TEST(audio_session, state_machine_table) {
    const de_audio_session_desc def = {0};
    de_audio_session_desc bg = {0};
    bg.category = DE_AUDIO_SESSION_PLAYBACK;
    bg.background_audio = true;
    de_audio_session_desc keep = {0};
    keep.keep_playing_on_route_loss = true;
    const u32 B = DE_AUDIO_PAUSED_BACKGROUND, I = DE_AUDIO_PAUSED_INTERRUPTED,
              R = DE_AUDIO_PAUSED_ROUTE;
    struct {
        u32 from;
        const de_audio_session_desc *config;
        u32 input;
        u32 to;
    } cases[] = {
        {0, &def, DE__AS_APP_BACKGROUND, B},
        {0, &bg, DE__AS_APP_BACKGROUND, 0}, /* background audio keeps playing */
        {B | I | R, &def, DE__AS_APP_FOREGROUND, 0},
        {0, &def, DE__AS_INTERRUPTION_BEGAN, I},
        {B, &def, DE__AS_INTERRUPTION_BEGAN, B | I},
        {I, &def, DE__AS_INTERRUPTION_ENDED, 0},
        {B | I, &def, DE__AS_INTERRUPTION_ENDED, B}, /* still in the background */
        {0, &def, DE__AS_ROUTE_LOST, R},
        {0, &keep, DE__AS_ROUTE_LOST, 0},
        {R, &def, DE__AS_ROUTE_ADDED, 0},
        {I | R, &def, DE__AS_RESUME_REQUESTED, 0},
        {B | I | R, &def, DE__AS_RESUME_REQUESTED, B}, /* resume cannot leave the background */
        {0, &def, DE__AS_ACTIVATION_FAILED, I},
        {B | R, &def, DE__AS_MEDIA_RESET, B | R},
        {I, NULL, DE__AS_ROUTE_LOST, I | R}, /* NULL config = defaults */
        {R, &def, 999u, R},                  /* unknown input: no change */
    };
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; ++i)
        EXPECT_EQ(de__audio_session_next(cases[i].from, cases[i].config, cases[i].input),
                  cases[i].to);
    EXPECT_TRUE(
        strcmp(de__audio_session_input_name(DE__AS_INTERRUPTION_BEGAN), "interruption-began") == 0);
}

/* ---- Fake session ---------------------------------------------------------------------------- */

typedef struct fake_session {
    de__audio_session_input_fn input;
    void *user;
    de_audio_session_desc config;
    u32 sample_rate;
    u32 creates, destroys, activations, deactivations;
    u32 fail_activations; /* the next N activations fail */
    bool active;
} fake_session;

static fake_session g_fake;

static de_result fake_create(const de__audio_session_create_desc *d, void **out) {
    g_fake.input = d->input;
    g_fake.user = d->user;
    g_fake.config = d->config;
    g_fake.sample_rate = d->sample_rate;
    ++g_fake.creates;
    *out = &g_fake;
    return DE_OK;
}
static void fake_destroy(void *s) {
    (void)s;
    ++g_fake.destroys;
}
static de_result fake_activate(void *s) {
    (void)s;
    if (g_fake.fail_activations > 0) {
        --g_fake.fail_activations;
        return DE_FAIL(DE_ERR_BUSY, "fake session: activation refused");
    }
    ++g_fake.activations;
    g_fake.active = true;
    return DE_OK;
}
static void fake_deactivate(void *s) {
    (void)s;
    ++g_fake.deactivations;
    g_fake.active = false;
}
static const de__audio_session_ops k_fake = {"fake", fake_create, fake_destroy, fake_activate,
                                             fake_deactivate};

static de_audio *fake_audio(const de_audio_session_desc *session) {
    memset(&g_fake, 0, sizeof g_fake);
    de_audio_desc d;
    memset(&d, 0, sizeof d);
    d.backend = DE_AUDIO_NULL;
    d.max_voices = 4;
    if (session != NULL)
        d.session = *session;
    de__audio_create_opts o;
    memset(&o, 0, sizeof o);
    o.test_session = &k_fake;
    de_audio *a = NULL;
    ASSERT_EQ(de__audio_create_ex(&d, &o, &a), DE_OK);
    ASSERT_TRUE(a != NULL);
    return a;
}

static bool pred_paused_is(de_audio *a, u64 bits) {
    return de_audio_output_paused(a) == (u32)bits;
}
static bool pred_clock_past(de_audio *a, u64 sample) {
    return de_audio_clock(a) > sample;
}
static bool pred_opens_at_least(de_audio *a, u64 n) {
    return de__audio_device_opens(a) >= n;
}

/* The clock does not move for `ms` milliseconds: the device is stopped. */
static bool clock_frozen(de_audio *a, u32 ms) {
    const u64 c = de_audio_clock(a);
    de_sleep_ns((u64)ms * 1000000ull);
    return de_audio_clock(a) == c;
}
/* The clock moves within a second: the device plays. */
static bool clock_runs(de_audio *a) {
    return test_wait(a, pred_clock_past, de_audio_clock(a), 1000);
}

static void app_event(de_audio *a, u32 background) {
    de_app_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = DE_EV_APP_BACKGROUND;
    ev.a = background;
    de_audio_app_event(a, &ev);
}

/* ---- Pausing --------------------------------------------------------------------------------- */

TEST(audio_session, create_activates_with_the_config) {
    de_audio_session_desc s = {0};
    s.category = DE_AUDIO_SESSION_PLAYBACK;
    s.mode = DE_AUDIO_SESSION_MODE_MOVIE_PLAYBACK;
    s.mix_with_others = true;
    de_audio *a = fake_audio(&s);
    EXPECT_EQ(g_fake.creates, 1u);
    EXPECT_EQ(g_fake.activations, 1u);
    EXPECT_EQ((u32)g_fake.config.category, (u32)DE_AUDIO_SESSION_PLAYBACK);
    EXPECT_EQ((u32)g_fake.config.mode, (u32)DE_AUDIO_SESSION_MODE_MOVIE_PLAYBACK);
    EXPECT_TRUE(g_fake.config.mix_with_others);
    EXPECT_EQ(g_fake.sample_rate, 48000u);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
    EXPECT_EQ(g_fake.deactivations, 1u);
    EXPECT_EQ(g_fake.destroys, 1u);
}

TEST(audio_session, invalid_config_refused) {
    de_audio_desc d;
    memset(&d, 0, sizeof d);
    d.backend = DE_AUDIO_NULL;
    d.session.background_audio = true; /* needs PLAYBACK */
    de_audio *a = NULL;
    EXPECT_EQ(de_audio_create(&d, &a), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(a == NULL);
    d.session.background_audio = false;
    d.session.category = (de_audio_session_category)7;
    EXPECT_EQ(de_audio_create(&d, &a), DE_ERR_INVALID_ARGUMENT);
}

TEST(audio_session, background_stops_at_once_and_foreground_resumes) {
    de_audio *a = fake_audio(NULL);
    ASSERT_TRUE(clock_runs(a));
    app_event(a, 1);
    /* Synchronous: stopped and deactivated before de_audio_app_event returned. */
    EXPECT_EQ(de_audio_output_paused(a), (u32)DE_AUDIO_PAUSED_BACKGROUND);
    EXPECT_EQ(g_fake.deactivations, 1u);
    EXPECT_FALSE(g_fake.active);
    EXPECT_TRUE(clock_frozen(a, 60));
    /* Commands still queue while paused. */
    test_source s;
    test_src_init(&s, TSRC_CONST, 0.1f, 0, 1);
    de_voice v = test_play(a, &s, 0, true);
    EXPECT_TRUE(DE_HANDLE_VALID(v));
    app_event(a, 0);
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    EXPECT_EQ(g_fake.activations, 2u);
    EXPECT_TRUE(g_fake.active);
    EXPECT_TRUE(clock_runs(a));
    EXPECT_TRUE(de_audio_playing(a, v));
    /* Pausing never switches the device. */
    EXPECT_EQ(de__audio_device_opens(a), 1u);
    de_audio_destroy(a);
    EXPECT_EQ(test_src_closes(&s), 1u);
}

TEST(audio_session, background_audio_keeps_playing) {
    de_audio_session_desc s = {0};
    s.category = DE_AUDIO_SESSION_PLAYBACK;
    s.background_audio = true;
    de_audio *a = fake_audio(&s);
    app_event(a, 1);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    EXPECT_EQ(g_fake.deactivations, 0u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, interruption_pauses_and_resumes) {
    de_audio *a = fake_audio(NULL);
    ASSERT_TRUE(g_fake.input != NULL);
    g_fake.input(g_fake.user, DE__AS_INTERRUPTION_BEGAN); /* as the OS notification does */
    EXPECT_TRUE(test_wait(a, pred_paused_is, DE_AUDIO_PAUSED_INTERRUPTED, 1000));
    EXPECT_FALSE(g_fake.active);
    EXPECT_TRUE(clock_frozen(a, 60));
    g_fake.input(g_fake.user, DE__AS_INTERRUPTION_ENDED);
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    EXPECT_TRUE(g_fake.active);
    EXPECT_EQ(g_fake.activations, 2u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, interruption_in_background_resumes_in_foreground) {
    de_audio *a = fake_audio(NULL);
    app_event(a, 1);
    g_fake.input(g_fake.user, DE__AS_INTERRUPTION_BEGAN);
    EXPECT_TRUE(test_wait(a, pred_paused_is,
                          DE_AUDIO_PAUSED_BACKGROUND | DE_AUDIO_PAUSED_INTERRUPTED, 1000));
    /* The end of the interruption is never reported (the app was suspended). */
    app_event(a, 0);
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, route_lost_pauses_until_resume) {
    de_audio *a = fake_audio(NULL);
    g_fake.input(g_fake.user, DE__AS_ROUTE_LOST);
    EXPECT_TRUE(test_wait(a, pred_paused_is, DE_AUDIO_PAUSED_ROUTE, 1000));
    EXPECT_TRUE(clock_frozen(a, 60));
    de_audio_resume_output(a);
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    EXPECT_TRUE(clock_runs(a));
    /* A new route also resumes. */
    g_fake.input(g_fake.user, DE__AS_ROUTE_LOST);
    EXPECT_TRUE(test_wait(a, pred_paused_is, DE_AUDIO_PAUSED_ROUTE, 1000));
    g_fake.input(g_fake.user, DE__AS_ROUTE_ADDED);
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    de_audio_destroy(a);
}

TEST(audio_session, keep_playing_on_route_loss) {
    de_audio_session_desc s = {0};
    s.keep_playing_on_route_loss = true;
    de_audio *a = fake_audio(&s);
    g_fake.input(g_fake.user, DE__AS_ROUTE_LOST);
    g_fake.input(g_fake.user, DE__AS_RESUME_REQUESTED); /* a marker: both applied in order */
    de_sleep_ns(150000000ull);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    EXPECT_EQ(g_fake.deactivations, 0u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, activation_failure_waits_and_retries) {
    memset(&g_fake, 0, sizeof g_fake);
    de_audio *a = fake_audio(NULL);
    g_fake.fail_activations = 1;
    app_event(a, 1);
    app_event(a, 0); /* the activation is refused: the output waits */
    EXPECT_TRUE(test_wait(a, pred_paused_is, DE_AUDIO_PAUSED_INTERRUPTED, 1000));
    EXPECT_TRUE(clock_frozen(a, 60));
    g_fake.input(g_fake.user, DE__AS_INTERRUPTION_ENDED); /* the other app let go */
    EXPECT_TRUE(test_wait(a, pred_paused_is, 0, 1000));
    EXPECT_TRUE(g_fake.active);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, media_reset_reactivates_and_reopens) {
    de_audio *a = fake_audio(NULL);
    const u32 opens = de__audio_device_opens(a);
    g_fake.input(g_fake.user, DE__AS_MEDIA_RESET);
    EXPECT_TRUE(test_wait(a, pred_opens_at_least, opens + 1, 1000));
    EXPECT_EQ(g_fake.activations, 2u);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_destroy(a);
}

TEST(audio_session, destroy_while_paused) {
    de_audio *a = fake_audio(NULL);
    app_event(a, 1);
    EXPECT_EQ(g_fake.deactivations, 1u);
    de_audio_destroy(a);
    EXPECT_EQ(g_fake.deactivations, 1u); /* not deactivated twice */
    EXPECT_EQ(g_fake.destroys, 1u);
}

TEST(audio_session, no_session_never_pauses) {
    /* Desktop, or DE_AUDIO_NULL: no session, so lifecycle events change nothing. */
    de_audio *a = test_audio_realtime(4, 0);
    app_event(a, 1);
    de_audio_resume_output(a);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    EXPECT_TRUE(clock_runs(a));
    de_audio_app_event(NULL, NULL);
    EXPECT_EQ(de_audio_output_paused(NULL), 0u);
    de_audio_destroy(a);
}

TEST(audio_session, manual_mode_has_no_session) {
    memset(&g_fake, 0, sizeof g_fake);
    de_audio_desc d;
    memset(&d, 0, sizeof d);
    d.backend = DE_AUDIO_NULL;
    de__audio_create_opts o;
    memset(&o, 0, sizeof o);
    o.null_manual = true;
    o.test_session = &k_fake;
    de_audio *a = NULL;
    ASSERT_EQ(de__audio_create_ex(&d, &o, &a), DE_OK);
    EXPECT_EQ(g_fake.creates, 0u);
    app_event(a, 1);
    EXPECT_EQ(de_audio_output_paused(a), 0u);
    de_audio_destroy(a);
}
