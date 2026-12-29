/* SPDX-License-Identifier: GPL-2.0-only */
/* Called immediately after installing the supervisor-only UC aperture.
 * On failure no VRAM PTE has been installed and display_init can abort. */
#ifdef USHERB_SVGA_TEST
static void cb_invalidate(uintptr_t address);
#else
static void cb_invalidate(uintptr_t address)
{
    __asm__ volatile ("invlpg (%0)" :: "r"(address) : "memory");
}
#endif

static int cb_mapping_ok(volatile uint32_t *mapping, uint64_t *directory,
                         uint64_t *pages, unsigned count)
{
    if (!svga_verify_registers(mapping)) return 1;
    *directory = 0;
    for (unsigned i = 0; i < count; ++i) {
        pages[i] = 0;
        cb_invalidate((uintptr_t)mapping + 4096UL * i);
    }
    return 0;
}
