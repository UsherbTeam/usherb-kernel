/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by process.c. Each thread owns three descriptors; the GDT only
 * contains the currently returning thread's entries on this single CPU. */
struct user_desc32 {
    uint32_t entry, base, limit, flags;
};
struct segments32 {
    struct user_desc32 tls[TLS32_COUNT];
    uint16_t fs, gs;
};
/* Keep the scheduler's fixed stride and avoid a second large BSS array.
   Slots are indexed by the scheduler, independently of the current PID. */
_Static_assert((TASK_BASE + TASK_BYTES) % _Alignof(struct segments32) == 0,
               "i386 TLS alignment");
_Static_assert(TASK_BYTES + SLOTS * sizeof(struct segments32) <= MIB / 2,
               "task and i386 TLS tables overlap the signal reserve");
static struct segments32 *const compat = (void *)(TASK_BASE + TASK_BYTES);
extern volatile uint64_t tls32_gdt[TLS32_COUNT];
unsigned char compat_live; /* inspected by the assembly user entry stubs */

enum {
    SEG32 = 1, READONLY32 = 8, GRAN32 = 16, ABSENT32 = 32, AVL32 = 64,
    EMPTY32 = ABSENT32 | READONLY32
};

static int desc32_valid(const struct user_desc32 *d)
{
    /* DPL 3, 32-bit expand-up data segments only. No user-supplied code,
       system, non-present or long mode descriptors enter the GDT. */
    if (!(d->flags & SEG32) || (d->flags & ~(SEG32 | READONLY32 | GRAN32 | AVL32)) ||
        d->limit > 0xfffff) return -22;
    if (d->base && !user_ok(d->base, 1)) return -14;
    return 0;
}

static uint64_t descriptor32(const struct user_desc32 *d)
{
    if (!d->flags) return 0;
    uint64_t base = d->base, limit = d->limit;
    unsigned access = d->flags & READONLY32 ? 0xf1 : 0xf3;
    unsigned attrs = 4 | (d->flags & GRAN32 ? 8 : 0) | (d->flags & AVL32 ? 1 : 0);
    return (limit & 0xffff) | ((base & 0xffffff) << 16) | ((uint64_t)access << 40) |
           ((limit & 0xf0000) << 32) | ((uint64_t)attrs << 52) | ((base >> 24) << 56);
}

static long thread_area32(word addr, int set)
{
    struct user_desc32 d;
    if (!user_ok(addr, set ? sizeof d : sizeof d.entry)) return -14;
    memcpy(&d, (const void *)addr, set ? sizeof d : sizeof d.entry);
    struct segments32 *s = &compat[active];
    int allocate = set && d.entry == UINT32_MAX;
    unsigned i = d.entry - TLS32_FIRST;
    if (allocate) {
        for (i = 0; i < TLS32_COUNT && s->tls[i].flags; ++i) {}
        if (i == TLS32_COUNT) return -3;
        d.entry = TLS32_FIRST + i;
    }
    if (i >= TLS32_COUNT) return -22;
    if (!set) {
        if (!user_writable(addr, sizeof d)) return -14;
        d = s->tls[i];
        if (!d.flags) d = (struct user_desc32){.entry = TLS32_FIRST + i, .flags = EMPTY32};
        memcpy((void *)addr, &d, sizeof d);
        return 0;
    }
    if (!d.base && !d.limit && (!d.flags || d.flags == EMPTY32)) {
        if (allocate) return -22;
        s->tls[i] = (struct user_desc32){0};
        return 0;
    }
    int rc = desc32_valid(&d);
    if (rc) return rc;
    if (allocate) {
        if (!user_writable(addr, sizeof d.entry)) return -14;
        memcpy((void *)addr, &d.entry, sizeof d.entry);
    }
    s->tls[i] = d;
    return 0;
}

void compat_reset(void)
{
    compat[active] = (struct segments32){.fs = 0x1b, .gs = 0x1b};
}

/* A userspace selector can be null or refer to a descriptor the syscall
 * just deleted. Never feed an arbitrary selector to a ring-0 MOV Sreg. */
static uint16_t selector32(unsigned sel, const struct segments32 *s)
{
    unsigned i = (sel >> 3) - TLS32_FIRST;
    if ((sel & 7) == 3 && i < TLS32_COUNT && s->tls[i].flags) return sel;
    return sel ? 0x1b : 0;
}

void compat_save(void)
{
    struct segments32 *s = &compat[active];
    __asm__ volatile ("movw %%fs, %0; movw %%gs, %1"
                      : "=m"(s->fs), "=m"(s->gs));
    __asm__ volatile ("movw %0, %%fs; movw %0, %%gs; movw %0, %%ds; movw %0, %%es"
                      : : "r"((uint16_t)0x1b) : "memory");
    for (unsigned i = 0; i < TLS32_COUNT; ++i) tls32_gdt[i] = 0;
    compat_live = 0;
}

void compat_restore(void)
{
    const struct segments32 *s = &compat[active];
    for (unsigned i = 0; i < TLS32_COUNT; ++i) tls32_gdt[i] = descriptor32(&s->tls[i]);
    uint16_t fs = selector32(s->fs, s), gs = selector32(s->gs, s);
    __asm__ volatile ("movw %0, %%fs; movw %1, %%gs" : : "r"(fs), "r"(gs) : "memory");
    compat_live = 1;
}
