/* SPDX-License-Identifier: GPL-2.0-only */
/* PCI configuration mechanism 1 is already used by the video driver.
 * Enumerate functions on bus zero and buses reached via PCI bridges.
 * No sizing writes, device enables or user access to config space.
 * As in svga_probe(), restore the selector even if the table fills. */
unsigned pci_inventory(struct pci_identity *list, unsigned capacity)
{
    uint32_t saved = in32(PCI_ADDRESS);
    uint8_t seen[256] = {1}, buses[256] = {0};
    unsigned pending = 1, total = 0;
    for (unsigned i = 0; i < pending && total < capacity; ++i) {
        unsigned bus = buses[i];
        for (unsigned slot = 0; slot < 32 && total < capacity; ++slot) {
            unsigned functions = 1;
            for (unsigned fn = 0; fn < functions && total < capacity; ++fn) {
                unsigned bdf = (bus << 8) | (slot << 3) | fn;
                unsigned address = 0x80000000u | (bdf << 8);
                uint32_t id = pci_read(address, 0);
                if ((id & 0xffff) == 0xffff || !id) continue;
                unsigned header = (pci_read(address, 12) >> 16) & 255;
                if (!fn && (header & 128)) functions = 8;
                unsigned type = header & 127;
                uint32_t cls = pci_read(address, 8);
                list[total++] = (struct pci_identity){
                    bdf, type == 0, id, cls, type == 0 ? pci_read(address, 0x2c) : 0
                };
                if (type == 1 && (cls >> 16) == 0x0604) {
                    unsigned child = (pci_read(address, 0x18) >> 8) & 255;
                    if (!seen[child]) {
                        seen[child] = 1;
                        buses[pending++] = child;
                    }
                }
            }
        }
    }
    out32(PCI_ADDRESS, saved);
    return total;
}
