/* de_mdns.h — DNS-SD service discovery over multicast DNS (DENG-1088). Part of the platform module
 * (layer foundation).
 *
 * A small, poll-driven interface to the operating system's DNS-SD service: advertise a service
 * instance (a name, a type such as `_dengine-lan._udp`, a port and a TXT record) and browse for the
 * instances of a type on the local network. The session LAN discovery (de_session_lan.h) is built
 * on it.
 *
 * Backends. de_mdns_system_create() returns the platform's backend:
 *   - Apple (macOS, iOS, iPadOS): dns_sd (DNSServiceRegister, DNSServiceBrowse,
 *     DNSServiceResolve, DNSServiceGetAddrInfo) over one shared connection to mDNSResponder
 *     (src/platform/mdns_dnssd.c). On iOS the app needs NSLocalNetworkUsageDescription and the
 *     type in NSBonjourServices (de_ios_bundle LAN_DISCOVERY, cmake/DeIos.cmake).
 *   - Windows 10 1809 and later, so every supported Windows: DnsServiceRegister, DnsServiceBrowse and DnsServiceResolve
 *     (dnsapi, src/platform/mdns_win32.c).
 *   - Linux: avahi-daemon through libavahi-client, loaded at run time with dlopen
 *     (src/platform/mdns_avahi.c, DENG-1110). DE_ERR_UNSUPPORTED when the Avahi libraries are not
 *     installed or avahi-daemon is not running.
 *   - everywhere else: none; de_mdns_system_create() returns DE_ERR_UNSUPPORTED
 *     (src/platform/mdns_stub.c).
 * A de_mdns_backend is a table of functions, so tests and tools can inject their own (an in-process
 * fake, tests/unit/session/fake_mdns.c) and never send real multicast.
 *
 * Threading: a backend belongs to one thread. Its event callbacks run inside its poll function,
 * on that thread, even where the OS calls back on its own threads (Windows).
 *
 * Addresses. A FOUND event carries one numeric address with the port: `192.168.1.20:7777`, or
 * `[fd00::5]:7777` for IPv6. IPv4 is preferred. Each backend picks one address of the instance's
 * host with de__mdns_ip_rank (src/platform/mdns_common.c, DENG-1111). From best to worst:
 * IPv4 (a link-local 169.254.x.x address ranks below the others), a global or ULA IPv6 address,
 * then a link-local IPv6 address (fe80::/10). A link-local IPv6 address has the interface index
 * as its scope, written `[fe80::1%4]:7777`, and is dropped when its scope is unknown. The
 * backends never report unspecified, loopback, multicast, IPv4-mapped or IPv4 0.x, 127.x and
 * 224+ addresses. The dns_sd (Apple) and Avahi (Linux) backends look up IPv4 and IPv6 and deliver
 * an IPv4 address at once. They keep IPv6 answers for a short time first, so an IPv4 answer that
 * follows wins, and then deliver the best one. The Windows backend takes the IPv4 address of the
 * instance, or its IPv6 address when it has none.
 *
 * TXT records (RFC 6763 §6): a list of strings, each one length byte and then `key=value` (or
 * just `key`). de_mdns_txt_add() writes one, de_mdns_txt_find() reads one and
 * de_mdns_txt_valid() checks a whole record. A TXT record is public: anyone on the network reads
 * it. Never put a secret in it.
 *
 * This header is not part of dengine.h. */
#ifndef DE_MDNS_H
#define DE_MDNS_H
#include "de_base.h"
DE_EXTERN_C_BEGIN

struct de_allocator; /* de_memory.h */

/** Longest instance name in bytes (one DNS label). */
#define DE_MDNS_NAME_MAX 63u
/** Longest service type in bytes (`_` + at most 15 + `._udp` or `._tcp`). */
#define DE_MDNS_TYPE_MAX 21u
/** Largest TXT record accepted, in bytes (fits one mDNS packet with room to spare). */
#define DE_MDNS_TXT_MAX 512u
/** Size of a numeric address with port, as text, NUL included. */
#define DE_MDNS_ADDRESS_MAX 72u

/** A service instance to advertise. */
typedef struct de_mdns_service {
    const char *name; /**< instance name, UTF-8, 1..DE_MDNS_NAME_MAX bytes, no '.' */
    const char *type; /**< service type, `_<name>._udp` or `_<name>._tcp` (de_mdns_type_valid) */
    u16 port;         /**< the service's port (not 0) */
    const u8 *txt;    /**< TXT record (de_mdns_txt_valid); NULL with txt_len 0 = empty */
    u32 txt_len;      /**< at most DE_MDNS_TXT_MAX */
} de_mdns_service;

typedef enum de_mdns_event_kind {
    DE_MDNS_FOUND = 1, /**< an instance appeared, or its address or TXT record changed */
    DE_MDNS_LOST = 2   /**< an instance went away */
} de_mdns_event_kind;

/** What a browse saw. Pointers are valid during the callback only. */
typedef struct de_mdns_event {
    de_mdns_event_kind kind;
    const char *name;    /**< the instance name */
    const char *address; /**< FOUND: numeric address with port; LOST: NULL */
    const u8 *txt;       /**< FOUND: the TXT record (may be empty); LOST: NULL */
    u32 txt_len;
} de_mdns_event;

typedef void (*de_mdns_event_fn)(void *user, const de_mdns_event *ev);

/** A DNS-SD implementation. Ids are backend-defined and never 0. */
typedef struct de_mdns_backend {
    void *user;
    /** Starts advertising `svc` (the backend copies what it needs). */
    de_result (*advertise)(void *user, const de_mdns_service *svc, u64 *out_id);
    /** Stops an advertisement. Unknown ids are ignored. */
    void (*withdraw)(void *user, u64 id);
    /** Starts browsing `type`; `fn` runs inside poll. */
    de_result (*browse)(void *user, const char *type, de_mdns_event_fn fn, void *fn_user,
                        u64 *out_id);
    /** Stops a browse; its callback does not run again. Unknown ids are ignored. */
    void (*browse_stop)(void *user, u64 id);
    /** Delivers what arrived, on the calling thread. Never blocks. */
    void (*poll)(void *user);
    /** Withdraws and stops everything and frees the backend. */
    void (*destroy)(void *user);
} de_mdns_backend;

/**
 * Makes the platform's DNS-SD backend.
 * @return DE_OK; DE_ERR_UNSUPPORTED (no DNS-SD API on this platform, or the OS service is not
 *         running); DE_ERR_INVALID_ARGUMENT (NULL out); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_mdns_system_create(const struct de_allocator *allocator,
                                       de_mdns_backend *out);
/** Calls the backend's destroy and zeroes `*b`. NULL or an empty backend is ignored. */
DE_API void de_mdns_backend_destroy(de_mdns_backend *b);

/** true when `type` is `_<1..15 of a-z A-Z 0-9 '-'>._udp` or `._tcp` (no leading or trailing
 * '-', at least one letter, RFC 6335). */
DE_API bool de_mdns_type_valid(const char *type);
/** true when `name` is 1..DE_MDNS_NAME_MAX bytes with no '.', no control byte and no '\\'. */
DE_API bool de_mdns_name_valid(const char *name);

/**
 * Appends `key=value` to a TXT record in `buf` (`*len` bytes used so far).
 * `key`: 1..9 of a-z 0-9 '-' (short keys keep the record small). `value`: printable ASCII, may be
 * empty. NULL value writes the key alone.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (bad key or value, NULL argument); DE_ERR_OUT_OF_MEMORY
 *         (the string would exceed 255 bytes or `cap`).
 */
DE_API de_result de_mdns_txt_add(u8 *buf, u32 cap, u32 *len, const char *key, const char *value);
/** true when `txt` is a list of length-prefixed strings that ends exactly at `len` and is at most
 * DE_MDNS_TXT_MAX bytes. An empty record (len 0, or the single zero byte DNS-SD uses) is valid. */
DE_API bool de_mdns_txt_valid(const u8 *txt, u32 len);
/**
 * Finds `key` (ASCII case-insensitive, first match wins as RFC 6763 §6.4 says) in a valid TXT
 * record. `*out` points into `txt` (not NUL-terminated); a key with no '=' gives an empty value.
 * @return true when found; false when absent or the record is not valid.
 */
DE_API bool de_mdns_txt_find(const u8 *txt, u32 len, const char *key, de_str *out);

DE_EXTERN_C_END
#endif
