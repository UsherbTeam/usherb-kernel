/* SPDX-License-Identifier: GPL-2.0-only */
#include "build/usherb_version.h"
#include <stdbool.h>
#include <stdint.h>
#include "kernel.h"
#ifdef NATIVE_DESKTOP
#include "home.h"
#endif
#include "input.h"
#include "ide.h"
#include "display.h"
#include "packages.h"
#include "net.h"
#include "arch.h"
#include "runtime.h"
#include "vfs.h"
#include "string.h"

enum { COLS = 80, ROWS = 25, COM1 = 0x3f8, BLANK = 0x0720 };
static volatile uint16_t *const vga = (volatile uint16_t *)0xb8000;
static unsigned cursor;
static bool serial;

static inline uint8_t in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" :: "a"(value), "Nd"(port));
}

/* IRQ0 preempts user mode. Interrupts received while the kernel is idle
   only wake the polling loop, which drains the device queues. */
struct gate {
    uint16_t low, selector;
    uint8_t ist, flags;
    uint16_t mid;
    uint32_t high, reserved;
} __attribute__((packed));

#ifdef NATIVE_DESKTOP
static struct gate idt[0x81];
#else
static struct gate idt[48];
#endif
extern void irq_wake(void), irq_slave_wake(void);

/* Always allow IRQ0 (PIT), IRQ1 (keyboard) and IRQ4 (UART). Open the
   cascade on master IRQ2 and slave IRQ12 only for a live mouse session. */
void mouse_irq(int enabled) {
    out8(0xa1, enabled ? 0xef : 0xff);
    out8(0x21, enabled ? 0xe8 : 0xec);
}

static void init_interrupts(void) {
    for (unsigned i = 0; i < 48; i++) {
        uintptr_t fn = (uintptr_t)(i < 32 ? fault_handlers[i] :
                                   i == 32 ? irq_timer : i < 40 ? irq_wake : irq_slave_wake);
        idt[i] = (struct gate){fn, 8, 0, 0x8e, fn >> 16, fn >> 32, 0};
    }
#ifdef NATIVE_DESKTOP
    /* Linux arch/x86/kernel/idt.c marks #BP user-callable. Without
       DPL 3, a one-byte INT3 reaches #GP with an IDT error code instead
       of the SIGTRAP handler. Keep an interrupt gate and the same TSS.
       No other exception entry or device IRQ changes privilege. */
    idt[3].flags = 0xee;
    /* The only other user gate is the i386 syscall ABI. */
    uintptr_t entry = (uintptr_t)int80_entry;
    idt[0x80] = (struct gate){entry, 8, 0, 0xee, entry >> 16, entry >> 32, 0};
#endif
    const struct {
        uint16_t limit;
        uintptr_t base;
    } __attribute__((packed)) idtr = {sizeof(idt) - 1, (uintptr_t)idt};
    __asm__ volatile ("lidt %0" :: "m"(idtr) : "memory");

    /* Remap both PICs above exception vectors, mask the slave entirely. */
    out8(0x20, 0x11); out8(0xa0, 0x11);
    out8(0x21, 0x20); out8(0xa1, 0x28);
    out8(0x21, 4);    out8(0xa1, 2);
    out8(0x21, 1);    out8(0xa1, 1);
    /* PIT channel 0, rate generator, approximately 100 time slices/s. */
    out8(0x43, 0x34);
    out8(0x40, 11932 & 255);
    out8(0x40, 11932 >> 8);
    mouse_irq(0);
}

static void init_serial(void) {
    if (in8(COM1 + 5) == 0xff) return;
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 0x80);
    out8(COM1, 1);                 /* 115200 baud */
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 3);             /* 8N1 */
    out8(COM1 + 2, 7);
    out8(COM1 + 4, 0x0b);
    out8(COM1 + 1, 1);             /* receive interrupt */
    serial = true;
}

static void tx(char c) {
    if (!serial) return;
    while (!(in8(COM1 + 5) & 0x20)) __asm__ volatile ("pause");
    out8(COM1, (uint8_t)c);
}

static void update_cursor(void) {
    out8(0x3d4, 14); out8(0x3d5, cursor >> 8);
    out8(0x3d4, 15); out8(0x3d5, cursor);
}

void console_clear(void) {
    if (display_active()) return;
    for (unsigned i = 0; i < COLS * ROWS; i++) vga[i] = BLANK;
    cursor = 0;
    update_cursor();
    for (const char *seq = "\033[2J\033[H"; *seq; seq++) tx(*seq);
}

void console_putc(char c) {
    /* Keep serial diagnostics available during graphics, but leave the
       saved text cursor, CRTC and video memory alone until the last close. */
    if (display_active()) {
        if (c == '\n') tx('\r');
        tx(c);
        return;
    }
    switch (c) {
    case '\n':
        cursor += COLS - cursor % COLS;
        tx('\r');
        tx('\n');
        break;
    case '\r':
        cursor -= cursor % COLS;
        tx(c);
        break;
    case '\b':
        if (cursor) {
            vga[--cursor] = BLANK;
            tx('\b'); tx(' '); tx('\b');
        }
        break;
    case '\t':
        do console_putc(' '); while (cursor % 8);
        return;
    default:
        if ((unsigned char)c < 32 || (unsigned char)c > 126) c = '?';
        vga[cursor++] = 0x0700 | (unsigned char)c;
        tx(c);
    }
    if (cursor >= COLS * ROWS) {
        for (unsigned i = 0; i < COLS * (ROWS - 1); i++)
            vga[i] = vga[i + COLS];
        cursor -= COLS;
        for (unsigned i = cursor; i < COLS * ROWS; i++) vga[i] = BLANK;
    }
    update_cursor();
}

void console_write(const char *s) {
    while (*s) console_putc(*s++);
}

static int serial_event(uint8_t c) {
    static bool previous_cr;
    static unsigned escape;
    bool skip = previous_cr && c == '\n';
    previous_cr = c == '\r';
    if (skip) return -1;

    /* Ignore unsupported arrow and function key escape sequences. */
    if (c == 27) {
        escape = 1;
        return -1;
    }
    if (escape == 1) {
        escape = 0;
        if (c == '[' || c == 'O') {
            escape = 2;
            return -1;
        }
    } else if (escape == 2) {
        if (c >= 0x40 || c < 0x20) escape = 0;
        if (c >= 0x20) return -1;
    }
    if (c == '\r') return '\n';
    if (c == 127) return '\b';
    return c;
}

static int try_getc(void) {
    int c = input_tty_char();
    if (c >= 0) return c;
    /* Bound a poll even if the UART keeps sending ignored escape bytes. */
    for (unsigned i = 0; serial && i < 64 && (in8(COM1 + 5) & 1); ++i) {
        c = serial_event(in8(COM1));
        if (c >= 0) return c;
    }
    return -1;
}

int console_getc(void) {
    for (;;) {
        int c = try_getc();
        if (c >= 0) return c;
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }
}

_Noreturn void machine_halt(void) {
    for (;;) __asm__ volatile ("cli; hlt");
}

_Noreturn void machine_reboot(void) {
    console_write("Usherb: resetting PC.\n");
    /* QEMU i440FX: request a system reset by raising bit 2 after bit 1.
       Let the chipset reset take effect before trying the 8042 fallback. */
    out8(0xcf9, 0x02);
    out8(0xcf9, 0x06);
    for (unsigned i = 0; i < 1000000; ++i) __asm__ volatile ("pause");
    for (unsigned i = 0; i < 100000 && (in8(0x64) & 2); ++i)
        __asm__ volatile ("pause");
    out8(0x64, 0xfe);
    machine_halt();
}

/* Poll and read share one canonical line. An empty complete line is a
   pending EOF, consumed by the next nonzero-length read exactly once. */
static struct {
    char line[1024];
    unsigned pos, end;
    bool complete, full;
} tty;

static int tty_echo = 1;

int tty_echo_enabled(void) { return tty_echo; }
void tty_set_echo(int enabled) { tty_echo = !!enabled; }

int tty_ready(void) {
    if (tty.complete) return 1;
    for (unsigned i = 0; i <= sizeof tty.line; ++i) {
        int c = try_getc();
        if (c < 0) return 0;
        if (c == 4 && !tty.full) {
            tty.complete = true;
            return 1;
        }
        if (c == 3 || c == 21) {
            memset(tty.line, 0, tty.end);
            tty.end = 0;
            console_write(c == 3 ? "^C\n" : "^U\n");
            tty.line[tty.end++] = '\n';
            tty.complete = true;
            return 1;
        }
        if (c == '\n' || c == 4) {
            console_putc('\n');
            if (tty.full) {
                memset(tty.line, 0, tty.end);
                console_write("Input too long. Line discarded.\n");
                tty.end = 0;
            }
            tty.line[tty.end++] = '\n';
            tty.complete = true;
            return 1;
        }
        if (tty.full) continue;
        if (c == '\b' || c == 127) {
            if (tty.end) {
                tty.line[--tty.end] = 0;
                if (tty_echo) console_putc('\b');
            }
        } else if (c == '\t' || (c >= 32 && c <= 126)) {
            if (tty.end == sizeof tty.line - 1) tty.full = true;
            else {
                if (c == '\t') c = ' ';
                tty.line[tty.end++] = (char)c;
                if (tty_echo) console_putc(c);
            }
        }
    }
    return 0;
}

int tty_read(char *dst, unsigned long count) {
    if (!count) return 0;
    while (!tty_ready()) __asm__ volatile ("sti; hlt; cli" ::: "memory");
    unsigned n = tty.end - tty.pos;
    if (count < n) n = count;
    if (n) {
        memcpy(dst, tty.line + tty.pos, n);
        /* ECHO can change between input and a partial read. */
        memset(tty.line + tty.pos, 0, n);
    }
    tty.pos += n;
    if (tty.pos == tty.end) {
        tty.pos = tty.end = 0;
        tty.full = tty.complete = false;
    }
    return (int)n;
}

void kernel_main(void) {
    init_interrupts();
    init_serial();
    console_clear();
#ifdef USHERB_INSTALLER
    installer_main();
#else
    console_write("Usherb Kernel " USHERB_VERSION " (x86_64)\n");
    if (!display_init()) {
        if (display_vmware())
#ifdef USHERB_SVGA3_EXPERIMENTAL
            console_write("Graphics: VMware SVGA, 800x600. Try fbtest or yde.\n");
#else
            console_write("Graphics: VMware SVGA II, 800x600. Try fbtest or yde.\n");
#endif
        else
            console_write("Graphics: /dev/fb0 ready. Try fbtest or yde in window mode.\n");
    }
    if (pkg_init() < 0) console_write("Package archive is invalid. No packages loaded.\n");
    if (vfs_init() < 0)
        console_write("Filesystem unavailable. Running without a data disk.\n");
    if (pkg_mount() < 0) console_write("Package disk invalid. Live installs disabled.\n");
#ifdef NATIVE_DESKTOP
    if (home_mount() > 0) {
        console_write(home_block_size() == 131072 ? "Home disk mounted (8 GiB).\n" :
                      "Home disk mounted (2 GiB).\n");
    } else console_write("Home disk not mounted. Limited storage.\n");
    int desktop = pkg_native_mount();
    if (desktop <= 0 || !pkg_lookup("/usr/bin/usherb-login", &(unsigned long){0})) {
        console_write("Native login system unavailable. Check the Desktop disk.\n");
        machine_halt();
    }
    pkg_desktop_list();
    console_write(desktop > 0 ? "Native desktop disk mounted.\n" :
                  desktop ? "Invalid desktop disk.\n" : "No native desktop disk.\n");
#endif
    if (net_init() == 0) {
        char status[128];
        net_status(status);
        console_write(status);
    }
    if (start_init() < 0) console_write("Could not start /sbin/runit from the boot image.\n");
#ifndef NATIVE_DESKTOP
    console_write("Usherb recovery console\n");
    shell_run();
#else
    console_write("Native session ended. Power off or reboot to log in.\n");
#endif
    machine_halt();
#endif
}
