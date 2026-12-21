/* os_random.c: the OS CSPRNG (see os_random.h): rand_s (RtlGenRandom) on Windows, arc4random_buf
 * on Apple platforms, getentropy elsewhere. */

/* getentropy() is not POSIX: ask for the glibc extensions (glibc >= 2.25). */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
/* rand_s (the UCRT wrapper around RtlGenRandom, a CSPRNG) is declared only with _CRT_RAND_S. */
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S
#endif

#include "platform/os_random.h"

#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32) && !defined(__APPLE__)
#include <unistd.h>
#endif

bool de__os_random(void *out, size_t bytes) {
    u8 *p = (u8 *)out;
    size_t done = 0;
#if defined(_WIN32)
    while (done < bytes) {
        unsigned int v = 0;
        if (rand_s(&v) != 0)
            break;
        size_t n = bytes - done < sizeof v ? bytes - done : sizeof v;
        memcpy(p + done, &v, n);
        *(volatile unsigned int *)&v = 0;
        done += n;
    }
#elif defined(__APPLE__)
    /* The kernel-seeded CSPRNG (DENG-885), in process: getentropy is a system call per request
     * and was half the time of session creation on macOS (DENG-1397). Never fails. */
    arc4random_buf(p, bytes);
    done = bytes;
#else
    /* getentropy returns at most 256 bytes per call. */
    while (done < bytes) {
        size_t n = bytes - done < 256u ? bytes - done : 256u;
        if (getentropy(p + done, n) != 0)
            break;
        done += n;
    }
#endif
    if (done < bytes) {
        memset(out, 0, bytes);
        return false;
    }
    return true;
}
