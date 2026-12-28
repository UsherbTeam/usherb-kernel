/* SPDX-License-Identifier: GPL-2.0-only */
/* Host regression test. The ioctl, pump, packet decode, queue and read are
   the guest driver; only hardware and kernel dependencies are simulated. */
#include <assert.h>
#include <stdio.h>
#define USHERB_VMMOUSE_TEST
#include "../input.c"

static int width = 2560, height = 1440, hypervisor = 1;
static const char *vendor = "VMwareVMware";
static int enabled, absolute_mode, restricted, bad_version, no_port;
static unsigned calls, notices, used;
static uint32_t fifo[1024];

int display_width(void) { return width; }
int display_height(void) { return height; }
unsigned long net_millis(void) { return 100; }
int user_writable(unsigned long p, unsigned long n) { return p && n; }
void mouse_irq(int enabled_irq) { assert(!enabled_irq); }

static uint8_t in8(uint16_t port)
{
    /* QEMU hw/input/ps2.c ps2_mouse_fake_event signals a +1 PS/2 step.
       No other I/O is available in this test, including during close. */
    if (port == STATUS) return notices ? FULL | AUX : 0xff;
    assert(port == DATA && notices);
    return (uint8_t[]){8, 1, 0}[(3 - notices-- % 3) % 3];
}

static struct vm_regs vm_cpuid(unsigned leaf)
{
    if (leaf == 1) return (struct vm_regs){.c = hypervisor ? 1u << 31 : 0};
    assert(leaf == 0x40000000);
    struct vm_regs result = {.a = 0x40000001};
    memcpy((uint8_t *)&result + 4, vendor, 12);
    return result;
}

static struct vm_regs vm_call(unsigned command, unsigned arg)
{
    ++calls;
    struct vm_regs result = {0};
    switch (command) {
    case 10:
        assert(!arg);
        result.a = 6;
        result.b = no_port ? 0 : 0x564d5868;
        break;
    case 41:
        if (arg == 0x45414552) {
            assert(!enabled && used < 1024);
            enabled = 1;
            fifo[used++] = bad_version ? 0 : 0x3442554a;
        } else if (arg == 0x53424152) {
            assert(enabled && restricted);
            absolute_mode = 1;
        } else {
            assert(arg == 0xf5);
            enabled = absolute_mode = restricted = 0;
        }
        break;
    case 40:
        assert(!arg);
        result.a = (enabled ? 0 : 0xffff0000u) | used;
        break;
    case 39:
        assert(enabled && (arg == 1 || arg == 4) && arg <= used);
        memcpy(&result, fifo, 4 * arg);
        used -= arg;
        memmove(fifo, fifo + arg, 4 * used);
        break;
    case 86:
        assert(enabled && arg == 1);
        restricted = 1;
        break;
    default:
        assert(0);
    }
    return result;
}

static void enqueue(unsigned flags, unsigned x, unsigned y, unsigned z)
{
    assert(absolute_mode && used <= 1020);
    fifo[used++] = flags;
    fifo[used++] = x;
    fifo[used++] = y;
    fifo[used++] = z;
}

static void check(unsigned type, unsigned code, int value)
{
    struct event e;
    assert(input_read(MOUSE, &e, sizeof e, 1) == (long)sizeof e);
    assert(e.type == type && e.code == code && e.value == value);
}

static void idle(void)
{
    unsigned prior = calls;
    assert(!input_ready(MOUSE));
    assert(calls == prior);
}

static int opt_in(void) { return input_ioctl(MOUSE, USHERB_MOUSE_ABSOLUTE, 0); }

int main(void)
{
    streams[MOUSE].open = streams[KEYBOARD].open = 1;
    assert(input_ioctl(KEYBOARD, USHERB_MOUSE_ABSOLUTE, 0) == -ENOTTY);
    hypervisor = 0;
    assert(opt_in() == -ENODEV && !calls);
    hypervisor = 1;
    vendor = "Other-Vendor";
    assert(opt_in() == -ENODEV && !calls);
    vendor = "VMwareVMware";
    no_port = 1;
    assert(opt_in() == -ENODEV && calls == 1);
    no_port = 0;
    bad_version = 1;
    assert(opt_in() == -ENODEV && !enabled);
    bad_version = 0;
    notices = 3;
    check(EV_REL, REL_X, 1);
    check(EV_SYN, SYN_REPORT, 0);
    idle();

    assert(!opt_in() && absolute_mode);
    assert(!opt_in()); /* no duplicate negotiation */
    unsigned long bits;
    assert(input_ioctl(MOUSE, 0x80084520, (unsigned long)&bits) == 8);
    assert((bits & (1u << EV_ABS)) && (bits & (1u << EV_REL)));
    assert(input_ioctl(MOUSE, 0x80084523, (unsigned long)&bits) == 8 && bits == 3);
    assert(input_ioctl(MOUSE, 0x80184540, 0) == -EFAULT);
    enqueue(0x20, 65535, 0, 0);
    enqueue(0, 0, 65535, 0);
    notices = 3; /* one signal, two reports, even with split reads */
    check(EV_ABS, ABS_X, 2559);
    check(EV_ABS, ABS_Y, 0);
    check(EV_KEY, BTN_LEFT, 1);
    check(EV_SYN, SYN_REPORT, 0);
    check(EV_ABS, ABS_X, 0);
    check(EV_ABS, ABS_Y, 1439);
    check(EV_KEY, BTN_LEFT, 0);
    check(EV_SYN, SYN_REPORT, 0);
    idle();
    int32_t info[6];
    assert(!input_ioctl(MOUSE, 0x80184541, (unsigned long)info));
    assert(info[0] == 1439 && !info[1] && info[2] == 1439 && !info[5]);

    enqueue(0x18, 32768, 32768, 0xff);
    enqueue(0x10000, -4, 3, 0);
    notices = 6;
    check(EV_ABS, ABS_X, 1280);
    check(EV_ABS, ABS_Y, 720);
    check(EV_REL, REL_WHEEL, 1);
    check(EV_KEY, BTN_RIGHT, 1);
    check(EV_KEY, BTN_MIDDLE, 1);
    check(EV_SYN, SYN_REPORT, 0);
    check(EV_REL, REL_X, -4);
    check(EV_REL, REL_Y, -3);
    check(EV_KEY, BTN_RIGHT, 0);
    check(EV_KEY, BTN_MIDDLE, 0);
    check(EV_SYN, SYN_REPORT, 0);
    idle();

    width = 1920;
    height = 1080;
    for (unsigned i = 0; i < 50; ++i) enqueue(0, 65535, 32768, 0);
    notices = 3;
    for (unsigned i = 0; i < 50; ++i) {
        check(EV_ABS, ABS_X, 1919);
        check(EV_ABS, ABS_Y, 540);
        check(EV_SYN, SYN_REPORT, 0);
    }
    assert(!used);
    idle();

    /* Invalid status must not turn a notification into relative motion. */
    fifo[used++] = 1;
    notices = 3;
    assert(!input_ready(MOUSE) && !enabled);
    assert(input_ioctl(MOUSE, 0x80184540, (unsigned long)info) == -EINVAL);
    used = 0;
    notices = 3;
    check(EV_REL, REL_X, 1);
    check(EV_SYN, SYN_REPORT, 0);

    vendor = "TCGTCGTCGTCG";
    assert(!opt_in());
    enqueue(0x20, 65535, 65535, 0);
    input_close(MOUSE);
    assert(!enabled && !active(MOUSE));
    vendor = "KVMKVMKVM\0\0\0";
    streams[MOUSE].open = 1;
    assert(!opt_in() && !used); /* stale click stayed in the old session */
    idle();
    enabled = 0; /* host disconnected */
    notices = 3;
    assert(!input_ready(MOUSE) && !vm_mouse.active);
    puts("VMMouse QHD coordinates, report boundaries, lifecycle and PS/2 fallback passed");
    return 0;
}
