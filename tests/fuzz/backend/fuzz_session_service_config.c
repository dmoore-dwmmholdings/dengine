/*
 * fuzz_session_service_config: the `de-session-host` config parser (DENG-1089, DBE-R16) on
 * untrusted bytes. Besides "no crash, no sanitizer report", an accepted config is checked against
 * the documented ranges; a broken check aborts.
 */
#include "de_fuzz.h"

#include <dengine/de_session_service.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_session_service_config: %s\n", what);
    abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static de_session_service_config c;
    const de_result r = de_session_service_config_parse((const char *)data, size, "fuzz", &c);
    de_error_clear();
    if (r != DE_OK) {
        check(r == DE_ERR_PARSE || r == DE_ERR_INVALID_ARGUMENT, "unexpected result");
        check(c.tenant_count == 0, "config not cleared on failure");
        return 0;
    }
    check(c.database[0] && c.connect_key_file[0] && c.public_address[0] && c.log_dir[0],
          "a required key is empty");
    check(!c.signing_key_file[0] != !c.signing_key_store[0], "signing key source");
    check(c.tick_ms >= 1 && c.tick_ms <= 100, "tick_ms range");
    check(c.tenant_count >= 1 && c.tenant_count <= DE_SESSION_SERVICE_TENANTS_MAX, "tenant count");
    for (u32 i = 0; i < c.tenant_count; ++i) {
        const de_session_service_tenant *t = &c.tenants[i];
        check(t->id[0] >= 'a' && t->id[0] <= 'z' && t->plugin[0], "tenant id or plug-in");
        check(t->pool_size >= 1 && t->pool_size <= DE_SESSION_POOL_WORKERS_MAX, "pool_size");
        check(t->grace_ms >= 1000 && t->grace_ms <= 3600000, "grace_ms");
        for (u32 k = 0; k < i; ++k)
            check(strcmp(c.tenants[k].id, t->id) != 0, "duplicate tenant");
    }
    return 0;
}
