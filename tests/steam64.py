# SPDX-License-Identifier: GPL-2.0-only
"""Isolated Steam amd64 startup. No NAT, login input or UI success claim."""
from itertools import product
import os
import re
import select
import sys
import tempfile
import time

from native import PROMPT, scheduler_snapshot, session

VERSIONS = ("1792618285", "1797911173")
VALVE_START = re.compile(rb"Steam Client launched with:[^\r\n]*/steamrt64/steam(?:['\"\s]|$)")


def launch(vm, version, backend):
    cmd = f"desktopuser --steam /opt/audit/prepare-steam64 {version} {backend}; echo loader-rc=$?"
    out = vm.run(cmd, f"Steam amd64 {version} staged on empty Home, UID 1000", timeout=90)
    if "loader-rc=0" not in out.splitlines() or "not found" in out or "User fault" in out:
        raise AssertionError("Steam amd64 dependency trace failed")
    for lib in ("libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0"):
        if not any(row.strip().startswith(lib + " => /lib/x86_64-linux-gnu/") for row in out.splitlines()):
            raise AssertionError("Unresolved distribution dependency " + lib)

    if backend == "sdl":
        for soname in ("libSDL3.so.0", "libSDL3_ttf.so.0"):
            if not any("Steam audit dlopen OK " in row and row.endswith("/" + soname)
                       for row in out.splitlines()):
                raise AssertionError("Could not load the supplied " + soname)

    # New process and a clean environment. A loader listing alone cannot
    # satisfy the Steam-owned startup marker below.
    vm.process.stdin.write(b"xsession --steam; echo steam64-rc=$?\n")
    vm.process.stdin.flush()
    log = bytearray()
    started = time.monotonic()
    limit = started + 150
    observed = None
    failed = False
    try:
        while time.monotonic() < limit:
            if not select.select([vm.process.stdout], [], [], .25)[0]:
                continue
            data = os.read(vm.process.stdout.fileno(), 8192)
            if not data:
                raise RuntimeError("VM stopped in the amd64 client")
            log.extend(data)
            if len(log) > 1024 * 1024:
                raise AssertionError("Excessive Steam output")
            if any(s in log for s in (b"CPU fault", b"User fault", b"Halted.",
                                      b"steam: child terminated by signal", b"steam: execve:",
                                      b"free():", b"double free", b"Fatal Assertion Failed",
                                      b"The futex facility returned an unexpected error code")):
                # Read the remainder of an abort report or a fault record
                # even if it is split between multiple debug console writes.
                failed = True
                limit = min(limit, time.monotonic() + 2)
            if observed is None and VALVE_START.search(log):
                observed = time.monotonic()
                # Allow time to collect the updater's network error on this
                # intentionally disconnected VM. It may show a modal dialog.
                limit = min(limit, observed + 25)
            if log.endswith(PROMPT):
                break
        if failed:
            raise AssertionError("Fault or failed Steam process")
        if b"BFileExists( m_FontFile" in log or b"ILocalize::AddFile() failed" in log:
            raise AssertionError("Steam updater could not load its UI resources")
        # Supplying SDL does not force Valve to use it. The bridge
        # can still select Xlib. Without a NIC the newer SDL updater
        # can receive a final shutdown before its first display request.
        # Verify that exact offline exchange, and check visible pixels
        # independently in the online F3 test.
        selection = re.search(rb"Using update UI: (sdl|xwin)\b", log)
        if not selection:
            raise AssertionError("No updater display backend")
        chosen = selection.group(1).decode()
        if chosen != backend and not (version == "1792618285" and backend == "sdl" and chosen == "xwin"):
            raise AssertionError("Unexpected updater display backend " + chosen)
        if b"Create window" not in log:
            if chosen != "sdl" or not all(item in log for item in (
                    b"Steam needs to be online to update", b"ProcessNextMessage: socket disconnected",
                    b"No more messages are expected - exiting", b"steam64-rc=254")):
                raise AssertionError("Missing window and no orderly offline SDL shutdown")
            print("SDL shut down offline before painting. No SDL frame verified here.")
        print("Supplied", backend, "selected", chosen, "window request", b"Create window" in log)
        for marker in (b"X11 server and pixel readback OK",
                       b"-child-update-ui-socket",
                       b"Steam updated client reused from Home, SHA256 OK",
                       b"Starting Valve client on Usherb (steamrt64/steam, DISPLAY=:0)"):
            if marker not in log:
                raise AssertionError(f"Missing startup marker {marker!r}")
        if observed is None:
            raise AssertionError("No amd64 Valve client startup message")
        if b"Starting Valve bootstrap" in log or b"Valve package SHA256 OK" in log:
            raise AssertionError("The amd64 smoke test unexpectedly used the installer")
        print("Valve amd64 ELF reached updater startup", version, backend,
              "after", round(observed - started, 2), "seconds. No login or game test.")
    finally:
        print(log[:5000].decode("ascii", "replace"), flush=True)
        if len(log) > 5000:
            print(log[max(5000, len(log) - 3000):].decode("ascii", "replace"), flush=True)
        if observed is None and not log.endswith(PROMPT):
            scheduler_snapshot(vm)


def main():
    versions = sys.argv[1:] or VERSIONS
    failed = []
    for version, backend in product(versions, ("sdl", "xwin")):
        if version not in VERSIONS:
            raise SystemExit("Expected a pinned Valve client build number")
        print("Testing Valve amd64 startup on fresh offline VM", version, backend, flush=True)
        try:
            # session() defaults to snapshot disks. Each run discards its
            # installation and uses a separate trace file on the builder.
            with tempfile.TemporaryDirectory() as work:
                previous = os.getcwd()
                try:
                    os.chdir(work)
                    with session(nat=False, prefer_kvm=True) as vm:
                        launch(vm, version, backend)
                finally:
                    os.chdir(previous)
        except (AssertionError, TimeoutError, RuntimeError) as error:
            print(version, backend, repr(error), flush=True)
            failed.append(f"{version}/{backend}")
    if failed:
        raise AssertionError("Steam amd64 startup failed for " + ", ".join(failed))


if __name__ == "__main__":
    main()
