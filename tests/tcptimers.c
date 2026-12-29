/* SPDX-License-Identifier: GPL-2.0-only */
/* Deterministic host test. Only time and the NIC are simulated. */
#include <stdio.h>
#include <stdlib.h>
#define USHERB_INET_HOST_TEST 1
#include "../net.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "tcptimers failed line %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)

static unsigned long ms;
static unsigned sends;
static uint32_t last_seq;
static unsigned last_flags, last_df;
static byte last_udp[IP + 8];
static unsigned udp_cost_ms, udp_ports[4];
static struct client flow;

unsigned long net_millis(void) { return ms; }
int nic_init(byte addr[6]) { (void)addr; return 0; }
int nic_connected(void) { return 1; }
int nic_is_e1000(void) { return 1; }
int nic_recv(void *buf, unsigned cap) { (void)buf; (void)cap; return 0; }
int nic_send(const void *buf, unsigned n)
{
    const byte *ip = (const byte *)buf + ETH;
    CHECK(n >= ETH + IP + 8 && (ip[9] == TCP || ip[9] == UDP));
    unsigned total = read16(ip + 2);
    CHECK(total >= IP + (ip[9] == TCP ? 20u : 8u) && ETH + total <= n);
    CHECK(!checksum(ip, IP, 0) && !checksum(ip + IP, total - IP, pseudo(ip, total - IP)));
    last_df = read16(ip + 6) & 0x4000;
    if (ip[9] == UDP) {
        if (sends < 4) udp_ports[sends] = read16(ip + IP + 2);
        ms += udp_cost_ms;
        memcpy(last_udp, ip, sizeof last_udp);
        ++sends;
        return 0;
    }
    last_seq = read32(ip + IP + 4);
    last_flags = ip[IP + 13];
    ++sends;
    return 0;
}

static void reset(void)
{
    memset(&flow, 0, sizeof flow);
    flow.type = STREAM;
    flow.phase = ESTABLISHED;
    flow.tcp.next = 500;
    flow.tcp.una = 700;
    flow.tcp.window = flow.tcp.congestion = 4096;
    flow.tcp.mss = MSS;
    ms = sends = 0;
}

static void tick(unsigned long now)
{
    ms = now;
    drive_tcp(&flow, ms);
}

static void reply(unsigned long now, uint32_t ack)
{
    ms = now;
    byte p[20] = {0};
    put32(p + 4, flow.tcp.next);
    put32(p + 8, ack);
    p[12] = 5 << 4;
    p[13] = ACK;
    put16(p + 14, 4096);
    tcp_input(&flow, p, sizeof p);
}

static void tcp_stats(void)
{
    struct inet_tcp_info info;
    reset();
    flow.tcp.output.size = 4;
    tick(0);
    tcp_snapshot(&flow, &info);
    CHECK(info.state == 1 && info.snd_mss == MSS && info.unacked == 1 && !info.rtt);
    reply(24, 704);
    tcp_snapshot(&flow, &info);
    CHECK(info.rtt == 24000 && info.rttvar == 12000 && !info.unacked);
    flow.tcp.output.size = 4;
    tick(30);
    reply(62, 708);
    tcp_snapshot(&flow, &info);
    CHECK(info.rtt == 25000 && info.rttvar == 11000);
    /* Retransmission invalidates the outstanding time sample. */
    flow.tcp.output.size = 4;
    tick(70);
    tick(570);
    tcp_snapshot(&flow, &info);
    CHECK(info.total_retrans == 1 && info.backoff == 1 && info.rto == 1000000);
    reply(588, 712);
    tcp_snapshot(&flow, &info);
    CHECK(info.rtt == 25000 && info.rttvar == 11000 && !info.backoff && !info.unacked);
    puts("TCP_INFO MSS, timing, retransmission and ACK accounting OK");
}

static void linger_transport(void)
{
    reset();
    unsigned long ms_wait;
    int id = inet_open(STREAM);
    CHECK(id >= 0);
    struct client *s = client(id);
    *s = flow;
    struct inet_linger option = {1, 0};
    CHECK(!inet_linger_option(id, 1, &option));
    CHECK(!inet_linger_key(id, &ms_wait));
    s->tcp.output.size = 4;
    inet_close(id);
    CHECK(sends == 1 && (last_flags & (RST | FIN)) == RST && !clients);

    reset();
    CHECK(inet_open(STREAM) == id);
    *s = flow;
    option.seconds = 2;
    CHECK(!inet_linger_option(id, 1, &option));
    unsigned long key = inet_linger_key(id, &ms_wait);
    CHECK(key && ms_wait == 2000 && !inet_linger_pending(key));
    inet_close(id);
    CHECK(!client(id) && inet_linger_pending(key));
    CHECK(sends == 1 && (last_flags & (RST | FIN)) == FIN);
    byte pkt[20] = {0};
    put32(pkt + 4, s->tcp.next);
    put32(pkt + 8, s->tcp.una + 1);
    pkt[12] = 5 << 4;
    pkt[13] = ACK;
    put16(pkt + 14, 4096);
    tcp_input(s, pkt, sizeof pkt);
    CHECK(s->tcp.ack_fin && !inet_linger_pending(key));
    release_client(s);

    CHECK(inet_open(STREAM) == id);
    *s = flow;
    CHECK(!inet_linger_option(id, 1, &option));
    unsigned long reused = inet_linger_key(id, &ms_wait);
    inet_close(id);
    CHECK(reused && reused != key && !inet_linger_pending(key) && inet_linger_pending(reused));
    broken(s, 104);
    CHECK(!inet_linger_pending(reused) && !clients);
    puts("TCP abortive close, FIN ACK, reset and linger slot reuse OK");
}

static void namespace_transport(void)
{
    reset();
    const byte loop[] = {127,0,0,1}, wildcard[] = {0,0,0,0};
    const byte external[] = {192,0,2,9};
    int a = inet_open(STREAM), b = inet_open_namespace(STREAM, 123);
    CHECK(a >= 0 && b >= 0 && !inet_bind(a, loop, 30616) && !inet_listen(a, 2));
    int c = inet_open_namespace(STREAM, 123);
    CHECK(c >= 0 && inet_connect(c, loop, 30616) == -111);
    CHECK(!inet_bind(b, wildcard, 30616) && !inet_listen(b, 2));
    CHECK(!inet_connect(c, loop, 30616));
    int peer = inet_accept(b, NULL, NULL);
    CHECK(peer >= 0 && client(peer)->netns == 123 && inet_accept(a, NULL, NULL) == -11);
    struct inet_row row, other;
    CHECK(!inet_row(a, 123, &row) && inet_row(a, 0, &row) && row.state == 10);
    CHECK(row.port == 30616 && !row.remote && row.local_ip == 0x0100007F);
    CHECK(!inet_row(c, 0, &row) && !inet_row(peer, 0, &row));
    CHECK(inet_row(c, 123, &row) && inet_row(peer, 123, &other));
    CHECK(row.state == 1 && other.state == 1 && row.port == other.remote &&
          row.remote == other.port && row.local_ip == other.remote_ip &&
          row.remote_ip == other.local_ip && row.port != other.port);
    CHECK(inet_send(c, "req", 3, NULL, 0) == 3 && inet_row(peer, 123, &row) && row.rx == 3);
    int d = inet_open_namespace(DGRAM, 123);
    CHECK(d >= 0 && !inet_bind(d, wildcard, 30616));
    CHECK(!inet_row(d, 123, &row));
    CHECK(!port_used(DGRAM, 30616) && !find_client(DGRAM, 30616, external, 53));
    CHECK(inet_connect(d, external, 53) == -101);
    CHECK(inet_send(d, "x", 1, external, 53) == -101);
    inet_close(d);
    inet_close(c);
    inet_close(peer);
    inet_close(b);
    inet_close(a);
    CHECK(!clients && !sends);
    puts("per-namespace TCP, UDP and NIC isolation OK");
}

static void datagram_transport(void)
{
    reset();
    const byte one[] = {127,0,0,1}, two[] = {127,0,0,2}, any[] = {0,0,0,0};
    const byte remote[] = {192,0,2,9};
    int a = inet_open(DGRAM), b = inet_open_namespace(DGRAM, 321);
    int c = inet_open_namespace(DGRAM, 321), d = inet_open_namespace(DGRAM, 321);
    CHECK(a >= 0 && b >= 0 && c >= 0 && d >= 0);
    CHECK(!inet_bind(a, one, 31204) && !inet_bind(b, any, 31204));
    CHECK(!inet_bind(c, two, 31205));
    CHECK(!find_client(DGRAM, 31204, remote, 53));
    CHECK(inet_send(c, "x", 1, remote, 53) == -101);
    CHECK(!inet_connect(c, one, 31204));
    CHECK(!inet_connect(b, two, 31205));
    CHECK(inet_send(d, "wrong", 5, one, 31204) == 5);
    CHECK(!(inet_events(b) & IN));
    CHECK(inet_send(c, "ping", 4, NULL, 0) == 4);
    CHECK(!(inet_events(a) & IN) && (inet_events(b) & IN));
    inet_invalidate();
    unsigned port;
    byte addr[4];
    char data[8];
    CHECK(inet_recv(b, data, 2, addr, &port, 2 | 32) == 4 && !memcmp(data, "pi", 2));
    CHECK(!memcmp(addr, two, 4) && port == 31205);
    CHECK(inet_recv(b, data, 8, NULL, NULL, 0) == 4 && !memcmp(data, "ping", 4));
    for (unsigned i = 0; i < QUEUE + 1; ++i)
        CHECK(inet_send(b, NULL, 0, NULL, 0) == 0);
    CHECK(inet_generation(c, 0) == QUEUE);
    for (unsigned i = 0; i < QUEUE; ++i)
        CHECK(inet_recv(c, data, 8, NULL, NULL, 0) == 0);
    CHECK(inet_recv(c, data, 8, NULL, NULL, 0) == -11);
    inet_close(b);
    CHECK(inet_recverr(c, 1) == 1);
    CHECK(inet_send(c, "late", 4, NULL, 0) == 4 && (inet_events(c) & ERR));
    struct inet_report r;
    CHECK(!inet_report(c, &r) && r.error == 111 && r.code == 3 && r.port == 31204);
    CHECK(!memcmp(r.destination, one, 4) && inet_error(c) == 0);
    CHECK(!(inet_events(a) & IN));
    inet_close(c);
    inet_close(d);
    inet_close(a);
    CHECK(!clients && !sends);
    puts("guest-only UDP, namespaces, peer filter, error queue and DHCP isolation OK");
}

static void local_transport(void)
{
    reset();
    const byte loop[] = {127,0,0,1}, other[] = {127,0,0,2}, wildcard[] = {0,0,0,0};
    const byte external[] = {192,0,2,9};
    int listener = inet_open(STREAM);
    CHECK(listener >= 0 && !inet_bind(listener, wildcard, 30120) && !inet_listen(listener, 1));
    int pri = 6;
    CHECK(!inet_priority(listener, 1, &pri));
    CHECK(!find_client(STREAM, 30120, external, 23100));
    int a = inet_open(STREAM), b = inet_open(STREAM);
    CHECK(a >= 0 && b >= 0 && !inet_bind(a, other, 23100));
    CHECK(inet_connect(a, external, 443) == -101);
    CHECK(!inet_connect(a, loop, 30120));
    CHECK(inet_connect(b, loop, 30120) == -11);
    CHECK(!find_client(STREAM, 23100, loop, 30120));
    CHECK(!inet_tcp_option(a, 1, 7, 1, 2048));
    byte bytes[8192], copy[4096], remote[4];
    unsigned port;
    for (unsigned i = 0; i < sizeof bytes; ++i) bytes[i] = (byte)(i * 13 + 1);
    CHECK(inet_send(a, bytes, sizeof bytes, NULL, 0) == 4096);
    CHECK(inet_send(a, bytes, 1, NULL, 0) == -11 && !(inet_events(a) & OUT));
    /* Neither loss of the DHCP lease nor a new lease can reset local IPC. */
    inet_invalidate();
    CHECK(inet_events(listener) & IN);
    int end = inet_accept(listener, remote, &port);
    CHECK(end >= 0 && port == 23100 && !memcmp(remote, other, 4));
    pri = 0;
    CHECK(!inet_priority(end, 0, &pri) && pri == 6);
    CHECK(!inet_priority(a, 0, &pri) && !pri);
    CHECK(!inet_name(end, 0, remote, &port) && port == 30120 && !memcmp(remote, loop, 4));
    CHECK(!inet_connect(b, loop, 30120));
    CHECK(inet_recv(end, copy, sizeof copy, NULL, NULL, 0) == 4096);
    CHECK(!memcmp(copy, bytes, sizeof copy) && (inet_events(a) & OUT));
    for (int j = 0; j < 65; ++j) {
        CHECK(inet_send(a, bytes, 3037, NULL, 0) == 3037);
        CHECK(inet_recv(end, copy, sizeof copy, NULL, NULL, 0) == 3037);
        CHECK(!memcmp(copy, bytes, 3037));
    }
    inet_close(listener);
    CHECK(inet_error(b) == 104 && !inet_error(b));
    CHECK(inet_send(b, bytes, 1, NULL, 0) == -32);
    CHECK(!inet_shutdown(a, 1) && (inet_events(end) & RDHUP));
    CHECK(inet_recv(end, copy, 1, NULL, NULL, 0) == 0);
    CHECK(inet_send(end, bytes, 1, NULL, 0) == 1);
    inet_close(end);
    CHECK(inet_recv(a, copy, 1, NULL, NULL, 0) == 1);
    CHECK(inet_recv(a, copy, 1, NULL, NULL, 0) == 0);
    inet_close(a);
    inet_close(b);
    CHECK(!clients && !sends);
    for (unsigned i = 0; i < 2 * CLIENTS; ++i) {
        listener = inet_open(STREAM);
        a = inet_open(STREAM);
        CHECK(!inet_bind(listener, loop, 30120) && !inet_listen(listener, 0));
        CHECK(inet_connect(a, other, 30120) == -111);
        CHECK(!inet_connect(a, loop, 30120));
        inet_close(a);
        b = inet_open(STREAM); /* reuse the slot before accepting */
        CHECK(b == a);
        end = inet_accept(listener, NULL, NULL);
        CHECK(end >= 0 && inet_send(end, bytes, 1, NULL, 0) == -32);
        inet_close(listener);
        inet_close(end);
        inet_close(b);
        CHECK(!clients && !sends);
    }
    puts("guest-only TCP loopback, lease isolation, backpressure and slot reuse OK");
}

/* This fixture uses only the simulated NIC above. Keep the DF setting
   of a queued datagram and honour path feedback only for its own peer. */
static void path_discovery(void)
{
    reset();
    const byte peer[] = {192, 0, 2, 9}, gateway[] = {192, 0, 2, 1};
    byte payload[1300] = {0}, feedback[8 + sizeof last_udp] = {3, 4};
    put32(local, 0xc0000202);
    mask = 0xffffff00;
    online = 1;
    struct neighbor *arp = &pool->arp[0];
    *arp = (struct neighbor){.ip = read32(peer), .expires = 900000, .attempts = 1};
    int id = inet_open(DGRAM);
    byte src[4];
    unsigned port;
    CHECK(id >= 0 && !inet_connect(id, peer, 0));
    CHECK(!inet_name(id, 0, src, &port) && port && !memcmp(src, local, 4));
    CHECK(inet_name(id, 1, src, &port) == -107);
    CHECK(inet_send(id, payload, 1, NULL, 0) == -89 && !sends);
    CHECK(!inet_udp_disconnect(id));
    CHECK(!inet_name(id, 0, src, &port) && !port && !read32(src) && !sends);
    CHECK(!inet_connect(id, peer, 27015));
    CHECK(inet_ip_mtu(id, 10, 0, 0) == MTU_WANT);
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && !sends);
    CHECK(inet_udp_disconnect(id) == -11);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_DONT));
    arp->attempts = 0;
    drive_udp(client(id), ms);
    CHECK(sends == 1 && last_df);
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && !last_df);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_DO));
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && last_df);
    memcpy(feedback + 8, last_udp, sizeof last_udp);
    put16(feedback + 6, 1200);
    put16(feedback + 2, checksum(feedback, sizeof feedback, 0));
    unreachable(feedback, sizeof feedback, gateway);
    CHECK(inet_error(id) == 90 && inet_ip_mtu(id, 14, 0, 0) == 1200);
    CHECK(inet_send(id, payload, 1173, NULL, 0) == -90);
    CHECK(inet_send(id, payload, 1172, NULL, 0) == 1172 && last_df);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_WANT));
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && !last_df);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_PROBE));
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && last_df);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_INTERFACE));
    unreachable(feedback, sizeof feedback, gateway);
    CHECK(!inet_error(id) && inet_ip_mtu(id, 14, 0, 0) == LINK_MTU);
    CHECK(inet_send(id, payload, 1300, NULL, 0) == 1300 && !last_df);
    CHECK(!inet_ip_mtu(id, 10, 1, MTU_DO));
    ms = 600001;
    CHECK(inet_ip_mtu(id, 14, 0, 0) == LINK_MTU);
    unreachable(feedback, sizeof feedback, gateway);
    CHECK(inet_ip_mtu(id, 14, 0, 0) == 1200);
    CHECK(!inet_connect(id, peer, 27016));
    CHECK(inet_ip_mtu(id, 14, 0, 0) == LINK_MTU);
    unreachable(feedback, sizeof feedback, gateway);
    CHECK(!inet_error(id) && inet_ip_mtu(id, 14, 0, 0) == LINK_MTU);
    inet_close(id);
    *arp = (struct neighbor){0};
    online = mask = 0;
    put32(local, 0);
    reset();
    flow.mtu_mode = MTU_WANT;
    acknowledge(&flow);
    CHECK(sends == 1 && last_df);
    flow.mtu_mode = MTU_DONT;
    acknowledge(&flow);
    CHECK(sends == 2 && !last_df);
    puts("IPv4 DF, queued UDP, path MTU bounds, expiry and peer isolation OK");
}

/* Hold all senders behind one unresolved neighbor to force contention.
   A 3 ms mock NIC then exhausts the 2 ms budget after a single send. */
static void priority_transport(void)
{
    reset();
    const byte peer[] = {192, 0, 2, 8};
    put32(local, 0xc0000202);
    mask = 0xffffff00;
    online = 1;
    int id[4], priority[] = {2, 6, 0, 6};
    for (unsigned i = 0; i < 4; ++i) {
        id[i] = inet_open(DGRAM);
        CHECK(id[i] >= 0 && !inet_priority(id[i], 1, &priority[i]));
    }
    for (unsigned slow = 0; slow < 2; ++slow) {
        sends = 0;
        udp_cost_ms = slow * 3;
        struct neighbor *arp = &pool->arp[0];
        *arp = (struct neighbor){.ip = read32(peer), .expires = 900000, .attempts = 1};
        for (unsigned i = 0; i < 4; ++i)
            CHECK(inet_send(id[i], "x", 1, peer, 3000 + i) == 1 && !sends);
        arp->attempts = 0;
        inet_pump();
        if (slow) {
            CHECK(sends == 1);
            inet_pump();
            inet_pump();
            inet_pump();
        }
        CHECK(sends == 4 && udp_ports[0] == 3001);
        CHECK(udp_ports[1] == (slow ? 3002u : 3003u));
        CHECK(udp_ports[2] == (slow ? 3000u : 3002u));
        CHECK(udp_ports[3] == (slow ? 3003u : 3000u));
    }
    for (unsigned i = 0; i < 4; ++i) inet_close(id[i]);
    pool->arp[0] = (struct neighbor){0};
    udp_cost_ms = online = mask = 0;
    put32(local, 0);
    puts("SO_PRIORITY transmit order and round-robin under NIC pressure OK");
}

int main(void)
{
    path_discovery();
    priority_transport();
    tcp_stats();
    namespace_transport();
    linger_transport();
    datagram_transport();
    local_transport();
    reset();
    flow.tcp.keepalive = 1;
    flow.tcp.keepidle = 2;
    flow.tcp.keepintvl = 1;
    flow.tcp.keepcnt = 2;
    tick(1999); CHECK(!sends);
    tick(2000); CHECK(sends == 1 && last_seq == 699 && !flow.tcp.flight);
    reply(2010, 700);
    tick(4009); CHECK(sends == 1);
    tick(4010); CHECK(sends == 2);
    tick(5010); CHECK(sends == 3 && !flow.error);
    tick(6010); CHECK(flow.phase == FAILED && flow.error == 110);

    /* Progress restarts TCP_USER_TIMEOUT, duplicate ACKs do not. */
    reset();
    flow.tcp.user_timeout = 300;
    flow.tcp.output.size = 4;
    tick(0); CHECK(sends == 1 && last_seq == 700);
    reply(200, 702);
    reply(490, 702);
    tick(499); CHECK(flow.tcp.flight == 2 && !flow.error);
    tick(500); CHECK(flow.error == 110);

    reset();
    flow.tcp.user_timeout = 300;
    flow.tcp.window = 0;
    flow.tcp.output.size = 1;
    tick(0); tick(300);
    CHECK(!sends && flow.error == 110);
    puts("tcptimers OK");
    return 0;
}
