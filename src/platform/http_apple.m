/* http_apple.m: the HTTPS backend on Apple platforms (macOS, iOS, iPadOS), DENG-943, PFL-R89.
 *
 * One NSURLSession per client, from an ephemeral configuration (no cookies, no cache, no credential
 * store), TLS 1.2 or later. No authentication challenge handler is installed, so server trust is
 * the system's default evaluation: the OS trust store, with host name validation. A self-signed,
 * expired, untrusted or wrong-host certificate fails the task (NSURLErrorServerCertificate*,
 * NSURLErrorSecureConnectionFailed), which maps to DE_HTTP_ERR_TLS.
 *
 * perform() runs one data task with a per-task delegate (task.delegate, macOS 12 and iOS 15) and
 * blocks the worker thread on a semaphore until the task completes or its time runs out. Delegate
 * messages for every task arrive on the session's own serial operation queue; only that queue
 * writes the job's response while the task runs. abort() is [task cancel]. */
#include "platform/http_internal.h"

#import <Foundation/Foundation.h>

#include <string.h>

/* Longest a session's resource may take; the core's per-attempt limit is enforced below. */
#define DE__HTTP_APPLE_RESOURCE_S 900.0
/* After a cancel, how long to wait for the task's completion before detaching the job anyway. */
#define DE__HTTP_APPLE_CANCEL_WAIT_MS 5000u

static de_http_error de__http_apple_map(NSError *e) {
    if (e == nil)
        return DE_HTTP_OK;
    if (![e.domain isEqualToString:NSURLErrorDomain])
        return DE_HTTP_ERR_NETWORK;
    switch (e.code) {
    case NSURLErrorCancelled:
        return DE_HTTP_ERR_CANCELLED;
    case NSURLErrorTimedOut:
        return DE_HTTP_ERR_TIMEOUT;
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed:
        return DE_HTTP_ERR_DNS;
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNotConnectedToInternet:
    case NSURLErrorInternationalRoamingOff:
    case NSURLErrorDataNotAllowed:
        return DE_HTTP_ERR_CONNECT;
    case NSURLErrorDataLengthExceedsMaximum:
        return DE_HTTP_ERR_TOO_LARGE;
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid:
    case NSURLErrorClientCertificateRejected:
    case NSURLErrorClientCertificateRequired:
    case NSURLErrorAppTransportSecurityRequiresSecureConnection:
        return DE_HTTP_ERR_TLS;
    default:
        return DE_HTTP_ERR_NETWORK;
    }
}

/* ---- per-task delegate ---- */

@interface DEHttpTaskDelegate : NSObject <NSURLSessionDataDelegate> {
  @public
    de__http_job *job; /* NULL once detached; touched only on the session's delegate queue */
    dispatch_semaphore_t done;
    de_http_error error;
    bool too_large;
    bool out_of_memory;
    bool allow_loopback_http;
}
@end

@implementation DEHttpTaskDelegate

- (void)URLSession:(NSURLSession *)session
              dataTask:(NSURLSessionDataTask *)task
    didReceiveResponse:(NSURLResponse *)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completion {
    (void)session;
    (void)task;
    if (job == NULL) {
        completion(NSURLSessionResponseCancel);
        return;
    }
    if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
        completion(NSURLSessionResponseCancel);
        return;
    }
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    NSInteger code = http.statusCode;
    de__http_job_set_status(job, (code > 0 && code < 1000) ? (u16)code : 0);
    for (id key in http.allHeaderFields) {
        id val = http.allHeaderFields[key];
        if (![key isKindOfClass:[NSString class]] || ![val isKindOfClass:[NSString class]])
            continue;
        const char *n = [(NSString *)key UTF8String];
        const char *v = [(NSString *)val UTF8String];
        if (n == NULL || v == NULL)
            continue;
        if (!de__http_job_header_add(job, n, strlen(n), v, strlen(v))) {
            out_of_memory = true;
            completion(NSURLSessionResponseCancel);
            return;
        }
    }
    long long expected = response.expectedContentLength;
    if (expected > 0 && !de__http_job_body_expect(job, (u64)expected)) {
        too_large = true;
        completion(NSURLSessionResponseCancel);
        return;
    }
    completion(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)session
          dataTask:(NSURLSessionDataTask *)task
    didReceiveData:(NSData *)data {
    (void)session;
    if (job == NULL || too_large || out_of_memory)
        return;
    __block bool stop = false;
    [data enumerateByteRangesUsingBlock:^(const void *bytes, NSRange range, BOOL *halt) {
      bool big = false;
      if (!de__http_job_body_append(self->job, bytes, range.length, &big)) {
          if (big)
              self->too_large = true;
          else
              self->out_of_memory = true;
          stop = true;
          *halt = YES;
      }
    }];
    if (stop)
        [task cancel];
}

- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *))completion {
    (void)session;
    (void)task;
    (void)response;
    /* Follow https, and http only to loopback when the client allows it. Otherwise the 3xx is
     * returned to the caller as the response. */
    de__http_url u;
    const char *s = request.URL.absoluteString.UTF8String;
    if (s != NULL && de__http_url_parse(s, &u) && (u.https || (u.loopback && allow_loopback_http)))
        completion(request);
    else
        completion(nil);
}

- (void)URLSession:(NSURLSession *)session
                    task:(NSURLSessionTask *)task
    didCompleteWithError:(NSError *)err {
    (void)session;
    (void)task;
    if (too_large)
        error = DE_HTTP_ERR_TOO_LARGE;
    else if (out_of_memory)
        error = DE_HTTP_ERR_OUT_OF_MEMORY;
    else
        error = de__http_apple_map(err);
    dispatch_semaphore_signal(done);
}

@end

/* ---- backend ---- */

@interface DEHttpAppleBackend : NSObject {
  @public
    NSURLSession *session;
    NSOperationQueue *queue;
}
@end

@implementation DEHttpAppleBackend
@end

/* Runs `block` on the delegate queue and waits, so no delegate message runs at the same time. */
static void de__http_apple_sync(DEHttpAppleBackend *b, void (^block)(void)) {
    NSBlockOperation *op = [NSBlockOperation blockOperationWithBlock:block];
    [b->queue addOperations:@[ op ] waitUntilFinished:YES];
}

static de_http_error de__http_apple_perform(void *user, de__http_job *job) {
    @autoreleasepool {
        DEHttpAppleBackend *b = (__bridge DEHttpAppleBackend *)user;
        const de__http_job_req *rq = de__http_job_request(job);
        NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:rq->url]];
        if (url == nil)
            return DE_HTTP_ERR_NETWORK;
        NSMutableURLRequest *req =
            [NSMutableURLRequest requestWithURL:url
                                    cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                timeoutInterval:(NSTimeInterval)rq->timeout_ms / 1000.0];
        req.HTTPMethod = [NSString stringWithUTF8String:rq->method_name];
        req.HTTPShouldHandleCookies = NO;
        for (u32 i = 0; i < rq->header_count; i++) {
            NSString *n = [NSString stringWithUTF8String:rq->headers[i].name];
            NSString *v = [NSString stringWithUTF8String:rq->headers[i].value];
            if (n == nil || v == nil)
                continue; /* not UTF-8: the core checked for control bytes only */
            [req addValue:v forHTTPHeaderField:n];
        }
        if (rq->body_len > 0)
            req.HTTPBody = [NSData dataWithBytes:rq->body length:rq->body_len];

        DEHttpTaskDelegate *d = [DEHttpTaskDelegate new];
        d->job = job;
        d->done = dispatch_semaphore_create(0);
        d->error = DE_HTTP_ERR_NETWORK;
        d->allow_loopback_http = rq->allow_loopback_http;

        NSURLSessionDataTask *task = [b->session dataTaskWithRequest:req];
        task.delegate = d;
        if (!de__http_job_attach(job, (__bridge void *)task))
            return DE_HTTP_ERR_CANCELLED;
        [task resume];

        /* The request's own timeoutInterval is an idle limit; this is the whole-attempt limit. */
        dispatch_time_t limit =
            dispatch_time(DISPATCH_TIME_NOW, (int64_t)rq->timeout_ms * (int64_t)NSEC_PER_MSEC);
        bool timed_out = dispatch_semaphore_wait(d->done, limit) != 0;
        if (timed_out) {
            [task cancel];
            dispatch_semaphore_wait(d->done,
                                    dispatch_time(DISPATCH_TIME_NOW,
                                                  (int64_t)DE__HTTP_APPLE_CANCEL_WAIT_MS *
                                                      (int64_t)NSEC_PER_MSEC));
        }
        (void)de__http_job_detach(job);
        /* No delegate message may touch the job after perform() returns. */
        de__http_apple_sync(b, ^{
          d->job = NULL;
        });
        if (timed_out)
            return DE_HTTP_ERR_TIMEOUT;
        return d->error;
    }
}

static void de__http_apple_abort(void *user, de__http_job *job, void *native) {
    (void)user;
    (void)job;
    NSURLSessionTask *task = (__bridge NSURLSessionTask *)native;
    [task cancel];
}

static void de__http_apple_destroy(void *user) {
    @autoreleasepool {
        DEHttpAppleBackend *b = (__bridge_transfer DEHttpAppleBackend *)user;
        [b->session invalidateAndCancel];
        b->session = nil;
        b->queue = nil;
    }
}

de_result de__http_backend_create(const de_allocator *a, const de_http_client_desc *desc,
                                  de__http_backend *out) {
    (void)a;
    @autoreleasepool {
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPShouldSetCookies = NO;
        cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
        cfg.URLCache = nil;
        cfg.URLCredentialStorage = nil;
        cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        cfg.waitsForConnectivity = NO;
        cfg.TLSMinimumSupportedProtocolVersion = tls_protocol_version_TLSv12;
        cfg.timeoutIntervalForResource = DE__HTTP_APPLE_RESOURCE_S;
        u32 workers = desc && desc->worker_count ? desc->worker_count : 4u;
        cfg.HTTPMaximumConnectionsPerHost = (NSInteger)workers;

        DEHttpAppleBackend *b = [DEHttpAppleBackend new];
        b->queue = [NSOperationQueue new];
        b->queue.maxConcurrentOperationCount = 1;
        b->queue.name = @"de_http";
        b->session = [NSURLSession sessionWithConfiguration:cfg delegate:nil delegateQueue:b->queue];
        if (b->session == nil)
            return DE_FAIL(DE_ERR_INTERNAL, "de_http_client_create: NSURLSession");
        *out = (de__http_backend){
            .user = (__bridge_retained void *)b,
            .perform = de__http_apple_perform,
            .abort = de__http_apple_abort,
            .destroy = de__http_apple_destroy,
        };
    }
    return DE_OK;
}
