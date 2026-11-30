/* native_common.c: the native module registry (de_native.h, DENG-988).
 *
 * Fixed storage, no allocation: registration runs before main() (DE_NATIVE_MODULE), before any
 * allocator exists. Main thread only, so there is no lock. A dispatch copies the list first, so a
 * callback may register or unregister modules; an unregistered module is skipped for the rest of
 * that dispatch (its serial is gone). */
#include "platform/native_internal.h"

#include <string.h>

typedef struct de__native_slot {
    char name[DE_NATIVE_NAME_MAX + 1];
    de_native_module_desc desc; /* desc.name points at `name` */
    u32 serial;                 /* unique per registration; 0 = free */
} de__native_slot;

static struct {
    de__native_slot mods[DE_NATIVE_MAX_MODULES]; /* registration order, packed */
    u32 count;
    u32 next_serial;
    bool launched;
    bool active;
} g_native;

static bool de__native_name_ok(const char *name, size_t *len_out) {
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        if (n >= DE_NATIVE_NAME_MAX)
            return false;
        char c = name[n];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == '.';
        if (!ok)
            return false;
    }
    *len_out = n;
    return n > 0;
}

static i32 de__native_find(const char *name) {
    for (u32 i = 0; i < g_native.count; i++)
        if (strcmp(g_native.mods[i].name, name) == 0)
            return (i32)i;
    return -1;
}

/* Is the registration `serial` still there? (A callback may have removed it.) */
static const de__native_slot *de__native_live(u32 serial) {
    for (u32 i = 0; i < g_native.count; i++)
        if (g_native.mods[i].serial == serial)
            return &g_native.mods[i];
    return NULL;
}

de_result de_native_register(const de_native_module_desc *desc) {
    if (desc == NULL || desc->name == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_native_register: desc or name is NULL");
    size_t len = 0;
    if (!de__native_name_ok(desc->name, &len))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_native_register: bad name (1..%u bytes of a-z A-Z 0-9 _ - .)",
                       DE_NATIVE_NAME_MAX);
    if (de__native_find(desc->name) >= 0)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "de_native_register: '%s' is already registered",
                       desc->name);
    if (g_native.count >= DE_NATIVE_MAX_MODULES)
        return DE_FAIL(DE_ERR_BUSY, "de_native_register: %u modules already",
                       DE_NATIVE_MAX_MODULES);
    de__native_backend_start();
    de__native_slot *s = &g_native.mods[g_native.count++];
    memcpy(s->name, desc->name, len + 1);
    s->desc = *desc;
    s->desc.name = s->name;
    if (++g_native.next_serial == 0)
        g_native.next_serial = 1;
    s->serial = g_native.next_serial;
    const u32 serial = s->serial;
    /* Late registration: replay the launch, and the active state, so a module sees the same
     * sequence whenever it registers. */
    if (g_native.launched && s->desc.on_event) {
        s->desc.on_event(DE_NATIVE_DID_FINISH_LAUNCHING, s->desc.user);
        s = (de__native_slot *)de__native_live(serial);
        if (s && g_native.active && s->desc.on_event)
            s->desc.on_event(DE_NATIVE_DID_BECOME_ACTIVE, s->desc.user);
    }
    return DE_OK;
}

de_result de_native_unregister(const char *name) {
    if (name == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_native_unregister: name is NULL");
    i32 i = de__native_find(name);
    if (i < 0)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_native_unregister: no module '%s'", name);
    memmove(&g_native.mods[i], &g_native.mods[i + 1],
            (size_t)(g_native.count - (u32)i - 1) * sizeof g_native.mods[0]);
    g_native.count--;
    /* The moved slots' desc.name still points at their old storage: re-point every one. */
    for (u32 k = 0; k < g_native.count; k++)
        g_native.mods[k].desc.name = g_native.mods[k].name;
    memset(&g_native.mods[g_native.count], 0, sizeof g_native.mods[0]);
    return DE_OK;
}

bool de_native_has(const char *name) {
    return name != NULL && de__native_find(name) >= 0;
}

const void *de_native_api(const char *name) {
    if (name == NULL)
        return NULL;
    i32 i = de__native_find(name);
    return i < 0 ? NULL : g_native.mods[i].desc.api;
}

de_result de_native_call(const char *module, const char *method, const char *args, char *out,
                         size_t out_cap) {
    if (module == NULL || method == NULL || (out == NULL && out_cap > 0))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_native_call: NULL module, method or out");
    if (out_cap > 0)
        out[0] = '\0';
    i32 i = de__native_find(module);
    if (i < 0)
        return DE_FAIL(DE_ERR_NOT_FOUND, "de_native_call: no module '%s'", module);
    const de_native_module_desc d = g_native.mods[i].desc;
    if (d.call == NULL)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_native_call: '%s' has no call function", module);
    de_result r = d.call(method, args ? args : "", out_cap > 0 ? out : NULL, out_cap, d.user);
    if (out_cap > 0)
        out[out_cap - 1] = '\0'; /* a module that filled the buffer still leaves a string */
    return r;
}

u32 de_native_count(void) {
    return g_native.count;
}

const char *de_native_name(u32 index) {
    return index < g_native.count ? g_native.mods[index].name : NULL;
}

const char *de_native_event_name(de_native_event ev) {
    switch (ev) {
    case DE_NATIVE_DID_FINISH_LAUNCHING: return "did_finish_launching";
    case DE_NATIVE_DID_BECOME_ACTIVE: return "did_become_active";
    case DE_NATIVE_WILL_RESIGN_ACTIVE: return "will_resign_active";
    case DE_NATIVE_DID_ENTER_BACKGROUND: return "did_enter_background";
    case DE_NATIVE_WILL_ENTER_FOREGROUND: return "will_enter_foreground";
    case DE_NATIVE_WILL_TERMINATE: return "will_terminate";
    case DE_NATIVE_LOW_MEMORY: return "low_memory";
    case DE_NATIVE_EVENT_COUNT: break;
    }
    return "?";
}

void de__native_dispatch_event(de_native_event ev) {
    if ((u32)ev >= (u32)DE_NATIVE_EVENT_COUNT)
        return;
    switch (ev) {
    case DE_NATIVE_DID_FINISH_LAUNCHING:
        if (g_native.launched)
            return;
        g_native.launched = true;
        break;
    case DE_NATIVE_DID_BECOME_ACTIVE: g_native.active = true; break;
    case DE_NATIVE_WILL_RESIGN_ACTIVE:
    case DE_NATIVE_DID_ENTER_BACKGROUND:
    case DE_NATIVE_WILL_TERMINATE: g_native.active = false; break;
    default: break;
    }
    u32 serials[DE_NATIVE_MAX_MODULES];
    const u32 n = g_native.count;
    for (u32 i = 0; i < n; i++)
        serials[i] = g_native.mods[i].serial;
    for (u32 i = 0; i < n; i++) {
        const de__native_slot *s = de__native_live(serials[i]);
        if (s && s->desc.on_event) {
            const de_native_module_desc d = s->desc;
            d.on_event(ev, d.user);
        }
    }
}

bool de__native_dispatch_open_url(const char *url) {
    if (url == NULL)
        return false;
    u32 serials[DE_NATIVE_MAX_MODULES];
    const u32 n = g_native.count;
    for (u32 i = 0; i < n; i++)
        serials[i] = g_native.mods[i].serial;
    for (u32 i = 0; i < n; i++) {
        const de__native_slot *s = de__native_live(serials[i]);
        if (s && s->desc.on_open_url) {
            const de_native_module_desc d = s->desc;
            if (d.on_open_url(url, d.user))
                return true;
        }
    }
    return false;
}

void de__native_reset(void) {
    memset(&g_native, 0, sizeof g_native);
}
