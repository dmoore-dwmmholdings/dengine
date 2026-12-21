/* session_lan_internal.h — what the LAN host (session_lan.c, module backend) and the LAN join
 * (session_lan_client.c, module session_client) share (DENG-1088, DENG-1112, DENG-1439): the
 * ticket connection message types and sizes, the address check and the CPace steps. The wire
 * format is described in include/dengine/de_session_lan.h. */
#ifndef DE_SESSION_LAN_INTERNAL_H
#define DE_SESSION_LAN_INTERNAL_H

#include <dengine/de_session_lan.h>

#include <stddef.h>

#define LAN_REQUEST 0x40u
#define LAN_CONFIRM 0x42u
#define LAN_REPLY 0xC0u
#define LAN_REFUSED 0xC1u
#define LAN_CHALLENGE 0xC2u
#define LAN_SEALED 0xC3u
#define LAN_REQUEST_VERSION 1u      /* unauthenticated (opt-out) */
#define LAN_REQUEST_VERSION_AUTH 2u /* with the CPace share */
#define LAN_KEY 32u
#define LAN_NONCE 24u
#define LAN_TAG 16u
/* token_user of the connect tokens a LAN host makes: "LANHOST1". The route sends a connection
 * with it to the session host; the token itself is authenticated by the host's random key. */
#define LAN_TOKEN_USER 0x4C414E484F535431ull
#define LAN_PENDING_MAX 16u
#define LAN_REPLY_MAX (1u + DE__SESSION_LAN_BODY_MAX)

/* True when `s` (n bytes, not terminated) is `<numeric IPv4 or [IPv6]>:<port>` with a port in
 * 1..65535; the port goes to *out_port when it is not NULL. */
bool de__lan_address_parse(const char *s, size_t n, u16 *out_port);

/* The CPace steps (DENG-1112). They need Monocypher; both modules link it. */
/* The generator: the code, the session id and the channel (dialed address, player name) hashed
 * and mapped onto Curve25519 with Elligator2. */
void de__lan_generator(u8 g[32], const char *code, const de_session_lan_request *r);
/* A random scalar and its share y*g. False when the OS has no randomness. */
bool de__lan_share(u8 y[32], u8 share[32], const u8 g[32]);
/* From the X25519 result, the whole request and the host share: the client's confirm mac and
 * the key that seals the reply. False (nothing derived) when the result is all zero. */
bool de__lan_keys(const u8 y[32], const u8 other[32], const u8 *request, u32 request_len,
                  const u8 host_share[32], u8 confirm[LAN_KEY], u8 reply_key[LAN_KEY]);

#endif
