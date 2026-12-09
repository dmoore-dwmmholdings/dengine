/* filepick_appkit.m: the file picker on macOS with NSOpenPanel (de_filepick.h, DENG-1352).
 * Compiled with -fobjc-arc. Both sources open the same panel, filtered to the request's content
 * types (macOS has no separate Photos picker). The panel is shown on the main queue after
 * de_filepick_present() returns, and the callback runs on the main thread. */
#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "platform/filepick_apple.h"

static de_result de__fp_present(void *user, const de_filepick_request *req) {
    (void)user;
    NSArray<UTType *> *types = (__bridge_transfer NSArray<UTType *> *)de__fp_types(req);
    if (types.count == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_filepick_present: no known content type");
    de__fp_job job = {.delivery = req->delivery, .limit = de__filepick_limit(req)};
    dispatch_async(dispatch_get_main_queue(), ^{
      NSOpenPanel *panel = [NSOpenPanel openPanel];
      panel.allowsMultipleSelection = NO;
      panel.canChooseDirectories = NO;
      panel.canChooseFiles = YES;
      panel.allowedContentTypes = types;
      [panel beginWithCompletionHandler:^(NSModalResponse resp) {
        NSURL *url = panel.URL;
        if (resp != NSModalResponseOK || url == nil) {
            de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
            return;
        }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          de__fp_deliver((__bridge void *)url, job);
        });
      }];
    });
    return DE_OK;
}

static const de__filepick_backend k_backend = {.user = NULL, .present = de__fp_present};

const de__filepick_backend *de__filepick_system(void) {
    return &k_backend;
}
