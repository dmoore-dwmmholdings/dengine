/*
 * startup_trace.h: startup phase timing (internal to src/host/, not installed). DENG-1322.
 *
 * Cheap on purpose: a mark is one clock read and a store into a fixed table. The host marks its
 * startup phases; the main loop calls de__startup_report() once, after the first frame was
 * submitted. The report is one log line, and one line appended to the file named by
 * DE_STARTUP_REPORT (when set), so a bench script can read it:
 *   STARTUP cache=warm|cold|unknown first_frame_ms=<ms> <phase>=<ms since process start> ...
 * Times are since process start where the OS can say (macOS), else since the host was entered.
 */
#ifndef DE_HOST_STARTUP_TRACE_H
#define DE_HOST_STARTUP_TRACE_H

#include <dengine/de_base.h>

DE_EXTERN_C_BEGIN

/** Marks `phase` (a string literal) now. The first mark also fixes the process start. At most 24
 * marks are kept; later ones are dropped. */
void de__startup_mark(const char *phase);

/** Reads whether the pipeline cache directory (cache:/pipelines) is warm (has files) or cold.
 * Call before anything creates a GPU device: the device fills the directory. */
void de__startup_sample_cache(void);

/** Marks `first_frame` and reports once per process (later calls do nothing). Logs through the
 * "host" category. `renderer_pipeline_ms` is the time de_renderer_create spent creating
 * pipelines (0: no renderer), reported as the opaque prewarm bucket. */
void de__startup_report(f32 renderer_pipeline_ms);

/** Test hook: forgets all marks and the report state. */
void de__startup_reset(void);

/** Marks recorded so far, and the nanoseconds since process start of mark `i` (0 out of range). */
u32 de__startup_mark_count(void);
u64 de__startup_mark_ns(u32 i);
const char *de__startup_mark_name(u32 i);

DE_EXTERN_C_END
#endif
