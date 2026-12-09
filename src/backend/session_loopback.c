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
    u8 data[1]; /* payload; the allocation adds `size` bytes to sizeof (sized storage) */
} lb_msg;

typedef struct lb_conn {
    u64 id;       /* 0 while the slot is free */
    u32 gen;      /* bumped each time the slot is reclaimed */
    u32 next_free; /* free list link: slot index + 1, 0 ends the list */
    bool open;
    lb_msg *head, *tail;
    u64 bytes;
} lb_conn;

struct de_session_loopback {
    const de_allocator *alloc;
    de_session_endpoint ep; /* the host or pool that receives client messages */
    lb_conn *conns;
    u32 count, cap; /* slots ever used, slots allocated */
    u32 free_head;  /* first free slot index + 1, 0 when none */
};

/* An id is (generation << 32) | (slot index + 1). A slot's first generation is 0, so the first
 * ids are 1, 2, 3 ... as before. A closed and drained connection frees its slot (DENG-1109) and
 * the next use of the slot gets a new generation, so a stale id never finds the new connection.
 * Lookup is a slot index, not a scan (DENG-1108). */
static lb_conn *find(const de_session_loopback *lb, u64 id) {
    const u32 slot = (u32)(id & 0xFFFFFFFFu);
    if (slot == 0 || slot > lb->count)
        return NULL;
    lb_conn *c = &lb->conns[slot - 1u];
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

/* Frees the slot of a connection that is closed and has no queued messages. */
static void reclaim(de_session_loopback *lb, u64 id) {
    lb_conn *c = find(lb, id);
    if (!c || c->open || c->head)
        return;
    const u32 slot = (u32)(id & 0xFFFFFFFFu);
    c->id = 0;
    c->gen += 1u;
    c->bytes = 0;
    c->tail = NULL;
    c->next_free = lb->free_head;
    lb->free_head = slot;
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
    de_session_loopback *lb = (de_session_loopback *)user;
    lb_conn *c = find(lb, conn);
    if (c) {
        c->open = false; /* queued messages stay readable, as on a real socket */
        reclaim(lb, conn);
    }
}

de_result de_session_loopback_create(const de_allocator *alloc, de_session_loopback **out,
                                     de_session_transport *out_transport) {
    if (!out || !out_transport)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL out");
    const de_allocator *a = alloc ? alloc : de_heap_allocator();
    de_session_loopback *lb = DE_NEW(a, de_session_loopback, DE_MEM_NET);
    if (!lb)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "loopback");
    *lb = (de_session_loopback){.alloc = a};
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
    if (!lb->free_head && lb->count == lb->cap) {
        u32 n = lb->cap ? lb->cap * 2u : 8u;
        lb_conn *p = (lb_conn *)DE_REALLOC(lb->alloc, lb->conns, sizeof(lb_conn) * lb->cap,
                                           sizeof(lb_conn) * n, DE_ALIGNOF(lb_conn), DE_MEM_NET);
        if (!p)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "loopback connection");
        lb->conns = p;
        lb->cap = n;
    }
    u32 slot;
    if (lb->free_head) {
        slot = lb->free_head;
        lb->free_head = lb->conns[slot - 1u].next_free;
    } else {
        slot = ++lb->count;
        lb->conns[slot - 1u] = (lb_conn){0};
    }
    lb_conn *c = &lb->conns[slot - 1u];
    const u64 id = ((u64)c->gen << 32) | slot;
    *c = (lb_conn){.id = id, .gen = c->gen, .open = true};
    de_result r = lb->ep.on_connect(lb->ep.user, id);
    if (r != DE_OK) {
        lb_conn *failed = find(lb, id); /* the endpoint may have dropped it already */
        if (failed)
            failed->open = false;
        reclaim(lb, id);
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
    if (!c->open)
        reclaim(lb, conn); /* the last message of a closed connection */
    return size;
}

void de_session_loopback_close(de_session_loopback *lb, u64 conn) {
    lb_conn *c = lb ? find(lb, conn) : NULL;
    if (!c || !c->open)
        return;
    c->open = false;
    if (lb->ep.on_disconnect)
        lb->ep.on_disconnect(lb->ep.user, conn);
    reclaim(lb, conn);
}

bool de_session_loopback_is_open(const de_session_loopback *lb, u64 conn) {
    const lb_conn *c = lb ? find(lb, conn) : NULL;
    return c && c->open;
}

u64 de_session_loopback_bytes_sent(const de_session_loopback *lb, u64 conn) {
    const lb_conn *c = lb ? find(lb, conn) : NULL;
    return c ? c->bytes : 0;
}
