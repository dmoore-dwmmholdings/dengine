/* DENG-53 internal per-connection channel state. Public sessions are S32 DENG-115. */
#ifndef DE_NET_CHANNEL_H
#define DE_NET_CHANNEL_H
#include "net/packet.h"
#include "net/fragment.h"
#include "net/mtu.h"

typedef struct de__chan_desc {
    const de_allocator *allocator;
    /* Accepted datagram = DE_OK (including simulated/network loss). Error = not accepted.
     * Typically calls de__net_client_send or de__net_server_send for encryption/routing. */
    de_result (*send_packet)(void *user, const void *data, u32 bytes);
    void *send_user;
    u64 (*now_ns)(void *user);
    void *clock_user;
    /* 0 uses the live net.max_bandwidth_kbps cvar (default512, floor32).
     * A nonzero cap is connection-local; tick rate defaults to60 packets/s. */
    u32 max_bandwidth_kbps, tick_rate_hz;
    u32 max_message_bytes, reassembly_pool_bytes; /* zero uses setup-time cvars */
    bool disable_mtu_discovery; /* fixed1200 payload for a backend without probes */
    /* DENG-1096: send and receive window per channel, in messages. 0 = DE__CHAN_WINDOW (256);
     * otherwise a power of two up to DE__CHAN_WINDOW. Not negotiated on the wire: both ends
     * must use the same window (a receiver refuses whole packets that run past its window).
     * A fragmented message needs one slot per 1 KiB slice, so a smaller window also lowers the
     * largest message that can be sent. */
    u32 window;
    /* Reserve the worst-case payload pool and acknowledgement ring at create (about 4 MiB
     * at the default window). Off (default), both grow on demand during warm-up and are kept
     * until destroy, so a warm connection does not allocate. */
    bool preallocate;
} de__chan_desc;
typedef struct de__chan_counters {
    u64 bytes_in, bytes_out, msgs_in, msgs_out, resends, dropped;
} de__chan_counters;
typedef struct de__chan_stats {
    de__chan_counters channel[3];
    u64 packets_in, packets_out, acked, lost, malformed, duplicate, backpressure;
    u64 rtt_ns, jitter_ns;
    u32 pending[3];
    size_t allocated_bytes;
} de__chan_stats;

/* A small fixed block (about 100 KiB at the default window), plus one setup allocation for
 * the fragment pool (default 1 MiB data plus fixed metadata). Message payload buffers and the
 * sent-packet reference ring grow on demand, bounded by the window, and are kept until destroy
 * (reset keeps them warm); set desc.preallocate to reserve them at create instead. After
 * warm-up there are no send/read/write/receive allocations; no locks or background timers.
 * Out of memory never crashes: send returns DE_ERR_OUT_OF_MEMORY for reliable data and drops
 * unreliable data; a received packet is refused like a full window (DE_ERR_BUSY, not
 * acknowledged) or its unreliable messages are dropped; a reliable resend waits.
 * Single thread, no reentrant read/write/receive/reset/destroy; message callbacks may send.
 * Reset before reusing storage for a new authenticated connection. Destruction is not owned
 * by the transport binding: unbind before destroy. Queued payloads are copied.
 * Each write emits at most64 packets within the congestion budget. Ordinary unreliable
 * traffic gets one tick; fragmented unreliable traffic gets up to1s to emit its parts.
 * Counters count whole application messages/bytes once, with reliable sub-message resends
 * separate. stats.pending counts retained sub-messages, not whole fragmented messages. */
de_result de__chan_create(const de__chan_desc *desc, de__conn **out);
void de__chan_reset(de__conn *conn);
void de__chan_destroy(de__conn *conn);
de_result de__chan_send(de__conn *conn, de_channel channel, const void *data, u32 bytes);
typedef void (*de__chan_message_fn)(void *user, de_channel channel, const void *data, u32 bytes);
void de__chan_receive(de__conn *conn, de__chan_message_fn fn, void *user);
de_result de__conn_write_packets(de__conn *conn, u64 now_ns);
de_result de__conn_read_payload(de__conn *conn, const void *bytes, u32 len);
de__chan_stats de__chan_get_stats(const de__conn *conn);
/* The authenticated transport supplies its actual next datagram header/tag bytes,
 * so padded probes and packet packing remain correct across outer varint changes.
 * Binding/reset clears this non-owning callback before the transport can disappear. */
void de__chan_wire_overhead(de__conn *conn, u32 (*overhead)(void *), void *user);
de__fragment_stats de__chan_fragment_stats(const de__conn *conn);
const de__mtu_state *de__conn_mtu_view(const de__conn *conn);
u32 de__conn_wire_overhead(const de__conn *conn);
/* Explicit DISCONNECT detail codes; zero means no protocol failure. */
#define DE__CHAN_ERROR_FRAGMENT_FORMAT 0xf1u
#define DE__CHAN_ERROR_FRAGMENT_POOL   0xf2u
u8 de__chan_protocol_error(const de__conn *conn);
/* DENG-1395: true when a connection closed at closed_ns should stop waiting for its reliable
 * queue: the queue is empty, no ack has released a reliable message for linger_ns, or
 * DE__CHAN_DRAIN_CAP * linger_ns have passed since the close. */
#define DE__CHAN_DRAIN_CAP 10u
bool de__chan_drain_done(const de__conn *conn, u64 closed_ns, u64 now_ns, u64 linger_ns);
#endif
