/* DENG-1327: reads the bridge the way VoiceOver does, through NSAccessibility. Runs without a
 * window server: the view has no window, so frames are in the view's own space. */
#import <AppKit/AppKit.h>
#include "a11y_cocoa.h"
#include <string.h>

void *a11y_cocoa_view(void) {
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 800, 600)];
    return (__bridge_retained void *)view;
}
void a11y_cocoa_release(void *view) {
    NSView *v = (__bridge_transfer NSView *)view;
    (void)v;
}
static void copy(char *dst, size_t size, NSString *s) {
    snprintf(dst, size, "%s", s ? s.UTF8String : "");
}
static void walk(NSArray *children, u32 depth, a11y_cocoa_item *out, u32 capacity, u32 *count,
                 NSMutableArray *flat) {
    for (id element in children) {
        if (flat)
            [flat addObject:element];
        if (out && *count < capacity) {
            a11y_cocoa_item *item = &out[*count];
            memset(item, 0, sizeof *item);
            copy(item->role, sizeof item->role, [element accessibilityRole]);
            copy(item->label, sizeof item->label, [element accessibilityLabel]);
            id value = [element accessibilityValue];
            copy(item->value, sizeof item->value,
                 [value isKindOfClass:[NSString class]] ? value : [value stringValue]);
            item->enabled = [element isAccessibilityEnabled];
            item->focused = [element isAccessibilityFocused];
            item->depth = depth;
            NSRect frame = [element accessibilityFrame];
            item->x = frame.origin.x;
            item->y = frame.origin.y;
            item->w = frame.size.width;
            item->h = frame.size.height;
        }
        ++*count;
        walk([element accessibilityChildren], depth + 1, out, capacity, count, flat);
    }
}
static NSArray *host_children(void *view) {
    NSView *v = (__bridge NSView *)view;
    NSView *host = v.subviews.lastObject;
    return host ? [host accessibilityChildren] : @[];
}
u32 a11y_cocoa_list(void *view, a11y_cocoa_item *out, u32 capacity) {
    @autoreleasepool {
        u32 count = 0;
        walk(host_children(view), 0, out, capacity, &count, nil);
        return count;
    }
}
static id element_at(void *view, u32 index) {
    NSMutableArray *flat = [NSMutableArray new];
    u32 count = 0;
    walk(host_children(view), 0, NULL, 0, &count, flat);
    return index < flat.count ? flat[index] : nil;
}
bool a11y_cocoa_press(void *view, u32 index) {
    @autoreleasepool {
        id e = element_at(view, index);
        return e && [e accessibilityPerformPress];
    }
}
bool a11y_cocoa_increment(void *view, u32 index) {
    @autoreleasepool {
        id e = element_at(view, index);
        return e && [e accessibilityPerformIncrement];
    }
}
bool a11y_cocoa_decrement(void *view, u32 index) {
    @autoreleasepool {
        id e = element_at(view, index);
        return e && [e accessibilityPerformDecrement];
    }
}
