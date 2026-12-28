/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional Home acceleration on the emulated PIIX3 secondary channel.
   Protocol references: QEMU v8.2.0 hw/ide/{piix,pci,core}.c and its
   tests/qtest/ide-test.c. Keep the primary and the Desktop drive on PIO.
   No PCI resource assignment, no DMA to caller addresses and no retry of
   commands with uncertain completion. The installer cannot use this code. */
#include "kernel.h"

static uint16_t dma_port;
static struct { uint32_t phys, size; } dma_prd __attribute__((aligned(8)));
static uint8_t dma_buf[65536] __attribute__((aligned(65536)));
_Static_assert(sizeof dma_prd == 8, "one PCI IDE region descriptor");

static void dma_out32(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0,%1" :: "a"(value), "d"(port) : "memory");
}

/* No firmware redirection or manual enabling of PCI bus master. Accept
   only the TCG virtual CPU with QEMU's PIIX3 and IDE disk model, legacy
   secondary channel and the IRQ15 line already masked by the kernel. */
static uint16_t qemu_bmide(uint32_t device, const uint16_t *id)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                      : "a"(0x40000000u), "c"(0));
    if (b != 0x54474354 || c != 0x43544743 || d != 0x47435447 ||
        !(id[49] & 0x100) || id[27] != 0x5145 || id[28] != 0x4d55 ||
        id[29] != 0x2048 || id[30] != 0x4152 || !(in8(0xa1) & 0x80))
        return 0;
    pci_address(device);
    if (pci_in(0xcfc) != 0x70108086) return 0;
    pci_address(device | 4);
    if ((pci_in(0xcfc) & 5) != 5) return 0;
    pci_address(device | 8);
    if ((pci_in(0xcfc) >> 8) != 0x010180) return 0;
    pci_address(device | 0x20);
    uint32_t bar = pci_in(0xcfc);
    if (bar < 0x1001 || bar > 0xfff1 || (bar & 15) != 1) return 0;
    uint16_t port = (bar & ~15u) + 8;
    if ((in8(port) & 1) || (in8(port + 2) & 1)) return 0;
    return port;
}

static void dma_ack(void)
{
    out8(dma_port + 2, (in8(dma_port + 2) & 0x60) | 6);
}

/* home_select has selected master and waited for the device to be idle.
   Task file count and LBA were set by ide_home_transfer. Only physically
   contiguous, identity-mapped kernel globals below 4 GiB are lent to DMA.
   A byte count of zero in the low word encodes 64 KiB. */
static int home_dma(void *data, unsigned sectors, int write)
{
    unsigned bytes = sectors * SECTOR;
    if (bytes > sizeof dma_buf || !bytes || (in8(dma_port) & 1) ||
        (in8(dma_port + 2) & 1) || !(in8(0xa1) & 0x80)) return -1;
    if (write) memcpy(dma_buf, data, bytes);
    dma_prd.phys = (uintptr_t)dma_buf;
    dma_prd.size = 0x80000000u | (bytes & 65535);
    __asm__ volatile ("mfence" ::: "memory");
    /* The BM interrupt latch needs ATA nIEN clear even with polling.
       PIC masks IRQ15 regardless of the mouse state. */
    out8(SECONDARY + 0x206, 0);
    (void)in8(SECONDARY + 7);
    dma_ack();
    dma_out32(dma_port + 4, (uintptr_t)&dma_prd);
    out8(dma_port, write ? 0 : 8);
    out8(SECONDARY + 7, write ? 0xca : 0xc8);
    out8(dma_port, write ? 1 : 9);
    unsigned long deadline = net_millis() + 5000;
    unsigned status;
    for (unsigned i = 1; ; ++i) {
        status = in8(dma_port + 2) & 7;
        if (status != 1 || (!(i & 1023) && net_millis() >= deadline)) break;
    }
    /* Checking before STOP detects both a short PRD (0) and an overlong
       one (5). DRDY alone does not guarantee all bytes were transferred. */
    uint8_t ata = in8(SECONDARY + 7);
    out8(dma_port, 0);
    unsigned stopped = in8(dma_port + 2);
    dma_ack();
    out8(SECONDARY + 0x206, 2);
    __asm__ volatile ("mfence" ::: "memory");
    if (status != 4 || (ata & 0xe9) != 0x40 || (stopped & 3)) {
        home_writable = 0;
        home_limit = 0;
        console_write("Home DMA transfer failed. Volume disabled.\n");
        return -1;
    }
    if (!write) memcpy(data, dma_buf, bytes);
    return 0;
}
