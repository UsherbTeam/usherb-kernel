/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_GUEST_NETWORK_H
#define USHERB_GUEST_NETWORK_H
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Bash can be ready before the virtual NIC. Let DHCP finish before libc
   caches an offline resolver configuration. This never renews the lease
   itself or overrides the DNS server selected by the guest. */
static int guest_network_ready(void)
{
    for (unsigned attempt = 0; attempt <= 40; ++attempt) {
        char line[96];
        FILE *f = fopen("/etc/resolv.conf", "r");
        if (!f) break;
        int ready = fgets(line, sizeof line, f) && !strncmp(line, "nameserver ", 11);
        fclose(f);
        if (ready) return 1;
        if (!attempt) puts("Waiting for a network address...");
        if (attempt != 40) usleep(200000);
    }
    fputs("Network offline. Check E1000, NAT and Connect at power on, then run net status.\n", stderr);
    return 0;
}
#endif
