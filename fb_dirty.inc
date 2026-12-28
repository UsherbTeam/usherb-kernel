/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by runtime.c. No user instructions can run during a scan on our
   single CPU. Each address space has its own PTEs for the same VRAM. */
#ifndef FB_INVALIDATE
#define FB_INVALIDATE(addr) __asm__ volatile ("invlpg (%0)" :: "r"(addr) : "memory")
#endif

static void collect_fb_damage(unsigned slot, int removing)
{
    const struct space *s = &spaces[slot];
    word length = s->memory.fb_length;
    if (!length || !(s->memory.fb_prot & WRITE)) return;
    volatile word *table = spaces[slot].pixels;
    unsigned pages = (length + PAGE - 1) / PAGE;
    unsigned first = pages, end = 0, count = 0;
    enum { LOCAL_LIMIT = 32, MERGE_GAP = 8 };
    unsigned short changed[LOCAL_LIMIT];
    int installed = !removing && slot == VM_SLOT;
    for (unsigned i = 0; i < pages; ++i) {
        word entry = table[i];
        if (!(entry & PTE_DIRTY)) continue;
        table[i] = entry & ~(word)PTE_DIRTY;
        /* Skip a clean gap larger than 32 KiB. Consecutive rows of a
           narrow cursor still share one range at every supported pitch. */
        if (!end || i > end + MERGE_GAP) {
            if (end) display_written(first * PAGE, (end - first) * PAGE);
            first = i;
        }
        end = i + 1;
        if (installed && count < LOCAL_LIMIT) changed[count++] = i;
    }
    if (!end) return;
    display_written(first * PAGE, (end - first) * PAGE);

    /* A switch or unmap reloads CR3 in install_space(). If this table
       stays installed, forget cached D bits before the next user store.
       Avoid thousands of individual invalidations on full repaints. */
    if (count == LOCAL_LIMIT) flush();
    else for (unsigned i = 0; i < count; ++i)
        FB_INVALIDATE(FB_USER + changed[i] * PAGE);
}

void runtime_fb_damage(void)
{
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i) {
#ifdef NATIVE_DESKTOP
        if (!vm_refs[i]) continue; /* shared VM is scanned once */
#else
        if (!spaces[i].state.pid) continue;
#endif
        collect_fb_damage(i, 0);
    }
}
