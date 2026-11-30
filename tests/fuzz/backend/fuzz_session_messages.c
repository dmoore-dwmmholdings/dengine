/* Fuzz target: client messages into the session host (DENG-942, Disegno DBE-R16.AC1).
 *
 * The input is a list of [u8 conn][u8 len][len bytes] records sent over the in-process loopback
 * to a count21 session (tests/unit/session/count21_plugin.c). A JOIN whose ticket byte is 0xff is
 * swapped for a valid host-issued ticket, so the fuzzer also reaches the joined-client paths.
 * Connection index 3 closes the connection; a record with len 0 advances host time. */
#include <string.h>

#include <dengine/de_session.h>

const de_session_plugin_api *count21_plugin_entry(void);

int LLVMFuzzerTestOneInput(const u8 *data, size_t size);
int LLVMFuzzerTestOneInput(const u8 *data, size_t size) {
    de_session_loopback *lb = NULL;
    de_session_transport t;
    if (de_session_loopback_create(NULL, &lb, &t) != DE_OK)
        return 0;
    de_session_host_desc hd = {.mode = DE_SESSION_MODE_LAN, .transport = t, .grace_ms = 1000};
    de_session_host *h = NULL;
    de_session_plugin *p = NULL;
    u32 sid = 0;
    static const u8 seed[DE_SESSION_SEED_BYTES] = {9};
    if (de_session_host_create(&hd, &h) != DE_OK)
        goto done;
    de_session_loopback_bind(lb, h);
    if (de_session_plugin_from_entry(count21_plugin_entry, NULL, &p) != DE_OK)
        goto done;
    de_session_desc sd = {.plugin = p, .seats = 3, .seed = seed};
    if (de_session_create(h, &sd, &sid) != DE_OK)
        goto done;
    u64 conn[3] = {0};
    for (u32 i = 0; i < 3; ++i)
        if (de_session_loopback_connect(lb, &conn[i]) != DE_OK)
            goto done;
    size_t at = 0;
    u8 msg[300], sink[DE_SESSION_ACTION_MAX + 64];
    while (at + 2 <= size) {
        u32 c = data[at] % 4u, len = data[at + 1];
        at += 2;
        if (len > size - at)
            len = (u32)(size - at);
        if (c == 3) {
            de_session_loopback_close(lb, conn[len % 3u]);
        } else if (len == 0) {
            de_session_host_update(h, 400);
        } else {
            memcpy(msg, data + at, len);
            if (len >= 3 && msg[0] == 1 && msg[2] == 0xff &&
                de_session_issue_ticket(h, sid, c, msg + 2) == DE_OK) {
                msg[1] = DE_SESSION_TICKET_BYTES;
                len = 2 + DE_SESSION_TICKET_BYTES;
            }
            de_session_loopback_send(lb, conn[c], msg, len);
        }
        at += len;
        for (u32 i = 0; i < 3; ++i)
            while (de_session_loopback_recv(lb, conn[i], sink, sizeof sink) != 0) {
            }
    }
done:
    de_session_host_destroy(h);
    de_session_plugin_unload(p);
    de_session_loopback_destroy(lb);
    return 0;
}
