/* test_pen.c: the native pen source (DENG-961). Synthetic DE_RAW_PEN events (what the SDL
 * platform makes of SDL_EVENT_PEN_*) are injected with de__input_inject, so no device, window or
 * SDL is needed. The helper window is 2 pixels per point; frames are 1/60 s. */
#include "input_test_util.h"

#include "de_test.h"

#include <string.h>

#define EPS 1e-3

static const de_pen_event *ev_at(const de_input *in, u32 i, u32 *count) {
    const de_pen_event *e = NULL;
    *count = de_pen_events(in, &e);
    return i < *count ? &e[i] : NULL;
}

TEST(input_pen, hover_enter_move_leave) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    de_pen p;
    EXPECT_FALSE(de_pen_get(in, &p));
    EXPECT_EQ(de_pen_events(in, NULL), 0u);

    input_test_pen(in, DE_PEN_RAW_PROXIMITY_IN, 0, 0, 0);
    input_test_pen(in, DE_PEN_RAW_MOTION, 50, 60, 0);
    input_test_pen_axis(in, DE_PEN_AXIS_DISTANCE, 0.4f, 50, 60);
    input_test_frame(in);
    u32 n = 0;
    ASSERT_TRUE(ev_at(in, 0, &n) != NULL);
    ASSERT_EQ(n, 2u); /* enter, one move (the axis sample merged into it) */
    EXPECT_EQ((int)ev_at(in, 0, &n)->phase, (int)DE_PEN_HOVER_ENTER);
    EXPECT_EQ((int)ev_at(in, 1, &n)->phase, (int)DE_PEN_HOVER_MOVE);
    EXPECT_TRUE(de_pen_get(in, &p));
    EXPECT_TRUE(p.in_range);
    EXPECT_FALSE(p.down);
    EXPECT_EQ(p.device, 7u);
    EXPECT_FLOAT_EQ(p.position_pt.x, 50.0, EPS);
    EXPECT_FLOAT_EQ(p.position.x, 100.0, EPS); /* pixels: 2 per point */
    EXPECT_FLOAT_EQ(p.distance, 0.4, EPS);
    EXPECT_FLOAT_EQ(p.pressure, 0.0, EPS);

    /* A new frame drops the list but keeps the state. */
    input_test_frame(in);
    EXPECT_EQ(de_pen_events(in, NULL), 0u);
    EXPECT_TRUE(de_pen_get(in, &p));

    input_test_pen(in, DE_PEN_RAW_PROXIMITY_OUT, 0, 0, 0);
    input_test_frame(in);
    ASSERT_EQ(de_pen_events(in, NULL), 1u);
    EXPECT_EQ((int)ev_at(in, 0, &n)->phase, (int)DE_PEN_HOVER_LEAVE);
    EXPECT_FALSE(de_pen_get(in, &p));
    EXPECT_FALSE(p.in_range);
    de_input_destroy(in);
}

TEST(input_pen, stroke_pressure_tilt_and_angles) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_pen(in, DE_PEN_RAW_PROXIMITY_IN, 0, 0, 0);
    input_test_pen_axis(in, DE_PEN_AXIS_XTILT, 45.0f, 10, 10);
    input_test_pen_axis(in, DE_PEN_AXIS_YTILT, 0.0f, 10, 10);
    input_test_pen(in, DE_PEN_RAW_DOWN, 10, 10, 0);
    input_test_pen_axis(in, DE_PEN_AXIS_PRESSURE, 0.75f, 10, 10);
    input_test_pen(in, DE_PEN_RAW_MOTION, 20, 10, 0);
    input_test_frame(in);

    de_pen p;
    ASSERT_TRUE(de_pen_get(in, &p));
    EXPECT_TRUE(p.down);
    EXPECT_FLOAT_EQ(p.pressure, 0.75, EPS);
    EXPECT_FLOAT_EQ(p.tilt_x, 45.0, EPS);
    EXPECT_FLOAT_EQ(p.tilt_y, 0.0, EPS);
    EXPECT_FLOAT_EQ(p.altitude, 3.14159265 / 4.0, 0.01); /* leaning 45 degrees to +x */
    EXPECT_FLOAT_EQ(p.azimuth, 0.0, 0.01);
    EXPECT_FLOAT_EQ(p.position_pt.x, 20.0, EPS);

    u32 n = 0;
    const de_pen_event *e = NULL;
    n = de_pen_events(in, &e);
    ASSERT_TRUE(n >= 4u);
    bool saw_down = false, saw_move = false;
    for (u32 i = 0; i < n; ++i) {
        saw_down = saw_down || e[i].phase == DE_PEN_DOWN;
        saw_move = saw_move || e[i].phase == DE_PEN_MOVE;
    }
    EXPECT_TRUE(saw_down);
    EXPECT_TRUE(saw_move);
    EXPECT_FLOAT_EQ(e[n - 1].pen.pressure, 0.75, EPS);

    /* Tilting towards +y (down): azimuth pi/2. */
    input_test_pen_axis(in, DE_PEN_AXIS_XTILT, 0.0f, 20, 10);
    input_test_pen_axis(in, DE_PEN_AXIS_YTILT, 60.0f, 20, 10);
    input_test_frame(in);
    ASSERT_TRUE(de_pen_get(in, &p));
    EXPECT_FLOAT_EQ(p.azimuth, 3.14159265 / 2.0, 0.01);
    EXPECT_FLOAT_EQ(p.altitude, 3.14159265 / 2.0 - 3.14159265 / 3.0, 0.01);

    input_test_pen(in, DE_PEN_RAW_UP, 20, 10, 0);
    input_test_frame(in);
    ASSERT_TRUE(de_pen_get(in, &p));
    EXPECT_FALSE(p.down);
    EXPECT_FLOAT_EQ(p.pressure, 0.0, EPS);
    EXPECT_EQ((int)ev_at(in, 0, &n)->phase, (int)DE_PEN_UP);

    /* The next stroke starts with the last pressure the pen reported until it sends a new one. */
    input_test_pen_axis(in, DE_PEN_AXIS_PRESSURE, 0.2f, 20, 10);
    input_test_pen(in, DE_PEN_RAW_DOWN, 20, 10, 0);
    input_test_frame(in);
    de_pen_get(in, &p);
    EXPECT_FLOAT_EQ(p.pressure, 0.2, EPS);
    de_input_destroy(in);
}

TEST(input_pen, pen_without_pressure_or_hover) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_pen(in, DE_PEN_RAW_DOWN, 5, 5, 0);
    input_test_frame(in);
    u32 n = 0;
    ASSERT_TRUE(ev_at(in, 0, &n) != NULL);
    ASSERT_EQ(n, 2u);
    EXPECT_EQ((int)ev_at(in, 0, &n)->phase, (int)DE_PEN_HOVER_ENTER); /* made up */
    EXPECT_EQ((int)ev_at(in, 1, &n)->phase, (int)DE_PEN_DOWN);
    de_pen p;
    de_pen_get(in, &p);
    EXPECT_FLOAT_EQ(p.pressure, 1.0, EPS);
    EXPECT_FLOAT_EQ(p.altitude, 3.14159265 / 2.0, 0.01); /* no tilt reported: upright */
    de_input_destroy(in);
}

TEST(input_pen, eraser_buttons_and_proximity_out_cancels) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_pen(in, DE_PEN_RAW_PROXIMITY_IN, 1, 1, 0);
    input_test_pen(in, DE_PEN_RAW_DOWN, 1, 1, DE_PEN_FLAG_ERASER | DE_PEN_FLAG_BUTTON2);
    input_test_frame(in);
    de_pen p;
    de_pen_get(in, &p);
    EXPECT_TRUE(p.eraser);
    EXPECT_EQ(p.buttons, 2u);

    input_test_pen(in, DE_PEN_RAW_PROXIMITY_OUT, 0, 0, 0);
    input_test_frame(in);
    u32 n = 0;
    ASSERT_TRUE(ev_at(in, 0, &n) != NULL);
    ASSERT_EQ(n, 2u);
    EXPECT_EQ((int)ev_at(in, 0, &n)->phase, (int)DE_PEN_CANCEL);
    EXPECT_EQ((int)ev_at(in, 1, &n)->phase, (int)DE_PEN_HOVER_LEAVE);
    EXPECT_FALSE(de_pen_get(in, &p));
    EXPECT_FALSE(p.down);
    de_input_destroy(in);
}

TEST(input_pen, pointer_emulation_drives_the_mouse) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    EXPECT_TRUE(de_pen_pointer_emulation(in));
    input_test_pen(in, DE_PEN_RAW_PROXIMITY_IN, 0, 0, 0);
    input_test_pen(in, DE_PEN_RAW_MOTION, 30, 40, 0);
    input_test_frame(in);
    EXPECT_FLOAT_EQ(de_mouse_position(in).x, 30.0, EPS);
    EXPECT_FLOAT_EQ(de_mouse_position(in).y, 40.0, EPS);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));

    input_test_pen(in, DE_PEN_RAW_DOWN, 30, 40, 0);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_TRUE(de_mouse_pressed(in, DE_MOUSE_LEFT));

    input_test_pen(in, DE_PEN_RAW_UP, 31, 40, 0);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_TRUE(de_mouse_released(in, DE_MOUSE_LEFT));

    /* Off: the pen leaves the mouse alone; turning it off mid-stroke releases the button. */
    input_test_pen(in, DE_PEN_RAW_DOWN, 31, 40, 0);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    de_pen_set_pointer_emulation(in, false);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    input_test_pen(in, DE_PEN_RAW_MOTION, 90, 90, 0);
    input_test_frame(in);
    EXPECT_FLOAT_EQ(de_mouse_position(in).x, 31.0, EPS);
    de_input_destroy(in);
}

TEST(input_pen, overflow_is_counted_and_state_still_updates) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_pen(in, DE_PEN_RAW_PROXIMITY_IN, 0, 0, 0);
    for (u32 i = 0; i < 100u; ++i)
        input_test_pen(in, DE_PEN_RAW_MOTION, (f32)i + 1.0f, 0, 0);
    input_test_frame(in);
    EXPECT_EQ(de_pen_events(in, NULL), (u32)DE_INPUT_MAX_PEN_EVENTS);
    EXPECT_TRUE(de_pen_events_dropped(in) > 0u);
    de_pen p;
    de_pen_get(in, &p);
    EXPECT_FLOAT_EQ(p.position_pt.x, 100.0, EPS);
    de_input_destroy(in);
}
