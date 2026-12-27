/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_FRAMEBUFFER_H
#define USHERB_FRAMEBUFFER_H

#include <stdint.h>

int framebuffer_begin(void);
void framebuffer_end(void);

void framebuffer_clear(uint32_t color);
void framebuffer_pixel(int x, int y, uint32_t color);
void framebuffer_rect(int x, int y, int width, int height, uint32_t color);

#endif