/*
 * conformance_crash.c: the crash_isolation check of the plug-in conformance part (DENG-1093,
 * Disegno DBE-R17.AC3).
 *
 * A game plug-in that crashes must end only its own session, which is marked aborted with its
 * input log kept. The check runs the crashing test plug-in the way a sandboxed worker does: each
 * session in its own child process with a real session host and a file log. It checks that
 *   - the process of the crashing session dies from a signal at the planned action,
 *   - the supervisor (this process) and a second session in another process are not affected,
 *   - the crashed session's log is kept: it holds every action accepted before the crash, no END
 *     record (the session never ended: the supervisor marks it aborted), and it replays through
 *     the plug-in to the same state.
 * POSIX only (fork); elsewhere the check is skipped. Today's process pool runs its workers in
 * this process (de_session_pool.h); the check pins the contract a worker process must keep.
 */
#include "backend_internal.h"

#include <dengine/de_memory.h>
#include <dengine/de_session.h>

#include <stdio.h>
#include <string.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CX_CONNS 64u

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9, 0, 4, 5,
                                                 2, 3, 5, 3, 6, 0, 2, 8, 7, 4, 7, 1, 3, 5, 2, 6, 6};

/* Drains every message queued for `c`. */
static void cx_drain(de_session_loopback *lb, u64 c) {
    static u8 buf[8192];
    while (de_session_loopback_recv(lb, c, buf, sizeof buf) > 0) {
    }
}

/* The child: one session of `plugin` played through the host, `n` steps. Returns the exit code:
 * 0 = every step accepted, 10+ = a setup or step failure. A crashing step does not return. */
static int cx_child(const de_session_plugin *plugin, const de_backend_conformance_crash_step *steps,
                    u32 n, u32 seats, const char *dir, const char *prefix) {
    struct rlimit nocore = {0, 0};
    (void)setrlimit(RLIMIT_CORE, &nocore); /* a crash test makes no core files */
    (void)alarm(20);                       /* a hung child ends instead of stalling the suite */
    const de_allocator *alloc = de_heap_allocator();
    de_session_log_files *sink = NULL;
    de_session_log_fn log_fn = NULL;
    void *log_user = NULL;
    de_session_log_files_desc ld = {.dir = dir, .prefix = prefix};
    if (de_session_log_files_create(&ld, &sink, &log_fn, &log_user) != DE_OK)
        return 10;
    de_session_loopback *lb = NULL;
    de_session_transport t;
    if (de_session_loopback_create(alloc, &lb, &t) != DE_OK)
        return 11;
    de_session_host_desc hd = {.transport = t, .log = log_fn, .log_user = log_user};
    de_session_host *host = NULL;
    if (de_session_host_create(&hd, &host) != DE_OK)
        return 12;
    de_session_loopback_bind(lb, host);
    de_session_desc sd = {.plugin = plugin, .seats = seats, .seed = k_seed};
    u32 sid = 0;
    if (de_session_create(host, &sd, &sid) != DE_OK || sid == 0)
        return 13;
    u64 conn[CX_CONNS] = {0};
    for (u32 s = 0; s < seats && s < CX_CONNS; ++s) {
        u8 ticket[DE_SESSION_TICKET_BYTES], msg[2 + DE_SESSION_TICKET_BYTES];
        if (de_session_issue_ticket(host, sid, s, ticket) != DE_OK ||
            de_session_loopback_connect(lb, &conn[s]) != DE_OK)
            return 14;
        msg[0] = 1;
        msg[1] = (u8)sizeof ticket;
        memcpy(msg + 2, ticket, sizeof ticket);
        if (de_session_loopback_send(lb, conn[s], msg, sizeof msg) != DE_OK)
            return 15;
        cx_drain(lb, conn[s]);
    }
    for (u32 i = 0; i < n; ++i) {
        u8 msg[5 + DE_SESSION_ACTION_MAX];
        msg[0] = 2;
        memcpy(msg + 1, &i, 4); /* sequence number; little-endian hosts only matter for the echo */
        memcpy(msg + 5, steps[i].action, steps[i].size);
        if (de_session_loopback_send(lb, conn[steps[i].seat], msg, 5u + steps[i].size) != DE_OK)
            return 16;
        cx_drain(lb, conn[steps[i].seat]);
        de_session_info info;
        if (de_session_get_info(host, sid, &info) != DE_OK || info.actions != i + 1u)
            return 17;
    }
    de_session_close(host, sid); /* ends it as aborted: END with reason ABORTED */
    de_session_host_destroy(host);
    de_session_loopback_destroy(lb);
    de_session_log_files_destroy(sink);
    return 0;
}

static pid_t cx_spawn(const de_session_plugin *plugin,
                      const de_backend_conformance_crash_step *steps, u32 n, u32 seats,
                      const char *dir, const char *prefix) {
    pid_t pid = fork();
    if (pid == 0)
        _exit(cx_child(plugin, steps, n, seats, dir, prefix));
    return pid;
}

/* The one log file `<dir>/<prefix>-<id>.delog`, read whole. NULL when absent. */
static u8 *cx_read_log(const char *dir, const char *prefix, size_t *size) {
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    char path[1024] = "";
    size_t pl = strlen(prefix);
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (strncmp(e->d_name, prefix, pl) == 0 && e->d_name[pl] == '-')
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    closedir(d);
    if (!path[0])
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    u8 *buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long len = ftell(f);
        if (len > 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = (u8 *)malloc((size_t)len)) != NULL) {
            if (fread(buf, 1, (size_t)len, f) == (size_t)len)
                *size = (size_t)len;
            else {
                free(buf);
                buf = NULL;
            }
        }
    }
    fclose(f);
    return buf;
}

static void cx_cleanup(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        for (struct dirent *e; (e = readdir(d)) != NULL;) {
            char p[1024];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            (void)unlink(p);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

#define CX_FAIL(...)                                  \
    do {                                              \
        snprintf(detail, cap, __VA_ARGS__);           \
        result = DE_BACKEND_CRASH_FAIL;               \
        goto done;                                    \
    } while (0)

int de_backend_conformance_crash_isolation(const de_backend_conformance_plugins_desc *d, u32 seats,
                                           char *detail, size_t cap) {
    detail[0] = '\0';
    if (!d->crasher || d->crash_step_count < 2 || !d->crash_steps) {
        snprintf(detail, cap, "no crashing plug-in given (de_backend_conformance_plugins_desc.crasher)");
        return DE_BACKEND_CRASH_SKIP;
    }
    int result = DE_BACKEND_CRASH_PASS;
    u32 n = d->crash_step_count;
    for (u32 i = 0; i < n; ++i)
        if (d->crash_steps[i].seat >= seats || !d->crash_steps[i].action ||
            d->crash_steps[i].size == 0 || d->crash_steps[i].size > DE_SESSION_ACTION_MAX) {
            snprintf(detail, cap, "crash step %u is malformed", i);
            return DE_BACKEND_CRASH_FAIL;
        }
    const char *tmp = getenv("TMPDIR");
    char dir[512];
    snprintf(dir, sizeof dir, "%s/de-crash-XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
    if (!mkdtemp(dir)) {
        snprintf(detail, cap, "cannot make a temporary directory");
        return DE_BACKEND_CRASH_FAIL;
    }
    u8 *log = NULL, *log_ok = NULL;
    size_t log_size = 0, ok_size = 0;
    /* The crashing session and a healthy one run at the same time, each in its own process. */
    pid_t bad = cx_spawn(d->crasher, d->crash_steps, n, seats, dir, "crash");
    pid_t good = cx_spawn(d->crasher, d->crash_steps, n - 1u, seats, dir, "good");
    if (bad < 0 || good < 0)
        CX_FAIL("cannot start the worker processes");
    int st_bad = 0, st_good = 0;
    if (waitpid(bad, &st_bad, 0) != bad || waitpid(good, &st_good, 0) != good)
        CX_FAIL("cannot wait for the worker processes");
    if (WIFEXITED(st_bad))
        CX_FAIL("the crashing step did not crash the plug-in (worker exit code %d)",
                WEXITSTATUS(st_bad));
    if (!WIFSIGNALED(st_bad) || WTERMSIG(st_bad) == SIGALRM)
        CX_FAIL("the crashing worker did not end from a crash signal");
    if (!WIFEXITED(st_good) || WEXITSTATUS(st_good) != 0)
        CX_FAIL("a session in another process was affected (exit status %d)",
                WIFEXITED(st_good) ? WEXITSTATUS(st_good) : -1);
    log = cx_read_log(dir, "crash", &log_size);
    if (!log)
        CX_FAIL("the crashed session's input log is missing");
    de_session_replay_result r;
    de_result rc = de_session_replay(d->crasher, log, log_size, k_seed, &r);
    if (rc != DE_OK)
        CX_FAIL("the crashed session's log does not replay (result %d)", (int)rc);
    if (r.actions != n - 1u)
        CX_FAIL("the crashed session's log holds %u actions, expected the %u accepted before the "
                "crash", r.actions, n - 1u);
    if (r.ended)
        CX_FAIL("the crashed session's log has an END record: the session was not aborted by "
                "its supervisor");
    log_ok = cx_read_log(dir, "good", &ok_size);
    if (!log_ok || de_session_replay(d->crasher, log_ok, ok_size, k_seed, &r) != DE_OK ||
        r.actions != n - 1u || !r.ended)
        CX_FAIL("the session in the other process did not end cleanly with its log");
done:
    free(log);
    free(log_ok);
    cx_cleanup(dir);
    return result;
}
#else
int de_backend_conformance_crash_isolation(const de_backend_conformance_plugins_desc *d, u32 seats,
                                           char *detail, size_t cap) {
    (void)d;
    (void)seats;
    snprintf(detail, cap, "worker processes are not available on this platform");
    return DE_BACKEND_CRASH_SKIP;
}
#endif
