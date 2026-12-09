/* session_plugin.c: game plug-in loading and ABI checks for the session host (DENG-942, Disegno
 * DBE-R17).
 *
 * A server loads a plug-in shared library with de_dylib_open() and calls its exported entry point;
 * a device links the plug-in statically and passes the entry point. Both paths run the same
 * check, so a plug-in built against another ABI major version is refused before any of its
 * functions runs (DBE-R17.AC1). */
#include "backend_internal.h"

#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>

#include <stddef.h>

/* The table size of ABI 1.0: the smallest table a 1.x plug-in may hand us. */
#define ABI_1_0_SIZE (offsetof(de_session_plugin_api, destroy) + sizeof(void (*)(void *)))

struct de_session_plugin {
    const de_allocator *alloc;
    de_dylib *lib; /* NULL for a statically linked plug-in */
    de_session_plugin_entry_fn entry; /* where the table came from (Windows workers, DENG-1101) */
    de_session_plugin_api api; /* copied, so a 1.0 table is padded to our size */
};

de_result de_session_plugin_check(const de_session_plugin_api *api) {
    if (!api)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "plug-in entry returned no table");
    const char *name = api->name ? api->name : "(unnamed)";
    if (api->abi_major != DE_SESSION_PLUGIN_ABI_MAJOR)
        return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                       "plug-in '%s' uses ABI %u.%u; this host needs ABI major %u (host %u.%u)",
                       name, api->abi_major, api->abi_minor, DE_SESSION_PLUGIN_ABI_MAJOR,
                       DE_SESSION_PLUGIN_ABI_MAJOR, DE_SESSION_PLUGIN_ABI_MINOR);
    if (api->struct_size < ABI_1_0_SIZE)
        return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                       "plug-in '%s' table is %u bytes; ABI 1.0 needs at least %u", name,
                       api->struct_size, (u32)ABI_1_0_SIZE);
    if (!api->name || !api->name[0] || !api->version)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "plug-in '%s' has no name or version", name);
    if (api->min_seats < 1 || api->max_seats < api->min_seats ||
        api->max_seats > DE_SESSION_SEATS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "plug-in '%s' seat range %u..%u is invalid", name,
                       api->min_seats, api->max_seats);
    if (!api->create || !api->apply || !api->view || !api->snapshot || !api->restore ||
        !api->default_action || !api->destroy)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "plug-in '%s' misses a required function", name);
    return DE_OK;
}

static de_result wrap(de_session_plugin_entry_fn entry, de_dylib *lib, const de_allocator *a,
                      de_session_plugin **out) {
    const de_session_plugin_api *api = entry();
    de_result r = de_session_plugin_check(api);
    if (r != DE_OK)
        return r;
    de_session_plugin *p = DE_NEW(a, de_session_plugin, DE_MEM_GENERAL);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "plug-in");
    *p = (de_session_plugin){.alloc = a, .lib = lib, .entry = entry};
    size_t n = api->struct_size < sizeof p->api ? api->struct_size : sizeof p->api;
    const u8 *src = (const u8 *)api;
    u8 *dst = (u8 *)&p->api;
    for (size_t i = 0; i < n; ++i)
        dst[i] = src[i];
    p->api.struct_size = (u32)sizeof p->api;
    if (p->api.abi_minor < 2u)
        p->api.on_started = NULL; /* ABI 1.2 added it (DENG-1360); an older table cannot have it */
    *out = p;
    return DE_OK;
}

de_result de_session_plugin_from_entry(de_session_plugin_entry_fn entry,
                                       const de_allocator *alloc, de_session_plugin **out) {
    if (!entry || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL entry or out");
    *out = NULL;
    return wrap(entry, NULL, alloc ? alloc : de_heap_allocator(), out);
}

de_result de_session_plugin_load(const char *path, const de_allocator *alloc,
                                 de_session_plugin **out) {
    if (!path || !path[0] || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL path or out");
    *out = NULL;
    de_dylib *lib = NULL;
    de_result r = de_dylib_open(path, &lib);
    if (r != DE_OK)
        return DE_FAIL_WRAP(r, "loading plug-in %s", path);
    de_session_plugin_entry_fn entry =
        (de_session_plugin_entry_fn)de_dylib_function(lib, DE_SESSION_PLUGIN_ENTRY_SYMBOL);
    if (!entry) {
        de_dylib_close(lib);
        return DE_FAIL(DE_ERR_NOT_FOUND, "plug-in %s exports no %s", path,
                       DE_SESSION_PLUGIN_ENTRY_SYMBOL);
    }
    r = wrap(entry, lib, alloc ? alloc : de_heap_allocator(), out);
    if (r != DE_OK) {
        de_dylib_close(lib);
        return DE_FAIL_WRAP(r, "refusing plug-in %s", path);
    }
    return DE_OK;
}

const de_session_plugin_api *de_session_plugin_get_api(const de_session_plugin *p) {
    return p ? &p->api : NULL;
}

de_session_plugin_entry_fn de__session_plugin_entry(const de_session_plugin *p) {
    return p ? p->entry : NULL;
}

void de_session_plugin_unload(de_session_plugin *p) {
    if (!p)
        return;
    de_dylib *lib = p->lib;
    DE_FREE(p->alloc, p, sizeof *p);
    de_dylib_close(lib);
}
