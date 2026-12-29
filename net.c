/* SPDX-License-Identifier: GPL-2.0-only */
/* IPv4 for QEMU and VMware NAT. One non-preemptible kernel context
   owns the frame buffers. All wire fields are explicitly big-endian. */
#include <stdint.h>
#include "net.h"
#include "rtl8139.h"
#include "string.h"

typedef uint8_t byte;
enum { ETH = 14, IP = 20, TCP = 6, UDP = 17, MSS = 1460, WINDOW = 16384 };
static byte local[4], router[4], resolver[4];
static uint32_t mask;
static unsigned long expires;
static const byte broadcast[6] = {255,255,255,255,255,255};
static byte mac[6], rx[1600], tx[1600];
static uint16_t ip_id, port_counter;
static int online, dynamic;
static const char *reason = "Network not initialized";

const char *net_error(void) { return reason; }
static int fail(const char *s) { reason = s; return -1; }

static unsigned read16(const byte *p) { return p[0] * 256u + p[1]; }
static uint32_t read32(const byte *p) { return read16(p) << 16 | read16(p + 2); }
static void put16(byte *p, unsigned x) { p[0] = x >> 8; p[1] = x; }
static void put32(byte *p, uint32_t x) { put16(p, x >> 16); put16(p + 2, x); }

static unsigned sum(const byte *p, unsigned n, unsigned value)
{
    while (n >= 2) { value += read16(p); p += 2; n -= 2; }
    if (n) value += *p << 8;
    return value;
}

static unsigned checksum(const byte *p, unsigned n, unsigned seed)
{
    unsigned v = sum(p, n, seed);
    while (v >> 16) v = (v & 65535) + (v >> 16);
    return (~v) & 65535;
}

static unsigned pseudo(const byte *ip, unsigned length)
{
    return sum(ip + 12, 8, ip[9] + length);
}

#ifdef NATIVE_DESKTOP
static int inet_was_online;
static int renewal_reply(int n);
static int port_used(unsigned type, unsigned port);
static void inet_input(unsigned n);
static void inet_invalidate(void);
#endif

static unsigned new_port(void)
{
    unsigned port = 49152u + (++port_counter & 16383u);
#ifdef NATIVE_DESKTOP
    while (port_used(0, port)) port = 49152u + (++port_counter & 16383u);
#endif
    return port;
}

static int lease_expired(void)
{
    return expires && net_millis() >= expires;
}

/* A dropped frame says nothing about the lifetime of a DHCP lease.
   Report the I/O error to this caller, and retain unrelated connections
   while the controller still reports carrier and the lease is valid. */
static unsigned tx_errors, rx_errors;

static int frame_error(const char *message, unsigned *errors)
{
    ++*errors;
    if (dynamic && (lease_expired() || !nic_connected())) online = 0;
    return fail(message);
}

static int transmit(unsigned n)
{
    if (online && lease_expired()) return fail("DHCP lease expired. Retry the request");
    if (n < 60) { memset(tx + n, 0, 60 - n); n = 60; }
    if (nic_send(tx, n) < 0)
        return frame_error("Ethernet transmit failed", &tx_errors);
    return 0;
}

static void ethernet(const byte *target, unsigned type)
{
    memcpy(tx, target, 6);
    memcpy(tx + 6, mac, 6);
    put16(tx + 12, type);
}

static int arp(const byte *ip, const byte *dest)
{
    ethernet(dest ? dest : broadcast, 0x0806);
    byte *a = tx + ETH;
    put16(a, 1); put16(a + 2, 0x0800);
    a[4] = 6; a[5] = 4;
    put16(a + 6, dest ? 2 : 1);
    memcpy(a + 8, mac, 6);
    memcpy(a + 14, local, 4);
    if (dest) memcpy(a + 18, dest, 6);
    else memset(a + 18, 0, 6);
    memcpy(a + 24, ip, 4);
    return transmit(ETH + 28);
}

/* Also answer requests while waiting on DNS or TCP. */
static int receive_frame(void)
{
    int n = nic_recv(rx, sizeof rx);
    if (n < 0) return frame_error("Ethernet receive failed", &rx_errors);
    if (n < ETH) return 0;
    if (read16(rx + 12) != 0x0806) return n;
    const byte *a = rx + ETH;
    if (!online || n < ETH + 28 || read16(a) != 1 || read16(a + 2) != 0x0800 ||
        a[4] != 6 || a[5] != 4 || memcmp(a + 24, local, 4) ||
        memcmp(rx + 6, a + 8, 6)) return 0;
    if (read16(a + 6) == 1) return arp(a + 14, a + 8);
    return read16(a + 6) == 2 && !memcmp(a + 18, mac, 6) ? n : 0;
}

static int receive(void)
{
    int n = receive_frame();
#ifdef NATIVE_DESKTOP
    /* Blocking HTTP and DNS use distinct ports. Dispatch their other
       input too, so background browser connections keep making progress. */
    if (online && n > 0) {
        if (dynamic && renewal_reply(n)) return online ? 0 : -1;
        inet_input((unsigned)n);
    }
#endif
    return n;
}

struct peer { byte ip[4], mac[6]; };

static int route(struct peer *to)
{
    const byte *next = ((read32(to->ip) ^ read32(local)) & mask) ? router : to->ip;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        /* Some slirp versions only advertise the gateway's own MAC. */
        if (attempt == 2 && !dynamic) next = router;
        if (arp(next, NULL) < 0) return -1;
        unsigned long start = net_millis();
        while (net_millis() - start < 600) {
            int n = receive();
            if (n < 0) return -1;
            if (n >= ETH + 28 && read16(rx + 12) == 0x0806 &&
                !memcmp(rx + ETH + 14, next, 4)) {
                memcpy(to->mac, rx + ETH + 8, 6);
                return 0;
            }
        }
    }
    return fail(dynamic ? "No ARP response on NAT network" :
                "No ARP response on QEMU user network");
}

static byte *ip_frame(const struct peer *to, unsigned protocol, unsigned n, int df)
{
    ethernet(to->mac, 0x0800);
    byte *ip = tx + ETH;
    ip[0] = 0x45; ip[1] = 0;
    put16(ip + 2, IP + n);
    put16(ip + 4, ++ip_id);
    put16(ip + 6, df ? 0x4000 : 0);
    ip[8] = 64; ip[9] = protocol;
    put16(ip + 10, 0);
    memcpy(ip + 12, local, 4);
    memcpy(ip + 16, to->ip, 4);
    put16(ip + 10, checksum(ip, IP, 0));
    return ip + IP;
}

/* Kernel DHCP, DNS and HTTP use the original fixed-link policy. */
static byte *ip_packet(const struct peer *to, unsigned protocol, unsigned n)
{
    return ip_frame(to, protocol, n, 1);
}

/* Return only complete, unfragmented datagrams for the active flow.
   Only DHCP uses a NULL peer and validates its IP endpoints separately. */
static int payload_in(int n, const struct peer *from, unsigned protocol,
                      unsigned remote, unsigned local_port, const byte **payload)
{
    if (n <= 0) return n;
    if (n < ETH + IP || read16(rx + 12) != 0x0800 ||
        (memcmp(rx, mac, 6) && (from || memcmp(rx, broadcast, 6)))) return 0;
    const byte *ip = rx + ETH;
    unsigned ihl = (ip[0] & 15) * 4, length = read16(ip + 2);
    if ((ip[0] >> 4) != 4 || ihl < IP || length > (unsigned)n - ETH ||
        length < ihl + (protocol == TCP ? 20u : 8u) || ip[9] != protocol ||
        (read16(ip + 6) & 0x3fff) || checksum(ip, ihl, 0)) return 0;
    if (from && (memcmp(ip + 12, from->ip, 4) || memcmp(ip + 16, local, 4))) return 0;
    const byte *p = ip + ihl;
    length -= ihl;
    if (read16(p) != remote || read16(p + 2) != local_port) return 0;
    if (protocol == UDP && read16(p + 4) != length) return 0;
    if ((protocol == TCP || read16(p + 6)) &&
        checksum(p, length, pseudo(ip, length))) return 0;
    *payload = p;
    return (int)length;
}

static int packet(const struct peer *from, unsigned protocol,
                  unsigned remote, unsigned local_port, const byte **payload)
{
    return payload_in(receive(), from, protocol, remote, local_port, payload);
}

/* Minimal DHCPv4 for an Ethernet NAT. No address is in use until a
   matching ACK has supplied a complete IPv4 configuration. */
enum { DISCOVER = 1, OFFER = 2, REQUEST = 3, DHCP_ACK = 5, NAK = 6 };
struct lease {
    uint32_t address, server, mask, gateway, dns, seconds, t1, t2;
};

static const struct peer all_servers = {{255,255,255,255}, {255,255,255,255,255,255}};

static uint32_t transaction_id(unsigned long now)
{
    static uint32_t counter;
    return (uint32_t)now ^ read32(mac + 2) ^ (++counter * 0x9e3779b9u);
}

static int dhcp_send(uint32_t xid, const struct lease *offer, unsigned seconds,
                     const struct peer *renew)
{
    enum { SIZE = 8 + 300 }; /* UDP and a padded BOOTP datagram */
    byte *udp = ip_packet(renew ? renew : &all_servers, UDP, SIZE);
    memset(udp, 0, SIZE);
    put16(udp, 68); put16(udp + 2, 67); put16(udp + 4, SIZE);
    byte *p = udp + 8;
    p[0] = 1; p[1] = 1; p[2] = 6;
    put32(p + 4, xid); put16(p + 8, seconds);
    if (renew) memcpy(p + 12, local, 4); /* ciaddr, no options 50 or 54 */
    else put16(p + 10, 0x8000); /* broadcast reply */
    memcpy(p + 28, mac, 6);
    put32(p + 236, 0x63825363);
    byte *q = p + 240;
    *q++ = 53; *q++ = 1; *q++ = (offer || renew) ? REQUEST : DISCOVER;
    *q++ = 61; *q++ = 7; *q++ = 1; memcpy(q, mac, 6); q += 6;
    if (offer) {
        *q++ = 50; *q++ = 4; put32(q, offer->address); q += 4;
        *q++ = 54; *q++ = 4; put32(q, offer->server); q += 4;
    }
    *q++ = 55; *q++ = 4; /* subnet, router, DNS, lease duration */
    *q++ = 1; *q++ = 3; *q++ = 6; *q++ = 51;
    *q = 255;
    unsigned check = checksum(udp, SIZE, pseudo(tx + ETH, SIZE));
    put16(udp + 6, check ? check : 0xffff);
    return transmit(ETH + IP + SIZE);
}

static int unicast(uint32_t ip)
{
    unsigned first = ip >> 24;
    return first && first != 127 && first < 224;
}

/* Return the message type or zero for unrelated/malformed packets. */
static int dhcp_reply(uint32_t xid, const byte *p, unsigned size, struct lease *l)
{
    if (size < 240 || p[0] != 2 || p[1] != 1 || p[2] != 6 ||
        read32(p + 4) != xid || memcmp(p + 28, mac, 6) ||
        read32(p + 236) != 0x63825363) return 0;
    uint32_t src = read32(rx + ETH + 12), dest = read32(rx + ETH + 16);
    l->address = read32(p + 16);
    if (!unicast(src) || (dest != 0xffffffffu && dest != l->address)) return 0;
    unsigned type = 0;
    for (unsigned i = 240; i < size;) {
        unsigned code = p[i++];
        if (!code) continue;
        if (code == 255) {
            if (type == NAK && !l->server) l->server = src;
            return unicast(l->server) ? (int)type : 0;
        }
        if (i == size) return 0;
        unsigned len = p[i++];
        if (len > size - i) return 0;
        const byte *v = p + i;
        i += len;
        uint32_t *field;
        switch (code) {
        case 53:
            if (len != 1 || type || !*v) return 0;
            type = *v;
            continue;
        case 54: field = &l->server; break;
        case 1: field = &l->mask; break;
        case 3: field = &l->gateway; break;
        case 6: field = &l->dns; break;
        case 51: field = &l->seconds; break;
        case 58: if (len == 4) l->t1 = read32(v); continue;
        case 59: if (len == 4) l->t2 = read32(v); continue;
        default: continue;
        }
        /* The first router and DNS server suffice. Other values are scalars. */
        if (*field || !len || (len & 3) ||
            (code != 3 && code != 6 && len != 4)) return 0;
        *field = read32(v);
        if (!*field) return 0;
    }
    return 0; /* no END option */
}

static int usable_lease(const struct lease *l)
{
    uint32_t hosts = ~l->mask, network = l->address & l->mask;
    if (!l->mask || hosts < 3 || (hosts & (hosts + 1)) || !l->seconds ||
        !unicast(l->address) || !unicast(l->gateway) || !unicast(l->dns) ||
        (l->gateway & l->mask) != network || l->address == l->gateway ||
        l->address == l->dns) return 0;
    uint32_t last = network | hosts;
    return l->address != network && l->address != last &&
           l->gateway != network && l->gateway != last &&
           l->dns != network && l->dns != last;
}

/* Offer and lease checks are identical for foreground and background
   acquisition. A rejection applies only to the server we selected. */
static int dhcp_result(uint32_t xid, const byte *udp, int n,
                       const struct lease *offer, struct lease *result)
{
    if (n < 8) return 0;
    struct lease l = {0};
    int type = dhcp_reply(xid, udp + 8, (unsigned)n - 8, &l);
    if (offer) {
        if (l.server != offer->server) return 0;
        if (type == NAK) return -1;
        if (type != DHCP_ACK || l.address != offer->address || !usable_lease(&l)) return 0;
    } else if (type != OFFER || !unicast(l.address) ||
               l.address == l.server || !l.seconds) return 0;
    *result = l;
    return 1;
}

#ifndef NATIVE_DESKTOP
static int dhcp_step(uint32_t xid, unsigned long started,
                     const struct lease *offer, struct lease *result)
{
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        unsigned long start = net_millis();
        if (dhcp_send(xid, offer, (start - started) / 1000, NULL)) return -1;
        while (net_millis() - start < 800 + 400 * attempt) {
            const byte *udp;
            int n = packet(NULL, UDP, 67, 68, &udp);
            if (n < 0) return -1;
            if (n < 8) continue;
            int rc = dhcp_result(xid, udp, n, offer, result);
            if (rc < 0) return fail("DHCP request rejected");
            if (rc > 0) return 0;
        }
    }
    return fail(offer ? "No valid DHCP ACK" : "No DHCP offer");
}

#else
static struct {
    struct peer server;
    unsigned long next, rebind, sent;
    uint32_t xid;
    int pending;
} renewal;
#endif

/* A finite lease remains valid only until the last confirmed deadline.
   No background retransmission may extend it without a matching ACK. */
static void lease_timers(const struct lease *l, unsigned long start)
{
    unsigned long duration = l->seconds * 1000UL;
    expires = l->seconds == UINT32_MAX ? 0 : start + duration;
#ifdef NATIVE_DESKTOP
    renewal.pending = 0;
    if (!expires) return;
    unsigned long t1 = l->t1 * 1000UL, t2 = l->t2 * 1000UL;
    if (!t2 || t2 >= duration) t2 = duration * 7 / 8;
    if (!t1 || t1 >= t2) t1 = duration / 2;
    if (t1 >= t2) t2 = duration * 7 / 8;
    renewal.next = start + t1;
    renewal.rebind = start + t2;
    /* On a directly attached NAT, the ACK's Ethernet source is the
       next hop back to the server. Rebinding does not rely on that MAC. */
    put32(renewal.server.ip, l->server);
    memcpy(renewal.server.mac, rx + 6, 6);
    if ((rx[6] & 1) || (!read32(rx + 6) && !read16(rx + 10)))
        renewal.next = renewal.rebind;
#endif
}

#ifdef NATIVE_DESKTOP
/* One nonblocking DHCPREQUEST per deadline, even with no open sockets.
   RFC 2131 section 4.4.5: retry halfway to T2 or expiry, at least 60 s
   apart unless the lease reaches the next phase sooner. */
static void renew_lease(unsigned long now)
{
    int rebind = now >= renewal.rebind;
    unsigned long limit = rebind ? expires : renewal.rebind;
    unsigned long delay = (limit - now) / 2;
    if (delay < 60000) delay = 60000;
    renewal.next = delay < limit - now ? now + delay : limit;
    renewal.sent = now;
    renewal.xid = transaction_id(now);
    renewal.pending = !dhcp_send(renewal.xid, NULL, 0,
                                 rebind ? &all_servers : &renewal.server);
}

static int renewal_reply(int n)
{
    if (!renewal.pending || !expires) return 0;
    const byte *udp;
    int length = payload_in(n, NULL, UDP, 67, 68, &udp);
    if (length < 8) return 0;
    struct lease l = {0};
    int type = dhcp_reply(renewal.xid, udp + 8, (unsigned)length - 8, &l);
    /* Only the VM's original NAT server can renew or reject this lease.
       Do not migrate active connections to a different address or route. */
    if (!type || l.server != read32(renewal.server.ip) ||
        l.server != read32(rx + ETH + 12)) return 1;
    if (type == NAK) {
        renewal.pending = online = 0;
        inet_invalidate();
        fail("DHCP renewal rejected");
        return 1;
    }
    if (type != DHCP_ACK || l.address != read32(local) || !l.seconds ||
        (l.mask && l.mask != mask) || (l.gateway && l.gateway != read32(router)) ||
        (l.dns && l.dns != read32(resolver))) return 1;
    unsigned long now = net_millis();
    if (now < expires && now - renewal.sent < l.seconds * 1000UL)
        lease_timers(&l, renewal.sent);
    return 1;
}
#endif

static void install_lease(const struct lease *l, unsigned long sent)
{
    put32(local, l->address);
    put32(router, l->gateway);
    put32(resolver, l->dns);
    mask = l->mask;
    lease_timers(l, sent);
}

#ifndef NATIVE_DESKTOP
static int configure_dhcp(void)
{
    unsigned long started = net_millis();
    uint32_t xid = transaction_id(started);
    struct lease offer = {0}, lease = {0};
    memset(local, 0, 4); /* DISCOVER and REQUEST use 0.0.0.0 */
    if (dhcp_step(xid, started, NULL, &offer) ||
        dhcp_step(xid, started, &offer, &lease)) return -1;
    install_lease(&lease, net_millis());
    return 0;
}
#else
/* A selected E1000 retains its MAC and rings across a cable disconnect.
   No device discovery or waiting for the server in the scheduler. */
static struct {
    struct lease offer;
    unsigned long poll, deadline, sent;
    unsigned phase, backoff;
    uint32_t xid;
} acquire;
static unsigned long next_link_check;

static void reset_acquisition(unsigned long poll)
{
    memset(&acquire, 0, sizeof acquire);
    acquire.poll = poll;
    renewal.pending = 0;
    next_link_check = 0;
}

/* At most eight frames and one transmit per pass. New transaction IDs
   also discard replies left in the ring from the previous network. */
static void acquire_step(unsigned long now)
{
    if (now < acquire.poll) return;
    if (!nic_connected()) {
        reset_acquisition(now + 100);
        return;
    }
    if (!acquire.phase || now >= acquire.deadline) {
        memset(local, 0, 4);
        acquire.phase = DISCOVER;
        acquire.xid = transaction_id(now);
        /* A newly configured E1000 may defer its first receive by one
           second. Do not invalidate the first OFFER at that boundary. */
        acquire.deadline = now + (acquire.backoff ? 1000UL << acquire.backoff : 1500UL);
        if (acquire.backoff < 3) ++acquire.backoff;
        if (dhcp_send(acquire.xid, NULL, 0, NULL)) reset_acquisition(now + 1000);
        return;
    }
    for (unsigned i = 0; i < 8; ++i) {
        int n = receive_frame();
        if (n < 0) { reset_acquisition(now + 100); return; }
        if (!n) { acquire.poll = now + 5; return; }
        const byte *udp;
        int length = payload_in(n, NULL, UDP, 67, 68, &udp);
        if (length < 8) continue;
        struct lease l = {0};
        const struct lease *offer = acquire.phase == REQUEST ? &acquire.offer : NULL;
        int rc = dhcp_result(acquire.xid, udp, length, offer, &l);
        if (!rc) continue;
        if (rc < 0) {
            fail("DHCP request rejected");
            reset_acquisition(now + 10000);
        } else if (!offer) {
            acquire.offer = l;
            acquire.phase = REQUEST;
            acquire.sent = now;
            acquire.deadline = now + 2000;
            if (dhcp_send(acquire.xid, &l, 0, NULL)) reset_acquisition(now + 1000);
        } else if (now - acquire.sent < l.seconds * 1000UL) {
            install_lease(&l, acquire.sent);
            reset_acquisition(0);
            inet_was_online = online = 1;
            reason = "OK";
        }
        return;
    }
}

/* Preserve the immediate boot status on responsive NATs. A missing
   server only costs a short bounded grace period on first bring-up.
   Subsequent net_init calls must not restart a pending transaction. */
static int configure_dhcp(void)
{
    unsigned long start = net_millis();
    int fresh = !acquire.phase && !acquire.poll;
    for (unsigned i = 0; i < 100000; ++i) {
        unsigned long now = net_millis();
        acquire_step(now);
        if (online) return 0;
        if (!fresh || !acquire.phase || now - start >= 100) break;
        __asm__ volatile ("pause");
    }
    return fail("Waiting for DHCP or Ethernet link");
}
#endif

int net_init(void)
{
    /* Reacquire after hard expiry or a rejected renewal. */
    if (online && !nic_connected()) {
#ifdef NATIVE_DESKTOP
        inet_invalidate();
#endif
        online = 0;
        return fail("Network link down");
    }
    if (!online || lease_expired()) {
#ifdef NATIVE_DESKTOP
        if (online || inet_was_online) inet_invalidate();
        /* Reprobing a disconnected adapter would lose the selected NIC. */
        if (!online && dynamic) return configure_dhcp();
#endif
        if (!online) {
            if (nic_init(mac) < 0) return fail("Ethernet adapter or link unavailable");
            ip_id = port_counter = (uint16_t)net_millis();
            dynamic = nic_is_e1000();
        }
        online = 0;
        if (dynamic) {
            if (configure_dhcp()) return -1;
        } else {
            put32(local, 0x0a00020f);
            put32(router, 0x0a000202);
            put32(resolver, 0x0a000203);
            mask = 0xffffff00u;
            expires = 0;
        }
        online = 1;
#ifdef NATIVE_DESKTOP
        inet_was_online = 1;
#endif
    }
    reason = "OK";
    return 0;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* Build a DNS wire name, or return 1 for an IPv4 literal. */
static int parse_host(const char *host, byte *name, byte ip[4])
{
    unsigned pos = 0, start = 0, count = 0, numeric = 1;
    if (!host || !*host) return -1;
    while (host[pos]) {
        unsigned n = 0, value = 0;
        while (host[pos] && host[pos] != '.') {
            int c = lower((byte)host[pos]);
            if (pos >= 253 || n == 63) return -1;
            if (c >= '0' && c <= '9') value = value * 10 + c - '0';
            else if ((c >= 'a' && c <= 'z') || c == '-') numeric = 0;
            else return -1;
            name[start + 1 + n++] = c;
            ++pos;
        }
        if (!n) return -1;
        name[start] = n;
        start += n + 1;
        if (count < 4) ip[count] = value;
        if (numeric && (n > 3 || value > 255)) numeric = 2;
        ++count;
        if (host[pos]) ++pos;
    }
    name[start] = 0;
    if (numeric) return numeric == 1 && count == 4 ? 1 : -1;
    return 0;
}

/* Decompress into a length-prefixed name. Pointers only refer backwards;
   cap the number of labels/hops as a second bound on work per answer. */
static int dns_name(const byte *p, unsigned size, unsigned *cursor, byte out[256])
{
    unsigned pos = *cursor, end = 0, used = 0;
    for (unsigned hops = 0; hops < 160 && pos < size; ++hops) {
        unsigned n = p[pos++];
        if ((n & 192) == 192) {
            if (pos >= size) return -1;
            unsigned dest = (n & 63) * 256 + p[pos];
            if (dest >= pos - 1 || dest < 12) return -1;
            if (!end) end = pos + 1;
            pos = dest;
            continue;
        }
        if (n > 63 || n > size - pos || used + 1 + n > 255) return -1;
        out[used++] = n;
        if (!n) { *cursor = end ? end : pos; return 0; }
        while (n--) {
            if (!p[pos]) return -1;
            out[used++] = lower(p[pos++]);
        }
    }
    return -1;
}

static int dns_answer(const byte *p, unsigned size, byte *wanted, byte ip[4])
{
    byte name[256];
    unsigned pos = 12;
    if (size < 12 || read16(p + 4) != 1 || (read16(p + 2) & 0xfa00) != 0x8000 ||
        dns_name(p, size, &pos, name) || strcmp((char *)name, (char *)wanted) ||
        size - pos < 4 || read32(p + pos) != 0x00010001)
        return fail("Invalid or truncated DNS response");
    if (p[3] & 15) return fail("DNS lookup failed");
    pos += 4;
    for (unsigned i = 0; i < read16(p + 6); ++i) {
        if (dns_name(p, size, &pos, name) || size - pos < 10) break;
        unsigned type = read16(p + pos), cls = read16(p + pos + 2);
        unsigned len = read16(p + pos + 8);
        pos += 10;
        if (len > size - pos) break;
        if (cls == 1 && !strcmp((char *)name, (char *)wanted)) {
            if (type == 1 && len == 4) { memcpy(ip, p + pos, 4); return 0; }
            if (type == 5) { /* CNAME */
                unsigned next = pos;
                if (dns_name(p, size, &next, wanted) || next != pos + len) break;
            }
        }
        pos += len;
    }
    return fail("No IPv4 address in DNS reply");
}

int net_dns(const char *host, byte ip[4])
{
    byte name[256];
    if (!ip) return fail("Missing address buffer");
    int literal = parse_host(host, name, ip);
    if (literal < 0) return fail("Invalid host name");
    if (literal) { reason = "OK"; return 0; }
    if (net_init()) return -1;
    struct peer dns;
    memcpy(dns.ip, resolver, 4);
    if (route(&dns)) return -1;
    unsigned port = new_port(), id = (uint16_t)(net_millis() + port);
    unsigned namesize = strlen((char *)name) + 1;
    unsigned n = 8 + 12 + namesize + 4;
    for (int attempt = 0; attempt < 3; ++attempt) {
        byte *udp = ip_packet(&dns, UDP, n);
        put16(udp, port); put16(udp + 2, 53); put16(udp + 4, n); put16(udp + 6, 0);
        byte *q = udp + 8;
        memset(q, 0, 12);
        put16(q, id); put16(q + 2, 0x0100); put16(q + 4, 1);
        memcpy(q + 12, name, namesize);
        put32(q + 12 + namesize, 0x00010001); /* IN A */
        unsigned check = checksum(udp, n, pseudo(tx + ETH, n));
        put16(udp + 6, check ? check : 0xffff);
        if (transmit(ETH + IP + n)) return -1;
        unsigned long start = net_millis();
        while (net_millis() - start < 2000) {
            const byte *answer;
            int k = packet(&dns, UDP, 53, port, &answer);
            if (k < 0) return -1;
            if (k >= 20 && read16(answer + 8) == id)
                return dns_answer(answer + 8, (unsigned)k - 8, name, ip);
        }
    }
    return fail("DNS timed out");
}

enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
#ifdef NATIVE_DESKTOP
#include "inet.inc"
#endif
struct connection {
    struct peer peer;
    unsigned server, client;
    uint32_t seq, ack;
};

static int segment(struct connection *c, unsigned flags,
                   const byte *data, unsigned length)
{
    unsigned h = flags & SYN ? 24 : 20;
    if (length > MSS + 20 - h) return fail("TCP segment too large");
    byte *tcp = ip_packet(&c->peer, TCP, h + length);
    put16(tcp, c->client); put16(tcp + 2, c->server);
    put32(tcp + 4, c->seq); put32(tcp + 8, c->ack);
    tcp[12] = (h / 4) << 4;
    tcp[13] = flags;
    put16(tcp + 14, WINDOW);
    put32(tcp + 16, 0);
    if (flags & SYN) { tcp[20] = 2; tcp[21] = 4; put16(tcp + 22, MSS); }
    if (length) memcpy(tcp + h, data, length);
    put16(tcp + 16, checksum(tcp, h + length, pseudo(tx + ETH, h + length)));
    return transmit(ETH + IP + h + length);
}

struct incoming {
    uint32_t seq, ack;
    unsigned flags, length;
    const byte *data;
};

static int incoming(struct connection *c, struct incoming *s)
{
    const byte *p;
    int n = packet(&c->peer, TCP, c->server, c->client, &p);
    if (n <= 0) return n;
    unsigned size = (p[12] >> 4) * 4;
    if (size < 20 || size > (unsigned)n) return 0;
    s->seq = read32(p + 4); s->ack = read32(p + 8);
    s->flags = p[13]; s->data = p + size;
    s->length = (unsigned)n - size;
    return 1;
}

static int connect_tcp(struct connection *c)
{
    c->client = new_port();
    c->seq = (uint32_t)net_millis() * 250u + (c->client << 16);
    c->ack = 0;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (segment(c, SYN, NULL, 0)) return -1;
        unsigned long start = net_millis();
        while (net_millis() - start < 1500) {
            struct incoming s = {0};
            int rc = incoming(c, &s);
            if (rc < 0) return -1;
            if (!rc || !(s.flags & ACK) || s.ack != c->seq + 1) continue;
            if (s.flags & RST) return fail("TCP connection refused");
            if (!(s.flags & SYN)) continue;
            c->seq++;
            c->ack = s.seq + 1;
            return segment(c, ACK, NULL, 0);
        }
    }
    return fail("TCP connect timed out");
}

struct response {
    byte *out;
    unsigned capacity, used, expected, header_size;
    int ready, sized;
    char header[8192];
};

static int same_header(const char *field, const char *want)
{
    while (*field && lower((byte)*field) == *want) { ++field; ++want; }
    return !*field && !*want;
}

static int parse_headers(struct response *r)
{
    char *p = r->header;
    char *end = strchr(p, '\r');
    if (!end || end - p < 12 || end[1] != '\n' ||
        (strncmp(p, "HTTP/1.0 ", 9) && strncmp(p, "HTTP/1.1 ", 9)) ||
        (p[12] != '\r' && p[12] != ' ')) return fail("Invalid HTTP response");
    if (memcmp(p + 9, "200", 3)) {
        static char status[] = "HTTP status 000";
        for (int i = 0; i < 3; ++i) {
            if (p[9 + i] < '0' || p[9 + i] > '9') return fail("Invalid HTTP status");
            status[12 + i] = p[9 + i];
        }
        return fail(status);
    }
    p = end + 2;
    while (*p != '\r') {
        end = strchr(p, '\r');
        if (!end || end[1] != '\n') return fail("Invalid HTTP header");
        *end = 0;
        char *value = strchr(p, ':');
        if (!value || value == p) return fail("Invalid HTTP field");
        *value++ = 0;
        while (*value == ' ' || *value == '\t') ++value;
        char *last = end;
        while (last > value && (last[-1] == ' ' || last[-1] == '\t')) *--last = 0;
        if (same_header(p, "content-length")) {
            if (r->sized || !*value) return fail("Invalid HTTP length");
            r->sized = 1;
            for (; *value; ++value) {
                unsigned d = (unsigned)(*value - '0');
                if (d > 9) return fail("Invalid HTTP length");
                if (d > r->capacity || r->expected > (r->capacity - d) / 10)
                    return fail("HTTP body exceeds buffer");
                r->expected = r->expected * 10 + d;
            }
        } else if (same_header(p, "transfer-encoding") ||
                   (same_header(p, "content-encoding") && !same_header(value, "identity"))) {
            return fail("Unsupported HTTP encoding");
        }
        p = end + 2;
    }
    r->ready = 1;
    return 0;
}

/* Consume a contiguous TCP stream. Even the CRLF separator may span packets. */
static int consume(struct response *r, const byte *data, unsigned n)
{
    while (!r->ready && n) {
        if (r->header_size == sizeof r->header - 1) return fail("HTTP headers too large");
        if (!*data) return fail("Invalid HTTP header");
        r->header[r->header_size++] = *data++;
        --n;
        if (r->header_size >= 4 &&
            !memcmp(r->header + r->header_size - 4, "\r\n\r\n", 4)) {
            r->header[r->header_size] = 0;
            if (parse_headers(r)) return -1;
        }
    }
    if (n) {
        if (n > r->capacity - r->used) return fail("HTTP body exceeds buffer");
        if (r->sized && n > r->expected - r->used) return fail("HTTP body longer than declared");
        memcpy(r->out + r->used, data, n);
        r->used += n;
    }
    return 0;
}

static void close_tcp(struct connection *c, int got_fin)
{
    if (segment(c, FIN | ACK, NULL, 0) || got_fin) return;
    c->seq++;
    unsigned long start = net_millis();
    while (net_millis() - start < 300) {
        struct incoming s = {0};
        int rc = incoming(c, &s);
        if (rc < 0 || (rc && (s.flags & RST))) return;
        if (!rc) continue;
        if ((s.flags & FIN) && s.seq + s.length == c->ack) {
            c->ack++;
            segment(c, ACK, NULL, 0);
            return;
        }
    }
}

/* A single bounded HTTP/1.0 request. Retransmit its original sequence
   number until acknowledged. Duplicate ACKs ask the peer to fill gaps,
   so we never commit out-of-order bytes to the caller's buffer. */
static int exchange(struct connection *c, const byte *request, unsigned size,
                    struct response *r)
{
    unsigned long start = net_millis(), progress = start, sent = start;
    unsigned tries = 1;
    uint32_t first = c->seq;
    int confirmed = 0;
    if (segment(c, ACK | PSH, request, size)) return -1;
    c->seq += size;
    for (;;) {
        unsigned long now = net_millis();
        /* Allow steady transfers at 128 KiB/s beyond the initial four
           minutes, capped at ten minutes. Stalls still time out quickly. */
        unsigned bytes = r->sized ? r->expected : r->capacity;
        unsigned long extra = bytes / 1024 * 8UL;
        if (now - start > 240000UL + (extra < 360000UL ? extra : 360000UL) ||
            now - progress > (r->header_size ? 15000UL : 120000UL))
            return fail("HTTP response timed out");
        if (!confirmed && now - sent >= 1500) {
            if (++tries > 4) return fail("HTTP request timed out");
            c->seq = first;
            if (segment(c, ACK | PSH, request, size)) return -1;
            c->seq += size;
            sent = now;
        }
        struct incoming s = {0};
        int rc = incoming(c, &s);
        if (rc < 0) return -1;
        if (!rc) continue;
        if (s.flags & RST) return fail("Connection reset by peer");
        if (!(s.flags & ACK) || s.ack - first > size) continue;
        if (s.ack == c->seq) confirmed = 1;
        if (s.flags & SYN) {
            if (segment(c, ACK, NULL, 0)) return -1;
            continue;
        }
        if (!s.length && !(s.flags & FIN)) continue;
        uint32_t skip = c->ack - s.seq;
        if (skip > s.length) {
            if (segment(c, ACK, NULL, 0)) return -1;
            continue;
        }
        if (s.length > skip) {
            unsigned n = s.length - skip;
            if (consume(r, s.data + skip, n)) return -1;
            c->ack += n;
            progress = now;
        }
        int fin = s.flags & FIN;
        if (fin) c->ack++;
        int complete = r->ready && r->sized && r->used == r->expected;
        if (fin || complete) {
            if (!r->ready || (r->sized && !complete)) return fail("Incomplete HTTP response");
            close_tcp(c, fin);
            return (int)r->used;
        }
        if (segment(c, ACK, NULL, 0)) return -1;
    }
}

static char *append(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}

static char *number(char *p, unsigned value)
{
    unsigned divisor = 1;
    while (value / divisor >= 10) divisor *= 10;
    do {
        *p++ = '0' + (value / divisor) % 10;
        divisor /= 10;
    } while (divisor);
    return p;
}

static char *address(char *p, const byte ip[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        if (i) *p++ = '.';
        p = number(p, ip[i]);
    }
    return p;
}

static void frame_stats(char *out)
{
#ifdef NATIVE_DESKTOP
    /* Base status < 80 bytes. Two decimal uint32s add at most 43. */
    if (tx_errors || rx_errors) {
        char *p = number(append(out + strlen(out), "Frame errors TX "), tx_errors);
        p = number(append(p, " RX "), rx_errors);
        strcpy(p, "\n");
    }
#else
    (void)out;
#endif
}

int net_status(char out[128])
{
    if (!online || lease_expired()) {
        strcpy(out, "Network offline\n");
#ifdef NATIVE_DESKTOP
        char *p = out + strlen(out);
        if (!dynamic) strcpy(p, "No active adapter. Check ethernet0.virtualDev = \"e1000\".\n");
        else if (!nic_connected()) strcpy(p, "e1000: link down. Connect the VMware network adapter.\n");
        else if (acquire.phase == REQUEST) strcpy(p, "e1000: waiting for DHCP ACK.\n");
        else strcpy(p, "e1000: waiting for DHCP. Check VMnet8 DHCP and NAT.\n");
#endif
        frame_stats(out);
        return -1;
    }
    unsigned prefix = 0;
    for (uint32_t m = mask; m; m <<= 1) ++prefix;
    char *p = append(out, dynamic ? "e1000 " : "rtl8139 ");
    p = address(p, local);
    *p++ = '/';
    p = number(p, prefix);
    p = address(append(p, " gateway "), router);
    p = address(append(p, " dns "), resolver);
    strcpy(p, dynamic ? " DHCP\n" : "\n");
    frame_stats(out);
    return 0;
}

int net_vm_host(char out[16])
{
    if (!online || !dynamic) return -1;
    byte host[4];
    put32(host, (read32(local) & mask) + 1);
    *address(out, host) = 0;
    return 0;
}

int net_http(const char *host, unsigned port, const char *path, byte *out, unsigned capacity)
{
    struct connection c;
    if (!port || port > 65535 || !path || *path != '/' || !out || capacity > 0x7fffffffu)
        return fail("Invalid HTTP request");
    for (unsigned i = 0; path[i]; ++i)
        if (i >= 1024 || (byte)path[i] < 33 || (byte)path[i] > 126)
            return fail("Invalid HTTP path");
    if (net_dns(host, c.peer.ip) || net_init() || route(&c.peer)) return -1;
    c.server = port;
    /* At most 1024 path bytes, 254 host bytes and under 100 framing bytes. */
    char request[MSS];
    char *p = append(request, "GET ");
    p = append(p, path);
    p = append(p, " HTTP/1.0\r\nHost: ");
    p = append(p, host);
    if (port != 80) {
        *p++ = ':';
        p = number(p, port);
    }
    p = append(p, "\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n");
    if (connect_tcp(&c)) return -1;
    struct response response = {.out = out, .capacity = capacity};
    int result = exchange(&c, (const byte *)request, (unsigned)(p - request), &response);
    if (result < 0) {
        const char *error = reason;
        segment(&c, RST | ACK, NULL, 0);
        reason = error;
    } else reason = "OK";
    return result;
}
