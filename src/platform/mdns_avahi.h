/* mdns_avahi.h: the Linux DNS-SD backend over the Avahi client library (DENG-1110). Not a public
 * header.
 *
 * libavahi-client and libavahi-common are loaded with dlopen when the backend is created, so the
 * build needs no Avahi headers or libraries. The few Avahi types the backend reads are declared
 * here with the layout of Avahi's public headers (avahi-common/address.h, strlst.h, error.h).
 * These are stable ABI since Avahi 0.6 (soname .so.3).
 *
 * mdns_avahi.c compiles on any POSIX platform, so the macOS unit tests cover the parts that need
 * no daemon. It defines de__mdns_system_create() only with DE_MDNS_AVAHI_SYSTEM (set by
 * src/platform/CMakeLists.txt on Linux). */
#ifndef DE_PLATFORM_MDNS_AVAHI_H
#define DE_PLATFORM_MDNS_AVAHI_H
#include "platform/mdns_internal.h"

#include <stddef.h>
#include <stdint.h>

/* AvahiProtocol and AvahiIfIndex values. */
#define DE__AVAHI_PROTO_INET 0
#define DE__AVAHI_PROTO_INET6 1
#define DE__AVAHI_PROTO_UNSPEC (-1)
#define DE__AVAHI_IF_UNSPEC (-1)

/* Avahi error codes the backend maps (avahi-common/error.h). */
#define DE__AVAHI_ERR_COLLISION (-8)
#define DE__AVAHI_ERR_INVALID_SERVICE_NAME (-10)
#define DE__AVAHI_ERR_INVALID_SERVICE_TYPE (-11)
#define DE__AVAHI_ERR_INVALID_PORT (-12)
#define DE__AVAHI_ERR_TOO_MANY_CLIENTS (-16)
#define DE__AVAHI_ERR_TOO_MANY_OBJECTS (-17)
#define DE__AVAHI_ERR_TOO_MANY_ENTRIES (-18)
#define DE__AVAHI_ERR_NO_MEMORY (-24)

/* AvahiAddress: the protocol, then the address in network byte order. */
typedef struct de__avahi_address {
    int proto; /* DE__AVAHI_PROTO_INET or DE__AVAHI_PROTO_INET6 */
    union {
        uint8_t ipv6[16];
        uint32_t ipv4;
        uint8_t data[1];
    } data;
} de__avahi_address;

/* AvahiStringList: one TXT string per node, `size` bytes in `text`. */
typedef struct de__avahi_strlst {
    struct de__avahi_strlst *next;
    size_t size;
    uint8_t text[1];
} de__avahi_strlst;

/* The library names to load. NULL fields (or a NULL struct) mean the system defaults,
 * DE__AVAHI_CLIENT_LIB and DE__AVAHI_COMMON_LIB. Tests pass other names. */
typedef struct de__mdns_avahi_libs {
    const char *client;
    const char *common;
} de__mdns_avahi_libs;

#define DE__AVAHI_CLIENT_LIB "libavahi-client.so.3"
#define DE__AVAHI_COMMON_LIB "libavahi-common.so.3"

/* Loads Avahi and connects to avahi-daemon. DE_ERR_UNSUPPORTED (error context set) when a library
 * or a symbol is missing or the daemon is not reachable; DE_ERR_OUT_OF_MEMORY. */
de_result de__mdns_avahi_create(const de_allocator *a, const de__mdns_avahi_libs *libs,
                                de_mdns_backend *out);

/* Converts a resolved Avahi address. `ifindex` is the interface the result came on; it becomes the
 * scope of an IPv6 link-local address only (DENG-1111). False for an unknown protocol. */
bool de__mdns_avahi_ip(const de__avahi_address *addr, int ifindex, de__mdns_ip *out);

/* Bytes the TXT record `l` takes on the wire (one length byte per string, each string at most 255
 * bytes). An empty list is 0. */
size_t de__mdns_avahi_txt_size(const de__avahi_strlst *l);

/* The de_result for an Avahi error code from a publish or browse call. */
de_result de__mdns_avahi_error_kind(int avahi_error);

#endif
