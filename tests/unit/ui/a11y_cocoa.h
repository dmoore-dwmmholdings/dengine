#ifndef DE_TEST_A11Y_COCOA_H
#define DE_TEST_A11Y_COCOA_H
#include <dengine/de_base.h>

/* What an NSAccessibility client sees of one element (macOS only, a11y_cocoa.m). */
typedef struct a11y_cocoa_item {
    char role[48];
    char label[128];
    char value[64];
    bool enabled, focused;
    u32 depth;
    double x, y, w, h; /* accessibilityFrame */
} a11y_cocoa_item;

/* A plain NSView of 800x600 points, no window and no window server. Retained. */
void *a11y_cocoa_view(void);
void a11y_cocoa_release(void *view);
/* Walks the accessibility children of the view's last subview (the bridge) in pre-order. */
u32 a11y_cocoa_list(void *view, a11y_cocoa_item *out, u32 capacity);
/* Asks element `index` (as listed) for a press, increment or decrement. */
bool a11y_cocoa_press(void *view, u32 index);
bool a11y_cocoa_increment(void *view, u32 index);
bool a11y_cocoa_decrement(void *view, u32 index);
#endif
