/* session_loopback.c: the in-process transport of the session host (DENG-942, Disegno DBE-R16).
 *
 * Client messages go straight into the bound endpoint (a host's de_session_host_on_message(), or
 * a tenant's session pool, DENG-1087); host messages wait in a
 * per-connection FIFO until the client pops them. Used by tests, dev mode and a LAN host's own
 * player, who plays on the host device without a socket. It also counts the bytes sent to each
 * connection, so tests can show that nothing reaches a client before it joins (DBE-R16.AC1). */
#include <dengine/de_memory.h>
#include <dengine/de_session.h>

#include <string.h>

typedef struct lb_msg {
    struct lb_msg *next;
    u32 size;
    u8 data[]; /* flexible array member */
} lb_msg;

typedef struct lb_conn {
    u64 id;
    bool open;
    lb_msg *head, *tail;
    u64 bytes;
} lb_conn;

struct de_session_loopback {
    const de_allocator *alloc;
    de_session_endpoint ep; /* the host or pool that receives client messages */
    lb_conn *conns;
    u32 count, cap;
    u64 next_id;
};

/* Ids are issued in sequence from 1 and entries are never removed, so id N sits at index N - 1:
 * a slot index, not a scan (DENG-1108). */
static lb_conn *find(const de_session_loopback *lb, u64 id) {
    if (id == 0 || id > lb->count)
        return NULL;
    lb_conn *c = &lb->conns[id - 1u];
    return c->id == id ? c : NULL;
}

static void drain(de_session_loopback *lb, lb_conn *c) {
    while (c->head) {
        lb_msg *m = c->head;
        c->head = m->next;
        DE_FREE(lb->alloc, m, sizeof *m + m->size);
    }
    c->tail = NULL;
}

static de_result lb_send(void *user, u64 conn, const void *data, u32 size) {
    de_session_loopback *lb = (de_session_loopback *)user;
    lb_conn *c = find(lb, conn);
    if (!c || !c->open)
        return DE_FAIL(DE_ERR_NETWORK, "loopback connection %llu is closed",
                       (unsigned long long)conn);
    lb_msg *m = (lb_msg *)DE_ALLOC(lb->alloc, sizeof *m + size, DE_ALIGNOF(lb_msg), DE_MEM_NET);
    if (!m)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "loopback message");
    m->next = NULL;
    m->size = size;
    if (size)
        memcpy(m->data, data, size);
    if (c->tail)
        c->tail->next = m;
    else
        c->head = m;
    c->tail = m;
    c->bytes += size;
    return DE_OK;
}

static void lb_disconnect(void *user, u64 conn) {
    lb_conn *c = find((de_session_loopback *)user, conn);
    if (c)
        c->open = false; /* queued messages stay readable, as on a real socket */
}

de_result de_session_loopback_create(const de_allocator *alloc, de_session_loopback **out,
                                     de_session_transport *out_transport) {
    if (!out || !out_transport)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL out");
    const de_allocator *a = alloc ? alloc : de_heap_allocator();
    de_session_loopback *lb = DE_NEW(a, de_session_loopback, DE_MEM_NET);
    if (!lb)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "loopback");
    *lb = (de_session_loopback){.alloc = a, .next_id = 1};
    *out = lb;
    *out_transport = (de_session_transport){.send = lb_send, .disconnect = lb_disconnect,
                                            .user = lb};
    return DE_OK;
}

void de_session_loopback_destroy(de_session_loopback *lb) {
    if (!lb)
        return;
    for (u32 i = 0; i < lb->count; ++i)
        drain(lb, &lb->conns[i]);
    if (lb->conns)
        DE_FREE(lb->alloc, lb->conns, sizeof(lb_conn) * lb->cap);
    DE_FREE(lb->alloc, lb, sizeof *lb);
}

void de_session_loopback_bind(de_session_loopback *lb, de_session_host *h) {
    if (lb)
        lb->ep = h ? de_session_host_endpoint(h) : (de_session_endpoint){0};
}

void de_session_loopback_bind_endpoint(de_session_loopback *lb, const de_session_endpoint *ep) {
    if (lb)
        lb->ep = ep ? *ep : (de_session_endpoint){0};
}

de_result de_session_loopback_connect(de_session_loopback *lb, u64 *out_conn) {
    if (!lb || !lb->ep.on_connect || !out_conn)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL loopback, unbound endpoint or NULL out");
    if (lb->count == lb->cap) {
        u32 n = lb->cap ? lb->cap * 2u : 8u;
        lb_conn *p = (lb_conn *)DE_REALLOC(lb->alloc, lb->conns, sizeof(lb_conn) * lb->cap,
                                           sizeof(lb_conn) * n, DE_ALIGNOF(lb_conn), DE_MEM_NET);
        if (!p)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "loopback connection");
        lb->conns = p;
        lb->cap = n;
    }
    u64 id = lb->next_id++;
    lb->conns[lb->count++] = (lb_conn){.id = id, .open = true};
    de_result r = lb->ep.on_connect(lb->ep.user, id);
    if (r != DE_OK) {
        lb->conns[lb->count - 1].open = false;
        return r;
    }
    *out_conn = id;
    return DE_OK;
}

de_result de_session_loopback_send(de_session_loopback *lb, u64 conn, const void *data,
                                   u32 size) {
    lb_conn *c = lb ? find(lb, conn) : NULL;
    if (!c || !c->open)
        return DE_FAIL(DE_ERR_NETWORK, "loopback connection %llu is closed",
                       (unsigned long long)conn);
    if (lb->ep.on_message)
        lb->ep.on_message(lb->ep.user, conn, data, size);
    return DE_OK;
}

u32 de_session_loopback_recv(de_session_loopback *lb, u64 conn, void *buf, u32 cap) {
    lb_conn *c = lb ? find(lb, conn) : NULL;
    if (!c || !c->head)
        return 0;
    lb_msg *m = c->head;
    u32 size = m->size;
    if (size > cap || (!buf && size))
        return size > cap ? size : 0;
    if (size)
        memcpy(buf, m->data, size);
    c->head = m->next;
    if (!c->head)
        c->tail = NULL;
    DE_FREE(lb->alloc, m, sizeof *m + size);
    return size;
}

void de_session_loopback_close(de_session_loopback *lb, u64 conn) {
    lb_conn *c = lb ? find(lb, conn) : NULL;
    if (!c || !c->open)
        return;
    c->open = false;
    if (lb->ep.on_disconnect)
        lb->ep.on_disconnect(lb->ep.user, conn);
}

bool de_session_loopback_is_open(const de_session_loopback *lb, u64 conn) {
    const lb_conn *c = lb ? find(lb, conn) : NULL;
    return c && c->open;
}

u64 de_session_loopback_bytes_sent(const de_session_loopback *lb, u64 conn) {
    const lb_conn *c = lb ? find(lb, conn) : NULL;
    return c ? c->bytes : 0;
}
