/* haptics_uikit.m: device haptics on iOS and iPadOS with UIFeedbackGenerator (de_haptics.h,
 * DENG-983). Compiled with -fobjc-arc.
 *
 * UIKit requires feedback generators to be used on the main thread. Every call here runs its work
 * on the main queue: at once when the caller is already on the main thread, else queued with
 * dispatch_async. Generators are created lazily on the main thread and kept, so prepare can warm
 * them. Support is CoreHaptics' hardware report, read once and cached; it is safe on any thread.
 */
#include "platform/haptics_internal.h"

#import <CoreHaptics/CoreHaptics.h>
#import <UIKit/UIKit.h>

static UIImpactFeedbackGenerator *g_impact[5];
static UINotificationFeedbackGenerator *g_notify;
static UISelectionFeedbackGenerator *g_select;

static void de__on_main(void (^block)(void)) {
    if ([NSThread isMainThread])
        block();
    else
        dispatch_async(dispatch_get_main_queue(), block);
}

static UIImpactFeedbackStyle de__ui_style(de_haptic_impact_style s) {
    switch (s) {
    case DE_HAPTIC_IMPACT_LIGHT: return UIImpactFeedbackStyleLight;
    case DE_HAPTIC_IMPACT_MEDIUM: return UIImpactFeedbackStyleMedium;
    case DE_HAPTIC_IMPACT_HEAVY: return UIImpactFeedbackStyleHeavy;
    case DE_HAPTIC_IMPACT_SOFT: return UIImpactFeedbackStyleSoft;
    case DE_HAPTIC_IMPACT_RIGID: return UIImpactFeedbackStyleRigid;
    }
    return UIImpactFeedbackStyleMedium;
}

/* Main thread only. */
static UIImpactFeedbackGenerator *de__impact_gen(de_haptic_impact_style s) {
    if (g_impact[s] == nil)
        g_impact[s] = [[UIImpactFeedbackGenerator alloc] initWithStyle:de__ui_style(s)];
    return g_impact[s];
}
static UINotificationFeedbackGenerator *de__notify_gen(void) {
    if (g_notify == nil)
        g_notify = [UINotificationFeedbackGenerator new];
    return g_notify;
}
static UISelectionFeedbackGenerator *de__select_gen(void) {
    if (g_select == nil)
        g_select = [UISelectionFeedbackGenerator new];
    return g_select;
}

bool de_haptics_is_supported(void) {
    /* CoreHaptics reports the hardware; the Simulator and iPads without a haptic engine say no. */
    static dispatch_once_t once;
    static bool supported;
    dispatch_once(&once, ^{
      supported = CHHapticEngine.capabilitiesForHardware.supportsHaptics;
    });
    return supported;
}

de_result de_haptics_impact(de_haptic_impact_style style, f32 intensity) {
    DE_TRY(de_haptics_validate_impact(style, intensity));
    if (!de_haptics_is_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_haptics_impact: this device has no haptics");
    de__on_main(^{
      [de__impact_gen(style) impactOccurredWithIntensity:intensity];
    });
    return DE_OK;
}

de_result de_haptics_notification(de_haptic_notify_type type) {
    DE_TRY(de__haptics_check_notify(type));
    if (!de_haptics_is_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_haptics_notification: this device has no haptics");
    de__on_main(^{
      UINotificationFeedbackType t = UINotificationFeedbackTypeSuccess;
      if (type == DE_HAPTIC_NOTIFY_WARNING)
          t = UINotificationFeedbackTypeWarning;
      else if (type == DE_HAPTIC_NOTIFY_ERROR)
          t = UINotificationFeedbackTypeError;
      [de__notify_gen() notificationOccurred:t];
    });
    return DE_OK;
}

de_result de_haptics_selection(void) {
    if (!de_haptics_is_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_haptics_selection: this device has no haptics");
    de__on_main(^{
      [de__select_gen() selectionChanged];
    });
    return DE_OK;
}

de_result de_haptics_prepare(void) {
    if (!de_haptics_is_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_haptics_prepare: this device has no haptics");
    de__on_main(^{
      [de__select_gen() prepare];
      [de__notify_gen() prepare];
      for (int i = 0; i <= DE_HAPTIC_IMPACT_RIGID; i++)
          [de__impact_gen((de_haptic_impact_style)i) prepare];
    });
    return DE_OK;
}
