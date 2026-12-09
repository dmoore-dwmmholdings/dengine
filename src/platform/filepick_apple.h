/* filepick_apple.h: helpers shared by filepick_uikit.m and filepick_appkit.m (DENG-1352). Plain C
 * declarations; the Objective-C is in filepick_apple.m. */
#ifndef DE_PLATFORM_FILEPICK_APPLE_H
#define DE_PLATFORM_FILEPICK_APPLE_H

#include "platform/filepick_internal.h"

/* What a backend remembers about the open request. */
typedef struct de__fp_job {
    de_filepick_delivery delivery;
    u64 limit;
} de__fp_job;

/* The content types of a request; empty when none of the entries is known. Returns a retained
 * array of UTType (+1); an ARC caller takes it with a __bridge_transfer cast. */
void *de__fp_types(const de_filepick_request *req);

/* Reads the file at `url` (a borrowed NSURL, passed with a __bridge cast) or copies it to a temp
 * file, and ends the request on the main thread. Safe to call from any thread. The file at `url`
 * is not kept. */
void de__fp_deliver(void *url, de__fp_job job);

#endif /* DE_PLATFORM_FILEPICK_APPLE_H */
