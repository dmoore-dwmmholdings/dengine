/* native_stub.c: the native module backend on platforms without one (everything but iOS and
 * iPadOS; DENG-988). The registry works the same (native_common.c); no lifecycle event or URL is
 * ever sent, so game code that looks a module up gets NULL unless something registered it. */
#include "platform/native_internal.h"

void de__native_backend_start(void) {
}
