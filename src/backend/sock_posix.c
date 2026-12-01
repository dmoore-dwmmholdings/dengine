/* sock_posix.c: non-blocking TCP sockets and poll for the backend on macOS and Linux (DENG-938,
 * DBE-R1). Numeric addresses only (the server binds an address, it never resolves names). Every
 * call retries on EINTR. SIGPIPE is suppressed per send (MSG_NOSIGNAL) or per socket
 * (SO_NOSIGPIPE), so a closed client never kills the process. */
#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "backend/backend_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

de_result de__bs_startup(void) {
    return DE_OK;
}

void de__bs_cleanup(void) {}

typedef struct bs_addr {
    struct sockaddr_storage ss;
    socklen_t len;
    int af;
} bs_addr;

static bool parse_addr(const char *addr, u16 port, bs_addr *out, bool *loopback) {
    memset(out, 0, sizeof *out);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&out->ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&out->ss;
    if (inet_pton(AF_INET, addr, &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
        out->len = (socklen_t)sizeof *v4;
        out->af = AF_INET;
        if (loopback)
            *loopback = (ntohl(v4->sin_addr.s_addr) >> 24) == 127u;
        return true;
    }
    if (inet_pton(AF_INET6, addr, &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
        out->len = (socklen_t)sizeof *v6;
        out->af = AF_INET6;
        if (loopback)
            *loopback = IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) != 0;
        return true;
    }
    return false;
}

de_result de__bs_check_address(const char *addr, bool *loopback) {
    bs_addr a;
    if (!addr || !parse_addr(addr, 0, &a, loopback))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backend: '%s' is not a numeric IP address",
                       addr ? addr : "(null)");
    return DE_OK;
}

static bool set_nonblock(int fd) {
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    const int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

static void set_nosigpipe(int fd) {
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof one);
#else
    (void)fd;
#endif
}

de_result de__bs_listen(const char *addr, u16 port, de__bsock *out, u16 *bound_port) {
    bs_addr a;
    if (!parse_addr(addr, port, &a, NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backend: '%s' is not a numeric IP address", addr);
    const int fd = socket(a.af, SOCK_STREAM, 0);
    if (fd < 0)
        return DE_FAIL(DE_ERR_NETWORK, "backend: socket() failed (errno %d)", errno);
    const int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof one);
    if (a.af == AF_INET6)
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, (socklen_t)sizeof one);
    if (bind(fd, (const struct sockaddr *)&a.ss, a.len) != 0) {
        const int e = errno;
        close(fd);
        return DE_FAIL(DE_ERR_NETWORK, "backend: bind %s:%u failed (errno %d)", addr,
                       (unsigned)port, e);
    }
    if (listen(fd, 128) != 0 || !set_nonblock(fd)) {
        const int e = errno;
        close(fd);
        return DE_FAIL(DE_ERR_NETWORK, "backend: listen failed (errno %d)", e);
    }
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    u16 bp = port;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET)
            bp = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        else if (ss.ss_family == AF_INET6)
            bp = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    }
    *out = (de__bsock)fd;
    *bound_port = bp;
    return DE_OK;
}

static void peer_bytes(const struct sockaddr_storage *ss, u8 peer[16]) {
    memset(peer, 0, 16);
    if (ss->ss_family == AF_INET) {
        peer[10] = 0xff;
        peer[11] = 0xff;
        memcpy(peer + 12, &((const struct sockaddr_in *)ss)->sin_addr, 4);
    } else if (ss->ss_family == AF_INET6) {
        memcpy(peer, &((const struct sockaddr_in6 *)ss)->sin6_addr, 16);
    }
}

bool de__bs_parse_ip(de_str text, u8 out[16]) {
    char buf[64];
    if (!text.ptr || text.len == 0 || text.len >= sizeof buf || memchr(text.ptr, 0, text.len))
        return false;
    memcpy(buf, text.ptr, text.len);
    buf[text.len] = '\0';
    unsigned char a4[4];
    if (inet_pton(AF_INET, buf, a4) == 1) {
        memset(out, 0, 16);
        out[10] = 0xff;
        out[11] = 0xff;
        memcpy(out + 12, a4, 4);
        return true;
    }
    unsigned char a6[16];
    if (inet_pton(AF_INET6, buf, a6) == 1) {
        memcpy(out, a6, 16);
        return true;
    }
    return false;
}

de__bsock de__bs_accept(de__bsock listener, u8 peer[16]) {
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = (socklen_t)sizeof ss;
        memset(&ss, 0, sizeof ss);
        const int fd = accept((int)listener, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ECONNABORTED)
                continue; /* the client left before accept: look for the next one */
            return DE__BSOCK_INVALID;
        }
        if (!set_nonblock(fd)) {
            close(fd);
            return DE__BSOCK_INVALID;
        }
        set_nosigpipe(fd);
        const int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, (socklen_t)sizeof one);
        if (peer)
            peer_bytes(&ss, peer);
        return (de__bsock)fd;
    }
}

i64 de__bs_recv(de__bsock s, void *buf, size_t n) {
    for (;;) {
        const ssize_t r = recv((int)s, buf, n, 0);
        if (r > 0)
            return (i64)r;
        if (r == 0)
            return 0;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return -1;
        return -2;
    }
}

i64 de__bs_peek(de__bsock s) {
    char b;
    for (;;) {
        const ssize_t r = recv((int)s, &b, 1, MSG_PEEK);
        if (r >= 0)
            return (i64)r;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return -1;
        return -2;
    }
}

i64 de__bs_send(de__bsock s, const void *buf, size_t n) {
#if defined(MSG_NOSIGNAL)
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    for (;;) {
        const ssize_t r = send((int)s, buf, n, flags);
        if (r >= 0)
            return (i64)r;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return -1;
        return -2;
    }
}

void de__bs_shutdown_write(de__bsock s) {
    (void)shutdown((int)s, SHUT_WR);
}

void de__bs_close(de__bsock s) {
    if (s != DE__BSOCK_INVALID)
        (void)close((int)s);
}

#define BS_POLL_STACK 64

int de__bs_poll(de__bpoll *fds, u32 count, int timeout_ms) {
    struct pollfd stack[BS_POLL_STACK];
    if (count == 0) {
        int r;
        do {
            r = poll(stack, 0, timeout_ms);
        } while (r < 0 && errno == EINTR);
        return 0;
    }
    int total = 0;
    /* Poll in groups of BS_POLL_STACK so no heap is needed; only the first group waits. */
    for (u32 base = 0; base < count; base += BS_POLL_STACK) {
        const u32 n = (count - base) < BS_POLL_STACK ? (count - base) : BS_POLL_STACK;
        for (u32 i = 0; i < n; ++i) {
            stack[i].fd = (int)fds[base + i].sock;
            stack[i].events = (short)((fds[base + i].want_read ? POLLIN : 0) |
                                      (fds[base + i].want_write ? POLLOUT : 0));
            stack[i].revents = 0;
        }
        int r;
        do {
            r = poll(stack, (nfds_t)n, base == 0 ? timeout_ms : 0);
        } while (r < 0 && errno == EINTR);
        if (r < 0)
            return -1;
        for (u32 i = 0; i < n; ++i) {
            de__bpoll *f = &fds[base + i];
            const short re = stack[i].revents;
            f->readable = (re & (POLLIN | POLLHUP | POLLERR)) != 0;
            f->writable = (re & (POLLOUT | POLLERR)) != 0;
            f->hangup = (re & (POLLHUP | POLLERR | POLLNVAL)) != 0;
            f->error = (re & (POLLERR | POLLNVAL)) != 0;
            if (re)
                total++;
        }
    }
    return total;
}

de_result de__bs_connect(const char *addr, u16 port, de__bsock *out) {
    bs_addr a;
    if (!parse_addr(addr, port, &a, NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backend: '%s' is not a numeric IP address", addr);
    const int fd = socket(a.af, SOCK_STREAM, 0);
    if (fd < 0)
        return DE_FAIL(DE_ERR_NETWORK, "backend: socket() failed (errno %d)", errno);
    int r;
    do {
        r = connect(fd, (const struct sockaddr *)&a.ss, a.len);
    } while (r != 0 && errno == EINTR);
    if (r != 0) {
        const int e = errno;
        close(fd);
        return DE_FAIL(DE_ERR_NETWORK, "backend: connect failed (errno %d)", e);
    }
    if (!set_nonblock(fd)) {
        close(fd);
        return DE_FAIL(DE_ERR_NETWORK, "backend: fcntl failed");
    }
    set_nosigpipe(fd);
    const int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, (socklen_t)sizeof one);
    *out = (de__bsock)fd;
    return DE_OK;
}

/* ---------- The client's blocking exchange (DENG-954) ---------- */

static bool bc_send_all(int fd, const char *p, size_t n) {
    while (n) {
#if defined(MSG_NOSIGNAL)
        const ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
#else
        const ssize_t w = send(fd, p, n, 0);
#endif
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

int de__bc_exchange(const char *host, u16 port, const de_str *pieces, u32 piece_count,
                    de_str body, u32 timeout_ms, char *out, size_t cap, size_t *out_len) {
    bs_addr a;
    *out_len = 0;
    if (!parse_addr(host, port, &a, NULL))
        return 1;
    const int fd = socket(a.af, SOCK_STREAM, 0);
    if (fd < 0)
        return 1;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    set_nosigpipe(fd);
    struct timeval tv;
    tv.tv_sec = (time_t)(timeout_ms / 1000u);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, (socklen_t)sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, (socklen_t)sizeof tv);
    int r;
    do {
        r = connect(fd, (const struct sockaddr *)&a.ss, a.len);
    } while (r != 0 && errno == EINTR);
    if (r != 0) {
        close(fd);
        return 1;
    }
    int st = 0;
    for (u32 i = 0; i < piece_count && st == 0; ++i)
        if (pieces[i].len && !bc_send_all(fd, pieces[i].ptr, pieces[i].len))
            st = 2;
    if (st == 0 && body.len && !bc_send_all(fd, body.ptr, body.len))
        st = 2;
    while (st == 0) {
        if (*out_len == cap) {
            char probe;
            ssize_t g;
            do {
                g = recv(fd, &probe, 1, 0);
            } while (g < 0 && errno == EINTR);
            st = g == 0 ? 0 : (g > 0 ? 3 : 2);
            break;
        }
        const ssize_t g = recv(fd, out + *out_len, cap - *out_len, 0);
        if (g < 0 && errno == EINTR)
            continue;
        if (g < 0)
            st = 2;
        else if (g == 0)
            break;
        else
            *out_len += (size_t)g;
    }
    close(fd);
    return st;
}
