# SPDX-License-Identifier: GPL-2.0-only
"""Compile a complete US evdev keymap for the guest's Wayland compositor."""

import ctypes as c


def us_keymap():
    class Names(c.Structure):
        _fields_ = [(name, c.c_char_p)
                    for name in ("rules", "model", "layout", "variant", "options")]

    xkb = c.CDLL("libxkbcommon.so.0")
    libc = c.CDLL(None)
    ptr = c.c_void_p
    xkb.xkb_context_new.argtypes = [c.c_int]
    xkb.xkb_context_new.restype = ptr
    xkb.xkb_context_unref.argtypes = [ptr]
    xkb.xkb_context_unref.restype = None
    xkb.xkb_keymap_new_from_names.argtypes = [ptr, c.POINTER(Names), c.c_int]
    xkb.xkb_keymap_new_from_names.restype = ptr
    xkb.xkb_keymap_get_as_string.argtypes = [ptr, c.c_int]
    xkb.xkb_keymap_get_as_string.restype = ptr
    xkb.xkb_keymap_unref.argtypes = [ptr]
    xkb.xkb_keymap_unref.restype = None
    libc.free.argtypes = [ptr]
    libc.free.restype = None

    names = Names(b"evdev", b"pc105", b"us", b"", b"")
    ctx = xkb.xkb_context_new(0)
    if not ctx:
        raise RuntimeError("Cannot initialize libxkbcommon")
    keymap = data = None
    try:
        keymap = xkb.xkb_keymap_new_from_names(ctx, c.byref(names), 0)
        if not keymap:
            raise RuntimeError("Cannot compile the US keymap. Install xkb-data.")
        data = xkb.xkb_keymap_get_as_string(keymap, 1)  # XKB_KEYMAP_FORMAT_TEXT_V1
        if not data:
            raise RuntimeError("Cannot export the US keymap")
        # wl_keyboard.keymap includes the final NUL byte in its size.
        return c.string_at(data) + b"\0"
    finally:
        if data:
            libc.free(data)
        if keymap:
            xkb.xkb_keymap_unref(keymap)
        xkb.xkb_context_unref(ctx)
