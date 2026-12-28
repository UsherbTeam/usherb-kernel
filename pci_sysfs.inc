/* SPDX-License-Identifier: GPL-2.0-only */
/* Equivalent to the read-only identity attributes of Linux pci-sysfs.c.
 * No config files, BAR addresses, ROM or device write handles. This is a
 * boot snapshot. The single CPU serializes lookup and directory callbacks. */
enum { PCI_DEVICES = 64, PCI_ROWS = 7 * PCI_DEVICES };
static struct sysfs_entry sysfs_entries[COUNT(sysfs_base) + PCI_ROWS];
static unsigned sysfs_count;
static struct { char path[64], text[10]; } pci_attributes[PCI_ROWS];

static void pci_hex(char *out, unsigned n, unsigned value)
{
    while (n) {
        out[--n] = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
}

static void pci_row(unsigned bdf, const char *name, unsigned width, unsigned value)
{
    unsigned i = sysfs_count - COUNT(sysfs_base);
    if (i >= PCI_ROWS) return;
    char *p = pci_attributes[i].path, *value_text = pci_attributes[i].text;
    static const char prefix[] = "/sys/bus/pci/devices/";
    strcpy(p, prefix);
    char *address = p + sizeof prefix - 1;
    strcpy(address, "0000:00:00.0");
    pci_hex(address + 5, 2, bdf >> 8);
    pci_hex(address + 8, 2, (bdf >> 3) & 31);
    pci_hex(address + 11, 1, bdf & 7);
    if (name) {
        if (width > 6 || strlen(p) + 2 + strlen(name) > sizeof pci_attributes[i].path) return;
        address[12] = '/';
        strcpy(address + 13, name);
        strcpy(value_text, "0x");
        pci_hex(value_text + 2, width, value);
        value_text[width + 2] = '\n';
        value_text[width + 3] = 0;
    }
    sysfs_entries[sysfs_count++] = (struct sysfs_entry){p, name ? value_text : NULL};
}

static void sysfs_initialize(void)
{
    struct pci_identity devices[PCI_DEVICES];
    unsigned count = pci_inventory(devices, COUNT(devices));
    memcpy(sysfs_entries, sysfs_base, sizeof sysfs_base);
    sysfs_count = COUNT(sysfs_base);
    for (unsigned i = 0; i < count; ++i) {
        const struct pci_identity *p = &devices[i];
        pci_row(p->bdf, NULL, 0, 0);
        pci_row(p->bdf, "vendor", 4, p->id);
        pci_row(p->bdf, "device", 4, p->id >> 16);
        pci_row(p->bdf, "class", 6, p->class_revision >> 8);
        pci_row(p->bdf, "revision", 2, p->class_revision);
        if (p->subsystem_valid) {
            pci_row(p->bdf, "subsystem_vendor", 4, p->subsystem);
            pci_row(p->bdf, "subsystem_device", 4, p->subsystem >> 16);
        }
    }
}
