/* SPDX-License-Identifier: GPL-2.0-only */
/* QEMU PC, PCI RTL8139 in its legacy (non-C+) mode. The kernel is
   identity mapped below 4 MiB, so BSS addresses are also PCI DMA addresses. */
#include <stdint.h>
#include "rtl8139.h"
#include "e1000.h"
#include "string.h"

enum {
    PCI_ADDRESS = 0xcf8, PCI_DATA = 0xcfc,
    TX_STATUS = 0x10, TX_ADDRESS = 0x20, RX_ADDRESS = 0x30,
    COMMAND = 0x37, CAPR = 0x38, IMR = 0x3c, ISR = 0x3e,
    TX_CONFIG = 0x40, RX_CONFIG = 0x44, MEDIA = 0x58,
    RESET = 0x10, ENABLE = 0x0c, EMPTY = 1, LINK_DOWN = 4,
    RX_OK = 1, RX_ERROR = 2, TX_DONE = 4, TX_ERROR = 8,
    RX_OVERFLOW = 0x10, FIFO_OVERFLOW = 0x40, PCI_ERROR = 0x8000,
    HOST_OWNS = 0x2000, SENT = 0x8000,
    RING = 32768, SLOTS = 4, HEADER = 14, MAX_FRAME = 1514, MIN_FRAME = 60
};

static uint32_t rx[RING / 4] __attribute__((aligned(256)));
static uint8_t tx[SLOTS][1536] __attribute__((aligned(256)));
static uint16_t port;
static unsigned cursor, slot;

/* x86 has coherent PCI DMA. The compiler barriers keep normal memory
   accesses on the correct side of the I/O that transfers ownership. */
static inline uint8_t in8(uint16_t p) {
    uint8_t v;
    __asm__ volatile ("inb %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}

static inline uint16_t in16(uint16_t p) {
    uint16_t v;
    __asm__ volatile ("inw %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}

static inline uint32_t in32(uint16_t p) {
    uint32_t v;
    __asm__ volatile ("inl %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}

static inline void out8(uint16_t p, uint8_t v) {
    __asm__ volatile ("outb %0,%1" :: "a"(v), "Nd"(p) : "memory");
}

static inline void out16(uint16_t p, uint16_t v) {
    __asm__ volatile ("outw %0,%1" :: "a"(v), "Nd"(p) : "memory");
}

static inline void out32(uint16_t p, uint32_t v) {
    __asm__ volatile ("outl %0,%1" :: "a"(v), "Nd"(p) : "memory");
}

static uint64_t ticks(void) {
    uint32_t lo, hi;
    __asm__ volatile ("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

#ifdef NATIVE_DESKTOP
static unsigned pit_khz;

unsigned measured_tsc_khz(void) {
    (void)net_millis(); /* initialize the shared timer once */
    return pit_khz;
}
#endif

/* PIT channel 2, mode 0, 11932 counts at 1193182 Hz ~= 10 ms. Leave
   channel 0 (console timer) alone. Prefer the least delayed sample. */
static uint64_t calibrate(void) {
    const uint16_t count = 11932;
    uint8_t control = in8(0x61);
    uint64_t best = 0;
    for (unsigned sample = 0; sample < 3; ++sample) {
        out8(0x61, control & ~3u);
        out8(0x43, 0xb0);
        out8(0x42, count & 255);
        out8(0x42, count >> 8);
        uint64_t start = ticks();
        out8(0x61, (control & ~2u) | 1);
        for (unsigned n = 0; n < 250000; ++n) {
            if (!(in8(0x61) & 0x20)) continue;
            uint64_t rate = (ticks() - start) / 10;
            if (rate >= 10000 && rate <= 10000000 && (!best || rate < best))
                best = rate;
            break;
        }
    }
    out8(0x61, control);
#ifdef NATIVE_DESKTOP
    /* Ticks per millisecond are kHz. Keep timer fallback values private. */
    pit_khz = (unsigned)best;
#endif
    return best ? best : 1000000;   /* approximate 1 GHz if the PIT is absent */
}

unsigned long net_millis(void) {
    static uint64_t rate, epoch, last;
    if (!rate) {
        rate = calibrate();
        epoch = ticks();
    }
    uint64_t now = ticks();
    if (now >= epoch && (now - epoch) / rate > last)
        last = (now - epoch) / rate;
    return last;
}

/* Legacy PCI configuration mechanism 1, bus zero only. The firmware
   assigns the 256-byte I/O BAR. Do not write PCI status (write-one-clear). */
static uint16_t find_card(void) {
    for (unsigned fn = 0; fn < 32 * 8; ++fn) {
        uint32_t select = 0x80000000u | (fn << 8);
        out32(PCI_ADDRESS, select);
        if (in32(PCI_DATA) != 0x813910ec) continue;
        out32(PCI_ADDRESS, select | 0x10);
        uint32_t bar = in32(PCI_DATA);
        if (!(bar & 1)) continue;
        uint32_t base = bar & ~3u;
        if (!base || base > 0xff00 || (base & 255)) continue;
        out32(PCI_ADDRESS, select | 4);
        out16(PCI_DATA, in16(PCI_DATA) | 5); /* I/O decode and bus master */
        if ((in16(PCI_DATA) & 5) == 5) return (uint16_t)base;
    }
    return 0;
}

static int offline(void) {
    if (port) {
        out16(port + IMR, 0);
        out8(port + COMMAND, 0);
        port = 0;
    }
    return -1;
}

static int reset_card(void) {
    unsigned long start = net_millis();
    out8(port + COMMAND, RESET);
    for (unsigned n = 0; in8(port + COMMAND) & RESET; ++n) {
        if (n >= 250000 || net_millis() - start >= 100) return offline();
        __asm__ volatile ("pause");
    }
    if (in8(port + MEDIA) & LINK_DOWN) return offline();

    cursor = slot = 0;
    out16(port + IMR, 0);
    out16(port + ISR, 0xffff);
    out32(port + RX_ADDRESS, (uint32_t)(uintptr_t)rx);
    for (unsigned i = 0; i < SLOTS; ++i)
        out32(port + TX_ADDRESS + 4*i, (uint32_t)(uintptr_t)tx[i]);

    /* 32 KiB wrapping receive ring, unlimited DMA, whole frames, only
       unicast to our own MAC and broadcast (e.g. ARP). */
    out32(port + RX_CONFIG, (7u << 13) | (2u << 11) | (7u << 8) | 0x0a);
    out16(port + CAPR, 0xfff0);
    out8(port + COMMAND, ENABLE);
    out32(port + TX_CONFIG, (3u << 24) | (6u << 8)); /* 96-bit gap, CRC on */
    uint8_t cmd = in8(port + COMMAND);
    if (cmd == 0xff || (cmd & ENABLE) != ENABLE) return offline();
    return 0;
}

static int rtl_init(unsigned char mac[6]) {
    port = find_card();
    if (!port || reset_card() < 0) return -1;
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i) {
        mac[i] = in8(port + i);
        any |= mac[i];
    }
    if (!any || (mac[0] & 1)) return offline();
    return 0;
}

/* Keep RTL8139 first for existing QEMU machines. An E1000 may also
   live behind a PCI bridge on VMware Workstation. */
static int intel;

int nic_connected(void) {
    return intel ? e1000_connected() : port && !(in8(port + MEDIA) & LINK_DOWN);
}

int nic_is_e1000(void) { return intel; }

int nic_init(unsigned char mac[6]) {
    if (!mac) return -1;
    uint32_t saved = in32(PCI_ADDRESS);
    int rc = rtl_init(mac);
    intel = 0;
    if (rc < 0) {
        rc = e1000_init(mac);
        intel = rc == 0;
    }
    out32(PCI_ADDRESS, saved);
    return rc;
}

static int recover(void) {
    /* A reset also brings our slot number and DMA cursor back in sync.
       The failed frame is lost, so let the transport decide on a retry. */
    reset_card();
    return -1;
}

int nic_send(const void *frame, unsigned length) {
    if (intel) return e1000_send(frame, length);
    if (!port || !frame || length < HEADER || length > MAX_FRAME) return -1;
    if (in8(port + MEDIA) & LINK_DOWN) return -1;
    uint16_t status = port + TX_STATUS + 4*slot;
    if (!(in32(status) & HOST_OWNS)) return recover();
    memcpy(tx[slot], frame, length);
    if (length < MIN_FRAME) {
        memset(tx[slot] + length, 0, MIN_FRAME - length);
        length = MIN_FRAME;
    }
    unsigned long start = net_millis();
    out32(status, (8u << 16) | length); /* hand off at a 256-byte threshold */
    for (unsigned n = 0; n < 250000; ++n) {
        uint32_t v = in32(status);
        if (v & 0xe0004000u) return recover(); /* carrier, abort, window, underrun */
        if ((v & (SENT | HOST_OWNS)) == (SENT | HOST_OWNS)) {
            out16(port + ISR, TX_DONE | TX_ERROR);
            slot = (slot + 1) % SLOTS;
            return 0;
        }
        if (net_millis() - start >= 100) break;
        __asm__ volatile ("pause");
    }
    return recover();
}

int nic_recv(void *frame, unsigned capacity) {
    if (intel) return e1000_recv(frame, capacity);
    if (!port || !frame) return -1;
    uint8_t cmd = in8(port + COMMAND);
    if (cmd == 0xff || (cmd & ENABLE) != ENABLE) return offline();
    if (in8(port + MEDIA) & LINK_DOWN) return -1;
    if (in16(port + ISR) & (RX_OVERFLOW | FIFO_OVERFLOW | PCI_ERROR))
        return recover();
    if (cmd & EMPTY) return 0;

    /* DMA records are 4-byte aligned [status:u16, length:u16, data, FCS].
       The length includes the FCS, but not the header or alignment bytes. */
    uint32_t record = __atomic_load_n(&rx[cursor / 4], __ATOMIC_ACQUIRE);
    unsigned size = record >> 16;
    if (size == 0xfff0) return 0;    /* still being filled by the device */
    if (size < HEADER + 4 || size > MAX_FRAME + 4) return recover();
    unsigned length = size - 4;
    int result = -1;
    if ((record & 0x3f) == RX_OK && length <= capacity) {
        unsigned offset = (cursor + 4) % RING;
        unsigned head = RING - offset;
        if (head > length) head = length;
        memcpy(frame, (const uint8_t *)rx + offset, head);
        if (head < length)
            memcpy((uint8_t *)frame + head, rx, length - head);
        result = (int)length;
    }

    /* Even a bad or oversized packet must release its space. The device
       expects CAPR to lag the next unread position by sixteen bytes. */
    cursor = ((cursor + 4 + size + 3) & ~3u) % RING;
    out16(port + CAPR, (uint16_t)(cursor - 16));
    out16(port + ISR, RX_OK | RX_ERROR);
    return result;
}
