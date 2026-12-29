/* SPDX-License-Identifier: GPL-2.0-only */
/* Both i8042 ports share one data register. Interrupts only wake the
   CPU. A single polling loop routes bytes to evdev or the text console. */
#include "input.h"
#include "display.h"
#include "vmmouse.h"
#include "kernel.h"
#include "rtl8139.h"
#include "runtime.h"
#include "string.h"
#include <stdbool.h>
#include <stdint.h>

enum {
    KEYBOARD, MOUSE, DEVICES,
    EAGAIN = 11, EFAULT = 14, EBUSY = 16, ENODEV = 19, EINVAL = 22, ENOTTY = 25,
    DATA = 0x60, STATUS = 0x64, FULL = 1, BUSY = 2, AUX = 0x20, ERROR = 0xc0,
    EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3, SYN_REPORT = 0, SYN_DROPPED = 3,
    REL_X = 0, REL_Y = 1, REL_WHEEL = 8, ABS_X = 0, ABS_Y = 1,
    BTN_LEFT = 0x110, BTN_RIGHT = 0x111, BTN_MIDDLE = 0x112,
    KEY_BYTES = 768 / 8, QUEUE = 128
};

struct event {
    long seconds, microseconds;
    uint16_t type, code;
    int32_t value;
};
_Static_assert(sizeof(struct event) == 24, "Linux x86-64 input_event");

static struct stream {
    int open;
    unsigned head, count;
    uint8_t pressed[KEY_BYTES];
    struct event events[QUEUE];
} streams[DEVICES];

static unsigned extended, pause_skip, packet_size;
static uint8_t packet[3];
static uint8_t saved_mode;

static int active(int device)
{
    return (unsigned)device < DEVICES && streams[device].open;
}

static void bit_set(uint8_t *map, unsigned code)
{
    map[code / 8] |= 1u << (code % 8);
}

static void emit(struct stream *s, unsigned long ms, unsigned type, unsigned code, int value)
{
    unsigned tail = (s->head + s->count) % QUEUE;
    s->events[tail] = (struct event){
        ms / 1000, (ms % 1000) * 1000, type, code, value
    };
    ++s->count;
}

/* Reserve the complete report. A slow reader can resync via EVIOCGKEY. */
static void reserve(struct stream *s, unsigned long ms, unsigned events)
{
    if (s->count + events <= QUEUE) return;
    /* Drop only queued reports. EVIOCGKEY still needs the live key map. */
    memset(s->events, 0, sizeof s->events);
    s->head = s->count = 0;
    emit(s, ms, EV_SYN, SYN_DROPPED, 0);
    emit(s, ms, EV_SYN, SYN_REPORT, 0);
}

static int pressed(const struct stream *s, unsigned code)
{
    return !!(s->pressed[code / 8] & (1u << (code % 8)));
}

static void key(struct stream *s, unsigned long ms, unsigned code, int down)
{
    int repeat = down && pressed(s, code);
    if (down) bit_set(s->pressed, code);
    else s->pressed[code / 8] &= ~(1u << (code % 8));
    emit(s, ms, EV_KEY, code, repeat ? 2 : down);
}

/* Ordinary set-1 scan codes already match Linux key numbers. Extended
   keys need translation. Ignore fake shifts around Print Screen. */
static unsigned keyboard_code(unsigned scan, int ext)
{
    static const uint8_t e0[128] = {
        [0x1c] = 96, [0x1d] = 97, [0x35] = 98, [0x37] = 99, [0x38] = 100,
        [0x47] = 102, [0x48] = 103, [0x49] = 104, [0x4b] = 105, [0x4d] = 106,
        [0x4f] = 107, [0x50] = 108, [0x51] = 109, [0x52] = 110, [0x53] = 111,
        [0x5b] = 125, [0x5c] = 126, [0x5d] = 127
    };
    if (ext) return e0[scan];
    return scan <= 83 || (scan >= 86 && scan <= 88) ? scan : 0;
}

/* BIOS-initialized PC keyboard, translated scan set 1, US layout. */
static bool tty_extended, tty_ctrl, tty_caps;
static unsigned tty_shift;

static int key_event(uint8_t sc)
{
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
    if (sc == 0xe0) {
        tty_extended = true;
        return -1;
    }
    bool ext = tty_extended;
    tty_extended = false;
    bool down = !(sc & 0x80);
    unsigned key = sc & 0x7f;
    if (key == 0x1d) {
        tty_ctrl = down;
        return -1;
    }
    if (ext) {
        if (down && key == 0x1c) return '\n';
        if (down && key == 0x35) return '/';
        return -1;
    }
    if (key == 0x2a || key == 0x36) {
        unsigned mask = key == 0x2a ? 1 : 2;
        tty_shift = down ? tty_shift | mask : tty_shift & ~mask;
        return -1;
    }
    if (!down) return -1;
    if (key == 0x3a) tty_caps = !tty_caps;
    if (key >= sizeof(plain) - 1 || !plain[key]) return -1;
    char c = plain[key];
    bool letter = c >= 'a' && c <= 'z';
    if (tty_ctrl && letter) return c - 'a' + 1;
    return (!!tty_shift != (letter && tty_caps)) ? shifted[key] : c;
}

/* Mouse-only clients must not consume keystrokes intended for Bash.
   Decode them as they arrive, but echo only when the tty is polled. */
static uint8_t tty_keys[2048];
static unsigned tty_head, tty_count;
static bool tty_discard;

static void tty_scan(uint8_t sc)
{
    int c = key_event(sc);
    if (c < 0) return;
    if (tty_discard || tty_count == sizeof tty_keys) {
        /* Cancel an overrun instead of submitting a truncated command. */
        if (!tty_discard)
            tty_keys[(tty_head + tty_count - 1) % sizeof tty_keys] = 3;
        tty_discard = c != '\n' && c != 3 && c != 4 && c != 21;
        return;
    }
    tty_keys[(tty_head + tty_count) % sizeof tty_keys] = c;
    ++tty_count;
}

static void keyboard_byte(uint8_t byte)
{
    struct stream *s = &streams[KEYBOARD];
    if (!s->open) {
        tty_scan(byte);
        return;
    }
    if (pause_skip) { --pause_skip; return; }
    if (byte == 0xe1) { extended = 0; pause_skip = 5; return; }
    if (byte == 0xe0) { extended = 1; return; }
    unsigned code = keyboard_code(byte & 0x7f, extended);
    extended = 0;
    int down = !(byte & 0x80);
    if (!code || (!down && !pressed(s, code))) return;
    unsigned long ms = net_millis();
    reserve(s, ms, 2);
    key(s, ms, code, down);
    emit(s, ms, EV_SYN, SYN_REPORT, 0);
}

/* Motion precedes button changes, even on a click that also moves to a
   different pixel. An absolute report always carries both coordinates. */
static void mouse_report(int absolute, int x, int y, int wheel, unsigned flags)
{
    static const unsigned buttons[] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
    struct stream *s = &streams[MOUSE];
    unsigned changed = 0;
    for (unsigned i = 0; i < 3; ++i)
        if (pressed(s, buttons[i]) != (int)((flags >> i) & 1)) changed |= 1u << i;
    if (!absolute && !x && !y && !wheel && !changed) return;
    unsigned long ms = net_millis();
    reserve(s, ms, 6 + !!wheel);
    if (absolute) {
        emit(s, ms, EV_ABS, ABS_X, x);
        emit(s, ms, EV_ABS, ABS_Y, y);
    } else {
        if (x) emit(s, ms, EV_REL, REL_X, x);
        if (y) emit(s, ms, EV_REL, REL_Y, y);
    }
    if (wheel) emit(s, ms, EV_REL, REL_WHEEL, wheel);
    for (unsigned i = 0; i < 3; ++i)
        if (changed & (1u << i)) key(s, ms, buttons[i], (flags >> i) & 1);
    emit(s, ms, EV_SYN, SYN_REPORT, 0);
}

#include "vmmouse.inc"

static void discard_packet(void)
{
    packet_size = 0;
    memset(packet, 0, sizeof packet);
}

static void mouse_byte(uint8_t byte)
{
    if (!active(MOUSE) || (!packet_size && !(byte & 8))) return;
    packet[packet_size++] = byte;
    if (packet_size != 3) return;
    if (vm_mouse.active) {
        discard_packet();
        vm_mouse.pending = 1; /* PS/2 signals data, never a second motion */
        return;
    }
    unsigned flags = packet[0];
    /* Each axis is signed nine-bit; discard overflow independently.
       Positive PS/2 Y points up. Linux screen coordinates point down. */
    int dx = (flags & 64) ? 0 : packet[1] - ((flags & 16) ? 256 : 0);
    int dy = (flags & 128) ? 0 : ((flags & 32) ? 256 : 0) - packet[2];
    discard_packet();
    mouse_report(0, dx, dy, 0, flags);
}

#ifdef USHERB_VMMOUSE_TEST
static uint8_t in8(uint16_t port);
#else
static uint8_t in8(uint16_t port)
{
    uint8_t v;
    __asm__ volatile ("inb %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}
#endif

static int send_byte(uint16_t port, uint8_t value)
{
    unsigned long start = net_millis();
    for (unsigned i = 0; i < 100000 && net_millis() - start < 50; ++i) {
        uint8_t status = in8(STATUS);
        if (status == 0xff) break;
        if (!(status & BUSY)) {
            __asm__ volatile ("outb %0,%1" :: "a"(value), "Nd"(port) : "memory");
            return 0;
        }
        __asm__ volatile ("pause");
    }
    return -ENODEV;
}

static void pump(int capture_mouse)
{
    for (unsigned i = 0; i < 64; ++i) {
        uint8_t status = in8(STATUS);
        if (status == 0xff || !(status & FULL)) break;
        uint8_t byte = in8(DATA);
        if (status & ERROR) {
            if (status & AUX) discard_packet();
            else {
                extended = pause_skip = 0;
                tty_extended = false;
            }
        } else if (status & AUX) {
            if (capture_mouse) mouse_byte(byte);
        } else keyboard_byte(byte);
    }
    if (capture_mouse) vm_drain();
}

int input_tty_char(void)
{
    if (!tty_count) pump(1);
    if (!tty_count) return -1;
    int c = tty_keys[tty_head];
    tty_keys[tty_head] = 0;
    tty_head = (tty_head + 1) % sizeof tty_keys;
    --tty_count;
    return c;
}

/* Only controller commands return non-AUX replies. During mouse commands,
   route interleaved keyboard bytes normally instead of treating them as ACK. */
static int reply(int aux)
{
    unsigned long start = net_millis();
    for (unsigned i = 0; i < 200000 && net_millis() - start < 100; ++i) {
        uint8_t status = in8(STATUS);
        if (status == 0xff) break;
        if (!(status & FULL)) {
            __asm__ volatile ("pause");
            continue;
        }
        uint8_t data = in8(DATA);
        if (status & ERROR) break;
        if (!!(status & AUX) == aux) return data;
        if (!(status & AUX)) keyboard_byte(data);
    }
    return -ENODEV;
}

static int mouse_command(uint8_t command)
{
    for (unsigned tries = 0; tries < 2; ++tries) {
        if (send_byte(STATUS, 0xd4) || send_byte(DATA, command)) break;
        int ack = reply(1);
        if (ack == 0xfa) return 0;
        if (ack != 0xfe) break; /* resend */
    }
    return -ENODEV;
}

static int set_mode(uint8_t mode)
{
    if (send_byte(STATUS, 0x60)) return -ENODEV;
    return send_byte(DATA, mode);
}

static void stop_mouse(void)
{
    mouse_irq(0);
    vm_stop();
    pump(0);
    mouse_command(0xf5); /* reporting off */
    if (set_mode(saved_mode)) send_byte(STATUS, 0xae);
    discard_packet();
    memset(&vm_mouse, 0, sizeof vm_mouse);
}

static int start_mouse(void)
{
    /* Silence the BIOS keyboard briefly so a scan code cannot masquerade
       as a controller reply. Restore the enabled keyboard on every exit. */
    if (send_byte(STATUS, 0xad)) return -ENODEV;
    pump(0);
    int mode = send_byte(STATUS, 0x20) ? -1 : reply(0);
    if (mode < 0 || !(mode & 0x10)) {
        send_byte(STATUS, 0xae);
        return -ENODEV;
    }
    saved_mode = mode & ~0x10;
    /* Preserve keyboard translation, enable the AUX port and mouse IRQ. */
    if (set_mode((saved_mode & ~0x20) | 2)) {
        if (set_mode(saved_mode)) send_byte(STATUS, 0xae);
        return -ENODEV;
    }
    /* Reset to the standard three-byte protocol, check self-test and ID,
       then enable streaming before unmasking IRQ12 at the PIC. */
    if (mouse_command(0xff) || reply(1) != 0xaa || reply(1) != 0 ||
        mouse_command(0xf4)) {
        stop_mouse();
        return -ENODEV;
    }
    mouse_irq(1);
    return 0;
}

int input_open(int device)
{
    if ((unsigned)device >= DEVICES) return -ENODEV;
    struct stream *s = &streams[device];
    if (s->open) return -EBUSY;
    if (in8(STATUS) == 0xff) return -ENODEV;
    memset(s, 0, sizeof *s);
    s->open = 1;
    if (device == MOUSE && start_mouse()) {
        s->open = 0;
        return -ENODEV;
    }
    return 0;
}

void input_close(int device)
{
    if (!active(device)) return;
    if (device == MOUSE) stop_mouse();
    else {
        extended = pause_skip = 0;
        tty_extended = tty_ctrl = tty_caps = false;
        tty_shift = 0;
    }
    /* Release unread reports and held keys along with this device. */
    memset(&streams[device], 0, sizeof streams[device]);
}

int input_ready(int device)
{
    if (!active(device)) return -ENODEV;
    if (!streams[device].count) pump(1);
    return streams[device].count != 0;
}

long input_read(int device, void *buf, unsigned long count, int nonblock)
{
    if (!active(device)) return -ENODEV;
    if (!count) return 0;
    if (count < sizeof(struct event)) return -EINVAL;
    while (!input_ready(device)) {
        if (nonblock) return -EAGAIN;
        /* IRQ1 and IRQ12 wake readers, with the PIT as a fallback. */
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }
    struct stream *s = &streams[device];
    unsigned long n = 0;
    while (s->count && count - n >= sizeof(struct event)) {
        memcpy((uint8_t *)buf + n, &s->events[s->head], sizeof(struct event));
        s->events[s->head] = (struct event){0};
        s->head = (s->head + 1) % QUEUE;
        --s->count;
        n += sizeof(struct event);
    }
    return n;
}

static long copy_result(unsigned long arg, const void *value, unsigned size, unsigned limit)
{
    if (size > limit) size = limit;
    if (!size) return 0;
    if (!user_writable(arg, size)) return -EFAULT;
    memcpy((void *)arg, value, size);
    return size;
}

long input_ioctl(int device, unsigned request, unsigned long arg)
{
    if (!active(device)) return -ENODEV;
    if (device == MOUSE && request == USHERB_MOUSE_ABSOLUTE) return vm_start();
    int absolute = device == MOUSE && vm_mouse.active;
    /* All supported evdev commands copy out. user_writable checks both
       the user address range and page permissions for the actual copy. */
    if ((request & 0xc000ff00u) != 0x80004500u) return -ENOTTY;
    unsigned limit = (request >> 16) & 0x3fff;
    const unsigned version = 0x10001;
    const uint16_t id[4] = {0x11, device + 1, 1, 1}; /* BUS_I8042 */
    const char *name = device == MOUSE ? "Usherb PS/2 Mouse" : "Usherb PS/2 Keyboard";
    if (absolute) name = "Usherb VMware VMMouse";
    uint8_t bits[KEY_BYTES] = {0};
    switch (request & 0xff) {
    case 0x01: /* EVIOCGVERSION */
        if (limit != sizeof version) return -EINVAL;
        return copy_result(arg, &version, sizeof version, limit) < 0 ? -EFAULT : 0;
    case 0x02: /* EVIOCGID */
        if (limit != sizeof id) return -EINVAL;
        return copy_result(arg, id, sizeof id, limit) < 0 ? -EFAULT : 0;
    case 0x06: /* EVIOCGNAME */
        return copy_result(arg, name, strlen(name) + 1, limit);
    case 0x09: /* EVIOCGPROP */
        if (device == MOUSE) bit_set(bits, 0); /* INPUT_PROP_POINTER */
        break;
    case 0x18: /* EVIOCGKEY */
        pump(1);
        return copy_result(arg, streams[device].pressed, KEY_BYTES, limit);
    case 0x20: /* EVIOCGBIT(0) */
        bit_set(bits, EV_SYN);
        bit_set(bits, EV_KEY);
        if (device == MOUSE) bit_set(bits, EV_REL);
        if (absolute) bit_set(bits, EV_ABS);
        break;
    case 0x20 + EV_KEY:
        if (device == MOUSE) {
            bit_set(bits, BTN_LEFT);
            bit_set(bits, BTN_RIGHT);
            bit_set(bits, BTN_MIDDLE);
        } else {
            for (unsigned ext = 0; ext < 2; ++ext) {
                for (unsigned scan = 1; scan < 128; ++scan) {
                    unsigned code = keyboard_code(scan, ext);
                    if (code) bit_set(bits, code);
                }
            }
        }
        return copy_result(arg, bits, sizeof bits, limit);
    case 0x20 + EV_REL:
        if (device == MOUSE) {
            bit_set(bits, REL_X);
            bit_set(bits, REL_Y);
            if (absolute) bit_set(bits, REL_WHEEL);
        }
        break;
    case 0x20 + EV_ABS:
        if (absolute) {
            bit_set(bits, ABS_X);
            bit_set(bits, ABS_Y);
        }
        break;
    case 0x40 + ABS_X:
    case 0x40 + ABS_Y: { /* EVIOCGABS */
        if (!absolute) return -EINVAL;
        unsigned axis = request & 1;
        int maximum = (axis == ABS_X ? display_width() : display_height()) - 1;
        int32_t info[6] = {vm_pixel(axis), 0, maximum, 0, 0, 0};
        return copy_result(arg, info, sizeof info, limit) < 0 ? -EFAULT : 0;
    }
    default:
        return -ENOTTY;
    }
    /* Linux rounds these short bitmaps up to one native word. */
    return copy_result(arg, bits, sizeof(unsigned long), limit);
}
