/* fake_mdns.c — the in-process DNS-SD backend of fake_mdns.h (DENG-1088). */
#include "fake_mdns.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_DEVICES 8
#define FAKE_ADVERTS 16
#define FAKE_BROWSES 16
#define FAKE_QUEUE 64

typedef struct fake_event {
    u32 browse; /* index + 1 into net->browses */
    de_mdns_event_kind kind;
    char name[DE_MDNS_NAME_MAX + 1];
    char address[DE_MDNS_ADDRESS_MAX];
    u8 txt[DE_MDNS_TXT_MAX];
    u32 txt_len;
} fake_event;

typedef struct fake_device {
    fake_mdns_net *net;
    char host[48];
    bool used;
    u32 queued;
    fake_event queue[FAKE_QUEUE];
} fake_device;

typedef struct fake_advert {
    u64 id;
    fake_device *dev;
    char name[DE_MDNS_NAME_MAX + 1];
    char type[DE_MDNS_TYPE_MAX + 1];
    char address[DE_MDNS_ADDRESS_MAX];
    u8 txt[DE_MDNS_TXT_MAX];
    u32 txt_len;
} fake_advert;

typedef struct fake_browse {
    u64 id;
    fake_device *dev;
    char type[DE_MDNS_TYPE_MAX + 1];
    de_mdns_event_fn fn;
    void *fn_user;
} fake_browse;

struct fake_mdns_net {
    u64 next_id;
    fake_device devices[FAKE_DEVICES];
    fake_advert adverts[FAKE_ADVERTS];
    fake_browse browses[FAKE_BROWSES];
    u8 last_txt[DE_MDNS_TXT_MAX];
    u32 last_txt_len;
};

static void queue(fake_mdns_net *net, u32 b, de_mdns_event_kind kind, const char *name,
                  const char *address, const u8 *txt, u32 txt_len) {
    fake_device *d = net->browses[b].dev;
    if (d->queued >= FAKE_QUEUE || txt_len > DE_MDNS_TXT_MAX)
        return;
    fake_event *e = &d->queue[d->queued++];
    memset(e, 0, sizeof *e);
    e->browse = b + 1;
    e->kind = kind;
    snprintf(e->name, sizeof e->name, "%s", name);
    if (address)
        snprintf(e->address, sizeof e->address, "%s", address);
    if (txt_len)
        memcpy(e->txt, txt, txt_len);
    e->txt_len = txt_len;
}

static void broadcast(fake_mdns_net *net, const char *type, de_mdns_event_kind kind,
                      const char *name, const char *address, const u8 *txt, u32 txt_len) {
    for (u32 b = 0; b < FAKE_BROWSES; ++b)
        if (net->browses[b].id && strcmp(net->browses[b].type, type) == 0)
            queue(net, b, kind, name, address, txt, txt_len);
}

static de_result f_advertise(void *user, const de_mdns_service *svc, u64 *out_id) {
    fake_device *d = (fake_device *)user;
    fake_mdns_net *net = d->net;
    if (!svc || !out_id || !de_mdns_name_valid(svc->name) || !de_mdns_type_valid(svc->type) ||
        !svc->port || !de_mdns_txt_valid(svc->txt, svc->txt_len))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "fake mdns: bad service");
    for (u32 i = 0; i < FAKE_ADVERTS; ++i) {
        fake_advert *a = &net->adverts[i];
        if (a->id)
            continue;
        a->id = ++net->next_id;
        a->dev = d;
        snprintf(a->name, sizeof a->name, "%s", svc->name);
        snprintf(a->type, sizeof a->type, "%s", svc->type);
        snprintf(a->address, sizeof a->address, "%s:%u", d->host, (unsigned)svc->port);
        memcpy(a->txt, svc->txt, svc->txt_len);
        a->txt_len = svc->txt_len;
        memcpy(net->last_txt, svc->txt, svc->txt_len);
        net->last_txt_len = svc->txt_len;
        broadcast(net, a->type, DE_MDNS_FOUND, a->name, a->address, a->txt, a->txt_len);
        *out_id = a->id;
        return DE_OK;
    }
    return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "fake mdns: too many adverts");
}

static void f_withdraw(void *user, u64 id) {
    fake_mdns_net *net = ((fake_device *)user)->net;
    for (u32 i = 0; i < FAKE_ADVERTS; ++i) {
        fake_advert *a = &net->adverts[i];
        if (a->id == id && id) {
            broadcast(net, a->type, DE_MDNS_LOST, a->name, NULL, NULL, 0);
            memset(a, 0, sizeof *a);
        }
    }
}

static de_result f_browse(void *user, const char *type, de_mdns_event_fn fn, void *fn_user,
                          u64 *out_id) {
    fake_device *d = (fake_device *)user;
    fake_mdns_net *net = d->net;
    if (!de_mdns_type_valid(type) || !fn || !out_id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "fake mdns: bad browse");
    for (u32 b = 0; b < FAKE_BROWSES; ++b) {
        fake_browse *br = &net->browses[b];
        if (br->id)
            continue;
        *br = (fake_browse){++net->next_id, d, {0}, fn, fn_user};
        snprintf(br->type, sizeof br->type, "%s", type);
        for (u32 i = 0; i < FAKE_ADVERTS; ++i) {
            const fake_advert *a = &net->adverts[i];
            if (a->id && strcmp(a->type, type) == 0)
                queue(net, b, DE_MDNS_FOUND, a->name, a->address, a->txt, a->txt_len);
        }
        *out_id = br->id;
        return DE_OK;
    }
    return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "fake mdns: too many browses");
}

static void f_browse_stop(void *user, u64 id) {
    fake_mdns_net *net = ((fake_device *)user)->net;
    for (u32 b = 0; b < FAKE_BROWSES; ++b)
        if (net->browses[b].id == id && id)
            memset(&net->browses[b], 0, sizeof net->browses[b]);
}

static void f_poll(void *user) {
    fake_device *d = (fake_device *)user;
    fake_mdns_net *net = d->net;
    for (u32 i = 0; i < d->queued; ++i) {
        const fake_event *e = &d->queue[i];
        const fake_browse *br = &net->browses[e->browse - 1];
        if (!br->id || br->dev != d) /* stopped since */
            continue;
        const de_mdns_event ev = {e->kind, e->name, e->kind == DE_MDNS_FOUND ? e->address : NULL,
                                  e->kind == DE_MDNS_FOUND ? e->txt : NULL, e->txt_len};
        br->fn(br->fn_user, &ev);
    }
    d->queued = 0;
}

static void f_destroy(void *user) {
    fake_device *d = (fake_device *)user;
    fake_mdns_net *net = d->net;
    for (u32 i = 0; i < FAKE_ADVERTS; ++i)
        if (net->adverts[i].dev == d)
            f_withdraw(d, net->adverts[i].id);
    for (u32 b = 0; b < FAKE_BROWSES; ++b)
        if (net->browses[b].dev == d)
            memset(&net->browses[b], 0, sizeof net->browses[b]);
    memset(d, 0, sizeof *d);
}

fake_mdns_net *fake_mdns_net_create(void) { return (fake_mdns_net *)calloc(1, sizeof(fake_mdns_net)); }

void fake_mdns_net_destroy(fake_mdns_net *net) { free(net); }

de_mdns_backend fake_mdns_backend(fake_mdns_net *net, const char *host) {
    for (u32 i = 0; i < FAKE_DEVICES; ++i) {
        fake_device *d = &net->devices[i];
        if (d->used)
            continue;
        d->used = true;
        d->net = net;
        snprintf(d->host, sizeof d->host, "%s", host);
        return (de_mdns_backend){d, f_advertise, f_withdraw, f_browse, f_browse_stop, f_poll,
                                 f_destroy};
    }
    return (de_mdns_backend){0};
}

void fake_mdns_inject(fake_mdns_net *net, const char *type, de_mdns_event_kind kind,
                      const char *name, const char *address, const u8 *txt, u32 txt_len) {
    broadcast(net, type, kind, name, address, txt, txt_len);
}

unsigned fake_mdns_adverts(const fake_mdns_net *net) {
    unsigned n = 0;
    for (u32 i = 0; i < FAKE_ADVERTS; ++i)
        n += net->adverts[i].id != 0;
    return n;
}

const u8 *fake_mdns_last_txt(const fake_mdns_net *net, u32 *len) {
    *len = net->last_txt_len;
    return net->last_txt;
}
