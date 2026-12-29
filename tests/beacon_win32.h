/* SPDX-License-Identifier: GPL-2.0-only */
/* Win32 side, included only by the built-in Beacon Lights executable. */
#ifndef USHERB_BEACON_WIN32_H
#define USHERB_BEACON_WIN32_H
#include "beacon_wire.h"

static int device_frames;
static uint32_t last_fence;

static void beacon_read(void *dst, DWORD bytes)
{
    unsigned char *p = dst;
    while (bytes) {
        DWORD n = 0, wanted = bytes > 4096 ? 4096 : bytes;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), p, wanted, &n, NULL) ||
            !n || n > wanted) ExitProcess(107);
        p += n;
        bytes -= n;
    }
}

static void beacon_event(unsigned phase)
{
    const struct beacon_event event = {{0x1e, 'B', '3'}, (uint8_t)phase};
    DWORD n = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &event, sizeof event, &n, NULL) ||
        n != sizeof event) ExitProcess(108);
    if (phase == BEACON_END) return;
    struct beacon_reply reply;
    beacon_read(&reply, sizeof reply);
    if (reply.phase != phase || !reply.fence ||
        ((phase & 1) ? reply.fence != last_fence : reply.fence == last_fence)) ExitProcess(109);
    last_fence = reply.fence;
}

static void beacon_receive(unsigned turn, DWORD *pixels)
{
    /* Finish all outstanding Win32 writes before reusing the DIB memory. */
    GdiFlush();
    beacon_event(2 * turn);
    beacon_read(pixels, BEACON_WIDTH * BEACON_HEIGHT * sizeof *pixels);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned x = 64 + 96 * i;
        uint32_t rgb = beacon_color(turn, i);
        if ((pixels[96 * BEACON_WIDTH + x] & 0xffffff) != rgb ||
            (pixels[99 * BEACON_WIDTH + x + 14] & 0xffffff) != beacon_facet(rgb))
            ExitProcess(110);
    }
}
#endif
