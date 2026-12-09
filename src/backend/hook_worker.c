/* hook_worker.c: content hooks in a sandboxed worker process (DENG-1043, Disegno DBE-R25.AC2).
 *
 * de__hook_worker_run() runs one hook call (a validator, publish, text filter or eligibility
 * hook) in a fresh child process and waits for its outcome. The server process never runs game
 * hook code itself, so a hook that crashes, hangs, spins or grows ends only its worker, and the
 * request gets a clear error (hook_failed, hook_timeout, hook_memory_limit).
 *
 * POSIX: fork() and a socket pair, as the session workers do (session_worker.c, DENG-1099).
 * fork() copies the server: the hook, its user data and the call's inputs (the version's bytes,
 * the metadata, the review text) are already in the child, so nothing but the outcome crosses the
 * line. One call is one worker: no state leaks from one call, account or tenant to the next.
 * The exchange:
 *   child   sets up its sandbox, then writes READY (or FAILED: the call fails closed);
 *   server  reads the child's memory size (the baseline), then writes GO;
 *   child   runs the hook and writes the outcome (a fixed-size frame), then exits;
 *   server  checks the frame strictly (the child is untrusted) and reaps the child.
 *
 * Limits, all enforced from outside the hook:
 *   wall time  the server kills the child (SIGKILL) at timeout_ms after GO (plus a small grace
 *              for the reply): DE__HOOK_FAULT_TIMEOUT.
 *   CPU time   RLIMIT_CPU of cpu_ms, rounded up to whole seconds (the rlimit's unit); the kernel
 *              ends the child with SIGXCPU (SIGKILL at the hard limit): DE__HOOK_FAULT_CPU.
 *   memory     the server samples the child every millisecond while it waits: its current and
 *              peak size (macOS: physical footprint; Linux: resident set, VmRSS and VmHWM). Past
 *              baseline + memory_bytes + DE__HOOK_WORKER_HEADROOM it kills the child:
 *              DE__HOOK_FAULT_MEMORY. The peak catches a burst between two samples. The hook's
 *              own ctx->alloc keeps its exact memory_bytes cap (content.c).
 *
 * Sandbox (no privileges needed): de__proc_sandbox_child() (shared with the session workers)
 * closes every inherited descriptor but the channel and stdio (no database, listening socket or
 * log file), makes no core files and caps open files; then an OS profile:
 *   macOS  sandbox_init("pure-computation"): no file opens, no network, no fork, no signals to
 *          other processes.
 *   Linux  a seccomp filter: socket, connect, bind, listen, accept, open, openat, creat,
 *          execve, ptrace, kill, fork and the file-changing calls fail with EACCES; clone only
 *          makes threads; tgkill only reaches the worker itself. It needs no_new_privs, which
 *          de__proc_sandbox_child() sets. A hook has no scratch directory, so it opens no file.
 * A child whose profile cannot be applied reports FAILED, and the call is refused
 * (DE__HOOK_FAULT_SANDBOX): hooks never run unsandboxed in PROCESS isolation.
 *
 * Windows (DENG-1157): CreateProcessAsUserW of this executable with `--de-hook-worker=<pipe>`,
 * as the session workers do (DENG-1101). A new process shares no memory with the server, so the
 * call crosses as data: the CALL request (hook_wire.c) names the hook by its module and offset
 * (the module's size and link time are checked in the worker) and carries the limits and every
 * input of the ctx. A hook's `user` must be NULL or constant data in the hook's module; a hook
 * that keeps state set at run time sees its initial value. The same READY, GO and outcome frame
 * as POSIX follow, and the server checks the frame with the same code (de__hook_frame_take).
 *   process    the worker runs under this process's token with all privileges but one removed
 *              (CreateRestrictedToken, DISABLE_MAX_PRIVILEGE), at low integrity: it cannot write
 *              to the user's files, registry or processes. It inherits only its pipe end and
 *              stderr (PROC_THREAD_ATTRIBUTE_HANDLE_LIST).
 *   job        it is in a Job Object before its first instruction: kill on job close (the worker
 *              never outlives its call), one process (no children), no error dialogs, no
 *              desktop or clipboard. At READY the server sets the caps from the worker's
 *              baseline: process memory (peak commit) at baseline + memory_bytes +
 *              DE__HOOK_WORKER_HEADROOM, and user CPU time at baseline + cpu_ms (exact, not
 *              whole seconds).
 *   wall time  the server ends the job (TerminateJobObject) at timeout_ms after GO, plus the
 *              same grace for the reply: DE__HOOK_FAULT_TIMEOUT.
 *   memory     the server samples the job's peak every millisecond; past the cap, or a worker
 *              that died at it: DE__HOOK_FAULT_MEMORY.
 *   CPU        a worker that died with its user time at the cap: DE__HOOK_FAULT_CPU.
 * Not yet on Windows (DENG-922 follow-up): no file reads and no network for the worker (low
 * integrity does not stop either; an AppContainer would). Workers need
 * de_backend_hook_worker_main() at the start of main(); until it has run in the process,
 * de__hook_worker_available() is false and hooks run in-process, as before.
 *
 * fork() in a server with other threads: the child runs only the hook and this file's code, and
 * leaves with _exit(). A lock another thread held at fork time (the C library protects malloc
 * across fork) would hang only the child, which the wall-time limit then kills. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#elif defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "backend_internal.h"

#include <string.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h> /* _aligned_malloc */
#include <stdlib.h> /* _exit, _set_abort_behavior */
#include <wchar.h>

#define HW_WORKER_ARG L"--de-hook-worker="
#define HW_SETUP_MS 5000
#define HW_REPLY_GRACE_MS 25
#define HW_KILLED_CODE 137u
#define HW_PATH_MAX 32768u
/* A process whose peak commit came this close to its job cap was stopped by the cap. */
#define HW_CAP_SLACK ((u64)1u << 20)

static volatile LONG g_hw_main;    /* de_backend_hook_worker_main() ran in this process */
static volatile LONG g_hw_hook;    /* ...and the out-of-process path is on */
static volatile LONG g_hw_counter; /* pipe names */

bool de__hook_worker_available(void) {
    return InterlockedCompareExchange(&g_hw_hook, 0, 0) != 0;
}

bool de__hook_worker_runs_bodies(void) {
    return false; /* a new process: only a job with a spec crosses */
}

void de__hook_worker_set_available(bool on) {
    const LONG v = on && InterlockedCompareExchange(&g_hw_main, 0, 0) != 0 ? 1 : 0;
    (void)InterlockedExchange(&g_hw_hook, v);
}

/* The C library heap: the worker child allocates from it, and so does the server for the CALL
 * request (a lane thread). */
static void *wh_alloc(void *user, size_t size, size_t align, u32 tag) {
    (void)user;
    (void)tag;
    if (align < sizeof(void *))
        align = sizeof(void *);
    return _aligned_malloc(size ? size : 1u, align);
}

static void wh_free(void *user, void *ptr, size_t size) {
    (void)user;
    (void)size;
    _aligned_free(ptr);
}

static void *wh_realloc(void *user, void *ptr, size_t old_size, size_t new_size, size_t align,
                        u32 tag) {
    void *p = wh_alloc(user, new_size, align, tag);
    if (p != NULL && ptr != NULL) {
        memcpy(p, ptr, old_size < new_size ? old_size : new_size);
        _aligned_free(ptr);
    }
    return p;
}

const de_allocator *de__hook_worker_heap(void) {
    static const de_allocator heap = {wh_alloc, wh_realloc, wh_free, NULL};
    return &heap;
}

static i64 mono_ms(void) {
    return (i64)GetTickCount64();
}

/* Size and link time stamp of a loaded image, from its PE headers. */
static bool image_info(HMODULE mod, u32 *size, u32 *stamp) {
    const u8 *base = (const u8 *)mod;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        dos->e_lfanew > 4096)
        return false;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
        return false;
    *size = (u32)nt->OptionalHeader.SizeOfImage;
    *stamp = (u32)nt->FileHeader.TimeDateStamp;
    return true;
}

/* ---------- Supervisor (Windows) ---------- */

typedef struct hw_win {
    const de__hook_job *job;
    HANDLE pipe; /* the server's end: overlapped */
    HANDLE ev;
    HANDLE jobh; /* the Job Object */
    HANDLE proc;
    bool started; /* GO was sent */
    u64 base;     /* peak commit at READY */
    u64 allowance;
} hw_win;

typedef enum hw_io { HW_IO_DONE, HW_IO_BROKEN, HW_IO_LATE, HW_IO_CANCEL, HW_IO_MEMORY } hw_io;

static u64 job_peak(HANDLE jobh) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    if (!QueryInformationJobObject(jobh, JobObjectExtendedLimitInformation, &li, sizeof li, NULL))
        return 0;
    return (u64)li.PeakProcessMemoryUsed;
}

static u64 job_user_100ns(HANDLE jobh) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai;
    memset(&ai, 0, sizeof ai);
    if (!QueryInformationJobObject(jobh, JobObjectBasicAccountingInformation, &ai, sizeof ai,
                                   NULL))
        return 0;
    return (u64)ai.TotalUserTime.QuadPart;
}

static bool hw_over(const hw_win *w) {
    const u64 peak = job_peak(w->jobh);
    return (peak > w->base ? peak - w->base : 0) > w->allowance;
}

/* Moves all of `n` bytes through the pipe by `deadline`. Wakes every 10 ms (1 ms once the hook
 * runs, to sample its memory) to see a cancel. */
static hw_io hw_xfer(hw_win *w, bool wr, void *data, size_t n, i64 deadline) {
    u8 *p = (u8 *)data;
    while (n) {
        const DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.hEvent = w->ev;
        (void)ResetEvent(o.hEvent);
        const BOOL ok = wr ? WriteFile(w->pipe, p, chunk, NULL, &o)
                           : ReadFile(w->pipe, p, chunk, NULL, &o);
        if (!ok && GetLastError() != ERROR_IO_PENDING)
            return HW_IO_BROKEN;
        hw_io why = HW_IO_DONE;
        for (;;) {
            const i64 left = deadline - mono_ms();
            const DWORD slice = w->started ? 1u : 10u;
            const DWORD wait = left <= 0 ? 0u : left < (i64)slice ? (DWORD)left : slice;
            if (WaitForSingleObject(o.hEvent, wait) == WAIT_OBJECT_0)
                break;
            if (w->job->cancelled != NULL && w->job->cancelled(w->job->cancel_user)) {
                why = HW_IO_CANCEL;
                break;
            }
            if (w->started && hw_over(w)) {
                why = HW_IO_MEMORY;
                break;
            }
            if (mono_ms() >= deadline) {
                why = HW_IO_LATE;
                break;
            }
        }
        DWORD done = 0;
        if (why != HW_IO_DONE) {
            (void)CancelIoEx(w->pipe, &o);
            (void)GetOverlappedResult(w->pipe, &o, &done, TRUE);
            return why;
        }
        if (!GetOverlappedResult(w->pipe, &o, &done, FALSE) || done == 0)
            return HW_IO_BROKEN;
        p += done;
        n -= done;
    }
    return HW_IO_DONE;
}

/* The pipe: the server's end in w->pipe (overlapped), the child's in *client (synchronous,
 * inheritable). One instance, local clients only, and the client must be this process. */
static bool hw_pipe(hw_win *w, HANDLE *client) {
    *client = INVALID_HANDLE_VALUE;
    u64 rnd = 0;
    if (de__backend_random(&rnd, sizeof rnd) != DE_OK) {
        de_error_clear(); /* the name only has to be unused; FIRST_PIPE_INSTANCE checks that */
        rnd = (u64)GetTickCount64() ^ ((u64)(uintptr_t)w << 16);
    }
    wchar_t name[96];
    (void)swprintf(name, sizeof name / sizeof name[0], L"\\\\.\\pipe\\dengine-hw-%lu-%ld-%016llx",
                   (unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement(&g_hw_counter),
                   (unsigned long long)rnd);
    w->pipe = CreateNamedPipeW(name,
                               PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE |
                                   FILE_FLAG_OVERLAPPED,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                   PIPE_REJECT_REMOTE_CLIENTS,
                               1, 65536, 65536, 0, NULL);
    if (w->pipe == INVALID_HANDLE_VALUE) {
        w->pipe = NULL;
        return false;
    }
    w->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->ev)
        return false;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    *client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, &sa, OPEN_EXISTING,
                          SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (*client == INVALID_HANDLE_VALUE)
        return false;
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = w->ev;
    if (!ConnectNamedPipe(w->pipe, &o)) {
        const DWORD e = GetLastError();
        DWORD n = 0;
        if (e == ERROR_IO_PENDING) {
            if (WaitForSingleObject(o.hEvent, 1000) != WAIT_OBJECT_0) {
                (void)CancelIoEx(w->pipe, &o);
                (void)GetOverlappedResult(w->pipe, &o, &n, TRUE);
                return false;
            }
            if (!GetOverlappedResult(w->pipe, &o, &n, FALSE))
                return false;
        } else if (e != ERROR_PIPE_CONNECTED) {
            return false;
        }
    }
    ULONG pid = 0;
    return GetNamedPipeClientProcessId(w->pipe, &pid) && pid == GetCurrentProcessId();
}

/* KILL_ON_JOB_CLOSE (the worker never outlives its call), no second process, no unhandled
 * exception dialog, no desktop or clipboard. The CPU and memory caps come at READY. */
static bool hw_limits(HANDLE jobh, u64 memory_cap, u64 user_100ns_cap) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                          JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                                          JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    li.BasicLimitInformation.ActiveProcessLimit = 1;
    if (memory_cap) {
        li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        li.ProcessMemoryLimit = (SIZE_T)memory_cap;
    }
    if (user_100ns_cap) {
        li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
        li.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = (LONGLONG)user_100ns_cap;
    }
    return SetInformationJobObject(jobh, JobObjectExtendedLimitInformation, &li, sizeof li) != 0;
}

static HANDLE hw_job(void) {
    HANDLE jobh = CreateJobObjectW(NULL, NULL);
    if (!jobh)
        return NULL;
    if (!hw_limits(jobh, 0, 0)) {
        (void)CloseHandle(jobh);
        return NULL;
    }
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                             JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                             JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
    (void)SetInformationJobObject(jobh, JobObjectBasicUIRestrictions, &ui, sizeof ui);
    return jobh;
}

/* This process's token with every privilege but SeChangeNotify removed, at low integrity: the
 * worker cannot write to medium-integrity files, registry keys or processes, nor open this
 * server's process. Its pipe and stderr are inherited handles, which need no access check. */
static HANDLE hw_token(void) {
    HANDLE tok = NULL, rtok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY |
                              TOKEN_ADJUST_DEFAULT,
                          &tok))
        return NULL;
    const BOOL made =
        CreateRestrictedToken(tok, DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL, 0, NULL, &rtok);
    (void)CloseHandle(tok);
    if (!made)
        return NULL;
    SID_IDENTIFIER_AUTHORITY label = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID low = NULL;
    bool ok = AllocateAndInitializeSid(&label, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0,
                                       &low) != 0;
    if (ok) {
        TOKEN_MANDATORY_LABEL tml;
        memset(&tml, 0, sizeof tml);
        tml.Label.Sid = low;
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        ok = SetTokenInformation(rtok, TokenIntegrityLevel, &tml,
                                 (DWORD)(sizeof tml + GetLengthSid(low))) != 0;
        (void)FreeSid(low);
    }
    if (!ok) {
        (void)CloseHandle(rtok);
        return NULL;
    }
    return rtok;
}

/* Starts the worker suspended under the restricted token, puts it in the job, resumes it. */
static bool hw_launch(hw_win *w, HANDLE client) {
    const size_t paths_bytes = sizeof(wchar_t) * HW_PATH_MAX * 2u;
    wchar_t *paths = (wchar_t *)malloc(paths_bytes);
    HANDLE tok = NULL, err = NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    SIZE_T attrs_size = 0;
    bool ok = false;
    if (!paths)
        return false;
    wchar_t *exe = paths, *cmd = paths + HW_PATH_MAX;
    const DWORD exe_len = GetModuleFileNameW(NULL, exe, HW_PATH_MAX);
    if (exe_len == 0 || exe_len >= HW_PATH_MAX - 64u)
        goto done;
    (void)swprintf(cmd, HW_PATH_MAX, L"\"%ls\" " HW_WORKER_ARG L"%llu", exe,
                   (unsigned long long)(uintptr_t)client);
    tok = hw_token();
    if (!tok)
        goto done;
    HANDLE inherit[2];
    DWORD n_inherit = 0;
    inherit[n_inherit++] = client;
    const HANDLE std_err = GetStdHandle(STD_ERROR_HANDLE);
    if (std_err && std_err != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), std_err, GetCurrentProcess(), &err, 0, TRUE,
                        DUPLICATE_SAME_ACCESS))
        inherit[n_inherit++] = err;
    else
        err = NULL;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attrs_size);
    attrs = attrs_size ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attrs_size) : NULL;
    if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &attrs_size)) {
        free(attrs);
        attrs = NULL;
        goto done;
    }
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                   sizeof(HANDLE) * n_inherit, NULL, NULL))
        goto done;
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = NULL;
    si.StartupInfo.hStdOutput = err;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    w->jobh = hw_job();
    if (!w->jobh)
        goto done;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessAsUserW(tok, exe, cmd, NULL, NULL, TRUE,
                              CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                              NULL, NULL, &si.StartupInfo, &pi))
        goto done;
    w->proc = pi.hProcess;
    /* In the job before it runs a single instruction. */
    if (!AssignProcessToJobObject(w->jobh, pi.hProcess)) {
        (void)TerminateProcess(pi.hProcess, HW_KILLED_CODE);
        (void)CloseHandle(pi.hThread);
        goto done;
    }
    (void)ResumeThread(pi.hThread);
    (void)CloseHandle(pi.hThread);
    ok = true;
done:
    if (attrs) {
        DeleteProcThreadAttributeList(attrs);
        free(attrs);
    }
    if (err)
        (void)CloseHandle(err);
    if (tok)
        (void)CloseHandle(tok);
    free(paths);
    return ok;
}

/* The CALL request for `spec`: where the hook is (its module, by path unless it is the
 * executable, and its offset in it), the limits and the inputs. False when the hook or its
 * `user` is not in a loaded image. */
static bool hw_request(const de__hook_job *job, u8 **out, size_t *out_size) {
    const de__hook_spec *spec = job->spec;
    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(uintptr_t)spec->fn, &mod))
        return false;
    de__hook_call_head h;
    memset(&h, 0, sizeof h);
    if (!image_info(mod, &h.image_size, &h.image_stamp))
        return false;
    const uintptr_t base = (uintptr_t)mod, fn = (uintptr_t)spec->fn, user = (uintptr_t)spec->user;
    h.fn_rva = (u64)(fn - base);
    /* `user` crosses only as an offset in the hook's module: constant data there, or NULL. */
    if (user != 0) {
        if (user <= base || user - base >= h.image_size)
            return false;
        h.user_rva = (u64)(user - base);
    }
    h.timeout_ms = job->timeout_ms;
    h.cpu_ms = job->cpu_ms;
    h.memory_bytes = job->memory_bytes;
    wchar_t *path = NULL;
    if (mod != GetModuleHandleW(NULL)) {
        path = (wchar_t *)malloc(sizeof(wchar_t) * HW_PATH_MAX);
        if (!path)
            return false;
        const DWORD len = GetModuleFileNameW(mod, path, HW_PATH_MAX);
        if (len == 0 || len >= HW_PATH_MAX || (u64)len * sizeof(wchar_t) > DE__HOOK_MODULE_MAX) {
            free(path);
            return false;
        }
        h.module_len = (u32)(len * sizeof(wchar_t));
    }
    const de_result r = de__hook_call_encode(&h, (const u8 *)path, spec->ctx,
                                             de__hook_worker_heap(), out, out_size);
    free(path);
    if (r != DE_OK) {
        de_error_clear();
        return false;
    }
    return true;
}

void de__hook_worker_run(const de__hook_job *job, de__hook_outcome *out) {
    memset(out, 0, sizeof *out);
    if (!de__hook_worker_available()) {
        job->body(job->user, out); /* no worker in this process: in-process, as before */
        return;
    }
    out->result = DE_BACKEND_HOOK_ERROR;
    out->fault = DE__HOOK_FAULT_SANDBOX;
    u8 *req = NULL;
    size_t req_size = 0;
    if (job->spec == NULL || job->spec->fn == NULL || job->spec->ctx == NULL ||
        !hw_request(job, &req, &req_size))
        return;
    hw_win w;
    memset(&w, 0, sizeof w);
    w.job = job;
    w.allowance = job->memory_bytes + DE__HOOK_WORKER_HEADROOM;
    HANDLE client = INVALID_HANDLE_VALUE;
    de__hook_fault fault = DE__HOOK_FAULT_SANDBOX; /* what a failure before GO means */
    de__hook_frame fr;
    bool done = false;
    u64 cpu_base = 0;
    const u32 cpu_ms = job->cpu_ms ? job->cpu_ms : 1000u;
    if (!hw_pipe(&w, &client) || !hw_launch(&w, client))
        goto end;
    (void)CloseHandle(client); /* the child holds its end: a dead child breaks the pipe */
    client = INVALID_HANDLE_VALUE;

    i64 deadline = mono_ms() + HW_SETUP_MS;
    hw_io io = hw_xfer(&w, true, req, req_size, deadline);
    u8 b = 0;
    if (io == HW_IO_DONE)
        io = hw_xfer(&w, false, &b, 1, deadline);
    if (io == HW_IO_CANCEL)
        fault = DE__HOOK_FAULT_CRASH;
    if (io != HW_IO_DONE || b != DE__HOOK_WIRE_READY)
        goto end;
    /* The baseline: the worker before the hook. Then the caps, from it. */
    w.base = job_peak(w.jobh);
    cpu_base = job_user_100ns(w.jobh);
    if (w.base == 0 ||
        !hw_limits(w.jobh, w.base + w.allowance, cpu_base + (u64)cpu_ms * 10000u))
        goto end;
    b = DE__HOOK_WIRE_GO;
    fault = DE__HOOK_FAULT_CRASH;
    if (hw_xfer(&w, true, &b, 1, mono_ms() + HW_SETUP_MS) != HW_IO_DONE)
        goto end;
    w.started = true;
    deadline = mono_ms() + (i64)job->timeout_ms + HW_REPLY_GRACE_MS;
    io = hw_xfer(&w, false, &fr, sizeof fr, deadline);
    if (io == HW_IO_DONE) {
        if (hw_over(&w) || job_peak(w.jobh) + HW_CAP_SLACK >= w.base + w.allowance)
            fault = DE__HOOK_FAULT_MEMORY; /* the hook ran into the job's cap */
        else
            done = true;
    } else if (io == HW_IO_LATE) {
        fault = DE__HOOK_FAULT_TIMEOUT;
    } else if (io == HW_IO_MEMORY) {
        fault = DE__HOOK_FAULT_MEMORY;
    }
end:
    if (client != INVALID_HANDLE_VALUE)
        (void)CloseHandle(client);
    if (w.jobh) {
        (void)TerminateJobObject(w.jobh, HW_KILLED_CODE);
        if (w.proc)
            (void)WaitForSingleObject(w.proc, 2000);
        /* A worker that died after GO with no frame: its cap ended it, or it crashed. */
        if (!done && w.started && fault == DE__HOOK_FAULT_CRASH && w.proc) {
            if (job_peak(w.jobh) + HW_CAP_SLACK >= w.base + w.allowance)
                fault = DE__HOOK_FAULT_MEMORY;
            else if (job_user_100ns(w.jobh) - cpu_base >= (u64)cpu_ms * 10000u)
                fault = DE__HOOK_FAULT_CPU;
        }
        (void)CloseHandle(w.jobh);
    }
    if (w.proc)
        (void)CloseHandle(w.proc);
    if (w.ev)
        (void)CloseHandle(w.ev);
    if (w.pipe)
        (void)CloseHandle(w.pipe);
    if (req)
        DE_FREE(de__hook_worker_heap(), req, req_size);
    if (done && de__hook_frame_take(&fr, out))
        return;
    out->result = DE_BACKEND_HOOK_ERROR;
    out->fault = fault;
    out->reasons.count = 0;
    out->miss_count = 0;
    out->signal = 0; /* Windows has no signals: a crash is an exit code */
}

/* ---------- the worker process (Windows) ---------- */

static bool child_io(HANDLE h, bool wr, void *data, size_t n) {
    u8 *p = (u8 *)data;
    while (n) {
        DWORD done = 0;
        const DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        const BOOL ok =
            wr ? WriteFile(h, p, chunk, &done, NULL) : ReadFile(h, p, chunk, &done, NULL);
        if (!ok || done == 0)
            return false;
        p += done;
        n -= done;
    }
    return true;
}

static void child_fail(HANDLE h) {
    const u8 b = DE__HOOK_WIRE_FAILED;
    (void)child_io(h, true, (void *)&b, 1);
    _exit(3);
}

/* Reads the CALL request, finds the hook in the same image as the server's (size and link time
 * checked), says READY, waits for GO, runs the hook and writes the outcome. Never returns. */
static void win_child(HANDLE h) {
    (void)SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#if defined(_MSC_VER)
    (void)_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT); /* no dialog, no dump */
#endif
    u32 size = 0;
    if (!child_io(h, false, &size, sizeof size))
        _exit(2);
    if (size < sizeof(de__hook_call_head) || size > DE__HOOK_CALL_MAX)
        child_fail(h);
    u8 *buf = (u8 *)malloc(size); /* never freed: the process ends after the call */
    if (!buf || !child_io(h, false, buf, size))
        child_fail(h);
    static de__hook_call_view v; /* the lookups are large: not on the stack */
    if (!de__hook_call_decode(buf, size, &v) || (v.head.module_len & 1u) != 0)
        child_fail(h);
    HMODULE mod = NULL;
    if (v.head.module_len) {
        const size_t n = v.head.module_len / sizeof(wchar_t);
        wchar_t *path = (wchar_t *)malloc(sizeof(wchar_t) * (n + 1u));
        if (!path)
            child_fail(h);
        memcpy(path, v.module, v.head.module_len);
        path[n] = L'\0';
        if (wcslen(path) != n)
            child_fail(h);
        mod = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    } else {
        mod = GetModuleHandleW(NULL);
    }
    u32 image_size = 0, image_stamp = 0;
    if (!mod || !image_info(mod, &image_size, &image_stamp) ||
        image_size != v.head.image_size || image_stamp != v.head.image_stamp)
        child_fail(h);
    const uintptr_t base = (uintptr_t)mod;
    de__hook_spec spec;
    spec.fn = (de_backend_content_hook_fn)(base + (uintptr_t)v.head.fn_rva);
    spec.user = v.head.user_rva ? (void *)(base + (uintptr_t)v.head.user_rva) : NULL;
    spec.ctx = &v.ctx;
    const u8 ready = DE__HOOK_WIRE_READY;
    u8 go = 0;
    if (!child_io(h, true, (void *)&ready, 1) || !child_io(h, false, &go, 1) ||
        go != DE__HOOK_WIRE_GO)
        _exit(4);
    static de__hook_outcome o;
    static de__hook_frame fr;
    de__hook_exec(&spec, v.head.timeout_ms, v.head.memory_bytes, de__hook_worker_heap(), NULL,
                  NULL, &o);
    de__hook_frame_put(&o, &fr);
    (void)child_io(h, true, &fr, sizeof fr);
    _exit(0);
}

bool de_backend_hook_worker_main(int *out_exit_code) {
    if (out_exit_code)
        *out_exit_code = 0;
    const wchar_t *line = GetCommandLineW();
    const wchar_t *arg = line ? wcsstr(line, HW_WORKER_ARG) : NULL;
    if (!arg) {
        (void)InterlockedExchange(&g_hw_main, 1); /* this process may start hook workers */
        (void)InterlockedExchange(&g_hw_hook, 1);
        return false;
    }
    arg += (sizeof HW_WORKER_ARG / sizeof(wchar_t)) - 1u;
    wchar_t *end = NULL;
    const unsigned long long v = wcstoull(arg, &end, 10);
    const HANDLE h = (HANDLE)(uintptr_t)v;
    if (end != arg && v != 0 && GetFileType(h) == FILE_TYPE_PIPE)
        win_child(h); /* never returns */
    if (out_exit_code)
        *out_exit_code = 2; /* a worker argument without a worker pipe */
    return true;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sandbox.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

/* The child's setup (fork, closing descriptors, the OS profile) must end within this. */
#define HW_SETUP_MS 5000
/* Time for the reply to cross after a hook that ended just inside its limit. */
#define HW_REPLY_GRACE_MS 25
#define HW_MAX_FILES 16u


/* ---------- Shared child sandbox (session_worker.c uses it too) ---------- */

static void close_all_but(int keep_fd) {
#if defined(__linux__) && defined(SYS_close_range)
    /* One call per range; ENOSYS (kernel < 5.9) falls through to the loop. */
    bool done = keep_fd > 3 ? syscall(SYS_close_range, 3u, (unsigned)keep_fd - 1u, 0u) == 0 : true;
    if (done && syscall(SYS_close_range, (unsigned)keep_fd + 1u, ~0u, 0u) == 0)
        return;
#elif defined(__APPLE__)
    /* The open descriptors only, not every number up to the limit (a hook call starts a worker,
     * so this runs often). A static buffer: the child of a fork() should not allocate. */
    static struct proc_fdinfo fds[1024];
    const int n = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof fds);
    if (n > 0 && (size_t)n < sizeof fds) {
        for (int i = 0; i < n / (int)sizeof fds[0]; ++i)
            if (fds[i].proc_fd > 2 && fds[i].proc_fd != keep_fd)
                (void)close(fds[i].proc_fd);
        return;
    }
#endif
    long top = sysconf(_SC_OPEN_MAX);
    if (top < 0 || top > 65536)
        top = 65536;
    for (int fd = 3; fd < (int)top; ++fd)
        if (fd != keep_fd)
            (void)close(fd);
}

void de__proc_sandbox_child(int keep_fd, u32 max_files) {
    /* Only the channel and stdio survive: no backend database, listening socket or log sink. */
    close_all_but(keep_fd);
    struct rlimit nocore = {0, 0};
    (void)setrlimit(RLIMIT_CORE, &nocore); /* a crash leaves no core file with secrets in it */
    struct rlimit files = {max_files, max_files};
    (void)setrlimit(RLIMIT_NOFILE, &files);
    static const int crash_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTERM, SIGXCPU};
    for (size_t i = 0; i < sizeof crash_signals / sizeof crash_signals[0]; ++i)
        (void)signal(crash_signals[i], SIG_DFL);
    (void)signal(SIGPIPE, SIG_DFL);
#if defined(__linux__)
    (void)prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
}

/* ---------- OS profiles ---------- */

#if defined(__APPLE__)

static bool apply_profile(void) {
    /* sandbox_init() is deprecated but stays the documented unprivileged way for a process to
     * sandbox itself; "pure-computation" is the named profile (kSBXProfilePureComputation, whose
     * declaration newer SDKs dropped). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    char *err = NULL;
    const int r = sandbox_init("pure-computation", SANDBOX_NAMED, &err);
    if (err)
        sandbox_free_error(err);
#pragma clang diagnostic pop
    return r == 0;
}

#elif defined(__linux__)

#if defined(__x86_64__)
#define HW_AUDIT_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define HW_AUDIT_ARCH AUDIT_ARCH_AARCH64
#endif

#if defined(HW_AUDIT_ARCH)

#define HW_DENY_ERRNO (SECCOMP_RET_ERRNO | (EACCES & SECCOMP_RET_DATA))
#define HW_LD_NR      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr))
#define HW_LD_ARG0    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]))
#define HW_DENY(nr)   BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (nr), 0, 1), BPF_STMT(BPF_RET | BPF_K, HW_DENY_ERRNO)

static bool apply_profile(void) {
    const u32 self = (u32)getpid();
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, HW_AUDIT_ARCH, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        HW_LD_NR,
#if defined(__x86_64__)
        /* x32 numbers would bypass the list below. */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, HW_DENY_ERRNO),
#endif
        /* Network. */
        HW_DENY(__NR_socket), HW_DENY(__NR_socketpair), HW_DENY(__NR_connect),
        HW_DENY(__NR_bind), HW_DENY(__NR_listen), HW_DENY(__NR_accept), HW_DENY(__NR_accept4),
        /* Files: a hook has no scratch directory, so it opens none. */
        HW_DENY(__NR_openat), HW_DENY(__NR_open_by_handle_at), HW_DENY(__NR_name_to_handle_at),
        HW_DENY(__NR_mkdirat), HW_DENY(__NR_unlinkat), HW_DENY(__NR_renameat2),
        HW_DENY(__NR_linkat), HW_DENY(__NR_symlinkat), HW_DENY(__NR_truncate),
        HW_DENY(__NR_fchmodat), HW_DENY(__NR_fchownat), HW_DENY(__NR_mknodat),
#if defined(__NR_openat2)
        HW_DENY(__NR_openat2),
#endif
#if defined(__NR_open)
        HW_DENY(__NR_open), HW_DENY(__NR_creat), HW_DENY(__NR_mkdir), HW_DENY(__NR_unlink),
        HW_DENY(__NR_rename), HW_DENY(__NR_renameat), HW_DENY(__NR_link), HW_DENY(__NR_symlink),
        HW_DENY(__NR_chmod), HW_DENY(__NR_chown), HW_DENY(__NR_mknod),
#endif
        /* Other processes. */
        HW_DENY(__NR_execve), HW_DENY(__NR_execveat), HW_DENY(__NR_ptrace),
        HW_DENY(__NR_process_vm_readv), HW_DENY(__NR_process_vm_writev), HW_DENY(__NR_kill),
        HW_DENY(__NR_tkill),
#if defined(__NR_fork)
        HW_DENY(__NR_fork), HW_DENY(__NR_vfork),
#endif
#if defined(__NR_clone3)
        /* clone3 hides its flags in memory; ENOSYS makes the C library fall back to clone. */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone3, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
#endif
        /* clone: threads only (a new process would outlive the worker's kill). */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 4),
        HW_LD_ARG0,
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, HW_DENY_ERRNO),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        /* tgkill: only this worker (raise, abort). */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_tgkill, 0, 4),
        HW_LD_ARG0,
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, self, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, HW_DENY_ERRNO),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {(unsigned short)(sizeof f / sizeof f[0]), f};
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) == 0;
}

#else
static bool apply_profile(void) {
    return false; /* an architecture without a filter here: fail closed */
}
#endif

#else
static bool apply_profile(void) {
    return false; /* no profile for this OS yet: fail closed */
}
#endif

/* ---------- Memory samples (the supervisor's side) ---------- */

/* The child's current and peak size in bytes. False when it cannot be read (the child is gone). */
static bool mem_sample(pid_t pid, u64 *cur, u64 *peak) {
#if defined(__APPLE__)
    struct rusage_info_v4 ri;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) != 0)
        return false;
    *cur = ri.ri_phys_footprint;
    *peak = ri.ri_lifetime_max_phys_footprint;
    return true;
#elif defined(__linux__)
    char path[48], buf[2048];
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const ssize_t n = read(fd, buf, sizeof buf - 1);
    (void)close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    const char *rss = strstr(buf, "VmRSS:");
    const char *hwm = strstr(buf, "VmHWM:");
    if (!rss || !hwm)
        return false;
    unsigned long long r = 0, h = 0;
    if (sscanf(rss + 6, "%llu", &r) != 1 || sscanf(hwm + 6, "%llu", &h) != 1)
        return false;
    *cur = (u64)r * 1024u;
    *peak = (u64)h * 1024u;
    return true;
#else
    (void)pid;
    *cur = *peak = 0;
    return false;
#endif
}

/* ---------- Channel ---------- */

static i64 mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool child_write(int fd, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    while (n) {
#if defined(MSG_NOSIGNAL)
        const ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
#else
        const ssize_t w = send(fd, p, n, 0);
#endif
        if (w > 0) {
            p += w;
            n -= (size_t)w;
        } else if (!(w < 0 && errno == EINTR)) {
            return false;
        }
    }
    return true;
}

static bool child_read_byte(int fd, u8 *b) {
    for (;;) {
        const ssize_t r = read(fd, b, 1);
        if (r == 1)
            return true;
        if (!(r < 0 && errno == EINTR))
            return false;
    }
}

/* The worker: never returns. */
static void child_main(const de__hook_job *job, int fd) {
    de__proc_sandbox_child(fd, HW_MAX_FILES);
    const u32 cpu_s = job->cpu_ms ? (job->cpu_ms + 999u) / 1000u : 1u;
    struct rlimit cpu = {cpu_s, (rlim_t)cpu_s + 1u}; /* SIGXCPU at soft, SIGKILL at hard */
    const bool limited = setrlimit(RLIMIT_CPU, &cpu) == 0;
    const u8 ready = limited && apply_profile() ? DE__HOOK_WIRE_READY : DE__HOOK_WIRE_FAILED;
    if (!child_write(fd, &ready, 1) || ready != DE__HOOK_WIRE_READY)
        _exit(3);
    u8 go = 0;
    if (!child_read_byte(fd, &go) || go != DE__HOOK_WIRE_GO)
        _exit(4);
    de__hook_outcome o;
    memset(&o, 0, sizeof o);
    job->body(job->user, &o);
    de__hook_frame fr;
    de__hook_frame_put(&o, &fr);
    (void)child_write(fd, &fr, sizeof fr);
    _exit(0);
}

/* ---------- Supervisor ---------- */

static void refuse(de__hook_outcome *out, de__hook_fault fault) {
    out->result = DE_BACKEND_HOOK_ERROR;
    out->fault = fault;
    out->reasons.count = 0;
    out->miss_count = 0;
}

/* Kills (when still running) and reaps the child; returns its wait status and CPU time. */
static int reap(pid_t pid, u64 *cpu_ms) {
    int st = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof ru);
    (void)kill(pid, SIGKILL); /* our own child, by PID: harmless when it already exited */
    while (wait4(pid, &st, 0, &ru) < 0 && errno == EINTR) {
    }
    *cpu_ms = (u64)ru.ru_utime.tv_sec * 1000u + (u64)ru.ru_utime.tv_usec / 1000u +
              (u64)ru.ru_stime.tv_sec * 1000u + (u64)ru.ru_stime.tv_usec / 1000u;
    return st;
}

/* The C library heap, for code in a worker child. A lane thread forks the worker while the poll
 * thread may hold the engine heap's lock (de_heap_allocator() is a mutex around TLSF); the child
 * would then wait on that lock for ever. malloc() is fork-safe on macOS and glibc (both reset
 * their locks in the child), so the child allocates from it. DENG-1030. */
static void *wh_alloc(void *user, size_t size, size_t align, u32 tag) {
    (void)user;
    (void)tag;
    void *p = NULL;
    if (align < sizeof(void *))
        align = sizeof(void *);
    return posix_memalign(&p, align, size ? size : 1) == 0 ? p : NULL;
}

static void wh_free(void *user, void *ptr, size_t size) {
    (void)user;
    (void)size;
    free(ptr);
}

static void *wh_realloc(void *user, void *ptr, size_t old_size, size_t new_size, size_t align,
                        u32 tag) {
    void *p = wh_alloc(user, new_size, align, tag);
    if (p != NULL && ptr != NULL) {
        memcpy(p, ptr, old_size < new_size ? old_size : new_size);
        free(ptr);
    }
    return p;
}

const de_allocator *de__hook_worker_heap(void) {
    static const de_allocator heap = {wh_alloc, wh_realloc, wh_free, NULL};
    return &heap;
}

bool de__hook_worker_runs_bodies(void) {
    return true; /* fork() copies the body and its user data */
}

void de__hook_worker_set_available(bool on) {
    (void)on;
}

bool de__hook_worker_available(void) {
#if defined(__APPLE__) || (defined(__linux__) && defined(HW_AUDIT_ARCH))
    return true;
#else
    return false;
#endif
}

void de__hook_worker_run(const de__hook_job *job, de__hook_outcome *out) {
    memset(out, 0, sizeof *out);
    refuse(out, DE__HOOK_FAULT_CRASH);
    if (!de__hook_worker_available()) {
        refuse(out, DE__HOOK_FAULT_SANDBOX);
        return;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return;
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    (void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    const pid_t pid = fork();
    if (pid == 0) {
        (void)close(sv[0]);
        child_main(job, sv[1]); /* never returns */
        _exit(5);
    }
    (void)close(sv[1]);
    const int fd = sv[0];
    if (pid < 0) {
        (void)close(fd);
        return;
    }
    (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

    de__hook_frame fr;
    u8 *const frame = (u8 *)&fr;
    size_t got = 0;
    bool started = false;
    de__hook_fault fault = DE__HOOK_FAULT_CRASH; /* what a dead or silent child means */
    u64 base = 0, cur = 0, peak = 0;
    const u64 allowance = job->memory_bytes + DE__HOOK_WORKER_HEADROOM;
    i64 deadline = mono_ms() + HW_SETUP_MS;
    bool done = false;
    for (;;) {
        const i64 now = mono_ms();
        /* The lane dropped the call (its request went away, or the server stops): end it now.
         * DENG-1030. */
        if (job->cancelled != NULL && job->cancelled(job->cancel_user))
            break;
        if (started && mem_sample(pid, &cur, &peak) && (peak > base ? peak - base : 0) > allowance) {
            fault = DE__HOOK_FAULT_MEMORY;
            break;
        }
        if (now >= deadline) {
            fault = started ? DE__HOOK_FAULT_TIMEOUT : DE__HOOK_FAULT_SANDBOX;
            break;
        }
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        /* Before GO, wake every 10 ms anyway so a cancel is seen. */
        const i64 setup_wait = deadline - now < 10 ? deadline - now : 10;
        const int pr = poll(&pf, 1, started ? 1 : (int)setup_wait);
        if (pr < 0 && errno != EINTR)
            break;
        if (pr <= 0)
            continue;
        if (!started) {
            u8 b = 0;
            const ssize_t r = read(fd, &b, 1);
            if (r < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (r != 1 || b != DE__HOOK_WIRE_READY) {
                fault = DE__HOOK_FAULT_SANDBOX;
                break;
            }
            /* The baseline: the worker before the hook (the server's pages it shares count). */
            if (!mem_sample(pid, &base, &peak)) {
                fault = DE__HOOK_FAULT_SANDBOX;
                break;
            }
            const u8 go = DE__HOOK_WIRE_GO;
#if defined(MSG_NOSIGNAL)
            const ssize_t w = send(fd, &go, 1, MSG_NOSIGNAL);
#else
            const ssize_t w = send(fd, &go, 1, 0);
#endif
            if (w != 1)
                break;
            started = true;
            deadline = mono_ms() + (i64)job->timeout_ms + HW_REPLY_GRACE_MS;
            continue;
        }
        const ssize_t r = read(fd, frame + got, sizeof fr - got);
        if (r < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (r <= 0)
            break; /* the child died before its reply */
        got += (size_t)r;
        if (got == sizeof fr) {
            /* The last sample before the child exits: a burst under the sampling period. */
            if (mem_sample(pid, &cur, &peak) && (peak > base ? peak - base : 0) > allowance)
                fault = DE__HOOK_FAULT_MEMORY;
            else
                done = true;
            break;
        }
    }
    (void)close(fd);
    u64 cpu_ms = 0;
    const int st = reap(pid, &cpu_ms);
    const int sig = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
    if (done && de__hook_frame_take(&fr, out))
        return;
    if (!done && fault == DE__HOOK_FAULT_CRASH && started &&
        (sig == SIGXCPU || (sig == SIGKILL && cpu_ms >= (u64)(job->cpu_ms ? job->cpu_ms : 1u))))
        fault = DE__HOOK_FAULT_CPU; /* the kernel ended it at RLIMIT_CPU */
    refuse(out, fault);
    out->signal = fault == DE__HOOK_FAULT_CRASH ? sig : 0;
}

bool de_backend_hook_worker_main(int *out_exit_code) {
    if (out_exit_code)
        *out_exit_code = 0;
    return false; /* POSIX workers are fork()ed: nothing to set up */
}

#endif
