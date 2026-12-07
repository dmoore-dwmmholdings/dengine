/*
 * startup_trace.c: startup phase timing (DENG-1322). See startup_trace.h.
 */
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* getenv, fopen (DENG-1321: the windows-xwin-dev build) */
#endif

#include "startup_trace.h"

#include <dengine/de_platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#if !defined(_WIN32)
#include <dirent.h>
#endif

#define STARTUP_MAX_MARKS 24u

static struct {
    u64 origin_ns; /* de_time_now_ns() value of the process start (or the first mark) */
    bool have_origin;
    bool process_start_known;
    bool reported;
    u32 count;
    char cache[8];
    const char *name[STARTUP_MAX_MARKS];
    u64 at_ns[STARTUP_MAX_MARKS]; /* de_time_now_ns() at the mark */
} g_st;

/* The process start in the de_time_now_ns() timebase, or `now` when the OS cannot say. */
static u64 startup_origin(u64 now) {
#if defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid()};
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    memset(&kp, 0, sizeof kp);
    if (sysctl(mib, 4, &kp, &len, NULL, 0) == 0 && len == sizeof kp &&
        kp.kp_proc.p_un.__p_starttime.tv_sec != 0) {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) == 0) {
            const i64 age_us =
                ((i64)tv.tv_sec - (i64)kp.kp_proc.p_un.__p_starttime.tv_sec) * 1000000 +
                ((i64)tv.tv_usec - (i64)kp.kp_proc.p_un.__p_starttime.tv_usec);
            if (age_us >= 0 && (u64)age_us * 1000u <= now) {
                g_st.process_start_known = true;
                return now - (u64)age_us * 1000u;
            }
        }
    }
#endif
    return now;
}

void de__startup_mark(const char *phase) {
    const u64 now = de_time_now_ns();
    if (!g_st.have_origin) {
        g_st.origin_ns = startup_origin(now);
        g_st.have_origin = true;
    }
    if (g_st.count >= STARTUP_MAX_MARKS)
        return;
    g_st.name[g_st.count] = phase;
    g_st.at_ns[g_st.count] = now;
    ++g_st.count;
}

u32 de__startup_mark_count(void) {
    return g_st.count;
}

u64 de__startup_mark_ns(u32 i) {
    return i < g_st.count ? g_st.at_ns[i] - g_st.origin_ns : 0;
}

const char *de__startup_mark_name(u32 i) {
    return i < g_st.count ? g_st.name[i] : "";
}

void de__startup_reset(void) {
    memset(&g_st, 0, sizeof g_st);
}

/* "warm": the pipeline cache directory holds files; "cold": it is missing or empty. */
static const char *startup_cache_state(void) {
#if !defined(_WIN32)
    char path[1024];
    if (de_fs_resolve("cache:/pipelines", path, sizeof path) != DE_OK) {
        de_error_clear();
        return "cold";
    }
    DIR *d = opendir(path);
    if (d == NULL)
        return "cold";
    bool any = false;
    for (struct dirent *e; (e = readdir(d)) != NULL && !any;)
        any = e->d_name[0] != '.';
    closedir(d);
    return any ? "warm" : "cold";
#else
    return "unknown";
#endif
}

void de__startup_sample_cache(void) {
    snprintf(g_st.cache, sizeof g_st.cache, "%s", startup_cache_state());
}

void de__startup_report(f32 renderer_pipeline_ms) {
    if (g_st.reported || !g_st.have_origin)
        return;
    de__startup_mark("first_frame");
    g_st.reported = true;
    const double first_ms = (double)de__startup_mark_ns(g_st.count - 1) * 1e-6;
    char line[1024];
    int n = snprintf(line, sizeof line, "first_frame_ms=%.1f", first_ms);
    double prev = 0.0;
    for (u32 i = 0; i + 1 < g_st.count && n > 0 && (size_t)n < sizeof line; ++i) {
        const double t = (double)de__startup_mark_ns(i) * 1e-6;
        n += snprintf(line + n, sizeof line - (size_t)n, " %s=%.1f(+%.1f)", g_st.name[i], t,
                      t - prev);
        prev = t;
    }
    if (n > 0 && (size_t)n < sizeof line && renderer_pipeline_ms > 0.0f)
        n += snprintf(line + n, sizeof line - (size_t)n, " renderer_pipelines_ms=%.1f",
                      (double)renderer_pipeline_ms);
    const de_log_category log = de_log_register_category("host", DE_LOG_INFO);
    DE_INFO(log, "startup (%s, %s shader cache): %s",
            g_st.process_start_known ? "from process start" : "from host entry",
            g_st.cache[0] ? g_st.cache : "unknown", line);
    const char *path = getenv("DE_STARTUP_REPORT");
    if (path != NULL && path[0] != '\0') {
        FILE *f = fopen(path, "a");
        if (f != NULL) {
            fprintf(f, "STARTUP cache=%s %s\n", g_st.cache[0] ? g_st.cache : "unknown", line);
            fclose(f);
        }
    }
}
