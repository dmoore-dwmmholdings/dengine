# Pen

DENG-961. The API is the "Pen" section of `include/dengine/de_input.h` and
`de_ui_pen_last()` / `de_ui_set_pen_native()` in `include/dengine/de_ui.h`. The code is
`src/input/pen.c` and the pen route in `src/ui/input/pointer.c`. The platform side is
`src/platform/sdl/input_sdl.c`. The tests are `tests/unit/input/test_pen.c` and the
`native_pen_*` tests in `tests/unit/ui/test_pointer.c`.

## Event flow

1. SDL makes `SDL_EVENT_PEN_*` events: Apple Pencil on iPadOS (touches and the hover
   recognizer), tablets on macOS, Windows Ink (`WM_POINTER`) on Windows.
2. `input_sdl.c` writes `DE_RAW_PEN` raw events (`de_raw_pen`): proximity in or out, down, up,
   motion, one changed axis (pressure, tilt, distance, rotation) or a barrel button. The window
   position is in logical points. SDL's pen-to-touch events are off
   (`SDL_HINT_PEN_TOUCH_EVENTS` is `"0"`) and its pen-to-mouse events are dropped
   (`SDL_PEN_MOUSEID`).
3. `de_input_begin_frame()` applies them in `pen.c`: it updates `de_pen` (altitude and azimuth
   are derived from the tilt), appends `de_pen_event` entries (hover enter, move, leave, down,
   move, up, cancel) and, with pointer emulation on, makes mouse events from device
   `DE_INPUT_PEN_MOUSE_DEVICE`.
4. The `de_ui` PreUpdate pass routes the frame's pen events as pointer kind `PEN`. While a pen
   event arrives, the emulated mouse is not routed again.

## Rules

- A pen that sends DOWN with no hover gets a made-up HOVER_ENTER before it.
- A pen without a pressure axis has pressure 1 while down.
- A PROXIMITY_OUT while down is a CANCEL, then a HOVER_LEAVE. A focus loss is a CANCEL.
- After a pen leaves range, the mouse it left behind does not bring the hover back until the real
  mouse moves or clicks.
- A host that calls `de_ui_pointer_inject()` with kind `PEN` turns the native route off for that
  UI, so a host that injects by hand does not route the pen twice.

## Not verified

Apple Pencil on a real iPad (pressure, tilt, hover) and a real tablet are owner device tests. The
tests use synthetic events.
