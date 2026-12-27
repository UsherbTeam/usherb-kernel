# SPDX-License-Identifier: GPL-2.0-only
"""Inspect wlrun --gtk over QMP while its Wayland client holds each frame."""
import time


def check_scene(vm, moved):
    # tests/wlsession.c uses one opaque 800x600 parent and two 96x64 children.
    # Stay clear of the compositor's software pointer at the screen center.
    bg = "22344f"
    old, new = (142, 118), (310, 406)
    (x, y), (a, b) = (new, old) if moved else (old, new)
    expected = {
        (8, 8): bg, (798, 598): bg,
        (x - 1, y): bg, (x, y - 1): bg,
        (x, y): "f5ad36", (x + 15, y + 63): "f5ad36",
        (x + 16, y): "35d4c6", (x + 95, y + 63): "35d4c6",
        (x + 96, y): bg, (x, y + 64): bg,
        (a, b): bg, (a + 48, b + 32): bg,
        (523, 361): bg, (524, 361): "d7568f",
        (619, 424): "d7568f", (620, 424): bg,
    }
    # The virtual display may consume an update after the frame callback.
    # Require two stable samples so a stale pending position cannot pass.
    until = time.monotonic() + 5
    stable = 0
    while True:
        w, h, frame = vm.screenshot()
        problem = f"unexpected screen size {w}x{h}"
        if (w, h) == (800, 600):
            for (px, py), color in expected.items():
                offset = 3 * (py * w + px)
                actual = frame[offset:offset + 3].hex()
                if actual != color:
                    problem = f"pixel ({px},{py}) expected {color}, got {actual}"
                    break
            else:
                problem = None
        stable = 0 if problem else stable + 1
        if stable == 2:
            return
        if time.monotonic() >= until:
            raise AssertionError(f"subsurface moved={moved}: {problem or 'unstable display'}")
        time.sleep(0.1)


def run_subsurface(vm):
    vm.process.stdin.write(b"wlsession --pixels\n")
    vm.process.stdin.flush()
    log = ""
    for phase in ("pending", "moved"):
        marker = f"wlsession capture {phase}\r\n".encode("ascii")
        log += vm.expect(marker, timeout=60)
        check_scene(vm, phase == "moved")
        vm.process.stdin.write(b"\n")
        vm.process.stdin.flush()
    log += vm.expect(timeout=30)
    if "wlsession OK" not in log.splitlines() or any(error in log for error in (
            "wlsession FAIL", "User fault vector=", "CPU fault vector=",
            "recovery console", "Function not implemented", "pgrp pipe")):
        raise AssertionError(f"Wayland session failed: {log!r}")
    print("Synchronized and desynchronized Wayland children passed QMP pixel checks.")
