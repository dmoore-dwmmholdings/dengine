/* test_inject_public.c: the public input injection API (DENG-1238). Events are queued with
 * de_input_inject_* and applied by the next frame step, exactly as platform events are. */
#include "input_test_util.h"

#include "de_test.h"

#include <string.h>

TEST(input_inject_public, key_frame_semantics) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_frame(in);

    /* Nothing is applied at the call. */
    de_input_inject_key(in, DE_KEY_W, true, false, 0);
    EXPECT_FALSE(de_key_down(in, DE_KEY_W));
    input_test_frame(in);
    EXPECT_TRUE(de_key_down(in, DE_KEY_W));
    EXPECT_TRUE(de_key_pressed(in, DE_KEY_W));

    /* Held: no new edge. */
    input_test_frame(in);
    EXPECT_TRUE(de_key_down(in, DE_KEY_W));
    EXPECT_FALSE(de_key_pressed(in, DE_KEY_W));

    de_input_inject_key(in, DE_KEY_W, false, false, 0);
    input_test_frame(in);
    EXPECT_FALSE(de_key_down(in, DE_KEY_W));
    EXPECT_TRUE(de_key_released(in, DE_KEY_W));
    input_test_frame(in);
    EXPECT_FALSE(de_key_released(in, DE_KEY_W));

    /* A down and an up in one frame give both edges and end up. */
    de_input_inject_key(in, DE_KEY_E, true, false, 0);
    de_input_inject_key(in, DE_KEY_E, false, false, 0);
    input_test_frame(in);
    EXPECT_FALSE(de_key_down(in, DE_KEY_E));
    EXPECT_TRUE(de_key_pressed(in, DE_KEY_E));
    EXPECT_TRUE(de_key_released(in, DE_KEY_E));

    /* NULL arguments do nothing. */
    de_input_inject_key(NULL, DE_KEY_W, true, false, 0);
    de_input_inject_raw(NULL, NULL);
    de_input_inject_raw(in, NULL);
    EXPECT_EQ(de_input_injected_dropped(NULL), 0u);
    de_input_destroy(in);
}

TEST(input_inject_public, pointer) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_frame(in);

    de_input_inject_mouse_move(in, 30.0f, 40.0f, 5.0f, -2.0f);
    de_input_inject_mouse_button(in, DE_MOUSE_LEFT, true, 30.0f, 40.0f, 0);
    de_input_inject_mouse_wheel(in, 0.0f, 2.0f, 30.0f, 40.0f);
    input_test_frame(in);
    EXPECT_FLOAT_EQ(de_mouse_position(in).x, 30.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_mouse_position(in).y, 40.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_mouse_delta(in).x, 5.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_mouse_delta(in).y, -2.0f, 1e-6f);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_TRUE(de_mouse_pressed(in, DE_MOUSE_LEFT));
    EXPECT_FLOAT_EQ(de_mouse_wheel(in).y, 2.0f, 1e-6f);

    /* Deltas and wheel last one frame. */
    input_test_frame(in);
    EXPECT_FLOAT_EQ(de_mouse_delta(in).x, 0.0f, 1e-6f);
    EXPECT_FLOAT_EQ(de_mouse_wheel(in).y, 0.0f, 1e-6f);
    EXPECT_TRUE(de_mouse_down(in, DE_MOUSE_LEFT));
    EXPECT_FALSE(de_mouse_pressed(in, DE_MOUSE_LEFT));

    de_input_inject_mouse_button(in, DE_MOUSE_LEFT, false, 30.0f, 40.0f, 1);
    input_test_frame(in);
    EXPECT_TRUE(de_mouse_released(in, DE_MOUSE_LEFT));
    EXPECT_FALSE(de_mouse_down(in, DE_MOUSE_LEFT));
    de_input_destroy(in);
}

TEST(input_inject_public, pad) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_frame(in);

    de_input_inject_pad_connect(in, 7, DE_PLATFORM_PAD_PS5, 0, "Test Pad");
    de_input_inject_pad_button(in, 7, DE_PAD_SOUTH, true);
    de_input_inject_pad_axis(in, 7, DE_AXIS_LEFT_X, 0.5f);
    de_input_inject_pad_axis(in, 7, DE_AXIS_LEFT_Y, 0.25f); /* platform +y is down */
    de_input_inject_pad_axis(in, 7, DE_AXIS_RIGHT_TRIGGER, 2.0f); /* clamped */
    input_test_frame(in);

    de_gamepad p = input_test_pad(in, 7);
    ASSERT_TRUE(de_pad_connected(in, p));
    de_gamepad_info info;
    ASSERT_TRUE(de_pad_info(in, p, &info));
    EXPECT_TRUE(strcmp(info.name, "Test Pad") == 0);
    EXPECT_TRUE(de_pad_down(in, p, DE_PAD_SOUTH));
    EXPECT_TRUE(de_pad_pressed(in, p, DE_PAD_SOUTH));
    EXPECT_FLOAT_EQ(de_pad_axis_value(in, p, DE_AXIS_LEFT_X), 0.5f, 1e-6f);
    EXPECT_FLOAT_EQ(de_pad_axis_value(in, p, DE_AXIS_LEFT_Y), -0.25f, 1e-6f);
    EXPECT_FLOAT_EQ(de_pad_axis_value(in, p, DE_AXIS_RIGHT_TRIGGER), 1.0f, 1e-6f);

    input_test_frame(in);
    EXPECT_FALSE(de_pad_pressed(in, p, DE_PAD_SOUTH));
    de_input_inject_pad_button(in, 7, DE_PAD_SOUTH, false);
    input_test_frame(in);
    EXPECT_TRUE(de_pad_released(in, p, DE_PAD_SOUTH));

    de_input_inject_pad_disconnect(in, 7);
    input_test_frame(in);
    EXPECT_FALSE(de_pad_connected(in, p));

    /* Device 0 is invalid: no pad appears. */
    de_input_inject_pad_connect(in, 0, DE_PLATFORM_PAD_PS5, 0, "none");
    input_test_frame(in);
    de_gamepad list[DE_INPUT_MAX_PADS];
    EXPECT_EQ(de_gamepad_list(in, list, DE_INPUT_MAX_PADS), 0u);
    de_input_destroy(in);
}

TEST(input_inject_public, text) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_frame(in);
    de_input_inject_text(in, "hi ");
    de_input_inject_text(in, NULL);
    de_input_inject_text(in, "");
    de_input_inject_text(in, "caf\xC3\xA9");
    input_test_frame(in);
    de_text_input_state t;
    de_text_input_get(in, &t);
    EXPECT_TRUE(strcmp(t.text, "hi caf\xC3\xA9") == 0);
    EXPECT_EQ(t.text_bytes, 8u);

    /* 40 two-byte code points are split between code points, not inside one. */
    char big[81];
    for (int i = 0; i < 40; ++i) {
        big[i * 2] = (char)0xC3;
        big[i * 2 + 1] = (char)0xA9;
    }
    big[80] = '\0';
    de_input_inject_text(in, big);
    input_test_frame(in);
    de_text_input_get(in, &t);
    EXPECT_TRUE(strcmp(t.text, big) == 0);
    de_input_destroy(in);
}

/* Public calls and the internal injection queue the same events. */
TEST(input_inject_public, same_events_as_internal) {
    de_input *a = input_test_create(NULL);
    de_input *b = input_test_create(NULL);
    ASSERT_TRUE(a != NULL && b != NULL);
    input_test_frame(a);
    input_test_frame(b);

    de_input_inject_key(a, DE_KEY_SPACE, true, false, DE_KEYMOD_LSHIFT);
    de_input_inject_mouse_button(a, DE_MOUSE_RIGHT, true, 3.0f, 4.0f, 2);
    de__input_event ev = input_test_event(DE_RAW_KEY);
    ev.key.code = DE_KEY_SPACE;
    ev.key.down = true;
    ev.key.mods = DE_KEYMOD_LSHIFT;
    de__input_inject(b, &ev);
    ev = input_test_event(DE_RAW_MOUSE_BUTTON);
    ev.mouse_button.button = DE_MOUSE_RIGHT;
    ev.mouse_button.down = true;
    ev.mouse_button.x = 3.0f;
    ev.mouse_button.y = 4.0f;
    ev.mouse_button.clicks = 2;
    de__input_inject(b, &ev);
    input_test_frame(a);
    input_test_frame(b);

    ASSERT_EQ(a->frame_event_count, 2u);
    ASSERT_EQ(b->frame_event_count, 2u);
    for (u32 i = 0; i < 2; ++i) {
        const de__input_event *x = &a->frame_events[i], *y = &b->frame_events[i];
        EXPECT_EQ((u32)x->kind, (u32)y->kind);
        EXPECT_TRUE(x->time_ns != 0);
    }
    EXPECT_EQ(a->frame_events[0].key.mods, b->frame_events[0].key.mods);
    EXPECT_EQ(a->frame_events[1].mouse_button.clicks, b->frame_events[1].mouse_button.clicks);
    EXPECT_FLOAT_EQ(a->frame_events[1].mouse_button.x, b->frame_events[1].mouse_button.x, 1e-6f);
    de_input_destroy(a);
    de_input_destroy(b);
}

TEST(input_inject_public, raw_and_queue_limit) {
    de_input *in = input_test_create(NULL);
    ASSERT_TRUE(in != NULL);
    input_test_frame(in);

    de_raw_input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = DE_RAW_KEY;
    ev.key.code = DE_KEY_Q;
    ev.key.down = true;
    de_input_inject_raw(in, &ev);
    input_test_frame(in);
    EXPECT_TRUE(de_key_pressed(in, DE_KEY_Q));
    ASSERT_EQ(in->frame_event_count, 1u);
    EXPECT_TRUE(in->frame_events[0].time_ns != 0); /* stamped */

    for (u32 i = 0; i < DE__INPUT_INJECT_CAP + 10; ++i)
        de_input_inject_key(in, DE_KEY_A, (i & 1u) == 0, false, 0);
    EXPECT_EQ(de_input_injected_dropped(in), 10u);
    de_input_destroy(in);
}
