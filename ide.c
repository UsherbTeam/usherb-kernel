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

#if defined(USHERB_INSTALLER) && defined(NATIVE_DESKTOP)
/* Only the final phase can issue ATA writes. In ENROLLING the filesystem
   sees only the first four MiB of the first GRUB module. */
static enum { FRESH, CHECKING, ENROLLING, RECHECKING, COMMITTING } phase;
#endif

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
#if defined(USHERB_INSTALLER) && defined(NATIVE_DESKTOP)
    /* Recheck the ATA serial and model as well as geometry after setup.
       Do not compare mutable IDENTIFY words such as feature state. */
    static uint16_t serial[10], model[20];
    static int seen;
    if (slave || identify(PRIMARY, 0, id) != VM_SECTORS) return 0;
    if (!seen) {
        memcpy(serial, id + 10, sizeof serial);
        memcpy(model, id + 27, sizeof model);
        seen = 1;
    } else if (memcmp(serial, id + 10, sizeof serial) ||
               memcmp(model, id + 27, sizeof model)) return 0;
    return VM_SECTORS;
#else
    return identify(PRIMARY, slave, id);
#endif
}

#ifdef NATIVE_DESKTOP
#ifdef USHERB_INSTALLER
/* Even a direct call from a linked runtime service must not probe or
   transfer sectors on IDE 1:0 or IDE 1:1 in this installer. */
unsigned ide_native_sectors(void) { return 0; }
int ide_native_read(unsigned lba, unsigned count, void *data)
{
    (void)lba; (void)count; (void)data;
    return -1;
}
int ide_home_probe(void) { return 0; }
int ide_home_transfer(unsigned lba, unsigned count, void *data, int write)
{
    (void)lba; (void)count; (void)data; (void)write;
    return -1;
}
int ide_home_flush(void) { return -1; }
#else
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

#ifdef NATIVE_DIAGNOSTICS
#include "piix_dma.inc"
#endif

static int piix_secondary(const uint16_t *model)
{
    (void)model;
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
#ifdef NATIVE_DIAGNOSTICS
        dma_port = qemu_bmide(device, model);
#endif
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
#ifdef NATIVE_DIAGNOSTICS
        if (dma_port && batch >= 8) {
            if (home_dma(p, batch, write)) return -1;
            p += batch * SECTOR;
            count -= batch;
            lba += batch;
            continue;
        }
#endif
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
#ifdef NATIVE_DIAGNOSTICS
    dma_restore();
    dma_port = 0;
#endif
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
#ifdef NATIVE_DIAGNOSTICS
    /* Compare a complete read against PIO before enabling any writes. */
    uint8_t reference[4096], sample[4096];
    if (ide_home_transfer(0, 8, reference, 0)) { home_limit = 0; return -1; }
#endif
    if (piix_secondary(id)) {
        home_pio32 = 1;
        home_block = multiple_count(id);
        /* Require the wide data port to reproduce the complete marker
           before enabling a single write. */
        memset(tag, 0xff, sizeof tag);
        if (ide_home_transfer(0, 1, tag, 0) || memcmp(tag, expected, SECTOR)) {
#ifdef NATIVE_DIAGNOSTICS
            dma_restore();
#endif
            home_limit = 0;
            return -1;
        }
    }
#ifdef NATIVE_DIAGNOSTICS
    if (dma_port) {
        if (ide_home_transfer(0, 8, sample, 0) || memcmp(sample, reference, sizeof reference)) {
            dma_restore();
            home_limit = 0;
            return -1;
        }
        console_write("Home PIIX3 DMA read verified.\n");
    }
#endif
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
#endif

static int raw_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    unsigned limit = slave ? PACKAGE_SECTORS : VM_SECTORS;
    if (slave && !write && lba == PACKAGE_SECTORS && count == 1) ++limit;
    if (!data || !count || lba >= limit || count > limit - lba) return -1;
#ifdef USHERB_INSTALLER
    if (slave) return -1;
#ifdef NATIVE_DESKTOP
    if (write && phase != COMMITTING) return -1;
#endif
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
#if defined(USHERB_INSTALLER) && defined(NATIVE_DESKTOP)
    if (slave || phase != COMMITTING) return -1;
#endif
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
static uint8_t *const data_image = (void *)(196UL << 20);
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
    /* Enrollment also needs the guest getrandom() RDRAND source. */
    if (!(c & (1u << 31)) || !(c & (1u << 30))) return 0;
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

/* A module may contain executable code immediately above the ext2 volume.
   None of those bytes are addressable through the filesystem interface. */
static int module_size_valid(void)
{
#ifdef NATIVE_DESKTOP
    return bash_bytes >= DATA_SECTORS * SECTOR + 64 &&
           bash_bytes <= DATA_SECTORS * SECTOR + INSTALL_ELF_LIMIT;
#else
    return bash_bytes == DATA_SECTORS * SECTOR;
#endif
}

int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    if (slave || !data || !module_size_valid() ||
        !count || lba >= DATA_SECTORS || count > DATA_SECTORS - lba) return -1;
    if (write) {
#ifdef NATIVE_DESKTOP
        if (phase != ENROLLING) return -1;
        memcpy(data_image + lba * SECTOR, data, count * SECTOR);
        return 0;
#else
        return -1;
#endif
    }
    memcpy(data, data_image + lba * SECTOR, count * SECTOR);
    return 0;
}

int ide_flush(int slave)
{
#ifdef NATIVE_DESKTOP
    /* Every accepted enrollment write was copied to RAM synchronously. */
    return !slave && phase == ENROLLING ? 0 : -1;
#else
    (void)slave;
    return -1;
#endif
}

#ifdef NATIVE_DESKTOP
#include "desktop.h"
#include "sha256.h"

/* fs_mount verifies the single ext2 inode table at block 5, with 256
   inodes of 256 bytes. Check the stored size and mode as well as fs_read's
   text result so an embedded NUL cannot hide a second record. */
static int account_read(const char *path, char *out, unsigned mode)
{
    int ino = fs_ino(path);
    if (ino < 11 || ino > 256 || fs_read(path, out)) return 0;
    const uint8_t *node = data_image + 5 * 1024 + (ino - 1) * 256;
    uint16_t actual;
    uint32_t bytes;
    memcpy(&actual, node, sizeof actual);
    memcpy(&bytes, node + 4, sizeof bytes);
    return actual == (0100000 | mode) && bytes == strlen(out);
}

static const char *after_hash(const char *p)
{
    static const char tail[] = ":0:0:99999:7:::\n";
    if (strncmp(p, "$2b$10$", 7) || strlen(p) < 60) return NULL;
    for (unsigned i = 7; i < 60; ++i)
        if (!strchr("./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", p[i]))
            return NULL;
    if (strncmp(p + 60, tail, sizeof tail - 1)) return NULL;
    return p + 60 + sizeof tail - 1;
}

static int account_rows(const char *path, const char *first, const char *name,
                        const char *last)
{
    char text[FS_MAX_FILE + 1];
    size_t a = strlen(first), b = strlen(name);
    return account_read(path, text, 0644) && !strncmp(text, first, a) &&
           !strncmp(text + a, name, b) && !strcmp(text + a + b, last);
}

static int accounts_valid(int enrolled)
{
    char text[FS_MAX_FILE + 1];
    if (!account_read("/etc/shadow", text, 0600)) return 0;
    if (!enrolled) return !strcmp(text, "!Usherb-Setup-v1!\n");
    if (strncmp(text, "root:", 5)) return 0;
    const char *user = after_hash(text + 5);
    if (!user || *user < 'a' || *user > 'z') return 0;
    char name[25];
    unsigned n = 0;
    while (n < sizeof name - 1 && user[n] &&
           strchr("abcdefghijklmnopqrstuvwxyz0123456789_-", user[n])) ++n;
    if (user[n] != ':') return 0;
    memcpy(name, user, n);
    name[n] = 0;
    if (!strcmp(name, "root") || !strcmp(name, "nobody")) return 0;
    const char *second = user + n + 1;
    const char *end = after_hash(second);
    if (!end || *end || !memcmp(text + 5, second, 60)) return 0;
    if (!account_rows("/etc/passwd", "root:x:0:0:root:/home/desktop:/bin/bash\n",
                      name, ":x:1000:1000:Desktop:" DESKTOP_HOME ":/bin/bash\n") ||
        !account_rows("/etc/group", "root:x:0:\n", name, ":x:1000:\n")) return 0;
    if (!account_read("/etc/machine-id", text, 0644) || strlen(text) != 33 ||
        text[32] != '\n' || text[12] != '4' || !strchr("89ab", text[16])) return 0;
    for (unsigned i = 0; i < 32; ++i)
        if (!strchr("0123456789abcdef", text[i])) return 0;
    return 1;
}

/* The supervisor mappings keep both code images out of PID 1's address
   space. Detect any change in these GRUB inputs while it was running.
   This comparison does not authenticate the CD itself. */
static int unchanged_images(int enrolled)
{
    static SHA256_HASH initial;
    SHA256_HASH current;
    Sha256Context context;
    Sha256Initialise(&context);
    Sha256Update(&context, &package_bytes, sizeof package_bytes);
    Sha256Update(&context, image, package_bytes);
    Sha256Update(&context, (const void *)INSTALL_ELF_BASE, bash_bytes - DATA_SECTORS * SECTOR);
    Sha256Finalise(&context, &current);
    if (!enrolled) initial = current;
    return !memcmp(&initial, &current, sizeof current);
}
#endif

static int images_valid(void)
{
    if (!module_size_valid() || package_bytes % SECTOR ||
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
    const uint8_t *elf = (const void *)INSTALL_ELF_BASE;
    /* ELF64, little endian, v1, EM_X86_64. The loader validates segments. */
    if (memcmp(elf, "\177ELF\002\001\001", 7) || elf[18] != 62 || elf[19]) return 0;
    int enrolled = phase == RECHECKING;
    return accounts_valid(enrolled) && unchanged_images(enrolled);
#else
    return 1;
#endif
}

/* Compare every byte, in 1 MiB chunks. A NULL source denotes all zeros. */
static int matches(unsigned lba, unsigned count, const uint8_t *source)
{
#ifdef NATIVE_DESKTOP
    /* 8 MiB is a user address after enrollment. The supervisor-only
       last MiB of the first module arena never overlaps either payload. */
    uint64_t *scratch = (void *)(INSTALL_ELF_BASE + INSTALL_ELF_LIMIT);
    _Static_assert(INSTALL_ELF_BASE == (196UL << 20) + DATA_SECTORS * SECTOR &&
                   INSTALL_ELF_BASE + INSTALL_ELF_LIMIT + (1UL << 20) <= (204UL << 20),
                   "installer module and readback buffer bounds");
#else
    uint64_t *scratch = (void *)(8UL << 20);
#endif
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

static int ready_to_install(void)
{
#ifdef NATIVE_DESKTOP
    if (!install_guest()) return 0;
#endif
    return images_valid() && drive_sectors(0) == VM_SECTORS &&
           matches(0, 1, target) && matches(1, VM_SECTORS - 1, NULL) &&
           drive_sectors(0) == VM_SECTORS && matches(0, 1, target);
}

#ifdef NATIVE_DESKTOP
int ide_prepare_enrollment(void)
{
    if (phase != FRESH) return -1;
    phase = CHECKING;
    if (!ready_to_install()) return -1;
    phase = ENROLLING;
    return 0;
}
#endif

int ide_install_prepared(void)
{
#ifdef NATIVE_DESKTOP
    if (phase != ENROLLING) return -1;
    phase = RECHECKING;  /* seal RAM, remount ext2 and repeat all target checks */
#endif
    if (!ready_to_install()) return -1;
#ifdef NATIVE_DESKTOP
    phase = COMMITTING;
#endif

    /* Keep sector zero unbootable until the rest has passed readback. */
    unsigned body = package_bytes / SECTOR - 1;
    console_write("[1/3] Copying and checking the system...\n");
    if (write_verified(1, body, image + SECTOR)) return -2;
    console_write("[2/3] Preparing the ext2 data area...\n");
    if (write_verified(DATA_LBA, DATA_SECTORS, data_image) ||
        write_verified(MARKER_LBA, 1, installed)) return -2;
    console_write("[3/3] Verifying the target and enabling BIOS boot...\n");
#ifdef NATIVE_DESKTOP
    if (drive_sectors(0) != VM_SECTORS) return disk_error("device check", 0);
#endif
    if (!matches(0, 1, target)) return disk_error("target check", 0);
    return write_verified(0, 1, image);
}
#endif
