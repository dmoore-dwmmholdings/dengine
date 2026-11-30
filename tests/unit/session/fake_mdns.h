/* fake_mdns.h — an in-process DNS-SD backend for tests (DENG-1088).
 *
 * A fake_mdns_net is a pretend local network. Each fake_mdns_backend() made from it is one device:
 * its adverts are seen by the browses of every device on the same net, with the address
 * `<device host>:<port>`. Events queue per device and are delivered in that device's poll, as a
 * real backend does. Nothing touches a socket, so tests never send multicast. */
#ifndef FAKE_MDNS_H
#define FAKE_MDNS_H
#include <dengine/de_mdns.h>

typedef struct fake_mdns_net fake_mdns_net;

fake_mdns_net *fake_mdns_net_create(void);
void fake_mdns_net_destroy(fake_mdns_net *net);
/** A device on `net` whose adverts carry the numeric host `host` (for example "127.0.0.1"). */
de_mdns_backend fake_mdns_backend(fake_mdns_net *net, const char *host);
/** Delivers a raw event to every browse of `type` (a malformed or hostile advert). */
void fake_mdns_inject(fake_mdns_net *net, const char *type, de_mdns_event_kind kind,
                      const char *name, const char *address, const u8 *txt, u32 txt_len);
/** The adverts live now, and the TXT record of the last one advertised (to check its content). */
unsigned fake_mdns_adverts(const fake_mdns_net *net);
const u8 *fake_mdns_last_txt(const fake_mdns_net *net, u32 *len);
#endif
