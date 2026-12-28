# SPDX-License-Identifier: GPL-2.0-only
"""Pixel probes for the monochrome launcher in actual guest screenshots."""


def layout(w, h):
    width = max(448, min(1024, w*5//12, h*3//4))
    height = width*3//4
    pad, gap = width*45//1000, width//60
    left, top = (w-width)//2+pad, (h-height+22)//2
    inner = width-2*pad
    return width, height, pad, gap, left, top, inner


def at(frame, w, x, y):
    i = 3*(y*w+x)
    return int.from_bytes(frame[i:i+3], "big")


def launcher_active(frame, w=1280, h=720, windows=False):
    width, height, pad, gap, left, top, inner = layout(w, h)
    field = top+pad+(width*84//1000)//2
    tabs = top+height-pad-(width*106//1000)//2
    tab = left+int(windows)*(inner//2)
    return (at(frame, w, left+gap, field) == 0x1b1b1b and
            at(frame, w, tab+pad, tabs) == 0x292929 and
            at(frame, w, tab+inner//2-pad, tabs) == 0x292929)


def card(index, w, h):
    width, _, _, gap, left, top, inner = layout(w, h)
    cw, pitch = (inner-gap)//2, width*103//1000
    return (left+(index % 8//4)*(cw+gap),
            top+width*194//1000+(index % 4)*pitch, cw, pitch-gap)


def card_center(index, w=1280, h=720):
    x, y, cw, ch = card(index, w, h)
    return x+cw//2, y+ch//2


def selected(frame, index, w=1280, h=720):
    x, y, cw, ch = card(index, w, h)
    # Opaque left and right margins distinguish focus even on bright foam.
    return all(at(frame, w, px, y+ch//2+dy) == 0x1b1b1b
               for px in (x+4, x+cw-4) for dy in (-3, 0, 3))
