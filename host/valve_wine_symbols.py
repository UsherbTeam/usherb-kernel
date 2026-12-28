#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Resolve Usherb Wine guest faults against this build's own native ELF files."""
from pathlib import Path
import re
import subprocess as sp
import sys

ROOT = Path(__file__).resolve().parents[1] / "build" / "valve-wine"
# The guest supplies addresses only. Never take a filename from the log.
FILES = ("ntdll.so", "wine", "wineserver")
MODULE = re.compile(r"\b(\d+):\s+file=(\S+).*generating link map")
BASE = re.compile(r"\b(\d+):\s+.*base:\s*(0x[0-9a-f]+)\s+size:\s*(0x[0-9a-f]+)", re.I)
FAULT = re.compile(r"User fault .*pid=(0x[0-9a-f]+).*rip=(0x[0-9a-f]+)", re.I)


def explain(lines):
    pending, mappings = {}, {}
    for line in lines:
        # QEMU console is also escaped inside some assertion messages.
        if len(line) > 4096 or "AssertionError:" in line:
            continue
        if entry := MODULE.search(line):
            pending[int(entry[1])] = entry[2].rsplit("/", 1)[-1]
        elif entry := BASE.search(line):
            pid = int(entry[1])
            name = pending.pop(pid, None)
            if name in FILES:
                mappings[pid, name] = (int(entry[2], 16), int(entry[3], 16))
        elif entry := FAULT.search(line):
            pid, rip = int(entry[1], 16), int(entry[2], 16)
            for (owner, name), (base, size) in mappings.items():
                if owner != pid or not base <= rip < base + size:
                    continue
                addr = rip - base
                obj = ROOT / name
                print(f"Wine guest PID {pid} RIP {rip:#x} = {name}+{addr:#x}", flush=True)
                sp.run(["addr2line", "-e", obj, "-fCi", hex(addr)], check=True)
                sp.run(["objdump", "-d", "--no-show-raw-insn",
                        f"--start-address={addr}", f"--stop-address={addr + 40}", obj],
                       check=True)
                break
            else:
                print(f"Wine guest PID {pid} RIP {rip:#x} outside traced Wine ELF mappings")


if __name__ == "__main__":
    with Path(sys.argv[1]).open(errors="replace") as log:
        explain(log)
