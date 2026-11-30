/* Fuzz target: the LOG frame of the session pool worker protocol (DENG-1103, session_worker.c).
 * The supervisor parses every LOG frame a child process sends with de__sw_log_parse(); a
 * compromised child controls the bytes. A parsed frame must hold a valid level, a category of at
 * most 31 and a message of at most 512 bytes, both NUL terminated, with no control bytes. */
#include <stdlib.h>
#include <string.h>

#include "backend/backend_internal.h"

int LLVMFuzzerTestOneInput(const u8 *data, size_t size);
int LLVMFuzzerTestOneInput(const u8 *data, size_t size) {
    if (size > 4096)
        return 0;
    de__sw_log l;
    memset(&l, 0xA5, sizeof l);
    if (!de__sw_log_parse(data, (u32)size, &l))
        return 0;
    if ((u32)l.level > (u32)DE_LOG_FATAL || strlen(l.category) > 31 ||
        strlen(l.message) != l.message_len || l.message_len > 512 ||
        (l.message_len == 0 && l.dropped == 0))
        abort();
    for (const char *p = l.category; *p; ++p)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
            abort();
    for (const char *p = l.message; *p; ++p)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
            abort();
    return 0;
}
