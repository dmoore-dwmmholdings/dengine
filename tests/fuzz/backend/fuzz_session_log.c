/* Fuzz target: session input logs into de_session_replay (DENG-953, Disegno DBE-R19, DBE-R20).
 *
 * The input is a log file (the record format in include/dengine/de_session.h), replayed through
 * the count21 sample plug-in (tests/unit/session/count21_plugin.c) twice: with the seed its END
 * record reveals, and with the corpus seed {9, 0, ...}. Replay must refuse a malformed or forged
 * log with an error, never read past the input or crash. */
#include <dengine/de_session.h>

const de_session_plugin_api *count21_plugin_entry(void);

int LLVMFuzzerTestOneInput(const u8 *data, size_t size);
int LLVMFuzzerTestOneInput(const u8 *data, size_t size) {
    static de_session_plugin *p;
    if (!p && de_session_plugin_from_entry(count21_plugin_entry, NULL, &p) != DE_OK)
        return 0;
    static const u8 seed[DE_SESSION_SEED_BYTES] = {9};
    de_session_replay_result r;
    (void)de_session_replay(p, data, size, NULL, &r);
    (void)de_session_replay(p, data, size, seed, &r);
    return 0;
}
