/* http_stub.c: the HTTPS backend for platforms with no HTTPS stack in the engine yet (Linux,
 * Android and others). de_http_client_create() returns DE_ERR_UNSUPPORTED; tests inject a fake
 * backend through de__http_client_create_with() (DENG-943). */
#include "platform/http_internal.h"

de_result de__http_backend_create(const de_allocator *a, const de_http_client_desc *desc,
                                  de__http_backend *out) {
    (void)a;
    (void)desc;
    (void)out;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "de_http_client_create: no HTTPS stack on this platform");
}
