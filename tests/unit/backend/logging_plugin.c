/*
 * logging_plugin: a test game plug-in that writes log records (DENG-1103).
 *
 * It is count21 (tests/unit/session/count21_plugin.c) except that apply() logs when the action is
 * a single trigger byte. Every other action behaves as in count21. Inside a session pool worker
 * process the records must reach the parent's log sinks (session_worker.c, LOG events).
 *   LOGGING_PLUGIN_ONE   one line: "hello from the worker child"
 *   LOGGING_PLUGIN_BIG   one line of 900 'x' after "big:"
 *   LOGGING_PLUGIN_FLOOD LOGGING_PLUGIN_FLOOD_COUNT lines "flood N" as fast as possible
 */
#include <dengine/de_base.h>
#include <dengine/de_session.h>

#define LOGGING_PLUGIN_ONE         0xF1u
#define LOGGING_PLUGIN_BIG         0xF2u
#define LOGGING_PLUGIN_FLOOD       0xF3u
#define LOGGING_PLUGIN_FLOOD_COUNT 5000u

const de_session_plugin_api *count21_plugin_entry(void);
const de_session_plugin_api *logging_plugin_entry(void);

static void logging_apply(void *state, u32 seat, const void *action, u32 size,
                          de_session_plugin_result *out) {
    if (size == 1) {
        const u8 k = *(const u8 *)action;
        if (k == LOGGING_PLUGIN_ONE) {
            DE_INFO(DE_LOG_CAT_GENERAL, "hello from the worker child");
        } else if (k == LOGGING_PLUGIN_BIG) {
            char big[901];
            for (u32 i = 0; i < sizeof big - 1; ++i)
                big[i] = 'x';
            big[sizeof big - 1] = '\0';
            DE_INFO(DE_LOG_CAT_GENERAL, "big:%s", big);
        } else if (k == LOGGING_PLUGIN_FLOOD) {
            for (u32 i = 0; i < LOGGING_PLUGIN_FLOOD_COUNT; ++i)
                DE_INFO(DE_LOG_CAT_GENERAL, "flood %u", (unsigned)i);
        }
    }
    count21_plugin_entry()->apply(state, seat, action, size, out);
}

const de_session_plugin_api *logging_plugin_entry(void) {
    static de_session_plugin_api api;
    api = *count21_plugin_entry();
    api.name = "count21-log";
    api.apply = logging_apply;
    return &api;
}
