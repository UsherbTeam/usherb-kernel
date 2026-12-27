/* SPDX-License-Identifier: GPL-2.0-only */
/* Deterministic host test. Only time and the NIC are simulated. */
#include <stdio.h>
#include <stdlib.h>
#include "../net.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "tcptimers failed line %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)

static unsigned long ms;
static unsigned sends;
static uint32_t last_seq;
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

int main(void)
{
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
