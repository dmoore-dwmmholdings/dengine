/* share_uikit.m: the share sheet on iOS and iPadOS with UIActivityViewController (de_share.h,
 * DENG-984). Compiled with -fobjc-arc.
 *
 * The request is checked and its content copied on the calling thread (the RGBA pixels are copied
 * into a CGImage before the call returns, so the caller may free them at once). The sheet is then
 * presented on the main queue from the top view controller of the foreground key window. On iPad
 * the popover points at the request's anchor, or is centred on the window. One sheet at a time.
 * The completion handler runs on the main thread and calls the game's callback.
 */
#include "platform/share_internal.h"

#import <UIKit/UIKit.h>

static bool g_open; /* a sheet is queued or on screen; main thread only */

static void de__on_main(void (^block)(void)) {
    if ([NSThread isMainThread])
        block();
    else
        dispatch_async(dispatch_get_main_queue(), block);
}

bool de_share_is_supported(void) {
    return true;
}

static UIWindow *de__key_window(void) {
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:UIWindowScene.class] ||
            scene.activationState != UISceneActivationStateForegroundActive)
            continue;
        UIWindowScene *ws = (UIWindowScene *)scene;
        for (UIWindow *w in ws.windows)
            if (w.isKeyWindow)
                return w;
        if (ws.windows.count > 0)
            return ws.windows.firstObject;
    }
    return nil;
}

static UIImage *de__image_from_rgba(const u8 *rgba, u32 w, u32 h) {
    size_t n = (size_t)w * h * 4u;
    NSData *data = [NSData dataWithBytes:rgba length:n]; /* copy */
    CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef cg = CGImageCreate(w, h, 8, 32, (size_t)w * 4u, cs,
                                  kCGBitmapByteOrderDefault | kCGImageAlphaLast, prov, NULL,
                                  false, kCGRenderingIntentDefault);
    UIImage *img = cg ? [UIImage imageWithCGImage:cg] : nil;
    if (cg)
        CGImageRelease(cg);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(prov);
    return img;
}

de_result de_share_present(const de_share_request *req) {
    DE_TRY(de_share_validate(req));
    if (g_open)
        return DE_FAIL(DE_ERR_BUSY, "de_share_present: a share sheet is already open");

    NSMutableArray *items = [NSMutableArray array];
    if (req->text != NULL && req->text[0] != '\0') {
        NSString *s = [NSString stringWithUTF8String:req->text];
        if (s == nil)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: text is not valid UTF-8");
        [items addObject:s];
    }
    if (req->url != NULL) {
        NSString *us = [NSString stringWithUTF8String:req->url];
        NSURL *u = us != nil ? [NSURL URLWithString:us] : nil;
        if (u == nil)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_share_present: url cannot be parsed");
        [items addObject:u];
    }
    if (req->image_rgba != NULL) {
        UIImage *img = de__image_from_rgba(req->image_rgba, req->image_width, req->image_height);
        if (img == nil)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_share_present: cannot build the image");
        [items addObject:img];
    } else if (req->image_path != NULL) {
        NSString *p = [NSString stringWithUTF8String:req->image_path];
        if (p == nil)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_share_present: image_path is not valid UTF-8");
        if (![NSFileManager.defaultManager fileExistsAtPath:p])
            return DE_FAIL(DE_ERR_NOT_FOUND, "de_share_present: no file at image_path");
        [items addObject:[NSURL fileURLWithPath:p]];
    }

    de_share_fn fn = req->fn;
    void *user = req->user;
    de_share_anchor anchor = req->anchor;
    g_open = true;

    de__on_main(^{
      UIWindow *win = de__key_window();
      UIViewController *top = win.rootViewController;
      while (top.presentedViewController != nil && !top.presentedViewController.isBeingDismissed)
          top = top.presentedViewController;
      if (top == nil) {
          g_open = false;
          if (fn)
              fn(DE_SHARE_CANCELLED, NULL, user);
          return;
      }
      UIActivityViewController *vc =
          [[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil];
      vc.completionWithItemsHandler = ^(UIActivityType type, BOOL completed, NSArray *returned,
                                        NSError *error) {
        (void)returned;
        (void)error;
        g_open = false;
        if (fn)
            fn(completed ? DE_SHARE_COMPLETED : DE_SHARE_CANCELLED,
               completed ? type.UTF8String : NULL, user);
      };
      UIPopoverPresentationController *pop = vc.popoverPresentationController;
      if (pop != nil) { /* iPad: a popover must have an anchor */
          pop.sourceView = top.view;
          if (anchor.valid) {
              pop.sourceRect = CGRectMake(anchor.x, anchor.y, anchor.w, anchor.h);
          } else {
              CGRect b = top.view.bounds;
              pop.sourceRect = CGRectMake(CGRectGetMidX(b), CGRectGetMidY(b), 0, 0);
              pop.permittedArrowDirections = 0;
          }
      }
      [top presentViewController:vc animated:YES completion:nil];
    });
    return DE_OK;
}
