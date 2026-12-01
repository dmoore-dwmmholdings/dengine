/* session_worker.c: a session pool worker in a sandboxed child process (DENG-1099, DENG-1101,
 * Disegno DBE-R17.AC3).
 *
 * de__sw_start() starts a child that runs one ONLINE de_session_host and its input logs. The
 * supervisor (the pool's process) and the child talk over one byte stream, one request at a time:
 * the supervisor writes a request (create, admit, message, disconnect, close, update, quit), the
 * child runs it on its host and writes the events it caused (transport sends, disconnects,
 * reports) and then one reply. Nothing else crosses the line: the child never sees the backend,
 * its database, its sockets or another worker's sessions.
 *
 * Every wait for the child has a deadline. A child that dies (a plug-in crash) or does not answer
 * in time (a hung plug-in, then killed) makes the call return DE_ERR_IO; the caller reaps it.
 *
 * POSIX: fork() and a socket pair. fork() copies the supervisor: the plug-in, the tenant config
 * and the session template are already in the child. The child uses only
 * async-signal-safe-in-practice paths of its own host (no locks taken by other supervisor
 * threads), and leaves with _exit(). The sandbox needs no privileges: the child closes every
 * inherited file descriptor except the socket and stdio, makes no core files, caps its open files,
 * restores the default crash signal actions and, on Linux, sets no_new_privs and dies with its
 * parent.
 *
 * Windows (DENG-1101): CreateProcessW starts the pool's own executable again with
 * `--de-session-worker=<handle>`; its main() calls de_session_pool_worker_main() first, which
 * runs the child. The channel is a local named pipe with one instance and a random name
 * (overlapped on the supervisor's side for the deadlines, synchronous in the child); the child
 * inherits only its pipe end and stderr (PROC_THREAD_ATTRIBUTE_HANDLE_LIST). The supervisor sends
 * the settings fork() would have copied in one START frame: the host limits, the log settings,
 * the session template, and where the plug-in's entry point is (its module and the offset in it;
 * the child loads the same module, checks its size and time stamp, and checks the plug-in's name
 * and version). The child starts suspended and is put in its own job object before it runs:
 * KILL_ON_JOB_CLOSE (a worker never outlives the pool, even when the pool's process dies), one
 * active process (it cannot start others), death on an unhandled exception (no error dialog, no
 * Windows Error Reporting dump with session secrets), and UI restrictions. The executable must
 * call de_session_pool_worker_main(); without it de_session_pool_create() refuses PROCESS
 * isolation (de__sw_available()). The frames are the same on both platforms.
 *
 * OS sandbox profiles (seccomp, sandbox-exec, AppContainer) are not applied yet; AppContainer
 * waits for an owner decision.
 *
 * Log records (DENG-1103): the child's DE_LOG output does not go to its stderr.
 * de__log_set_forward() makes each record a LOG frame to the supervisor, which writes it to its own log (and so to the
 * pool's sinks) tagged with the worker index. A record is cut to SW_LOG_MSG_MAX bytes. The child
 * lets through at most a burst of SW_LOG_CHILD_BURST records and then one per
 * SW_LOG_CHILD_REFILL_MS; the others are dropped and counted, and the count goes to the supervisor
 * before the next reply. The supervisor limits what it takes from a worker in the same way (twice
 * the child's rate, so a well-behaved child is never cut), parses every LOG frame strictly
 * (de__sw_log_parse) and drops what is malformed. A log record adds no data: it is what the
 * logger already holds. When the channel is gone the child writes records to its stderr again. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#elif defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "backend_internal.h"

#include "core/log_internal.h"

#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include <string.h>

/* The LOG frame (DENG-1103): this head, then `cat_len` category bytes, then `msg_len` message
 * bytes, and nothing else. A frame with msg_len 0 only reports `dropped` records. */
#define SW_LOG_MSG_MAX 512u
#define SW_LOG_CAT_MAX 31u
#define SW_LOG_CHILD_BURST 32u
#define SW_LOG_CHILD_REFILL_MS 10u
#define SW_LOG_PARENT_BURST 64u
#define SW_LOG_PARENT_REFILL_MS 5u

typedef struct sw_log_wire {
    u8 level; /* de_log_level */
    u8 cat_len;
    u16 msg_len;
    u32 dropped; /* records the child dropped since its last report */
} sw_log_wire;

/* Parses one LOG frame payload. False for anything malformed: a short or long frame, a level
 * above DE_LOG_FATAL, a category over SW_LOG_CAT_MAX, a message over SW_LOG_MSG_MAX, a frame with
 * neither a message nor a drop count. Control bytes in the text become '?' (a child cannot forge
 * a log line). */
bool de__sw_log_parse(const void *data, u32 size, de__sw_log *out) {
    sw_log_wire h;
    if (!data || !out || size < sizeof h)
        return false;
    memcpy(&h, data, sizeof h);
    if ((u32)h.level > (u32)DE_LOG_FATAL || h.cat_len > SW_LOG_CAT_MAX ||
        h.msg_len > SW_LOG_MSG_MAX || size != sizeof h + h.cat_len + h.msg_len ||
        (h.msg_len == 0 && h.dropped == 0))
        return false;
    const u8 *p = (const u8 *)data + sizeof h;
    for (u32 i = 0; i < h.cat_len; ++i)
        out->category[i] = p[i] < 0x20u || p[i] == 0x7fu ? '?' : (char)p[i];
    out->category[h.cat_len] = '\0';
    p += h.cat_len;
    for (u32 i = 0; i < h.msg_len; ++i)
        out->message[i] = p[i] < 0x20u || p[i] == 0x7fu ? '?' : (char)p[i];
    out->message[h.msg_len] = '\0';
    out->message_len = h.msg_len;
    out->level = (de_log_level)h.level;
    out->dropped = h.dropped;
    return true;
}

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdlib.h> /* _exit, _set_abort_behavior */
#include <wchar.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#endif

enum {
    SW_CREATE = 1,
    SW_ADMIT,
    SW_MESSAGE,
    SW_DISCONNECT,
    SW_CLOSE,
    SW_UPDATE,
    SW_QUIT,
    SW_START, /* Windows: the child's settings, the first frame (DENG-1101) */
    SW_EV_SEND = 0x81,
    SW_EV_DISCONNECT,
    SW_EV_REPORT,
    SW_EV_REPLY,
    SW_EV_LOG
};

/* A token bucket on a monotonic millisecond clock: `burst` at the start, one more every
 * `refill_ms`. */
typedef struct sw_bucket {
    i64 last;
    u32 tokens;
    bool started;
} sw_bucket;

#define SW_PAYLOAD_MAX (16u << 20)
#define SW_TIMEOUT_DEFAULT_MS 10000u
#define SW_QUIT_WAIT_MS 2000u
#define SW_MSG_JOIN 1u

/* Every frame: this head, then `size` payload bytes. Both ends are the same build on the same
 * machine, so fields are in native byte order. */
typedef struct sw_head {
    u32 size;
    u32 type;
    i64 now; /* supervisor clock for log timestamps; 0 = the child's system clock */
} sw_head;

typedef struct sw_report_wire {
    u32 session_id;
    i32 reason;
    u32 seats;
    u32 actions;
    u32 flags; /* 1 scores, 2 seed, 4 commitment, 8 final state hash */
    u8 seed[DE_SESSION_SEED_BYTES];
    u8 commitment[DE_SESSION_HASH_BYTES];
    u8 hash[DE_SESSION_HASH_BYTES];
} sw_report_wire;

/* The channel to the other end: a stream socket (POSIX) or a named pipe (Windows). */
#if defined(_WIN32)
typedef struct sw_chan {
    HANDLE h;
    HANDLE rev, wev; /* overlapped I/O events (supervisor); NULL = synchronous (child) */
} sw_chan;
#else
typedef struct sw_chan {
    int fd;
} sw_chan;
#endif

struct de__sw {
    const de_allocator *alloc;
    sw_bucket log_bucket;
    u32 log_lost;     /* log records dropped here, not yet reported to ev.log */
    u32 log_rejected; /* malformed LOG frames */
    de__sw_events ev;
    u32 timeout_ms;
    sw_chan ch;
    bool open; /* ch is open */
#if defined(_WIN32)
    HANDLE proc;
    HANDLE job;
    DWORD code; /* exit code once dead */
    bool has_code;
#else
    pid_t pid;
    int status; /* waitpid() status once dead */
#endif
    bool dead;
    bool busy;
    u8 *buf; /* incoming payloads */
    u32 buf_cap;
    u8 *pend; /* reports and failed-send connections, handled after the reply */
    u32 pend_size;
    u32 pend_cap;
    /* Pipeline (DENG-1102): when each outstanding request was written, oldest first. */
    bool pipeline;
    i64 *ring;
    u32 ring_cap;
    u32 ring_head;
    u32 ring_count;
    i64 progress; /* mono_ms() when the last frame arrived */
};

/* ---------- shared I/O ---------- */

static bool grow_buf(const de_allocator *a, u8 **buf, u32 *cap, u32 need) {
    if (need <= *cap)
        return true;
    u32 n = *cap ? *cap : 4096u;
    while (n < need)
        n *= 2u;
    u8 *p = (u8 *)DE_REALLOC(a, *buf, *cap, n, 16, DE_MEM_NET);
    if (!p)
        return false;
    *buf = p;
    *cap = n;
    return true;
}

static bool bucket_take(sw_bucket *b, i64 now, u32 burst, u32 refill_ms) {
    if (!b->started) {
        b->started = true;
        b->tokens = burst;
        b->last = now;
    }
    const i64 add = (now - b->last) / (i64)refill_ms;
    if (add > 0) {
        const bool full = add >= (i64)burst || b->tokens + (u32)add > burst;
        b->tokens = full ? burst : b->tokens + (u32)add;
        b->last += add * (i64)refill_ms;
    }
    if (!b->tokens)
        return false;
    --b->tokens;
    return true;
}

static void sat_add(u32 *v, u32 n) {
    *v = n > 0xffffffffu - *v ? 0xffffffffu : *v + n;
}

#if defined(_WIN32)

/* ---------- Windows channel: a named pipe ---------- */

static i64 mono_ms(void) {
    return (i64)GetTickCount64();
}

static DWORD wait_left(i64 deadline) {
    if (deadline < 0)
        return INFINITE;
    const i64 d = deadline - mono_ms();
    return d <= 0 ? 0u : d > 0x7ffffffe ? 0x7ffffffeu : (DWORD)d;
}

/* One ReadFile or WriteFile. Overlapped (the supervisor) until `deadline`, then cancelled;
 * blocking (the child). False when the pipe is broken, the deadline passed or nothing moved. */
static bool chan_xfer(sw_chan *c, bool wr, void *p, DWORD n, i64 deadline, DWORD *done) {
    *done = 0;
    if (!c->rev) {
        const BOOL ok = wr ? WriteFile(c->h, p, n, done, NULL) : ReadFile(c->h, p, n, done, NULL);
        return ok && *done > 0;
    }
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = wr ? c->wev : c->rev;
    (void)ResetEvent(o.hEvent);
    const BOOL ok = wr ? WriteFile(c->h, p, n, NULL, &o) : ReadFile(c->h, p, n, NULL, &o);
    if (!ok && GetLastError() != ERROR_IO_PENDING)
        return false;
    if (WaitForSingleObject(o.hEvent, wait_left(deadline)) != WAIT_OBJECT_0) {
        (void)CancelIoEx(c->h, &o);
        (void)GetOverlappedResult(c->h, &o, done, TRUE);
        *done = 0;
        return false;
    }
    return GetOverlappedResult(c->h, &o, done, FALSE) && *done > 0;
}

static bool chan_write_all(sw_chan *c, const void *data, size_t n, i64 deadline) {
    const u8 *p = (const u8 *)data;
    while (n) {
        DWORD done = 0;
        const DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        if (!chan_xfer(c, true, (void *)p, chunk, deadline, &done))
            return false;
        p += done;
        n -= done;
    }
    return true;
}

static bool chan_read_all(sw_chan *c, void *data, size_t n, i64 deadline) {
    u8 *p = (u8 *)data;
    while (n) {
        DWORD done = 0;
        const DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        if (!chan_xfer(c, false, p, chunk, deadline, &done))
            return false;
        p += done;
        n -= done;
    }
    return true;
}

static void chan_close(sw_chan *c) {
    if (c->h && c->h != INVALID_HANDLE_VALUE)
        (void)CloseHandle(c->h);
    if (c->rev)
        (void)CloseHandle(c->rev);
    if (c->wev)
        (void)CloseHandle(c->wev);
    c->h = c->rev = c->wev = NULL;
}

#else

/* ---------- POSIX channel: a stream socket ---------- */

static void no_sigpipe(int fd) {
#if defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}

static ssize_t sw_send_raw(int fd, const void *p, size_t n) {
#if defined(MSG_NOSIGNAL)
    return send(fd, p, n, MSG_NOSIGNAL);
#else
    return send(fd, p, n, 0);
#endif
}

static i64 mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Waits until `fd` is ready for `events` or `deadline` (mono_ms) passes. deadline < 0 waits
 * forever (the child's side). */
static bool wait_fd(int fd, short events, i64 deadline) {
    for (;;) {
        int left = -1;
        if (deadline >= 0) {
            const i64 d = deadline - mono_ms();
            if (d <= 0)
                return false;
            left = d > 0x7fffffff ? 0x7fffffff : (int)d;
        }
        struct pollfd pf = {.fd = fd, .events = events};
        const int r = poll(&pf, 1, left);
        if (r > 0)
            return true; /* readable, writable, hang-up or error: the read or write says which */
        if (r < 0 && errno != EINTR)
            return false;
    }
}

static bool chan_write_all(sw_chan *c, const void *data, size_t n, i64 deadline) {
    const u8 *p = (const u8 *)data;
    while (n) {
        const ssize_t w = sw_send_raw(c->fd, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            wait_fd(c->fd, POLLOUT, deadline))
            continue;
        return false;
    }
    return true;
}

static bool chan_read_all(sw_chan *c, void *data, size_t n, i64 deadline) {
    u8 *p = (u8 *)data;
    while (n) {
        const ssize_t r = read(c->fd, p, n);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (r == 0)
            return false; /* the other end is gone */
        if (errno == EINTR)
            continue;
        if ((errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(c->fd, POLLIN, deadline))
            continue;
        return false;
    }
    return true;
}

static void chan_close(sw_chan *c) {
    if (c->fd >= 0)
        (void)close(c->fd);
    c->fd = -1;
}

#endif

static bool write_frame(sw_chan *c, u32 type, i64 now, const void *a, u32 a_size, const void *b,
                        u32 b_size, i64 deadline) {
    const sw_head h = {.size = a_size + b_size, .type = type, .now = now};
    return chan_write_all(c, &h, sizeof h, deadline) &&
           (!a_size || chan_write_all(c, a, a_size, deadline)) &&
           (!b_size || chan_write_all(c, b, b_size, deadline));
}

/* ---------- the child ---------- */

typedef struct sw_child {
    sw_chan ch;
    i64 now;
    sw_bucket log_bucket;
    u32 log_dropped; /* dropped since the last report to the supervisor */
    bool log_gone;   /* a LOG frame could not be written: records go to stderr */
    bool in_log;
} sw_child;

/* Writes one LOG frame. False when the socket is gone. */
static bool child_log_frame(sw_child *c, de_log_level lvl, const char *cat, size_t cat_len,
                            const char *msg, size_t msg_len, u32 dropped) {
    u8 buf[sizeof(sw_log_wire) + SW_LOG_CAT_MAX + SW_LOG_MSG_MAX];
    sw_log_wire h = {.level = (u8)lvl,
                     .cat_len = (u8)cat_len,
                     .msg_len = (u16)msg_len,
                     .dropped = dropped};
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, cat, cat_len);
    memcpy(buf + sizeof h + cat_len, msg, msg_len);
    return write_frame(&c->ch, SW_EV_LOG, c->now, buf, (u32)(sizeof h + cat_len + msg_len), NULL, 0,
                       -1);
}

/* The forward hook of the child's logger (de__log_set_forward). */
static void child_log(const de_log_record *rec, void *user) {
    sw_child *c = (sw_child *)user;
    if (c->in_log || c->log_gone) {
        de__log_write_console(rec); /* the socket is gone (or a nested record): stderr */
        return;
    }
    if (!bucket_take(&c->log_bucket, mono_ms(), SW_LOG_CHILD_BURST, SW_LOG_CHILD_REFILL_MS)) {
        sat_add(&c->log_dropped, 1);
        return;
    }
    c->in_log = true;
    const char *cat = de_log_category_name(rec->category);
    size_t cat_len = cat ? strlen(cat) : 0;
    if (cat_len > SW_LOG_CAT_MAX)
        cat_len = SW_LOG_CAT_MAX;
    char msg[SW_LOG_MSG_MAX];
    size_t n = rec->message.len;
    if (n > SW_LOG_MSG_MAX) {
        n = SW_LOG_MSG_MAX; /* cut, and say so */
        memcpy(msg, rec->message.ptr, n - 3u);
        memcpy(msg + n - 3u, "...", 3);
    } else if (n) {
        memcpy(msg, rec->message.ptr, n);
    }
    if (n == 0) { /* nothing to forward (an empty frame would read as a drop report) */
        c->in_log = false;
        return;
    }
    if (child_log_frame(c, rec->level, cat ? cat : "", cat_len, msg, n, c->log_dropped))
        c->log_dropped = 0;
    else {
        c->log_gone = true;
        de__log_write_console(rec);
    }
    c->in_log = false;
}

static void child_out(sw_child *c, u32 type, const void *a, u32 a_size, const void *b,
                      u32 b_size) {
    if (!write_frame(&c->ch, type, c->now, a, a_size, b, b_size, -1))
        _exit(3); /* the supervisor is gone */
}

static de_result child_send(void *user, u64 conn, const void *data, u32 size) {
    child_out((sw_child *)user, SW_EV_SEND, &conn, sizeof conn, data, size);
    return DE_OK;
}

static void child_disconnect(void *user, u64 conn) {
    child_out((sw_child *)user, SW_EV_DISCONNECT, &conn, sizeof conn, NULL, 0);
}

static de_result child_check_ticket(void *user, const u8 *ticket, u32 size,
                                    de_session_ticket_info *out) {
    (void)user;
    (void)ticket;
    (void)size;
    (void)out;
    return DE_ERR_NOT_FOUND; /* only the supervisor admits connections */
}

static void child_report(void *user, const de_session_report *rep) {
    sw_report_wire w;
    memset(&w, 0, sizeof w);
    w.session_id = rep->session_id;
    w.reason = (i32)rep->reason;
    w.seats = rep->seats > DE_SESSION_SEATS_MAX ? DE_SESSION_SEATS_MAX : rep->seats;
    w.actions = rep->actions;
    if (rep->scores)
        w.flags |= 1u;
    if (rep->seed) {
        w.flags |= 2u;
        memcpy(w.seed, rep->seed, sizeof w.seed);
    }
    if (rep->commitment) {
        w.flags |= 4u;
        memcpy(w.commitment, rep->commitment, sizeof w.commitment);
    }
    if (rep->final_state_hash) {
        w.flags |= 8u;
        memcpy(w.hash, rep->final_state_hash, sizeof w.hash);
    }
    child_out((sw_child *)user, SW_EV_REPORT, &w, sizeof w, rep->scores,
              rep->scores ? (u32)(sizeof(i32) * w.seats) : 0u);
}

static i64 child_clock(void *user) {
    return ((sw_child *)user)->now;
}

static void child_reply(sw_child *c, de_result r, u32 value) {
    if (c->log_dropped && !c->log_gone) { /* the supervisor learns of the drops before the reply */
        if (child_log_frame(c, DE_LOG_WARN, "", 0, "", 0, c->log_dropped))
            c->log_dropped = 0;
        else
            c->log_gone = true;
    }
    u8 msg[8 + 256];
    const i32 rc = (i32)r;
    memcpy(msg, &rc, 4);
    memcpy(msg + 4, &value, 4);
    u32 n = 8;
    if (r != DE_OK) {
        const de_error *e = de_error_last();
        const char *text = e ? e->message : "worker error";
        size_t len = strlen(text);
        if (len > 255)
            len = 255;
        memcpy(msg + 8, text, len);
        n += (u32)len;
        de_error_clear();
    }
    child_out(c, SW_EV_REPLY, msg, n, NULL, 0);
}

#if !defined(_WIN32)
static void sandbox_child(int keep_fd, u32 max_files) {
    /* Only the socket and stdio survive: no backend database, listening socket or log sink. */
    long top = sysconf(_SC_OPEN_MAX);
    if (top < 0 || top > 65536)
        top = 65536;
    for (int fd = 3; fd < (int)top; ++fd)
        if (fd != keep_fd)
            (void)close(fd);
    struct rlimit nocore = {0, 0};
    (void)setrlimit(RLIMIT_CORE, &nocore); /* a crash leaves no core file with session secrets */
    struct rlimit files = {max_files, max_files};
    (void)setrlimit(RLIMIT_NOFILE, &files);
    static const int crash_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTERM};
    for (size_t i = 0; i < sizeof crash_signals / sizeof crash_signals[0]; ++i)
        (void)signal(crash_signals[i], SIG_DFL);
    (void)signal(SIGPIPE, SIG_DFL);
#if defined(__linux__)
    (void)prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
}
#endif

static void child_main(const de__sw_desc *d, sw_chan ch) {
#if !defined(_WIN32)
    sandbox_child(ch.fd, d->max_files);
#endif
    sw_child c = {.ch = ch, .now = 0};
    if (d->forward_log)
        de__log_set_forward(child_log, &c);
    const de_allocator *a = d->alloc;
    de_session_log_files *logs = NULL;
    de_session_log_fn log_fn = NULL;
    void *log_user = NULL;
    de_result start = DE_OK;
    if (d->log_dir) {
        const de_session_log_files_desc ld = {
            .allocator = a, .dir = d->log_dir, .prefix = d->log_prefix};
        start = de_session_log_files_create(&ld, &logs, &log_fn, &log_user);
    }
    de_session_host *host = NULL;
    if (start == DE_OK) {
        de_session_host_desc hd = d->host;
        hd.allocator = a;
        hd.mode = DE_SESSION_MODE_ONLINE;
        hd.transport = (de_session_transport){
            .send = child_send, .disconnect = child_disconnect, .user = &c};
        hd.check_ticket = child_check_ticket;
        hd.check_ticket_user = NULL;
        hd.report = child_report;
        hd.report_user = &c;
        hd.log = log_fn;
        hd.log_user = log_user;
        hd.clock = d->forward_clock ? child_clock : NULL;
        hd.clock_user = &c;
        start = de_session_host_create(&hd, &host);
    }
    child_reply(&c, start, 0); /* the start handshake */
    if (start != DE_OK)
        _exit(2);

    u8 *buf = NULL;
    u32 cap = 0;
    for (;;) {
        sw_head h;
        if (!chan_read_all(&c.ch, &h, sizeof h, -1))
            break; /* the supervisor closed the socket */
        if (h.size > SW_PAYLOAD_MAX || !grow_buf(a, &buf, &cap, h.size + 1u) ||
            (h.size && !chan_read_all(&c.ch, buf, h.size, -1)))
            _exit(4);
        c.now = h.now;
        de_result r = DE_OK;
        u32 value = 0;
        switch (h.type) {
        case SW_CREATE: {
            u32 seats = 0;
            if (h.size < 4) {
                r = DE_FAIL(DE_ERR_PARSE, "short create");
                break;
            }
            memcpy(&seats, buf, 4);
            de_session_desc sd = d->session;
            char cv[256]; /* outlives the block below: sd points into it */
            sd.seats = seats;
            /* Optional per-session overrides (DENG-1095): u32 content_version length (0 = none),
             * u32 config length + 1 (0 = none), the version bytes, the config bytes. An old
             * 4 byte payload keeps the template. */
            if (h.size >= 12) {
                u32 cv_len = 0, cfg_len1 = 0;
                memcpy(&cv_len, buf + 4, 4);
                memcpy(&cfg_len1, buf + 8, 4);
                const u32 cfg_len = cfg_len1 ? cfg_len1 - 1u : 0u;
                if (cv_len > 255u || (u64)12u + cv_len + cfg_len > h.size) {
                    r = DE_FAIL(DE_ERR_PARSE, "bad create overrides");
                    break;
                }
                if (cv_len) {
                    memcpy(cv, buf + 12, cv_len);
                    cv[cv_len] = '\0';
                    sd.content_version = cv;
                }
                if (cfg_len1) {
                    sd.config = buf + 12 + cv_len;
                    sd.config_size = cfg_len;
                }
            }
            r = de_session_create(host, &sd, &value);
            break;
        }
        case SW_ADMIT: {
            u32 sid = 0, seat = 0;
            u64 conn = 0;
            if (h.size < 16) {
                r = DE_FAIL(DE_ERR_PARSE, "short admit");
                break;
            }
            memcpy(&sid, buf, 4);
            memcpy(&seat, buf + 4, 4);
            memcpy(&conn, buf + 8, 8);
            u8 join[2u + DE_SESSION_TICKET_BYTES];
            join[0] = (u8)SW_MSG_JOIN;
            join[1] = (u8)DE_SESSION_TICKET_BYTES;
            r = de_session_issue_ticket(host, sid, seat, join + 2);
            if (r == DE_OK)
                r = de_session_host_on_connect(host, conn);
            if (r == DE_OK)
                de_session_host_on_message(host, conn, join, sizeof join);
            break;
        }
        case SW_MESSAGE: {
            u64 conn = 0;
            if (h.size < 8) {
                r = DE_FAIL(DE_ERR_PARSE, "short message");
                break;
            }
            memcpy(&conn, buf, 8);
            de_session_host_on_message(host, conn, buf + 8, h.size - 8u);
            break;
        }
        case SW_DISCONNECT: {
            u64 conn = 0;
            if (h.size >= 8) {
                memcpy(&conn, buf, 8);
                de_session_host_on_disconnect(host, conn);
            }
            break;
        }
        case SW_CLOSE: {
            u32 sid = 0;
            if (h.size >= 4) {
                memcpy(&sid, buf, 4);
                de_session_close(host, sid);
            }
            break;
        }
        case SW_UPDATE: {
            u32 dt = 0;
            if (h.size >= 4) {
                memcpy(&dt, buf, 4);
                de_session_host_update(host, dt);
            }
            break;
        }
        case SW_QUIT:
            de_session_host_destroy(host);
            de_session_log_files_destroy(logs);
            _exit(0);
        default:
            r = DE_FAIL(DE_ERR_PARSE, "unknown request %u", h.type);
            break;
        }
        child_reply(&c, r, h.type == SW_CREATE && r == DE_OK ? value : 0u);
    }
    de_session_host_destroy(host);
    de_session_log_files_destroy(logs);
    _exit(0);
}

static void forward_log(de__sw *w, const u8 *p, u32 size);

static bool pend_push(de__sw *w, u32 type, const void *data, u32 size) {
    if (!grow_buf(w->alloc, &w->pend, &w->pend_cap, w->pend_size + 8u + size))
        return false;
    memcpy(w->pend + w->pend_size, &type, 4);
    memcpy(w->pend + w->pend_size + 4, &size, 4);
    memcpy(w->pend + w->pend_size + 8, data, size);
    w->pend_size += 8u + size;
    return true;
}

/* An event that arrived before the reply. Sends and disconnects run at once (in the order the
 * host made them); reports and failed sends wait until the reply, so a callback may call into the
 * worker again. */
static void on_event(de__sw *w, u32 type, const u8 *p, u32 size) {
    if (type == SW_EV_SEND && size >= 8) {
        u64 conn = 0;
        memcpy(&conn, p, 8);
        if (w->ev.send(w->ev.user, conn, p + 8, size - 8u) != DE_OK)
            (void)pend_push(w, SW_DISCONNECT, &conn, 8);
    } else if (type == SW_EV_DISCONNECT && size >= 8) {
        u64 conn = 0;
        memcpy(&conn, p, 8);
        w->ev.disconnect(w->ev.user, conn);
    } else if (type == SW_EV_REPORT && size >= sizeof(sw_report_wire)) {
        (void)pend_push(w, SW_EV_REPORT, p, size);
    } else if (type == SW_EV_LOG && w->ev.log) {
        /* Pipelined, log records wait for the sync with the reports: their order across workers
         * is then the sync order, not the order the frames happened to arrive in. */
        if (!w->pipeline || !pend_push(w, SW_EV_LOG, p, size))
            forward_log(w, p, size);
    }
}

/* A LOG frame: parsed, rate limited, then handed to ev.log. */
static void forward_log(de__sw *w, const u8 *p, u32 size) {
    de__sw_log l;
    if (!de__sw_log_parse(p, size, &l)) {
        ++w->log_rejected;
        sat_add(&w->log_lost, 1);
        return;
    }
    /* The child's own drop count always counts; its record only if the supervisor's rate
     * limit allows it. */
    sat_add(&w->log_lost, l.dropped);
    if (l.message_len == 0)
        return;
    if (!bucket_take(&w->log_bucket, mono_ms(), SW_LOG_PARENT_BURST, SW_LOG_PARENT_REFILL_MS)) {
        sat_add(&w->log_lost, 1);
        return;
    }
    l.dropped = w->log_lost;
    w->log_lost = 0;
    w->ev.log(w->ev.user, &l);
}

/* Reports drops that no record carried. */
static void flush_log_lost(de__sw *w) {
    if (w->log_lost && w->ev.log) {
        de__sw_log l = {.level = DE_LOG_WARN, .dropped = w->log_lost};
        w->log_lost = 0;
        w->ev.log(w->ev.user, &l);
    }
}

static void run_pending(de__sw *w) {
    /* Callbacks may add to `pend` (a nested call): take the list first. */
    while (w->pend_size) {
        u8 *list = w->pend;
        const u32 size = w->pend_size, cap = w->pend_cap;
        w->pend = NULL;
        w->pend_size = w->pend_cap = 0;
        for (u32 at = 0; at + 8u <= size;) {
            u32 type = 0, n = 0;
            memcpy(&type, list + at, 4);
            memcpy(&n, list + at + 4, 4);
            const u8 *p = list + at + 8;
            at += 8u + n;
            if (type == SW_DISCONNECT) {
                /* A send failed: the host would kick the connection. The supervisor closed it;
                 * the worker holds the seat for the grace period. */
                u64 conn = 0;
                memcpy(&conn, p, 8);
                w->ev.disconnect(w->ev.user, conn);
                (void)de__sw_disconnect(w, conn, 0);
            } else if (type == SW_EV_REPORT) {
                sw_report_wire rw;
                memcpy(&rw, p, sizeof rw);
                i32 scores[DE_SESSION_SEATS_MAX];
                const u32 seats = rw.seats > DE_SESSION_SEATS_MAX ? DE_SESSION_SEATS_MAX : rw.seats;
                const bool has_scores =
                    (rw.flags & 1u) && n >= sizeof rw + sizeof(i32) * seats;
                if (has_scores)
                    memcpy(scores, p + sizeof rw, sizeof(i32) * seats);
                const de_session_report rep = {
                    .session_id = rw.session_id,
                    .reason = (de_session_end_reason)rw.reason,
                    .seats = seats,
                    .scores = has_scores ? scores : NULL,
                    .actions = rw.actions,
                    .seed = (rw.flags & 2u) ? rw.seed : NULL,
                    .commitment = (rw.flags & 4u) ? rw.commitment : NULL,
                    .final_state_hash = (rw.flags & 8u) ? rw.hash : NULL};
                w->ev.report(w->ev.user, &rep);
            } else if (type == SW_EV_LOG) {
                forward_log(w, p, n);
            }
        }
        if (list) {
            if (!w->pend) {
                w->pend = list; /* keep the buffer */
                w->pend_cap = cap;
            } else {
                DE_FREE(w->alloc, list, cap);
            }
        }
    }
}

/* ---------- pipelined requests (DENG-1102) ---------- */

static bool ring_reserve(de__sw *w) {
    if (w->ring_count < w->ring_cap)
        return true;
    const u32 cap = w->ring_cap ? w->ring_cap * 2u : 64u;
    i64 *r = (i64 *)DE_ALLOC(w->alloc, sizeof(i64) * cap, 8, DE_MEM_NET);
    if (!r)
        return false;
    for (u32 i = 0; i < w->ring_count; ++i)
        r[i] = w->ring[(w->ring_head + i) % w->ring_cap];
    if (w->ring)
        DE_FREE(w->alloc, w->ring, sizeof(i64) * w->ring_cap);
    w->ring = r;
    w->ring_cap = cap;
    w->ring_head = 0;
    return true;
}

/* Reads one frame into w->buf. The child works on a request from when it was written or the
 * frame before arrived, whichever is later: the deadline counts from there. Once a frame's head is
 * in, the rest gets its own timeout. */
static bool sw_read_frame(de__sw *w, i64 since, sw_head *h) {
    const i64 base = since > w->progress ? since : w->progress;
    if (!chan_read_all(&w->ch, h, sizeof *h, base + (i64)w->timeout_ms) || h->size > SW_PAYLOAD_MAX ||
        !grow_buf(w->alloc, &w->buf, &w->buf_cap, h->size + 1u))
        return false;
    w->progress = mono_ms();
    if (h->size && !chan_read_all(&w->ch, w->buf, h->size, w->progress + (i64)w->timeout_ms))
        return false;
    w->progress = mono_ms();
    return true;
}

/* A frame that arrived while requests are outstanding: an event, or the oldest one's reply. A
 * failed reply is dropped, as the synchronous callers of these requests drop it. */
static bool sw_take(de__sw *w, const sw_head *h) {
    if (h->type != SW_EV_REPLY) {
        on_event(w, h->type, w->buf, h->size);
        return true;
    }
    if (h->size < 8 || !w->ring_count)
        return false;
    w->ring_head = (w->ring_head + 1u) % w->ring_cap;
    --w->ring_count;
    return true;
}

/* Takes frames until every outstanding request has its reply. The caller holds `busy`. */
static bool sw_drain(de__sw *w) {
    while (w->ring_count) {
        sw_head h;
        if (w->dead || !sw_read_frame(w, w->ring[w->ring_head], &h) || !sw_take(w, &h))
            return false;
    }
    return true;
}

#if !defined(_WIN32)

/* ---------- POSIX process: fork() ---------- */

bool de__sw_available(void) {
    return true;
}

bool de_session_pool_worker_main(int *out_exit_code) {
    if (out_exit_code)
        *out_exit_code = 0;
    return false; /* fork(): workers never start in main() */
}

static void proc_reap(de__sw *w) {
    if (w->pid <= 0)
        return;
    /* Our own child: it may already be dead (crash) or hung. */
    int st = 0;
    pid_t r;
    while ((r = waitpid(w->pid, &st, WNOHANG)) < 0 && errno == EINTR) {
    }
    if (r == 0) {
        (void)kill(w->pid, SIGKILL);
        while ((r = waitpid(w->pid, &st, 0)) < 0 && errno == EINTR) {
        }
    }
    w->status = r == w->pid ? st : 0;
    w->pid = 0;
}

static de_result sw_launch(de__sw *w, const de__sw_desc *d) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        const int e = errno;
        return DE_FAIL(DE_ERR_IO, "worker socket pair: errno %d", e);
    }
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    no_sigpipe(sv[0]);
    no_sigpipe(sv[1]);
    const pid_t pid = fork();
    if (pid == 0) {
        (void)close(sv[0]);
        child_main(d, (sw_chan){.fd = sv[1]}); /* never returns */
        _exit(5);
    }
    const int e = errno;
    (void)close(sv[1]);
    w->ch.fd = sv[0];
    w->open = true;
    if (pid < 0)
        return DE_FAIL(DE_ERR_IO, "worker fork: errno %d", e);
    w->pid = pid;
    (void)fcntl(w->ch.fd, F_SETFL, fcntl(w->ch.fd, F_GETFL) | O_NONBLOCK);
    return DE_OK;
}

/* Writes all of `data`. While the socket is full, takes the frames the child wrote meanwhile, so
 * neither end waits on the other with a full socket. */
static bool sw_write_pump(de__sw *w, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    i64 deadline = mono_ms() + (i64)w->timeout_ms;
    while (n) {
        const ssize_t r = sw_send_raw(w->ch.fd, p, n);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ||
            !wait_fd(w->ch.fd, POLLIN | POLLOUT, deadline))
            return false;
        struct pollfd pf = {.fd = w->ch.fd, .events = POLLIN};
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
            sw_head h;
            if (!sw_read_frame(w, mono_ms(), &h) || !sw_take(w, &h))
                return false;
            deadline = mono_ms() + (i64)w->timeout_ms;
        }
    }
    return true;
}

/* After QUIT: waits for the child to close its end (it exits after destroying its host). */
static void sw_wait_eof(de__sw *w, i64 deadline) {
    u8 sink[256];
    for (;;) {
        const ssize_t r = read(w->ch.fd, sink, sizeof sink);
        if (r == 0)
            break;
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            wait_fd(w->ch.fd, POLLIN, deadline))
            continue;
        if (r > 0)
            continue;
        break;
    }
}

int de__sw_signal(const de__sw *w) {
    return w && w->dead && WIFSIGNALED(w->status) ? WTERMSIG(w->status) : 0;
}

int de__sw_exit_code(const de__sw *w) {
    return w && w->dead && WIFEXITED(w->status) ? WEXITSTATUS(w->status) : -1;
}

#endif

#if defined(_WIN32)

/* ---------- Windows process: CreateProcessW of this executable (DENG-1101) ---------- */

#define SW_WORKER_ARG L"--de-session-worker="
#define SW_START_MAGIC 0x57534544u /* "DESW" */
#define SW_START_VERSION 1u
#define SW_KILLED_CODE 137u /* a killed worker's exit code, as shells report SIGKILL */
#define SW_PATH_MAX 32768u

enum {
    SW_START_FORWARD_LOG = 1u,
    SW_START_FORWARD_CLOCK = 2u,
    SW_START_SEED = 4u,
    SW_START_LOG_DIR = 8u,
    SW_START_CONFIG = 16u,
    SW_START_CONTENT_VERSION = 32u,
    SW_START_LOG_PREFIX = 64u
};

/* The START frame: this head, then the plug-in module path (module_len UTF-16 units; 0 = the
 * executable), the log directory, the log prefix, the content version, the session config, the
 * plug-in name and its version (bytes), and nothing else. */
typedef struct sw_start_wire {
    u32 magic;
    u32 version;
    u32 head_size; /* sizeof(sw_head): both ends are the same build */
    u32 flags;     /* SW_START_* */
    u32 max_seats;
    u32 max_sessions;
    u32 grace_ms;
    u32 ticket_ttl_ms;
    u32 grace_policy;
    u32 bot_level;
    u32 max_files;
    u32 pad;
    u64 entry_rva; /* the plug-in entry point's offset in its module */
    u32 image_size;
    u32 image_stamp;
    u32 module_len;
    u32 log_dir_len;
    u32 log_prefix_len;
    u32 cv_len;
    u32 config_len;
    u32 name_len;
    u32 version_len;
    u32 pad2;
    u8 seed[DE_SESSION_SEED_BYTES];
} sw_start_wire;

static volatile LONG g_sw_hook;    /* de_session_pool_worker_main() ran in this process */
static volatile LONG g_sw_counter; /* pipe names */

bool de__sw_available(void) {
    return InterlockedCompareExchange(&g_sw_hook, 0, 0) != 0;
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

static void proc_reap(de__sw *w) {
    if (w->proc) {
        /* Our own child: it may already be dead (crash) or hung. */
        if (WaitForSingleObject(w->proc, 0) == WAIT_TIMEOUT) {
            (void)TerminateProcess(w->proc, SW_KILLED_CODE);
            (void)WaitForSingleObject(w->proc, 5000);
        }
        DWORD code = 0;
        if (GetExitCodeProcess(w->proc, &code) && code != STILL_ACTIVE) {
            w->code = code;
            w->has_code = true;
        }
        (void)CloseHandle(w->proc);
        w->proc = NULL;
    }
    if (w->job) {
        (void)CloseHandle(w->job); /* KILL_ON_JOB_CLOSE: nothing of the worker is left */
        w->job = NULL;
    }
}

/* The START frame for `d`. */
static de_result start_frame(const de_allocator *a, const de__sw_desc *d, wchar_t *path,
                             u8 **out, u32 *out_size) {
    const de_session_plugin *plug = d->session.plugin;
    const de_session_plugin_entry_fn entry = de__session_plugin_entry(plug);
    const de_session_plugin_api *api = de_session_plugin_get_api(plug);
    if (!entry || !api || !api->name || !api->version)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "worker needs a plug-in");
    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(uintptr_t)entry, &mod))
        return DE_FAIL(DE_ERR_IO, "worker: no module holds the plug-in (error %lu)",
                       GetLastError());
    sw_start_wire sw;
    memset(&sw, 0, sizeof sw);
    if (!image_info(mod, &sw.image_size, &sw.image_stamp))
        return DE_FAIL(DE_ERR_IO, "worker: plug-in module headers");
    sw.entry_rva = (u64)((uintptr_t)entry - (uintptr_t)mod);
    if (mod != GetModuleHandleW(NULL)) {
        const DWORD n = GetModuleFileNameW(mod, path, SW_PATH_MAX);
        if (n == 0 || n >= SW_PATH_MAX)
            return DE_FAIL(DE_ERR_IO, "worker: plug-in module path");
        sw.module_len = n;
    }
    sw.magic = SW_START_MAGIC;
    sw.version = SW_START_VERSION;
    sw.head_size = (u32)sizeof(sw_head);
    sw.max_seats = d->host.max_seats;
    sw.max_sessions = d->host.max_sessions;
    sw.grace_ms = d->host.grace_ms;
    sw.ticket_ttl_ms = d->host.ticket_ttl_ms;
    sw.grace_policy = (u32)d->host.grace_policy;
    sw.bot_level = d->host.bot_level;
    sw.max_files = d->max_files;
    sw.flags = (d->forward_log ? SW_START_FORWARD_LOG : 0u) |
               (d->forward_clock ? SW_START_FORWARD_CLOCK : 0u);
    if (d->session.seed) {
        sw.flags |= SW_START_SEED;
        memcpy(sw.seed, d->session.seed, sizeof sw.seed);
    }
    const size_t dir_len = d->log_dir ? strlen(d->log_dir) : 0;
    const size_t prefix_len = d->log_prefix ? strlen(d->log_prefix) : 0;
    const size_t cv_len = d->session.content_version ? strlen(d->session.content_version) : 0;
    const size_t name_len = strlen(api->name), version_len = strlen(api->version);
    if (dir_len >= SW_PATH_MAX || prefix_len > 4096 || cv_len > 255 || name_len > 4096 ||
        version_len > 4096 || d->session.config_size > SW_PAYLOAD_MAX / 2u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "worker settings too large");
    sw.flags |= (d->log_dir ? SW_START_LOG_DIR : 0u) | (d->log_prefix ? SW_START_LOG_PREFIX : 0u) |
                (d->session.content_version ? SW_START_CONTENT_VERSION : 0u) |
                (d->session.config ? SW_START_CONFIG : 0u);
    sw.log_dir_len = (u32)dir_len;
    sw.log_prefix_len = (u32)prefix_len;
    sw.cv_len = (u32)cv_len;
    sw.config_len = d->session.config ? d->session.config_size : 0u;
    sw.name_len = (u32)name_len;
    sw.version_len = (u32)version_len;
    const u32 size = (u32)sizeof sw + sw.module_len * 2u + sw.log_dir_len + sw.log_prefix_len +
                     sw.cv_len + sw.config_len + sw.name_len + sw.version_len;
    u8 *buf = (u8 *)DE_ALLOC(a, size, 16, DE_MEM_NET);
    if (!buf)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker start frame");
    u8 *p = buf;
    memcpy(p, &sw, sizeof sw);
    p += sizeof sw;
    memcpy(p, path, sw.module_len * 2u);
    p += sw.module_len * 2u;
    memcpy(p, d->log_dir ? d->log_dir : "", dir_len);
    p += dir_len;
    memcpy(p, d->log_prefix ? d->log_prefix : "", prefix_len);
    p += prefix_len;
    memcpy(p, d->session.content_version ? d->session.content_version : "", cv_len);
    p += cv_len;
    if (sw.config_len)
        memcpy(p, d->session.config, sw.config_len);
    p += sw.config_len;
    memcpy(p, api->name, name_len);
    p += name_len;
    memcpy(p, api->version, version_len);
    *out = buf;
    *out_size = size;
    return DE_OK;
}

/* A job object for one worker: it dies with the pool (KILL_ON_JOB_CLOSE, the handle is not
 * inherited), starts no other process, dies on an unhandled exception without an error dialog or
 * a crash dump, and cannot touch the desktop, the clipboard or system settings. */
static HANDLE worker_job(void) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job)
        return NULL;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                          JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                                          JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    li.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
        (void)CloseHandle(job);
        return NULL;
    }
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                             JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                             JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
    (void)SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui); /* best effort */
    return job;
}

/* The supervisor's end of a new pipe (w->ch, overlapped) and the child's end (`*client`,
 * synchronous and inheritable). */
static de_result worker_pipe(de__sw *w, HANDLE *client) {
    *client = INVALID_HANDLE_VALUE;
    u64 rnd = 0;
    if (de__backend_random(&rnd, sizeof rnd) != DE_OK) {
        de_error_clear(); /* the name only has to be unused; FIRST_PIPE_INSTANCE checks that */
        rnd = (u64)GetTickCount64() ^ ((u64)(uintptr_t)w << 16);
    }
    wchar_t name[96];
    (void)swprintf(name, sizeof name / sizeof name[0], L"\\\\.\\pipe\\dengine-sw-%lu-%ld-%016llx",
                   (unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement(&g_sw_counter),
                   (unsigned long long)rnd);
    w->ch.h = CreateNamedPipeW(name,
                               PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE |
                                   FILE_FLAG_OVERLAPPED,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                   PIPE_REJECT_REMOTE_CLIENTS,
                               1, 65536, 65536, 0, NULL);
    if (w->ch.h == INVALID_HANDLE_VALUE) {
        w->ch.h = NULL;
        return DE_FAIL(DE_ERR_IO, "worker pipe (error %lu)", GetLastError());
    }
    w->open = true;
    w->ch.rev = CreateEventW(NULL, TRUE, FALSE, NULL);
    w->ch.wev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->ch.rev || !w->ch.wev)
        return DE_FAIL(DE_ERR_IO, "worker pipe events (error %lu)", GetLastError());
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    *client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, &sa, OPEN_EXISTING,
                          SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (*client == INVALID_HANDLE_VALUE)
        return DE_FAIL(DE_ERR_IO, "worker pipe client (error %lu)", GetLastError());
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = w->ch.rev;
    if (!ConnectNamedPipe(w->ch.h, &o)) {
        const DWORD e = GetLastError();
        DWORD n = 0;
        if (e == ERROR_IO_PENDING) {
            if (WaitForSingleObject(o.hEvent, 1000) != WAIT_OBJECT_0) {
                (void)CancelIoEx(w->ch.h, &o);
                (void)GetOverlappedResult(w->ch.h, &o, &n, TRUE);
                return DE_FAIL(DE_ERR_IO, "worker pipe did not connect");
            }
            if (!GetOverlappedResult(w->ch.h, &o, &n, FALSE))
                return DE_FAIL(DE_ERR_IO, "worker pipe connect (error %lu)", GetLastError());
        } else if (e != ERROR_PIPE_CONNECTED) {
            return DE_FAIL(DE_ERR_IO, "worker pipe connect (error %lu)", e);
        }
    }
    /* One instance, and the client is our own handle: nobody else is on the line. */
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(w->ch.h, &pid) || pid != GetCurrentProcessId())
        return DE_FAIL(DE_ERR_IO, "worker pipe has a foreign client");
    return DE_OK;
}

static de_result sw_launch(de__sw *w, const de__sw_desc *d) {
    if (!de__sw_available())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "worker processes on Windows need "
                                           "de_session_pool_worker_main() at the start of main()");
    const de_allocator *a = w->alloc;
    de_result r = DE_OK;
    HANDLE client = INVALID_HANDLE_VALUE, err = NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    SIZE_T attrs_size = 0;
    u8 *start = NULL;
    u32 start_size = 0;
    const size_t paths_bytes = sizeof(wchar_t) * SW_PATH_MAX * 2u;
    wchar_t *paths = (wchar_t *)DE_ALLOC(a, paths_bytes, 16, DE_MEM_NET);
    if (!paths)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker paths");
    wchar_t *exe = paths, *cmd = paths + SW_PATH_MAX;
    r = start_frame(a, d, cmd, &start, &start_size); /* cmd is free until the command line */
    if (r != DE_OK)
        goto done;
    const DWORD exe_len = GetModuleFileNameW(NULL, exe, SW_PATH_MAX);
    if (exe_len == 0 || exe_len >= SW_PATH_MAX - 64u) {
        r = DE_FAIL(DE_ERR_IO, "worker: executable path");
        goto done;
    }
    r = worker_pipe(w, &client);
    if (r != DE_OK)
        goto done;
    (void)swprintf(cmd, SW_PATH_MAX, L"\"%ls\" " SW_WORKER_ARG L"%llu", exe,
                   (unsigned long long)(uintptr_t)client);

    /* The child inherits its pipe end and stderr, and no other handle. */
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
    attrs = attrs_size ? (LPPROC_THREAD_ATTRIBUTE_LIST)DE_ALLOC(a, attrs_size, 16, DE_MEM_NET)
                       : NULL;
    if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &attrs_size)) {
        if (attrs)
            DE_FREE(a, attrs, attrs_size);
        attrs = NULL;
        r = DE_FAIL(DE_ERR_IO, "worker attribute list");
        goto done;
    }
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                   sizeof(HANDLE) * n_inherit, NULL, NULL)) {
        r = DE_FAIL(DE_ERR_IO, "worker handle list (error %lu)", GetLastError());
        goto done;
    }
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = NULL;
    si.StartupInfo.hStdOutput = err;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;

    w->job = worker_job();
    if (!w->job) {
        r = DE_FAIL(DE_ERR_IO, "worker job object (error %lu)", GetLastError());
        goto done;
    }
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE,
                        CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, NULL,
                        NULL, &si.StartupInfo, &pi)) {
        r = DE_FAIL(DE_ERR_IO, "worker CreateProcess (error %lu)", GetLastError());
        goto done;
    }
    w->proc = pi.hProcess;
    /* In the job before it runs a single instruction. */
    if (!AssignProcessToJobObject(w->job, pi.hProcess)) {
        const DWORD e = GetLastError();
        (void)TerminateProcess(pi.hProcess, SW_KILLED_CODE);
        (void)CloseHandle(pi.hThread);
        r = DE_FAIL(DE_ERR_IO, "worker job assignment (error %lu)", e);
        goto done;
    }
    (void)ResumeThread(pi.hThread);
    (void)CloseHandle(pi.hThread);
    (void)CloseHandle(client); /* the child holds its end now: a dead child breaks the pipe */
    client = INVALID_HANDLE_VALUE;
    if (!write_frame(&w->ch, SW_START, 0, start, start_size, NULL, 0,
                     mono_ms() + (i64)w->timeout_ms))
        r = DE_FAIL(DE_ERR_IO, "worker process did not start");
done:
    if (attrs) {
        DeleteProcThreadAttributeList(attrs);
        DE_FREE(a, attrs, attrs_size);
    }
    if (client != INVALID_HANDLE_VALUE)
        (void)CloseHandle(client);
    if (err)
        (void)CloseHandle(err);
    if (start)
        DE_FREE(a, start, start_size);
    DE_FREE(a, paths, paths_bytes);
    return r;
}

/* Writes all of `data`. While the pipe is full, takes the frames the child wrote meanwhile, so
 * neither end waits on the other with a full pipe. */
static bool sw_write_pump(de__sw *w, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    i64 deadline = mono_ms() + (i64)w->timeout_ms;
    while (n) {
        const DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.hEvent = w->ch.wev;
        (void)ResetEvent(o.hEvent);
        if (!WriteFile(w->ch.h, p, chunk, NULL, &o) && GetLastError() != ERROR_IO_PENDING)
            return false;
        bool ok = true;
        while (WaitForSingleObject(o.hEvent, 1) != WAIT_OBJECT_0) {
            DWORD avail = 0;
            if (mono_ms() >= deadline || !PeekNamedPipe(w->ch.h, NULL, 0, NULL, &avail, NULL)) {
                ok = false;
                break;
            }
            if (avail) {
                sw_head h;
                if (!sw_read_frame(w, mono_ms(), &h) || !sw_take(w, &h)) {
                    ok = false;
                    break;
                }
                deadline = mono_ms() + (i64)w->timeout_ms;
            }
        }
        DWORD done = 0;
        if (!ok) {
            (void)CancelIoEx(w->ch.h, &o);
            (void)GetOverlappedResult(w->ch.h, &o, &done, TRUE);
            return false;
        }
        if (!GetOverlappedResult(w->ch.h, &o, &done, FALSE) || !done)
            return false;
        p += done;
        n -= done;
    }
    return true;
}

/* After QUIT: waits for the child to close its end (it exits after destroying its host), then
 * for the process to end. */
static void sw_wait_eof(de__sw *w, i64 deadline) {
    u8 sink[256];
    DWORD n = 0;
    while (chan_xfer(&w->ch, false, sink, sizeof sink, deadline, &n)) {
    }
    if (w->proc)
        (void)WaitForSingleObject(w->proc, wait_left(deadline));
}

int de__sw_signal(const de__sw *w) {
    (void)w;
    return 0; /* Windows has no signals: a crash is an exit code (an NTSTATUS) */
}

int de__sw_exit_code(const de__sw *w) {
    return w && w->dead && w->has_code ? (int)w->code : -1;
}

/* ---------- the worker process (Windows) ---------- */

/* Copies `n` bytes at *p into `*dst` with a NUL, and moves both on. */
static const char *take_str(const u8 **p, u32 n, char **dst) {
    char *s = *dst;
    memcpy(s, *p, n);
    s[n] = '\0';
    *p += n;
    *dst += n + 1u;
    return s;
}

/* Refuses the start with `r` (the supervisor reads it as the start handshake) and exits. */
static void win_child_refuse(sw_chan ch, de_result r) {
    sw_child c;
    memset(&c, 0, sizeof c);
    c.ch = ch;
    c.log_gone = true;
    child_reply(&c, r, 0);
    _exit(2);
}

/* Reads the START frame, rebuilds the settings fork() would have copied, runs the worker. */
static void win_child(HANDLE h) {
    (void)SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#if defined(_MSC_VER)
    (void)_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT); /* no dialog, no dump */
#endif
    sw_chan ch;
    memset(&ch, 0, sizeof ch);
    ch.h = h;
    const de_allocator *a = de_heap_allocator();
    sw_head hd;
    if (!chan_read_all(&ch, &hd, sizeof hd, -1))
        _exit(2);
    if (hd.type != SW_START || hd.size < sizeof(sw_start_wire) || hd.size > SW_PAYLOAD_MAX)
        win_child_refuse(ch, DE_FAIL(DE_ERR_PARSE, "worker: bad start frame"));
    /* Never freed: the settings live as long as the process. */
    u8 *buf = (u8 *)DE_ALLOC(a, hd.size, 16, DE_MEM_NET);
    if (!buf)
        win_child_refuse(ch, DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker start frame"));
    if (!chan_read_all(&ch, buf, hd.size, -1))
        _exit(2);
    sw_start_wire sw;
    memcpy(&sw, buf, sizeof sw);
    if (sw.magic != SW_START_MAGIC || sw.version != SW_START_VERSION ||
        sw.head_size != (u32)sizeof(sw_head))
        win_child_refuse(ch, DE_FAIL(DE_ERR_VERSION_MISMATCH, "worker: start frame version"));
    const u64 need = (u64)sizeof sw + (u64)sw.module_len * 2u + sw.log_dir_len +
                     sw.log_prefix_len + sw.cv_len + sw.config_len + sw.name_len +
                     sw.version_len;
    if (need != hd.size || sw.module_len >= SW_PATH_MAX || sw.log_dir_len >= SW_PATH_MAX ||
        sw.log_prefix_len > 4096 || sw.cv_len > 255 || sw.name_len == 0 || sw.name_len > 4096 ||
        sw.version_len > 4096)
        win_child_refuse(ch, DE_FAIL(DE_ERR_PARSE, "worker: bad start frame lengths"));
    const size_t str_bytes = (size_t)sw.log_dir_len + sw.log_prefix_len + sw.cv_len +
                             sw.name_len + sw.version_len + 5u;
    char *strs = (char *)DE_ALLOC(a, str_bytes, 1, DE_MEM_NET);
    wchar_t *module = (wchar_t *)DE_ALLOC(a, sizeof(wchar_t) * (sw.module_len + 1u), 2, DE_MEM_NET);
    if (!strs || !module)
        win_child_refuse(ch, DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker settings"));
    const u8 *p = buf + sizeof sw;
    memcpy(module, p, sizeof(wchar_t) * sw.module_len);
    module[sw.module_len] = L'\0';
    p += sizeof(wchar_t) * sw.module_len;
    char *s = strs;
    const char *log_dir = take_str(&p, sw.log_dir_len, &s);
    const char *log_prefix = take_str(&p, sw.log_prefix_len, &s);
    const char *cv = take_str(&p, sw.cv_len, &s);
    const u8 *config = p;
    p += sw.config_len;
    const char *name = take_str(&p, sw.name_len, &s);
    const char *version = take_str(&p, sw.version_len, &s);

    /* The plug-in: the same module as in the supervisor (size and link time checked), the same
     * entry point in it, the same name and version. */
    HMODULE mod = sw.module_len ? LoadLibraryExW(module, NULL, LOAD_WITH_ALTERED_SEARCH_PATH)
                                : GetModuleHandleW(NULL);
    u32 image_size = 0, image_stamp = 0;
    if (!mod)
        win_child_refuse(ch, DE_FAIL(DE_ERR_NOT_FOUND, "worker: plug-in module did not load "
                                                       "(error %lu)",
                                     GetLastError()));
    if (!image_info(mod, &image_size, &image_stamp) || image_size != sw.image_size ||
        image_stamp != sw.image_stamp || sw.entry_rva == 0 || sw.entry_rva >= image_size)
        win_child_refuse(ch, DE_FAIL(DE_ERR_VERSION_MISMATCH,
                                     "worker: plug-in module differs from the supervisor's"));
    const de_session_plugin_entry_fn entry =
        (de_session_plugin_entry_fn)((uintptr_t)mod + (uintptr_t)sw.entry_rva);
    de_session_plugin *plug = NULL;
    de_result r = de_session_plugin_from_entry(entry, a, &plug);
    if (r != DE_OK)
        win_child_refuse(ch, r);
    const de_session_plugin_api *api = de_session_plugin_get_api(plug);
    if (strlen(api->name) != sw.name_len || memcmp(api->name, name, sw.name_len) != 0 ||
        strlen(api->version) != sw.version_len ||
        memcmp(api->version, version, sw.version_len) != 0)
        win_child_refuse(ch, DE_FAIL(DE_ERR_VERSION_MISMATCH,
                                     "worker: plug-in is %s %s, the supervisor's is %s %s",
                                     api->name, api->version, name, version));

    u8 seed[DE_SESSION_SEED_BYTES];
    memcpy(seed, sw.seed, sizeof seed);
    de__sw_desc d;
    memset(&d, 0, sizeof d);
    d.alloc = a;
    d.host.max_seats = sw.max_seats;
    d.host.max_sessions = sw.max_sessions;
    d.host.grace_ms = sw.grace_ms;
    d.host.ticket_ttl_ms = sw.ticket_ttl_ms;
    d.host.grace_policy = (de_session_grace_policy)sw.grace_policy;
    d.host.bot_level = sw.bot_level;
    d.session.plugin = plug;
    if (sw.flags & SW_START_CONFIG) {
        d.session.config = config;
        d.session.config_size = sw.config_len;
    }
    d.session.seed = (sw.flags & SW_START_SEED) ? seed : NULL;
    d.session.content_version = (sw.flags & SW_START_CONTENT_VERSION) ? cv : NULL;
    d.log_dir = (sw.flags & SW_START_LOG_DIR) ? log_dir : NULL;
    d.log_prefix = (sw.flags & SW_START_LOG_PREFIX) ? log_prefix : NULL;
    d.forward_log = (sw.flags & SW_START_FORWARD_LOG) != 0;
    d.forward_clock = (sw.flags & SW_START_FORWARD_CLOCK) != 0;
    d.max_files = sw.max_files;
    child_main(&d, ch); /* never returns */
    _exit(5);
}

bool de_session_pool_worker_main(int *out_exit_code) {
    if (out_exit_code)
        *out_exit_code = 0;
    const wchar_t *line = GetCommandLineW();
    const wchar_t *arg = line ? wcsstr(line, SW_WORKER_ARG) : NULL;
    if (!arg) {
        (void)InterlockedExchange(&g_sw_hook, 1); /* this process may start workers */
        return false;
    }
    arg += (sizeof SW_WORKER_ARG / sizeof(wchar_t)) - 1u;
    wchar_t *end = NULL;
    const unsigned long long v = wcstoull(arg, &end, 10);
    const HANDLE h = (HANDLE)(uintptr_t)v;
    if (end != arg && v != 0 && GetFileType(h) == FILE_TYPE_PIPE)
        win_child(h); /* never returns */
    if (out_exit_code)
        *out_exit_code = 2; /* a worker argument without a worker pipe */
    return true;
}

#endif

static void sw_kill(de__sw *w) {
    if (w->dead)
        return;
    w->dead = true;
    if (w->open) {
        chan_close(&w->ch);
        w->open = false;
    }
    w->ring_head = w->ring_count = 0; /* no reply is coming any more */
    proc_reap(w);
}

/* Writes a request without waiting for its reply (de__sw_desc.pipeline). */
static de_result sw_post(de__sw *w, u32 type, i64 now, const void *a, u32 a_size, const void *b,
                         u32 b_size) {
    if (w->dead)
        return DE_FAIL(DE_ERR_IO, "worker process is gone");
    if (w->busy)
        return DE_FAIL(DE_ERR_BUSY, "worker call from inside a worker event");
    if (!ring_reserve(w))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker pipeline");
    w->busy = true;
    const sw_head h = {.size = a_size + b_size, .type = type, .now = now};
    const bool ok = sw_write_pump(w, &h, sizeof h) && (!a_size || sw_write_pump(w, a, a_size)) &&
                    (!b_size || sw_write_pump(w, b, b_size));
    w->busy = false;
    if (!ok) {
        sw_kill(w);
        /* What the child reported before it died still counts, before the pool reaps it. */
        flush_log_lost(w);
        run_pending(w);
        return DE_FAIL(DE_ERR_IO, "worker process died or did not answer");
    }
    w->ring[(w->ring_head + w->ring_count) % w->ring_cap] = mono_ms();
    ++w->ring_count;
    return DE_OK;
}

de_result de__sw_sync(de__sw *w) {
    if (!w)
        return DE_OK;
    if (w->busy)
        return DE_FAIL(DE_ERR_BUSY, "worker sync from inside a worker event");
    de_result r = DE_OK;
    do {
        if (w->ring_count && !w->dead) {
            w->busy = true;
            const bool ok = sw_drain(w);
            w->busy = false;
            if (!ok) {
                sw_kill(w);
                r = DE_FAIL(DE_ERR_IO, "worker process died or did not answer");
            }
        }
        run_pending(w); /* may write more requests: a failed send's disconnect */
        flush_log_lost(w);
    } while (w->ring_count && !w->dead);
    return r;
}

u32 de__sw_inflight(const de__sw *w) {
    return w ? w->ring_count : 0u;
}

/* One request: write it, take events until the reply. DE_ERR_IO when the worker died or did not
 * answer in time (it is killed then). */
static de_result sw_call(de__sw *w, u32 type, i64 now, const void *a, u32 a_size, const void *b,
                         u32 b_size, u32 *out_value) {
    if (w->dead)
        return DE_FAIL(DE_ERR_IO, "worker process is gone");
    if (w->busy)
        return DE_FAIL(DE_ERR_BUSY, "worker call from inside a worker event");
    w->busy = true;
    bool ok = sw_drain(w); /* pipelined requests first: the child answers in order */
    const i64 deadline = mono_ms() + (i64)w->timeout_ms;
    de_result result = DE_OK;
    ok = ok && write_frame(&w->ch, type, now, a, a_size, b, b_size, deadline);
    while (ok) {
        sw_head h;
        if (!chan_read_all(&w->ch, &h, sizeof h, deadline) || h.size > SW_PAYLOAD_MAX ||
            !grow_buf(w->alloc, &w->buf, &w->buf_cap, h.size + 1u) ||
            (h.size && !chan_read_all(&w->ch, w->buf, h.size, deadline))) {
            ok = false;
            break;
        }
        if (h.type != SW_EV_REPLY) {
            on_event(w, h.type, w->buf, h.size);
            continue;
        }
        if (h.size < 8) {
            ok = false;
            break;
        }
        i32 rc = 0;
        u32 value = 0;
        memcpy(&rc, w->buf, 4);
        memcpy(&value, w->buf + 4, 4);
        if (out_value)
            *out_value = value;
        if (rc != DE_OK) {
            w->buf[h.size] = '\0';
            result = DE_FAIL((de_result)rc, "worker: %s", (const char *)w->buf + 8);
        }
        break;
    }
    w->busy = false;
    if (!ok) {
        sw_kill(w);
        result = DE_FAIL(DE_ERR_IO, "worker process died or did not answer");
    }
    flush_log_lost(w);
    run_pending(w);
    return result;
}

de_result de__sw_start(const de__sw_desc *d, const de__sw_events *ev, de__sw **out) {
    *out = NULL;
    const de_allocator *a = d->alloc;
    de__sw *w = DE_NEW(a, de__sw, DE_MEM_NET);
    if (!w)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "worker");
    memset(w, 0, sizeof *w);
    w->alloc = a;
    w->ev = *ev;
    w->timeout_ms = d->timeout_ms ? d->timeout_ms : SW_TIMEOUT_DEFAULT_MS;
    w->pipeline = d->pipeline;
#if !defined(_WIN32)
    w->ch.fd = -1;
#endif
    de_result r = sw_launch(w, d);
    if (r != DE_OK) {
        de__sw_free(w);
        return r;
    }
    /* The start handshake: the child's host and log sink are ready (or why not). */
    w->busy = true;
    const i64 deadline = mono_ms() + (i64)w->timeout_ms;
    sw_head h;
    if (!chan_read_all(&w->ch, &h, sizeof h, deadline) || h.type != SW_EV_REPLY || h.size < 8 ||
        h.size > 8u + 255u || !grow_buf(a, &w->buf, &w->buf_cap, h.size + 1u) ||
        !chan_read_all(&w->ch, w->buf, h.size, deadline)) {
        r = DE_FAIL(DE_ERR_IO, "worker process did not start");
    } else {
        i32 rc = 0;
        memcpy(&rc, w->buf, 4);
        w->buf[h.size] = '\0';
        if (rc != DE_OK)
            r = DE_FAIL((de_result)rc, "worker start: %s", (const char *)w->buf + 8);
    }
    w->busy = false;
    if (r != DE_OK) {
        sw_kill(w);
        de__sw_free(w);
        return r;
    }
    *out = w;
    return DE_OK;
}

de_result de__sw_create(de__sw *w, u32 seats, const void *config, u32 config_size,
                        const char *content_version, i64 now, u32 *out_id) {
    *out_id = 0;
    const u32 cv_len = content_version ? (u32)strlen(content_version) : 0u;
    if (!config && !cv_len)
        return sw_call(w, SW_CREATE, now, &seats, 4, NULL, 0, out_id);
    if (cv_len > 255u || config_size > SW_PAYLOAD_MAX / 2u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "session overrides too large");
    const u32 cfg_len1 = config ? config_size + 1u : 0u;
    const u32 body = cv_len + (config ? config_size : 0u);
    u8 head[12];
    memcpy(head, &seats, 4);
    memcpy(head + 4, &cv_len, 4);
    memcpy(head + 8, &cfg_len1, 4);
    u8 *tail = body ? (u8 *)DE_ALLOC(w->alloc, body, 1, DE_MEM_NET) : NULL;
    if (body && !tail)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session overrides");
    if (cv_len)
        memcpy(tail, content_version, cv_len);
    if (config_size && config)
        memcpy(tail + cv_len, config, config_size);
    const de_result r = sw_call(w, SW_CREATE, now, head, sizeof head, tail, body, out_id);
    if (tail)
        DE_FREE(w->alloc, tail, body);
    return r;
}

de_result de__sw_admit(de__sw *w, u32 session_id, u32 seat, u64 conn, i64 now) {
    u8 m[16];
    memcpy(m, &session_id, 4);
    memcpy(m + 4, &seat, 4);
    memcpy(m + 8, &conn, 8);
    return sw_call(w, SW_ADMIT, now, m, sizeof m, NULL, 0, NULL);
}

de_result de__sw_message(de__sw *w, u64 conn, const void *data, u32 size, i64 now) {
    if (size > SW_PAYLOAD_MAX - 8u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "message too large");
    if (w->pipeline)
        return sw_post(w, SW_MESSAGE, now, &conn, 8, data, size);
    return sw_call(w, SW_MESSAGE, now, &conn, 8, data, size, NULL);
}

de_result de__sw_disconnect(de__sw *w, u64 conn, i64 now) {
    if (w->pipeline)
        return sw_post(w, SW_DISCONNECT, now, &conn, 8, NULL, 0);
    return sw_call(w, SW_DISCONNECT, now, &conn, 8, NULL, 0, NULL);
}

de_result de__sw_close(de__sw *w, u32 session_id, i64 now) {
    return sw_call(w, SW_CLOSE, now, &session_id, 4, NULL, 0, NULL);
}

de_result de__sw_update(de__sw *w, u32 dt_ms, i64 now) {
    if (w->pipeline)
        return sw_post(w, SW_UPDATE, now, &dt_ms, 4, NULL, 0);
    return sw_call(w, SW_UPDATE, now, &dt_ms, 4, NULL, 0, NULL);
}

bool de__sw_alive(const de__sw *w) {
    return w && !w->dead;
}

u32 de__sw_log_rejected(const de__sw *w) {
    return w ? w->log_rejected : 0u;
}

void de__sw_stop(de__sw *w) {
    if (!w)
        return;
    if (!w->dead && !w->busy)
        (void)de__sw_sync(w); /* pipelined requests and their events first */
    if (!w->dead && !w->busy) {
        const i64 deadline = mono_ms() + SW_QUIT_WAIT_MS;
        if (write_frame(&w->ch, SW_QUIT, 0, NULL, 0, NULL, 0, deadline))
            sw_wait_eof(w, deadline);
    }
    sw_kill(w);
    de__sw_free(w);
}

void de__sw_free(de__sw *w) {
    if (!w)
        return;
    sw_kill(w);
    if (w->buf)
        DE_FREE(w->alloc, w->buf, w->buf_cap);
    if (w->pend)
        DE_FREE(w->alloc, w->pend, w->pend_cap);
    if (w->ring)
        DE_FREE(w->alloc, w->ring, sizeof(i64) * w->ring_cap);
    DE_FREE(w->alloc, w, sizeof *w);
}
