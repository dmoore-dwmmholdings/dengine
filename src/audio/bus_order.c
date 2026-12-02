/*
 * bus_order.c: the bus mix order (DENG-109; SPEC §14 "Graph"). A pure function: the game thread
 * calls it when buses, parents or sidechains change and hands the result to the mixer as a
 * DE__ACMD_BUS_ORDER command, so the audio thread never computes or allocates it.
 *
 * Constraints: a child bus comes before its parent (the child's output is added into the
 * parent's sum), and a sidechain key bus comes before every bus it ducks (its envelope is read
 * from the same block). Among the buses that may go next, the S25 order wins (deepest first, then
 * the higher bus id), so a mix without sidechains keeps the S25 order bit for bit.
 */
#include "audio/audio_internal.h"

#include <string.h>

bool de__bus_order_compute(u32 count, const u8 parent[64], const u8 *key, const u8 *host,
                           u32 edges, u8 out[64]) {
    if (count == 0 || count > 64)
        return false;
    u8 before[64][64];
    u32 npred[64];
    u32 depth[64];
    memset(before, 0, sizeof before);
    memset(npred, 0, sizeof npred);
    for (u32 id = 0; id < count; ++id) {
        u32 d = 0;
        for (u32 p = id; p != 0; p = parent[p]) {
            if (parent[p] >= count || parent[p] == p || ++d > count)
                return false; /* out of range, or a loop in the tree */
        }
        depth[id] = d;
        if (id != 0 && !before[id][parent[id]]) {
            before[id][parent[id]] = 1;
            ++npred[parent[id]];
        }
    }
    for (u32 i = 0; i < edges; ++i) {
        if (key[i] >= count || host[i] >= count || key[i] == host[i])
            return false;
        if (!before[key[i]][host[i]]) {
            before[key[i]][host[i]] = 1;
            ++npred[host[i]];
        }
    }
    /* The S25 order: depth descending, then id descending. */
    u8 base[64];
    u32 n = 0;
    for (u32 id = count; id-- > 0;) {
        u32 at = n++;
        while (at > 0 && depth[base[at - 1]] < depth[id]) {
            base[at] = base[at - 1];
            --at;
        }
        base[at] = (u8)id;
    }
    bool placed[64] = {false};
    u8 result[64];
    for (u32 k = 0; k < count; ++k) {
        u32 pick = 64;
        for (u32 i = 0; i < count; ++i)
            if (!placed[base[i]] && npred[base[i]] == 0) {
                pick = base[i];
                break;
            }
        if (pick == 64)
            return false; /* a cycle */
        placed[pick] = true;
        result[k] = (u8)pick;
        for (u32 b = 0; b < count; ++b)
            if (before[pick][b])
                --npred[b];
    }
    memcpy(out, result, count);
    return true;
}
