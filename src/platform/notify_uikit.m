/* notify_uikit.m: local notifications on iOS and iPadOS with UNUserNotificationCenter
 * (de_notify.h, DENG-982). Compiled with -fobjc-arc.
 *
 * The notification centre calls its completion handlers on a background queue. Every handler
 * here moves its result to the main queue (dispatch_async), which UIKit runs while
 * de_platform_pump() pumps the run loop: the permission callback and the state changes therefore
 * happen on the main thread, inside a pump, as de_notify.h promises.
 *
 * Opening the app from a notification: UIKit tells only the centre's delegate, and only if the
 * delegate is set before the app finishes launching; otherwise the tap that cold-starts the app
 * is lost. SDL owns the UIApplication delegate, so +load installs an observer for
 * UIApplicationDidFinishLaunchingNotification, which UIKit posts right after
 * application:didFinishLaunchingWithOptions: returns, before the launch completes, and the
 * observer sets the delegate. The class is in the same object file as the de_notify_* functions,
 * so it is linked whenever a game uses them.
 */
#include "platform/notify_internal.h"

#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>

@interface DeNotifyDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

static DeNotifyDelegate *g_delegate;
static id g_launch_observer;
static bool g_started;
static bool g_permission_pending;
static de_notify_permission_fn g_permission_fn;
static void *g_permission_user;

static void de__install_delegate(void) {
    if (g_delegate != nil)
        return;
    g_delegate = [DeNotifyDelegate new];
    UNUserNotificationCenter.currentNotificationCenter.delegate = g_delegate;
}

static de_notify_permission de__from_status(UNAuthorizationStatus s) {
    switch (s) {
    case UNAuthorizationStatusNotDetermined:
        return DE_NOTIFY_PERMISSION_NOT_DETERMINED;
    case UNAuthorizationStatusDenied:
        return DE_NOTIFY_PERMISSION_DENIED;
    case UNAuthorizationStatusAuthorized:
        return DE_NOTIFY_PERMISSION_AUTHORIZED;
    case UNAuthorizationStatusProvisional:
        return DE_NOTIFY_PERMISSION_PROVISIONAL;
    case UNAuthorizationStatusEphemeral:
        return DE_NOTIFY_PERMISSION_EPHEMERAL;
    }
    return DE_NOTIFY_PERMISSION_UNKNOWN;
}

/* Reads the settings, then on the main queue stores the state and runs `done` (may be nil). */
static void de__read_permission(void (^done)(de_notify_permission state)) {
    [UNUserNotificationCenter.currentNotificationCenter
        getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
          const de_notify_permission state = de__from_status(settings.authorizationStatus);
          dispatch_async(dispatch_get_main_queue(), ^{
            de__notify_set_permission(state);
            if (done != nil)
                done(state);
          });
        }];
}

/* First use: the delegate (in case the launch observer did not run, e.g. a late dlopen) and
 * the first read of the permission state. */
static void de__start(void) {
    if (g_started)
        return;
    g_started = true;
    de__install_delegate();
    de__notify_set_permission(DE_NOTIFY_PERMISSION_UNKNOWN);
    de__read_permission(nil);
}

static NSString *de__ns(const char *s) {
    /* de_notify_validate() checked the UTF-8, so this is nil only for NULL. */
    return s != NULL ? [NSString stringWithUTF8String:s] : @"";
}

@implementation DeNotifyDelegate

+ (void)load {
    g_launch_observer = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification *note) {
                  (void)note;
                  de__install_delegate();
                }];
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    (void)center;
    (void)notification;
    completionHandler(de__notify_show_in_foreground()
                          ? (UNNotificationPresentationOptionBanner |
                             UNNotificationPresentationOptionList |
                             UNNotificationPresentationOptionSound |
                             UNNotificationPresentationOptionBadge)
                          : UNNotificationPresentationOptionNone);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))completionHandler {
    (void)center;
    /* Only a tap on the notification opens the app; a dismissal is not an "opened" event. */
    if ([response.actionIdentifier isEqualToString:UNNotificationDefaultActionIdentifier]) {
        NSString *ident = response.notification.request.identifier;
        const char *utf8 = ident.UTF8String;
        if ([NSThread isMainThread]) {
            de__notify_push_opened(utf8);
        } else {
            NSString *copy = [ident copy];
            dispatch_async(dispatch_get_main_queue(), ^{
              de__notify_push_opened(copy.UTF8String);
            });
        }
    }
    completionHandler();
}

@end

/* ---------- Public API ---------- */

de_result de_notify_request_permission(u32 options, de_notify_permission_fn fn, void *user) {
    DE_TRY(de__notify_check_options(options));
    if (g_permission_pending)
        return DE_FAIL(DE_ERR_BUSY, "de_notify_request_permission: a request is still pending");
    de__start();
    if (options == 0)
        options = DE_NOTIFY_OPTION_ALERT | DE_NOTIFY_OPTION_BADGE | DE_NOTIFY_OPTION_SOUND;
    UNAuthorizationOptions opt = 0;
    if (options & DE_NOTIFY_OPTION_ALERT)
        opt |= UNAuthorizationOptionAlert;
    if (options & DE_NOTIFY_OPTION_BADGE)
        opt |= UNAuthorizationOptionBadge;
    if (options & DE_NOTIFY_OPTION_SOUND)
        opt |= UNAuthorizationOptionSound;
    if (options & DE_NOTIFY_OPTION_PROVISIONAL)
        opt |= UNAuthorizationOptionProvisional;
    g_permission_pending = true;
    g_permission_fn = fn;
    g_permission_user = user;
    @autoreleasepool {
        [UNUserNotificationCenter.currentNotificationCenter
            requestAuthorizationWithOptions:opt
                          completionHandler:^(BOOL granted, NSError *error) {
                            (void)granted;
                            NSString *msg = error ? [error.localizedDescription copy] : nil;
                            de__read_permission(^(de_notify_permission state) {
                              if (msg != nil)
                                  DE_WARN(DE_LOG_CAT_PLATFORM,
                                          "notify: permission request failed: %s",
                                          msg.UTF8String);
                              de_notify_permission_fn cb = g_permission_fn;
                              void *cb_user = g_permission_user;
                              g_permission_pending = false;
                              g_permission_fn = NULL;
                              g_permission_user = NULL;
                              if (cb != NULL)
                                  cb(msg != nil ? DE_ERR_IO : DE_OK, state, cb_user);
                            });
                          }];
    }
    return DE_OK;
}

de_notify_permission de_notify_permission_state(void) {
    de__start();
    return de__notify_get_permission();
}

de_result de_notify_refresh_permission(void) {
    de__start();
    de__read_permission(nil);
    return DE_OK;
}

de_result de_notify_schedule(const de_notify_request *req) {
    DE_TRY(de_notify_validate(req));
    de__start();
    @autoreleasepool {
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = de__ns(req->title);
        content.body = de__ns(req->body);
        if (req->set_badge)
            content.badge = @(req->badge);
        if (req->sound)
            content.sound = UNNotificationSound.defaultSound;

        UNNotificationTrigger *trigger = nil;
        if (req->trigger == DE_NOTIFY_TRIGGER_INTERVAL) {
            trigger = [UNTimeIntervalNotificationTrigger
                triggerWithTimeInterval:(NSTimeInterval)req->interval_s
                                repeats:req->repeats ? YES : NO];
        } else {
            const de_notify_date *d = &req->date;
            NSDateComponents *dc = [NSDateComponents new];
            if (d->year != 0)
                dc.year = d->year;
            if (d->month != 0)
                dc.month = d->month;
            if (d->day != 0)
                dc.day = d->day;
            if (d->weekday != 0)
                dc.weekday = d->weekday;
            dc.hour = d->hour;
            dc.minute = d->minute;
            dc.second = d->second;
            trigger = [UNCalendarNotificationTrigger
                triggerWithDateMatchingComponents:dc
                                          repeats:req->repeats ? YES : NO];
        }
        NSString *ident = de__ns(req->id);
        UNNotificationRequest *request = [UNNotificationRequest requestWithIdentifier:ident
                                                                              content:content
                                                                              trigger:trigger];
        [UNUserNotificationCenter.currentNotificationCenter
            addNotificationRequest:request
             withCompletionHandler:^(NSError *error) {
               if (error == nil)
                   return;
               NSString *msg = [error.localizedDescription copy];
               dispatch_async(dispatch_get_main_queue(), ^{
                 DE_WARN(DE_LOG_CAT_PLATFORM, "notify: the OS refused '%s': %s",
                         ident.UTF8String, msg.UTF8String);
               });
             }];
    }
    return DE_OK;
}

de_result de_notify_cancel(const char *id) {
    DE_TRY(de__notify_check_id(id, "de_notify_cancel"));
    de__start();
    @autoreleasepool {
        NSArray<NSString *> *ids = @[ de__ns(id) ];
        UNUserNotificationCenter *c = UNUserNotificationCenter.currentNotificationCenter;
        [c removePendingNotificationRequestsWithIdentifiers:ids];
        [c removeDeliveredNotificationsWithIdentifiers:ids];
    }
    return DE_OK;
}

de_result de_notify_cancel_all(void) {
    de__start();
    UNUserNotificationCenter *c = UNUserNotificationCenter.currentNotificationCenter;
    [c removeAllPendingNotificationRequests];
    [c removeAllDeliveredNotifications];
    return DE_OK;
}

de_result de_notify_set_badge(u32 count) {
    if (count > 0x7FFFFFFFu)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_notify_set_badge: %u is above INT32_MAX",
                       count);
    de__start();
    [UNUserNotificationCenter.currentNotificationCenter
        setBadgeCount:(NSInteger)count
        withCompletionHandler:^(NSError *error) {
          if (error == nil)
              return;
          NSString *msg = [error.localizedDescription copy];
          dispatch_async(dispatch_get_main_queue(), ^{
            DE_WARN(DE_LOG_CAT_PLATFORM, "notify: setting the badge failed: %s", msg.UTF8String);
          });
        }];
    return DE_OK;
}
