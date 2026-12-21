/* os_random.h: the OS CSPRNG, for keys, nonces, tickets and IDs (net, backend, reflect). Not a
 * public header; include as "platform/os_random.h". */
#ifndef DE_PLATFORM_OS_RANDOM_H
#define DE_PLATFORM_OS_RANDOM_H

#include <dengine/de_base.h>

#include <stddef.h>

/** Fills `out` with `bytes` random bytes. On failure, zeroes `out` and returns false. */
bool de__os_random(void *out, size_t bytes);

#endif /* DE_PLATFORM_OS_RANDOM_H */
