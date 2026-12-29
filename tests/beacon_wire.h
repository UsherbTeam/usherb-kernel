/* SPDX-License-Identifier: GPL-2.0-only */
/* Private protocol of the packaged Beacon Lights PE and its supervisor.
 * No filenames, pointers, dimensions or GPU packets cross the pipes. */
#ifndef USHERB_BEACON_WIRE_H
#define USHERB_BEACON_WIRE_H
#include <stdint.h>
enum { BEACON_WIDTH = 320, BEACON_HEIGHT = 192, BEACON_END = 127 };
struct beacon_event { uint8_t tag[3], phase; };
struct beacon_reply { uint32_t phase, fence; };
_Static_assert(sizeof(struct beacon_event) == 4 && sizeof(struct beacon_reply) == 8,
               "Beacon wire layout");
static inline uint32_t beacon_color(unsigned turn, unsigned lamp)
{
    return lamp == turn ? 0x49dccau : lamp < turn ? 0xffb938u : 0x243756u;
}
static inline uint32_t beacon_facet(uint32_t color)
{
    return (color & 0xfefefeu) >> 1;
}
#endif
