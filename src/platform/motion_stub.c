/* motion_stub.c: Reduce Motion where the OS has no query the engine reads (Linux, Android,
 * headless builds; DENG-1004). Always false and never changes. */
#include "platform/motion_internal.h"

bool de__reduce_motion_os_query(void) {
    return false;
}

bool de__reduce_motion_os_changed(void) {
    return false;
}
