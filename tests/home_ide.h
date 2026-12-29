/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only IDE adapter for the real Home filesystem. No physical I/O. */
#ifndef USHERB_TEST_HOME_IDE_H
#define USHERB_TEST_HOME_IDE_H
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../home.c"

static unsigned test_game_app;
unsigned process_game_app(void) { return test_game_app; }

static unsigned char *image;
static unsigned data_sectors, read_sectors, expected;
static int stop_before_selector;

unsigned long runtime_realtime_ms(void) { return 1700000000123UL; }
int ide_home_probe(void) { return HOME_V2_SECTORS; }
int ide_home_flush(void) { return 0; }

int ide_home_transfer(unsigned lba, unsigned count, void *data, int writing)
{
    assert(lba && count && lba < HOME_V2_SECTORS && count <= HOME_V2_SECTORS - lba);
    if (lba < data_lba(0)) {
        /* Neither extension may touch the gap before the first data block.
           M3 mounts must never read or write any M4-only metadata sector. */
        assert(lba + count <= (expected == 36864 ? TAIL_LBA : TAIL_MAP_LBA + 4));
    }
    unsigned char *p = image + 512UL * lba;
    if (writing) {
        if (lba <= 2 && stop_before_selector) return -1;
        if (lba >= data_lba(0)) data_sectors += count;
        memcpy(p, data, count * 512UL);
    } else {
        if (lba >= data_lba(0)) read_sectors += count;
        memcpy(data, p, count * 512UL);
    }
    return 0;
}

static void scratch(void *p, size_t bytes)
{
    assert(mmap(p, bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_FIXED_NOREPLACE | MAP_ANONYMOUS, -1, 0) == p);
}

#endif
