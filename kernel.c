/* SPDX-License-Identifier: GPL-2.0-only */
#include "build/usherb_version.h"
#include <stdbool.h>
#include <stdint.h>
#include "kernel.h"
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

/* Console input is consumed synchronously, with interrupts only enabled
   around HLT. Keep the BIOS timer as a fallback in addition to PS/2 and
   serial wakeups, so missing an edge cannot leave the console asleep. */
struct gate {
    uint16_t low, selector;
    uint8_t ist, flags;
    uint16_t mid;
    uint32_t high, reserved;
} __attribute__((packed));

static struct gate idt[48];
extern void irq_wake(void);


static void init_interrupts(void) {
    for (unsigned i = 0; i < 48; i++) {
        uintptr_t fn = (uintptr_t)(i < 32 ? fault_handlers[i] : irq_wake);
        idt[i] = (struct gate){fn, 8, 0, 0x8e, fn >> 16, fn >> 32, 0};
    }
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
    out8(0x21, 0xec); out8(0xa1, 0xff);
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

/* BIOS-initialized PC keyboard, translated scan set 1, US layout. */
static int key_event(uint8_t sc) {
    static const char plain[] =
        "\0\0331234567890-=\b\t"
        "qwertyuiop[]\n\0"
        "asdfghjkl;'\x60\0\\"
        "zxcvbnm,./\0*\0 ";
    static const char shifted[] =
        "\0\033!@#$%^&*()_+\b\t"
        "QWERTYUIOP{}\n\0"
        "ASDFGHJKL:\"~\0|"
        "ZXCVBNM<>?\0*\0 ";
    static bool extended, ctrl, caps;
    static unsigned shift;
    if (sc == 0xe0) {
        extended = true;
        return -1;
    }
    bool ext = extended;
    extended = false;
    bool down = !(sc & 0x80);
    unsigned key = sc & 0x7f;
    if (key == 0x1d) {
        ctrl = down;
        return -1;
    }
    if (ext) {
        if (down && key == 0x1c) return '\n';
        if (down && key == 0x35) return '/';
        return -1;
    }
    if (key == 0x2a || key == 0x36) {
        unsigned mask = key == 0x2a ? 1 : 2;
        shift = down ? shift | mask : shift & ~mask;
        return -1;
    }
    if (!down) return -1;
    if (key == 0x3a) caps = !caps;
    if (key >= sizeof(plain) - 1 || !plain[key]) return -1;
    char c = plain[key];
    bool letter = c >= 'a' && c <= 'z';
    if (ctrl && letter) return c - 'a' + 1;
    return (!!shift != (letter && caps)) ? shifted[key] : c;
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

int console_getc(void) {
    for (;;) {
        uint8_t status = in8(0x64);
        if (status != 0xff && (status & 1)) {
            uint8_t sc = in8(0x60);
            if (!(status & 0xe0)) {
                int c = key_event(sc);
                if (c >= 0) return c;
            }
            continue;
        }
        if (serial && (in8(COM1 + 5) & 1)) {
            int c = serial_event(in8(COM1));
            if (c >= 0) return c;
            continue;
        }
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }
}

_Noreturn void machine_halt(void) {
    for (;;) __asm__ volatile ("cli; hlt");
}

_Noreturn void machine_reboot(void) {
    for (unsigned i = 0; i < 100000 && (in8(0x64) & 2); i++)
        __asm__ volatile ("pause");
    out8(0x64, 0xfe);
    out8(0xcf9, 0x06);
    machine_halt();
}

/* Bash runs without readline. Hold a canonical line for its small reads. */
int tty_read(char *dst, unsigned long count) {
    static char line[1024];
    static unsigned pos, end;
    if (!count) return 0;
    if (pos == end) {
        pos = end = 0;
        int full = 0;
        for (;;) {
            int c = console_getc();
            if (c == 4 && !full) break; /* EOF must never submit a truncated command. */
            if (c == 3 || c == 21) {
                end = 0;
                full = 0;
                console_write(c == 3 ? "^C\n" : "^U\n");
                line[end++] = '\n';
                break;
            }
            if (c == '\n' || c == 4) {
                console_putc('\n');
                if (full) {
                    console_write("Input too long. Line discarded.\n");
                    end = 0;
                }
                line[end++] = '\n';
                break;
            }
            if (full) continue;
            if (c == '\b' || c == 127) {
                if (end) { --end; console_putc('\b'); }
            } else if (c == '\t' || (c >= 32 && c <= 126)) {
                if (end >= sizeof line - 1) full = 1;
                else {
                    if (c == '\t') c = ' ';
                    line[end++] = (char)c;
                    console_putc(c);
                }
            }
        }
    }
    unsigned n = end - pos;
    if (count < n) n = count;
    memcpy(dst, line + pos, n);
    pos += n;
    return (int)n;
}

void kernel_main(void) {
    init_interrupts();
    init_serial();
    console_clear();
    console_write("Usherb Kernel " USHERB_VERSION " (x86_64)\n");
    if (!display_init()) console_write("Graphics: /dev/fb0 ready. Try fbtest in window mode.\n");
    if (pkg_init() < 0) console_write("Package archive is invalid. No packages loaded.\n");
    if (vfs_init() < 0)
        console_write("Filesystem unavailable. Running without a data disk.\n");
    if (pkg_mount() < 0) console_write("Package disk invalid. Live installs disabled.\n");
    if (net_init() == 0) console_write("RTL8139 ready. Try net status or pkg list.\n");
    if (start_init() < 0) console_write("Could not start /sbin/runit from the boot image.\n");
    console_write("Usherb recovery console\n");
    shell_run();
    machine_halt();
}
