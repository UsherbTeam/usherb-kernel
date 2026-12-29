/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_NET_H
#define USHERB_NET_H

/* Synchronous, kernel-only API. The caller owns the binary output buffer.
   HTTP returns the exact body size, without adding a NUL terminator. */
int net_init(void);
/* After net_init(), status includes a newline. net_vm_host returns the
   conventional VMnet8 host (network + 1) on E1000, or -1 on RTL8139.
   Both strings are NUL-terminated on success. */
int net_status(char out[128]);
int net_vm_host(char out[16]);
int net_dns(const char *host, unsigned char ip[4]);
int net_http(const char *host, unsigned port, const char *path,
             unsigned char *out, unsigned capacity);
const char *net_error(void);

#ifdef NATIVE_DESKTOP
/* Kernel buffers only. Addresses are four network-order bytes, ports in
   host order. Call net_init() once before use. inet_pump() services all
   sockets without waiting for replies. Serialize with the legacy API. */
int inet_open(int type);
int inet_open_namespace(int type, unsigned netns);
int inet_open_profile(int type, unsigned netns, int profile);
void inet_close(int id);
struct inet_linger { int enabled, seconds; };
int inet_linger_option(int id, int set, struct inet_linger *value);
/* Snapshot only immediately before the final close. A task may wait
   on this generation, never on a reusable fd or socket slot alone. */
unsigned long inet_linger_key(int id, unsigned long *ms);
int inet_linger_pending(unsigned long key);
int inet_bind(int id, const unsigned char ip[4], unsigned port);
/* Guest-only loopback streams. A wildcard listener is never exposed
   to the virtual NIC. Returned accepted IDs own one open reference. */
int inet_listen(int id, unsigned backlog);
int inet_accept(int id, unsigned char ip[4], unsigned *port);
unsigned long inet_generation(int id, int writing);
int inet_connect(int id, const unsigned char ip[4], unsigned port);
int inet_udp_disconnect(int id);
int inet_send(int id, const void *data, unsigned len, const unsigned char *ip, unsigned port);
int inet_recv(int id, void *data, unsigned len, unsigned char *ip, unsigned *port, unsigned flags);
int inet_name(int id, int peer, unsigned char ip[4], unsigned *port);
int inet_error(int id); /* SO_ERROR: positive errno, read and clear */
/* The error queue is separate from pending SO_ERROR. */
struct inet_report {
    unsigned error, code, mtu, port;
    unsigned char destination[4], offender[4];
};
int inet_recverr(int id, int value);
int inet_ip_mtu(int id, int name, int set, int value);
int inet_priority(int id, int set, int *value);
int inet_report(int id, struct inet_report *report);
/* Milliseconds for blocking I/O, -1 reads the current value. */
long inet_timeout_ms(int id, int writing, long ms);
int inet_tcp_option(int id, int level, int name, int set, int value);
/* Common x86-64/i386 prefix through total_retrans of struct tcp_info,
   Linux v6.12 include/uapi/linux/tcp.h (GPL-2.0 WITH Linux-syscall-note). */
struct inet_tcp_info {
    unsigned char state, ca_state, retransmits, probes, backoff, options, scale, flags;
    unsigned rto, ato, snd_mss, rcv_mss, unacked, sacked, lost, retrans, fackets;
    unsigned last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    unsigned pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss;
    unsigned reordering, rcv_rtt, rcv_space, total_retrans;
};
int inet_tcp_info(int id, struct inet_tcp_info *info);
/* Read-only TCP metadata for procfs. No transport pointers leave net.c. */
struct inet_row {
    unsigned local_ip, remote_ip, port, remote, state, tx, rx, retries;
};
int inet_row(int id, unsigned netns, struct inet_row *row);
int inet_shutdown(int id, unsigned how);
int inet_events(int id);
int inet_available(int id);
void inet_pump(void);
int inet_dns_server(unsigned char ip[4]);
#endif

#endif
