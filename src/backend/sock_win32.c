/* sock_win32.c: non-blocking TCP sockets and poll for the backend on Windows (DENG-938, DBE-R1).
 * Winsock 2 with WSAPoll. WSAStartup is reference-counted by Windows: the server calls
 * de__bs_startup once at create and de__bs_cleanup once at destroy, so no global is needed. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "backend/backend_internal.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <string.h>

de_result de__bs_startup(void) {
    WSADATA wsa;
    const int r = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (r != 0)
        return DE_FAIL(DE_ERR_NETWORK, "backend: WSAStartup failed (%d)", r);
    return DE_OK;
}

void de__bs_cleanup(void) {
    (void)WSACleanup();
}

typedef struct bs_addr {
    struct sockaddr_storage ss;
    int len;
    int af;
} bs_addr;

static bool parse_addr(const char *addr, u16 port, bs_addr *out, bool *loopback) {
    memset(out, 0, sizeof *out);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&out->ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&out->ss;
    if (inet_pton(AF_INET, addr, &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
        out->len = (int)sizeof *v4;
        out->af = AF_INET;
        if (loopback)
            *loopback = (ntohl(v4->sin_addr.s_addr) >> 24) == 127u;
        return true;
    }
    if (inet_pton(AF_INET6, addr, &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
        out->len = (int)sizeof *v6;
        out->af = AF_INET6;
        if (loopback) {
            static const unsigned char lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
            *loopback = memcmp(&v6->sin6_addr, lo6, 16) == 0;
        }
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

static bool set_nonblock(SOCKET s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}

de_result de__bs_listen(const char *addr, u16 port, de__bsock *out, u16 *bound_port) {
    bs_addr a;
    if (!parse_addr(addr, port, &a, NULL))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backend: '%s' is not a numeric IP address", addr);
    const SOCKET s = socket(a.af, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return DE_FAIL(DE_ERR_NETWORK, "backend: socket() failed (%d)", WSAGetLastError());
    const BOOL excl = TRUE; /* Windows: refuse a second bind instead of sharing the port */
    (void)setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, (int)sizeof excl);
    if (a.af == AF_INET6) {
        const DWORD one = 1;
        (void)setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&one, (int)sizeof one);
    }
    if (bind(s, (const struct sockaddr *)&a.ss, a.len) != 0) {
        const int e = WSAGetLastError();
        closesocket(s);
        return DE_FAIL(DE_ERR_NETWORK, "backend: bind %s:%u failed (%d)", addr, (unsigned)port,
                       e);
    }
    if (listen(s, 128) != 0 || !set_nonblock(s)) {
        const int e = WSAGetLastError();
        closesocket(s);
        return DE_FAIL(DE_ERR_NETWORK, "backend: listen failed (%d)", e);
    }
    struct sockaddr_storage ss;
    int sl = (int)sizeof ss;
    u16 bp = port;
    if (getsockname(s, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET)
            bp = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        else if (ss.ss_family == AF_INET6)
            bp = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    }
    *out = (de__bsock)s;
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
        int sl = (int)sizeof ss;
        memset(&ss, 0, sizeof ss);
        const SOCKET s = accept((SOCKET)listener, (struct sockaddr *)&ss, &sl);
        if (s == INVALID_SOCKET) {
            if (WSAGetLastError() == WSAECONNRESET)
                continue;
            return DE__BSOCK_INVALID;
        }
        if (!set_nonblock(s)) {
            closesocket(s);
            return DE__BSOCK_INVALID;
        }
        const BOOL one = TRUE;
        (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof one);
        if (peer)
            peer_bytes(&ss, peer);
        return (de__bsock)s;
    }
}

static int clamp_len(size_t n) {
    return n > (size_t)0x7FFFFFFF ? 0x7FFFFFFF : (int)n;
}

i64 de__bs_recv(de__bsock s, void *buf, size_t n) {
    const int r = recv((SOCKET)s, (char *)buf, clamp_len(n), 0);
    if (r > 0)
        return (i64)r;
    if (r == 0)
        return 0;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2;
}

i64 de__bs_peek(de__bsock s) {
    char b;
    const int r = recv((SOCKET)s, &b, 1, MSG_PEEK);
    if (r >= 0)
        return (i64)r;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2;
}

i64 de__bs_send(de__bsock s, const void *buf, size_t n) {
    const int r = send((SOCKET)s, (const char *)buf, clamp_len(n), 0);
    if (r >= 0)
        return (i64)r;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2;
}

void de__bs_shutdown_write(de__bsock s) {
    (void)shutdown((SOCKET)s, SD_SEND);
}

void de__bs_close(de__bsock s) {
    if (s != DE__BSOCK_INVALID)
        (void)closesocket((SOCKET)s);
}

#define BS_POLL_STACK 64

int de__bs_poll(de__bpoll *fds, u32 count, int timeout_ms) {
    if (count == 0) {
        Sleep(timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        return 0;
    }
    WSAPOLLFD stack[BS_POLL_STACK];
    int total = 0;
    for (u32 base = 0; base < count; base += BS_POLL_STACK) {
        const u32 n = (count - base) < BS_POLL_STACK ? (count - base) : BS_POLL_STACK;
        for (u32 i = 0; i < n; ++i) {
            stack[i].fd = (SOCKET)fds[base + i].sock;
            stack[i].events = (SHORT)((fds[base + i].want_read ? POLLRDNORM : 0) |
                                      (fds[base + i].want_write ? POLLWRNORM : 0));
            stack[i].revents = 0;
        }
        const int r = WSAPoll(stack, (ULONG)n, base == 0 ? timeout_ms : 0);
        if (r == SOCKET_ERROR)
            return -1;
        for (u32 i = 0; i < n; ++i) {
            de__bpoll *f = &fds[base + i];
            const SHORT re = stack[i].revents;
            f->readable = (re & (POLLRDNORM | POLLHUP | POLLERR)) != 0;
            f->writable = (re & (POLLWRNORM | POLLERR)) != 0;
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
    const SOCKET s = socket(a.af, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return DE_FAIL(DE_ERR_NETWORK, "backend: socket() failed (%d)", WSAGetLastError());
    if (connect(s, (const struct sockaddr *)&a.ss, a.len) != 0) {
        const int e = WSAGetLastError();
        closesocket(s);
        return DE_FAIL(DE_ERR_NETWORK, "backend: connect failed (%d)", e);
    }
    if (!set_nonblock(s)) {
        closesocket(s);
        return DE_FAIL(DE_ERR_NETWORK, "backend: ioctlsocket failed");
    }
    const BOOL one = TRUE;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof one);
    *out = (de__bsock)s;
    return DE_OK;
}

/* ---------- The client's blocking exchange (DENG-954) ---------- */

static bool bc_send_all(SOCKET s, const char *p, size_t n) {
    while (n) {
        const int chunk = n > 0x40000000u ? 0x40000000 : (int)n;
        const int w = send(s, p, chunk, 0);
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
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;
    const SOCKET s = socket(a.af, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        (void)WSACleanup();
        return 1;
    }
    const DWORD tv = timeout_ms;
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, (int)sizeof tv);
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, (int)sizeof tv);
    if (connect(s, (const struct sockaddr *)&a.ss, a.len) != 0) {
        (void)closesocket(s);
        (void)WSACleanup();
        return 1;
    }
    int st = 0;
    for (u32 i = 0; i < piece_count && st == 0; ++i)
        if (pieces[i].len && !bc_send_all(s, pieces[i].ptr, pieces[i].len))
            st = 2;
    if (st == 0 && body.len && !bc_send_all(s, body.ptr, body.len))
        st = 2;
    while (st == 0) {
        if (*out_len == cap) {
            char probe;
            const int g = recv(s, &probe, 1, 0);
            st = g == 0 ? 0 : (g > 0 ? 3 : 2);
            break;
        }
        const size_t room = cap - *out_len;
        const int g = recv(s, out + *out_len, room > 0x40000000u ? 0x40000000 : (int)room, 0);
        if (g < 0)
            st = 2;
        else if (g == 0)
            break;
        else
            *out_len += (size_t)g;
    }
    (void)closesocket(s);
    (void)WSACleanup();
    return st;
}
