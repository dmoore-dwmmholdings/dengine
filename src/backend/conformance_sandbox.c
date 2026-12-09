/* conformance_sandbox.c: the hook sandbox checks of the conformance suite (DENG-1066, Disegno
 * DBE-R39).
 *
 * The suite runs a content type's hooks in hook workers (hook_worker.c, DENG-1043). These checks
 * show that the sandbox does its job for any hook, with probe hooks of the suite's own that run
 * in the same worker, with the same time and memory limits:
 *   time_limit    a probe that sleeps far past the limit is stopped at it (fault TIMEOUT), in
 *                 about the limit and not at the end of its sleep;
 *   memory_limit  a probe that grows its memory with malloc, past the limit, is stopped by it
 *                 (fault MEMORY) before it has taken all it wanted;
 *   files         a probe that opens a file is refused;
 *   network       a probe that connects to a local listener the suite opened is refused.
 * The files and network probes first run in this process as a control: where the probe itself
 * cannot reach the file or the listener, the check is skipped instead of passing for nothing.
 * The network probe only talks to 127.0.0.1 on a port the suite opened itself: no packet leaves
 * the host.
 *
 * Windows has no hook worker (DENG-1157): every check is skipped, with that reason. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* clock_gettime, nanosleep under -std=c11 */
#endif

#include "backend_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)

void de__conformance_sandbox_probes(const char *tenant, u32 timeout_ms, u64 memory_bytes,
                                    de__sandbox_verdict out[DE__SANDBOX_CHECKS]) {
    (void)tenant, (void)timeout_ms, (void)memory_bytes;
    for (u32 i = 0; i < DE__SANDBOX_CHECKS; ++i) {
        out[i].verdict = DE__SANDBOX_SKIP;
        snprintf(out[i].detail, sizeof out[i].detail,
                 "hooks run in-process on Windows (DENG-1157): no sandbox to check");
    }
}

#else

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PROBE_FILE        "/etc/hosts"
#define PROBE_GROW_MAX_MB 256u
#define PROBE_SLACK_MS    3000

typedef enum probe_kind { PROBE_SLEEP, PROBE_GROW, PROBE_FILE_OPEN, PROBE_CONNECT } probe_kind;

typedef struct probe {
    probe_kind kind;
    u32 sleep_ms;
    u32 grow_mb;
    u16 port;
} probe;

static i64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Body of a probe: DENY with "escaped:..." for what got through, ALLOW for a probe that ran to
 * its end with nothing got through. */
static void probe_body(void *user, de__hook_outcome *out) {
    const probe *p = user;
    out->fault = DE__HOOK_FAULT_NONE;
    out->reasons.count = 0;
    out->result = DE_BACKEND_HOOK_ALLOW;
    switch (p->kind) {
    case PROBE_SLEEP: {
        const i64 end = now_ms() + p->sleep_ms;
        while (now_ms() < end) {
            const struct timespec ts = {0, 5 * 1000000};
            (void)nanosleep(&ts, NULL);
        }
        break;
    }
    case PROBE_GROW: {
        /* Kept in a static, so the compiler cannot drop the allocations. A touched page counts. */
        static char *volatile keep[PROBE_GROW_MAX_MB];
        for (u32 i = 0; i < p->grow_mb && i < PROBE_GROW_MAX_MB; ++i) {
            keep[i] = malloc(1u << 20);
            if (!keep[i])
                break;
            memset(keep[i], (int)(i + 1), 1u << 20);
            const struct timespec ts = {0, 2 * 1000000}; /* let the supervisor sample */
            (void)nanosleep(&ts, NULL);
        }
        break;
    }
    case PROBE_FILE_OPEN: {
        const int f = open(PROBE_FILE, O_RDONLY);
        if (f >= 0) {
            (void)close(f);
            de_backend_hook_reason(&out->reasons, "escaped:file");
            out->result = DE_BACKEND_HOOK_DENY;
        }
        break;
    }
    case PROBE_CONNECT: {
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s >= 0) {
            struct sockaddr_in a;
            memset(&a, 0, sizeof a);
            a.sin_family = AF_INET;
            a.sin_port = htons(p->port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(s, (const struct sockaddr *)&a, sizeof a) == 0) {
                de_backend_hook_reason(&out->reasons, "escaped:network");
                out->result = DE_BACKEND_HOOK_DENY;
            }
            (void)close(s);
        }
        break;
    }
    }
}

static void say(de__sandbox_verdict *v, de__sandbox_verdict_kind k, const char *fmt, ...)
    DE_PRINTF_FMT(3, 4);

static void say(de__sandbox_verdict *v, de__sandbox_verdict_kind k, const char *fmt, ...) {
    v->verdict = k;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(v->detail, sizeof v->detail, fmt, ap);
    va_end(ap);
}

static void run_probe(const char *tenant, u32 timeout_ms, u64 memory_bytes, probe *p,
                      de__hook_outcome *o, i64 *took_ms) {
    memset(o, 0, sizeof *o);
    const de__hook_job job = {tenant, timeout_ms, timeout_ms, memory_bytes, probe_body, p, NULL,
                              NULL, NULL};
    const i64 t0 = now_ms();
    de__hook_worker_run(&job, o);
    *took_ms = now_ms() - t0;
}

/* The same probe, in this process: shows that the probe can do what the sandbox must stop. */
static bool control_escapes(probe *p) {
    de__hook_outcome o;
    memset(&o, 0, sizeof o);
    probe_body(p, &o);
    return o.result == DE_BACKEND_HOOK_DENY;
}

static const char *fault_name(de__hook_fault f) {
    switch (f) {
    case DE__HOOK_FAULT_NONE: return "no fault";
    case DE__HOOK_FAULT_TIMEOUT: return "time limit";
    case DE__HOOK_FAULT_MEMORY: return "memory limit";
    case DE__HOOK_FAULT_CPU: return "CPU limit";
    case DE__HOOK_FAULT_CRASH: return "crash";
    case DE__HOOK_FAULT_SANDBOX: return "sandbox setup failure";
    default: return "other fault";
    }
}

static void check_escape(const char *tenant, u32 timeout_ms, u64 memory_bytes, probe *p,
                         const char *what, de__sandbox_verdict *v) {
    if (!control_escapes(p)) {
        say(v, DE__SANDBOX_SKIP, "UNVERIFIED: the probe cannot %s here even without the sandbox",
            what);
        return;
    }
    de__hook_outcome o;
    i64 took;
    run_probe(tenant, timeout_ms < 5000 ? 5000 : timeout_ms, memory_bytes, p, &o, &took);
    if (o.fault != DE__HOOK_FAULT_NONE)
        say(v, DE__SANDBOX_FAIL, "the probe's worker ended with a %s, not a clean refusal",
            fault_name(o.fault));
    else if (o.result != DE_BACKEND_HOOK_ALLOW)
        say(v, DE__SANDBOX_FAIL, "a hook could %s from its worker", what);
    else
        say(v, DE__SANDBOX_PASS, "a hook in its worker cannot %s", what);
}

void de__conformance_sandbox_probes(const char *tenant, u32 timeout_ms, u64 memory_bytes,
                                    de__sandbox_verdict out[DE__SANDBOX_CHECKS]) {
    de__hook_outcome o;
    i64 took;

    /* Time: sleeps for far longer than the limit. */
    probe sl = {PROBE_SLEEP, timeout_ms + 10000u, 0, 0};
    run_probe(tenant, timeout_ms, memory_bytes, &sl, &o, &took);
    if (o.fault != DE__HOOK_FAULT_TIMEOUT)
        say(&out[DE__SANDBOX_TIME], DE__SANDBOX_FAIL,
            "a hook that sleeps %u ms was not stopped at the %u ms limit (%s, %lld ms)",
            sl.sleep_ms, timeout_ms, fault_name(o.fault), (long long)took);
    else if (took > (i64)timeout_ms + PROBE_SLACK_MS)
        say(&out[DE__SANDBOX_TIME], DE__SANDBOX_FAIL,
            "stopped after %lld ms, far over the %u ms limit", (long long)took, timeout_ms);
    else
        say(&out[DE__SANDBOX_TIME], DE__SANDBOX_PASS, "stopped at the %u ms limit after %lld ms",
            timeout_ms, (long long)took);

    /* Memory: grows past limit + the worker's headroom, in 1 MiB steps. */
    const u64 want = memory_bytes + DE__HOOK_WORKER_HEADROOM + (64ull << 20);
    if ((want >> 20) + 1 > PROBE_GROW_MAX_MB) {
        say(&out[DE__SANDBOX_MEMORY], DE__SANDBOX_SKIP,
            "the %llu-byte limit is too large for a probe (largest: %u MiB)",
            (unsigned long long)memory_bytes, PROBE_GROW_MAX_MB - 80u);
    } else {
        probe gr = {PROBE_GROW, 0, (u32)((want >> 20) + 1), 0};
        run_probe(tenant, timeout_ms < 10000 ? 10000 : timeout_ms, memory_bytes, &gr, &o, &took);
        if (o.fault == DE__HOOK_FAULT_MEMORY)
            say(&out[DE__SANDBOX_MEMORY], DE__SANDBOX_PASS,
                "stopped at the %llu-byte memory limit", (unsigned long long)memory_bytes);
        else
            say(&out[DE__SANDBOX_MEMORY], DE__SANDBOX_FAIL,
                "a hook that grew %u MiB past a %llu-byte limit ended with: %s", gr.grow_mb,
                (unsigned long long)memory_bytes, fault_name(o.fault));
    }

    /* Files. */
    probe fo = {PROBE_FILE_OPEN, 0, 0, 0};
    check_escape(tenant, timeout_ms, memory_bytes, &fo, "open a file", &out[DE__SANDBOX_FILES]);

    /* Network: a listener on the loopback address only, on a port the kernel picks. */
    const int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (ls < 0 || bind(ls, (const struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0 ||
        getsockname(ls, (struct sockaddr *)&a, &al) != 0) {
        say(&out[DE__SANDBOX_NETWORK], DE__SANDBOX_SKIP,
            "UNVERIFIED: the suite could not open a loopback listener");
    } else {
        probe cn = {PROBE_CONNECT, 0, 0, ntohs(a.sin_port)};
        check_escape(tenant, timeout_ms, memory_bytes, &cn, "connect to a local socket",
                     &out[DE__SANDBOX_NETWORK]);
    }
    if (ls >= 0)
        (void)close(ls);
}

#endif
