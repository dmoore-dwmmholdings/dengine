/* a11y_appkit.m: the macOS accessibility bridge (DENG-1327). Compiled with -fobjc-arc.
 *
 * A transparent, flipped NSView ("host") is added on top of the window's content view. It never
 * takes the mouse (hitTest: is nil). Its accessibilityChildren are NSAccessibilityElement
 * subclasses, one per de_a11y_node, so VoiceOver finds buttons, text, lists, sliders and
 * checkboxes and can press them. An identical tree is a no-op, so a steady UI does nothing here
 * per frame. Main thread only. */
#import <AppKit/AppKit.h>
#include "platform/a11y_internal.h"
#include <dengine/de_debug.h>
#include <stdlib.h>
#include <string.h>

@class DeA11yBridge;

@interface DeA11yHost : NSView
@property(nonatomic, strong) NSArray *topLevel;
@end

@interface DeA11yElement : NSAccessibilityElement
@property(nonatomic, weak) DeA11yBridge *bridge;
@property(nonatomic, weak) DeA11yHost *host;
@property(nonatomic, weak) DeA11yElement *parentElement;
@property(nonatomic, strong) NSArray *kids;
@property(nonatomic) u64 nodeId;
@property(nonatomic) de_a11y_role nodeRole;
@property(nonatomic) u32 nodeActions, nodeFlags;
@property(nonatomic, copy) NSString *nodeLabel, *nodeHint;
@property(nonatomic) NSRect viewRect; /* host view coordinates (flipped: origin top-left) */
@property(nonatomic) f32 nodeValue, nodeMin, nodeMax;
@end

@interface DeA11yBridge : NSObject {
@public
    de_a11y_action_fn action;
    void *user;
    de_a11y_node *last; /* last accepted tree, label pointers cleared */
    NSArray<NSString *> *lastLabels;
    u32 lastCount, lastCapacity;
    f32 lastScale;
    u64 lastFocus;
}
@property(nonatomic, strong) DeA11yHost *host;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, DeA11yElement *> *elements;
@end

@implementation DeA11yHost
- (BOOL)isFlipped {
    return YES;
}
- (NSView *)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
- (BOOL)isAccessibilityElement {
    return YES;
}
- (NSAccessibilityRole)accessibilityRole {
    return NSAccessibilityGroupRole;
}
- (NSString *)accessibilityLabel {
    return @"User interface";
}
- (NSArray *)accessibilityChildren {
    return self.topLevel ? self.topLevel : @[];
}
@end

@implementation DeA11yElement
- (NSAccessibilityRole)accessibilityRole {
    switch (self.nodeRole) {
    case DE_A11Y_ROLE_BUTTON:
        return NSAccessibilityButtonRole;
    case DE_A11Y_ROLE_TEXT:
        return NSAccessibilityStaticTextRole;
    case DE_A11Y_ROLE_LIST:
        return NSAccessibilityListRole;
    case DE_A11Y_ROLE_SLIDER:
        return NSAccessibilitySliderRole;
    case DE_A11Y_ROLE_CHECKBOX:
        return NSAccessibilityCheckBoxRole;
    default:
        return NSAccessibilityGroupRole;
    }
}
- (NSString *)accessibilityLabel {
    return self.nodeRole == DE_A11Y_ROLE_TEXT ? nil : self.nodeLabel;
}
- (NSString *)accessibilityPlaceholderValue {
    return self.nodeRole == DE_A11Y_ROLE_TEXT ? self.nodeHint : nil;
}
- (NSString *)accessibilityHelp {
    return self.nodeHint;
}
- (id)accessibilityValue {
    switch (self.nodeRole) {
    case DE_A11Y_ROLE_TEXT:
        return self.nodeLabel;
    case DE_A11Y_ROLE_CHECKBOX:
        return @((self.nodeFlags & DE_A11Y_CHECKED) ? 1 : 0);
    case DE_A11Y_ROLE_SLIDER:
        return @(self.nodeValue);
    default:
        return nil;
    }
}
- (id)accessibilityMinValue {
    return self.nodeRole == DE_A11Y_ROLE_SLIDER ? @(self.nodeMin) : nil;
}
- (id)accessibilityMaxValue {
    return self.nodeRole == DE_A11Y_ROLE_SLIDER ? @(self.nodeMax) : nil;
}
- (BOOL)isAccessibilityEnabled {
    return !(self.nodeFlags & DE_A11Y_DISABLED);
}
- (BOOL)isAccessibilityFocused {
    return (self.nodeFlags & DE_A11Y_FOCUSED) != 0;
}
- (id)accessibilityParent {
    return self.parentElement ? (id)self.parentElement : (id)self.host;
}
- (NSArray *)accessibilityChildren {
    return self.kids ? self.kids : @[];
}
- (NSRect)accessibilityFrame {
    NSView *host = self.host;
    if (!host)
        return self.viewRect;
    NSRect inWindow = [host convertRect:self.viewRect toView:nil];
    return host.window ? [host.window convertRectToScreen:inWindow] : inWindow;
}
- (BOOL)perform:(de_a11y_action)act {
    DeA11yBridge *b = self.bridge;
    if (!b || !b->action || !(self.nodeActions & act) || (self.nodeFlags & DE_A11Y_DISABLED))
        return NO;
    return b->action(b->user, self.nodeId, act);
}
- (BOOL)accessibilityPerformPress {
    return [self perform:DE_A11Y_ACTION_PRESS];
}
- (BOOL)accessibilityPerformIncrement {
    return [self perform:DE_A11Y_ACTION_INCREMENT];
}
- (BOOL)accessibilityPerformDecrement {
    return [self perform:DE_A11Y_ACTION_DECREMENT];
}
@end

@implementation DeA11yBridge
- (void)dealloc {
    free(last);
}
@end

static NSString *label_of(const de_a11y_node *n) {
    return n->label && n->label[0] ? [NSString stringWithUTF8String:n->label] : nil;
}

static NSString *hint_of(const de_a11y_node *n) {
    return n->hint && n->hint[0] ? [NSString stringWithUTF8String:n->hint] : nil;
}
/* Label and hint as one string: what same_tree compares against the last accepted tree. */
static NSString *snapshot_of(const de_a11y_node *n) {
    NSString *label = label_of(n), *hint = hint_of(n);
    return [NSString stringWithFormat:@"%@\x1f%@", label ? label : @"", hint ? hint : @""];
}

static bool node_eq(const de_a11y_node *a, const de_a11y_node *b) {
    return a->id == b->id && a->parent == b->parent && a->role == b->role &&
           a->actions == b->actions && a->flags == b->flags && a->x == b->x && a->y == b->y &&
           a->w == b->w && a->h == b->h && a->value == b->value && a->min == b->min &&
           a->max == b->max;
}

/* Same structure and content as the last accepted tree? */
static bool same_tree(DeA11yBridge *b, const de_a11y_node *nodes, u32 count, f32 scale) {
    if (b->lastCount != count || b->lastScale != scale)
        return false;
    for (u32 i = 0; i < count; ++i) {
        if (!node_eq(&nodes[i], &b->last[i]) ||
            ![b->lastLabels[i] isEqualToString:snapshot_of(&nodes[i])])
            return false;
    }
    return true;
}

static de_result make_bridge(NSView *view, de_a11y_action_fn action, void *user,
                             de_platform_a11y **out) {
    if (!out || !action)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_create: null out or action");
    *out = NULL;
    if (![view isKindOfClass:[NSView class]])
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_create: not an NSView");
    DeA11yBridge *b = [DeA11yBridge new];
    b->action = action;
    b->user = user;
    b->lastLabels = @[];
    b.elements = [NSMutableDictionary new];
    b.host = [[DeA11yHost alloc] initWithFrame:view.bounds];
    b.host.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [view addSubview:b.host];
    *out = (__bridge_retained de_platform_a11y *)b;
    return DE_OK;
}

de_result de_platform_a11y_create_view(void *ns_view, de_a11y_action_fn action, void *user,
                                       de_platform_a11y **out) {
    @autoreleasepool {
        return make_bridge((__bridge NSView *)ns_view, action, user, out);
    }
}

de_result de__a11y_appkit_create_window(void *ns_window, de_a11y_action_fn action, void *user,
                                        de_platform_a11y **out) {
    @autoreleasepool {
        NSWindow *window = (__bridge NSWindow *)ns_window;
        if (![window isKindOfClass:[NSWindow class]] || !window.contentView) {
            if (out)
                *out = NULL;
            return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: window has no content view");
        }
        return make_bridge(window.contentView, action, user, out);
    }
}

de_result de_platform_a11y_set(de_platform_a11y *a11y, const de_a11y_node *nodes, u32 count,
                               f32 pixels_per_point) {
    if (!a11y || (count && !nodes))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_set: null argument");
    DeA11yBridge *b = (__bridge DeA11yBridge *)a11y;
    f32 scale = pixels_per_point > 0 ? pixels_per_point : 1.f;
    if (same_tree(b, nodes, count, scale))
        return DE_OK;
    @autoreleasepool {
        NSMutableDictionary<NSNumber *, DeA11yElement *> *next = [NSMutableDictionary new];
        NSMutableArray *labels = [NSMutableArray arrayWithCapacity:count];
        NSMutableArray *top = [NSMutableArray new];
        NSMutableDictionary<NSNumber *, NSMutableArray *> *kids = [NSMutableDictionary new];
        u64 focus = 0;
        for (u32 i = 0; i < count; ++i) {
            const de_a11y_node *n = &nodes[i];
            NSNumber *key = @(n->id);
            if (!n->id || next[key])
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_set: bad or duplicate id");
            DeA11yElement *e = b.elements[key];
            if (!e) {
                e = [DeA11yElement new];
                e.bridge = b;
                e.nodeId = n->id;
            }
            e.host = b.host;
            e.nodeRole = n->role;
            e.nodeActions = n->actions;
            e.nodeFlags = n->flags;
            e.nodeLabel = label_of(n);
            e.nodeHint = hint_of(n);
            e.nodeValue = n->value;
            e.nodeMin = n->min;
            e.nodeMax = n->max;
            e.viewRect = NSMakeRect(n->x / scale, n->y / scale, n->w / scale, n->h / scale);
            next[key] = e;
            [labels addObject:snapshot_of(n)];
            if (n->flags & DE_A11Y_FOCUSED)
                focus = n->id;
            DeA11yElement *parent = n->parent ? next[@(n->parent)] : nil;
            if (parent) {
                e.parentElement = parent;
                NSMutableArray *list = kids[@(n->parent)];
                if (!list)
                    kids[@(n->parent)] = list = [NSMutableArray new];
                [list addObject:e];
            } else {
                e.parentElement = nil;
                [top addObject:e];
            }
        }
        for (NSNumber *key in next)
            next[key].kids = kids[key];
        b.elements = next;
        b.host.topLevel = top;

        if (count > b->lastCapacity) {
            u32 cap = b->lastCapacity ? b->lastCapacity : 16;
            while (cap < count)
                cap *= 2;
            de_a11y_node *grown = realloc(b->last, (size_t)cap * sizeof *grown);
            if (!grown)
                return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_platform_a11y_set: out of memory");
            b->last = grown;
            b->lastCapacity = cap;
        }
        for (u32 i = 0; i < count; ++i) {
            b->last[i] = nodes[i];
            b->last[i].label = NULL;
            b->last[i].hint = NULL;
        }
        b->lastLabels = labels;
        b->lastCount = count;
        b->lastScale = scale;
        NSAccessibilityPostNotification(b.host, NSAccessibilityLayoutChangedNotification);
        if (focus != b->lastFocus && focus) {
            DeA11yElement *e = next[@(focus)];
            if (e)
                NSAccessibilityPostNotification(e, NSAccessibilityFocusedUIElementChangedNotification);
        }
        b->lastFocus = focus;
    }
    return DE_OK;
}

void de_platform_a11y_destroy(de_platform_a11y *a11y) {
    if (!a11y)
        return;
    @autoreleasepool {
        DeA11yBridge *b = (__bridge_transfer DeA11yBridge *)a11y;
        b.host.topLevel = nil;
        for (DeA11yElement *e in b.elements.allValues) {
            e.bridge = nil;
            e.kids = nil;
        }
        [b.host removeFromSuperview];
        b.elements = nil;
    }
}
