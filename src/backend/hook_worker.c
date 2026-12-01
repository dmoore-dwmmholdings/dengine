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
 * Windows: not yet (a DENG-922 follow-up). A hook is a function pointer with a `user` pointer
 * into the server's memory, which a new process (CreateProcessW, DENG-1101) cannot reach without
 * the game re-creating its hook state in the worker. de__hook_worker_available() is false, and
 * de_backend_content_create() refuses DE_BACKEND_HOOK_ISOLATION_PROCESS there.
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

bool de__hook_worker_available(void) {
    return false;
}

void de__hook_worker_run(const de__hook_job *job, de__hook_outcome *out) {
    memset(out, 0, sizeof *out);
    job->body(job->user, out);
}

const de_allocator *de__hook_worker_heap(void) {
    return NULL;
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

#define HW_READY  0x52u /* 'R' */
#define HW_FAILED 0x46u /* 'F' */
#define HW_GO     0x47u /* 'G' */
#define HW_MAGIC  0x4B4F4F48u /* "HOOK" */
/* The child's setup (fork, closing descriptors, the OS profile) must end within this. */
#define HW_SETUP_MS 5000
/* Time for the reply to cross after a hook that ended just inside its limit. */
#define HW_REPLY_GRACE_MS 25
#define HW_MAX_FILES 16u

typedef struct hw_frame {
    u32 magic;
    u32 result;
    u32 fault;
    u32 count;
    char text[DE__HOOK_REASONS_MAX][DE__HOOK_REASON_LEN + 1];
    u32 miss_count; /* refs the hook looked up that its snapshot did not answer (DENG-1249) */
    de__hook_lookup_key misses[DE_BACKEND_CONTENT_LOOKUP_MAX];
} hw_frame;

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
    const u8 ready = limited && apply_profile() ? HW_READY : HW_FAILED;
    if (!child_write(fd, &ready, 1) || ready != HW_READY)
        _exit(3);
    u8 go = 0;
    if (!child_read_byte(fd, &go) || go != HW_GO)
        _exit(4);
    de__hook_outcome o;
    memset(&o, 0, sizeof o);
    job->body(job->user, &o);
    hw_frame fr;
    memset(&fr, 0, sizeof fr);
    fr.magic = HW_MAGIC;
    fr.result = (u32)o.result;
    fr.fault = (u32)o.fault;
    fr.count = o.reasons.count <= DE__HOOK_REASONS_MAX ? o.reasons.count : DE__HOOK_REASONS_MAX;
    memcpy(fr.text, o.reasons.text, sizeof fr.text);
    fr.miss_count = o.miss_count <= DE_BACKEND_CONTENT_LOOKUP_MAX ? o.miss_count
                                                                  : DE_BACKEND_CONTENT_LOOKUP_MAX;
    memcpy(fr.misses, o.misses, sizeof fr.misses);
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

/* Checks a frame from the (untrusted) child: known values, NUL-terminated, valid reasons. */
static bool take_frame(const hw_frame *fr, de__hook_outcome *out) {
    if (fr->magic != HW_MAGIC || fr->result > (u32)DE_BACKEND_HOOK_ERROR ||
        fr->fault > (u32)DE__HOOK_FAULT_MEMORY || fr->count > DE__HOOK_REASONS_MAX)
        return false;
    for (u32 i = 0; i < fr->count; ++i)
        if (memchr(fr->text[i], '\0', sizeof fr->text[i]) == NULL)
            return false;
    /* The misses are the worker's word only: well-formed keys, which the server then answers in
     * the call's own tenant (DENG-1249). A malformed one means a broken worker. */
    if (fr->miss_count > DE_BACKEND_CONTENT_LOOKUP_MAX)
        return false;
    for (u32 i = 0; i < fr->miss_count; ++i)
        if (memchr(fr->misses[i].type, '\0', sizeof fr->misses[i].type) == NULL ||
            fr->misses[i].item_id <= 0 || fr->misses[i].version < 0)
            return false;
    out->result = (de_backend_hook_result)fr->result;
    out->fault = (de__hook_fault)fr->fault;
    out->reasons.count = 0;
    /* Through de_backend_hook_reason() again: the text is cleaned on this side too. */
    for (u32 i = 0; i < fr->count; ++i)
        de_backend_hook_reason(&out->reasons, fr->text[i]);
    out->miss_count = fr->miss_count;
    memcpy(out->misses, fr->misses, sizeof out->misses);
    return true;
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

    hw_frame fr;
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
            if (r != 1 || b != HW_READY) {
                fault = DE__HOOK_FAULT_SANDBOX;
                break;
            }
            /* The baseline: the worker before the hook (the server's pages it shares count). */
            if (!mem_sample(pid, &base, &peak)) {
                fault = DE__HOOK_FAULT_SANDBOX;
                break;
            }
            const u8 go = HW_GO;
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
    if (done && take_frame(&fr, out))
        return;
    if (!done && fault == DE__HOOK_FAULT_CRASH && started &&
        (sig == SIGXCPU || (sig == SIGKILL && cpu_ms >= (u64)(job->cpu_ms ? job->cpu_ms : 1u))))
        fault = DE__HOOK_FAULT_CPU; /* the kernel ended it at RLIMIT_CPU */
    refuse(out, fault);
    out->signal = fault == DE__HOOK_FAULT_CRASH ? sig : 0;
}

#endif
