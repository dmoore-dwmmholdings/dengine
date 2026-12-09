/* test_touch.c: touchscreen touches, pointer emulation, gestures and text input options
 * (DENG-887). Synthetic DE_RAW_TOUCH events (what the SDL platform makes of SDL_EVENT_FINGER_*)
 * are injected with de__input_inject (input_test_util.h), so no device, window or SDL is needed.
 * The helper window is 400 x 300 points at 2 pixels per point; frames are 1/60 s. */
#include "input_test_util.h"

#include "de_test.h"

#include <string.h>

#define EPS 1e-4

static de_input *touch_input(de_input_touch_pointer pointer) {
    de_input_desc d;
    memset(&d, 0, sizeof d);
    d.touch_pointer = pointer;
    de_input *in = NULL;
    return de_input_create(&d, &in) == DE_OK ? in : NULL;
}

/* Runs `n` frames with no events. */
static void frames(de_input *in, u32 n) {
    for (u32 i = 0; i < n; ++i)
        input_test_frame(in);
}

static u32 count_kind(const de_input *in, de_gesture_kind kind, de_gesture *last) {
    const de_gesture *g = NULL;
    const u32 n = de_gestures(in, &g);
    u32 c = 0;
    for (u32 i = 0; i < n; ++i) {
        if (g[i].kind != kind)
            continue;
        c++;
        if (last)
            *last = g[i];
    }
    return c;
}

/* ---- Touches --------------------------------------------------------------------------------- */

TEST(input_touch, lifecycle_and_coordinates) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    EXPECT_EQ(de_touch_count(in), 0u);

    input_test_touch(in, 42, DE_TOUCH_DOWN, 100.0f, 150.0f);
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 1u);
    de_touch t;
    ASSERT_TRUE(de_touch_at(in, 0, &t));
    EXPECT_EQ(t.id, (u64)42);
    EXPECT_EQ(t.device, 1u);
    EXPECT_EQ(t.window.id, 1u);
    EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_BEGAN);
    EXPECT_TRUE(t.began);
    EXPECT_TRUE(t.primary);
    EXPECT_FLOAT_EQ(t.position_pt.x, 100.0, EPS);
    EXPECT_FLOAT_EQ(t.position_pt.y, 150.0, EPS);
    EXPECT_FLOAT_EQ(t.position.x, 200.0, EPS); /* pixels: 2 per point */
    EXPECT_FLOAT_EQ(t.position.y, 300.0, EPS);
    EXPECT_FLOAT_EQ(t.position_norm.x, 0.25, EPS);
    EXPECT_FLOAT_EQ(t.position_norm.y, 0.5, EPS);
    EXPECT_FLOAT_EQ(t.pressure, 0.5, EPS);
    EXPECT_FLOAT_EQ(t.held_seconds, 0.0, EPS);

    /* Held still. */
    input_test_frame(in);
    ASSERT_TRUE(de_touch_find(in, 1, 42, &t));
    EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_STATIONARY);
    EXPECT_FALSE(t.began);
    EXPECT_FLOAT_EQ(t.held_seconds, INPUT_TEST_DT, EPS);

    /* Two moves in one frame: the deltas add up. */
    input_test_touch(in, 42, DE_TOUCH_MOVE, 110.0f, 150.0f);
    input_test_touch(in, 42, DE_TOUCH_MOVE, 120.0f, 160.0f);
    input_test_frame(in);
    ASSERT_TRUE(de_touch_find(in, 1, 42, &t));
    EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_MOVED);
    EXPECT_FLOAT_EQ(t.delta_pt.x, 20.0, 1e-3);
    EXPECT_FLOAT_EQ(t.delta_pt.y, 10.0, 1e-3);
    EXPECT_FLOAT_EQ(t.delta.x, 40.0, 1e-3);
    EXPECT_FLOAT_EQ(t.delta.y, 20.0, 1e-3);
    EXPECT_FLOAT_EQ(t.start_pt.x, 100.0, EPS);

    input_test_touch(in, 42, DE_TOUCH_UP, 120.0f, 160.0f);
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 1u); /* listed in the frame it ended */
    ASSERT_TRUE(de_touch_at(in, 0, &t));
    EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_ENDED);

    input_test_frame(in);
    EXPECT_EQ(de_touch_count(in), 0u);
    EXPECT_FALSE(de_touch_find(in, 1, 42, &t));
    EXPECT_EQ(t.id, (u64)0);
    EXPECT_FALSE(de_touch_at(in, 0, &t));
    de_input_destroy(in);
}

TEST(input_touch, multi_touch_order_and_primary) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    input_test_touch(in, 1, DE_TOUCH_DOWN, 10.0f, 10.0f);
    input_test_touch(in, 2, DE_TOUCH_DOWN, 20.0f, 20.0f);
    input_test_touch(in, 3, DE_TOUCH_DOWN, 30.0f, 30.0f);
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 3u);
    de_touch t;
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_TRUE(de_touch_at(in, i, &t));
        EXPECT_EQ(t.id, (u64)(i + 1));
        EXPECT_EQ(t.primary, i == 0);
    }

    /* The primary lifts: nobody else becomes primary. */
    input_test_touch(in, 1, DE_TOUCH_UP, 10.0f, 10.0f);
    input_test_frame(in);
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 2u);
    for (u32 i = 0; i < 2; ++i) {
        ASSERT_TRUE(de_touch_at(in, i, &t));
        EXPECT_FALSE(t.primary);
    }
    EXPECT_FALSE(de_touch_primary(in, &t));

    /* A new finger while others are down is not primary either. */
    input_test_touch(in, 4, DE_TOUCH_DOWN, 40.0f, 40.0f);
    input_test_frame(in);
    ASSERT_TRUE(de_touch_find(in, 1, 4, &t));
    EXPECT_FALSE(t.primary);

    /* Once the screen is empty, the next finger is primary again. */
    input_test_touch(in, 2, DE_TOUCH_UP, 20.0f, 20.0f);
    input_test_touch(in, 3, DE_TOUCH_UP, 30.0f, 30.0f);
    input_test_touch(in, 4, DE_TOUCH_UP, 40.0f, 40.0f);
    input_test_frame(in);
    input_test_touch(in, 2, DE_TOUCH_DOWN, 50.0f, 50.0f); /* a reused finger id */
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 1u);
    ASSERT_TRUE(de_touch_primary(in, &t));
    EXPECT_EQ(t.id, (u64)2);
    EXPECT_FLOAT_EQ(t.position_pt.x, 50.0, EPS);
    de_input_destroy(in);
}

TEST(input_touch, same_id_on_two_devices_and_capacity) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    input_test_touch(in, 7, DE_TOUCH_DOWN, 10.0f, 10.0f);
    de__input_event ev = input_test_event(DE_RAW_TOUCH);
    ev.device = 2;
    ev.touch.finger = 7;
    ev.touch.phase = DE_TOUCH_DOWN;
    ev.touch.x = 0.5f;
    ev.touch.y = 0.5f;
    de__input_inject(in, &ev); /* no window size: points fall back to normalized */
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 2u);
    de_touch t;
    ASSERT_TRUE(de_touch_find(in, 2, 7, &t));
    EXPECT_FLOAT_EQ(t.position_pt.x, 0.5, EPS);
    ASSERT_TRUE(de_touch_find(in, 1, 7, &t));
    EXPECT_FLOAT_EQ(t.position_pt.x, 10.0, EPS);

    /* Fill every slot; fingers beyond DE_INPUT_MAX_TOUCHES are ignored. */
    for (u64 f = 100; f < 100 + DE_INPUT_MAX_TOUCHES; ++f)
        input_test_touch(in, f, DE_TOUCH_DOWN, 50.0f, 50.0f);
    input_test_frame(in);
    EXPECT_EQ(de_touch_count(in), (u32)DE_INPUT_MAX_TOUCHES);
    /* Moves and ups of ignored fingers do nothing. */
    input_test_touch(in, 100 + DE_INPUT_MAX_TOUCHES - 1, DE_TOUCH_UP, 50.0f, 50.0f);
    input_test_frame(in);
    EXPECT_EQ(de_touch_count(in), (u32)DE_INPUT_MAX_TOUCHES);
    de_input_destroy(in);
}

TEST(input_touch, cancel_and_focus_loss) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_ON);
    ASSERT_TRUE(in != NULL);
    input_test_touch(in, 1, DE_TOUCH_DOWN, 10.0f, 10.0f);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    input_test_touch(in, 1, DE_TOUCH_CANCEL, 10.0f, 10.0f);
    input_test_frame(in);
    de_touch t;
    ASSERT_TRUE(de_touch_at(in, 0, &t));
    EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_CANCELED);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT)); /* the button cannot stay down */
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);

    /* Focus loss cancels every touch. */
    input_test_touch(in, 2, DE_TOUCH_DOWN, 10.0f, 10.0f);
    input_test_touch(in, 3, DE_TOUCH_DOWN, 60.0f, 10.0f);
    input_test_frame(in);
    de_app_event e = {.kind = DE_EV_WINDOW_FOCUS, .window = {1}, .a = 0};
    de_input_app_event(in, &e);
    input_test_frame(in);
    ASSERT_EQ(de_touch_count(in), 2u);
    for (u32 i = 0; i < 2; ++i) {
        ASSERT_TRUE(de_touch_at(in, i, &t));
        EXPECT_EQ((int)t.phase, (int)DE_INPUT_TOUCH_CANCELED);
    }
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    /* The late ups of canceled fingers are ignored. */
    input_test_touch(in, 2, DE_TOUCH_UP, 10.0f, 10.0f);
    input_test_frame(in);
    EXPECT_EQ(de_touch_count(in), 0u);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);
    de_input_destroy(in);
}

/* ---- Pointer emulation ----------------------------------------------------------------------- */

TEST(input_touch, pointer_emulation_default_by_platform) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
#if (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    EXPECT_TRUE(de_touch_pointer_emulation(in));
#else
    EXPECT_FALSE(de_touch_pointer_emulation(in));
#endif
    de_input_destroy(in);
    in = touch_input(DE_INPUT_TOUCH_POINTER_ON);
    EXPECT_TRUE(de_touch_pointer_emulation(in));
    de_input_destroy(in);
    in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    EXPECT_FALSE(de_touch_pointer_emulation(in));
    de_input_destroy(in);
}

TEST(input_touch, pointer_emulation_drives_mouse_once) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_ON);
    ASSERT_TRUE(in != NULL);

    input_test_touch(in, 5, DE_TOUCH_DOWN, 100.0f, 50.0f);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_pressed(in, DE_MOUSE_LEFT));
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    de_vec2 p = de_mouse_position(in);
    EXPECT_FLOAT_EQ(p.x, 100.0, EPS); /* points, like a real mouse */
    EXPECT_FLOAT_EQ(p.y, 50.0, EPS);
    EXPECT_EQ((int)de_input_last_device(in, NULL), (int)DE_INPUT_DEVICE_KEYBOARD_MOUSE);

    /* Exactly one left press in the raw stream: touch, move, button. */
    const de__input_event *evs = in->frame_events;
    u32 buttons = 0;
    for (u32 i = 0; i < in->frame_event_count; ++i)
        if (evs[i].kind == DE_RAW_MOUSE_BUTTON) {
            buttons++;
            EXPECT_EQ(evs[i].device, DE_INPUT_TOUCH_MOUSE_DEVICE);
            EXPECT_TRUE(evs[i].mouse_button.down);
        }
    EXPECT_EQ(buttons, 1u);
    EXPECT_EQ(in->frame_events[0].kind, DE_RAW_TOUCH);

    /* A second finger does not touch the mouse. */
    input_test_touch(in, 6, DE_TOUCH_DOWN, 300.0f, 200.0f);
    input_test_touch(in, 6, DE_TOUCH_MOVE, 310.0f, 200.0f);
    input_test_frame(in);
    p = de_mouse_position(in);
    EXPECT_FLOAT_EQ(p.x, 100.0, EPS);
    EXPECT_FALSE(de_mouse_pressed(in, DE_MOUSE_LEFT));

    input_test_touch(in, 5, DE_TOUCH_MOVE, 120.0f, 60.0f);
    input_test_frame(in);
    p = de_mouse_position(in);
    EXPECT_FLOAT_EQ(p.x, 120.0, EPS);
    de_vec2 d = de_mouse_delta(in);
    EXPECT_FLOAT_EQ(d.x, 20.0, 1e-3);
    EXPECT_FLOAT_EQ(d.y, 10.0, 1e-3);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));

    input_test_touch(in, 5, DE_TOUCH_UP, 120.0f, 60.0f);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_released(in, DE_MOUSE_LEFT));
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));

    /* No handoff: the remaining finger does not press the mouse. */
    input_test_touch(in, 6, DE_TOUCH_MOVE, 330.0f, 200.0f);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    p = de_mouse_position(in);
    EXPECT_FLOAT_EQ(p.x, 120.0, EPS);
    de_input_destroy(in);
}

TEST(input_touch, pointer_emulation_off_leaves_mouse_alone) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 50.0f);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_EQ(in->frame_event_count, 1u);

    /* Turning it off while the button is held releases the button. */
    de_touch_set_pointer_emulation(in, true);
    input_test_touch(in, 1, DE_TOUCH_UP, 100.0f, 50.0f);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT)); /* it went down before emulation was on */
    input_test_touch(in, 2, DE_TOUCH_DOWN, 100.0f, 50.0f);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    de_touch_set_pointer_emulation(in, false);
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_FALSE(de_touch_pointer_emulation(in));
    input_test_touch(in, 2, DE_TOUCH_UP, 100.0f, 50.0f);
    input_test_frame(in);
    EXPECT_FALSE(de_mouse_released(in, DE_MOUSE_LEFT));
    de_input_destroy(in);
}

/* ---- Gestures -------------------------------------------------------------------------------- */

TEST(input_touch, tap_and_double_tap) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    de_gesture g;

    input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_frame(in);
    frames(in, 3);
    input_test_touch(in, 1, DE_TOUCH_MOVE, 105.0f, 100.0f); /* inside the 10 pt slop */
    input_test_touch(in, 1, DE_TOUCH_UP, 105.0f, 100.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_TAP, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_ENDED);
    EXPECT_EQ(g.taps, 1u);
    EXPECT_EQ(g.touches, 1u);
    EXPECT_FLOAT_EQ(g.position.x, 105.0, EPS);
    EXPECT_EQ(g.window.id, 1u);

    /* Gestures last one frame. */
    input_test_frame(in);
    EXPECT_EQ(de_gestures(in, NULL), 0u);

    /* A second tap soon after, nearby: a double tap. */
    input_test_touch(in, 2, DE_TOUCH_DOWN, 110.0f, 105.0f);
    input_test_frame(in);
    input_test_touch(in, 2, DE_TOUCH_UP, 110.0f, 105.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_TAP, &g), 1u);
    EXPECT_EQ(g.taps, 2u);

    /* Too late for a triple tap: counts from 1 again. */
    frames(in, 30);
    input_test_touch(in, 3, DE_TOUCH_DOWN, 110.0f, 105.0f);
    input_test_touch(in, 3, DE_TOUCH_UP, 110.0f, 105.0f); /* down and up in one frame */
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_TAP, &g), 1u);
    EXPECT_EQ(g.taps, 1u);

    /* Too far for a double tap. */
    input_test_touch(in, 4, DE_TOUCH_DOWN, 300.0f, 105.0f);
    input_test_frame(in);
    input_test_touch(in, 4, DE_TOUCH_UP, 300.0f, 105.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_TAP, &g), 1u);
    EXPECT_EQ(g.taps, 1u);
    de_input_destroy(in);
}

TEST(input_touch, no_tap_when_moved_held_or_two_fingers) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);

    /* Moved past the slop. */
    input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_frame(in);
    input_test_touch(in, 1, DE_TOUCH_MOVE, 115.0f, 100.0f);
    input_test_touch(in, 1, DE_TOUCH_MOVE, 100.0f, 100.0f); /* and back */
    input_test_frame(in);
    input_test_touch(in, 1, DE_TOUCH_UP, 100.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);

    /* Held longer than tap_max_s (0.35 s = 21 frames), shorter than a long press. */
    input_test_touch(in, 2, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_frame(in);
    frames(in, 25);
    input_test_touch(in, 2, DE_TOUCH_UP, 100.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);
    EXPECT_EQ(count_kind(in, DE_GESTURE_LONG_PRESS, NULL), 0u);

    /* Two fingers: neither makes a tap. */
    input_test_touch(in, 3, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_touch(in, 4, DE_TOUCH_DOWN, 200.0f, 100.0f);
    input_test_frame(in);
    input_test_touch(in, 3, DE_TOUCH_UP, 100.0f, 100.0f);
    input_test_touch(in, 4, DE_TOUCH_UP, 200.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);
    de_input_destroy(in);
}

TEST(input_touch, long_press) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    de_gesture g = {0};
    input_test_touch(in, 1, DE_TOUCH_DOWN, 50.0f, 60.0f);
    input_test_frame(in);
    /* 0.5 s = 30 frames of hold. */
    u32 began_at = 0;
    for (u32 i = 1; i <= 40 && !began_at; ++i) {
        input_test_frame(in);
        if (count_kind(in, DE_GESTURE_LONG_PRESS, &g))
            began_at = i;
    }
    EXPECT_GE(began_at, 29u);
    EXPECT_LE(began_at, 31u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_BEGAN);
    EXPECT_FLOAT_EQ(g.position.x, 50.0, EPS);

    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_LONG_PRESS, NULL), 0u); /* still: no event */

    input_test_touch(in, 1, DE_TOUCH_MOVE, 80.0f, 60.0f); /* moving after it began is fine */
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_LONG_PRESS, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_CHANGED);
    EXPECT_FLOAT_EQ(g.delta.x, 30.0, 1e-3);
    EXPECT_FLOAT_EQ(g.translation.x, 30.0, 1e-3);

    input_test_touch(in, 1, DE_TOUCH_UP, 80.0f, 60.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_LONG_PRESS, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_ENDED);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);

    /* A second finger cancels a running long press. */
    input_test_touch(in, 2, DE_TOUCH_DOWN, 50.0f, 60.0f);
    input_test_frame(in);
    frames(in, 35);
    input_test_touch(in, 3, DE_TOUCH_DOWN, 150.0f, 60.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_LONG_PRESS, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_CANCELED);
    de_input_destroy(in);
}

TEST(input_touch, two_finger_pan) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    de_gesture g;
    input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_DOWN, 200.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(de_gestures(in, NULL), 0u);

    /* Midpoint moves 5 pt: below the slop. */
    input_test_touch(in, 1, DE_TOUCH_MOVE, 105.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 205.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_PAN, NULL), 0u);

    input_test_touch(in, 1, DE_TOUCH_MOVE, 112.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 212.0f, 100.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PAN, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_BEGAN);
    EXPECT_FLOAT_EQ(g.position.x, 162.0, 1e-3);
    EXPECT_FLOAT_EQ(g.translation.x, 12.0, 1e-3);
    EXPECT_EQ(g.touches, 2u);
    EXPECT_EQ(count_kind(in, DE_GESTURE_PINCH, NULL), 0u); /* the distance did not change */

    input_test_touch(in, 1, DE_TOUCH_MOVE, 112.0f, 130.0f);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 212.0f, 130.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PAN, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_CHANGED);
    EXPECT_FLOAT_EQ(g.delta.y, 30.0, 1e-3);
    EXPECT_FLOAT_EQ(g.translation.x, 12.0, 1e-3);
    EXPECT_FLOAT_EQ(g.translation.y, 30.0, 1e-3);

    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_PAN, NULL), 0u); /* no motion, no event */

    input_test_touch(in, 2, DE_TOUCH_UP, 212.0f, 130.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PAN, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_ENDED);
    EXPECT_FLOAT_EQ(g.translation.y, 30.0, 1e-3);
    de_input_destroy(in);
}

TEST(input_touch, pinch) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    de_gesture g;
    input_test_touch(in, 1, DE_TOUCH_DOWN, 150.0f, 100.0f);
    input_test_frame(in);
    input_test_touch(in, 2, DE_TOUCH_DOWN, 250.0f, 100.0f); /* 100 pt apart, midpoint 200 */
    input_test_frame(in);

    input_test_touch(in, 1, DE_TOUCH_MOVE, 125.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 275.0f, 100.0f); /* 150 pt apart, same midpoint */
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PINCH, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_BEGAN);
    EXPECT_FLOAT_EQ(g.scale, 1.5, 1e-4);
    EXPECT_FLOAT_EQ(g.position.x, 200.0, 1e-3);
    EXPECT_EQ(count_kind(in, DE_GESTURE_PAN, NULL), 0u);

    input_test_touch(in, 1, DE_TOUCH_MOVE, 100.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 300.0f, 100.0f); /* 200 pt */
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PINCH, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_CHANGED);
    EXPECT_FLOAT_EQ(g.scale, 2.0, 1e-4);
    EXPECT_FLOAT_EQ(g.scale_delta, 200.0 / 150.0, 1e-4);

    input_test_touch(in, 1, DE_TOUCH_CANCEL, 100.0f, 100.0f);
    input_test_frame(in);
    ASSERT_EQ(count_kind(in, DE_GESTURE_PINCH, &g), 1u);
    EXPECT_EQ((int)g.phase, (int)DE_GESTURE_CANCELED);
    de_input_destroy(in);
}

TEST(input_touch, thresholds_are_points_not_pixels) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    /* 8 pt = 16 px of motion at density 2: still a tap with the 10 pt slop. */
    input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_frame(in);
    input_test_touch(in, 1, DE_TOUCH_MOVE, 108.0f, 100.0f);
    input_test_touch(in, 1, DE_TOUCH_UP, 108.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 1u);

    /* A custom config applies; negatives clamp to 0. */
    de_gesture_config c = de_gesture_config_default();
    EXPECT_FLOAT_EQ(c.tap_slop_pt, 10.0, EPS);
    c.tap_slop_pt = 5.0f;
    c.long_press_s = -1.0f;
    de_gesture_config_set(in, &c);
    de_gesture_config got = de_gesture_config_get(in);
    EXPECT_FLOAT_EQ(got.tap_slop_pt, 5.0, EPS);
    EXPECT_FLOAT_EQ(got.long_press_s, 0.0, EPS);
    c.long_press_s = 0.5f;
    de_gesture_config_set(in, &c);
    frames(in, 30);
    input_test_touch(in, 2, DE_TOUCH_DOWN, 100.0f, 100.0f);
    input_test_frame(in);
    input_test_touch(in, 2, DE_TOUCH_MOVE, 108.0f, 100.0f);
    input_test_touch(in, 2, DE_TOUCH_UP, 108.0f, 100.0f);
    input_test_frame(in);
    EXPECT_EQ(count_kind(in, DE_GESTURE_TAP, NULL), 0u);
    de_input_destroy(in);
}

TEST(input_touch, gestures_are_deterministic) {
    /* The same events and frame times give the same gesture stream, bit for bit. */
    de_gesture runs[2][32];
    u32 counts[2] = {0, 0};
    for (u32 r = 0; r < 2; ++r) {
        de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
        ASSERT_TRUE(in != NULL);
        input_test_touch(in, 1, DE_TOUCH_DOWN, 100.0f, 100.0f);
        input_test_touch(in, 2, DE_TOUCH_DOWN, 180.0f, 140.0f);
        input_test_frame(in);
        for (u32 i = 0; i < 10; ++i) {
            input_test_touch(in, 1, DE_TOUCH_MOVE, 100.0f - 3.3f * (f32)i, 100.0f + 1.7f * (f32)i);
            input_test_touch(in, 2, DE_TOUCH_MOVE, 180.0f + 2.9f * (f32)i, 140.0f + 2.1f * (f32)i);
            input_test_frame(in);
            const de_gesture *g = NULL;
            const u32 n = de_gestures(in, &g);
            for (u32 k = 0; k < n && counts[r] < 32; ++k)
                runs[r][counts[r]++] = g[k];
        }
        de_input_destroy(in);
    }
    ASSERT_EQ(counts[0], counts[1]);
    EXPECT_GT(counts[0], 2u);
    EXPECT_EQ(memcmp(runs[0], runs[1], counts[0] * sizeof runs[0][0]), 0);
}

/* ---- Text input ------------------------------------------------------------------------------ */

TEST(input_touch, text_input_options_without_platform) {
    de_input *in = touch_input(DE_INPUT_TOUCH_POINTER_OFF);
    ASSERT_TRUE(in != NULL);
    de_platform_text_options o;
    memset(&o, 0, sizeof o);
    o.kind = DE_TEXT_KIND_NUMBER;
    /* No window known yet. */
    EXPECT_NE(de_text_input_start_ex(in, NULL, &o), DE_OK);
    EXPECT_NE(de_text_input_start_ex(NULL, NULL, &o), DE_OK);
    /* A window but no platform: an error, and text input stays off. */
    ASSERT_EQ(de_input_set_window(in, (de_window){1}), DE_OK);
    EXPECT_NE(de_text_input_start_ex(in, NULL, &o), DE_OK);
    de_text_input_state st;
    de_text_input_get(in, &st);
    EXPECT_FALSE(st.active);
    EXPECT_FALSE(de_text_input_screen_keyboard_shown(in));
    EXPECT_FALSE(de_text_input_screen_keyboard_shown(NULL));
    EXPECT_FALSE(de_platform_screen_keyboard_supported());
    de_text_input_stop(in); /* safe when not started */
    de_input_destroy(in);
}
