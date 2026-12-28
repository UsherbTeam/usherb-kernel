/* SPDX-License-Identifier: GPL-2.0-only */
/* Intel 82540EM (QEMU) and 82545EM copper (VMware). Legacy descriptors,
   one polling CPU. Only frames copied into kernel buffers cross the NIC. */
#include <stddef.h>
#include <stdint.h>
#include "e1000.h"
#include "rtl8139.h"
#include "string.h"

enum {
    PCI_ADDRESS = 0xcf8, PCI_DATA = 0xcfc, PCI_IO = 1, PCI_MEM = 2, MASTER = 4,
    CTRL = 0x0000, STATUS = 0x0008, EERD = 0x0014, ICR = 0x00c0, IMC = 0x00d8,
    RCTL = 0x0100, TCTL = 0x0400, TIPG = 0x0410,
    RDBAL = 0x2800, RDBAH = 0x2804, RDLEN = 0x2808, RDH = 0x2810, RDT = 0x2818,
    TDBAL = 0x3800, TDBAH = 0x3804, TDLEN = 0x3808, TDH = 0x3810, TDT = 0x3818,
    MTA = 0x5200, RAL = 0x5400, RAH = 0x5404,
    RESET = 1 << 26, AUTO_SPEED = 1 << 5, SET_LINK = 1 << 6, LINK_UP = 2,
    LINK_RESET = 1 << 3, INVERT_LOS = 1 << 7, FORCE_SPEED = 1 << 11,
    FORCE_DUPLEX = 1 << 12, ENABLE = 2, BROADCAST = 1 << 15, STRIP_CRC = 1 << 26, PAD = 1 << 3,
    DONE = 1, RX_END = 2, TX_END = 1 << 24, TX_CRC = 1 << 25, REPORT = 1 << 27,
    RX_COUNT = 64, TX_COUNT = 16, BUFFER = 2048, MIN_FRAME = 60, MAX_FRAME = 1514,
    WINDOW = 350 << 20, BAR_BYTES = 128 << 10, PAGE = 4096
};

struct descriptor { uint64_t address; uint32_t lower, upper; };
struct memory {
    uint64_t pt[512];
    struct descriptor rx[RX_COUNT], tx[TX_COUNT];
    _Alignas(BUFFER) uint8_t input[RX_COUNT][BUFFER], output[TX_COUNT][BUFFER];
};

/* Supervisor identity mapping between the boot module (196..204 MiB)
   and the package store (224..288 MiB). No user address is used for DMA. */
static struct memory *const mem = (void *)(208UL << 20);
_Static_assert(sizeof(struct descriptor) == 16 && sizeof(struct memory) <= (1 << 20),
               "E1000 DMA layout");
_Static_assert(offsetof(struct memory, rx) % 128 == 0 &&
               offsetof(struct memory, tx) % 128 == 0, "E1000 ring alignment");

static uintptr_t mapped;
static uint16_t port;
static unsigned rx_next, tx_next, fcs;
static int running, fragmented;
/* Nonzero only after a synchronous TX timed out. */
static unsigned long restart_at;
static uint8_t address[6];

static inline uint32_t in32(uint16_t p) {
    uint32_t value;
    __asm__ volatile ("inl %1,%0" : "=a"(value) : "Nd"(p) : "memory");
    return value;
}

static inline void out32(uint16_t p, uint32_t value) {
    __asm__ volatile ("outl %0,%1" :: "a"(value), "Nd"(p) : "memory");
}

static uint32_t config(uint32_t device, unsigned offset) {
    out32(PCI_ADDRESS, device | offset);
    return in32(PCI_DATA);
}

static int command(uint32_t device, uint16_t value) {
    out32(PCI_ADDRESS, device | 4);
    /* Preserve write-one-to-clear PCI status bits in the other half. */
    __asm__ volatile ("outw %0,%1" :: "a"(value), "Nd"((uint16_t)PCI_DATA)
                      : "memory");
    return (in32(PCI_DATA) & 7) == (value & 7);
}

/* Follow configured PCI bridges. Workstation often uses bus 2. */
static uint32_t find_card(void) {
    uint8_t seen[256] = {1}, buses[256] = {0};
    unsigned count = 1;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t bus = 0x80000000u | ((unsigned)buses[i] << 16);
        for (unsigned fn = 0; fn < 256; ++fn) {
            uint32_t dev = bus | (fn << 8);
            uint32_t id = config(dev, 0);
            if ((id & 0xffff) != 0xffff) {
                unsigned type = config(dev, 8) >> 16;
                if (type == 0x0200 && (id == 0x100e8086 || id == 0x100f8086))
                    return dev;
                if (type == 0x0604) {
                    unsigned range = config(dev, 0x18);
                    uint8_t child = range >> 8, last = range >> 16;
                    if (!seen[child] && child <= last && count < sizeof buses) {
                        seen[child] = 1;
                        buses[count++] = child;
                    }
                }
            }
            if (!(fn & 7) && (id == ~0u || !(config(dev, 0x0c) & 0x800000)))
                fn += 7;
        }
    }
    return 0;
}

static uint16_t io_bar(uint32_t dev) {
    for (unsigned off = 0x10; off <= 0x24; off += 4) {
        uint32_t bar = config(dev, off);
        if ((bar & 63) == 1 && bar >= 0x1000 && bar <= 0xffff) return bar & ~3u;
        if ((bar & 7) == 4) off += 4; /* upper half of a 64-bit BAR */
    }
    return 0;
}

static uint64_t *table(uint64_t entry) {
    uintptr_t base = entry & 0x000ffffffffff000UL;
    if (base < (1 << 20) || base >= (4 << 20)) return NULL;
    return (uint64_t *)base;
}

/* BAR0 is 128 KiB. Map only these pages, supervisor-only and uncached. */
static int map_bar(uint32_t dev) {
    uint32_t bar = config(dev, 0x10);
    if ((bar & 7) != 0 && ((bar & 7) != 4 || config(dev, 0x14))) return 0;
    uintptr_t base = bar & ~15u;
    if (base < 0x80000000UL || (base & (BAR_BYTES - 1)) ||
        base + BAR_BYTES > 0xfec00000UL) return 0;
    if (mapped) return mapped == base;

    uintptr_t cr3;
    __asm__ volatile ("mov %%cr3,%0" : "=r"(cr3));
    uint64_t *pml4 = table(cr3);
    if (!pml4 || !(pml4[0] & 1)) return 0;
    uint64_t *pdpt = table(pml4[0]);
    if (!pdpt || (pdpt[0] & 0x81) != 1) return 0;
    uint64_t *dir = table(pdpt[0]);
    if (!dir || dir[WINDOW >> 21]) return 0;

    uint32_t efer;
    __asm__ volatile ("rdmsr" : "=a"(efer) : "c"(0xc0000080u) : "edx");
    uint64_t nx = (efer & (1u << 11)) ? 1ULL << 63 : 0;
    memset(mem->pt, 0, sizeof mem->pt);
    for (unsigned i = 0; i < BAR_BYTES / PAGE; ++i)
        mem->pt[i] = (base + i * PAGE) | nx | 0x1b;
    dir[WINDOW >> 21] = (uintptr_t)mem->pt | 3;
    __asm__ volatile ("invlpg (%0)" :: "r"((uintptr_t)WINDOW) : "memory");
    mapped = base;
    return 1;
}

static inline uint32_t get(unsigned offset) {
    if (!port) return *(volatile uint32_t *)(uintptr_t)(WINDOW + offset);
    out32(port, offset);
    return in32(port + 4);
}

static inline void put(unsigned offset, uint32_t value) {
    if (!port) *(volatile uint32_t *)(uintptr_t)(WINDOW + offset) = value;
    else {
        out32(port, offset);
        out32(port + 4, value);
    }
}

static int valid_address(void) {
    unsigned any = 0;
    for (unsigned i = 0; i < sizeof address; ++i) any |= address[i];
    return any && !(address[0] & 1);
}

static int read_address(void) {
    uint32_t low = get(RAL), high = get(RAH);
    memcpy(address, &low, 4);
    memcpy(address + 4, &high, 2);
    if ((high & (1u << 31)) && valid_address()) return 1;

    /* Some firmware leaves the receive address invalid after reset. */
    for (unsigned i = 0; i < 3; ++i) {
        put(EERD, (i << 8) | 1);
        unsigned long start = net_millis();
        for (unsigned n = 0;; ++n) {
            uint32_t value = get(EERD);
            if (value == ~0u) return 0;
            if (value & 0x10) {
                address[2*i] = value >> 16;
                address[2*i + 1] = value >> 24;
                break;
            }
            if (n >= 100000 || net_millis() - start >= 50) return 0;
            __asm__ volatile ("pause");
        }
    }
    return valid_address();
}

static int link_up(void) {
    uint32_t status = get(STATUS);
    return status != ~0u && (status & LINK_UP);
}

static void stop(void) {
    put(IMC, ~0u);
    put(RCTL, 0);
    put(TCTL, 0);
    (void)get(STATUS); /* complete posted writes */
}

static int reset(void) {
    stop();
    put(CTRL, get(CTRL) | RESET);
    unsigned long start = net_millis();
    for (unsigned i = 0; i < 250000; ++i) {
        if (!(get(CTRL) & RESET)) {
            /* The 82545 can finish resetting before its EEPROM has
               reloaded the MAC. Wait for autoload, including on retries. */
            unsigned long ready = net_millis();
            for (unsigned j = 0; j < 500000 && net_millis() - ready < 5; ++j)
                __asm__ volatile ("pause");
            put(IMC, ~0u);
            (void)get(ICR);
            /* Let the virtual PHY negotiate speed and duplex. */
            uint32_t ctrl = get(CTRL);
            ctrl &= ~(LINK_RESET | INVERT_LOS | FORCE_SPEED | FORCE_DUPLEX);
            ctrl &= ~0xc0000000u; /* PHY reset and VLAN stripping */
            put(CTRL, ctrl | AUTO_SPEED | SET_LINK);
            return read_address();
        }
        if (net_millis() - start >= 100) break;
        __asm__ volatile ("pause");
    }
    return 0;
}

static int configure(void) {
    /* Only our own unicast MAC and broadcasts (ARP and DHCP). */
    uint32_t low, high = 0;
    memcpy(&low, address, 4);
    memcpy(&high, address + 4, 2);
    put(RAL, low);
    put(RAH, high | (1u << 31));
    for (unsigned i = 1; i < 16; ++i) put(RAH + i * 8, 0);
    for (unsigned i = 0; i < 128; ++i) put(MTA + i * 4, 0);

    rx_next = tx_next = fragmented = 0;
    for (unsigned i = 0; i < RX_COUNT; ++i)
        mem->rx[i] = (struct descriptor){ (uintptr_t)mem->input[i], 0, 0 };
    for (unsigned i = 0; i < TX_COUNT; ++i)
        mem->tx[i] = (struct descriptor){ (uintptr_t)mem->output[i], 0, DONE };

    __asm__ volatile ("sfence" ::: "memory");
    put(RDBAL, (uintptr_t)mem->rx);
    put(RDBAH, 0);
    put(RDLEN, sizeof mem->rx);
    put(RDH, 0);
    put(RDT, RX_COUNT - 1); /* RDT is the one slot withheld from hardware */
    put(TDBAL, (uintptr_t)mem->tx);
    put(TDBAH, 0);
    put(TDLEN, sizeof mem->tx);
    put(TDH, 0);
    put(TDT, 0);
    put(TIPG, 10 | (8 << 10) | (6 << 20));
    return get(RDBAL) == (uintptr_t)mem->rx && !get(RDBAH) &&
           get(TDBAL) == (uintptr_t)mem->tx && !get(TDBAH) &&
           get(RDLEN) == sizeof mem->rx && get(TDLEN) == sizeof mem->tx;
}

static int enable_rings(void) {
    put(TCTL, ENABLE | PAD | (16 << 4) | (64 << 12));
    put(RCTL, ENABLE | BROADCAST | STRIP_CRC);
    uint32_t rx = get(RCTL), tx = get(TCTL);
    if (rx == ~0u || tx == ~0u || !(rx & ENABLE) || !(tx & ENABLE)) {
        stop();
        return 0;
    }
    fcs = rx & STRIP_CRC ? 0 : 4;
    return 1;
}

/* The previous descriptor may still be owned by the NIC. Allow a late
   write-back. For a sustained stall, quiesce both engines and wait for
   controller reset before touching either DMA ring. Never replay a
   timed-out packet: it may already have reached the wire. */
static void check_stall(void) {
    unsigned previous = (tx_next + TX_COUNT - 1) % TX_COUNT;
    if (running && (__atomic_load_n(&mem->tx[previous].upper, __ATOMIC_ACQUIRE) & DONE)) {
        restart_at = 0;
        return;
    }
    unsigned long now = net_millis();
    if (now < restart_at || (running && !link_up())) return;

    uint8_t expected[6];
    memcpy(expected, address, sizeof expected);
    running = 0;
    if (reset() && !memcmp(address, expected, sizeof expected) &&
        !(get(TCTL) & ENABLE) && !(get(RCTL) & ENABLE) &&
        configure() && enable_rings()) {
        running = 1;
        restart_at = 0;
    } else {
        stop();
        memcpy(address, expected, sizeof expected);
        restart_at = net_millis() + 5000;
    }
}

static int start_card(void) {
    uint32_t dev = find_card();
    if (!dev) return 0;
    port = io_bar(dev);
    int mmio = map_bar(dev);
    if (!port && !mmio) return 0;
    uint16_t old = config(dev, 4);
    uint16_t flags = (old & ~7u) | (mmio ? PCI_MEM : 0) | (port ? PCI_IO : 0);
    if (!command(dev, flags)) goto fail;

    /* QEMU exposes an I/O BAR but its indirect reads always return zero.
       Use BAR0 in that case, or when indirect register setup fails. */
    if (port && (!get(STATUS) || get(STATUS) == ~0u)) port = 0;
    if (!port && !mmio) goto fail;
    if (!reset() || !configure()) {
        if (!port || !mmio) goto fail;
        port = 0;
        if (!reset() || !configure()) goto fail;
    }

    /* Enable bus mastering only after ownership of both rings is clear. */
    if (!command(dev, flags | MASTER) || !enable_rings()) goto fail;
    restart_at = 0;
    return 1;
fail:
    command(dev, old & ~MASTER);
    return 0;
}

int e1000_connected(void) {
    if (restart_at) check_stall();
    return running && link_up();
}

int e1000_init(unsigned char mac[6]) {
    if (!mac) return -1;
    if (!running) running = start_card();
    if (!running) return -1;
#ifdef NATIVE_DESKTOP
    /* The card and rings are ready even if the virtual cable is down.
       Keep the MAC so the scheduler can acquire DHCP when carrier appears. */
    memcpy(mac, address, sizeof address);
    return 0;
#else
    unsigned long start = net_millis();
    for (unsigned i = 0; i < 2000000; ++i) {
        if (link_up()) {
            memcpy(mac, address, sizeof address);
            return 0;
        }
        if (net_millis() - start >= 1500) break;
        __asm__ volatile ("pause");
    }
    return -1;
#endif
}

int e1000_send(const void *frame, unsigned length) {
    if (!frame || length < 14 || length > MAX_FRAME || !e1000_connected())
        return -1;
    unsigned index = tx_next;
    struct descriptor *desc = &mem->tx[index];
    /* Do not reuse a descriptor that timed out but is still device-owned. */
    unsigned previous = (index + TX_COUNT - 1) % TX_COUNT;
    if (!(__atomic_load_n(&mem->tx[previous].upper, __ATOMIC_ACQUIRE) & DONE) ||
        !(__atomic_load_n(&desc->upper, __ATOMIC_ACQUIRE) & DONE)) return -1;
    memcpy(mem->output[index], frame, length);
    if (length < MIN_FRAME) {
        memset(mem->output[index] + length, 0, MIN_FRAME - length);
        length = MIN_FRAME;
    }
    desc->lower = length | TX_END | TX_CRC | REPORT;
    desc->upper = 0;
    __asm__ volatile ("sfence" ::: "memory");
    tx_next = (index + 1) % TX_COUNT;
    put(TDT, tx_next);
    (void)get(STATUS);
    unsigned long start = net_millis();
    for (unsigned i = 0; i < 2000000; ++i) {
        uint32_t status = __atomic_load_n(&desc->upper, __ATOMIC_ACQUIRE);
        if (status & DONE) return (status & 0x0e) ? -1 : 0;
        if (net_millis() - start >= 250) break;
        __asm__ volatile ("pause");
    }
    /* Keep DMA ownership with the device for a further 750 ms. */
    restart_at = net_millis() + 750;
    return -1;
}

int e1000_recv(void *frame, unsigned capacity) {
    if (!running || !frame || !link_up()) return -1;
    for (unsigned n = 0; n < RX_COUNT; ++n) {
        unsigned index = rx_next;
        struct descriptor *desc = &mem->rx[index];
        uint32_t status = __atomic_load_n(&desc->upper, __ATOMIC_ACQUIRE);
        if (!(status & DONE)) break;
        unsigned length = desc->lower & 0xffff;
        /* Long frames are disabled. Discard a malformed chain through
           EOP so its last fragment cannot become a separate packet. */
        int valid = !fragmented && (status & RX_END) && !(status & 0xff00) &&
                    length >= 14 + fcs && length <= MAX_FRAME + fcs;
        fragmented = !(status & RX_END);
        if (valid && length - fcs <= capacity)
            memcpy(frame, mem->input[index], length - fcs);

        desc->lower = desc->upper = 0;
        __asm__ volatile ("mfence" ::: "memory");
        rx_next = (index + 1) % RX_COUNT;
        put(RDT, index);
        if (valid) return length - fcs <= capacity ? (int)(length - fcs) : -1;
    }
    return 0;
}
