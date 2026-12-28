/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VMMouse protocol, negotiation and report decoding adapted from
 * Linux v6.8 drivers/input/mouse/vmmouse.c.
 * Copyright (C) 2014, VMware, Inc. All Rights Reserved.
 * Authors: Dmitry Torokhov and Thomas Hellstrom.
 *
 * Usherb uses the I/O form of VMWARE_HYPERCALL (Linux v6.8
 * arch/x86/include/asm/vmware.h), one opt-in event stream, and the
 * current display dimensions. No general port access is exposed.
 */
enum {
    VM_GETVERSION = 10, VM_DATA = 39, VM_STATUS = 40, VM_COMMAND = 41,
    VM_RESTRICT = 86, VM_CPL0 = 1, VM_PORT = 0x5658,
    VM_MAGIC = 0x564d5868, VM_ENABLE = 0x45414552, VM_DISABLE = 0xf5,
    VM_ABSOLUTE = 0x53424152, VM_VERSION = 0x3442554a,
    VM_RELATIVE = 0x10000, VM_LEFT = 0x20, VM_RIGHT = 0x10, VM_MIDDLE = 8,
    VM_BATCH = 16
};
#define VM_ERROR 0xffff0000u

struct vm_regs { uint32_t a, b, c, d; };
static struct {
    int active, pending;
    unsigned raw[2];
} vm_mouse;

#ifdef USHERB_VMMOUSE_TEST
static struct vm_regs vm_cpuid(unsigned leaf);
static struct vm_regs vm_call(unsigned command, unsigned arg);
#else
static struct vm_regs vm_cpuid(unsigned leaf)
{
    struct vm_regs r;
    __asm__ volatile ("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d)
                      : "a"(leaf), "c"(0));
    return r;
}

static struct vm_regs vm_call(unsigned command, unsigned arg)
{
    struct vm_regs r = {VM_MAGIC, arg, command, VM_PORT};
    unsigned si = 0, di = 0;
    __asm__ volatile ("inl %%dx, %%eax"
                      : "+a"(r.a), "+b"(r.b), "+c"(r.c), "+d"(r.d),
                        "+S"(si), "+D"(di) : : "memory");
    return r;
}
#endif

static int vm_supported(void)
{
    /* Never probe arbitrary physical I/O ports on bare metal. The emulated
       vmport is independent of QEMU's selected video controller. */
    if (!(vm_cpuid(1).c & (1u << 31))) return 0;
    struct vm_regs r = vm_cpuid(0x40000000);
    uint32_t vendor[3] = {r.b, r.c, r.d};
    if (memcmp(vendor, "VMwareVMware", 12) &&
        memcmp(vendor, "KVMKVMKVM\0\0\0", 12) &&
        memcmp(vendor, "TCGTCGTCGTCG", 12)) return 0;
    r = vm_call(VM_GETVERSION, 0);
    return r.b == VM_MAGIC && r.a != UINT32_MAX;
}

static void vm_stop(void)
{
    if (!vm_mouse.active) return;
    vm_call(VM_COMMAND, VM_DISABLE);
    vm_mouse.active = vm_mouse.pending = 0;
}

/* Host axes are inclusive 0..65535. Round once, in pixels, and use the
   active mode even after switching out of and back into QHD. */
static int vm_pixel(unsigned axis)
{
    unsigned extent = axis == ABS_X ? display_width() : display_height();
    return (vm_mouse.raw[axis] * (extent - 1) + 32767u) / 65535u;
}

static int vm_drain(void)
{
    if (!vm_mouse.pending) return 0;
    uint32_t status = vm_call(VM_STATUS, 0).a;
    unsigned words = status & 0xffff;
    if ((status & VM_ERROR) == VM_ERROR || (words & 3)) goto fail;

    /* Only fetch whole packets already advertised. Bound time in the
       input pump and leave excess reports on the host for the next poll.
       Several host events can share a single PS/2 notification. */
    for (unsigned n = 0; words && n < VM_BATCH; ++n, words -= 4) {
        if (streams[MOUSE].count + 7 > QUEUE) break;
        struct vm_regs r = vm_call(VM_DATA, 4);
        if ((r.a & VM_ERROR) == VM_ERROR) goto fail;
        unsigned buttons = (r.a & VM_LEFT ? 1u : 0) | (r.a & VM_RIGHT ? 2u : 0) |
                           (r.a & VM_MIDDLE ? 4u : 0);
        int wheel = -(int8_t)r.d;
        if (r.a & VM_RELATIVE) {
            /* The host may temporarily switch to relative input, e.g.
               pointer capture. Bound deltas before negating signed Y. */
            int32_t x = r.b, y = r.c;
            if (x < -65535 || x > 65535 || y < -65535 || y > 65535) goto fail;
            mouse_report(0, x, -y, wheel, buttons);
        } else {
            if (r.b > 65535 || r.c > 65535) goto fail;
            vm_mouse.raw[ABS_X] = r.b;
            vm_mouse.raw[ABS_Y] = r.c;
            mouse_report(1, vm_pixel(ABS_X), vm_pixel(ABS_Y), wheel, buttons);
        }
    }
    vm_mouse.pending = words != 0;
    return 0;

fail:
    /* Interpret the next complete packet as ordinary PS/2. Never apply
       the placeholder delta from a VMMouse notification to the cursor. */
    vm_stop();
    mouse_report(0, 0, 0, 0, 0); /* release any buttons lost on disconnect */
    return -ENODEV;
}

static int vm_start(void)
{
    if (vm_mouse.active) return 0;
    if (!vm_supported()) return -ENODEV;

    /* QEMU hw/i386/vmmouse.c can retain old motion words across DISABLE.
       Skip only a bounded, previously advertised backlog before the ID.
       Never dispatch the previous session's clicks into this one. */
    uint32_t before = vm_call(VM_STATUS, 0).a;
    unsigned old = before & 0xffff;
    if (old > 1024 || (old & 3)) old = 0;
    vm_call(VM_COMMAND, VM_ENABLE);
    uint32_t status = vm_call(VM_STATUS, 0).a;
    unsigned words = status & 0xffff;
    if ((status & VM_ERROR) == VM_ERROR || !words) goto fail;
    if (words > old) {
        for (unsigned i = 0; i < old; i += 4) vm_call(VM_DATA, 4);
    }
    if (vm_call(VM_DATA, 1).a != VM_VERSION) goto fail;
    vm_call(VM_RESTRICT, VM_CPL0); /* optional on older hosts */
    vm_call(VM_COMMAND, VM_ABSOLUTE);
    vm_mouse.active = vm_mouse.pending = 1;
    vm_mouse.raw[ABS_X] = vm_mouse.raw[ABS_Y] = 32768;
    return vm_drain();

fail:
    vm_call(VM_COMMAND, VM_DISABLE);
    return -ENODEV;
}
