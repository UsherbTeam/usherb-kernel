/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the real synchronous driver with private RAM for its DMA and
   register windows. No PCI probing, I/O ports, or physical device access. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include "../e1000.c"

static unsigned long ms;
static int complete, different_mac, resets;

unsigned long net_millis(void)
{
    if (get(CTRL) & RESET) {
        assert(!(get(TCTL) & ENABLE) && !(get(RCTL) & ENABLE));
        ++resets;
        put(CTRL, 0);
        put(TDT, 0);
        put(RAL, different_mac ? 4 : 2);
        put(RAH, 1u << 31);
    }
    if (complete && get(TDT) == tx_next) {
        unsigned i = (tx_next + TX_COUNT - 1) % TX_COUNT;
        __atomic_store_n(&mem->tx[i].upper, DONE, __ATOMIC_RELEASE);
    }
    return ++ms;
}

static void reserve(void *p, size_t size)
{
    assert(mmap(p, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == p);
}

int main(void)
{
    unsigned char frame[60] = {2};
    reserve(mem, sizeof *mem);
    reserve((void *)(uintptr_t)WINDOW, BAR_BYTES);
    address[0] = 2;
    put(STATUS, LINK_UP);
    assert(configure() && enable_rings());
    running = 1;

    /* Timeout then a late write-back. No descriptor reuse or reset. */
    assert(e1000_send(frame, sizeof frame) < 0 && restart_at && tx_next == 1);
    frame[0] = 8;
    assert(e1000_send(frame, sizeof frame) < 0 && tx_next == 1);
    assert(mem->output[0][0] == 2 && !mem->tx[0].upper);
    mem->tx[0].upper = DONE;
    complete = 1;
    assert(!e1000_send(frame, sizeof frame) && tx_next == 2 && !resets && !restart_at);

    /* A lost write-back must not permanently block later DHCP traffic. */
    complete = 0;
    assert(e1000_send(frame, sizeof frame) < 0 && restart_at);
    ms = restart_at;
    assert(e1000_connected() && resets == 1 && !restart_at);
    assert(!get(TDT) && !tx_next);
    complete = 1;
    for (unsigned i = 0; i < TX_COUNT + 1; ++i)
        assert(!e1000_send(frame, sizeof frame));

    /* Do not attach the existing lease to a different MAC after reset. */
    complete = 0;
    assert(e1000_send(frame, sizeof frame) < 0 && restart_at);
    ms = restart_at;
    different_mac = 1;
    assert(!e1000_connected() && !running && address[0] == 2 && resets == 2);
    assert(!e1000_connected() && resets == 2);
    different_mac = 0;
    ms = restart_at;
    assert(e1000_connected() && resets == 3 && !restart_at);
    puts("E1000 delayed write-back and stalled ring recovery OK");
    return 0;
}
