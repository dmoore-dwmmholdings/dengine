/*
 * count21: the sample game plug-in of the session host (DENG-942, Disegno DBE-R16.AC2, DBE-R17).
 *
 * A non-card game: seats take turns adding 1, 2 or 3 to a shared counter, and whoever brings it to
 * 21 or more loses. Each seat also holds a secret number (1..100) drawn from the session seed,
 * which only that seat's view shows: enough hidden state to test view filtering.
 *
 * Built twice by tests/unit/session/CMakeLists.txt: as a shared library (loaded with
 * de_session_plugin_load, like a server) and linked statically into the tests (like a device).
 * COUNT21_ABI_MAJOR overrides the ABI major version, to build a plug-in the host must refuse.
 * It includes only de_session.h and the C library: a plug-in never links the engine.
 *
 * Session clock (DENG-1091): when the config is one byte with value 1, the plug-in runs a round
 * clock of C21_CLOCK_MS from the first accepted action; when it expires nobody has won and the
 * game ends as a draw (scores 0). The clock is in bit 1 of the snapshot's `ended` word.
 *
 * Start timer (DENG-1360, ABI 1.2): when the config is one byte with value 2, on_started() asks
 * for a C21_TURN_MS turn timer on seat 0, the first seat to move. The flag is in bit 2 of the
 * snapshot's `ended` word.
 *
 * Action: 1 byte, the amount (1..3). View (20 bytes, little-endian u32): counter, seat to move,
 * own seat, own secret, ended. Rejection reasons: 1 out of turn, 2 bad amount, 3 game over.
 */
#include <dengine/de_session.h>

#include <stdlib.h>
#include <string.h>

#ifndef COUNT21_ABI_MAJOR
#define COUNT21_ABI_MAJOR DE_SESSION_PLUGIN_ABI_MAJOR
#endif

#define C21_TARGET 21u
#define C21_SEATS_MAX 8u
#define C21_CLOCK_MS 90000u
#define C21_TURN_MS 30000u

typedef struct c21_state {
    u32 seats, counter, turn, ended, clock_on, start_timer;
    u32 secret[C21_SEATS_MAX];
} c21_state;

static void put32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}
static u32 get32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 splitmix(u64 *x) {
    u64 z = (*x += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static void *c21_create(const de_session_plugin_config *cfg, const u8 *seed) {
    if (!cfg || cfg->seats < 2 || cfg->seats > C21_SEATS_MAX)
        return NULL;
    c21_state *s = (c21_state *)calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->seats = cfg->seats;
    s->clock_on = cfg->data && cfg->size == 1 && *(const u8 *)cfg->data == 1;
    s->start_timer = cfg->data && cfg->size == 1 && *(const u8 *)cfg->data == 2;
    u64 x = 0;
    for (u32 i = 0; i < DE_SESSION_SEED_BYTES; ++i)
        x = x * 131u + seed[i];
    for (u32 i = 0; i < s->seats; ++i)
        s->secret[i] = 1u + (u32)(splitmix(&x) % 100u);
    return s;
}

static void c21_apply(void *state, u32 seat, const void *action, u32 size,
                      de_session_plugin_result *out) {
    c21_state *s = (c21_state *)state;
    out->status = DE_SESSION_APPLY_REJECTED;
    if (s->ended) {
        out->reason = 3;
        return;
    }
    if (seat != s->turn) {
        out->reason = 1;
        return;
    }
    u8 k = size == 1 ? *(const u8 *)action : 0;
    if (k < 1 || k > 3) {
        out->reason = 2;
        return;
    }
    out->status = DE_SESSION_APPLY_ACCEPTED;
    s->counter += k;
    if (s->counter >= C21_TARGET) {
        s->ended = 1;
        out->ended = 1;
        for (u32 i = 0; i < s->seats; ++i)
            out->scores[i] = i == seat ? -1 : 1;
        return;
    }
    if (s->clock_on && s->counter == k)
        out->clock_ms = C21_CLOCK_MS; /* the first action starts the round clock */
    s->turn = (s->turn + 1u) % s->seats;
    out->timer_seat = s->turn;
    out->timer_ms = C21_TURN_MS;
}

static u32 c21_legal(const void *state, u32 seat, u8 *out, u32 cap) {
    const c21_state *s = (const c21_state *)state;
    if (s->ended || seat != s->turn)
        return 0;
    if (cap >= 3) {
        out[0] = 1;
        out[1] = 2;
        out[2] = 3;
    }
    return 3;
}

static u32 c21_view(const void *state, u32 seat, u8 *out, u32 cap) {
    const c21_state *s = (const c21_state *)state;
    if (cap < 20)
        return 20;
    put32(out, s->counter);
    put32(out + 4, s->turn);
    put32(out + 8, seat);
    put32(out + 12, seat < s->seats ? s->secret[seat] : 0);
    put32(out + 16, s->ended);
    return 20;
}

static u32 c21_snapshot(const void *state, u8 *out, u32 cap) {
    const c21_state *s = (const c21_state *)state;
    u32 n = 16u + 4u * s->seats;
    if (cap < n)
        return n;
    put32(out, s->seats);
    put32(out + 4, s->counter);
    put32(out + 8, s->turn);
    put32(out + 12, s->ended | (s->clock_on << 1) | (s->start_timer << 2));
    for (u32 i = 0; i < s->seats; ++i)
        put32(out + 16 + 4 * i, s->secret[i]);
    return n;
}

static void *c21_restore(const void *data, u32 size) {
    const u8 *p = (const u8 *)data;
    if (!p || size < 16)
        return NULL;
    u32 seats = get32(p);
    if (seats < 2 || seats > C21_SEATS_MAX || size != 16u + 4u * seats)
        return NULL;
    c21_state *s = (c21_state *)calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->seats = seats;
    s->counter = get32(p + 4);
    s->turn = get32(p + 8) % seats;
    s->ended = get32(p + 12) & 1u;
    s->clock_on = (get32(p + 12) >> 1) & 1u;
    s->start_timer = (get32(p + 12) >> 2) & 1u;
    for (u32 i = 0; i < seats; ++i)
        s->secret[i] = get32(p + 16 + 4 * i);
    return s;
}

static u32 c21_default(const void *state, u32 seat, u8 *out, u32 cap) {
    (void)state;
    (void)seat;
    if (cap >= 1)
        out[0] = 1;
    return 1;
}

static u32 c21_bot(const void *state, u32 seat, u32 level, u8 *out, u32 cap) {
    const c21_state *s = (const c21_state *)state;
    (void)seat;
    u32 k = 1;
    if (level > 0 && s->counter < C21_TARGET - 1u) {
        k = (C21_TARGET - 1u - s->counter) % 4u; /* leave the opponent on 20 */
        if (k == 0)
            k = 1;
    }
    if (cap >= 1)
        out[0] = (u8)k;
    return 1;
}

static void c21_clock(void *state, de_session_plugin_result *out) {
    c21_state *s = (c21_state *)state;
    if (s->ended)
        return;
    s->ended = 1;
    out->status = DE_SESSION_APPLY_ACCEPTED;
    out->ended = 1; /* a draw: scores stay 0 */
}

static void c21_started(const void *state, de_session_plugin_result *out) {
    const c21_state *s = (const c21_state *)state;
    if (!s->start_timer)
        return;
    out->timer_seat = s->turn; /* the first seat to move */
    out->timer_ms = C21_TURN_MS;
}

static void c21_destroy(void *state) {
    free(state);
}

static const de_session_plugin_api count21_api = {
    .abi_major = COUNT21_ABI_MAJOR,
    .abi_minor = DE_SESSION_PLUGIN_ABI_MINOR,
    .struct_size = (u32)sizeof(de_session_plugin_api),
    .name = "count21",
    .version = "1.0.0",
    .min_seats = 2,
    .max_seats = C21_SEATS_MAX,
    .create = c21_create,
    .apply = c21_apply,
    .legal_moves = c21_legal,
    .view = c21_view,
    .tick = NULL,
    .snapshot = c21_snapshot,
    .restore = c21_restore,
    .default_action = c21_default,
    .bot_action = c21_bot,
    .destroy = c21_destroy,
    .clock = c21_clock,
    .on_started = c21_started,
};

#ifdef COUNT21_SHARED
DE_SESSION_PLUGIN_EXPORT const de_session_plugin_api *de_session_plugin_entry(void);
const de_session_plugin_api *de_session_plugin_entry(void) {
    return &count21_api;
}
#else
const de_session_plugin_api *count21_plugin_entry(void);
const de_session_plugin_api *count21_plugin_entry(void) {
    return &count21_api;
}
#endif
