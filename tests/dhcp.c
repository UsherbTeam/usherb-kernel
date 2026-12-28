/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux x86-64 runner, with and without -DNATIVE_DESKTOP. Fake only the
   NIC and clock; the actual DHCP encoder, parser and socket pump run here. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "../net.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "dhcp failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CLIENT 0xc0a83a89u
#define SERVER 0xc0a83afeu
#define ROUTER 0xc0a83a02u
static const byte client_hw[] = {2, 0, 0, 0, 0, 1};
static const byte server_hw[] = {2, 0, 0, 0, 0, 2};
static unsigned long ms = 100;
static unsigned pending, unicast_count, broadcast_count;
static byte frame[ETH + IP + 8 + 300];
static enum { ACCEPT, STALE, REJECT, DROP, SILENT, OLD_ACK } response;
static int cable = 1, fail_tx, fail_rx;
static unsigned init_count, discovers;
static uint32_t client_ip = CLIENT, dns_ip = ROUTER;

unsigned long net_millis(void) { return ms; }
int nic_init(byte addr[6]) { ++init_count; memcpy(addr, client_hw, 6); return 0; }
int nic_connected(void) { return cable; }
int nic_is_e1000(void) { return 1; }

int nic_recv(void *buf, unsigned capacity)
{
    if (fail_rx) { fail_rx = 0; return -1; }
    if (!pending) { ++ms; return 0; }
    CHECK(capacity >= sizeof frame);
    memcpy(buf, frame, sizeof frame);
    pending = 0;
    return sizeof frame;
}

static byte *option(byte *q, unsigned code, uint32_t value)
{
    *q++ = code;
    *q++ = 4;
    put32(q, value);
    return q + 4;
}

int nic_send(const void *buf, unsigned bytes)
{
    if (fail_tx) { fail_tx = 0; return -1; }
    CHECK(cable && !pending && bytes == sizeof frame);
    const byte *eth = buf, *src = eth + ETH, *req = src + IP + 8;
    CHECK(read16(eth + 12) == 0x0800 && !checksum(src, IP, 0));
    CHECK(src[9] == UDP && read16(src + IP) == 68 && read16(src + IP + 2) == 67);
    CHECK(!checksum(src + IP, 308, pseudo(src, 308)));
    CHECK(!memcmp(req + 28, client_hw, 6) && req[240] == 53 && req[241] == 1);
    int renewing = read32(src + 12) != 0;
    if (renewing) {
        CHECK(read32(src + 12) == client_ip && read32(req + 12) == client_ip);
        CHECK(req[242] == REQUEST && !read16(req + 10));
        for (unsigned i = 240; i < 300 && req[i] != 255;) {
            unsigned code = req[i++];
            CHECK(code != 50 && code != 54);
            if (code) {
                CHECK(i < 300 && req[i] < 300 - i);
                i += 1 + req[i];
            }
        }
        if (read32(src + 16) == SERVER) {
            CHECK(!memcmp(eth, server_hw, 6));
            ++unicast_count;
        } else {
            CHECK(read32(src + 16) == UINT32_MAX && !memcmp(eth, broadcast, 6));
            ++broadcast_count;
        }
        if (response == DROP) return 0;
    } else {
        CHECK(!read32(req + 12) && read32(src + 16) == UINT32_MAX);
        if (req[242] == DISCOVER) ++discovers;
        if (response == SILENT) return 0;
    }

    unsigned type = req[242] == DISCOVER ? OFFER : renewing && response == REJECT ? NAK : DHCP_ACK;
    int broad = !renewing || type == NAK || read32(src + 16) == UINT32_MAX;
    memset(frame, 0, sizeof frame);
    memcpy(frame, broad ? broadcast : client_hw, 6);
    memcpy(frame + 6, server_hw, 6);
    put16(frame + 12, 0x0800);
    byte *ip = frame + ETH, *udp = ip + IP, *p = udp + 8;
    ip[0] = 0x45; ip[8] = 64; ip[9] = UDP;
    put16(ip + 2, IP + 308);
    put32(ip + 12, SERVER);
    put32(ip + 16, broad ? UINT32_MAX : client_ip);
    put16(ip + 10, checksum(ip, IP, 0));
    put16(udp, 67); put16(udp + 2, 68); put16(udp + 4, 308);
    p[0] = 2; p[1] = 1; p[2] = 6;
    int stale = (renewing && response == STALE) || (type == DHCP_ACK && response == OLD_ACK);
    put32(p + 4, read32(req + 4) ^ stale);
    if (type != NAK) put32(p + 16, client_ip);
    memcpy(p + 28, client_hw, 6);
    put32(p + 236, 0x63825363);
    p[240] = 53; p[241] = 1; p[242] = type;
    byte *q = option(p + 243, 54, SERVER);
    if (type != NAK) {
        q = option(q, 51, 20);
        q = option(q, 58, 9);
        q = option(q, 59, 17);
        if (!renewing) {
            q = option(q, 1, 0xffffff00u);
            q = option(q, 3, ROUTER);
            q = option(q, 6, dns_ip);
        }
    }
    *q = 255;
    unsigned check = checksum(udp, 308, pseudo(ip, 308));
    put16(udp + 6, check ? check : 0xffff);
    pending = 1;
    return 0;
}

int main(void)
{
#ifdef NATIVE_DESKTOP
    /* Match the supervisor reservation in this test process only. Never
       replace an existing mapping or depend on a privileged host setup. */
    CHECK(mmap(pool, sizeof *pool, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == pool);
#endif
    CHECK(!net_init() && read32(local) == CLIENT && read32(resolver) == ROUTER);
    CHECK(expires == ms + 20000);
#ifdef NATIVE_DESKTOP
    /* Idle browser, no descriptors open. T1 uses the server's timer. */
    ms += 9000;
    inet_pump();
    CHECK(unicast_count == 1 && expires == ms + 20000);
    byte ip[4];
    CHECK(!inet_dns_server(ip) && read32(ip) == ROUTER);
    int id = inet_open(DGRAM);
    CHECK(id >= 0 && !inet_connect(id, ip, 53));
    /* Simulate a lost transmit completion, an RX error and a failed
       reply to an incoming ARP request during an unrelated DNS session. */
    unsigned requests = discovers;
    unsigned long original = expires;
    fail_tx = 1;
    CHECK(arp(router, NULL) < 0 && !fail_tx && online);
    fail_rx = 1;
    inet_pump();
    CHECK(!fail_rx && online && !inet_error(id));
    memset(frame, 0, sizeof frame);
    memcpy(frame, broadcast, 6);
    memcpy(frame + 6, server_hw, 6);
    put16(frame + 12, 0x0806);
    byte *a = frame + ETH;
    put16(a, 1); put16(a + 2, 0x0800);
    a[4] = 6; a[5] = 4;
    put16(a + 6, 1);
    memcpy(a + 8, server_hw, 6);
    put32(a + 14, ROUTER);
    put32(a + 24, CLIENT);
    pending = fail_tx = 1;
    inet_pump();
    CHECK(!pending && !fail_tx && online && tx_errors == 2 && rx_errors == 1);
    CHECK(!inet_error(id) && !inet_dns_server(ip) && read32(ip) == ROUTER);
    CHECK(expires == original && discovers == requests);
    char status[128];
    CHECK(!net_status(status));
    char *stats = strchr(status, '\n');
    CHECK(stats && !strcmp(stats + 1, "Frame errors TX 2 RX 1\n"));
    response = STALE;
    ms += 9000;
    inet_pump();
    CHECK(unicast_count == 2 && expires == ms + 11000);
    response = ACCEPT;
    ms += 8000;
    inet_pump();
    CHECK(broadcast_count == 1 && expires == ms + 20000);
    unsigned port;
    CHECK(!inet_name(id, 1, ip, &port) && port == 53 && !inet_error(id));

    /* Silence cannot extend a lease. An explicit matching NAK revokes
       even a freshly acquired address before its deadline. */
    response = DROP;
    unsigned long deadline = expires;
    ms = deadline - 11000; inet_pump();
    ms = deadline - 3000; inet_pump();
    ms = deadline; inet_pump();
    CHECK(inet_dns_server(ip) == -101 && inet_error(id) == 101);
    inet_close(id);
    CHECK(!net_init());
    response = REJECT;
    ms += 9000;
    inet_pump();
    CHECK(inet_dns_server(ip) == -101 && ms < expires);
    /* Even with no open descriptors the scheduler observes cable loss.
       net_init is never needed to reconnect, nor is the NIC reprobed. */
    response = ACCEPT;
    for (int i = 0; i < 3; ++i) inet_pump();
    CHECK(online && !inet_dns_server(ip));
    cable = 0;
    ms += 200;
    inet_pump();
    CHECK(!online && inet_dns_server(ip) == -101);
    unsigned before = discovers;
    for (int i = 0; i < 50; ++i) { ms += 10; inet_pump(); }
    CHECK(!online && discovers == before);

    /* A silent DHCP server must not cause a blocking loop or a flood. */
    cable = 1;
    response = SILENT;
    ms += 100;
    unsigned long start = ms;
    for (int i = 0; i < 50; ++i) { ms += 10; inet_pump(); }
    CHECK(!online && discovers == before + 1 && ms - start < 600);

    /* Require a new ACK before publishing the replacement address/DNS. */
    response = OLD_ACK;
    client_ip = CLIENT + 1;
    dns_ip = ROUTER + 1;
    ms += 1100;
    for (int i = 0; i < 3; ++i) inet_pump();
    CHECK(discovers == before + 2 && inet_dns_server(ip) == -101);
    response = ACCEPT;
    ms += 2100;
    for (int i = 0; i < 3; ++i) inet_pump();
    CHECK(online && !inet_dns_server(ip) && read32(ip) == dns_ip);
    CHECK(read32(local) == client_ip && expires == ms + 20000 && init_count == 1);

    /* An attached socket must report the loss, even on a short second
       outage, and an explicit status query must not reinitialize the NIC. */
    id = inet_open(DGRAM);
    CHECK(id >= 0 && !inet_connect(id, ip, 53));
    cable = 0;
    inet_pump();
    CHECK(!online && inet_error(id) == 101 && net_init() < 0);
    inet_close(id);
    cable = 1;
    ms += 110;
    for (int i = 0; i < 3; ++i) inet_pump();
    CHECK(online && init_count == 1);
    CHECK(!munmap(pool, sizeof *pool));
    puts("DHCP renewal OK");
#else
    ms = expires;
    CHECK(!net_init() && expires == ms + 20000);
    puts("DHCP acquire OK");
#endif
    return 0;
}
