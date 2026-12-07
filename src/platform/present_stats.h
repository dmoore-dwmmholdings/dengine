/*
 * present_stats.h: frame pacing statistics (DENG-1321; internal, not installed).
 *
 * Include as "platform/present_stats.h". Pure arithmetic on timestamps the caller measured, so
 * tests drive it with a fake clock. Two sample kinds:
 *   - present times: when each frame reached the display (Metal: CAMetalDrawable.presentedTime
 *     mapped to the de_time_now_ns() timebase; other backends: the time the present call
 *     returned). Their differences are the present intervals.
 *   - CPU frame times: the main thread's own work per frame (frame begin to the pacer wait).
 * The acceptance numbers of DENG-1321 are in de__pace_check().
 */
#ifndef DE_PLATFORM_PRESENT_STATS_H
#define DE_PLATFORM_PRESENT_STATS_H

#include <dengine/de_base.h>

DE_EXTERN_C_BEGIN

/** 16.67 ms: one frame at 60 Hz. A present interval above this is a missed 60 Hz frame. */
#define DE__PACE_OVER_NS 16670000ull

/** Order statistics of a set of durations. All times in milliseconds. */
typedef struct de__pace_summary {
    u32 count;
    f64 p50_ms, p95_ms, p99_ms, max_ms, mean_ms;
    /** Samples above DE__PACE_OVER_NS. */
    u32 over_16_7;
} de__pace_summary;

/** Differences of consecutive `times` (n >= 2 entries) into `out` (n - 1 entries). Entries that
 * are not increasing are stored as 0. @return n - 1, or 0 when n < 2. */
u32 de__pace_intervals(const u64 *times_ns, u32 n, u64 *out_ns);

/** Summarises `n` durations. Sorts `ns` in place. Nearest-rank percentiles. n = 0 gives zeros. */
void de__pace_summarize(u64 *ns, u32 n, de__pace_summary *out);

/** The display rate the intervals show: 120 when the median interval is under 12.5 ms, 60 when
 * under 25 ms, else 0 (unknown, or a paced-down game). `s` is a summary of present intervals. */
u32 de__pace_display_hz(const de__pace_summary *s);

/** Verdict of one sample against the DENG-1321 acceptance. */
typedef struct de__pace_verdict {
    u32 display_hz;  /**< the display's refresh rate (DENG-1348: from the window when known, else
                      * de__pace_display_hz); 0: unknown, no verdict on the present interval */
    u32 paced_hz;    /**< the rate the presents show (de__pace_display_hz); below display_hz when
                      * the window runs slower than the display */
    bool present_ok; /**< 120 Hz: p95 < 8.8 ms, p99 < 9.5 ms, over_16_7 per 10 s <= 1; 60 Hz: p99
                        < 17.5 ms */
    bool cpu_ok;     /**< CPU frame time p95 < 3 ms */
} de__pace_verdict;

/**
 * Checks a sample. `present` summarises present intervals, `cpu` the CPU frame times,
 * `sample_ns` is the length of the sample (the over-16.67 ms limit is 1 per 10 s, scaled).
 */
de__pace_verdict de__pace_check(const de__pace_summary *present, const de__pace_summary *cpu,
                                u64 sample_ns);

/**
 * As de__pace_check, with the display's real refresh rate `display_hz` (0: unknown, infer it from
 * the intervals). A window that runs below the display rate keeps the display's rate and its
 * limits (DENG-1348): 100 Hz and above use the 120 Hz limits, 50 Hz and above the 60 Hz limits.
 */
de__pace_verdict de__pace_check_hz(const de__pace_summary *present, const de__pace_summary *cpu,
                                   u64 sample_ns, u32 display_hz);

/* ---- Present time ring (the producer is a GPU backend, the reader is the main loop) ---- */

/** Capacity of the ring: 10 minutes at 120 Hz. Older entries are overwritten. */
#define DE__PRESENT_RING_CAP 131072u

/** Turns recording on or off (off at start; the backend asks de__present_ring_enabled() first,
 * so a disabled run takes no clock and installs no handler). Enabling clears the ring. */
void de__present_ring_enable(bool on);
bool de__present_ring_enabled(void);

/** Appends one present time (ns, de_time_now_ns() timebase). Thread-safe. */
void de__present_ring_push(u64 ns);

/** Copies up to `cap` of the newest entries, oldest first, into `out`. @return the count. */
u32 de__present_ring_copy(u64 *out, u32 cap);

DE_EXTERN_C_END
#endif /* DE_PLATFORM_PRESENT_STATS_H */
