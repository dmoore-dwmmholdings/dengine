/* filepick_uikit.m: the file picker on iOS and iPadOS (de_filepick.h, DENG-1352). Compiled with
 * -fobjc-arc.
 *
 * DE_FILEPICK_PHOTOS: PHPickerViewController (no permission prompt; the picker runs out of
 * process), one image. The item provider's file is read inside the load handler, because the OS
 * deletes it afterwards. DE_FILEPICK_FILES: UIDocumentPickerViewController for the request's
 * content types, opened as a copy, so the file is in our sandbox and needs no security-scoped
 * access. The picker is presented on the main queue after de_filepick_present() returns, from the
 * top view controller of the foreground key window; the file is read on a background queue and
 * the callback runs on the main thread. */
#import <PhotosUI/PhotosUI.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "platform/filepick_apple.h"

@interface DEFilePickDelegate : NSObject <PHPickerViewControllerDelegate,
                                          UIDocumentPickerDelegate>
@property(nonatomic) de__fp_job job;
@end

static DEFilePickDelegate *g_delegate; /* alive while a picker is open; main thread only */

@implementation DEFilePickDelegate

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    de__fp_job job = self.job;
    [picker dismissViewControllerAnimated:YES completion:nil];
    if (results.count == 0) {
        g_delegate = nil;
        de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
        return;
    }
    [results.firstObject.itemProvider
        loadFileRepresentationForTypeIdentifier:UTTypeImage.identifier
                              completionHandler:^(NSURL *url, NSError *error) {
                                (void)error;
                                if (url == nil) {
                                    dispatch_async(dispatch_get_main_queue(), ^{
                                      de__filepick_finish(DE_FILEPICK_FAILED, DE_ERR_IO, NULL, 0,
                                                          NULL, NULL);
                                    });
                                    return;
                                }
                                /* before the OS removes the file */
                                de__fp_deliver((__bridge void *)url, job);
                              }];
    (void)picker;
}

- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    (void)c;
    de__fp_job job = self.job;
    NSURL *url = urls.firstObject;
    if (url == nil) {
        de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      de__fp_deliver((__bridge void *)url, job);
    });
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)c {
    (void)c;
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
}

@end

static UIViewController *de__fp_top(void) {
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:UIWindowScene.class] ||
            scene.activationState != UISceneActivationStateForegroundActive)
            continue;
        UIWindowScene *ws = (UIWindowScene *)scene;
        UIWindow *win = nil;
        for (UIWindow *w in ws.windows)
            if (w.isKeyWindow)
                win = w;
        if (win == nil)
            win = ws.windows.firstObject;
        UIViewController *top = win.rootViewController;
        while (top.presentedViewController != nil && !top.presentedViewController.isBeingDismissed)
            top = top.presentedViewController;
        return top;
    }
    return nil;
}

static de_result de__fp_present(void *user, const de_filepick_request *req) {
    (void)user;
    de_filepick_source source = req->source;
    NSArray<UTType *> *types = (__bridge_transfer NSArray<UTType *> *)de__fp_types(req);
    if (source == DE_FILEPICK_FILES && types.count == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: no known content type");
    de__fp_job job = {.delivery = req->delivery, .limit = de__filepick_limit(req)};
    dispatch_async(dispatch_get_main_queue(), ^{
      UIViewController *top = de__fp_top();
      if (top == nil) {
          de__filepick_finish(DE_FILEPICK_FAILED, DE_ERR_NOT_FOUND, NULL, 0, NULL, NULL);
          return;
      }
      DEFilePickDelegate *d = [DEFilePickDelegate new];
      d.job = job;
      g_delegate = d;
      if (source == DE_FILEPICK_PHOTOS) {
          PHPickerConfiguration *cfg = [[PHPickerConfiguration alloc] init];
          cfg.filter = [PHPickerFilter imagesFilter];
          cfg.selectionLimit = 1;
          PHPickerViewController *vc = [[PHPickerViewController alloc] initWithConfiguration:cfg];
          vc.delegate = d;
          [top presentViewController:vc animated:YES completion:nil];
      } else {
          UIDocumentPickerViewController *vc =
              [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types asCopy:YES];
          vc.delegate = d;
          vc.allowsMultipleSelection = NO;
          [top presentViewController:vc animated:YES completion:nil];
      }
    });
    return DE_OK;
}

static const de__filepick_backend k_backend = {.user = NULL, .present = de__fp_present};

const de__filepick_backend *de__filepick_system(void) {
    return &k_backend;
}
