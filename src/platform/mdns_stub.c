/* mdns_stub.c: the DNS-SD backend for platforms with no DNS-SD API in the engine yet (the
 * non-Apple, non-Windows, non-Linux targets, such as Android; Linux uses mdns_avahi.c, DENG-1110).
 * de_mdns_system_create() returns DE_ERR_UNSUPPORTED; games inject their own backend or fall back
 * to typing the host address (DENG-1088). */
#include "platform/mdns_internal.h"

de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out) {
    (void)a;
    (void)out;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "de_mdns_system_create: no DNS-SD API on this platform");
}
