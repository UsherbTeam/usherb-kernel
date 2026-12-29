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
static unsigned last_flags;
static struct client flow;

unsigned long net_millis(void) { return ms; }
int nic_init(byte addr[6]) { (void)addr; return 0; }
int nic_connected(void) { return 1; }
int nic_is_e1000(void) { return 1; }
int nic_recv(void *buf, unsigned cap) { (void)buf; (void)cap; return 0; }
int nic_send(const void *buf, unsigned n)
{
    const byte *ip = (const byte *)buf + ETH;
    CHECK(n >= ETH + IP + 20 && ip[9] == TCP);
    unsigned total = read16(ip + 2);
    CHECK(total >= IP + 20 && ETH + total <= n);
    CHECK(!checksum(ip + IP, total - IP, pseudo(ip, total - IP)));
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

int main(void)
{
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
