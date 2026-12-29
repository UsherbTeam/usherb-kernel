#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Synthetic model only. The optional kernel below is linked, never booted.
set -euo pipefail
mkdir -p build
gcc -std=c11 -O2 -Wall -Wextra -Werror tests/svga3_cb.c -o build/svga3-cb-test
./build/svga3-cb-test

# The default object must not contain a device-access path for PCI 0406.
gcc -std=c11 -Os -ffreestanding -mgeneral-regs-only -DNATIVE_DESKTOP \
    -c svga.c -o build/svga3-release-check.o
if nm --defined-only build/svga3-release-check.o | grep -E ' (cb_dma|svga_verify_registers)$'; then
    echo "Experimental SVGA 3 transport in the normal build" >&2
    exit 1
fi

# Host-only test-display also runs on developers' systems without GRUB.
# The Native image builder has the real multiboot toolchain.
if [[ ${NATIVE_DESKTOP:-0} != 1 ]]; then exit 0; fi
python3 - <<'PY'
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

root = Path.cwd()
with tempfile.TemporaryDirectory(prefix="svga3-link-", dir=root / "build") as tmp:
    path = Path(tmp)
    # Isolate all generated objects and mode stamps from parallel release
    # builds. Copy user/ because its C sources include ../build/*.h.
    for source in root.iterdir():
        if source.name.startswith(".") or source.name in ("build", "user"):
            continue
        if source.is_file() or source.name in ("host", "examples"):
            (path / source.name).symlink_to(source)
    shutil.copytree(root / "user", path / "user")
    env = dict(os.environ)
    for name in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS", "MAKEOVERRIDES"):
        env.pop(name, None)
    # Only the ELF target, never test-display or any boot/image operation.
    sp.run(["make", "-s", "-j1", "NATIVE_DESKTOP=1", "SVGA3_EXPERIMENTAL=1",
            "build/usherb.elf"], cwd=path, env=env, check=True)
    symbols = sp.check_output(["nm", "-S", "--defined-only", "build/kernel.elf"],
                              cwd=path, text=True)
    records = {row[-1]: row for line in symbols.splitlines() if (row := line.split())}
    page = records["cb_dma"]
    address = int(page[0], 16)
    end = int(records["globals_end"][0], 16)
    boot_end = int(records["boot_bss_end"][0], 16)
    if (page[-2] != "b" or int(page[1], 16) != 4096 or address % 4096 or
            not (0x1f400000 <= address <= end - 4096 < 0x1f800000) or
            end > 0x1f800000 or boot_end > 0x200000):
        raise SystemExit("SVGA 3 command page outside the supervisor identity map")
    print(f"SVGA 3 isolated link checked page={address:#x} globals_end={end:#x} "
          f"boot_bss_end={boot_end:#x}")
PY
