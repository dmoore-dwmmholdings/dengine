/* filepick_apple.m: helpers shared by filepick_uikit.m and filepick_appkit.m (DENG-1352). Compiled
 * with -fobjc-arc. The declarations are in filepick_apple.h, which stays plain C. */
#import <Foundation/Foundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "platform/filepick_apple.h"

static void de__fp_on_main(void (^block)(void)) {
    dispatch_async(dispatch_get_main_queue(), block);
}

static void de__fp_add_type(void *ctx, const char *entry) {
    NSMutableArray<UTType *> *out = (__bridge NSMutableArray<UTType *> *)ctx;
    NSString *s = [NSString stringWithUTF8String:entry];
    if (s == nil)
        return;
    UTType *t = [UTType typeWithIdentifier:s];
    if (t == nil || (t.isDynamic))
        t = [UTType typeWithFilenameExtension:s];
    if (t != nil)
        [out addObject:t];
}

void *de__fp_types(const de_filepick_request *req) {
    NSMutableArray<UTType *> *out = [NSMutableArray array];
    de__filepick_each_type(req->types, de__fp_add_type, (__bridge void *)out);
    return (__bridge_retained void *)out;
}

void de__fp_deliver(void *url_ref, de__fp_job job) {
    NSURL *url = (__bridge NSURL *)url_ref;
    @autoreleasepool {
        NSError *err = nil;
        NSNumber *sz = nil;
        [url getResourceValue:&sz forKey:NSURLFileSizeKey error:nil];
        if (sz != nil && sz.unsignedLongLongValue > job.limit) {
            de__fp_on_main(^{
              de__filepick_finish(DE_FILEPICK_FAILED, DE_ERR_INVALID_ARGUMENT, NULL, 0, NULL,
                                  NULL);
            });
            return;
        }
        NSString *name = url.lastPathComponent;
        u8 *bytes = NULL;
        size_t size = 0;
        char *path = NULL;
        de_result fail = DE_OK;
        if (job.delivery == DE_FILEPICK_BYTES) {
            NSData *d = [NSData dataWithContentsOfURL:url options:0 error:&err];
            if (d == nil) {
                fail = DE_ERR_IO;
            } else if (d.length > job.limit) {
                fail = DE_ERR_INVALID_ARGUMENT;
            } else if ((bytes = de__filepick_alloc(d.length)) == NULL) {
                fail = DE_ERR_OUT_OF_MEMORY;
            } else {
                [d getBytes:bytes length:d.length];
                size = d.length;
            }
        } else {
            NSString *dir = [NSTemporaryDirectory()
                stringByAppendingPathComponent:[@"de_filepick_"
                                                   stringByAppendingString:NSUUID.UUID.UUIDString]];
            NSFileManager *fm = NSFileManager.defaultManager;
            NSString *dst = [dir stringByAppendingPathComponent:name.length ? name : @"file"];
            if (![fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil
                                     error:&err] ||
                ![fm copyItemAtURL:url toURL:[NSURL fileURLWithPath:dst] error:&err]) {
                fail = DE_ERR_IO;
            } else if ((path = de__filepick_strdup(dst.fileSystemRepresentation)) == NULL) {
                [fm removeItemAtPath:dst error:nil];
                fail = DE_ERR_OUT_OF_MEMORY;
            }
            /* the directory is left empty when the file is deleted by de_filepick_result_free();
             * the OS clears the temporary directory */
        }
        NSString *keep = name;
        de__fp_on_main(^{
          if (fail != DE_OK)
              de__filepick_finish(DE_FILEPICK_FAILED, fail, NULL, 0, NULL, NULL);
          else
              de__filepick_finish(DE_FILEPICK_PICKED, DE_OK, bytes, size, path,
                                  keep.UTF8String);
        });
    }
}

