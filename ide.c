/* SPDX-License-Identifier: GPL-2.0-only */
#include "ide.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "rtl8139.h" /* net_millis is the shared PIT-calibrated monotonic clock */
#ifdef USHERB_INSTALLER
#include "kernel.h"

static void number(unsigned value)
{
    if (value >= 10) number(value / 10);
    console_putc('0' + value % 10);
}

static int disk_error(const char *operation, unsigned lba)
{
    console_write("IDE ");
    console_write(operation);
    console_write(" failed at LBA ");
    number(lba);
    console_write(".\n");
    return -2;
}
#endif

enum {
    SECTOR = 512, DATA_SECTORS = 8192, PACKAGE_SECTORS = 131073,
    VM_SECTORS = 327680, DATA_LBA = VM_SECTORS - DATA_SECTORS,
    MARKER_LBA = DATA_LBA - 1
};
static const uint8_t installed[SECTOR] = "USHERB-VM-INSTALLED-1";

/* Legacy ATA PIO. Optional secondary devices have separate bounds and probes. */
enum { PRIMARY = 0x1f0, SECONDARY = 0x170 };
static inline void out8(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0,%1" :: "a"(value), "Nd"(port));
}

static inline uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

static int wait_device(uint16_t base, int need_data)
{
    for (int i = 0; i < 4; ++i) (void)in8(base + 0x206);
    /* A VM can be descheduled while the drive is completing its cache flush.
       Never replay a possibly completed write on timeout. */
    unsigned long deadline = 0;
    uint8_t status;
    for (unsigned i = 1; ; ++i) {
        status = in8(base + 7);
        if (!status || status == 0xff) break;
        if (!(status & 0x80)) {
            if (status & 0x21) break;   /* DF or ERR */
            if (!!(status & 8) == need_data) return 0;
        }
        /* Avoid touching the clock on the fast path. Limit a real stall
           by elapsed time rather than the CPU's port-read throughput. */
        if (!(i & 1023)) {
            unsigned long now = net_millis();
            if (!deadline) deadline = now + 5000;
            if (now >= deadline) break;
            __asm__ volatile ("pause");
        }
    }
#ifdef USHERB_INSTALLER
    console_write("ATA status ");
    number(status);
    if ((status & 0x81) == 1) {
        console_write(", error ");
        number(in8(base + 1));
    }
    console_write(".\n");
#endif
    return -1;
}

static void select_device(uint16_t base, int slave)
{
    out8(base + 6, slave ? 0xf0 : 0xe0);
    for (int i = 0; i < 4; ++i) (void)in8(base + 0x206);
    out8(base + 0x206, 2);
}

/* Only 512-byte logical sectors and unambiguous ATA LBA capacities. */
static unsigned identify(uint16_t base, int slave, uint16_t id[256])
{
    select_device(base, slave);
    if (wait_device(base, 0) < 0) return 0;
    for (unsigned i = 2; i <= 5; ++i) out8(base + i, 0);
    out8(base + 7, 0xec); /* IDENTIFY DEVICE */
    if (wait_device(base, 1) < 0) return 0;

    uint16_t *p = id;
    size_t words = 256;
    __asm__ volatile ("cld; rep insw" : "+D"(p), "+c"(words)
                      : "d"(base) : "memory");
    if (wait_device(base, 0) < 0 || (id[0] & 0x8000) || !(id[49] & 0x200)) return 0;
    if ((id[106] & 0xd000) == 0x5000) return 0; /* larger logical sector */
    if ((id[83] & 0xc400) == 0x4400 &&
        (id[100] != id[60] || id[101] != id[61] || id[102] || id[103]))
        return 0;
    return id[60] | ((unsigned)id[61] << 16);
}

static int wait_ata(int need_data) { return wait_device(PRIMARY, need_data); }
static void select_drive(int slave) { select_device(PRIMARY, slave); }

static unsigned drive_sectors(int slave)
{
    uint16_t id[256];
    return identify(PRIMARY, slave, id);
}

#ifdef NATIVE_DESKTOP
/* Optional IDE 1:1. No write commands are issued to this disk. Use the existing
   READ MULTIPLE block size when enabled, otherwise plain READ SECTORS. */
static unsigned native_limit, native_block;

static unsigned multiple_count(const uint16_t id[256])
{
    unsigned n = id[59] & 255;
    return (id[59] & 0x100) && n && n <= 128 &&
           n <= (id[47] & 255) && !(n & (n - 1)) ? n : 1;
}

unsigned ide_native_sectors(void)
{
    uint16_t id[256];
    native_limit = identify(SECONDARY, 1, id);
    if (!native_limit || native_limit > (1u << 24)) return native_limit = 0;
    native_block = multiple_count(id);
    return native_limit;
}

int ide_native_read(unsigned lba, unsigned count, void *data)
{
    if (!data || !count || lba >= native_limit || count > native_limit - lba)
        return -1;
    uint8_t *p = data;
    while (count) {
        unsigned batch = count < 128 ? count : 128;
        select_device(SECONDARY, 1);
        if (wait_device(SECONDARY, 0)) return -1;
        out8(SECONDARY + 2, batch);
        out8(SECONDARY + 3, lba);
        out8(SECONDARY + 4, lba >> 8);
        out8(SECONDARY + 5, lba >> 16);
        out8(SECONDARY + 7, native_block > 1 ? 0xc4 : 0x20);
        for (unsigned left = batch; left;) {
            if (wait_device(SECONDARY, 1)) return -1;
            unsigned n = left < native_block ? left : native_block;
            size_t words = n * (SECTOR / 4);
            /* The emulated PCI IDE data port supports 32-bit PIO. */
            __asm__ volatile ("cld; rep insl" : "+D"(p), "+c"(words)
                              : "d"((uint16_t)SECONDARY) : "memory");
            left -= n;
        }
        if (wait_device(SECONDARY, 0)) return -1;
        count -= batch;
        lba += batch;
    }
    return 0;
}

/* IDE 1:0 may hold a CD or another disk. Require both the exact ATA
   geometry and our entire marker sector before enabling any writes.
   LBA 0xffffff is the final sector of v2. Bits 27:24 in the low nibble
   of the drive/head register stay zero even for the last transfer. */
_Static_assert(HOME_V2_SECTORS <= (1u << 24), "IDE 1:0 LBA range");
static unsigned home_limit, home_block;
static int home_writable, home_pio32;

/* 32-bit PIO is a controller feature. Linux v6.12 drivers/ata/ata_piix.c
   assigns the PIIX3 and PIIX4 (including VMware) the BMDMA32 port ops.
   Probe only bus 0, function 1, with the secondary channel in legacy mode.
   Other controllers retain the original 16-bit transfers. */
static uint32_t pci_in(uint16_t port)
{
    uint32_t value;
    __asm__ volatile ("inl %1,%0" : "=a"(value) : "d"(port));
    return value;
}

static void pci_address(uint32_t value)
{
    __asm__ volatile ("outl %0,%1" :: "a"(value), "d"((uint16_t)0xcf8));
}

static int piix_secondary(void)
{
    uint32_t saved = pci_in(0xcf8);
    int found = 0;
    for (unsigned slot = 0; slot < 32; ++slot) {
        uint32_t device = 0x80000100u | (slot << 11);
        pci_address(device);
        uint32_t id = pci_in(0xcfc);
        if (id != 0x70108086 && id != 0x71118086) continue;
        pci_address(device | 4);
        if (!(pci_in(0xcfc) & 1)) continue;
        pci_address(device | 8);
        if ((pci_in(0xcfc) & 0xffff0400u) != 0x01010000u) continue;
        found = 1;
        break;
    }
    pci_address(saved);
    return found;
}

static int home_select(void)
{
    select_device(SECONDARY, 0);
    return wait_device(SECONDARY, 0) || (in8(SECONDARY + 6) & 0x10);
}

/* PIO32 selection and DRQ grouping adapted from ata_sff_data_xfer32 and
 * ata_pio_sectors in Linux v6.12 drivers/ata/libata-sff.c, GPL-2.0-or-later.
 * Copyright 2003-2006 Red Hat, Inc.  All rights reserved.
 * Copyright 2003-2006 Jeff Garzik
 * https://github.com/torvalds/linux/blob/v6.12/drivers/ata/libata-sff.c
 * Transfer only whole sectors. Never change the negotiated multiple count
 * or replay a command that might already have written data. */
int ide_home_transfer(unsigned lba, unsigned count, void *data, int write)
{
    if (!data || !count || lba >= home_limit || count > home_limit - lba ||
        (write && (!lba || !home_writable)))
        return -1;
    uint8_t *p = data;
    while (count) {
        if (home_select()) return -1;
        unsigned batch = count < 128 ? count : 128;
        out8(SECONDARY + 2, batch);
        out8(SECONDARY + 3, lba);
        out8(SECONDARY + 4, lba >> 8);
        out8(SECONDARY + 5, lba >> 16);
        /* Small metadata writes (including each one-sector selector) keep
           their ordinary commands. Group complete data DRQs when enabled. */
        unsigned group = batch >= home_block && !(batch % home_block) ? home_block : 1;
        out8(SECONDARY + 7, group > 1 ? (write ? 0xc5 : 0xc4) : (write ? 0x30 : 0x20));
        for (unsigned left = batch; left; left -= group) {
            if (wait_device(SECONDARY, 1)) return -1;
            size_t words = group * (SECTOR / (home_pio32 ? 4 : 2));
            if (home_pio32 && write)
                __asm__ volatile ("cld; rep outsl" : "+S"(p), "+c"(words)
                                  : "d"((uint16_t)SECONDARY) : "memory");
            else if (home_pio32)
                __asm__ volatile ("cld; rep insl" : "+D"(p), "+c"(words)
                                  : "d"((uint16_t)SECONDARY) : "memory");
            else if (write)
                __asm__ volatile ("cld; rep outsw" : "+S"(p), "+c"(words)
                                  : "d"((uint16_t)SECONDARY) : "memory");
            else
                __asm__ volatile ("cld; rep insw" : "+D"(p), "+c"(words)
                                  : "d"((uint16_t)SECONDARY) : "memory");
        }
        if (wait_device(SECONDARY, 0)) return -1;
        count -= batch;
        lba += batch;
    }
    return 0;
}

int ide_home_probe(void)
{
    static const uint8_t v1[SECTOR] = "USHERB-HOME-1";
    static const uint8_t v2[SECTOR] = "USHERB-HOME-2";
    uint16_t id[256];
    uint8_t tag[SECTOR];
    home_writable = home_pio32 = 0;
    home_block = 1;
    home_limit = identify(SECONDARY, 0, id);
    if (home_limit != HOME_V1_SECTORS && home_limit != HOME_V2_SECTORS) {
        home_limit = 0;
        return 0;
    }
    const uint8_t *expected = home_limit == HOME_V2_SECTORS ? v2 : v1;
    if (ide_home_transfer(0, 1, tag, 0) || memcmp(tag, expected, SECTOR)) {
        home_limit = 0;
        return -1;
    }
    if (piix_secondary()) {
        home_pio32 = 1;
        home_block = multiple_count(id);
        /* Require the wide data port to reproduce the complete marker
           before enabling a single write. */
        memset(tag, 0xff, sizeof tag);
        if (ide_home_transfer(0, 1, tag, 0) || memcmp(tag, expected, SECTOR)) {
            home_limit = 0;
            return -1;
        }
    }
    home_writable = 1;
    return home_limit;
}

int ide_home_flush(void)
{
    if (!home_writable || home_select()) return -1;
    out8(SECONDARY + 7, 0xe7);
    return wait_device(SECONDARY, 0);
}
#endif

static int raw_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    unsigned limit = slave ? PACKAGE_SECTORS : VM_SECTORS;
    if (slave && !write && lba == PACKAGE_SECTORS && count == 1) ++limit;
    if (!data || !count || lba >= limit || count > limit - lba) return -1;
#ifdef USHERB_INSTALLER
    if (slave) return -1;
#endif
    uint8_t *p = data;
    while (count) {
        /* Set the drive/head register for every command. The highest
           LBA on these images fits in 24 bits, so its top nibble is zero. */
        select_drive(slave);
        if (wait_ata(0) < 0) return -1;
        unsigned batch = count > 128 ? 128 : count;
        out8(0x1f2, batch);
        out8(0x1f3, lba);
        out8(0x1f4, lba >> 8);
        out8(0x1f5, lba >> 16);
        out8(0x1f7, write ? 0x30 : 0x20);
        for (unsigned i = 0; i < batch; ++i) {
            if (wait_ata(1) < 0) {
#ifdef USHERB_INSTALLER
                disk_error(write ? "write DRQ" : "read DRQ", lba + i);
#endif
                return -1;
            }
            size_t words = 256;
            if (write)
                __asm__ volatile ("cld; rep outsw" : "+S"(p), "+c"(words)
                                  : "d"((uint16_t)0x1f0) : "memory");
            else
                __asm__ volatile ("cld; rep insw" : "+D"(p), "+c"(words)
                                  : "d"((uint16_t)0x1f0) : "memory");
        }
        if (wait_ata(0) < 0) return -1;
        count -= batch;
        lba += batch;
    }
    return 0;
}

static int raw_flush(int slave)
{
    select_drive(slave);
    if (wait_ata(0) < 0) return -1;
    out8(0x1f7, 0xe7);
    return wait_ata(0);
}

/* Read-only pairing sector beyond the addressable package store. */
int ide_bridge_key(unsigned char key[32])
{
#ifdef USHERB_INSTALLER
    (void)key;
    return -1;
#else
    static const char tag[16] = "USHERB-PAIR-1";
    uint8_t sector[512];
    if (drive_sectors(1) != 65 * 2048 ||
        raw_transfer(1, PACKAGE_SECTORS, 1, sector, 0) ||
        memcmp(sector, tag, sizeof tag)) return -1;
    unsigned any = 0;
    for (unsigned i = 0; i < 32; ++i) any |= sector[16 + i];
    if (!any) return -1;
    memcpy(key, sector + 16, 32);
    memset(sector, 0, sizeof sector);
    return 0;
#endif
}

#ifndef USHERB_INSTALLER

/* A fixed virtual IDE disk is either a raw ext2 image or an installed VM.
   Expose only its data area to the filesystem, including on writes. */
static int data_offset(void)
{
    static int offset = -1;
    if (offset >= 0) return offset;
    unsigned sectors = drive_sectors(0);
    if (sectors == DATA_SECTORS) offset = 0;
    if (sectors == VM_SECTORS) {
        uint8_t marker[SECTOR];
        if (!raw_transfer(0, MARKER_LBA, 1, marker, 0) &&
            !memcmp(marker, installed, SECTOR)) offset = DATA_LBA;
    }
    return offset;
}

int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    if (slave == 1) return lba < PACKAGE_SECTORS ? raw_transfer(1, lba, count, data, write) : -1;
    if (slave || !count || lba >= DATA_SECTORS || count > DATA_SECTORS - lba)
        return -1;
    int offset = data_offset();
    if (offset < 0) return -1;
    return raw_transfer(0, offset + lba, count, data, write);
}

int ide_flush(int slave)
{
    if (slave == 1) return raw_flush(1);
    if (slave || data_offset() < 0) return -1;
    return raw_flush(0);
}

#else

#include "fs.h"

/* In the installer, GRUB supplies empty.img and the hybrid boot ISO. */
extern uint32_t bash_bytes, package_bytes;
static const uint8_t *const empty = (const void *)(196UL << 20);
static const uint8_t *const image = (const void *)(352UL << 20);
#ifdef NATIVE_DESKTOP
/* The Native CD must refuse even a pristine target from the other bundle. */
static const uint8_t target[SECTOR] = "USHERB-NATIVE-TARGET-1";

static int install_guest(void)
{
    /* An explicit guest check before the first ATA access. The exact
       target size, marker and full blank-disk scan remain mandatory. */
    unsigned a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 31))) return 0;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                      : "a"(0x40000000), "c"(0));
    uint32_t vendor[] = {b, c, d};
    return !memcmp(vendor, "VMwareVMware", 12) ||
           !memcmp(vendor, "KVMKVMKVM\0\0\0", 12) ||
           !memcmp(vendor, "TCGTCGTCGTCG", 12);
}
#else
static const uint8_t target[SECTOR] = "USHERB-VM-TARGET-1";
#endif

/* fs_mount() validates the in-memory ext2 source. No normal disk writes. */
int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    if (slave || write || !data || bash_bytes != DATA_SECTORS * SECTOR ||
        !count || lba >= DATA_SECTORS || count > DATA_SECTORS - lba) return -1;
    memcpy(data, empty + lba * SECTOR, count * SECTOR);
    return 0;
}

int ide_flush(int slave)
{
    (void)slave;
    return -1;
}

static int images_valid(void)
{
    if (bash_bytes != DATA_SECTORS * SECTOR || package_bytes % SECTOR ||
        package_bytes < 17 * 2048 || package_bytes > (128u << 20)) return 0;
    if (image[510] != 0x55 || image[511] != 0xaa) return 0;
    unsigned code = 0;
    for (unsigned i = 0; i < 440; ++i) code |= image[i];
    const uint8_t *pvd = image + 16 * 2048;
    if (!code || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) || pvd[6] != 1)
        return 0;
    uint32_t blocks;
    memcpy(&blocks, pvd + 80, sizeof blocks);
    if (blocks < 17 || blocks > package_bytes / 2048 || fs_mount()) return 0;
#ifdef NATIVE_DESKTOP
    /* Never install a preconfigured account database or an ext2 image
       missing the mandatory first-start login marker from mkfs.sh. */
    char shadow[FS_MAX_FILE + 1];
    if (fs_read("/etc/shadow", shadow) || strcmp(shadow, "!Usherb-Setup-v1!\n")) return 0;
#endif
    return 1;
}

/* Compare every byte, in 1 MiB chunks. A NULL source denotes all zeros. */
static int matches(unsigned lba, unsigned count, const uint8_t *source)
{
    uint64_t *scratch = (void *)(8UL << 20);
    while (count) {
        unsigned batch = count > 2048 ? 2048 : count;
        unsigned bytes = batch * SECTOR;
        if (raw_transfer(0, lba, batch, scratch, 0) < 0) return 0;
        if (source) {
            if (memcmp(scratch, source, bytes)) {
                if (source != target) {
                    const uint8_t *actual = (const uint8_t *)scratch;
                    unsigned n = 0;
                    while (n < bytes && actual[n] == source[n]) ++n;
                    disk_error("readback", lba + n / SECTOR);
                }
                return 0;
            }
            source += bytes;
        } else {
            for (unsigned i = 0; i < bytes / sizeof *scratch; ++i)
                if (scratch[i]) return 0;
        }
        count -= batch;
        lba += batch;
    }
    return 1;
}

/* Flush each bounded range before reading it back. Never retry a write
   after a timeout, even when the last sector might have reached disk. */
static int write_verified(unsigned lba, unsigned count, const uint8_t *source)
{
    while (count) {
        unsigned n = 2048 - (lba % 2048);
        if (n > count) n = count;
        if (raw_transfer(0, lba, n, (void *)source, 1)) return disk_error("write", lba);
        if (raw_flush(0)) return disk_error("flush", lba);
        if (!matches(lba, n, source)) return disk_error("verify", lba);
        count -= n;
        lba += n;
        source += n * SECTOR;
    }
    return 0;
}

int ide_install_prepared(void)
{
#ifdef NATIVE_DESKTOP
    if (!install_guest()) return -1;
#endif
    if (!images_valid() || drive_sectors(0) != VM_SECTORS ||
        !matches(0, 1, target) || !matches(1, VM_SECTORS - 1, NULL) ||
        drive_sectors(0) != VM_SECTORS || !matches(0, 1, target))
        return -1;

    /* Keep sector zero unbootable until the rest has passed readback. */
    unsigned body = package_bytes / SECTOR - 1;
    console_write("[1/3] Copying and checking the system...\n");
    if (write_verified(1, body, image + SECTOR)) return -2;
    console_write("[2/3] Preparing the ext2 data area...\n");
    if (write_verified(DATA_LBA, DATA_SECTORS, empty) ||
        write_verified(MARKER_LBA, 1, installed)) return -2;
    console_write("[3/3] Verifying the target and enabling BIOS boot...\n");
    if (!matches(0, 1, target)) return disk_error("target check", 0);
    return write_verified(0, 1, image);
}
#endif
