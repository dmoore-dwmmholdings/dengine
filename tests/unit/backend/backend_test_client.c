/* backend_test_client.c: see backend_test_client.h. */
#include "backend_test_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool bt_open(de_backend_server *srv, bt_conn *c) {
    memset(c, 0, sizeof *c);
    c->sock = DE__BSOCK_INVALID;
    if (de__bs_connect("127.0.0.1", de_backend_server_port(srv), &c->sock) != DE_OK) {
        de_error_clear();
        return false;
    }
    return true;
}

void bt_close(bt_conn *c) {
    de__bs_close(c->sock);
    c->sock = DE__BSOCK_INVALID;
}

static void pump(de_backend_server *srv, bt_conn *c) {
    (void)de_backend_server_poll(srv, 2);
    if (c->closed)
        return;
    for (;;) {
        if (c->len >= sizeof c->buf)
            return;
        const i64 n = de__bs_recv(c->sock, c->buf + c->len, sizeof c->buf - c->len);
        if (n > 0) {
            c->len += (size_t)n;
            continue;
        }
        if (n == 0 || n == -2)
            c->closed = true;
        return;
    }
}

bool bt_send(de_backend_server *srv, bt_conn *c, const char *data, size_t len) {
    size_t off = 0;
    for (int spins = 0; off < len && spins < 5000; ++spins) {
        const i64 n = de__bs_send(c->sock, data + off, len - off);
        if (n > 0)
            off += (size_t)n;
        else if (n == -2)
            return false;
        else
            pump(srv, c);
    }
    return off == len;
}

bool bt_send_cstr(de_backend_server *srv, bt_conn *c, const char *data) {
    return bt_send(srv, c, data, strlen(data));
}

static const char *find_head_end(const char *b, size_t n) {
    for (size_t i = 0; i + 3 < n; ++i) {
        if (memcmp(b + i, "\r\n\r\n", 4) == 0)
            return b + i + 4;
    }
    return NULL;
}

static bool head_value(const char *head, const char *name, char *out, size_t cap) {
    const size_t nl = strlen(name);
    const char *p = strstr(head, "\r\n");
    while (p && p[2] != '\0') {
        const char *line = p + 2;
        const char *eol = strstr(line, "\r\n");
        if (!eol)
            break;
        bool match = (size_t)(eol - line) > nl && line[nl] == ':';
        for (size_t i = 0; match && i < nl; ++i) {
            char a = line[i], b = name[i];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (char)(b - 'A' + 'a');
            match = a == b;
        }
        if (match) {
            const char *v = line + nl + 1;
            while (*v == ' ')
                v++;
            size_t vl = (size_t)(eol - v);
            if (vl >= cap)
                vl = cap - 1;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return true;
        }
        p = eol;
    }
    return false;
}

const char *bt_header(const bt_resp *r, const char *name, char *out, size_t cap) {
    return head_value(r->head, name, out, cap) ? out : NULL;
}

bool bt_read(de_backend_server *srv, bt_conn *c, bt_resp *r, u32 max_ms) {
    memset(r, 0, sizeof *r);
    for (u32 waited = 0; waited <= max_ms; waited += 2) {
        const char *he = find_head_end(c->buf, c->len);
        if (he) {
            const size_t hl = (size_t)(he - c->buf);
            if (hl >= sizeof r->head)
                return false;
            memcpy(r->head, c->buf, hl);
            r->head[hl] = '\0';
            char v[32];
            size_t clen = 0;
            if (head_value(r->head, "Content-Length", v, sizeof v))
                clen = (size_t)strtoul(v, NULL, 10);
            if (c->len - hl >= clen) {
                if (clen >= sizeof r->body)
                    return false;
                memcpy(r->body, he, clen);
                r->body[clen] = '\0';
                r->body_len = clen;
                r->status = atoi(r->head + 9);
                memmove(c->buf, c->buf + hl + clen, c->len - hl - clen);
                c->len -= hl + clen;
                /* An interim 100 Continue is returned like any response. */
                return true;
            }
        }
        if (c->closed)
            return false;
        pump(srv, c);
    }
    return false;
}

bool bt_wait_closed(de_backend_server *srv, bt_conn *c, u32 max_ms) {
    for (u32 waited = 0; waited <= max_ms && !c->closed; waited += 2)
        pump(srv, c);
    return c->closed;
}

bool bt_roundtrip(de_backend_server *srv, const char *req, bt_resp *r) {
    bt_conn *c = malloc(sizeof *c);
    if (!c)
        return false;
    const u32 before = de_backend_server_connection_count(srv);
    bool ok = bt_open(srv, c) && bt_send_cstr(srv, c, req) && bt_read(srv, c, r, 3000);
    bt_close(c);
    free(c);
    /* Let the server see the close. Stop as soon as it has dropped the connection: a poll that
     * finds nothing ready waits out its timeout, and on Windows a 1 ms timeout rounds up to the
     * 15.6 ms timer tick, so a fixed 10 polls cost ~150 ms per request (DENG-1371). */
    for (int i = 0; i < 10; ++i) {
        (void)de_backend_server_poll(srv, 1);
        if (de_backend_server_connection_count(srv) <= before)
            break;
    }
    return ok;
}
