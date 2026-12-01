/* mdns_avahi.c: the Linux DNS-SD backend over the Avahi client library (DENG-1110).
 *
 * libavahi-common and libavahi-client are loaded with dlopen (mdns_avahi.h). When a library or a
 * symbol is missing, or avahi-daemon (or the D-Bus system bus) is not running, create returns
 * DE_ERR_UNSUPPORTED, as mdns_stub.c did before.
 *
 * The client runs on an AvahiSimplePoll that only poll() drives: its poll function is replaced
 * with one that never waits, and poll() iterates it until nothing is ready. So every Avahi
 * callback, and so every de_mdns event, runs on the polling thread.
 *
 * Advertise: one entry group per service, on every interface, IPv4 and IPv6. It is published while
 * the client is RUNNING and published again after a host name change. A name collision picks
 * Avahi's alternative name ("name #2"), as dns_sd does by itself.
 *
 * Browse: each NEW result (one per interface and protocol) starts a resolver for that interface
 * and protocol, so an instance gets IPv4 and IPv6 candidates. An IPv4 address is delivered at
 * once; IPv6 ones wait DE__AVAHI_V6_WAIT_MS for an IPv4 one, then the best is delivered
 * (de__mdns_pick_address, DENG-1111). A link-local IPv6 address takes the interface index of its
 * result as its scope. LOST follows the last REMOVE. */
#define _GNU_SOURCE /* RTLD_NODELETE, clock_gettime under -std=c11 */
#include "platform/mdns_avahi.h"

#include <dlfcn.h>
#include <poll.h>
#include <string.h>
#include <time.h>

#define DE__AVAHI_ADVERTS 8
#define DE__AVAHI_BROWSES 8
#define DE__AVAHI_INSTANCES 64
#define DE__AVAHI_RESOLVERS 4 /* per instance: one per interface and protocol */
#define DE__AVAHI_V6_CANDS 6
#define DE__AVAHI_V6_WAIT_MS 300
#define DE__AVAHI_RENAMES 16

/* AvahiClientState, AvahiEntryGroupState, AvahiBrowserEvent, AvahiResolverEvent. */
enum {
    DE__AVAHI_CLIENT_S_REGISTERING = 1,
    DE__AVAHI_CLIENT_S_RUNNING = 2,
    DE__AVAHI_CLIENT_S_COLLISION = 3,
    DE__AVAHI_CLIENT_FAILURE = 100,
    DE__AVAHI_GROUP_COLLISION = 3,
    DE__AVAHI_GROUP_FAILURE = 4,
    DE__AVAHI_BROWSER_NEW = 0,
    DE__AVAHI_BROWSER_REMOVE = 1,
    DE__AVAHI_BROWSER_FAILURE = 4,
    DE__AVAHI_RESOLVER_FOUND = 0
};

typedef int (*de__avahi_poll_fn)(struct pollfd *fds, unsigned int n, int timeout, void *user);
typedef void (*de__avahi_client_cb)(void *client, int state, void *user);
typedef void (*de__avahi_group_cb)(void *group, int state, void *user);
typedef void (*de__avahi_browse_cb)(void *browser, int ifindex, int proto, int event,
                                    const char *name, const char *type, const char *domain,
                                    int flags, void *user);
typedef void (*de__avahi_resolve_cb)(void *resolver, int ifindex, int proto, int event,
                                     const char *name, const char *type, const char *domain,
                                     const char *host, const de__avahi_address *addr,
                                     uint16_t port, de__avahi_strlst *txt, int flags, void *user);

/* The Avahi functions the backend calls, with the prototypes of avahi-common and avahi-client
 * (enums as int, object types as void *). */
typedef struct de__avahi_api {
    void *common_lib, *client_lib;
    void *(*simple_poll_new)(void);
    void (*simple_poll_free)(void *sp);
    const void *(*simple_poll_get)(void *sp);
    int (*simple_poll_iterate)(void *sp, int sleep_time);
    void (*simple_poll_set_func)(void *sp, de__avahi_poll_fn fn, void *user);
    const char *(*strerror)(int error);
    int (*string_list_parse)(const void *data, size_t size, de__avahi_strlst **out);
    size_t (*string_list_serialize)(de__avahi_strlst *l, void *data, size_t size);
    void (*string_list_free)(de__avahi_strlst *l);
    char *(*alternative_service_name)(const char *name);
    void (*free)(void *p);
    void *(*client_new)(const void *poll_api, int flags, de__avahi_client_cb cb, void *user,
                        int *error);
    void (*client_free)(void *client);
    int (*client_errno)(void *client);
    void *(*entry_group_new)(void *client, de__avahi_group_cb cb, void *user);
    int (*entry_group_free)(void *group);
    int (*entry_group_reset)(void *group);
    int (*entry_group_commit)(void *group);
    int (*entry_group_add_service_strlst)(void *group, int ifindex, int proto, int flags,
                                          const char *name, const char *type, const char *domain,
                                          const char *host, uint16_t port, de__avahi_strlst *txt);
    void *(*service_browser_new)(void *client, int ifindex, int proto, const char *type,
                                 const char *domain, int flags, de__avahi_browse_cb cb, void *user);
    int (*service_browser_free)(void *browser);
    void *(*service_resolver_new)(void *client, int ifindex, int proto, const char *name,
                                  const char *type, const char *domain, int aproto, int flags,
                                  de__avahi_resolve_cb cb, void *user);
    int (*service_resolver_free)(void *resolver);
} de__avahi_api;

typedef struct de__avahi_advert {
    struct de__avahi_sys *sys;
    u64 id; /* 0 = free slot */
    void *group;
    bool live; /* committed since the last host name change */
    u8 renames;
    u16 port;
    u16 txt_len;
    char name[DE_MDNS_NAME_MAX + 1];
    char type[DE_MDNS_TYPE_MAX + 1];
    u8 txt[DE_MDNS_TXT_MAX];
} de__avahi_advert;

typedef struct de__avahi_browse {
    struct de__avahi_sys *sys;
    u64 id;
    void *browser;
    de_mdns_event_fn fn;
    void *fn_user;
} de__avahi_browse;

typedef struct de__avahi_instance {
    struct de__avahi_sys *sys;
    u64 browse_id; /* 0 = free slot */
    u32 adds;      /* NEW results not yet removed (one per interface and protocol) */
    bool found;    /* FOUND was delivered */
    bool resolved; /* port and TXT are known */
    char name[DE_MDNS_NAME_MAX + 1];
    void *res[DE__AVAHI_RESOLVERS];
    u16 port;
    u16 txt_len;
    u8 v6_count;
    u64 v6_due_ms;
    de__mdns_ip v6[DE__AVAHI_V6_CANDS];
    u8 txt[DE_MDNS_TXT_MAX];
} de__avahi_instance;

typedef struct de__avahi_sys {
    const de_allocator *a;
    de__avahi_api api;
    void *poll;
    void *client;
    int state;     /* the client's AvahiClientState */
    bool busy;     /* the last round had a ready socket or a due timer */
    bool failed;   /* the daemon connection is gone */
    u64 next_id;
    de__avahi_advert adverts[DE__AVAHI_ADVERTS];
    de__avahi_browse browses[DE__AVAHI_BROWSES];
    de__avahi_instance inst[DE__AVAHI_INSTANCES];
} de__avahi_sys;

/* ---- Pure helpers (unit-tested without Avahi) ---- */

bool de__mdns_avahi_ip(const de__avahi_address *addr, int ifindex, de__mdns_ip *out) {
    if (addr == NULL || out == NULL)
        return false;
    memset(out, 0, sizeof *out);
    if (addr->proto == DE__AVAHI_PROTO_INET) {
        out->family = 4;
        memcpy(out->addr, &addr->data.ipv4, 4); /* already network byte order */
        return true;
    }
    if (addr->proto == DE__AVAHI_PROTO_INET6) {
        out->family = 6;
        memcpy(out->addr, addr->data.ipv6, 16);
        bool link_local = out->addr[0] == 0xfe && (out->addr[1] & 0xc0) == 0x80;
        out->scope = link_local && ifindex > 0 ? (u32)ifindex : 0;
        return true;
    }
    return false;
}

size_t de__mdns_avahi_txt_size(const de__avahi_strlst *l) {
    size_t n = 0;
    for (; l != NULL; l = l->next)
        n += 1 + (l->size > 255 ? 255 : l->size);
    return n;
}

de_result de__mdns_avahi_error_kind(int avahi_error) {
    switch (avahi_error) {
    case DE__AVAHI_ERR_NO_MEMORY:
        return DE_ERR_OUT_OF_MEMORY;
    case DE__AVAHI_ERR_INVALID_SERVICE_NAME:
    case DE__AVAHI_ERR_INVALID_SERVICE_TYPE:
    case DE__AVAHI_ERR_INVALID_PORT:
        return DE_ERR_INVALID_ARGUMENT;
    case DE__AVAHI_ERR_COLLISION:
        return DE_ERR_ALREADY_EXISTS;
    case DE__AVAHI_ERR_TOO_MANY_CLIENTS:
    case DE__AVAHI_ERR_TOO_MANY_OBJECTS:
    case DE__AVAHI_ERR_TOO_MANY_ENTRIES:
        return DE_ERR_BUSY;
    default:
        return DE_ERR_NETWORK;
    }
}

/* ---- Loading ---- */

/* POSIX guarantees a dlsym result converts to a function pointer; ISO C has no such cast, so copy
 * the representation (as dylib_posix.c does). */
static bool de__avahi_sym(void *lib, const char *name, void *slot, const char **missing) {
    void *p = dlsym(lib, name);
    DE_STATIC_ASSERT(sizeof(void (*)(void)) == sizeof p, "function and data pointers differ");
    if (p == NULL) {
        if (*missing == NULL)
            *missing = name;
        return false;
    }
    memcpy(slot, &p, sizeof p);
    return true;
}

static void *de__avahi_open(const char *name) {
    int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_NODELETE
    flags |= RTLD_NODELETE; /* libdbus keeps process-wide state; never unmap it */
#endif
    return dlopen(name, flags);
}

static void de__avahi_unload(de__avahi_api *api) {
    if (api->client_lib != NULL)
        (void)dlclose(api->client_lib);
    if (api->common_lib != NULL)
        (void)dlclose(api->common_lib);
    api->client_lib = NULL;
    api->common_lib = NULL;
}

static de_result de__avahi_load(de__avahi_api *api, const de__mdns_avahi_libs *libs) {
    const char *common = libs != NULL && libs->common != NULL ? libs->common : DE__AVAHI_COMMON_LIB;
    const char *client = libs != NULL && libs->client != NULL ? libs->client : DE__AVAHI_CLIENT_LIB;
    memset(api, 0, sizeof *api);
    api->common_lib = de__avahi_open(common);
    if (api->common_lib == NULL)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_mdns_system_create: Avahi is not installed (%s)",
                       common);
    api->client_lib = de__avahi_open(client);
    if (api->client_lib == NULL) {
        de__avahi_unload(api);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_mdns_system_create: Avahi is not installed (%s)",
                       client);
    }
    const char *missing = NULL;
    void *co = api->common_lib, *cl = api->client_lib;
    bool ok = true;
    ok &= de__avahi_sym(co, "avahi_simple_poll_new", &api->simple_poll_new, &missing);
    ok &= de__avahi_sym(co, "avahi_simple_poll_free", &api->simple_poll_free, &missing);
    ok &= de__avahi_sym(co, "avahi_simple_poll_get", &api->simple_poll_get, &missing);
    ok &= de__avahi_sym(co, "avahi_simple_poll_iterate", &api->simple_poll_iterate, &missing);
    ok &= de__avahi_sym(co, "avahi_simple_poll_set_func", &api->simple_poll_set_func, &missing);
    ok &= de__avahi_sym(co, "avahi_strerror", &api->strerror, &missing);
    ok &= de__avahi_sym(co, "avahi_string_list_parse", &api->string_list_parse, &missing);
    ok &= de__avahi_sym(co, "avahi_string_list_serialize", &api->string_list_serialize, &missing);
    ok &= de__avahi_sym(co, "avahi_string_list_free", &api->string_list_free, &missing);
    ok &= de__avahi_sym(co, "avahi_alternative_service_name", &api->alternative_service_name,
                        &missing);
    ok &= de__avahi_sym(co, "avahi_free", &api->free, &missing);
    ok &= de__avahi_sym(cl, "avahi_client_new", &api->client_new, &missing);
    ok &= de__avahi_sym(cl, "avahi_client_free", &api->client_free, &missing);
    ok &= de__avahi_sym(cl, "avahi_client_errno", &api->client_errno, &missing);
    ok &= de__avahi_sym(cl, "avahi_entry_group_new", &api->entry_group_new, &missing);
    ok &= de__avahi_sym(cl, "avahi_entry_group_free", &api->entry_group_free, &missing);
    ok &= de__avahi_sym(cl, "avahi_entry_group_reset", &api->entry_group_reset, &missing);
    ok &= de__avahi_sym(cl, "avahi_entry_group_commit", &api->entry_group_commit, &missing);
    ok &= de__avahi_sym(cl, "avahi_entry_group_add_service_strlst",
                        &api->entry_group_add_service_strlst, &missing);
    ok &= de__avahi_sym(cl, "avahi_service_browser_new", &api->service_browser_new, &missing);
    ok &= de__avahi_sym(cl, "avahi_service_browser_free", &api->service_browser_free, &missing);
    ok &= de__avahi_sym(cl, "avahi_service_resolver_new", &api->service_resolver_new, &missing);
    ok &= de__avahi_sym(cl, "avahi_service_resolver_free", &api->service_resolver_free, &missing);
    if (!ok) {
        de__avahi_unload(api);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "de_mdns_system_create: Avahi has no '%s'", missing);
    }
    return DE_OK;
}

/* ---- Advertise ---- */

static u64 de__avahi_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

static void de__avahi_on_group(void *group, int state, void *user);

/* Adds the service to its entry group and commits it, if the client is RUNNING. Otherwise the
 * advert waits for the client callback. */
static de_result de__avahi_publish(de__avahi_advert *ad) {
    de__avahi_sys *s = ad->sys;
    const de__avahi_api *api = &s->api;
    if (s->failed || s->state != DE__AVAHI_CLIENT_S_RUNNING || ad->live)
        return DE_OK;
    if (ad->group == NULL) {
        ad->group = api->entry_group_new(s->client, de__avahi_on_group, ad);
        if (ad->group == NULL) {
            int e = api->client_errno(s->client);
            return DE_FAIL(de__mdns_avahi_error_kind(e), "mdns advertise: no entry group (%s)",
                           api->strerror(e));
        }
    }
    de__avahi_strlst *txt = NULL;
    bool empty = ad->txt_len == 0 || (ad->txt_len == 1 && ad->txt[0] == 0);
    if (!empty && api->string_list_parse(ad->txt, ad->txt_len, &txt) < 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: Avahi rejected the TXT record");
    int e = api->entry_group_add_service_strlst(ad->group, DE__AVAHI_IF_UNSPEC,
                                                DE__AVAHI_PROTO_UNSPEC, 0, ad->name, ad->type,
                                                NULL, NULL, ad->port, txt);
    if (txt != NULL)
        api->string_list_free(txt);
    if (e >= 0)
        e = api->entry_group_commit(ad->group);
    if (e < 0) {
        (void)api->entry_group_reset(ad->group);
        return DE_FAIL(de__mdns_avahi_error_kind(e), "mdns advertise: Avahi failed (%s)",
                       api->strerror(e));
    }
    ad->live = true;
    return DE_OK;
}

static void de__avahi_on_group(void *group, int state, void *user) {
    (void)group;
    de__avahi_advert *ad = user;
    const de__avahi_api *api = &ad->sys->api;
    if (state == DE__AVAHI_GROUP_FAILURE) {
        DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: advertising '%s' failed (%s)", ad->name,
                api->strerror(api->client_errno(ad->sys->client)));
        return;
    }
    if (state != DE__AVAHI_GROUP_COLLISION)
        return;
    /* Another host has the name: take Avahi's next one ("name #2"), as dns_sd does. */
    char *alt = api->alternative_service_name(ad->name);
    bool renamed = alt != NULL && de_mdns_name_valid(alt) && ad->renames < DE__AVAHI_RENAMES;
    if (renamed)
        memcpy(ad->name, alt, strlen(alt) + 1);
    if (alt != NULL)
        api->free(alt);
    (void)api->entry_group_reset(ad->group);
    ad->live = false;
    if (!renamed) {
        DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: '%s' collides and cannot be renamed", ad->name);
        return;
    }
    ad->renames++;
    if (de__avahi_publish(ad) != DE_OK)
        DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: advertising '%s' after a rename failed", ad->name);
}

static void de__avahi_on_client(void *client, int state, void *user) {
    de__avahi_sys *s = user;
    s->client = client; /* the first call can come from inside avahi_client_new */
    s->state = state;
    if (state == DE__AVAHI_CLIENT_S_RUNNING) {
        for (u32 i = 0; i < DE__AVAHI_ADVERTS; i++)
            if (s->adverts[i].id != 0 && de__avahi_publish(&s->adverts[i]) != DE_OK)
                DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: advertising '%s' failed",
                        s->adverts[i].name);
    } else if (state == DE__AVAHI_CLIENT_S_REGISTERING ||
               state == DE__AVAHI_CLIENT_S_COLLISION) {
        /* The host name changes: withdraw now, publish again when RUNNING. */
        for (u32 i = 0; i < DE__AVAHI_ADVERTS; i++)
            if (s->adverts[i].group != NULL && s->adverts[i].live) {
                (void)s->api.entry_group_reset(s->adverts[i].group);
                s->adverts[i].live = false;
            }
    } else if (state == DE__AVAHI_CLIENT_FAILURE) {
        if (!s->failed)
            DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: lost avahi-daemon (%s)",
                    s->api.strerror(s->api.client_errno(client)));
        s->failed = true;
    }
}

static de_result de__avahi_advertise(void *user, const de_mdns_service *svc, u64 *out_id) {
    de__avahi_sys *s = user;
    de_result r = de__mdns_service_check(svc);
    if (r != DE_OK)
        return r;
    if (out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: out_id is NULL");
    if (s->failed)
        return DE_FAIL(DE_ERR_NETWORK, "mdns advertise: avahi-daemon is gone");
    de__avahi_advert *ad = NULL;
    for (u32 i = 0; i < DE__AVAHI_ADVERTS && ad == NULL; i++)
        if (s->adverts[i].id == 0)
            ad = &s->adverts[i];
    if (ad == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns advertise: %u adverts already", DE__AVAHI_ADVERTS);
    memset(ad, 0, sizeof *ad);
    ad->sys = s;
    ad->port = svc->port;
    ad->txt_len = (u16)svc->txt_len;
    memcpy(ad->name, svc->name, strlen(svc->name) + 1);
    memcpy(ad->type, svc->type, strlen(svc->type) + 1);
    if (svc->txt_len > 0)
        memcpy(ad->txt, svc->txt, svc->txt_len);
    r = de__avahi_publish(ad);
    if (r != DE_OK) {
        if (ad->group != NULL)
            (void)s->api.entry_group_free(ad->group);
        memset(ad, 0, sizeof *ad);
        return r;
    }
    ad->id = ++s->next_id;
    *out_id = ad->id;
    return DE_OK;
}

static void de__avahi_withdraw(void *user, u64 id) {
    de__avahi_sys *s = user;
    for (u32 i = 0; i < DE__AVAHI_ADVERTS; i++)
        if (id != 0 && s->adverts[i].id == id) {
            if (s->adverts[i].group != NULL)
                (void)s->api.entry_group_free(s->adverts[i].group);
            memset(&s->adverts[i], 0, sizeof s->adverts[i]);
        }
}

/* ---- Browse ---- */

static de__avahi_browse *de__avahi_find_browse(de__avahi_sys *s, u64 id) {
    for (u32 i = 0; i < DE__AVAHI_BROWSES; i++)
        if (s->browses[i].id == id && id != 0)
            return &s->browses[i];
    return NULL;
}

static de__avahi_instance *de__avahi_find_instance(de__avahi_sys *s, u64 browse_id,
                                                   const char *name) {
    for (u32 i = 0; i < DE__AVAHI_INSTANCES; i++)
        if (s->inst[i].browse_id == browse_id && strcmp(s->inst[i].name, name) == 0)
            return &s->inst[i];
    return NULL;
}

static void de__avahi_stop_resolvers(de__avahi_instance *in) {
    for (u32 i = 0; i < DE__AVAHI_RESOLVERS; i++)
        if (in->res[i] != NULL) {
            (void)in->sys->api.service_resolver_free(in->res[i]);
            in->res[i] = NULL;
        }
}

static void de__avahi_free_instance(de__avahi_instance *in) {
    de__avahi_stop_resolvers(in);
    memset(in, 0, sizeof *in);
}

/* Stops the lookups and delivers FOUND with `ip`. */
static void de__avahi_deliver(de__avahi_instance *in, const de__mdns_ip *ip) {
    char address[DE_MDNS_ADDRESS_MAX];
    de__avahi_stop_resolvers(in);
    in->v6_count = 0;
    if (!de__mdns_format_address(ip, in->port, address, sizeof address))
        return;
    de__avahi_browse *br = de__avahi_find_browse(in->sys, in->browse_id);
    if (br == NULL)
        return;
    in->found = true;
    de_mdns_event ev = {DE_MDNS_FOUND, in->name, address, in->txt, in->txt_len};
    br->fn(br->fn_user, &ev);
}

static void de__avahi_on_resolve(void *resolver, int ifindex, int proto, int event,
                                 const char *name, const char *type, const char *domain,
                                 const char *host, const de__avahi_address *addr, uint16_t port,
                                 de__avahi_strlst *txt, int flags, void *user) {
    (void)proto, (void)name, (void)type, (void)domain, (void)host, (void)flags;
    de__avahi_instance *in = user;
    de__avahi_sys *s = in->sys;
    /* A resolver answers once: release it here, as Avahi's own examples do. */
    for (u32 i = 0; i < DE__AVAHI_RESOLVERS; i++)
        if (in->res[i] == resolver)
            in->res[i] = NULL;
    (void)s->api.service_resolver_free(resolver);
    de__mdns_ip ip;
    if (event != DE__AVAHI_RESOLVER_FOUND || in->found || !de__mdns_avahi_ip(addr, ifindex, &ip))
        return;
    in->port = port; /* Avahi gives host byte order */
    in->resolved = true;
    in->txt_len = 0;
    size_t need = de__mdns_avahi_txt_size(txt);
    if (need > 0 && need <= DE_MDNS_TXT_MAX) {
        size_t n = s->api.string_list_serialize(txt, in->txt, DE_MDNS_TXT_MAX);
        if (n <= DE_MDNS_TXT_MAX && de_mdns_txt_valid(in->txt, (u32)n))
            in->txt_len = (u16)n;
    }
    if (de__mdns_ip_rank(&ip) == 0)
        return;
    if (ip.family == 4) {
        de__avahi_deliver(in, &ip);
        return;
    }
    if (in->v6_count >= DE__AVAHI_V6_CANDS)
        return;
    if (in->v6_count == 0)
        in->v6_due_ms = de__avahi_now_ms() + DE__AVAHI_V6_WAIT_MS;
    in->v6[in->v6_count++] = ip;
}

/* Delivers the IPv6 candidates whose wait is over, or at once when no resolver is left. */
static void de__avahi_flush_v6(de__avahi_sys *s) {
    u64 now = de__avahi_now_ms();
    for (u32 i = 0; i < DE__AVAHI_INSTANCES; i++) {
        de__avahi_instance *in = &s->inst[i];
        if (in->browse_id == 0 || in->v6_count == 0 || in->found)
            continue;
        bool pending = false;
        for (u32 k = 0; k < DE__AVAHI_RESOLVERS; k++)
            pending |= in->res[k] != NULL;
        if (pending && now < in->v6_due_ms)
            continue;
        de__mdns_ip best;
        if (de__mdns_pick_address(in->v6, in->v6_count, &best))
            de__avahi_deliver(in, &best);
        in->v6_count = 0;
    }
}

static void de__avahi_resolve(de__avahi_instance *in, int ifindex, int proto, const char *type,
                              const char *domain) {
    de__avahi_sys *s = in->sys;
    for (u32 i = 0; i < DE__AVAHI_RESOLVERS; i++)
        if (in->res[i] == NULL) {
            /* Resolve the address of the protocol the result came over, so an instance seen on
             * IPv4 and IPv6 gets one candidate of each. */
            in->res[i] = s->api.service_resolver_new(s->client, ifindex, proto, in->name, type,
                                                     domain, proto, 0, de__avahi_on_resolve, in);
            return;
        }
}

static void de__avahi_on_browse(void *browser, int ifindex, int proto, int event, const char *name,
                                const char *type, const char *domain, int flags, void *user) {
    (void)browser, (void)flags;
    de__avahi_browse *br = user;
    de__avahi_sys *s = br->sys;
    if (event == DE__AVAHI_BROWSER_FAILURE) {
        DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: browsing failed (%s)",
                s->api.strerror(s->api.client_errno(s->client)));
        return;
    }
    if ((event != DE__AVAHI_BROWSER_NEW && event != DE__AVAHI_BROWSER_REMOVE) || name == NULL ||
        !de_mdns_name_valid(name))
        return;
    de__avahi_instance *in = de__avahi_find_instance(s, br->id, name);
    if (event == DE__AVAHI_BROWSER_REMOVE) {
        if (in == NULL || --in->adds > 0)
            return;
        bool found = in->found;
        char gone[DE_MDNS_NAME_MAX + 1];
        memcpy(gone, in->name, sizeof gone);
        de__avahi_free_instance(in);
        if (found) {
            de_mdns_event ev = {DE_MDNS_LOST, gone, NULL, NULL, 0};
            br->fn(br->fn_user, &ev);
        }
        return;
    }
    if (in == NULL) {
        for (u32 i = 0; i < DE__AVAHI_INSTANCES && in == NULL; i++)
            if (s->inst[i].browse_id == 0)
                in = &s->inst[i];
        if (in == NULL)
            return; /* table full: the instance is ignored */
        in->sys = s;
        in->browse_id = br->id;
        memcpy(in->name, name, strlen(name) + 1);
    }
    in->adds++;
    if (!in->found)
        de__avahi_resolve(in, ifindex, proto, type, domain);
}

static de_result de__avahi_browse_start(void *user, const char *type, de_mdns_event_fn fn,
                                        void *fn_user, u64 *out_id) {
    de__avahi_sys *s = user;
    if (!de_mdns_type_valid(type) || fn == NULL || out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns browse: bad type, NULL fn or NULL out_id");
    if (s->failed)
        return DE_FAIL(DE_ERR_NETWORK, "mdns browse: avahi-daemon is gone");
    de__avahi_browse *br = NULL;
    for (u32 i = 0; i < DE__AVAHI_BROWSES && br == NULL; i++)
        if (s->browses[i].id == 0)
            br = &s->browses[i];
    if (br == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns browse: %u browses already", DE__AVAHI_BROWSES);
    br->sys = s;
    br->fn = fn;
    br->fn_user = fn_user;
    br->browser = s->api.service_browser_new(s->client, DE__AVAHI_IF_UNSPEC,
                                             DE__AVAHI_PROTO_UNSPEC, type, NULL, 0,
                                             de__avahi_on_browse, br);
    if (br->browser == NULL) {
        int e = s->api.client_errno(s->client);
        memset(br, 0, sizeof *br);
        return DE_FAIL(de__mdns_avahi_error_kind(e), "mdns browse: Avahi failed (%s)",
                       s->api.strerror(e));
    }
    br->id = ++s->next_id;
    *out_id = br->id;
    return DE_OK;
}

static void de__avahi_browse_stop(void *user, u64 id) {
    de__avahi_sys *s = user;
    de__avahi_browse *br = de__avahi_find_browse(s, id);
    if (br == NULL)
        return;
    for (u32 i = 0; i < DE__AVAHI_INSTANCES; i++)
        if (s->inst[i].browse_id == id)
            de__avahi_free_instance(&s->inst[i]);
    (void)s->api.service_browser_free(br->browser);
    memset(br, 0, sizeof *br);
}

/* ---- Poll, create, destroy ---- */

/* Replaces poll() inside AvahiSimplePoll: never waits. `timeout` is Avahi's wait until its next
 * timer (the iteration asks for no sleep limit), so 0 means a timer is due now, for example the
 * D-Bus glue's "messages remain" dispatch. Either that or a ready socket means more work. */
static int de__avahi_poll_now(struct pollfd *fds, unsigned int n, int timeout, void *user) {
    de__avahi_sys *s = user;
    int r = poll(fds, (nfds_t)n, 0);
    s->busy = r > 0 || timeout == 0;
    return r;
}

static void de__avahi_poll(void *user) {
    de__avahi_sys *s = user;
    for (int round = 0; round < 64; round++) {
        s->busy = false;
        /* Sleep time -1 lets Avahi pass its real timer wait to de__avahi_poll_now, which does not
         * wait. */
        if (s->api.simple_poll_iterate(s->poll, -1) != 0 || !s->busy)
            break;
    }
    de__avahi_flush_v6(s);
}

static void de__avahi_destroy(void *user) {
    de__avahi_sys *s = user;
    for (u32 i = 0; i < DE__AVAHI_BROWSES; i++)
        de__avahi_browse_stop(s, s->browses[i].id);
    for (u32 i = 0; i < DE__AVAHI_ADVERTS; i++)
        de__avahi_withdraw(s, s->adverts[i].id);
    if (s->client != NULL)
        s->api.client_free(s->client);
    s->api.simple_poll_free(s->poll);
    de__avahi_unload(&s->api);
    const de_allocator *a = s->a;
    DE_FREE(a, s, sizeof *s);
}

de_result de__mdns_avahi_create(const de_allocator *a, const de__mdns_avahi_libs *libs,
                                de_mdns_backend *out) {
    de__avahi_sys *s = DE_ALLOC(a, sizeof *s, DE_ALIGNOF(de__avahi_sys), DE_MEM_NET);
    if (s == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_mdns_system_create: no memory");
    memset(s, 0, sizeof *s);
    s->a = a;
    de_result r = de__avahi_load(&s->api, libs);
    if (r != DE_OK) {
        DE_FREE(a, s, sizeof *s);
        return r;
    }
    s->poll = s->api.simple_poll_new();
    if (s->poll == NULL) {
        de__avahi_unload(&s->api);
        DE_FREE(a, s, sizeof *s);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_mdns_system_create: no Avahi poll");
    }
    s->api.simple_poll_set_func(s->poll, de__avahi_poll_now, s);
    int e = 0;
    /* Flags 0: fail at once when avahi-daemon is not running (no AVAHI_CLIENT_NO_FAIL). */
    void *client = s->api.client_new(s->api.simple_poll_get(s->poll), 0, de__avahi_on_client, s, &e);
    if (client == NULL) {
        const char *why = s->api.strerror(e);
        char msg[96];
        memcpy(msg, "?", 2);
        if (why != NULL) {
            size_t n = strlen(why);
            n = n < sizeof msg - 1 ? n : sizeof msg - 1;
            memcpy(msg, why, n);
            msg[n] = '\0';
        }
        s->api.simple_poll_free(s->poll);
        de__avahi_unload(&s->api);
        DE_FREE(a, s, sizeof *s);
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "de_mdns_system_create: avahi-daemon is not reachable (%s)", msg);
    }
    s->client = client;
    out->user = s;
    out->advertise = de__avahi_advertise;
    out->withdraw = de__avahi_withdraw;
    out->browse = de__avahi_browse_start;
    out->browse_stop = de__avahi_browse_stop;
    out->poll = de__avahi_poll;
    out->destroy = de__avahi_destroy;
    return DE_OK;
}

#if defined(DE_MDNS_AVAHI_SYSTEM)
de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out) {
    return de__mdns_avahi_create(a, NULL, out);
}
#endif
