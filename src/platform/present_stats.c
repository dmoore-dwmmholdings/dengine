/* present_stats.c: frame pacing statistics (DENG-1321). See present_stats.h. */
#include "platform/present_stats.h"

#include <dengine/de_platform.h>

#include <stdlib.h>

static int cmp_u64(const void *a, const void *b) {
    const u64 x = *(const u64 *)a, y = *(const u64 *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

u32 de__pace_intervals(const u64 *t, u32 n, u64 *out) {
    if (n < 2 || !t || !out)
        return 0;
    for (u32 i = 1; i < n; ++i)
        out[i - 1] = t[i] > t[i - 1] ? t[i] - t[i - 1] : 0;
    return n - 1;
}

static f64 rank_ms(const u64 *s, u32 n, u32 pct) {
    u32 k = (u32)(((u64)n * pct + 99u) / 100u); /* nearest rank: ceil(n * pct / 100) */
    if (k == 0)
        k = 1;
    return (f64)s[k - 1] * 1e-6;
}

void de__pace_summarize(u64 *ns, u32 n, de__pace_summary *out) {
    *out = (de__pace_summary){0};
    if (!ns || n == 0)
        return;
    qsort(ns, n, sizeof *ns, cmp_u64);
    f64 sum = 0.0;
    for (u32 i = 0; i < n; ++i) {
        sum += (f64)ns[i];
        if (ns[i] > DE__PACE_OVER_NS)
            ++out->over_16_7;
    }
    out->count = n;
    out->p50_ms = rank_ms(ns, n, 50);
    out->p95_ms = rank_ms(ns, n, 95);
    out->p99_ms = rank_ms(ns, n, 99);
    out->max_ms = (f64)ns[n - 1] * 1e-6;
    out->mean_ms = sum / (f64)n * 1e-6;
}

u32 de__pace_display_hz(const de__pace_summary *s) {
    if (!s || s->count == 0)
        return 0;
    if (s->p50_ms > 0.0 && s->p50_ms < 12.5)
        return 120;
    if (s->p50_ms < 25.0)
        return 60;
    return 0;
}

de__pace_verdict de__pace_check(const de__pace_summary *present, const de__pace_summary *cpu,
                                u64 sample_ns) {
    return de__pace_check_hz(present, cpu, sample_ns, 0);
}

de__pace_verdict de__pace_check_hz(const de__pace_summary *present, const de__pace_summary *cpu,
                                   u64 sample_ns, u32 display_hz) {
    de__pace_verdict v = {0};
    v.paced_hz = de__pace_display_hz(present);
    v.display_hz = display_hz ? display_hz : v.paced_hz;
    const u32 cls = v.display_hz >= 100 ? 120 : v.display_hz >= 50 ? 60 : 0;
    if (!present || present->count == 0) {
        /* no presents recorded: no verdict on the interval */
    } else if (cls == 120) {
        /* 1 frame over 16.67 ms per 10 s, scaled to the sample (at least 1). */
        u64 allowed = sample_ns / 10000000000ull;
        if (allowed < 1)
            allowed = 1;
        v.present_ok =
            present->p95_ms < 8.8 && present->p99_ms < 9.5 && present->over_16_7 <= allowed;
    } else if (cls == 60) {
        v.present_ok = present->p99_ms < 17.5;
    }
    v.cpu_ok = cpu && cpu->count > 0 && cpu->p95_ms < 3.0;
    return v;
}

/* ---- ring ---- */

static de_mutex g_ring_mu;
static bool g_ring_inited;
static volatile bool g_ring_on;
static u64 *g_ring;
static u64 g_ring_total; /* pushes since enable */

void de__present_ring_enable(bool on) {
    if (!g_ring_inited) { /* main thread, before any backend thread pushes */
        de_mutex_init(&g_ring_mu);
        g_ring_inited = true;
    }
    de_mutex_lock(&g_ring_mu);
    if (on && !g_ring)
        g_ring = (u64 *)calloc(DE__PRESENT_RING_CAP, sizeof(u64));
    g_ring_total = 0;
    g_ring_on = on && g_ring != NULL;
    de_mutex_unlock(&g_ring_mu);
}

bool de__present_ring_enabled(void) {
    return g_ring_on;
}

void de__present_ring_push(u64 ns) {
    if (!g_ring_on)
        return;
    de_mutex_lock(&g_ring_mu);
    if (g_ring)
        g_ring[g_ring_total++ % DE__PRESENT_RING_CAP] = ns;
    de_mutex_unlock(&g_ring_mu);
}

u32 de__present_ring_copy(u64 *out, u32 cap) {
    if (!g_ring_inited || !out)
        return 0;
    de_mutex_lock(&g_ring_mu);
    u64 have = g_ring_total < DE__PRESENT_RING_CAP ? g_ring_total : DE__PRESENT_RING_CAP;
    u64 n = have < cap ? have : cap;
    for (u64 i = 0; i < n; ++i)
        out[i] = g_ring[(g_ring_total - n + i) % DE__PRESENT_RING_CAP];
    de_mutex_unlock(&g_ring_mu);
    return (u32)n;
}
