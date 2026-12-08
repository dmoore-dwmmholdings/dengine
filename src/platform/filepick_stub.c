/* filepick_stub.c: the file picker on platforms without a backend (DENG-1352). There is no system
 * backend, so de_filepick_present() checks its arguments and returns DE_ERR_UNSUPPORTED; the
 * callback is never called. */
#include "platform/filepick_internal.h"

const de__filepick_backend *de__filepick_system(void) {
    return NULL;
}
