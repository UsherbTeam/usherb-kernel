/* SPDX-License-Identifier: GPL-2.0-only */
#include "ide.h"
#include <stddef.h>
#include <stdint.h>

/* ATA PIO on QEMU's shared legacy IDE channel. */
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

static int wait_ata(int need_data)
{
    for (int i = 0; i < 4; ++i) (void)in8(0x3f6);
    /* A VM can be descheduled while the drive is completing its cache flush.
       Never replay a possibly completed write on timeout. */
    uint8_t status = 0;
    for (unsigned i = 0; i < 2000000; ++i) {
        status = in8(0x1f7);
        if (!status || status == 0xff) break;
        if (status & 0x80) continue;  /* BSY */
        if (status & 0x21) break;     /* DF or ERR */
        if (!!(status & 8) == need_data) return 0;
    }
    return -1;
}


static void select_drive(int slave)
{
    out8(0x1f6, slave ? 0xf0 : 0xe0);
    for (int i = 0; i < 4; ++i) (void)in8(0x3f6);
    out8(0x3f6, 2);
}

int ide_transfer(int slave, unsigned lba, unsigned count, void *data, int write)
{
    unsigned limit = slave ? 131073 : 8192; /* 64 MiB plus header, or 4 MiB */
    if (!count || lba >= limit || count > limit - lba) return -1;
    select_drive(slave);
    if (wait_ata(0) < 0) return -1;
    uint8_t *p = data;
    while (count) {
        unsigned batch = count > 128 ? 128 : count;
        out8(0x1f2, batch);
        out8(0x1f3, lba);
        out8(0x1f4, lba >> 8);
        out8(0x1f5, lba >> 16);
        out8(0x1f7, write ? 0x30 : 0x20);
        for (unsigned i = 0; i < batch; ++i) {
            if (wait_ata(1) < 0) return -1;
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

int ide_flush(int slave)
{
    select_drive(slave);
    if (wait_ata(0) < 0) return -1;
    out8(0x1f7, 0xe7);
    return wait_ata(0);
}
