/* mdns_dnssd.c: the Apple DNS-SD backend (macOS, iOS, iPadOS), DENG-1088.
 *
 * Every operation shares one connection to mDNSResponder (DNSServiceCreateConnection and
 * kDNSServiceFlagsShareConnection). poll() reads that connection's socket with a zero timeout and
 * runs DNSServiceProcessResult, so every dns_sd callback, and so every de_mdns event, runs on the
 * polling thread. A browse result is resolved (DNSServiceResolve: host name, port, TXT record) and
 * then the host name is looked up (DNSServiceGetAddrInfo, IPv4 and IPv6) before FOUND is
 * delivered. Both lookups stop after the answer. An IPv4 answer is delivered at once. IPv6 answers
 * are kept for DE__MDNS_V6_WAIT_MS, so an IPv4 address that follows wins; then the best one is
 * delivered (global or ULA before link-local, DENG-1111, de__mdns_pick_address). */
#include "platform/mdns_internal.h"

#include <arpa/inet.h>
#include <dns_sd.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

#define DE__MDNS_ADVERTS 8
#define DE__MDNS_BROWSES 8
#define DE__MDNS_INSTANCES 64
#define DE__MDNS_V6_CANDS 6
#define DE__MDNS_V6_WAIT_MS 300

typedef struct de__mdns_advert {
    u64 id;
    DNSServiceRef ref;
} de__mdns_advert;

typedef struct de__mdns_browse {
    struct de__mdns_sys *sys;
    u64 id;
    DNSServiceRef ref;
    de_mdns_event_fn fn;
    void *fn_user;
} de__mdns_browse;

typedef struct de__mdns_instance {
    struct de__mdns_sys *sys;
    u64 browse_id; /* 0 = free slot */
    u32 adds;      /* browse adds not yet removed (one per interface) */
    bool found;    /* FOUND was delivered */
    char name[DE_MDNS_NAME_MAX + 1];
    DNSServiceRef resolve, addr;
    u16 port; /* host order */
    u16 txt_len;
    u8 v6_count;
    u64 v6_due_ms; /* when the IPv6 candidates are delivered */
    de__mdns_ip v6[DE__MDNS_V6_CANDS];
    u8 txt[DE_MDNS_TXT_MAX];
} de__mdns_instance;

typedef struct de__mdns_sys {
    const de_allocator *a;
    DNSServiceRef conn;
    u64 next_id;
    de__mdns_advert adverts[DE__MDNS_ADVERTS];
    de__mdns_browse browses[DE__MDNS_BROWSES];
    de__mdns_instance inst[DE__MDNS_INSTANCES];
} de__mdns_sys;

static de__mdns_browse *de__mdns_find_browse(de__mdns_sys *s, u64 id) {
    for (u32 i = 0; i < DE__MDNS_BROWSES; i++)
        if (s->browses[i].id == id && id != 0)
            return &s->browses[i];
    return NULL;
}

static void de__mdns_stop_lookups(de__mdns_instance *in) {
    if (in->addr != NULL)
        DNSServiceRefDeallocate(in->addr);
    if (in->resolve != NULL)
        DNSServiceRefDeallocate(in->resolve);
    in->addr = NULL;
    in->resolve = NULL;
}

static void de__mdns_free_instance(de__mdns_instance *in) {
    de__mdns_stop_lookups(in);
    memset(in, 0, sizeof *in);
}

static u64 de__mdns_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* Stops the address lookup and delivers FOUND with `ip`. */
static void de__mdns_deliver(de__mdns_instance *in, const de__mdns_ip *ip) {
    char address[DE_MDNS_ADDRESS_MAX];
    if (in->addr != NULL)
        DNSServiceRefDeallocate(in->addr);
    in->addr = NULL;
    in->v6_count = 0;
    if (!de__mdns_format_address(ip, in->port, address, sizeof address))
        return;
    de__mdns_browse *br = de__mdns_find_browse(in->sys, in->browse_id);
    if (br == NULL)
        return;
    in->found = true;
    de_mdns_event ev = {DE_MDNS_FOUND, in->name, address, in->txt, in->txt_len};
    br->fn(br->fn_user, &ev);
}

static void DNSSD_API de__mdns_on_addr(DNSServiceRef ref, DNSServiceFlags flags, uint32_t ifindex,
                                       DNSServiceErrorType err, const char *host,
                                       const struct sockaddr *sa, uint32_t ttl, void *ctx) {
    (void)ref, (void)flags, (void)host, (void)ttl;
    de__mdns_instance *in = ctx;
    if (err != kDNSServiceErr_NoError || sa == NULL || in->found)
        return;
    de__mdns_ip ip;
    memset(&ip, 0, sizeof ip);
    if (sa->sa_family == AF_INET) {
        ip.family = 4;
        memcpy(ip.addr, &((const struct sockaddr_in *)(const void *)sa)->sin_addr, 4);
        if (de__mdns_ip_rank(&ip) == 0)
            return;
        de__mdns_deliver(in, &ip);
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)(const void *)sa;
        ip.family = 6;
        memcpy(ip.addr, &v6->sin6_addr, 16);
        ip.scope = v6->sin6_scope_id != 0 ? (u32)v6->sin6_scope_id : (u32)ifindex;
        if (ip.addr[0] == 0xfe && (ip.addr[1] & 0xc0) == 0x80) {
            ip.addr[2] = 0; /* the BSD stack may keep the interface index in the address */
            ip.addr[3] = 0;
        } else {
            ip.scope = 0;
        }
        if (de__mdns_ip_rank(&ip) == 0 || in->v6_count >= DE__MDNS_V6_CANDS)
            return;
        if (in->v6_count == 0)
            in->v6_due_ms = de__mdns_now_ms() + DE__MDNS_V6_WAIT_MS;
        in->v6[in->v6_count++] = ip;
    }
}

/* Delivers the IPv6 candidates whose wait is over. */
static void de__mdns_flush_v6(de__mdns_sys *s) {
    u64 now = de__mdns_now_ms();
    for (u32 i = 0; i < DE__MDNS_INSTANCES; i++) {
        de__mdns_instance *in = &s->inst[i];
        de__mdns_ip best;
        if (in->browse_id == 0 || in->v6_count == 0 || in->found || now < in->v6_due_ms)
            continue;
        if (de__mdns_pick_address(in->v6, in->v6_count, &best))
            de__mdns_deliver(in, &best);
        in->v6_count = 0;
    }
}

static void DNSSD_API de__mdns_on_resolve(DNSServiceRef ref, DNSServiceFlags flags,
                                          uint32_t ifindex, DNSServiceErrorType err,
                                          const char *fullname, const char *host, uint16_t port_be,
                                          uint16_t txt_len, const unsigned char *txt, void *ctx) {
    (void)ref, (void)flags, (void)fullname;
    de__mdns_instance *in = ctx;
    if (err != kDNSServiceErr_NoError || in->addr != NULL)
        return;
    if (!de_mdns_txt_valid(txt, txt_len))
        txt_len = 0;
    in->port = ntohs(port_be);
    in->txt_len = txt_len;
    if (txt_len > 0)
        memcpy(in->txt, txt, txt_len);
    in->addr = in->sys->conn;
    if (DNSServiceGetAddrInfo(&in->addr, kDNSServiceFlagsShareConnection, ifindex,
                              kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6, host,
                              de__mdns_on_addr, in) != kDNSServiceErr_NoError)
        in->addr = NULL;
    /* The resolve has done its job; it is released with the instance (not from inside its own
     * callback). */
}

static de__mdns_instance *de__mdns_find_instance(de__mdns_sys *s, u64 browse_id,
                                                  const char *name) {
    for (u32 i = 0; i < DE__MDNS_INSTANCES; i++)
        if (s->inst[i].browse_id == browse_id && strcmp(s->inst[i].name, name) == 0)
            return &s->inst[i];
    return NULL;
}

static void DNSSD_API de__mdns_on_browse(DNSServiceRef ref, DNSServiceFlags flags,
                                         uint32_t ifindex, DNSServiceErrorType err,
                                         const char *name, const char *regtype, const char *domain,
                                         void *ctx) {
    (void)ref;
    de__mdns_browse *br = ctx;
    de__mdns_sys *s = br->sys;
    if (err != kDNSServiceErr_NoError || name == NULL || !de_mdns_name_valid(name))
        return;
    de__mdns_instance *in = de__mdns_find_instance(s, br->id, name);
    if ((flags & kDNSServiceFlagsAdd) == 0) {
        if (in == NULL || --in->adds > 0)
            return;
        bool found = in->found;
        char gone[DE_MDNS_NAME_MAX + 1];
        memcpy(gone, in->name, sizeof gone);
        de__mdns_free_instance(in);
        if (found) {
            de_mdns_event ev = {DE_MDNS_LOST, gone, NULL, NULL, 0};
            br->fn(br->fn_user, &ev);
        }
        return;
    }
    if (in != NULL) {
        in->adds++;
        return;
    }
    for (u32 i = 0; i < DE__MDNS_INSTANCES && in == NULL; i++)
        if (s->inst[i].browse_id == 0)
            in = &s->inst[i];
    if (in == NULL)
        return; /* table full: the instance is ignored */
    in->sys = s;
    in->browse_id = br->id;
    in->adds = 1;
    memcpy(in->name, name, strlen(name) + 1);
    in->resolve = s->conn;
    if (DNSServiceResolve(&in->resolve, kDNSServiceFlagsShareConnection, ifindex, name, regtype,
                          domain, de__mdns_on_resolve, in) != kDNSServiceErr_NoError) {
        in->resolve = NULL;
        de__mdns_free_instance(in);
    }
}

static void DNSSD_API de__mdns_on_register(DNSServiceRef ref, DNSServiceFlags flags,
                                           DNSServiceErrorType err, const char *name,
                                           const char *regtype, const char *domain, void *ctx) {
    (void)ref, (void)flags, (void)name, (void)regtype, (void)domain, (void)ctx;
    if (err != kDNSServiceErr_NoError)
        DE_WARN(DE_LOG_CAT_PLATFORM, "mdns: advertising failed (dns_sd error %d)", (int)err);
}

static de_result de__mdns_advertise(void *user, const de_mdns_service *svc, u64 *out_id) {
    de__mdns_sys *s = user;
    de_result r = de__mdns_service_check(svc);
    if (r != DE_OK)
        return r;
    if (out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: out_id is NULL");
    de__mdns_advert *ad = NULL;
    for (u32 i = 0; i < DE__MDNS_ADVERTS && ad == NULL; i++)
        if (s->adverts[i].id == 0)
            ad = &s->adverts[i];
    if (ad == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns advertise: %u adverts already", DE__MDNS_ADVERTS);
    ad->ref = s->conn;
    DNSServiceErrorType e = DNSServiceRegister(
        &ad->ref, kDNSServiceFlagsShareConnection, kDNSServiceInterfaceIndexAny, svc->name,
        svc->type, NULL, NULL, htons(svc->port), (uint16_t)svc->txt_len,
        svc->txt_len > 0 ? svc->txt : NULL, de__mdns_on_register, s);
    if (e != kDNSServiceErr_NoError) {
        ad->ref = NULL;
        return DE_FAIL(DE_ERR_NETWORK, "mdns advertise: DNSServiceRegister failed (%d)", (int)e);
    }
    ad->id = ++s->next_id;
    *out_id = ad->id;
    return DE_OK;
}

static void de__mdns_withdraw(void *user, u64 id) {
    de__mdns_sys *s = user;
    for (u32 i = 0; i < DE__MDNS_ADVERTS; i++)
        if (id != 0 && s->adverts[i].id == id) {
            DNSServiceRefDeallocate(s->adverts[i].ref);
            memset(&s->adverts[i], 0, sizeof s->adverts[i]);
        }
}

static de_result de__mdns_browse_start(void *user, const char *type, de_mdns_event_fn fn,
                                       void *fn_user, u64 *out_id) {
    de__mdns_sys *s = user;
    if (!de_mdns_type_valid(type) || fn == NULL || out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns browse: bad type, NULL fn or NULL out_id");
    de__mdns_browse *br = NULL;
    for (u32 i = 0; i < DE__MDNS_BROWSES && br == NULL; i++)
        if (s->browses[i].id == 0)
            br = &s->browses[i];
    if (br == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns browse: %u browses already", DE__MDNS_BROWSES);
    br->sys = s;
    br->fn = fn;
    br->fn_user = fn_user;
    br->ref = s->conn;
    DNSServiceErrorType e = DNSServiceBrowse(&br->ref, kDNSServiceFlagsShareConnection,
                                             kDNSServiceInterfaceIndexAny, type, NULL,
                                             de__mdns_on_browse, br);
    if (e != kDNSServiceErr_NoError) {
        memset(br, 0, sizeof *br);
        return DE_FAIL(DE_ERR_NETWORK, "mdns browse: DNSServiceBrowse failed (%d)", (int)e);
    }
    br->id = ++s->next_id;
    *out_id = br->id;
    return DE_OK;
}

static void de__mdns_browse_stop(void *user, u64 id) {
    de__mdns_sys *s = user;
    de__mdns_browse *br = de__mdns_find_browse(s, id);
    if (br == NULL)
        return;
    for (u32 i = 0; i < DE__MDNS_INSTANCES; i++)
        if (s->inst[i].browse_id == id)
            de__mdns_free_instance(&s->inst[i]);
    DNSServiceRefDeallocate(br->ref);
    memset(br, 0, sizeof *br);
}

static void de__mdns_poll(void *user) {
    de__mdns_sys *s = user;
    int fd = DNSServiceRefSockFD(s->conn);
    if (fd < 0 || fd >= FD_SETSIZE)
        return;
    for (int round = 0; round < 64; round++) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval tv = {0, 0};
        if (select(fd + 1, &set, NULL, NULL, &tv) <= 0)
            break;
        if (DNSServiceProcessResult(s->conn) != kDNSServiceErr_NoError)
            break;
    }
    de__mdns_flush_v6(s);
}

static void de__mdns_destroy(void *user) {
    de__mdns_sys *s = user;
    for (u32 i = 0; i < DE__MDNS_BROWSES; i++)
        de__mdns_browse_stop(s, s->browses[i].id);
    for (u32 i = 0; i < DE__MDNS_ADVERTS; i++)
        de__mdns_withdraw(s, s->adverts[i].id);
    DNSServiceRefDeallocate(s->conn);
    const de_allocator *a = s->a;
    DE_FREE(a, s, sizeof *s);
}

de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out) {
    de__mdns_sys *s = DE_ALLOC(a, sizeof *s, DE_ALIGNOF(de__mdns_sys), DE_MEM_NET);
    if (s == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_mdns_system_create: no memory");
    memset(s, 0, sizeof *s);
    s->a = a;
    DNSServiceErrorType e = DNSServiceCreateConnection(&s->conn);
    if (e != kDNSServiceErr_NoError) {
        DE_FREE(a, s, sizeof *s);
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "de_mdns_system_create: mDNSResponder is not reachable (%d)", (int)e);
    }
    out->user = s;
    out->advertise = de__mdns_advertise;
    out->withdraw = de__mdns_withdraw;
    out->browse = de__mdns_browse_start;
    out->browse_stop = de__mdns_browse_stop;
    out->poll = de__mdns_poll;
    out->destroy = de__mdns_destroy;
    return DE_OK;
}
