/*
 * touch_inject.h: ios_sample's tap injection for the simulator tests (DENG-891). simctl cannot
 * touch the screen, so with `+sample.tap N` the game sends one finger down and up through SDL's
 * own touch path, which is the path a real UIKit touch takes into the engine's input.
 */
#ifndef IOS_SAMPLE_TOUCH_INJECT_H
#define IOS_SAMPLE_TOUCH_INJECT_H

#include <stdbool.h>

/* Sends a finger down (`down`) or up at (`x`, `y`), normalized to the window (0..1, origin top
 * left). Returns false where injection is not available (every platform but iOS). */
bool ios_sample_touch_inject(bool down, float x, float y);

#endif
