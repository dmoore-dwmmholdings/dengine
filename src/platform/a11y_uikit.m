/* a11y_uikit.m: the iOS and iPadOS accessibility bridge (DENG-1337), the UIKit twin of
 * a11y_appkit.m. Compiled with -fobjc-arc.
 *
 * A transparent, non-interactive UIView ("host") is added over the game view. Its
 * accessibilityElements are UIAccessibilityElement subclasses, one per de_a11y_node, so
 * VoiceOver finds buttons, text, lists, sliders and checkboxes and can activate them. A node with
 * children is a container (not an element itself); a list is an accessibility list container.
 * Frames are converted to screen coordinates when VoiceOver asks. An identical tree is a no-op,
 * so a steady UI does nothing here per frame. Layout and focus changes are posted as
 * UIAccessibility notifications. Main thread only. */
#import <UIKit/UIKit.h>
#include "platform/a11y_internal.h"
#include <dengine/de_debug.h>
#include <stdlib.h>
#include <string.h>

@class DeA11yBridge;

@interface DeA11yHost : UIView
@property(nonatomic, strong) NSArray *topLevel;
@end

@interface DeA11yElement : UIAccessibilityElement
@property(nonatomic, weak) DeA11yBridge *bridge;
@property(nonatomic, weak) DeA11yHost *host;
@property(nonatomic, strong) NSArray *kids;
@property(nonatomic) u64 nodeId;
@property(nonatomic) de_a11y_role nodeRole;
@property(nonatomic) u32 nodeActions, nodeFlags;
@property(nonatomic, copy) NSString *nodeLabel, *nodeHint;
@property(nonatomic) CGRect viewRect; /* host view coordinates (origin top-left, points) */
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
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event {
    (void)point;
    (void)event;
    return nil;
}
- (BOOL)isAccessibilityElement {
    return NO;
}
- (NSArray *)accessibilityElements {
    return self.topLevel ? self.topLevel : @[];
}
@end

@implementation DeA11yElement
- (BOOL)isContainer {
    return self.kids.count > 0 || self.nodeRole == DE_A11Y_ROLE_LIST;
}
- (BOOL)isAccessibilityElement {
    return ![self isContainer];
}
- (UIAccessibilityTraits)accessibilityTraits {
    UIAccessibilityTraits t = UIAccessibilityTraitNone;
    switch (self.nodeRole) {
    case DE_A11Y_ROLE_BUTTON:
        t |= UIAccessibilityTraitButton;
        break;
    case DE_A11Y_ROLE_TEXT:
        t |= UIAccessibilityTraitStaticText;
        break;
    case DE_A11Y_ROLE_SLIDER:
        t |= UIAccessibilityTraitAdjustable;
        break;
    case DE_A11Y_ROLE_CHECKBOX:
        t |= UIAccessibilityTraitButton;
        if (@available(iOS 17.0, *))
            t |= UIAccessibilityTraitToggleButton;
        if (self.nodeFlags & DE_A11Y_CHECKED)
            t |= UIAccessibilityTraitSelected;
        break;
    default:
        break;
    }
    if (self.nodeFlags & DE_A11Y_DISABLED)
        t |= UIAccessibilityTraitNotEnabled;
    return t;
}
- (UIAccessibilityContainerType)accessibilityContainerType {
    if (![self isContainer])
        return UIAccessibilityContainerTypeNone;
    return self.nodeRole == DE_A11Y_ROLE_LIST ? UIAccessibilityContainerTypeList
                                              : UIAccessibilityContainerTypeSemanticGroup;
}
- (NSString *)accessibilityLabel {
    return self.nodeLabel;
}
- (NSString *)accessibilityHint {
    return self.nodeHint;
}
- (NSString *)accessibilityValue {
    switch (self.nodeRole) {
    case DE_A11Y_ROLE_CHECKBOX:
        return (self.nodeFlags & DE_A11Y_CHECKED) ? @"1" : @"0";
    case DE_A11Y_ROLE_SLIDER:
        return [NSString stringWithFormat:@"%g", (double)self.nodeValue];
    default:
        return nil;
    }
}
- (NSArray *)accessibilityElements {
    return self.kids ? self.kids : @[];
}
- (CGRect)accessibilityFrame {
    UIView *host = self.host;
    if (!host)
        return self.viewRect;
    return UIAccessibilityConvertFrameToScreenCoordinates(self.viewRect, host);
}
- (BOOL)perform:(de_a11y_action)act {
    DeA11yBridge *b = self.bridge;
    if (!b || !b->action || !(self.nodeActions & act) || (self.nodeFlags & DE_A11Y_DISABLED))
        return NO;
    return b->action(b->user, self.nodeId, act);
}
- (BOOL)accessibilityActivate {
    return [self perform:DE_A11Y_ACTION_PRESS];
}
- (void)accessibilityIncrement {
    (void)[self perform:DE_A11Y_ACTION_INCREMENT];
}
- (void)accessibilityDecrement {
    (void)[self perform:DE_A11Y_ACTION_DECREMENT];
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

static de_result make_bridge(UIView *view, de_a11y_action_fn action, void *user,
                             de_platform_a11y **out) {
    if (!out || !action)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_create: null out or action");
    *out = NULL;
    if (![view isKindOfClass:[UIView class]])
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_platform_a11y_create: not a UIView");
    DeA11yBridge *b = [DeA11yBridge new];
    b->action = action;
    b->user = user;
    b->lastLabels = @[];
    b.elements = [NSMutableDictionary new];
    b.host = [[DeA11yHost alloc] initWithFrame:view.bounds];
    b.host.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    b.host.userInteractionEnabled = NO;
    b.host.backgroundColor = [UIColor clearColor];
    [view addSubview:b.host];
    /* The game view is not itself an element; its accessibility tree is the host's. */
    view.accessibilityElements = @[ b.host ];
    *out = (__bridge_retained de_platform_a11y *)b;
    return DE_OK;
}

de_result de_platform_a11y_create_view(void *ui_view, de_a11y_action_fn action, void *user,
                                       de_platform_a11y **out) {
    @autoreleasepool {
        return make_bridge((__bridge UIView *)ui_view, action, user, out);
    }
}

de_result de__a11y_uikit_create_window(void *ui_window, de_a11y_action_fn action, void *user,
                                       de_platform_a11y **out) {
    @autoreleasepool {
        UIWindow *window = (__bridge UIWindow *)ui_window;
        if (![window isKindOfClass:[UIWindow class]]) {
            if (out)
                *out = NULL;
            return DE_FAIL(DE_ERR_UNSUPPORTED, "de_platform_a11y_create: no UIWindow");
        }
        UIView *view = window.rootViewController.view ? window.rootViewController.view : window;
        return make_bridge(view, action, user, out);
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
                e = [[DeA11yElement alloc] initWithAccessibilityContainer:b.host];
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
            e.viewRect = CGRectMake(n->x / scale, n->y / scale, n->w / scale, n->h / scale);
            next[key] = e;
            [labels addObject:snapshot_of(n)];
            if (n->flags & DE_A11Y_FOCUSED)
                focus = n->id;
            DeA11yElement *parent = n->parent ? next[@(n->parent)] : nil;
            if (parent) {
                e.accessibilityContainer = parent;
                NSMutableArray *list = kids[@(n->parent)];
                if (!list)
                    kids[@(n->parent)] = list = [NSMutableArray new];
                [list addObject:e];
            } else {
                e.accessibilityContainer = b.host;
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
        DeA11yElement *focused = (focus && focus != b->lastFocus) ? next[@(focus)] : nil;
        /* Layout changed; when focus moved, VoiceOver is pointed at the new element. */
        UIAccessibilityPostNotification(UIAccessibilityLayoutChangedNotification,
                                        focused && focused.isAccessibilityElement ? (id)focused
                                                                                  : nil);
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
        UIView *parent = b.host.superview;
        if (parent.accessibilityElements.firstObject == b.host)
            parent.accessibilityElements = nil;
        [b.host removeFromSuperview];
        b.elements = nil;
    }
}
