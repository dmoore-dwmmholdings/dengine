/* mdns_internal.h: shared by the DNS-SD backends (DENG-1088). Not a public header. */
#ifndef DE_PLATFORM_MDNS_INTERNAL_H
#define DE_PLATFORM_MDNS_INTERNAL_H
#include "dengine/de_mdns.h"
#include "dengine/de_memory.h"

/* Checks a service before a backend advertises it. Sets the error context. */
de_result de__mdns_service_check(const de_mdns_service *svc);

/* The platform backend (mdns_dnssd.c, mdns_win32.c or mdns_stub.c). `a` is never NULL. */
de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out);

#endif
