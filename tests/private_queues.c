/* SPDX-License-Identifier: GPL-2.0-only */
/* Host regression. Simulate hardware, then inspect the actual driver
 * queues and the kernel's pipe/AF_UNIX ring after synthetic reads. */
#include <assert.h>
#include <stdio.h>
#define USHERB_VMMOUSE_TEST
#include "../input.c"

int display_width(void) { return 800; }
int display_height(void) { return 600; }
unsigned long net_millis(void) { return 1; }
int user_writable(unsigned long p, unsigned long n) { return p && n; }
void mouse_irq(int enabled) { assert(!enabled); }

static uint8_t in8(uint16_t port)
{
    assert(port == STATUS);
    return 0xff; /* no controller I/O, including on close */
}

static struct vm_regs vm_cpuid(unsigned leaf)
{
    (void)leaf;
    return (struct vm_regs){0};
}

static struct vm_regs vm_call(unsigned command, unsigned arg)
{
    (void)command;
    (void)arg;
    assert(0);
    return (struct vm_regs){0};
}

static void empty_bytes(const void *p, size_t n)
{
    const unsigned char *data = p;
    for (size_t i = 0; i < n; ++i) assert(!data[i]);
}

static void check_input(void)
{
    struct stream *s = &streams[KEYBOARD];
    s->open = 1;
    s->head = QUEUE - 1;
    keyboard_byte(30);
    assert(s->count == 2 && pressed(s, 30));
    struct event e;
    assert(input_read(KEYBOARD, &e, sizeof e - 1, 1) == -EINVAL);
    assert(s->count == 2 && s->events[QUEUE-1].code == 30);
    assert(input_read(KEYBOARD, &e, sizeof e, 1) == (long)sizeof e);
    assert(e.type == EV_KEY && e.code == 30 && e.value == 1);
    empty_bytes(s->events + QUEUE - 1, sizeof e);
    assert(s->head == 0 && s->count == 1 && s->events[0].seconds == 0);
    assert(s->events[0].microseconds == 1000 && pressed(s, 30));

    /* Overflow drops old reports but retains EVIOCGKEY state for resync. */
    for (unsigned i = 0; i < QUEUE / 2; ++i) keyboard_byte(30);
    assert(s->count == 4 && s->events[0].code == SYN_DROPPED);
    assert(s->events[2].value == 2 && pressed(s, 30));
    empty_bytes(s->events + 4, (QUEUE - 4) * sizeof e);
    input_close(KEYBOARD);
    empty_bytes(s, sizeof *s);
    assert(input_read(KEYBOARD, &e, sizeof e, 1) == -ENODEV);

    keyboard_byte(30);
    assert(tty_count == 1 && input_tty_char() == 'a' && !tty_count);
    empty_bytes(tty_keys, sizeof tty_keys);

    s = &streams[MOUSE];
    s->open = 1;
    mouse_byte(9);
    mouse_byte(23);
    mouse_byte(0);
    empty_bytes(packet, sizeof packet);
    assert(input_read(MOUSE, &e, sizeof e, 1) == (long)sizeof e);
    assert(e.type == EV_REL && e.code == REL_X && e.value == 23);
    empty_bytes(s->events, sizeof e);
    assert(s->count == 2 && pressed(s, BTN_LEFT));
    mouse_byte(8); /* partial packet at handoff */
    vm_mouse.raw[0] = 123;
    input_close(MOUSE);
    empty_bytes(s, sizeof *s);
    empty_bytes(packet, sizeof packet);
    empty_bytes(&vm_mouse, sizeof vm_mouse);
    assert(!packet_size);
}

/* A small, odd capacity exercises every head and both sides of a wrap. */
enum { PIPE_SIZE = 17 };
struct channel { size_t head, length; char data[PIPE_SIZE]; };
#include "../byte_queue.inc"

static void check_ring(void)
{
    char input[PIPE_SIZE], output[PIPE_SIZE] = {0};
    for (size_t i = 0; i < PIPE_SIZE; ++i) input[i] = (char)(i+1);
    struct vector in[] = {{(unsigned long)input, 3}, {0, 0},
                          {(unsigned long)(input+3), PIPE_SIZE-3}};
    struct vector out[] = {{(unsigned long)output, 5},
                           {(unsigned long)(output+5), PIPE_SIZE-5}};
    for (size_t h = 0; h < PIPE_SIZE; ++h)
        for (size_t n = 0; n <= PIPE_SIZE; ++n)
            for (size_t take = 0; take <= n; ++take) {
                struct channel q = {.head = h};
                memset(q.data, 99, sizeof q.data); /* outside the active span */
                queue_vectors(&q, in, 3, n, 1);
                q.length = n;
                queue_vectors(&q, out, 2, take, 0); /* peek */
                assert(!memcmp(input, output, take) && q.head == h && q.length == n);
                for (size_t j = 0; j < n; ++j)
                    assert(q.data[(h+j)%PIPE_SIZE] == input[j]);
                queue_consume(&q, take);
                assert(q.head == (h+take)%PIPE_SIZE && q.length == n-take);
                for (size_t j = 0; j < PIPE_SIZE; ++j) {
                    int expected = j < take ? 0 : j < n ? input[j] : 99;
                    assert(q.data[(h+j)%PIPE_SIZE] == expected);
                }
                queue_discard(&q);
                assert(!q.head && !q.length);
                for (size_t j = 0; j < PIPE_SIZE; ++j)
                    assert(q.data[(h+j)%PIPE_SIZE] == (j < n ? 0 : 99));
            }
}

int main(void)
{
    check_input();
    check_ring();
    puts("Private input and local queue erasure OK");
    return 0;
}
