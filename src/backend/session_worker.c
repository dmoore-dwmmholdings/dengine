/* session_worker.c: a session pool worker in a sandboxed child process (DENG-1099, Disegno
 * DBE-R17.AC3).
 *
 * de__sw_start() forks a child that runs one ONLINE de_session_host and its input logs. The
 * supervisor (the pool's process) and the child talk over a socket pair, one request at a time:
 * the supervisor writes a request (create, admit, message, disconnect, close, update, quit), the
 * child runs it on its host and writes the events it caused (transport sends, disconnects,
 * reports) and then one reply. Nothing else crosses the line: the child never sees the backend,
 * its database, its sockets or another worker's sessions.
 *
 * Every wait for the child has a deadline. A child that dies (a plug-in crash) or does not answer
 * in time (a hung plug-in, then killed) makes the call return DE_ERR_IO; the caller reaps it.
 *
 * The sandbox needs no privileges: the child closes every inherited file descriptor except the
 * socket and stdio, makes no core files, caps its open files, restores the default crash signal
 * actions and, on Linux, sets no_new_privs and dies with its parent. OS sandbox profiles
 * (seccomp, sandbox-exec, AppContainer) are not applied yet.
 *
 * fork() copies the supervisor: the plug-in, the tenant config and the session template are
 * already in the child. The child uses only async-signal-safe-in-practice paths of its own host
 * (no locks taken by other supervisor threads), and leaves with _exit().
 *
 * Log records (DENG-1103): the child's DE_LOG output does not go to its stderr.
 * de__log_set_forward() makes each record a LOG frame to the supervisor, which writes it to its own log (and so to the
 * pool's sinks) tagged with the worker index. A record is cut to SW_LOG_MSG_MAX bytes. The child
 * lets through at most a burst of SW_LOG_CHILD_BURST records and then one per
 * SW_LOG_CHILD_REFILL_MS; the others are dropped and counted, and the count goes to the supervisor
 * before the next reply. The supervisor limits what it takes from a worker in the same way (twice
 * the child's rate, so a well-behaved child is never cut), parses every LOG frame strictly
 * (de__sw_log_parse) and drops what is malformed. A log record adds no data: it is what the
 * logger already holds. When the socket is gone the child writes records to its stderr again.
 * POSIX only; on Windows de__sw_start() returns DE_ERR_UNSUPPORTED. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#elif defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "backend_internal.h"

#include "core/log_internal.h"

#include <dengine/de_session.h>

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

#if !defined(_WIN32)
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

enum {
    SW_CREATE = 1,
    SW_ADMIT,
    SW_MESSAGE,
    SW_DISCONNECT,
    SW_CLOSE,
    SW_UPDATE,
    SW_QUIT,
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

struct de__sw {
    const de_allocator *alloc;
    sw_bucket log_bucket;
    u32 log_lost;     /* log records dropped here, not yet reported to ev.log */
    u32 log_rejected; /* malformed LOG frames */
    de__sw_events ev;
    u32 timeout_ms;
    pid_t pid;
    int fd;
    bool dead;
    bool busy;
    int status; /* waitpid() status once dead */
    u8 *buf;    /* incoming payloads */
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

static bool write_all(int fd, const void *data, size_t n, i64 deadline) {
    const u8 *p = (const u8 *)data;
    while (n) {
        const ssize_t w = sw_send_raw(fd, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(fd, POLLOUT, deadline))
            continue;
        return false;
    }
    return true;
}

static bool read_all(int fd, void *data, size_t n, i64 deadline) {
    u8 *p = (u8 *)data;
    while (n) {
        const ssize_t r = read(fd, p, n);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (r == 0)
            return false; /* the other end is gone */
        if (errno == EINTR)
            continue;
        if ((errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(fd, POLLIN, deadline))
            continue;
        return false;
    }
    return true;
}

static bool write_frame(int fd, u32 type, i64 now, const void *a, u32 a_size, const void *b,
                        u32 b_size, i64 deadline) {
    const sw_head h = {.size = a_size + b_size, .type = type, .now = now};
    return write_all(fd, &h, sizeof h, deadline) &&
           (!a_size || write_all(fd, a, a_size, deadline)) &&
           (!b_size || write_all(fd, b, b_size, deadline));
}

/* ---------- the child ---------- */

typedef struct sw_child {
    int fd;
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
    return write_frame(c->fd, SW_EV_LOG, c->now, buf, (u32)(sizeof h + cat_len + msg_len), NULL, 0,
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
    if (!write_frame(c->fd, type, c->now, a, a_size, b, b_size, -1))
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

static void child_main(const de__sw_desc *d, int fd) {
    sandbox_child(fd, d->max_files);
    sw_child c = {.fd = fd, .now = 0};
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
        if (!read_all(fd, &h, sizeof h, -1))
            break; /* the supervisor closed the socket */
        if (h.size > SW_PAYLOAD_MAX || !grow_buf(a, &buf, &cap, h.size + 1u) ||
            (h.size && !read_all(fd, buf, h.size, -1)))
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

/* ---------- the supervisor ---------- */

static void sw_kill(de__sw *w) {
    if (w->dead)
        return;
    w->dead = true;
    if (w->fd >= 0) {
        (void)close(w->fd);
        w->fd = -1;
    }
    w->ring_head = w->ring_count = 0; /* no reply is coming any more */
    if (w->pid > 0) {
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
    if (!read_all(w->fd, h, sizeof *h, base + (i64)w->timeout_ms) || h->size > SW_PAYLOAD_MAX ||
        !grow_buf(w->alloc, &w->buf, &w->buf_cap, h->size + 1u))
        return false;
    w->progress = mono_ms();
    if (h->size && !read_all(w->fd, w->buf, h->size, w->progress + (i64)w->timeout_ms))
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

/* Writes all of `data`. While the socket is full, takes the frames the child wrote meanwhile, so
 * neither end waits on the other with a full socket. */
static bool sw_write_pump(de__sw *w, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    i64 deadline = mono_ms() + (i64)w->timeout_ms;
    while (n) {
        const ssize_t r = sw_send_raw(w->fd, p, n);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ||
            !wait_fd(w->fd, POLLIN | POLLOUT, deadline))
            return false;
        struct pollfd pf = {.fd = w->fd, .events = POLLIN};
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
            sw_head h;
            if (!sw_read_frame(w, mono_ms(), &h) || !sw_take(w, &h))
                return false;
            deadline = mono_ms() + (i64)w->timeout_ms;
        }
    }
    return true;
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
    ok = ok && write_frame(w->fd, type, now, a, a_size, b, b_size, deadline);
    while (ok) {
        sw_head h;
        if (!read_all(w->fd, &h, sizeof h, deadline) || h.size > SW_PAYLOAD_MAX ||
            !grow_buf(w->alloc, &w->buf, &w->buf_cap, h.size + 1u) ||
            (h.size && !read_all(w->fd, w->buf, h.size, deadline))) {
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
    w->fd = -1;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        DE_FREE(a, w, sizeof *w);
        return DE_FAIL(DE_ERR_IO, "worker socket pair: errno %d", errno);
    }
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    no_sigpipe(sv[0]);
    no_sigpipe(sv[1]);
    const pid_t pid = fork();
    if (pid == 0) {
        (void)close(sv[0]);
        child_main(d, sv[1]); /* never returns */
        _exit(5);
    }
    (void)close(sv[1]);
    if (pid < 0) {
        (void)close(sv[0]);
        DE_FREE(a, w, sizeof *w);
        return DE_FAIL(DE_ERR_IO, "worker fork: errno %d", errno);
    }
    w->pid = pid;
    w->fd = sv[0];
    (void)fcntl(w->fd, F_SETFL, fcntl(w->fd, F_GETFL) | O_NONBLOCK);
    /* The start handshake: the child's host and log sink are ready (or why not). */
    w->busy = true;
    const i64 deadline = mono_ms() + (i64)w->timeout_ms;
    sw_head h;
    de_result r = DE_OK;
    if (!read_all(w->fd, &h, sizeof h, deadline) || h.type != SW_EV_REPLY || h.size < 8 ||
        h.size > 8u + 255u || !grow_buf(a, &w->buf, &w->buf_cap, h.size + 1u) ||
        !read_all(w->fd, w->buf, h.size, deadline)) {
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

int de__sw_signal(const de__sw *w) {
    return w && w->dead && WIFSIGNALED(w->status) ? WTERMSIG(w->status) : 0;
}

int de__sw_exit_code(const de__sw *w) {
    return w && w->dead && WIFEXITED(w->status) ? WEXITSTATUS(w->status) : -1;
}

void de__sw_stop(de__sw *w) {
    if (!w)
        return;
    if (!w->dead && !w->busy)
        (void)de__sw_sync(w); /* pipelined requests and their events first */
    if (!w->dead && !w->busy) {
        const i64 deadline = mono_ms() + SW_QUIT_WAIT_MS;
        if (write_frame(w->fd, SW_QUIT, 0, NULL, 0, NULL, 0, deadline)) {
            /* Wait for the child to close its end (it exits after destroying its host). */
            u8 sink[256];
            for (;;) {
                const ssize_t r = read(w->fd, sink, sizeof sink);
                if (r == 0)
                    break;
                if (r < 0 && errno == EINTR)
                    continue;
                if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                    wait_fd(w->fd, POLLIN, deadline))
                    continue;
                if (r > 0)
                    continue;
                break;
            }
        }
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

#else /* _WIN32 */

de_result de__sw_start(const de__sw_desc *d, const de__sw_events *ev, de__sw **out) {
    (void)d;
    (void)ev;
    *out = NULL;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "worker processes are POSIX only");
}
de_result de__sw_create(de__sw *w, u32 seats, const void *config, u32 config_size,
                        const char *content_version, i64 now, u32 *out_id) {
    (void)w;
    (void)config;
    (void)config_size;
    (void)content_version;
    (void)seats;
    (void)now;
    *out_id = 0;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_admit(de__sw *w, u32 session_id, u32 seat, u64 conn, i64 now) {
    (void)w;
    (void)session_id;
    (void)seat;
    (void)conn;
    (void)now;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_message(de__sw *w, u64 conn, const void *data, u32 size, i64 now) {
    (void)w;
    (void)conn;
    (void)data;
    (void)size;
    (void)now;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_disconnect(de__sw *w, u64 conn, i64 now) {
    (void)w;
    (void)conn;
    (void)now;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_close(de__sw *w, u32 session_id, i64 now) {
    (void)w;
    (void)session_id;
    (void)now;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_update(de__sw *w, u32 dt_ms, i64 now) {
    (void)w;
    (void)dt_ms;
    (void)now;
    return DE_ERR_UNSUPPORTED;
}
de_result de__sw_sync(de__sw *w) {
    (void)w;
    return DE_OK;
}
u32 de__sw_inflight(const de__sw *w) {
    (void)w;
    return 0;
}
bool de__sw_alive(const de__sw *w) {
    (void)w;
    return false;
}
u32 de__sw_log_rejected(const de__sw *w) {
    (void)w;
    return 0;
}
int de__sw_signal(const de__sw *w) {
    (void)w;
    return 0;
}
int de__sw_exit_code(const de__sw *w) {
    (void)w;
    return -1;
}
void de__sw_stop(de__sw *w) {
    (void)w;
}
void de__sw_free(de__sw *w) {
    (void)w;
}
#endif
