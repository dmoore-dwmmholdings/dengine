/* Tests for local notifications (de_notify.h, DENG-982): argument checks, the stub backend
 * (every platform but iOS and iPadOS, so every host that runs these tests) and the queue of
 * "opened from a notification" ids that de_platform_pump() turns into DE_EV_NOTIFICATION_OPENED.
 * Headless: no window, no OS notification centre. The iOS backend needs a device check. */
#include "de_test.h"

#include <dengine/de_notify.h>

#include "platform/notify_internal.h"

#include <math.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IOS) && TARGET_OS_IOS
#define TEST_NOTIFY_STUB 0
#else
#define TEST_NOTIFY_STUB 1
#endif

static de_notify_request ok_interval(void) {
    return (de_notify_request){.id = "crate-ready",
                               .title = "Your crate is ready",
                               .body = "Come and open it.",
                               .sound = true,
                               .trigger = DE_NOTIFY_TRIGGER_INTERVAL,
                               .interval_s = 3600.0};
}

static de_notify_request ok_calendar(void) {
    return (de_notify_request){.id = "daily",
                               .body = "Daily reward",
                               .trigger = DE_NOTIFY_TRIGGER_CALENDAR,
                               .date = {.hour = 9},
                               .repeats = true};
}

/* ---------- Validation ---------- */

TEST(notify, validate_accepts_good_requests) {
    de_notify_request r = ok_interval();
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    r = ok_calendar();
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    /* Title only, badge, a full date, a weekday match, a repeat at the minimum. */
    r = (de_notify_request){.id = "a", .title = "t", .set_badge = true, .badge = 0x7FFFFFFFu,
                            .trigger = DE_NOTIFY_TRIGGER_CALENDAR,
                            .date = {.year = 2027, .month = 2, .day = 29, .hour = 23,
                                     .minute = 59, .second = 59}};
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    r.date = (de_notify_date){.weekday = 7, .hour = 18, .minute = 30};
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    r = ok_interval();
    r.repeats = true;
    r.interval_s = DE_NOTIFY_MIN_REPEAT_S;
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    /* A zeroed date is every midnight; badge ignored without set_badge. */
    r = (de_notify_request){.id = "m", .body = "b", .trigger = DE_NOTIFY_TRIGGER_CALENDAR,
                            .badge = 0xFFFFFFFFu};
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    /* Multi-byte UTF-8 in every string. */
    r = ok_interval();
    r.id = "kiste-\xC3\xBC";
    r.title = "\xE2\x9C\x93 Fertig";
    r.body = "\xF0\x9F\x8E\x81";
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
}

TEST(notify, validate_rejects_bad_ids) {
    EXPECT_EQ(de_notify_validate(NULL), DE_ERR_INVALID_ARGUMENT);
    de_notify_request r = ok_interval();
    r.id = NULL;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.id = "";
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    char longest[DE_NOTIFY_ID_MAX];
    memset(longest, 'x', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    r.id = longest;
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    char too_long[DE_NOTIFY_ID_MAX + 1];
    memset(too_long, 'x', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = '\0';
    r.id = too_long;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.id = "bad\xC3";
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.id = "\xC0\xAF"; /* overlong '/' */
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.id = "\xED\xA0\x80"; /* surrogate */
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
}

TEST(notify, validate_rejects_bad_text) {
    de_notify_request r = ok_interval();
    r.title = NULL;
    r.body = "";
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.title = "";
    r.body = NULL;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);

    static char title[DE_NOTIFY_TITLE_MAX + 2];
    memset(title, 't', DE_NOTIFY_TITLE_MAX);
    title[DE_NOTIFY_TITLE_MAX] = '\0';
    r.title = title;
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    title[DE_NOTIFY_TITLE_MAX] = 't';
    title[DE_NOTIFY_TITLE_MAX + 1] = '\0';
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);

    static char body[DE_NOTIFY_BODY_MAX + 2];
    memset(body, 'b', DE_NOTIFY_BODY_MAX + 1);
    body[DE_NOTIFY_BODY_MAX + 1] = '\0';
    r.title = "t";
    r.body = body;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.body = "cut \xE2\x9C";
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.body = "b";
    r.title = "\xFF";
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
}

TEST(notify, validate_rejects_bad_badge_and_interval) {
    de_notify_request r = ok_interval();
    r.set_badge = true;
    r.badge = 0x80000000u;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r = ok_interval();
    const f64 bad[] = {0.0, -1.0, NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        r.interval_s = bad[i];
        EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    }
    r.interval_s = 1.0; /* fine once */
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
    r.repeats = true; /* iOS refuses a repeat under 60 s */
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.interval_s = 59.9;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.trigger = (de_notify_trigger)7;
    EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
}

TEST(notify, validate_rejects_bad_dates) {
    const de_notify_date bad[] = {
        {.year = -1},  {.year = 10000}, {.month = 13}, {.month = -1},
        {.day = 32},   {.day = -1},     {.weekday = 8}, {.weekday = -1},
        {.hour = 24},  {.hour = -1},    {.minute = 60}, {.second = 60},
        {.month = 2, .day = 30},        {.month = 4, .day = 31},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        de_notify_request r = ok_calendar();
        r.date = bad[i];
        EXPECT_EQ(de_notify_validate(&r), DE_ERR_INVALID_ARGUMENT);
    }
    /* Day 31 with any month is fine: it matches in the months that have it. */
    de_notify_request r = ok_calendar();
    r.date = (de_notify_date){.day = 31, .hour = 12};
    EXPECT_EQ(de_notify_validate(&r), DE_OK);
}

/* ---------- Stub backend ---------- */

#if TEST_NOTIFY_STUB
static int g_calls;
static void count_cb(de_result r, de_notify_permission p, void *user) {
    (void)r;
    (void)p;
    (void)user;
    ++g_calls;
}

TEST(notify, stub_reports_unsupported_after_checks) {
    de_notify_request r = ok_interval();
    EXPECT_EQ(de_notify_schedule(&r), DE_ERR_UNSUPPORTED);
    r.id = "";
    EXPECT_EQ(de_notify_schedule(&r), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_notify_schedule(NULL), DE_ERR_INVALID_ARGUMENT);

    EXPECT_EQ(de_notify_cancel("crate-ready"), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_notify_cancel(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_notify_cancel(""), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_notify_cancel_all(), DE_ERR_UNSUPPORTED);

    EXPECT_EQ(de_notify_set_badge(3), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_notify_set_badge(0x80000000u), DE_ERR_INVALID_ARGUMENT);

    g_calls = 0;
    EXPECT_EQ(de_notify_request_permission(0, count_cb, NULL), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_notify_request_permission(DE_NOTIFY_OPTION_ALL, count_cb, NULL),
              DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_notify_request_permission(0x10u, count_cb, NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(g_calls, 0); /* the stub never calls back */
    EXPECT_EQ(de_notify_refresh_permission(), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_notify_permission_state(), DE_NOTIFY_PERMISSION_UNSUPPORTED);
    de_notify_set_show_in_foreground(true); /* accepted, no effect */
    de__notify_reset();
}
#endif

TEST(notify, permission_names) {
    EXPECT_STREQ(de_notify_permission_name(DE_NOTIFY_PERMISSION_UNSUPPORTED), "unsupported");
    EXPECT_STREQ(de_notify_permission_name(DE_NOTIFY_PERMISSION_AUTHORIZED), "authorized");
    EXPECT_STREQ(de_notify_permission_name(DE_NOTIFY_PERMISSION_DENIED), "denied");
    EXPECT_STREQ(de_notify_permission_name((de_notify_permission)99), "?");
}

/* ---------- Opened queue ---------- */

typedef struct q_fx {
    de_arena *arena;
} q_fx;

static void q_fx_setup(q_fx *f) {
    de__notify_reset();
    ASSERT_EQ(de_arena_create(&(de_arena_desc){.reserve_bytes = 1u << 20, .name = "notify"},
                              &f->arena),
              DE_OK);
}

static void q_fx_teardown(q_fx *f) {
    de_arena_destroy(f->arena);
    de__notify_reset();
}

TEST_F(notify, opened_events_in_order, q_fx) {
    de__notify_push_opened("a");
    de__notify_push_opened("b");
    de__notify_push_opened("c");
    de_app_event ev[2];
    ASSERT_EQ(de__notify_take_opened(ev, 2, false, f->arena), 2u);
    EXPECT_EQ(ev[0].kind, DE_EV_NOTIFICATION_OPENED);
    EXPECT_STREQ(ev[0].path, "a");
    EXPECT_STREQ(ev[1].path, "b");
    EXPECT_EQ(ev[0].window.id, 0u);
    EXPECT_EQ(de__notify_opened_count(), 1u); /* the rest waits for the next pump */
    ASSERT_EQ(de__notify_take_opened(ev, 2, false, f->arena), 1u);
    EXPECT_STREQ(ev[0].path, "c");
    EXPECT_EQ(de__notify_take_opened(ev, 2, false, f->arena), 0u);
}

TEST_F(notify, opened_drop_and_overflow, q_fx) {
    de__notify_push_opened("x");
    EXPECT_EQ(de__notify_take_opened(NULL, 0, true, NULL), 0u);
    EXPECT_EQ(de__notify_opened_count(), 0u);

    char id[8];
    for (unsigned i = 0; i < DE__NOTIFY_OPENED_MAX + 3; ++i) {
        id[0] = (char)('A' + i);
        id[1] = '\0';
        de__notify_push_opened(id);
    }
    EXPECT_EQ(de__notify_opened_count(), DE__NOTIFY_OPENED_MAX);
    de_app_event ev[DE__NOTIFY_OPENED_MAX];
    ASSERT_EQ(de__notify_take_opened(ev, DE__NOTIFY_OPENED_MAX, false, f->arena),
              DE__NOTIFY_OPENED_MAX);
    EXPECT_STREQ(ev[0].path, "D"); /* the three oldest were dropped */
    EXPECT_STREQ(ev[DE__NOTIFY_OPENED_MAX - 1].path, "K");
}

TEST_F(notify, opened_long_id_cut_on_code_point, q_fx) {
    /* 62 ASCII bytes then a 3-byte sequence: the 63-byte limit falls inside it. */
    char id[80];
    memset(id, 'x', 62);
    memcpy(id + 62, "\xE2\x9C\x93", 3);
    id[65] = '\0';
    de__notify_push_opened(id);
    de__notify_push_opened(NULL);
    de_app_event ev[2];
    ASSERT_EQ(de__notify_take_opened(ev, 2, false, f->arena), 2u);
    EXPECT_EQ(strlen(ev[0].path), 62u);
    EXPECT_STREQ(ev[1].path, "");
}

TEST(notify, opened_without_arena_drops) {
    de__notify_reset();
    de__notify_push_opened("a");
    de_app_event ev[1];
    EXPECT_EQ(de__notify_take_opened(ev, 1, false, NULL), 0u);
    EXPECT_EQ(de__notify_opened_count(), 0u);
}
