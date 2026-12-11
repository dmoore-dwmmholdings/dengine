#include "net/channel.h"
#include "net/congestion.h"
#include "net/net_stats.h"
#include "net/crypto.h"
#include <dengine/de_debug.h>
#include <dengine/de_platform.h>
#include <string.h>

#define TICK_PACKETS 64u
/* DENG-1096: message payloads live in fixed-size buffers from a per-connection pool that grows
 * in chunks on demand (at most 6 x window buffers) and is kept until destroy, so a warm
 * connection allocates nothing more. An idle connection holds no payload buffers. */
#define PAYLOAD_STRIDE ((DE__CHAN_MESSAGE_MAX + 15u) & ~15u)
#define PAYLOAD_CHUNK  8u
#define CHUNK_HEADER   16u
/* Sent-packet message references live in one ring that grows on demand (doubling) up to the
 * worst case: every retained packet (plus the one being replaced) full of reliable references.
 * Retaining every reference keeps acknowledgement behaviour identical to the old inline arrays. */
#define REFS_MIN 64u
#define REFS_MAX ((u64)(DE__CHAN_ACK_WINDOW + 1u) * DE__CHAN_PACKET_MESSAGES)
typedef struct out_message {
    u64 last_sent, expires;
    u8 *data; /* pool buffer while used, NULL otherwise */
    u32 serial, application_bytes;
    u16 id, bytes;
    bool used, sent, fragmented;
} out_message;
typedef struct in_message {
    u8 *data; /* pool buffer while used, NULL otherwise */
    u16 id, bytes;
    bool used, fragmented;
} in_message;
typedef struct payload_chunk {
    struct payload_chunk *next;
    u32 count;
} payload_chunk;
_Static_assert(sizeof(payload_chunk) <= CHUNK_HEADER, "chunk header must fit before buffers");
_Static_assert(DE__CHAN_MESSAGE_MAX <= 0xffffu, "message bytes are stored in 16 bits");
typedef struct reference {
    // Full generation: a late ack of an older packet cannot clear a new message
    // reusing its 16-bit id. A 1024-packet ring cannot retain 2^32 message generations.
    u32 serial;
    u8 channel;
} reference;
typedef struct sent_packet {
    u64 time, generation;
    u64 refs; /* absolute index of the first reliable reference in the ring */
    u32 bytes, count, stats_serial;
    u16 sequence;
    bool valid, loss_reported;
    bool probe, full_size;
    u32 wire_bytes;
} sent_packet;
struct de__conn {
    de__chan_desc desc;
    de__chan_stats stats;
    size_t allocation; /* this block: the struct plus the trailing slot arrays */
    u32 window;        /* power of two, at most DE__CHAN_WINDOW */
    out_message *outgoing[3]; /* window slots each, in this block */
    in_message *incoming[3];
    payload_chunk *chunks;
    u8 *free_payload; /* free list threaded through the buffers */
    u32 payload_free, payload_total, payload_limit;
    size_t payload_bytes;
    reference *refs;
    u64 ref_head, ref_tail, ref_capacity;
    u16 ref_seq; /* oldest packet sequence that may still own references */
    sent_packet packets[DE__CHAN_ACK_WINDOW];
    de__chan_sequence_window received, unordered;
    de__chan_rtt rtt;
    u32 next[3];
    u16 packet_next, ordered_next;
    u32 head[3], count[3];
    bool ack_pending;
    de__cc_state cc;
    de__net_stats rates;
    de_cvar bandwidth_cvar;
    de__fragment_pool *fragments;
    de__mtu_state mtu;
    u32 max_message_bytes;
    u32 (*wire_overhead)(void *);
    void *wire_user;
    u8 protocol_error;
    u32 ordered_fragment_id;
    u16 ordered_fragments_left, ordered_fragment_index;
    u64 last_progress_ns; /* last time an ack released a reliable message (DENG-1395) */
};
static de_result send_fragmented(de__conn *, de_channel, const void *, u32);
_Static_assert(sizeof(de__conn) <= 64u * 1024u, "fixed channel state must stay small (DENG-1096)");
static size_t conn_bytes(u32 window) {
    return sizeof(de__conn) + (size_t)window * 3u * (sizeof(out_message) + sizeof(in_message));
}
static void layout(de__conn *c) {
    out_message *o = (out_message *)(void *)(c + 1);
    in_message *in = (in_message *)(void *)(o + 3u * c->window);
    for (u32 ch = 0; ch < 3; ++ch) {
        c->outgoing[ch] = o + ch * c->window;
        c->incoming[ch] = in + ch * c->window;
    }
}
static void update_allocated(de__conn *c) {
    c->stats.allocated_bytes = c->allocation + c->payload_bytes +
                               (size_t)c->ref_capacity * sizeof(reference) +
                               de__fragment_get_stats(c->fragments).allocated_bytes;
}
static void payload_put(de__conn *c, u8 *b) {
    memcpy(b, &c->free_payload, sizeof c->free_payload);
    c->free_payload = b;
    c->payload_free++;
}
static u8 *payload_take(de__conn *c) {
    u8 *b = c->free_payload; /* the caller reserved it */
    memcpy(&c->free_payload, b, sizeof c->free_payload);
    c->payload_free--;
    return b;
}
static void payload_release(de__conn *c, u8 **data) {
    if (*data) {
        payload_put(c, *data);
        *data = NULL;
    }
}
/* Makes at least n buffers free. Grows only during warm-up; false = pool limit or OOM. */
static bool payload_reserve(de__conn *c, u32 n) {
    if (c->payload_free >= n)
        return true;
    u32 grow = n - c->payload_free;
    if (grow > c->payload_limit - c->payload_total)
        return false;
    if (grow < PAYLOAD_CHUNK)
        grow = c->payload_limit - c->payload_total < PAYLOAD_CHUNK
                   ? c->payload_limit - c->payload_total
                   : PAYLOAD_CHUNK;
    const size_t bytes = CHUNK_HEADER + (size_t)grow * PAYLOAD_STRIDE;
    payload_chunk *k = DE_ALLOC(c->desc.allocator, bytes, 16, DE_MEM_NET);
    if (!k)
        return false;
    k->next = c->chunks;
    k->count = grow;
    c->chunks = k;
    for (u32 i = 0; i < grow; ++i)
        payload_put(c, (u8 *)k + CHUNK_HEADER + (size_t)i * PAYLOAD_STRIDE);
    c->payload_total += grow;
    c->payload_bytes += bytes;
    update_allocated(c);
    return true;
}
/* Moves the ring tail past packets that can no longer be acknowledged with references. */
static void refs_trim(de__conn *c) {
    if ((u16)(c->packet_next - c->ref_seq) > DE__CHAN_ACK_WINDOW)
        c->ref_seq = (u16)(c->packet_next - DE__CHAN_ACK_WINDOW);
    for (; c->ref_seq != c->packet_next; ++c->ref_seq) {
        const sent_packet *s = &c->packets[c->ref_seq % DE__CHAN_ACK_WINDOW];
        if (s->valid && s->sequence == c->ref_seq && s->count) {
            c->ref_tail = s->refs;
            return;
        }
    }
    c->ref_tail = c->ref_head;
}
/* Room for n more references. Grows only during warm-up; false = OOM (the message waits). */
static bool refs_reserve(de__conn *c, u32 n) {
    const u64 live = c->ref_head - c->ref_tail;
    if (live + n <= c->ref_capacity)
        return true;
    refs_trim(c);
    const u64 need = c->ref_head - c->ref_tail + n;
    if (need <= c->ref_capacity)
        return true;
    u64 want = c->ref_capacity ? c->ref_capacity : REFS_MIN;
    while (want < need)
        want *= 2u;
    if (want > REFS_MAX)
        want = REFS_MAX;
    if (want < need)
        return false;
    reference *r = DE_ALLOC(c->desc.allocator, (size_t)want * sizeof *r, DE_ALIGNOF(reference),
                            DE_MEM_NET);
    if (!r)
        return false;
    for (u64 i = c->ref_tail; i < c->ref_head; ++i)
        r[i % want] = c->refs[i % c->ref_capacity];
    if (c->refs)
        DE_FREE(c->desc.allocator, c->refs, (size_t)c->ref_capacity * sizeof *r);
    c->refs = r;
    c->ref_capacity = want;
    update_allocated(c);
    return true;
}
static u64 clock_now(const de__conn *c) {
    return c->desc.now_ns ? c->desc.now_ns(c->desc.clock_user) : de_time_now_ns();
}
static u32 bandwidth(const de__conn *c) {
    if (c->desc.max_bandwidth_kbps)
        return c->desc.max_bandwidth_kbps;
    return DE_HANDLE_VALID(c->bandwidth_cvar) ? (u32)de_cvar_int(c->bandwidth_cvar)
                                              : DE__CC_DEFAULT_KBPS;
}
static u32 config_number(const char *name, u32 fallback, u32 min, u32 max) {
    const de_cvar_desc d = {.name = name,
                            .help = "Per-connection fragment limits at setup",
                            .type = DE_CVAR_INT,
                            .default_number = fallback,
                            .min = min,
                            .max = max};
    const de_cvar cv = de_cvar_register(&d);
    return DE_HANDLE_VALID(cv) ? (u32)de_cvar_int(cv) : fallback;
}
de_result de__chan_create(const de__chan_desc *desc, de__conn **out) {
    if (out)
        *out = NULL;
    if (!desc || !out || !desc->send_packet)
        return DE_ERR_INVALID_ARGUMENT;
    const u32 window = desc->window ? desc->window : DE__CHAN_WINDOW;
    if (window > DE__CHAN_WINDOW || (window & (window - 1u)))
        return DE_ERR_INVALID_ARGUMENT;
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    const size_t allocation = conn_bytes(window);
    de__conn *c = DE_ALLOC(a, allocation, 16, DE_MEM_NET);
    if (!c)
        return DE_ERR_OUT_OF_MEMORY;
    memset(c, 0, allocation);
    c->desc = *desc;
    c->desc.allocator = a;
    c->desc.window = window;
    c->allocation = allocation;
    c->window = window;
    c->payload_limit = 6u * window;
    layout(c);
    const de__fragment_desc f = {
        .allocator = a,
        .max_message_bytes = desc->max_message_bytes
                                 ? desc->max_message_bytes
                                 : config_number("net.max_message_bytes", DE__FRAGMENT_MAX_MESSAGE,
                                                 1, DE__FRAGMENT_MAX_MESSAGE),
        .pool_bytes = desc->reassembly_pool_bytes
                          ? desc->reassembly_pool_bytes
                          : config_number("net.reassembly_pool_bytes", DE__FRAGMENT_DEFAULT_POOL,
                                          DE__FRAGMENT_SLICE, DE__FRAGMENT_MAX_POOL)};
    const de_result created = de__fragment_create(&f, &c->fragments);
    if (created != DE_OK) {
        DE_FREE(a, c, allocation);
        return created;
    }
    c->max_message_bytes = f.max_message_bytes;
    update_allocated(c);
    if (desc->preallocate &&
        (!payload_reserve(c, c->payload_limit) || !refs_reserve(c, (u32)REFS_MAX))) {
        de__chan_destroy(c);
        return DE_ERR_OUT_OF_MEMORY;
    }
    de__mtu_init(&c->mtu);
    if (!desc->max_bandwidth_kbps) {
        const de_cvar_desc cv = {.name = "net.max_bandwidth_kbps",
                                 .help = "Per-connection channel send cap in decimal kilobits/s",
                                 .type = DE_CVAR_INT,
                                 .default_number = DE__CC_DEFAULT_KBPS,
                                 .min = DE__CC_FLOOR_KBPS,
                                 .max = 1000000};
        c->bandwidth_cvar = de_cvar_register(&cv);
    }
    de__cc_init(&c->cc, bandwidth(c), desc->tick_rate_hz, de__mtu_payload(c));
    *out = c;
    return DE_OK;
}
void de__chan_reset(de__conn *c) {
    if (!c)
        return;
    /* The warm payload pool and reference ring are kept: a reused slot does not allocate. */
    const de__conn keep = *c;
    de__fragment_reset(keep.fragments);
    memset(c, 0, keep.allocation);
    c->desc = keep.desc;
    c->bandwidth_cvar = keep.bandwidth_cvar;
    c->fragments = keep.fragments;
    c->max_message_bytes = keep.max_message_bytes;
    c->allocation = keep.allocation;
    c->window = keep.window;
    c->chunks = keep.chunks;
    c->payload_total = keep.payload_total;
    c->payload_limit = keep.payload_limit;
    c->payload_bytes = keep.payload_bytes;
    c->refs = keep.refs;
    c->ref_capacity = keep.ref_capacity;
    layout(c);
    for (payload_chunk *k = c->chunks; k; k = k->next)
        for (u32 i = 0; i < k->count; ++i)
            payload_put(c, (u8 *)k + CHUNK_HEADER + (size_t)i * PAYLOAD_STRIDE);
    update_allocated(c);
    de__cc_init(&c->cc, bandwidth(c), c->desc.tick_rate_hz, de__mtu_payload(c));
}
void de__chan_destroy(de__conn *c) {
    if (c) {
        const de_allocator *a = c->desc.allocator;
        de__fragment_destroy(c->fragments);
        for (payload_chunk *k = c->chunks, *next; k; k = next) {
            next = k->next;
            DE_FREE(a, k, CHUNK_HEADER + (size_t)k->count * PAYLOAD_STRIDE);
        }
        if (c->refs)
            DE_FREE(a, c->refs, (size_t)c->ref_capacity * sizeof(reference));
        DE_FREE(a, c, c->allocation);
    }
}
de_result de__chan_send(de__conn *c, de_channel ch, const void *data, u32 bytes) {
    if (!c || (u32)ch > DE_CHANNEL_RELIABLE_UNORDERED || !data || !bytes ||
        bytes > c->max_message_bytes)
        return DE_ERR_INVALID_ARGUMENT;
    if (c->protocol_error)
        return DE_ERR_NETWORK;
    if (bytes > DE__CHAN_MESSAGE_MAX)
        return send_fragmented(c, ch, data, bytes);
    out_message *m = &c->outgoing[ch][c->next[ch] & (c->window - 1u)];
    if (m->used) {
        if (ch != DE_CHANNEL_UNRELIABLE)
            return DE_ERR_BUSY;
        c->stats.channel[ch].dropped++;
        return DE_OK;
    }
    if (!payload_reserve(c, 1)) {
        /* Out of memory: refuse reliable data, drop unreliable data, change nothing else. */
        if (ch != DE_CHANNEL_UNRELIABLE)
            return DE_ERR_OUT_OF_MEMORY;
        c->stats.channel[ch].dropped++;
        return DE_OK;
    }
    m->data = payload_take(c);
    m->serial = c->next[ch]++;
    m->id = (u16)m->serial;
    m->bytes = (u16)bytes;
    m->used = true;
    m->sent = false;
    m->fragmented = false;
    m->application_bytes = bytes;
    m->expires = 0;
    memcpy(m->data, data, bytes);
    c->stats.pending[ch]++;
    return DE_OK;
}
static void acknowledge(de__conn *c, const de__chan_packet *p) {
    if (!p->has_ack)
        return;
    const u64 now = clock_now(c);
    bool sampled = false;
    for (u32 d = 0; d <= 32; ++d) {
        if (d && !(p->ack_bits & (1u << (d - 1))))
            continue;
        const u16 seq = (u16)(p->ack - d);
        sent_packet *s = &c->packets[seq % DE__CHAN_ACK_WINDOW];
        if (!s->valid || s->sequence != seq)
            continue;
        if (s->probe)
            de__mtu_probe_ack(&c->mtu, seq, s->wire_bytes, now);
        else if (s->full_size)
            de__mtu_full_ack(&c->mtu, s->generation);
        for (u32 i = 0; i < s->count; ++i) {
            const reference r = c->refs[(s->refs + i) % c->ref_capacity];
            out_message *m = &c->outgoing[r.channel][r.serial & (c->window - 1u)];
            if (m->used && m->serial == r.serial) {
                m->used = false;
                payload_release(c, &m->data);
                c->stats.pending[r.channel]--;
                c->last_progress_ns = now;
            }
        }
        const u64 elapsed = now >= s->time ? now - s->time : 0;
        // One unambiguous packet-time sample per ack header, newest first. Retransmitted
        // messages use a fresh packet sequence, so the specific send time is still known.
        /* A receiver may send only ACKs after discovery. A delayed size probe
         * must not leave it permanently in congestion's bad-connection mode:
         * ACK-only packets cannot supply subsequent application RTT samples. */
        const bool sample = !s->probe && !sampled && now >= s->time;
        if (sample) {
            de__chan_rtt_sample(&c->rtt, elapsed);
            sampled = true;
        }
        if (!s->probe) {
            de__cc_on_ack(c, s->bytes, sample ? elapsed : 0);
            de__stats_outcome(&c->rates, s->stats_serial, false);
        }
        c->stats.acked++;
        s->valid = false;
    }
}
de_result de__conn_read_payload(de__conn *c, const void *data, u32 bytes) {
    if (!c)
        return DE_ERR_INVALID_ARGUMENT;
    de__chan_packet p;
    if (!de__chan_packet_read(data, bytes, &p)) {
        c->stats.malformed++;
        return DE_ERR_PARSE;
    }
    if (c->protocol_error)
        return DE_ERR_NETWORK;
    /* Validate all fragment metadata before acknowledging or retaining anything. */
    for (u32 i = 0; i < p.count; ++i) {
        const de__chan_message_view *v = &p.messages[i];
        de__fragment_view fragment;
        const bool valid =
            v->fragmented ? de__fragment_read(v->data, v->bytes, c->max_message_bytes, &fragment) &&
                                (u16)(fragment.id + fragment.index) == v->id
                          : v->bytes <= c->max_message_bytes;
        if (!valid) {
            c->stats.malformed++;
            if (v->fragmented && v->bytes >= 4)
                de__fragment_reject(c->fragments, v->channel, de__net_get_u32(v->data),
                                    clock_now(c));
            if (v->channel != DE_CHANNEL_UNRELIABLE)
                c->protocol_error = DE__CHAN_ERROR_FRAGMENT_FORMAT;
            return DE_ERR_PARSE;
        }
    }
    c->stats.packets_in++;
    de__stats_packet_in(&c->rates, clock_now(c), bytes);
    acknowledge(c, &p);
    if (de__chan_sequence_seen(&c->received, p.sequence)) {
        c->stats.duplicate++;
        if (p.count || p.probe)
            c->ack_pending = true;
        return DE_OK;
    }
    // Preflight all reliable storage before acknowledging this packet. Backpressure must
    // never acknowledge a message that has nowhere to live. No partially accepted packet.
    bool keep[DE__CHAN_PACKET_MESSAGES] = {false};
    bool ordered[DE__CHAN_WINDOW] = {false};
    de__chan_sequence_window seen = c->unordered;
    u32 unordered_count = c->count[DE_CHANNEL_RELIABLE_UNORDERED];
    u32 unreliable_count = c->count[DE_CHANNEL_UNRELIABLE], dropped = 0;
    for (u32 i = 0; i < p.count; ++i) {
        const de__chan_message_view *m = &p.messages[i];
        if (m->channel == DE_CHANNEL_RELIABLE_ORDERED) {
            const u16 d = (u16)(m->id - c->ordered_next);
            if (d >= 0x8000u)
                continue; // delivered already
            if (d >= c->window) {
                c->stats.backpressure++;
                return DE_ERR_BUSY;
            }
            const u32 index = m->id & (c->window - 1u);
            keep[i] = !c->incoming[m->channel][index].used && !ordered[index];
            ordered[index] = true;
        } else if (m->channel == DE_CHANNEL_RELIABLE_UNORDERED) {
            if (de__chan_sequence_seen(&seen, m->id))
                continue;
            if (unordered_count == c->window) {
                c->stats.backpressure++;
                return DE_ERR_BUSY;
            }
            de__chan_sequence_mark(&seen, m->id);
            unordered_count++;
            keep[i] = true;
        } else if (unreliable_count < c->window) {
            unreliable_count++;
            keep[i] = true;
        } else {
            dropped++;
        }
    }
    /* Payload storage is part of the preflight. Out of memory refuses reliable data exactly
     * like a full window (not acknowledged, so the peer resends) and drops unreliable data. */
    u32 needed = 0, reliable = 0;
    for (u32 i = 0; i < p.count; ++i)
        if (keep[i]) {
            needed++;
            reliable += p.messages[i].channel != DE_CHANNEL_UNRELIABLE;
        }
    if (!payload_reserve(c, needed)) {
        if (!payload_reserve(c, reliable)) {
            c->stats.backpressure++;
            return DE_ERR_BUSY;
        }
        for (u32 i = 0; i < p.count; ++i)
            if (keep[i] && p.messages[i].channel == DE_CHANNEL_UNRELIABLE) {
                keep[i] = false;
                dropped++;
            }
    }
    for (u32 i = 0; i < p.count; ++i) {
        if (!keep[i])
            continue;
        const de__chan_message_view *v = &p.messages[i];
        const u32 ch = (u32)v->channel;
        const u32 index = ch == DE_CHANNEL_RELIABLE_ORDERED
                              ? v->id & (c->window - 1u)
                              : (c->head[ch] + c->count[ch]) & (c->window - 1u);
        in_message *m = &c->incoming[ch][index];
        m->used = true;
        m->id = v->id;
        m->bytes = (u16)v->bytes;
        m->fragmented = v->fragmented;
        m->data = payload_take(c);
        memcpy(m->data, v->data, v->bytes);
        c->count[ch]++;
    }
    c->unordered = seen;
    c->stats.channel[DE_CHANNEL_UNRELIABLE].dropped += dropped;
    de__chan_sequence_mark(&c->received, p.sequence);
    if (p.count || p.probe)
        c->ack_pending = true;
    return DE_OK;
}
typedef struct delivery {
    de__conn *conn;
    de__chan_message_fn fn;
    void *user;
} delivery;
static void deliver_message(void *user, de_channel ch, const void *data, u32 bytes) {
    delivery *d = user;
    d->fn(d->user, ch, data, bytes);
    d->conn->stats.channel[ch].bytes_in += bytes;
    d->conn->stats.channel[ch].msgs_in++;
    de__stats_channel(&d->conn->rates, clock_now(d->conn), ch, bytes, true, false);
}
void de__chan_receive(de__conn *c, de__chan_message_fn fn, void *user) {
    if (!c || !fn)
        return;
    delivery d = {c, fn, user};
    de__fragment_expire(c->fragments, clock_now(c));
    for (u32 ch = 0; ch < 3 && !c->protocol_error; ++ch) {
        while (c->count[ch]) {
            const u32 index = ch == DE_CHANNEL_RELIABLE_ORDERED
                                  ? c->ordered_next & (c->window - 1u)
                                  : c->head[ch];
            in_message *m = &c->incoming[ch][index];
            if (!m->used || (ch == DE_CHANNEL_RELIABLE_ORDERED && m->id != c->ordered_next))
                break;
            if (m->fragmented) {
                de__fragment_view f;
                if (!de__fragment_read(m->data, m->bytes, c->max_message_bytes, &f) ||
                    (ch == DE_CHANNEL_RELIABLE_ORDERED &&
                     (c->ordered_fragments_left
                          ? f.id != c->ordered_fragment_id || f.index != c->ordered_fragment_index
                          : f.index != 0))) {
                    c->protocol_error = DE__CHAN_ERROR_FRAGMENT_FORMAT;
                    break;
                }
                if (ch == DE_CHANNEL_RELIABLE_ORDERED && !c->ordered_fragments_left) {
                    c->ordered_fragment_id = f.id;
                    c->ordered_fragment_index = 0;
                    c->ordered_fragments_left = f.count;
                }
                const de_result r = de__fragment_push(c->fragments, (de_channel)ch, m->data,
                                                      m->bytes, clock_now(c), deliver_message, &d);
                if (ch != DE_CHANNEL_UNRELIABLE && r != DE_OK) {
                    c->protocol_error = r == DE_ERR_OUT_OF_MEMORY ? DE__CHAN_ERROR_FRAGMENT_POOL
                                                                  : DE__CHAN_ERROR_FRAGMENT_FORMAT;
                    break;
                }
                if (ch == DE_CHANNEL_RELIABLE_ORDERED) {
                    c->ordered_fragments_left--;
                    c->ordered_fragment_index++;
                }
            } else if (ch == DE_CHANNEL_RELIABLE_ORDERED && c->ordered_fragments_left) {
                c->protocol_error = DE__CHAN_ERROR_FRAGMENT_FORMAT;
                break;
            } else
                deliver_message(&d, (de_channel)ch, m->data, m->bytes);
            m->used = false;
            payload_release(c, &m->data);
            c->count[ch]--;
            if (ch == DE_CHANNEL_RELIABLE_ORDERED)
                c->ordered_next++;
            else
                c->head[ch] = (c->head[ch] + 1u) & (c->window - 1u);
        }
    }
}
static void discard_unreliable(de__conn *c, u64 now) {
    u32 dropped[DE__CHAN_WINDOW], count = 0;
    for (u32 i = 0; i < c->window; ++i) {
        if (c->outgoing[0][i].used) {
            out_message *m = &c->outgoing[0][i];
            if (m->fragmented && now < m->expires)
                continue;
            if (m->fragmented) {
                const u32 id = de__net_get_u32(m->data);
                bool seen = false;
                for (u32 j = 0; j < count; ++j)
                    if (dropped[j] == id)
                        seen = true;
                if (!seen) {
                    dropped[count++] = id;
                    c->stats.channel[0].dropped++;
                }
            } else
                c->stats.channel[0].dropped++;
            m->used = false;
            payload_release(c, &m->data);
            c->stats.pending[0]--;
        }
    }
}
static void packet_lost(de__conn *c, sent_packet *p, u64 now) {
    if (!p->valid || p->loss_reported)
        return;
    p->loss_reported = true;
    if (p->probe)
        return; /* failed size experiments are not application congestion */
    if (p->full_size)
        de__mtu_full_loss(&c->mtu, p->generation, now, de__conn_wire_overhead(c));
    c->stats.lost++;
    de__stats_outcome(&c->rates, p->stats_serial, true);
    de__cc_on_loss(c, p->bytes);
}
static de_result write_probe(de__conn *c, u32 wire, u64 now, bool *sent) {
    *sent = false;
    const u32 overhead = de__conn_wire_overhead(c);
    if (wire <= overhead || wire - overhead > de__cc_send_budget(c))
        return DE_OK;
    const u32 bytes = wire - overhead;
    u8 data[DE__CHAN_PACKET_MAX];
    de__chan_packet_probe(data, bytes, c->packet_next, c->received.initialized, c->received.newest,
                          de__chan_ack_bits(&c->received));
    const de_result r = c->desc.send_packet(c->desc.send_user, data, bytes);
    if (r != DE_OK)
        return r;
    sent_packet *p = &c->packets[c->packet_next % DE__CHAN_ACK_WINDOW];
    packet_lost(c, p, now);
    *p = (sent_packet){.time = now,
                       .generation = c->stats.packets_out,
                       .bytes = bytes,
                       .sequence = c->packet_next++,
                       .valid = true,
                       .probe = true,
                       .refs = c->ref_head,
                       .wire_bytes = wire};
    if (c->mtu.candidate == wire)
        de__mtu_probe_sent(&c->mtu, p->sequence, now);
    p->stats_serial = de__stats_packet_out(&c->rates, now, bytes, false);
    de__cc_sent(&c->cc, bytes);
    c->stats.packets_out++;
    c->ack_pending = false;
    *sent = true;
    return DE_OK;
}
de_result de__conn_write_packets(de__conn *c, u64 now) {
    if (!c)
        return DE_ERR_INVALID_ARGUMENT;
    if (c->protocol_error)
        return DE_ERR_NETWORK;
    de__fragment_expire(c->fragments, now);
    u64 timeout = c->rtt.smoothed_ns > UINT64_MAX / 4u ? UINT64_MAX : c->rtt.smoothed_ns * 4u;
    if (timeout < 250000000ull)
        timeout = 250000000ull;
    for (u32 i = 0; i < DE__CHAN_ACK_WINDOW; ++i) {
        sent_packet *p = &c->packets[i];
        if (p->valid && now >= p->time && now - p->time >= timeout)
            packet_lost(c, p, now);
    }
    u32 lost, resolved;
    de__stats_loss(&c->rates, &lost, &resolved);
    const u32 probe =
        c->desc.disable_mtu_discovery
            ? 0
            : de__mtu_probe_due(&c->mtu, now, de__conn_wire_overhead(c), c->rtt.smoothed_ns);
    c->cc.mtu = de__mtu_payload(c);
    de__cc_tick(&c->cc, now, bandwidth(c), c->rtt.smoothed_ns, lost, resolved);
    DE_PROFILE_PLOT("net.bytes_out", de__conn_stats(c).bytes_out_per_sec);
    DE_PROFILE_PLOT("net.rtt_ms", (f64)c->rtt.smoothed_ns / 1000000.0);
    bool probed = false;
    de_result result = probe ? write_probe(c, probe, now, &probed) : DE_OK;
    if (result != DE_OK || (probe && !probed)) {
        /* Reserve credits for the scheduled size experiment instead of letting
         * a stream of tiny messages permanently consume every partial refill. */
        discard_unreliable(c, now);
        return result;
    }
    u32 budget = de__cc_send_budget(c);
    const u64 resend = de__chan_resend_ns(&c->rtt);
    for (u32 packets = probed ? 1u : 0u; packets < TICK_PACKETS && budget >= DE__CHAN_HEADER;
         ++packets) {
        const u32 mtu = de__mtu_payload(c);
        const u32 limit = mtu < DE__CHAN_PACKET_MAX ? mtu : DE__CHAN_PACKET_MAX;
        const u32 capacity = budget < limit ? budget : limit;
        if (capacity < DE__CHAN_HEADER)
            break;
        u8 data[DE__CHAN_PACKET_MAX];
        out_message *selected[DE__CHAN_PACKET_MESSAGES];
        reference picked[DE__CHAN_PACKET_MESSAGES];
        u32 bytes = DE__CHAN_HEADER, count = 0, reliable = 0;
        bool resend_pending = false;
        // Globally stable priority: reliable resends, then new reliable, then unreliable.
        for (u32 phase = 0; phase < 3; ++phase) {
            // Do not let a continuous stream of tiny new messages spend every
            // partial refill while a full-size reliable resend waits forever.
            if (phase && resend_pending && capacity < limit)
                break;
            const u32 first = phase == 2 ? 0 : 1, end = phase == 2 ? 1 : 3;
            for (u32 ch = first; ch < end; ++ch) {
                for (u32 offset = 0; offset < c->window; ++offset) {
                    const u16 id = (u16)(c->next[ch] - c->window + offset);
                    out_message *m = &c->outgoing[ch][id & (c->window - 1u)];
                    if (!m->used || m->id != id || count == DE__CHAN_PACKET_MESSAGES)
                        continue;
                    if (ch == DE_CHANNEL_UNRELIABLE && m->fragmented && now >= m->expires)
                        continue;
                    if (phase == 0 &&
                        (!m->sent || now < m->last_sent || now - m->last_sent < resend))
                        continue;
                    if (phase == 1 && m->sent)
                        continue;
                    /* Out of memory for the acknowledgement ring: the message waits. */
                    if (ch != DE_CHANNEL_UNRELIABLE && !refs_reserve(c, reliable + 1u))
                        continue;
                    const u32 n =
                        m->fragmented
                            ? de__chan_packet_fragment(data + bytes, capacity - bytes,
                                                       (de_channel)ch, id, m->data, m->bytes)
                            : de__chan_packet_message(data + bytes, capacity - bytes,
                                                      (de_channel)ch, id, m->data, m->bytes);
                    if (!n) {
                        if (phase == 0)
                            resend_pending = true;
                        continue;
                    }
                    selected[count] = m;
                    picked[count++] = (reference){m->serial, (u8)ch};
                    reliable += ch != DE_CHANNEL_UNRELIABLE;
                    bytes += n;
                }
            }
        }
        if (!count && (!c->ack_pending || (resend_pending && capacity < limit)))
            break;
        de__chan_packet_header(data, c->packet_next, c->received.initialized, c->received.newest,
                               de__chan_ack_bits(&c->received));
        const u32 wire_overhead = de__conn_wire_overhead(c);
        result = c->desc.send_packet(c->desc.send_user, data, bytes);
        if (result != DE_OK)
            break;
        sent_packet *packet = &c->packets[c->packet_next % DE__CHAN_ACK_WINDOW];
        packet_lost(c, packet, now);
        packet->valid = count != 0; /* ACK-only packets do not solicit an ACK. */
        packet->loss_reported = false;
        packet->sequence = c->packet_next++;
        packet->time = now;
        packet->generation = c->stats.packets_out;
        packet->bytes = bytes;
        packet->probe = false;
        packet->wire_bytes = bytes + wire_overhead;
        packet->full_size = bytes >= limit;
        packet->count = 0;
        packet->refs = c->ref_head;
        packet->stats_serial = de__stats_packet_out(&c->rates, now, bytes, count != 0);
        de__cc_sent(&c->cc, bytes);
        for (u32 i = 0; i < count; ++i) {
            out_message *m = selected[i];
            de__chan_counters *st = &c->stats.channel[picked[i].channel];
            if (m->sent)
                st->resends++;
            else if (m->application_bytes) {
                st->msgs_out++;
                st->bytes_out += m->application_bytes;
            }
            if (m->sent || m->application_bytes)
                de__stats_channel(&c->rates, now, (de_channel)picked[i].channel,
                                  m->application_bytes, false, m->sent);
            m->sent = true;
            m->last_sent = now;
            if (picked[i].channel == DE_CHANNEL_UNRELIABLE) {
                m->used = false;
                payload_release(c, &m->data);
                c->stats.pending[0]--;
            } else {
                c->refs[c->ref_head++ % c->ref_capacity] = picked[i];
                packet->count++;
            }
        }
        c->stats.packets_out++;
        c->ack_pending = false;
        budget = de__cc_send_budget(c);
    }
    // Unreliable traffic gets this tick only; it cannot accumulate behind reliable work.
    discard_unreliable(c, now);
    return result;
}
de__chan_stats de__chan_get_stats(const de__conn *c) {
    if (!c)
        return (de__chan_stats){0};
    de__chan_stats stats = c->stats;
    stats.rtt_ns = c->rtt.smoothed_ns;
    stats.jitter_ns = c->rtt.variance_ns;
    return stats;
}

de__cc_state *de__conn_cc(de__conn *c) {
    return c ? &c->cc : NULL;
}
const de__cc_state *de__conn_cc_view(const de__conn *c) {
    return c ? &c->cc : NULL;
}
de_peer_stats de__conn_stats(const de__conn *c) {
    return c ? de__stats_peer(&c->rates, clock_now(c), c->rtt.smoothed_ns, c->rtt.variance_ns)
             : (de_peer_stats){0};
}
bool de__conn_channel_stats(const de__conn *c, de_channel ch, de__channel_rates *out) {
    if (out)
        *out = (de__channel_rates){0};
    if (!c || !out || (u32)ch > 2u)
        return false;
    *out = de__stats_rates(&c->rates, clock_now(c), ch);
    return true;
}

static de_result send_fragmented(de__conn *c, de_channel ch, const void *data, u32 bytes) {
    _Static_assert(DE__CHAN_MESSAGE_MAX >= DE__FRAGMENT_HEADER + DE__FRAGMENT_SLICE,
                   "a stable fragment must fit the fallback MTU");
    const u32 count = (bytes + DE__FRAGMENT_SLICE - 1u) / DE__FRAGMENT_SLICE;
    if (count > c->window)
        return DE_ERR_INVALID_ARGUMENT;
    /* All-or-nothing admission: never consume IDs or queue a partial reliable message. */
    for (u32 i = 0; i < count; ++i) {
        if (c->outgoing[ch][(c->next[ch] + i) & (c->window - 1u)].used) {
            if (ch != DE_CHANNEL_UNRELIABLE)
                return DE_ERR_BUSY;
            c->stats.channel[ch].dropped++;
            return DE_OK;
        }
    }
    if (!payload_reserve(c, count)) {
        if (ch != DE_CHANNEL_UNRELIABLE)
            return DE_ERR_OUT_OF_MEMORY;
        c->stats.channel[ch].dropped++;
        return DE_OK;
    }
    const u32 logical_id = c->next[ch];
    const u64 now = clock_now(c);
    const u64 expiry =
        UINT64_MAX - now < DE__FRAGMENT_TIMEOUT_NS ? UINT64_MAX : now + DE__FRAGMENT_TIMEOUT_NS;
    for (u32 i = 0; i < count; ++i) {
        out_message *m = &c->outgoing[ch][c->next[ch] & (c->window - 1u)];
        m->data = payload_take(c);
        m->bytes =
            (u16)de__fragment_write(m->data, DE__CHAN_MESSAGE_MAX, logical_id, (u16)i, data, bytes);
        m->serial = c->next[ch]++;
        m->id = (u16)m->serial;
        m->used = true;
        m->sent = false;
        m->fragmented = true;
        m->application_bytes = i == 0 ? bytes : 0;
        m->expires = expiry;
        c->stats.pending[ch]++;
    }
    return DE_OK;
}
void de__chan_wire_overhead(de__conn *c, u32 (*overhead)(void *), void *user) {
    if (c) {
        c->wire_overhead = overhead;
        c->wire_user = user;
    }
}
u32 de__conn_wire_overhead(const de__conn *c) {
    return c && c->wire_overhead ? c->wire_overhead(c->wire_user) : 0;
}
const de__mtu_state *de__conn_mtu_view(const de__conn *c) {
    return c && !c->desc.disable_mtu_discovery ? &c->mtu : NULL;
}
de__fragment_stats de__chan_fragment_stats(const de__conn *c) {
    return de__fragment_get_stats(c ? c->fragments : NULL);
}
u8 de__chan_protocol_error(const de__conn *c) {
    return c ? c->protocol_error : 0;
}
bool de__chan_drain_done(const de__conn *c, u64 closed_ns, u64 now, u64 linger_ns) {
    if (!c)
        return true;
    if (c->stats.pending[DE_CHANNEL_RELIABLE_ORDERED] == 0 &&
        c->stats.pending[DE_CHANNEL_RELIABLE_UNORDERED] == 0)
        return true;
    /* A fixed deadline cuts off a peer that is still draining a backlog under load. Wait while
     * acks keep releasing reliable messages; stop after linger_ns without progress, and never
     * wait longer than DE__CHAN_DRAIN_CAP lingers in total. */
    const u64 progress = c->last_progress_ns > closed_ns ? c->last_progress_ns : closed_ns;
    if (now < progress)
        return false; /* the close (or an ack) is newer than the caller's clock read */
    return now - progress >= linger_ns || now - closed_ns >= linger_ns * DE__CHAN_DRAIN_CAP;
}
