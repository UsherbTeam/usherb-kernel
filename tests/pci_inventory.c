/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the same selector walk as the guest, using a small PCI model. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#define NATIVE_DESKTOP 1
#include "../svga.h"
#define COUNT(t) (sizeof(t) / sizeof((t)[0]))
enum { PCI_ADDRESS = 0xcf8 };
static unsigned selector;
static uint32_t in32(unsigned port) { assert(port == PCI_ADDRESS); return selector; }
static void out32(unsigned port, uint32_t v) { assert(port == PCI_ADDRESS); selector = v; }
static uint32_t pci_read(unsigned address, unsigned offset)
{
    assert(address & 0x80000000u);
    selector = address | offset;
    unsigned bdf = (address >> 8) & 65535;
    if (bdf != 8 && bdf != 9 && bdf != 0x610 && bdf != 0x618)
        return UINT32_MAX;
    switch (offset) {
    case 0: return bdf == 0x610 ? 0x040515ad : 0x12348086;
    case 8: return bdf == 0x610 ? 0x03000003 : 0x06040001;
    case 12: return bdf == 8 ? 0x00810000 : bdf == 0x610 ? 0 : 0x00010000;
    case 0x18: return 6 << 8; /* two bridges and a cycle */
    case 0x2c: assert(bdf == 0x610); return 0x040515ad;
    default: assert(0); return 0;
    }
}
#include "../pci_enum.inc"
static const struct sysfs_entry { const char *path, *value; } sysfs_base[] = {
    { "/sys", NULL }, { "/sys/bus/pci/devices", NULL }
};
#include "../pci_sysfs.inc"
static const char *attr(const char *path)
{
    for (unsigned i = 0; i < sysfs_count; ++i)
        if (!strcmp(sysfs_entries[i].path, path))
            return sysfs_entries[i].value ? sysfs_entries[i].value : "dir";
    return NULL;
}
#define GPU "/sys/bus/pci/devices/0000:06:02.0"
int main(void)
{
    selector = 0x80001234;
    struct pci_identity one[1];
    assert(pci_inventory(one, 1) == 1 && one[0].bdf == 8 && selector == 0x80001234);
    sysfs_initialize();
    assert(selector == 0x80001234 && sysfs_count == COUNT(sysfs_base) + 3*5 + 7);
    assert(!strcmp(attr("/sys/bus/pci/devices/0000:00:01.1"), "dir"));
    assert(!strcmp(attr(GPU "/class"), "0x030000\n"));
    assert(!strcmp(attr(GPU "/vendor"), "0x15ad\n"));
    assert(!strcmp(attr(GPU "/device"), "0x0405\n"));
    assert(!strcmp(attr(GPU "/revision"), "0x03\n"));
    assert(!strcmp(attr(GPU "/subsystem_device"), "0x0405\n"));
    assert(!attr(GPU "/config") && !attr(GPU "/resource0"));
    puts("PCI identity, bridge walk, valid functions and selector restore OK");
}
