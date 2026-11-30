/* mdns_internal.h: shared by the DNS-SD backends (DENG-1088). Not a public header. */
#ifndef DE_PLATFORM_MDNS_INTERNAL_H
#define DE_PLATFORM_MDNS_INTERNAL_H
#include "dengine/de_mdns.h"
#include "dengine/de_memory.h"

#include <stddef.h>

/* Checks a service before a backend advertises it. Sets the error context. */
de_result de__mdns_service_check(const de_mdns_service *svc);

/* The platform backend (mdns_dnssd.c, mdns_win32.c or mdns_stub.c). `a` is never NULL. */
de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out);

/* One address of a host, as a backend got it from the system (DENG-1111). `scope` is the interface
 * index (0 = unknown); it matters only for an IPv6 link-local address. */
typedef struct de__mdns_ip {
    u8 family; /* 4 or 6 */
    u8 addr[16]; /* IPv4: the first 4 bytes */
    u32 scope;
} de__mdns_ip;

/* How good an address is to connect to: 0 = unusable (unspecified, loopback, multicast, IPv4-mapped,
 * a link-local IPv6 address without a scope), 40 = scoped IPv6 link-local, 50 = IPv6 global or ULA,
 * 90 = IPv4 link-local (169.254/16), 100 = IPv4. */
u32 de__mdns_ip_rank(const de__mdns_ip *ip);

/* Picks the best of `n` addresses (the first of the best rank). False when none is usable. */
bool de__mdns_pick_address(const de__mdns_ip *ips, u32 n, de__mdns_ip *best);

/* Writes `a.b.c.d:port` or `[v6]:port` (`[fe80::1%4]:port` with a scope, numeric so it is portable)
 * for de_session_lan's address check and de_net_address_parse. False if it does not fit or the
 * family is bad. */
bool de__mdns_format_address(const de__mdns_ip *ip, u16 port, char *buf, size_t cap);

#endif
