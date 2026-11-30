/* haptics_internal.h: shared parts of device haptics (de_haptics.h, DENG-983).
 * haptics_common.c holds the argument checks and names. The backend is haptics_uikit.m on iOS and
 * iPadOS, haptics_stub.c everywhere else. Main thread only, like the public API. */
#ifndef DE_PLATFORM_HAPTICS_INTERNAL_H
#define DE_PLATFORM_HAPTICS_INTERNAL_H

#include <dengine/de_haptics.h>

/** Checks a notification type. DE_FAILs with DE_ERR_INVALID_ARGUMENT. */
de_result de__haptics_check_notify(de_haptic_notify_type type);

#endif /* DE_PLATFORM_HAPTICS_INTERNAL_H */
