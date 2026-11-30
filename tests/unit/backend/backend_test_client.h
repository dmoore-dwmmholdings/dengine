/* A tiny HTTP client for the backend tests: it drives de_backend_server_poll between its own
 * socket reads, so one thread runs both ends. */
#ifndef BACKEND_TEST_CLIENT_H
#define BACKEND_TEST_CLIENT_H

#include <dengine/de_backend.h>

#include "backend/backend_internal.h"

typedef struct bt_conn {
    de__bsock sock;
    char buf[65536];
    size_t len;    /* bytes received and not yet consumed */
    bool closed;   /* the server closed the connection */
} bt_conn;

typedef struct bt_resp {
    int status;          /* 0 when no full response arrived */
    char head[4096];     /* the response head, NUL-terminated */
    char body[32768];    /* the body, NUL-terminated */
    size_t body_len;
} bt_resp;

bool bt_open(de_backend_server *srv, bt_conn *c);
void bt_close(bt_conn *c);
/* Sends all of `data` (polling the server while the socket is full). */
bool bt_send(de_backend_server *srv, bt_conn *c, const char *data, size_t len);
bool bt_send_cstr(de_backend_server *srv, bt_conn *c, const char *data);
/* Reads one response. Polls the server up to `max_ms` (about). */
bool bt_read(de_backend_server *srv, bt_conn *c, bt_resp *r, u32 max_ms);
/* Waits until the server closes the connection. */
bool bt_wait_closed(de_backend_server *srv, bt_conn *c, u32 max_ms);
/* A header value of the response, or NULL; copied into `out`. */
const char *bt_header(const bt_resp *r, const char *name, char *out, size_t cap);
/* Opens, sends `req`, reads one response, closes. */
bool bt_roundtrip(de_backend_server *srv, const char *req, bt_resp *r);

#endif
