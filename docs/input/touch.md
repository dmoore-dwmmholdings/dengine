# Touch, gestures and text input

DENG-887. The API is the "Touch" and "Gestures" sections of `include/dengine/de_input.h`, and
`de_text_input_start_ex()`. The code is `src/input/touch.c`. The platform side is
`src/platform/sdl/input_sdl.c`. The tests are `tests/unit/input/test_touch.c` and
`devices.touch_events` in `tests/unit/platform/test_devices.c`.

## Event flow

1. The SDL event pump gets `SDL_EVENT_FINGER_DOWN`, `_MOTION`, `_UP` and `_CANCELED`.
2. `input_sdl.c` writes a `DE_RAW_TOUCH` raw event (`de_raw_touch`): finger id, normalized
   x and y, pressure, phase, and the window size in points and its pixel density.
3. `de_input_begin_frame()` applies the raw events. The touch state is updated, pointer
   emulation runs, then the gesture recognizers run.

The platform drops these touches:

- touches from a device that is not `SDL_TOUCH_DEVICE_DIRECT` (trackpads and unknown devices);
- `SDL_MOUSE_TOUCHID` and `SDL_PEN_TOUCHID` touches (SDL made them from a mouse or a pen).

It also drops mouse events with `which == SDL_TOUCH_MOUSEID`. `de_platform_devices_init()` sets
`SDL_HINT_TOUCH_MOUSE_EVENTS` and `SDL_HINT_MOUSE_TOUCH_EVENTS` to `"0"`. Thus SDL makes no
mouse events from touches, and the engine is the only source of an emulated pointer. A pointer
event cannot fire two times.

## Touches

`de_touch_count()` and `de_touch_at()` give the touches of this frame, oldest first.
`de_touch_find()` finds a touch by device and finger id. At most `DE_INPUT_MAX_TOUCHES` (16)
touches are tracked. More are dropped.

Each `de_touch` has:

| Field | Meaning |
| :- | :- |
| `id`, `device` | SDL finger id and touch device. The pair is unique. |
| `phase` | `BEGAN`, `MOVED`, `STATIONARY`, `ENDED` or `CANCELED`. |
| `position` | Pixels (points times pixel density). |
| `position_norm` | 0 to 1 in the window. |
| `position_pt` | Points, the same unit as mouse positions. |
| `delta`, `delta_pt` | Motion this frame, in pixels and in points. |
| `start_pt` | Where the finger went down, in points. |
| `pressure` | 0 to 1, as SDL reports it. |
| `held_seconds` | Time since the finger went down. |
| `primary` | True for the primary touch. |

An `ENDED` or `CANCELED` touch is reported for one frame, then removed. On a `CANCELED` touch,
do not act (for example, do not fire a button).

The **primary touch** is the first finger that goes down on an empty screen. When it goes up,
no other touch becomes primary. The next primary is the first finger after all fingers are up.

When the window loses focus, all touches are canceled.

## Pointer emulation

With pointer emulation on, the primary touch drives the mouse: it moves the mouse and holds the
left button. The mouse events come from device `DE_INPUT_TOUCH_MOUSE_DEVICE`. Thus UI and
mouse action bindings work with touch. A canceled primary touch releases the button.

`de_input_desc.touch_pointer`:

- `DE_INPUT_TOUCH_POINTER_DEFAULT`: on for iOS and Android, off for desktop.
- `DE_INPUT_TOUCH_POINTER_ON` or `_OFF`.

`de_touch_set_pointer_emulation()` changes it at run time.

## Gestures

`de_gestures()` gives the gestures of this frame. Each `de_gesture` has a kind, a phase, a
position in points, and kind-specific data.

| Kind | Phases | Rule |
| :- | :- | :- |
| `TAP` | `ENDED` only | One finger down and up, it moved at most `tap_slop_pt` and was down at most `tap_max_s`. `taps` is 2 for a double tap: a second tap in `double_tap_s` and in `double_tap_slop_pt` of the first. |
| `LONG_PRESS` | `BEGAN`, `CHANGED`, `ENDED`, `CANCELED` | One finger held `long_press_s`, it moved at most `tap_slop_pt`. A second finger cancels it. |
| `PAN` | `BEGAN`, `CHANGED`, `ENDED`, `CANCELED` | Two fingers: the midpoint moved `pan_slop_pt`. `delta` and `translation` are in points. |
| `PINCH` | `BEGAN`, `CHANGED`, `ENDED`, `CANCELED` | Two fingers: their distance changed `pinch_slop_pt`. `scale` is relative to the start; `scale_delta` is for this frame. |

All thresholds are in **points**, not pixels, so they are the same on all screen densities.
`de_gesture_config_default()` gives the defaults; `de_gesture_config_set()` changes them.

| Field | Default |
| :- | :- |
| `tap_slop_pt` | 10 |
| `tap_max_s` | 0.35 |
| `double_tap_s` | 0.3 |
| `double_tap_slop_pt` | 40 |
| `long_press_s` | 0.5 |
| `pan_slop_pt` | 10 |
| `pinch_slop_pt` | 10 |

The two-finger pair is the two oldest touches. Pan and pinch end when a finger of the pair goes
up (`ENDED`) or is canceled (`CANCELED`). Time is the frame `dt` of `de_input_begin_frame()`.
The recognizers are deterministic: the same events and the same `dt` give the same gestures.

## Text input

`de_text_input_start()`, `_area()`, `_stop()` and `_get()` are unchanged. They call
`SDL_StartTextInput()` and `SDL_StopTextInput()`. Text and IME composition (editing) events
come through `de_text_input_get()`.

`de_text_input_start_ex()` also takes `de_platform_text_options`: keyboard kind (text, name,
email, username, password, number), capitalization, autocorrect off, and multiline. On iOS and
Android these choose the on-screen keyboard. On desktop, SDL ignores them.
`de_text_input_screen_keyboard_shown()` tells if the on-screen keyboard is shown.

With no platform (headless), all text input calls are safe. Start returns
`DE_ERR_UNSUPPORTED` and nothing happens.

## Limits

- Touches do not have action bindings yet. Use the queries, the gestures, or pointer
  emulation.
- A pen is reported as SDL reports it: as a mouse.
- Touches from a desktop touchscreen do not move the mouse unless pointer emulation is on.
