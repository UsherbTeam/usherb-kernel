/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by net.c. One CPU, no blocking on the wire and no user pointers
   retained across calls. Client unicast over the NIC (MTU 1500) and
   guest-local TCP/UDP. No incoming TCP network servers or fragments. */
#include "arch.h"

enum {
    FINISHED = 256,
    CLIENTS = 128, ARP_SLOTS = 128, BUFSIZE = 65536, DATAGRAM = 1472, QUEUE = 16,
    STREAM = 1, DGRAM = 2,
    IDLE, RESOLVING, SYN_SENT, ESTABLISHED, FAILED, LISTEN_LOCAL, CONNECTED_LOCAL,
    LOCAL_BACKLOG = 32,
    IN = 1, OUT = 4, ERR = 8, HUP = 16, RDHUP = 8192
};

/* Linux v6.12 include/uapi/linux/in.h. One physical link, no IP
   fragmentation in the guest. Route feedback is local to a UDP peer. */
enum {
    MTU_DONT, MTU_WANT, MTU_DO, MTU_PROBE, MTU_INTERFACE, MTU_OMIT,
    LINK_MTU = DATAGRAM + IP + 8
};

struct ring {
    unsigned head, size;
    byte data[BUFSIZE];
};

struct datagram {
    byte ip[4];
    unsigned port, length;
    byte data[DATAGRAM], df;
};
struct packets {
    unsigned head, size;
    struct datagram q[QUEUE];
};

struct client {
    unsigned type, phase, port, remote, netns, mtu_mode;
    unsigned profile; /* loopback domain, independent of external routing */
    int priority;
    struct peer peer;
    int error, bound_ip, detached, rd, wr;
    unsigned long until;
    long timeout[2]; /* receive, send */
    struct inet_linger linger;
    unsigned long closing;
    union {
        struct {
            struct packets in, out;
            struct inet_report errors[QUEUE];
            unsigned recverr, first_error, nerrors, path_mtu, bound_port;
            unsigned long mtu_until;
            byte loop_ip[4]; /* only an explicit 127/8 source bind */
            unsigned long readable;
        } udp;
        struct {
            /* output contains the unacknowledged prefix and then unsent
               bytes. FIN consumes a sequence number but no buffer space. */
            struct ring input, output;
            byte ahead[BUFSIZE]; /* out-of-order bytes indexed like input */
            uint32_t una, next, end, window_seq;
            unsigned buffered, probes, rcvbuf, sndbuf, nodelay;
            unsigned flight, mss, window, congestion, advertised, tries, duplicates;
            int sent_fin, ack_fin, got_fin, pending_fin;
            unsigned long retry, progress, last_rx, last_probe;
            unsigned long sample_start;
            uint32_t sample_end;
            unsigned sampling, srtt, rttvar, total_retrans;
            unsigned keepalive, keepidle, keepintvl, keepcnt, unanswered, user_timeout;
            /* Local transport never shares packet state with a NIC. */
            byte loop_ip[4];
            unsigned partner, accepted, reuse, head, pending, backlog;
            unsigned queue[LOCAL_BACKLOG];
            unsigned long readable, writable;
        } tcp;
    };
};

struct neighbor {
    uint32_t ip;
    unsigned attempts;
    int failed;
    unsigned long expires;
    byte hw[6];
};

/* Only enough information to re-ACK a retransmitted FIN. Neither
   direction needs its payload buffers after both FINs have been ACKed. */
struct finished {
    struct peer peer;
    unsigned remote, port, df;
    uint32_t seq, ack;
    unsigned long until;
};

struct inet_pool {
    struct finished closed[FINISHED];
    struct client slots[CLIENTS];
    struct neighbor arp[ARP_SLOTS];
};
_Static_assert(sizeof(struct inet_pool) <= (NATIVE_NET_SIZE_MIB * (1UL << 20)), "IPv4 reserve");
#ifdef USHERB_INET_HOST_TEST
static struct inet_pool unit_pool;
static struct inet_pool *const pool = &unit_pool;
#else
static struct inet_pool *const pool = (void *)(NATIVE_NET_MIB * (1UL << 20));
#endif
static unsigned clients, retired;

static unsigned smaller(unsigned a, unsigned b) { return a < b ? a : b; }

static struct client *client(int id)
{
    if ((unsigned)id >= CLIENTS) return NULL;
    struct client *s = &pool->slots[id];
    return s->type && !s->detached ? s : NULL;
}

static void release_client(struct client *s)
{
    s->type = 0;
    --clients;
}

static void broken(struct client *s, int error)
{
    if (s->detached) {
        release_client(s);
        return;
    }
    s->error = error;
    if (s->type == STREAM) s->phase = FAILED;
    else s->udp.out.size = 0;
}

static const byte loop_source[4] = {127,0,0,1};

static int udp_local(const struct client *s)
{
    return s->type == DGRAM && (s->udp.loop_ip[0] ||
           (s->phase == ESTABLISHED && s->peer.ip[0] == 127));
}

static void inet_invalidate(void)
{
    inet_was_online = 0;
    reset_acquisition(0);
    memset(pool->arp, 0, sizeof pool->arp);
    memset(pool->closed, 0, sizeof pool->closed);
    retired = 0;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *s = &pool->slots[i];
        if (s->type && s->phase != FAILED && s->phase != LISTEN_LOCAL &&
            s->phase != CONNECTED_LOCAL && !udp_local(s) &&
            (s->phase != IDLE || (s->type == DGRAM && s->udp.out.size)))
            broken(s, 101); /* ENETUNREACH */
    }
}

/* The synchronous kernel client uses a different ephemeral range and
   skips explicit binds, so packets can never be delivered to both APIs. */
static int port_busy(unsigned type, unsigned port, int reuse, unsigned netns)
{
    for (unsigned i = 0; i < CLIENTS; ++i) {
        const struct client *s = &pool->slots[i];
        if (s->netns != netns) continue;
        if (reuse && s->type == STREAM && s->tcp.accepted && s->tcp.reuse) continue;
        if (s->type && (!type || s->type == type) && s->port == port) return 1;
    }
    if (!netns && (!type || type == STREAM)) {
        for (unsigned i = 0; i < FINISHED; ++i) {
            const struct finished *t = &pool->closed[i];
            if (t->port == port && net_millis() < t->until) return 1;
        }
    }
    return 0;
}

static int port_used(unsigned type, unsigned port)
{
    return port_busy(type, port, 0, 0);
}

static unsigned ephemeral(unsigned type, unsigned netns)
{
    for (unsigned i = 0; i <= CLIENTS; ++i) {
        unsigned port = 32768 + (++port_counter & 16383u);
        if (!port_busy(type, port, 0, netns)) return port;
    }
    return 0;
}

static int reachable(const byte *ip)
{
    if (!online || lease_expired() || !ip) return 0;
    uint32_t dest = read32(ip), self = read32(local);
    return unicast(dest) && dest != self && dest != (self & mask) &&
           dest != (self | ~mask);
}

/* Resolve a next hop once for all flows. A reply is accepted only for an
   outstanding request, after receive_frame verified the target and SHA. */
static void learn(void)
{
    const byte *a = rx + ETH;
    if (memcmp(rx, mac, 6) || (a[8] & 1) || (!read32(a + 8) && !read16(a + 12))) return;
    for (unsigned i = 0; i < ARP_SLOTS; ++i) {
        struct neighbor *n = &pool->arp[i];
        if (n->ip != read32(a + 14) || !n->attempts) continue;
        memcpy(n->hw, a + 8, 6);
        n->attempts = 0;
        n->expires = net_millis() + 60000;
        break;
    }
}

static int resolve_peer(struct peer *to, unsigned long now)
{
    uint32_t dest = read32(to->ip);
    uint32_t hop = ((dest ^ read32(local)) & mask) ? read32(router) : dest;
    struct neighbor *n = NULL, *empty = NULL;
    for (unsigned i = 0; i < ARP_SLOTS; ++i) {
        struct neighbor *p = &pool->arp[i];
        if (p->ip == hop) { n = p; break; }
        /* A cancelled connection may leave a pending lookup behind. */
        if (!p->ip || ((!p->attempts || now > p->expires + 5000) &&
                       (!empty || p->expires < empty->expires))) empty = p;
    }
    if (!n) {
        if (!empty) return -105; /* ENOBUFS */
        n = empty;
        *n = (struct neighbor){.ip = hop};
    }
    if (now < n->expires) {
        if (n->attempts) return -11;
        if (n->failed) return -113;
        memcpy(to->mac, n->hw, 6);
        return 0;
    }
    if (n->attempts >= 4) {
        /* Report the same failure to all flows waiting on the router. */
        n->attempts = 0;
        n->failed = 1;
        n->expires = now + 1000;
        return -113; /* EHOSTUNREACH */
    }
    byte address[4];
    put32(address, hop);
    ++n->attempts;
    n->failed = 0;
    n->expires = now + 500;
    if (arp(address, NULL)) return -101;
    return -11;
}

static void ring_copy(struct ring *r, unsigned offset, void *data, unsigned len, int write)
{
    unsigned at = (r->head + offset) % BUFSIZE;
    unsigned first = smaller(len, BUFSIZE - at);
    if (!len) return;
    if (write) {
        memcpy(r->data + at, data, first);
        if (len > first) memcpy(r->data, (byte *)data + first, len - first);
    } else {
        memcpy(data, r->data + at, first);
        if (len > first) memcpy((byte *)data + first, r->data, len - first);
    }
}

static void discard(struct ring *r, unsigned n)
{
    r->head = (r->head + n) % BUFSIZE;
    r->size -= n;
}

static unsigned receive_window(const struct client *s)
{
    unsigned limit = s->tcp.rcvbuf ? s->tcp.rcvbuf : BUFSIZE;
    return s->tcp.input.size >= limit ? 0 : smaller(65535, limit - s->tcp.input.size);
}

static uint32_t next_seq(const struct client *s)
{
    return s->tcp.una + s->tcp.flight + (s->tcp.sent_fin && !s->tcp.ack_fin);
}

static int tcp_df(const struct client *s)
{
    return s->mtu_mode == MTU_DO || s->mtu_mode == MTU_WANT;
}

static void retire(struct client *s, unsigned long now)
{
    struct finished *t = &pool->closed[retired++ % FINISHED];
    *t = (struct finished){ .peer = s->peer, .remote = s->remote, .port = s->port, .df = tcp_df(s),
                            .seq = s->tcp.una, .ack = s->tcp.next, .until = now + 2000 };
    release_client(s);
}

static byte *tcp_header(const struct peer *peer, unsigned port, unsigned remote,
                        uint32_t seq, uint32_t ack, unsigned flags,
                        unsigned window, unsigned length, int df)
{
    unsigned h = flags & SYN ? 24 : 20;
    byte *p = ip_frame(peer, TCP, h + length, df);
    put16(p, port); put16(p + 2, remote);
    put32(p + 4, seq); put32(p + 8, ack);
    p[12] = (h / 4) << 4; p[13] = flags;
    put16(p + 14, window);
    put32(p + 16, 0);
    if (flags & SYN) { p[20] = 2; p[21] = 4; put16(p + 22, MSS); }
    return p;
}

static int transmit_tcp(byte *p, unsigned total)
{
    put16(p + 16, checksum(p, total, pseudo(tx + ETH, total)));
    return transmit(ETH + IP + total);
}

static void repeated_fin(const byte *ip, const byte *p, unsigned length)
{
    if ((p[13] & (FIN | ACK | SYN | RST)) != (FIN | ACK)) return;
    unsigned h = (p[12] >> 4) * 4;
    if (h < 20 || h > length) return;
    for (unsigned i = 0; i < FINISHED; ++i) {
        const struct finished *t = &pool->closed[i];
        if (!t->port || t->port != read16(p + 2) || t->remote != read16(p) ||
            memcmp(t->peer.ip, ip, 4) || t->ack != read32(p + 4) + length - h + 1 ||
            net_millis() >= t->until) continue;
        byte *reply = tcp_header(&t->peer, t->port, t->remote, t->seq, t->ack, ACK, 0, 0, t->df);
        transmit_tcp(reply, 20);
        return;
    }
}

static int emit_tcp(struct client *s, uint32_t seq, unsigned flags,
                    unsigned offset, unsigned length)
{
    unsigned h = flags & SYN ? 24 : 20;
    if (length > MSS + 20 - h || offset > s->tcp.output.size ||
        length > s->tcp.output.size - offset) return -1;
    s->tcp.advertised = receive_window(s);
    byte *p = tcp_header(&s->peer, s->port, s->remote, seq, s->tcp.next,
                         flags, s->tcp.advertised, length, tcp_df(s));
    ring_copy(&s->tcp.output, offset, p + h, length, 0);
    if (transmit_tcp(p, h + length)) { broken(s, 101); return -1; }
    return 0;
}

static void acknowledge(struct client *s)
{
    emit_tcp(s, next_seq(s), ACK, 0, 0);
}

/* Measure one outstanding data segment at a time. Discard ambiguous
   samples on retransmission (Karn). Keep the existing retransmission
   timer policy independent of TCP_INFO's microsecond estimator. */
static void sample_ack(struct client *s, uint32_t ack)
{
    if (!s->tcp.sampling || (int32_t)(ack - s->tcp.sample_end) < 0) return;
    s->tcp.sampling = 0;
    unsigned long elapsed = net_millis() - s->tcp.sample_start;
    if (elapsed > 120000) return;
    unsigned usec = elapsed ? elapsed * 1000 : 1;
    unsigned mean = s->tcp.srtt;
    if (!mean) {
        s->tcp.srtt = usec;
        s->tcp.rttvar = usec / 2;
    } else {
        unsigned delta = mean > usec ? mean - usec : usec - mean;
        s->tcp.rttvar = (3 * s->tcp.rttvar + delta) / 4;
        s->tcp.srtt = (7 * mean + usec) / 8;
    }
}

static void arm(struct client *s, unsigned long now)
{
    unsigned delay = s->tcp.probes ? s->tcp.probes : s->tcp.tries;
    s->tcp.retry = now + (500UL << smaller(delay, 3));
}

/* Keepalive sends an empty ACK one byte before SND.UNA. An ordinary
   ACK from the peer resets the probe count without consuming stream data.
   TCP_USER_TIMEOUT overrides the probe count only after the first probe. */
static void keepalive(struct client *s, unsigned long now)
{
    unsigned long idle = now - s->tcp.last_rx;
    if (idle < s->tcp.keepidle * 1000UL) return;
    if (s->tcp.unanswered && now - s->tcp.last_probe < s->tcp.keepintvl * 1000UL) return;
    if (s->tcp.user_timeout ? (s->tcp.unanswered && idle >= s->tcp.user_timeout) :
                              s->tcp.unanswered >= s->tcp.keepcnt) {
        broken(s, 110);
        return;
    }
    s->tcp.last_probe = now;
    ++s->tcp.unanswered;
    emit_tcp(s, s->tcp.una - 1, ACK, 0, 0);
}

/* One timer for the oldest unacknowledged sequence. Do not extend it
   just because the application appended more data or a duplicate ACK
   arrived. Limit the number of frames emitted for each scheduling turn. */
static void drive_tcp(struct client *s, unsigned long now)
{
    if (s->phase == RESOLVING) {
        int result = resolve_peer(&s->peer, now);
        if (result == -11) return;
        if (result < 0) { broken(s, -result); return; }
        s->phase = SYN_SENT;
        arm(s, now);
        emit_tcp(s, s->tcp.una, SYN, 0, 0);
        return;
    }
    if (s->phase != SYN_SENT && s->phase != ESTABLISHED) return;
    struct ring *q = &s->tcp.output;
    if (s->phase == ESTABLISHED) {
        /* Only forward ACK progress restarts the deadline, including
           when data cannot be transmitted due to a closed peer window. */
        if (q->size && s->tcp.user_timeout && now - s->tcp.progress >= s->tcp.user_timeout) {
            broken(s, 110);
            return;
        }
        if (!q->size && !s->wr && !s->tcp.got_fin && s->tcp.keepalive) {
            keepalive(s, now);
            return;
        }
    }
    if (s->phase == ESTABLISHED && !s->tcp.window) {
        /* A peer can legitimately stop reading for a long time. Probe
           with a byte at SND.UNA, remembering it in case the peer accepts
           it. Back off independently from the count of unanswered probes. */
        if (!q->size && (!s->wr || s->tcp.ack_fin)) return;
        if (!s->tcp.retry) arm(s, now);
        if (now < s->tcp.retry) return;
        if (++s->tcp.tries > 6 && !(q->size && s->tcp.user_timeout)) {
            broken(s, 110);
            return;
        }
        if (s->tcp.probes < 3) ++s->tcp.probes;
        arm(s, now);
        if (q->size) {
            s->tcp.sampling = 0;
            if (emit_tcp(s, s->tcp.una, ACK | PSH, 0, 1)) return;
            if (!s->tcp.flight) s->tcp.flight = 1;
        } else if (s->tcp.sent_fin) emit_tcp(s, s->tcp.una, FIN | ACK, 0, 0);
        else emit_tcp(s, s->tcp.una - 1, ACK, 0, 0);
        return;
    }
    if (s->tcp.retry && now >= s->tcp.retry) {
        if (++s->tcp.tries > 6 && !(q->size && s->tcp.user_timeout)) {
            broken(s, 110);
            return;
        }
        arm(s, now);
        s->tcp.sampling = 0;
        ++s->tcp.total_retrans;
        if (s->phase == SYN_SENT) emit_tcp(s, s->tcp.una, SYN, 0, 0);
        else if (s->tcp.flight) {
            s->tcp.congestion = s->tcp.mss;
            unsigned n = smaller(s->tcp.flight, s->tcp.mss);
            emit_tcp(s, s->tcp.una, ACK | PSH, 0, smaller(n, s->tcp.window));
        } else if (s->tcp.sent_fin) emit_tcp(s, s->tcp.una, FIN | ACK, 0, 0);
        return;
    }
    if (s->phase != ESTABLISHED || s->tcp.sent_fin) return;
    if (q->size == s->tcp.flight && !s->wr) return;
    unsigned limit = smaller(s->tcp.window, s->tcp.congestion);
    for (unsigned i = 0; i < 8 && s->tcp.flight < limit; ++i) {
        unsigned off = s->tcp.flight;
        unsigned n = smaller(smaller(q->size - off, limit - off), s->tcp.mss);
        if (!n) {
            if (s->wr) {
                if (emit_tcp(s, next_seq(s), FIN | ACK, 0, 0)) return;
                s->tcp.sent_fin = 1;
                if (!s->tcp.retry) arm(s, now);
            }
            return;
        }
        /* Coalesce a short tail behind outstanding data only if the
           caller requested Nagle. Drain it on the next ACK or shutdown. */
        if (!s->tcp.nodelay && off && n < s->tcp.mss && !s->wr) return;
        if (emit_tcp(s, next_seq(s), ACK | PSH, off, n)) return;
        s->tcp.flight += n;
        if (!off && !s->tcp.tries) {
            s->tcp.sample_start = now;
            s->tcp.sample_end = s->tcp.una + n;
            s->tcp.sampling = 1;
        }
        if (!s->tcp.retry) arm(s, now);
    }
}

/* Parse only the MSS option we negotiated. Unknown options have a length,
   NOP and end-of-list do not. No window scaling without mutual agreement. */
static unsigned peer_mss(const byte *p, unsigned header)
{
    unsigned mss = 536; /* RFC 9293 IPv4 default */
    for (unsigned i = 20; i < header;) {
        unsigned kind = p[i++];
        if (!kind) break;
        if (kind == 1) continue;
        if (i == header || p[i] < 2 || p[i] - 1u > header - i) return 0;
        if (kind == 2) {
            if (p[i] != 4 || !read16(p + i + 1)) return 0;
            mss = smaller(MSS, read16(p + i + 1));
        }
        i += p[i] - 1;
    }
    return mss;
}

static void advance_ack(struct client *s, uint32_t seq, uint32_t ack, unsigned window)
{
    uint32_t n = ack - s->tcp.una;
    if ((int32_t)n < 0) return;
    /* A segment filling a previous hole may carry an older window.
       ACK is already bounded by SND.UNA and SND.NXT at this point. */
    if ((int32_t)(seq - s->tcp.window_seq) >= 0) {
        if (!window) s->tcp.tries = 0;
        else if (!s->tcp.window) {
            if (!s->tcp.flight && !s->tcp.sent_fin) s->tcp.retry = 0;
            else if (s->tcp.probes) s->tcp.retry = net_millis();
            s->tcp.probes = s->tcp.tries = 0;
        }
        s->tcp.window_seq = seq;
        s->tcp.window = window;
    }
    if (!n) return;
    sample_ack(s, ack);
    s->tcp.probes = 0;
    unsigned bytes = smaller(n, s->tcp.flight);
    discard(&s->tcp.output, bytes);
    s->tcp.flight -= bytes;
    if (n > bytes) s->tcp.ack_fin = 1;
    s->tcp.una = ack;
    s->tcp.progress = net_millis();
    s->tcp.duplicates = s->tcp.tries = 0;
    s->tcp.congestion = smaller(65535, s->tcp.congestion + smaller(bytes, s->tcp.mss));
    if (s->tcp.flight || (s->tcp.sent_fin && !s->tcp.ack_fin)) arm(s, net_millis());
    else s->tcp.retry = 0;
}

/* Data not yet cumulatively ACKed occupies the free tail of the same ring.
   Reading older data moves head and size in opposite directions, preserving
   the absolute positions of all pending bytes, even through wraparound. */
static void reassemble(struct client *s, unsigned offset, const byte *data,
                       unsigned n, int fin)
{
    struct ring *q = &s->tcp.input;
    unsigned window = receive_window(s);
    if (fin && offset + n < window && !s->tcp.pending_fin) {
        s->tcp.end = s->tcp.next + offset + n;
        s->tcp.pending_fin = 1;
    }
    n = smaller(n, window - offset);
    /* In-order segments are the usual case. Only pay for the per-byte
       gap map when data or a FIN has actually arrived out of order. */
    if (!offset && !s->tcp.buffered && !s->tcp.pending_fin) {
        if (!s->rd) {
            ring_copy(q, q->size, (void *)data, n, 1);
            q->size += n;
        }
        s->tcp.next += n;
        return;
    }
    for (unsigned i = 0; i < n; ++i) {
        unsigned j = (q->head + q->size + offset + i) % BUFSIZE;
        if (!s->tcp.ahead[j]) {
            q->data[j] = data[i];
            s->tcp.ahead[j] = 1;
            ++s->tcp.buffered;
        }
    }
    while (q->size < BUFSIZE) {
        if (s->tcp.pending_fin && s->tcp.next == s->tcp.end) {
            s->tcp.got_fin = 1;
            ++s->tcp.next;
            break;
        }
        unsigned j = (q->head + q->size) % BUFSIZE;
        if (!s->tcp.ahead[j]) break;
        s->tcp.ahead[j] = 0;
        --s->tcp.buffered;
        ++q->size;
        ++s->tcp.next;
    }
    if (s->rd) discard(q, q->size);
}

static void tcp_input(struct client *s, const byte *p, unsigned len)
{
    unsigned h = (p[12] >> 4) * 4;
    if (h < 20 || h > len) return;
    unsigned flags = p[13], window = read16(p + 14);
    uint32_t seq = read32(p + 4), ack = read32(p + 8);
    if (s->phase == SYN_SENT) {
        if (!(flags & ACK) || ack != s->tcp.una + 1) return;
        if (flags & RST) { broken(s, 111); return; } /* ECONNREFUSED */
        if (!(flags & SYN) || (flags & FIN)) return;
        unsigned mss = peer_mss(p, h);
        if (!mss) return;
        s->tcp.mss = mss;
        s->tcp.congestion = smaller(10 * mss, 14600);
        s->tcp.next = seq + 1;
        s->tcp.window_seq = seq;
        s->tcp.una = ack;
        s->tcp.window = window;
        s->tcp.tries = 0;
        s->tcp.retry = 0;
        s->phase = ESTABLISHED;
        s->tcp.last_rx = net_millis();
        if (len > h) reassemble(s, 0, p + h, len - h, 0);
        acknowledge(s);
        return;
    }
    if (s->phase != ESTABLISHED) return;
    if (flags & RST) {
        if (seq == s->tcp.next) broken(s, 104); /* ECONNRESET */
        else if (seq - s->tcp.next < receive_window(s)) acknowledge(s);
        return;
    }
    if (flags & SYN) { acknowledge(s); return; } /* including lost final ACK */
    if (!(flags & ACK)) return;
    unsigned n = len - h;
    uint32_t off = seq - s->tcp.next;
    if ((int32_t)off < 0) {
        uint32_t skip = s->tcp.next - seq;
        if (skip > n || (skip == n && !(flags & FIN))) {
            acknowledge(s);
            return;
        }
        h += skip;
        n -= skip;
        off = 0;
    }
    if ((off && off >= receive_window(s)) || (int32_t)(ack - next_seq(s)) > 0) {
        acknowledge(s);
        return;
    }
    /* A gap in a run of data can be repaired before the timeout. */
    if (!n && !off && !(flags & FIN) && s->tcp.flight > s->tcp.mss &&
        ack == s->tcp.una && window && s->tcp.window == window &&
        ++s->tcp.duplicates == 3) s->tcp.retry = net_millis() + 1;
    if ((int32_t)(ack - s->tcp.una) >= 0) {
        s->tcp.last_rx = net_millis();
        s->tcp.unanswered = 0;
    }
    advance_ack(s, seq, ack, window);
    if (n || (flags & FIN)) {
        if (!s->tcp.got_fin) reassemble(s, off, p + h, n, flags & FIN);
        acknowledge(s);
    }
}

static struct datagram *enqueue(struct packets *q)
{
    if (q->size >= QUEUE) return NULL;
    return &q->q[(q->head + q->size++) % QUEUE];
}

static void pop_packet(struct packets *q)
{
    q->head = (q->head + 1) % QUEUE;
    --q->size;
}

static void drive_udp(struct client *s, unsigned long now)
{
    struct packets *q = &s->udp.out;
    for (unsigned i = 0; i < 4 && q->size; ++i) {
        struct datagram *d = &q->q[q->head];
        struct peer to;
        memcpy(to.ip, d->ip, 4);
        int result = resolve_peer(&to, now);
        if (result == -11) return;
        if (result < 0) { broken(s, -result); return; }
        unsigned length = 8 + d->length;
        byte *p = ip_frame(&to, UDP, length, d->df);
        put16(p, s->port); put16(p + 2, d->port);
        put16(p + 4, length); put16(p + 6, 0);
        memcpy(p + 8, d->data, d->length);
        unsigned check = checksum(p, length, pseudo(tx + ETH, length));
        put16(p + 6, check ? check : 0xffff);
        if (transmit(ETH + IP + length)) { broken(s, 101); return; }
        pop_packet(q);
    }
}

/* All local ports are exclusive within their protocol. A connected UDP
   socket has the same peer filtering as a TCP socket. */
static struct client *find_client(unsigned type, unsigned port,
                                  const byte *ip, unsigned remote)
{
    if (!port || !remote) return NULL;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *s = &pool->slots[i];
        if (s->netns || s->type != type || s->port != port || s->phase == LISTEN_LOCAL ||
            s->phase == CONNECTED_LOCAL || udp_local(s) ||
            (type == STREAM && s->tcp.loop_ip[0])) continue;
        if (s->remote && s->remote != remote) return NULL;
        if ((s->remote || (type == DGRAM && s->phase == ESTABLISHED)) &&
            memcmp(ip, s->peer.ip, 4)) return NULL;
        return s;
    }
    return NULL;
}

static unsigned path_mtu(const struct client *s)
{
    if (s->type == DGRAM && s->mtu_mode < MTU_PROBE && s->udp.path_mtu &&
        net_millis() < s->udp.mtu_until) return s->udp.path_mtu;
    return LINK_MTU;
}

int inet_ip_mtu(int id, int name, int set, int value)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (name == 14 && !set) /* IP_MTU */
        return s->remote || (s->type == DGRAM && s->phase == ESTABLISHED) ?
               (int)path_mtu(s) : -107;
    if (name != 10) return -92;
    if (!set) return (int)s->mtu_mode;
    if ((unsigned)value > MTU_OMIT) return -22;
    s->mtu_mode = value;
    return 0;
}

/* ICMP destination unreachable: only act on a matching connected flow.
   For TCP, only reject a pending SYN with its exact quoted sequence. */
static void unreachable(const byte *p, unsigned len, const byte *offender)
{
    if (len < 8 + IP + 8 || p[0] != 3 || checksum(p, len, 0)) return;
    const byte *ip = p + 8;
    if (ip[0] != 0x45 || memcmp(ip + 12, local, 4) ||
        checksum(ip, IP, 0) || (read16(ip + 6) & 0x3fff)) return;
    if (ip[9] != TCP && ip[9] != UDP) return;
    const byte *q = ip + IP;
    struct client *s = find_client(ip[9] == TCP ? STREAM : DGRAM,
                                   read16(q), ip + 16, read16(q + 2));
    if (!s || s->detached) return;
    if (s->type == STREAM && (s->phase != SYN_SENT || read32(q + 4) != s->tcp.una)) return;
    int err = p[1] == 3 ? 111 : p[1] == 0 ? 101 : p[1] == 1 ? 113 : p[1] == 4 ? 90 : 0;
    if (!err) return;
    if (p[1] == 4) {
        if (s->mtu_mode == MTU_INTERFACE || s->mtu_mode == MTU_OMIT) return;
        /* A connected peer can lower only its own cached MTU. Never
           increase the link limit or update unrelated or loopback flows. */
        if (s->type == DGRAM && s->remote && (read16(ip + 6) & 0x4000)) {
            unsigned mtu = read16(p + 6), original = read16(ip + 2);
            if (mtu >= 68 && mtu < original && original <= LINK_MTU &&
                (!s->udp.path_mtu || net_millis() >= s->udp.mtu_until || mtu < s->udp.path_mtu)) {
                s->udp.path_mtu = mtu;
                s->udp.mtu_until = net_millis() + 600000;
            }
        }
    }
    if (s->type == DGRAM && s->udp.recverr) {
        if (s->udp.nerrors < QUEUE) {
            unsigned k = (s->udp.first_error + s->udp.nerrors++) % QUEUE;
            struct inet_report *r = &s->udp.errors[k];
            r->error = err;
            r->code = p[1];
            r->mtu = p[1] == 4 ? read16(p + 6) : 0;
            r->port = read16(q + 2);
            memcpy(r->destination, ip + 16, 4);
            memcpy(r->offender, offender, 4);
        }
        s->error = err;
    } else if (s->remote) broken(s, err);
}

static void inet_input(unsigned n)
{
    if (n < ETH || memcmp(rx, mac, 6)) return;
    unsigned ether = read16(rx + 12);
    if (ether == 0x0806 && n >= ETH + 28) { learn(); return; }
    if (ether != 0x0800 || n < ETH + IP) return;
    const byte *ip = rx + ETH;
    unsigned h = (ip[0] & 15) * 4, total = read16(ip + 2);
    if ((ip[0] >> 4) != 4 || h < IP || total > n - ETH || total > 1500 ||
        total < h || !ip[8] || (read16(ip + 6) & 0xbfff) || checksum(ip, h, 0) ||
        memcmp(ip + 16, local, 4) || !unicast(read32(ip + 12))) return;
    const byte *p = ip + h;
    unsigned length = total - h;
    if (ip[9] == 1) { unreachable(p, length, ip + 12); return; }
    if (ip[9] != TCP && ip[9] != UDP) return;
    int tcp = ip[9] == TCP;
    if (length < (tcp ? 20u : 8u)) return;
    if (!tcp && read16(p + 4) != length) return;
    if ((tcp || read16(p + 6)) && checksum(p, length, pseudo(ip, length))) return;
    struct client *s = find_client(tcp ? STREAM : DGRAM, read16(p + 2),
                                   ip + 12, read16(p));
    if (!s) {
        if (tcp) repeated_fin(ip + 12, p, length);
        return;
    }
    if (tcp) {
        tcp_input(s, p, length);
        if (s->type && s->detached && s->tcp.got_fin && s->tcp.ack_fin)
            retire(s, net_millis());
    } else if (!s->rd) {
        struct datagram *d = enqueue(&s->udp.in);
        if (!d) return;
        memcpy(d->ip, ip + 12, 4);
        d->port = read16(p);
        d->length = length - 8;
        memcpy(d->data, p + 8, d->length);
        ++s->udp.readable;
    }
}

int inet_priority(int id, int set, int *value)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (set) s->priority = *value;
    else *value = s->priority;
    return 0;
}

/* Linux v6.12, net/sched/sch_generic.c, sch_default_prio2band.
   Priority is local to the send queue and never sets IP TOS. */
static unsigned send_band(int priority)
{
    static const byte band[16] = {1,2,2,2,1,2,0,0,1,1,1,1,1,1,1,1};
    return band[(unsigned)priority & 15];
}

void inet_pump(void)
{
    if (!online) {
        /* A synchronous transfer may have noticed a NIC failure first. */
        if (inet_was_online) inet_invalidate();
        if (dynamic) acquire_step(net_millis());
        return;
    }
    unsigned long now = net_millis();
    int due = dynamic && expires && now >= renewal.next;
    /* Check carrier even with no sockets. An idle VM can move to a
       different NAT while the old lease still has hours left. */
    if (clients || due || (dynamic && now >= next_link_check)) {
        next_link_check = now + 100;
        if ((expires && now >= expires) || !nic_connected()) {
            inet_invalidate();
            online = 0;
            return;
        }
    }
    if (!clients && !due) {
        /* After each request allow a brief receive window even if the
           browser closed every fd. Avoid polling an idle NIC indefinitely. */
        if (retired && pool->closed[(retired - 1) % FINISHED].until <= now)
            retired = 0;
        if (!retired && !(dynamic && renewal.pending && now - renewal.sent < 4000)) return;
    }
    if (due) renew_lease(now);
    for (unsigned i = 0; i < 48 && online; ++i) {
        int n = receive();
        /* A receive error or failed ARP response can be local to one
           frame. Only the offline path below owns global teardown. */
        if (n <= 0) break;
    }
    if (!online) { inet_invalidate(); return; }
    if (!clients) return;
    now = net_millis();
    /* Group ready sockets in one pass. Each band has a round-robin cursor.
       When the output budget expires, start in the next band so a busy
       interactive socket cannot starve retransmissions and close timers. */
    static unsigned cursor[3], resume;
    _Static_assert(CLIENTS <= 256, "client index must fit in a byte");
    byte order[3][CLIENTS];
    unsigned count[3] = {0}, start[3] = {0};
    for (unsigned id = 0; id < CLIENTS; ++id) {
        struct client *s = &pool->slots[id];
        if (!s->type || s->phase == LISTEN_LOCAL || s->phase == CONNECTED_LOCAL ||
            (s->type == STREAM && s->tcp.loop_ip[0])) continue;
        unsigned b = send_band(s->priority);
        if (id < cursor[b]) ++start[b];
        order[b][count[b]++] = id;
    }
    unsigned first = resume;
    resume = 0;
    for (unsigned i = 0; i < 3 && online; ++i) {
        unsigned b = (first + i) % 3, at = start[b];
        for (unsigned j = 0; j < count[b] && online; ++j) {
            if (at == count[b]) at = 0;
            unsigned id = order[b][at++];
            struct client *s = &pool->slots[id];
            if (s->detached && now >= s->until) release_client(s);
            else if (s->type == DGRAM) {
                drive_udp(s, now);
                if (s->type && s->detached && !s->udp.out.size) release_client(s);
            } else drive_tcp(s, now);
            cursor[b] = (id + 1) % CLIENTS;
            if (net_millis() - now >= 2) {
                resume = (b + 1) % 3;
                goto done;
            }
        }
    }
done:
    if (!online) inet_invalidate();
}

int inet_dns_server(byte ip[4])
{
    if (!ip) return -22;
    if (!online || lease_expired()) return -101;
    memcpy(ip, resolver, 4);
    return 0;
}

int inet_open(int type) { return inet_open_namespace(type, 0); }

int inet_open_namespace(int type, unsigned netns)
{
    return inet_open_profile(type, netns, 0);
}

int inet_open_profile(int type, unsigned netns, int profile)
{
    if (type != STREAM && type != DGRAM) return -94;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *s = &pool->slots[i];
        if (s->type) continue;
        memset(s, 0, sizeof *s);
        s->type = type;
        s->mtu_mode = MTU_WANT;
        s->netns = netns;
        s->profile = profile;
        s->phase = IDLE;
        if (type == STREAM) {
            s->tcp.rcvbuf = s->tcp.sndbuf = BUFSIZE;
            s->tcp.nodelay = 1;
            s->tcp.keepidle = 7200;
            s->tcp.keepintvl = 75;
            s->tcp.keepcnt = 9;
        }
        ++clients;
        return i;
    }
    return -105;
}

long inet_timeout_ms(int id, int writing, long ms)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (ms >= 0) s->timeout[!!writing] = ms;
    return s->timeout[!!writing];
}

static int abort_on_close(const struct client *s);
#include "loopback.inc"

/* Linux TCP states (include/net/tcp_states.h). The local transport
   acknowledges a write immediately, without a trip through the NIC. */
static unsigned tcp_state(const struct client *s)
{
    switch (s->phase) {
    case LISTEN_LOCAL: return 10; /* LISTEN */
    case RESOLVING: case SYN_SENT: return 2;
    case ESTABLISHED: case CONNECTED_LOCAL: {
        int direct = s->phase == CONNECTED_LOCAL;
        if (!(direct ? s->wr : s->tcp.sent_fin))
            return s->tcp.got_fin ? 8 : 1; /* CLOSE_WAIT or ESTABLISHED */
        if (s->tcp.got_fin) return direct || s->tcp.ack_fin ? 7 : 9;
        return direct || s->tcp.ack_fin ? 5 : 4; /* FIN_WAIT2 or FIN_WAIT1 */
    }
    default: return 7; /* CLOSE */
    }
}

int inet_row(int id, unsigned netns, struct inet_row *row)
{
    const struct client *s = client(id);
    if (!s || s->type != STREAM || s->netns != netns || s->detached ||
        !s->port || s->phase == IDLE || s->phase == FAILED) return 0;
    if (!row) return 1;
    byte address[4];
    unsigned port;
    if (inet_name(id, 0, address, &port)) return 0;
    *row = (struct inet_row){ .port = port, .remote = s->remote,
        .state = tcp_state(s), .rx = s->phase == LISTEN_LOCAL ?
            s->tcp.pending : s->tcp.input.size,
        .tx = s->tcp.output.size, .retries = s->tcp.tries };
    /* Linux displays these network-order words as host hex on x86. */
    memcpy(&row->local_ip, address, 4);
    if (s->remote) memcpy(&row->remote_ip, s->peer.ip, 4);
    return 1;
}

static void tcp_snapshot(const struct client *s, struct inet_tcp_info *info)
{
    _Static_assert(sizeof *info == 104, "TCP_INFO Linux compatibility prefix");
    memset(info, 0, sizeof *info);
    info->state = tcp_state(s);
    if (s->phase == LISTEN_LOCAL) {
        info->unacked = s->tcp.pending;
        info->sacked = s->tcp.backlog;
        return;
    }
    if (s->phase == CONNECTED_LOCAL) {
        info->rcv_space = s->tcp.rcvbuf;
        return;
    }
    if (s->phase != ESTABLISHED && s->phase != SYN_SENT) return;
    unsigned mss = s->tcp.mss;
    info->retransmits = smaller(s->tcp.tries, 255);
    info->probes = smaller(s->tcp.probes, 255);
    info->backoff = smaller(s->tcp.probes ? s->tcp.probes : s->tcp.tries, 3);
    info->rto = 500000u << info->backoff;
    info->pmtu = MSS + IP + 20;
    info->advmss = MSS;
    info->rcv_mss = MSS;
    info->snd_mss = mss;
    if (mss) {
        info->unacked = (s->tcp.flight + mss - 1) / mss;
        info->snd_cwnd = (s->tcp.congestion + mss - 1) / mss;
    }
    if (s->phase == SYN_SENT || (s->tcp.sent_fin && !s->tcp.ack_fin))
        ++info->unacked;
    if (s->phase == ESTABLISHED)
        info->last_ack_recv = net_millis() - s->tcp.last_rx;
    info->rtt = s->tcp.srtt;
    info->rttvar = s->tcp.rttvar;
    info->rcv_space = s->tcp.rcvbuf;
    info->total_retrans = s->tcp.total_retrans;
}

int inet_tcp_info(int id, struct inet_tcp_info *info)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != STREAM) return -92;
    tcp_snapshot(s, info);
    return 0;
}

int inet_tcp_option(int id, int level, int name, int set, int value)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != STREAM) return -92;
    if (level == 1 && name == 30 && !set) return s->phase == LISTEN_LOCAL; /* SO_ACCEPTCONN */
    if (level == 1 && name == 2) { /* SO_REUSEADDR */
        if (!set) return s->tcp.reuse;
        s->tcp.reuse = !!value;
        return 0;
    }
    if (level == 1 && (name == 7 || name == 8)) {
        /* Like Linux, double for accounting and clamp to the system
           maximum. Never drop buffered or unacknowledged bytes on shrink. */
        unsigned *limit = name == 7 ? &s->tcp.sndbuf : &s->tcp.rcvbuf;
        if (!set) return (int)*limit;
        if (value < 0) return -22;
        unsigned next = smaller((unsigned)value, BUFSIZE / 2) * 2;
        if (next < 4096) next = 4096;
        *limit = next;
        if (s->phase == CONNECTED_LOCAL) {
            struct client *other = local_partner(s);
            if (name == 8 && other) ++other->tcp.writable;
            else if (name == 7) ++s->tcp.writable;
        }
        if (name == 8 && s->phase == ESTABLISHED && receive_window(s) > s->tcp.advertised)
            acknowledge(s);
        return 0;
    }
    if (level == 6 && name == 1) { /* TCP_NODELAY */
        if (!set) return (int)s->tcp.nodelay;
        s->tcp.nodelay = !!value;
        if (s->tcp.nodelay && s->phase == ESTABLISHED) drive_tcp(s, net_millis());
        return 0;
    }
    if (level == 1 && name == 9) { /* SO_KEEPALIVE */
        if (!set) return s->tcp.keepalive;
        if (s->tcp.keepalive != (unsigned)!!value) {
            s->tcp.keepalive = !!value;
            s->tcp.unanswered = 0;
        }
        return 0;
    }
    if (level != 6) return -92;
    unsigned *field;
    int min = 1, max = 32767;
    switch (name) {
    case 4: field = &s->tcp.keepidle; break;
    case 5: field = &s->tcp.keepintvl; break;
    case 6: field = &s->tcp.keepcnt; max = 127; break;
    case 18: field = &s->tcp.user_timeout; min = 0; max = INT32_MAX; break;
    default: return -92;
    }
    if (!set) return (int)*field;
    if (value < min || value > max) return -22;
    *field = value;
    return 0;
}

int inet_bind(int id, const byte ip[4], unsigned port)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->port || port > 65535) return -22;
    int specific = ip && read32(ip);
    int loop = specific && ip[0] == 127;
    if (specific && !loop && (s->netns || !online || memcmp(ip, local, 4))) return -99; /* EADDRNOTAVAIL */
    int fixed_port = port != 0;
    if (!port) port = ephemeral(s->type, s->netns);
    if (!port || port_busy(s->type, port, s->type == STREAM && s->tcp.reuse, s->netns)) return -98;
    if (loop) memcpy(s->type == STREAM ? s->tcp.loop_ip : s->udp.loop_ip, ip, 4);
    s->port = port;
    if (s->type == DGRAM) s->udp.bound_port = fixed_port;
    s->bound_ip = specific;
    return 0;
}

/* Return positive errno here only: consumed by getsockopt(SO_ERROR). */
int inet_error(int id)
{
    struct client *s = client(id);
    if (!s) return -9;
    int err = s->error;
    s->error = 0;
    return err;
}

int inet_recverr(int id, int value)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != DGRAM) return -92;
    if (!value) s->udp.nerrors = 0;
    if (value >= 0) s->udp.recverr = !!value;
    return s->udp.recverr;
}

int inet_report(int id, struct inet_report *r)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != DGRAM || !s->udp.nerrors) return -11;
    *r = s->udp.errors[s->udp.first_error];
    s->udp.first_error = (s->udp.first_error + 1) % QUEUE;
    s->error = --s->udp.nerrors ? s->udp.errors[s->udp.first_error].error : 0;
    return 0;
}

/* Linux v6.12 inet_dgram_connect / __udp_disconnect (GPL-2.0-only).
 * getaddrinfo probes the source address of each candidate, then reuses
 * the socket with AF_UNSPEC. Only an explicit bind keeps its local port.
 * Finish queued wire packets before their source port can be recycled. */
int inet_udp_disconnect(int id)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != DGRAM) return -95;
    if (s->udp.out.size) return -11;
    s->phase = IDLE;
    s->remote = 0;
    memset(&s->peer, 0, sizeof s->peer);
    s->udp.path_mtu = 0;
    s->udp.mtu_until = 0;
    if (!s->udp.bound_port) s->port = 0;
    return 0;
}

int inet_connect(int id, const byte ip[4], unsigned port)
{
    struct client *s = client(id);
    if (!s) return -9;
    /* A UDP source-route lookup can use port zero. It must not
       transmit anything or provide a destination for send(). */
    if (!ip || (!port && s->type != DGRAM) || port > 65535) return -22;
    if (s->type == STREAM && s->phase != IDLE) {
        if (s->phase == CONNECTED_LOCAL) return -106;
        if (s->phase == LISTEN_LOCAL) return -106;
        if (s->phase == FAILED) return s->error ? -inet_error(id) : -107;
        int same = s->remote == port && !memcmp(s->peer.ip, ip, 4);
        if (s->phase == ESTABLISHED) return same ? 0 : -106; /* EISCONN */
        return same ? -115 : -114;
    }
    if (s->type == STREAM) {
        if (ip[0] == 127) return connect_local(s, ip, port);
        if (s->tcp.loop_ip[0]) return -101;
    }
    if (s->type == DGRAM && ip[0] == 127) {
        if (s->bound_ip && !s->udp.loop_ip[0]) return -101;
        /* Finish queued wire sends before changing the socket's route. */
        if (s->udp.out.size) return -11;
    } else if (s->netns || (s->type == DGRAM && s->udp.loop_ip[0]) || !reachable(ip))
        return -101;
    if (!s->port) s->port = ephemeral(s->type, s->netns);
    if (!s->port) return -99;
    if (s->type == DGRAM && (s->remote != port || memcmp(ip, s->peer.ip, 4))) {
        s->udp.in.size = 0;
        s->udp.path_mtu = 0;
    }
    s->remote = port;
    memcpy(s->peer.ip, ip, 4);
    s->error = 0;
    if (s->type == DGRAM) {
        s->phase = ESTABLISHED;
        return 0;
    }
    s->phase = RESOLVING;
    unsigned long now = net_millis();
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    s->tcp.una = lo ^ hi ^ (s->port << 16) ^ (uint32_t)now;
    drive_tcp(s, now);
    return s->error ? -inet_error(id) : -115;
}

int inet_name(int id, int peer, byte ip[4], unsigned *port)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (!ip || !port) return -22;
    if (peer && (!s->remote || (s->phase != ESTABLISHED && s->phase != CONNECTED_LOCAL)))
        return -107;
    *port = peer ? s->remote : s->port;
    if (peer) memcpy(ip, s->peer.ip, 4);
    else if (s->type == STREAM && s->tcp.loop_ip[0]) memcpy(ip, s->tcp.loop_ip, 4);
    else if (udp_local(s)) memcpy(ip, s->udp.loop_ip[0] ? s->udp.loop_ip : loop_source, 4);
    else if (s->bound_ip || s->remote || (s->type == DGRAM && s->phase == ESTABLISHED))
        memcpy(ip, local, 4);
    else memset(ip, 0, 4);
    return 0;
}

int inet_send(int id, const void *data, unsigned len, const byte *ip, unsigned port)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->error) return -inet_error(id);
    if (s->wr || s->phase == FAILED) return -32;
    if (len && !data) return -14;
    if (s->type == DGRAM) {
        if (!ip) {
            if (!s->remote) return -89; /* EDESTADDRREQ */
            ip = s->peer.ip;
            port = s->remote;
        }
        if (!port || port > 65535) return -22;
        if (len > DATAGRAM) return -90;
        if (ip[0] == 127) return send_udp_local(s, data, len, ip, port);
        if (s->netns || udp_local(s) || !reachable(ip)) return -101;
        if (!s->port) s->port = ephemeral(DGRAM, s->netns);
        if (!s->port) return -11;
        unsigned mtu = s->remote == port && !memcmp(s->peer.ip, ip, 4) ? path_mtu(s) : LINK_MTU;
        if (s->mtu_mode == MTU_DO && len + IP + 8 > mtu) return -90;
        struct datagram *d = enqueue(&s->udp.out);
        if (!d) return -11;
        memcpy(d->ip, ip, 4);
        d->port = port;
        /* Keep the send-time decision even while waiting for ARP. */
        d->df = s->mtu_mode == MTU_DO || s->mtu_mode == MTU_PROBE ||
                (s->mtu_mode == MTU_WANT && len + IP + 8 <= mtu);
        d->length = len;
        if (len) memcpy(d->data, data, len);
        drive_udp(s, net_millis());
        return s->error ? -inet_error(id) : (int)len;
    }
    if (s->phase == IDLE || s->phase == LISTEN_LOCAL) return -107;
    if (s->phase == CONNECTED_LOCAL) return send_local(s, data, len);
    if (s->phase != ESTABLISHED) return -11;
    if (!len) return 0;
    struct ring *q = &s->tcp.output;
    if (q->size >= s->tcp.sndbuf) return -11;
    unsigned n = smaller(len, s->tcp.sndbuf - q->size);
    if (!n) return -11;
    unsigned long now = net_millis();
    if (!q->size) s->tcp.progress = now;
    ring_copy(q, q->size, (void *)data, n, 1);
    q->size += n;
    drive_tcp(s, now);
    return s->error ? -inet_error(id) : (int)n;
}

int inet_available(int id)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type == STREAM) return s->tcp.input.size;
    struct packets *q = &s->udp.in;
    return q->size ? (int)q->q[q->head].length : 0;
}

int inet_recv(int id, void *data, unsigned len, byte *ip, unsigned *port, unsigned flags)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (flags & ~(2u | 32u | 64u | 256u | 0x4000u | 0x40000000u)) return -95;
    if (len && !data) return -14;
    int peek = flags & 2, truncate = flags & 32;
    if (s->type == DGRAM) {
        struct packets *q = &s->udp.in;
        if (s->error) return -inet_error(id);
        if (!q->size) return s->rd ? 0 : -11;
        struct datagram *d = &q->q[q->head];
        unsigned n = smaller(len, d->length);
        if (n) memcpy(data, d->data, n);
        if (ip) memcpy(ip, d->ip, 4);
        if (port) *port = d->port;
        if (!peek) pop_packet(q);
        return truncate ? d->length : n;
    }
    if (s->phase == IDLE || s->phase == LISTEN_LOCAL) return -107;
    struct ring *q = &s->tcp.input;
    if (!q->size) {
        if (s->error) return -inet_error(id);
        if (len && !s->rd && !s->tcp.got_fin && s->phase != FAILED) return -11;
    }
    unsigned n = smaller(len, q->size);
    if (ip) memcpy(ip, s->peer.ip, 4);
    if (port) *port = s->remote;
    if (!truncate) ring_copy(q, 0, data, n, 0);
    if (n && !peek) {
        discard(q, n);
        if (s->phase == CONNECTED_LOCAL) {
            struct client *sender = local_partner(s);
            if (sender) ++sender->tcp.writable;
        }
        if (s->phase == ESTABLISHED && (!s->tcp.advertised ||
            receive_window(s) >= s->tcp.advertised + MSS)) acknowledge(s);
    }
    return n;
}

int inet_events(int id)
{
    const struct client *s = client(id);
    if (!s) return -9;
    int events = s->error ? ERR : 0;
    if (s->rd) events |= IN | RDHUP;
    if (s->type == DGRAM) {
        if (s->udp.nerrors) events |= ERR;
        if (s->udp.in.size) events |= IN;
        if (s->udp.out.size < QUEUE) events |= OUT;
        return events;
    }
    if (s->phase == LISTEN_LOCAL) return events | (s->tcp.pending ? IN : 0);
    if (s->phase == CONNECTED_LOCAL) {
        struct client *peer = local_partner(s);
        if (s->tcp.input.size) events |= IN;
        if (s->tcp.got_fin) events |= IN | RDHUP;
        if (!peer || s->wr || peer->rd || local_space(s, peer)) events |= OUT;
        if (!peer || (s->wr && (s->rd || s->tcp.got_fin))) events |= HUP;
        return events;
    }
    if (s->phase == FAILED) return events | IN | OUT | HUP | RDHUP;
    if (s->phase == IDLE) return events | OUT | HUP;
    if (s->phase != ESTABLISHED) return events;
    if (s->tcp.input.size) events |= IN;
    if (s->tcp.got_fin) events |= IN | RDHUP;
    if (s->tcp.output.size < s->tcp.sndbuf || s->wr) events |= OUT;
    if (s->wr && (s->rd || s->tcp.got_fin)) events |= HUP;
    return events;
}

int inet_shutdown(int id, unsigned how)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (how > 2) return -22;
    if (s->phase == CONNECTED_LOCAL) return shutdown_local(s, how);
    if (s->phase != ESTABLISHED) return -107;
    if (how != 1) {
        s->rd = 1;
        if (s->type == DGRAM) s->udp.in.size = 0;
        else {
            discard(&s->tcp.input, s->tcp.input.size);
            acknowledge(s);
        }
    }
    if (how != 0) {
        s->wr = 1;
        if (s->type == STREAM) drive_tcp(s, net_millis());
    }
    return s->error ? -inet_error(id) : 0;
}

int inet_linger_option(int id, int set, struct inet_linger *value)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (set) {
        s->linger.enabled = !!value->enabled;
        if (s->linger.enabled)
            s->linger.seconds = value->seconds < 0 ? 0x7fffffff : value->seconds;
    } else *value = s->linger;
    return 0;
}

/* Linux close(2) releases the fd before waiting. Loopback writes
   already reached the remote queue, so only a live external stream
   with a positive interval can require scheduler time. */
unsigned long inet_linger_key(int id, unsigned long *ms)
{
    struct client *s = client(id);
    if (!s || s->type != STREAM || s->phase != ESTABLISHED ||
        !s->linger.enabled || !s->linger.seconds || s->tcp.input.size ||
        s->tcp.ack_fin) return 0;
    static unsigned long serial;
    _Static_assert(CLIENTS <= 256, "linger slot index");
    do s->closing = (++serial << 8) | (unsigned)id; while (!s->closing);
    *ms = 1000UL * s->linger.seconds;
    return s->closing;
}

int inet_linger_pending(unsigned long key)
{
    unsigned id = key & 255;
    if (!key || id >= CLIENTS) return 0;
    const struct client *s = &pool->slots[id];
    return s->type == STREAM && s->detached && s->closing == key &&
           s->phase == ESTABLISHED && !s->tcp.ack_fin;
}

static int abort_on_close(const struct client *s)
{
    return s->tcp.input.size || (s->linger.enabled && !s->linger.seconds);
}

void inet_close(int id)
{
    struct client *s = client(id);
    if (!s) return;
    if (s->phase == LISTEN_LOCAL || s->phase == CONNECTED_LOCAL) {
        close_local(s);
        return;
    }
    if (s->type == DGRAM) {
        if (!s->udp.out.size) { release_client(s); return; }
    } else {
        if (s->phase != ESTABLISHED) { release_client(s); return; }
        if (abort_on_close(s)) {
            emit_tcp(s, next_seq(s), RST | ACK, 0, 0);
            release_client(s);
            return;
        }
    }
    /* Closing a descriptor must not discard queued bytes. Retain the port
       and transport state for bounded retransmission and duplicate FINs. */
    s->detached = s->rd = s->wr = 1;
    unsigned long now = net_millis();
    s->until = now + (s->type == DGRAM ? 3000 : 15000);
    if (s->type == STREAM) {
        if (s->tcp.got_fin && s->tcp.ack_fin) retire(s, now);
        else drive_tcp(s, now);
    }
}
