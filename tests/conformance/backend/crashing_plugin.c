/*
 * crashing_plugin: a test game plug-in that crashes on purpose (DENG-1093, Disegno DBE-R17.AC3).
 *
 * It is count21 (tests/unit/session/count21_plugin.c) except that apply() crashes the process when
 * the action is the single byte CRASHING_PLUGIN_TRIGGER. Every other action behaves as in count21.
 * It runs only in session pool worker processes: the conformance crash_isolation check
 * (src/backend/conformance_crash.c) and the pool's unit tests (DENG-1099).
 */
#include <dengine/de_session.h>

#include <stdlib.h>
#include <string.h>

#define CRASHING_PLUGIN_TRIGGER 0xFFu

const de_session_plugin_api *count21_plugin_entry(void);
const de_session_plugin_api *crashing_plugin_entry(void);

static void crashing_apply(void *state, u32 seat, const void *action, u32 size,
                           de_session_plugin_result *out) {
    if (size == 1 && *(const u8 *)action == CRASHING_PLUGIN_TRIGGER) {
        volatile int *null_ptr = NULL;
        *null_ptr = 1; /* a segmentation fault */
        abort();       /* in case the write did not trap */
    }
    count21_plugin_entry()->apply(state, seat, action, size, out);
}

const de_session_plugin_api *crashing_plugin_entry(void) {
    static de_session_plugin_api api;
    api = *count21_plugin_entry();
    api.name = "count21-crash";
    api.apply = crashing_apply;
    return &api;
}
